/* xz_interroguard.c - 犀照「讯问合规实时护航」
 * 确定性规则（时长/人数/权利告知/未成年人/文本关键词初筛）+ 可选大模型语义检查（严格校验，失败透明）。
 * 建议 HTTP：POST /interrog/guard（只读计算，不写库/不写文件；仅通过 ai.c 访问模型）。
 * 详细契约见 xz_interroguard.h。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_interroguard.h"

#define IG_MAX_VIOL       64
#define IG_PER_RULE_MAX   4
#define IG_MAX_RULE_HITS  40
#define IG_MAX_LLM_VIOL   20
#define IG_TEXT_FOR_LLM   7000
#define IG_MODEL_OUT_CAP  (64 * 1024)
#define IG_MAX_QUOTE      300
#define IG_MAX_SEGMENTS   2000
#define IG_MAX_TRANS_TEXT (512 * 1024)
#define IG_MSG_CAP        1024

#define IG_CAT_THREAT    "threat"
#define IG_CAT_INDUCE    "inducement"
#define IG_CAT_TRICK     "trickery"
#define IG_CAT_COERCE    "coercion"
#define IG_CAT_FATIGUE   "fatigue"
#define IG_CAT_OTHER     "other"

#define IG_RISK_HIGH     "high"
#define IG_RISK_MEDIUM   "medium"
#define IG_RISK_LOW      "low"

/* 法律/规则依据（不编造条文号；不确定时明确提示人工核对） */
#define IG_BASIS_EVID   "禁止以威胁、引诱、欺骗以及其他非法方法收集证据（《中华人民共和国刑事诉讼法》有关规定，具体条文请人工核对）"
#define IG_BASIS_COERCE "严禁刑讯逼供和以其他非法方法收集证据（《中华人民共和国刑事诉讼法》有关规定，具体条文请人工核对）"
#define IG_BASIS_FATIG  "讯问应当保证犯罪嫌疑人的饮食和必要的休息时间（《中华人民共和国刑事诉讼法》有关规定，具体条文请人工核对）"
#define IG_BASIS_OTHER  "讯问应当依法、文明进行（相关法律规定，具体条文请人工核对）"
#define IG_BASIS_PERSON "讯问的时候，侦查人员不得少于二人（《中华人民共和国刑事诉讼法》关于讯问犯罪嫌疑人的规定，具体条文请人工核对）"
#define IG_BASIS_RIGHTS "讯问时应当告知犯罪嫌疑人享有的诉讼权利及如实供述的法律后果（《中华人民共和国刑事诉讼法》有关规定，具体条文请人工核对）"
#define IG_BASIS_MINOR  "讯问未成年人时应当通知其法定代理人到场；无法通知或法定代理人是共犯等情形，也可通知其他合适成年人到场（《中华人民共和国刑事诉讼法》未成年人刑事案件诉讼程序有关规定，具体条文请人工核对）"
#define IG_BASIS_TIME   "关于讯问持续时间与保障饮食、必要休息时间的规定（具体条文请人工核对；12 小时时限口径参见传唤、拘传相关规定）"

typedef struct {
    char category[16];
    char risk[8];
    char quote[IG_MAX_QUOTE];
    char explanation[420];
    char suggestion[420];
    char basis[360];
    int from_llm;
} IgViol;

typedef struct {
    IgViol* arr;
    int n;
    int cap;
} IgVList;

typedef struct {
    const char* kw;
    const char* cat;
    const char* risk;
} IgRule;

/* 文本关键词初筛表（UTF-8 字符串；命中后结合上下文截取原文 quote） */
static const IgRule IG_RULES[] = {
    /* 威胁恐吓 */
    { "不交代就", IG_CAT_THREAT, IG_RISK_HIGH },
    { "不承认就", IG_CAT_THREAT, IG_RISK_HIGH },
    { "让你吃苦头", IG_CAT_THREAT, IG_RISK_HIGH },
    { "有你好受", IG_CAT_THREAT, IG_RISK_HIGH },
    { "弄死你", IG_CAT_THREAT, IG_RISK_HIGH },
    { "打死你", IG_CAT_THREAT, IG_RISK_HIGH },
    { "收拾你", IG_CAT_THREAT, IG_RISK_HIGH },
    { "整死你", IG_CAT_THREAT, IG_RISK_HIGH },
    { "关你一辈子", IG_CAT_THREAT, IG_RISK_HIGH },
    { "别想出去", IG_CAT_THREAT, IG_RISK_HIGH },
    { "连你家人", IG_CAT_THREAT, IG_RISK_HIGH },
    { "弄你全家", IG_CAT_THREAT, IG_RISK_HIGH },
    { "找你家人麻烦", IG_CAT_THREAT, IG_RISK_HIGH },
    { "不老实就", IG_CAT_THREAT, IG_RISK_MEDIUM },
    { "后果自负", IG_CAT_THREAT, IG_RISK_MEDIUM },
    { "等着瞧", IG_CAT_THREAT, IG_RISK_MEDIUM },
    { "把你关起来", IG_CAT_THREAT, IG_RISK_MEDIUM },
    /* 承诺利益 / 引诱 */
    { "认了就", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "承认了就", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "交代了就", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "签了就", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "马上放你", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "放你出去", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "放你回家", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "就不追究", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "不判刑", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "不坐牢", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "保证你没事", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "包你没事", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "帮你脱罪", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "给你办取保", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "保证判缓", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "给你算自首", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "算你立功", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    { "签个字就放", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "签完就回家", IG_CAT_INDUCE, IG_RISK_HIGH },
    { "认罪就放", IG_CAT_INDUCE, IG_RISK_MEDIUM },
    /* 欺骗 / 指供诱供 */
    { "签个字就行", IG_CAT_TRICK, IG_RISK_MEDIUM },
    { "就是走个形式", IG_CAT_TRICK, IG_RISK_MEDIUM },
    { "就是走个程序", IG_CAT_TRICK, IG_RISK_MEDIUM },
    { "配合一下就没事", IG_CAT_TRICK, IG_RISK_MEDIUM },
    { "你就说是", IG_CAT_TRICK, IG_RISK_HIGH },
    { "按我说的说", IG_CAT_TRICK, IG_RISK_HIGH },
    { "照我说的说", IG_CAT_TRICK, IG_RISK_HIGH },
    { "按我说的答", IG_CAT_TRICK, IG_RISK_HIGH },
    { "照我说的答", IG_CAT_TRICK, IG_RISK_HIGH },
    { "按我说的讲", IG_CAT_TRICK, IG_RISK_HIGH },
    { "照我说的讲", IG_CAT_TRICK, IG_RISK_HIGH },
    { "你就承认", IG_CAT_TRICK, IG_RISK_HIGH },
    { "你就签字", IG_CAT_TRICK, IG_RISK_MEDIUM },
    /* 逼供 / 指供 */
    { "必须承认", IG_CAT_COERCE, IG_RISK_HIGH },
    { "非得承认", IG_CAT_COERCE, IG_RISK_HIGH },
    { "承认也得承认", IG_CAT_COERCE, IG_RISK_HIGH },
    { "不承认也得", IG_CAT_COERCE, IG_RISK_HIGH },
    { "一直问到你", IG_CAT_COERCE, IG_RISK_MEDIUM },
    { "问到你承认", IG_CAT_COERCE, IG_RISK_HIGH },
    { "问到你交代", IG_CAT_COERCE, IG_RISK_HIGH },
    { "熬到你", IG_CAT_COERCE, IG_RISK_HIGH },
    { "耗到你", IG_CAT_COERCE, IG_RISK_HIGH },
    { "别想走", IG_CAT_COERCE, IG_RISK_MEDIUM },
    /* 疲劳审讯提示 */
    { "不准睡觉", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不许睡觉", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不让睡觉", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "别想睡觉", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不许休息", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "不准休息", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "不让休息", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "不给喝水", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不给吃饭", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不给饭吃", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不给水喝", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "不许上厕所", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "不准上厕所", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "通宵审", IG_CAT_FATIGUE, IG_RISK_HIGH },
    { "连夜审", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    { "连续审讯", IG_CAT_FATIGUE, IG_RISK_MEDIUM },
    /* 辱骂 / 单人讯问描述等 */
    { "畜生", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "混蛋", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "人渣", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "败类", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "狗东西", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "王八蛋", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "不要脸", IG_CAT_OTHER, IG_RISK_LOW },
    { "我一个人问", IG_CAT_OTHER, IG_RISK_MEDIUM },
    { "我一个人审", IG_CAT_OTHER, IG_RISK_MEDIUM }
};

/* ================= 基础工具 ================= */
static void ig_err(char* err, int ecap, const char* msg) {
    if (err && ecap > 0) snprintf(err, (size_t)ecap, "%s", msg ? msg : "");
}

static char* ig_err_json(const char* code, const char* msg, char* err, int ecap) {
    cJSON* r;
    char* out;
    ig_err(err, ecap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", "interrog_guard");
    cJSON_AddStringToObject(r, "code", code ? code : "BAD_REQUEST");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* ig_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

static const char* ig_jstr(cJSON* o, const char* k) {
    cJSON* v = ig_get(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* UTF-8 安全截断 + 控制字符清洗（不切坏汉字） */
static void ig_clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t i = 0, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    while (src[i] && j < max_bytes) {
        unsigned char c = (unsigned char)src[i];
        if (c < 0x20 || c == 0x7f) { dst[j++] = ' '; i++; continue; }
        if (c < 0x80) { dst[j++] = (char)c; i++; continue; }
        {
            size_t need = 0, k;
            unsigned char cc;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; }
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                cc = (unsigned char)src[i + k];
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

/* 原文保留式截断：不替换控制字符（换行等原样保留，保证 quote 是输入文本的逐字子串） */
static void ig_copy_utf8_raw(char* dst, size_t cap, const char* src, size_t max_bytes) {
    size_t n, k;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    if (max_bytes > cap - 1) max_bytes = cap - 1;
    n = strlen(src);
    if (n > max_bytes) {
        n = max_bytes;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    /* 若截断点前存在不完整的多字节首字节序列，回退到其首字节前 */
    for (k = 0; k < n; ) {
        unsigned char c = (unsigned char)src[k];
        size_t need = 1;
        if (c < 0x80) need = 1;
        else if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (k + need > n) { n = k; break; }
        k += need;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/* 去首尾空白（ASCII 空白）但保留内部换行等字符；返回 1 表示非空 */
static int ig_trim_copy_raw(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[IG_MAX_QUOTE + 8];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    ig_copy_utf8_raw(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static void ig_sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

/* 去首尾空白 + UTF-8 截断；返回 1 表示结果非空 */
static int ig_trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[1024];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    ig_clip_utf8(tmp, sizeof(tmp), src, max_bytes < sizeof(tmp) - 1 ? max_bytes : sizeof(tmp) - 1);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static int ig_has_nonws(const char* s) {
    if (!s) return 0;
    while (*s) {
        if (*s != ' ' && *s != '\t' && *s != '\r' && *s != '\n') return 1;
        s++;
    }
    return 0;
}

static int ig_parse_int(cJSON* v, int* out) {
    if (!v) return 0;
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (!(d > -1000000000.0 && d < 1000000000.0)) return 0;
        *out = (int)(d >= 0 ? d + 0.5 : d - 0.5);
        return 1;
    }
    if (cJSON_IsString(v) && v->valuestring) {
        const char* p = v->valuestring;
        long val = 0;
        int neg = 0, nd = 0;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '-') { neg = 1; p++; } else if (*p == '+') p++;
        while (*p >= '0' && *p <= '9') {
            if (val > 100000000L) return 0;
            val = val * 10 + (*p - '0');
            p++;
            nd++;
        }
        while (*p == ' ' || *p == '\t') p++;
        if (!nd || *p) return 0;
        *out = (int)(neg ? -val : val);
        return 1;
    }
    return 0;
}

/* 三态布尔解析：返回 0 表示类型错误；has/val 取 0/1 */
static int ig_tri_bool(cJSON* o, const char* k, int* has, int* val) {
    cJSON* v = ig_get(o, k);
    *has = 0;
    *val = 0;
    if (!v || cJSON_IsNull(v)) return 1;
    if (cJSON_IsBool(v)) { *has = 1; *val = cJSON_IsTrue(v) ? 1 : 0; return 1; }
    if (cJSON_IsNumber(v)) { *has = 1; *val = v->valuedouble != 0.0 ? 1 : 0; return 1; }
    if (cJSON_IsString(v) && v->valuestring) {
        if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) { *has = 1; *val = 1; return 1; }
        if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) { *has = 1; *val = 0; return 1; }
        if (!v->valuestring[0]) return 1;
        return 0;
    }
    return 0;
}

static int ig_risk_rank(const char* r) {
    if (r && !strcmp(r, IG_RISK_HIGH)) return 3;
    if (r && !strcmp(r, IG_RISK_MEDIUM)) return 2;
    if (r && !strcmp(r, IG_RISK_LOW)) return 1;
    return 0;
}

static const char* ig_norm_risk(const char* s) {
    char t[24];
    char* p;
    ig_clip_utf8(t, sizeof(t), s ? s : "", 16);
    for (p = t; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (!strcmp(t, "high")) return IG_RISK_HIGH;
    if (!strcmp(t, "medium")) return IG_RISK_MEDIUM;
    if (!strcmp(t, "low")) return IG_RISK_LOW;
    return IG_RISK_MEDIUM;
}

static const char* ig_norm_category(const char* s) {
    char t[24];
    char* p;
    ig_clip_utf8(t, sizeof(t), s ? s : "", 16);
    for (p = t; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
    }
    if (!strcmp(t, "threat")) return IG_CAT_THREAT;
    if (!strcmp(t, "inducement")) return IG_CAT_INDUCE;
    if (!strcmp(t, "trickery")) return IG_CAT_TRICK;
    if (!strcmp(t, "coercion")) return IG_CAT_COERCE;
    if (!strcmp(t, "fatigue")) return IG_CAT_FATIGUE;
    return IG_CAT_OTHER;
}

/* ================= 时间解析（UTC / 不依赖时区） ================= */
static long long ig_days_from_civil(int y, int m, int d) {
    long long yy = (long long)y - (m <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static void ig_civil_from_days(long long z, int* yy, int* mm, int* dd) {
    long long era;
    unsigned doe, yoe, doy, mp;
    long long y;
    z += 719468;
    era = (z >= 0 ? z : z - 146096) / 146097;
    doe = (unsigned)(z - era * 146097);
    yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = (long long)yoe + era * 400;
    doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    mp = (5 * doy + 2) / 153;
    *dd = (int)(doy - (153 * mp + 2) / 5 + 1);
    *mm = (int)(mp + (mp < 10 ? 3 : -9));
    *yy = (int)(y + (*mm <= 2 ? 1 : 0));
}

static int ig_days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

static void ig_format_epoch(long long ep, char norm[24]) {
    long long days = ep / 86400;
    long long rem = ep % 86400;
    int y, m, d, hh, mi, ss;
    if (rem < 0) { rem += 86400; days -= 1; }
    ig_civil_from_days(days, &y, &m, &d);
    hh = (int)(rem / 3600);
    mi = (int)((rem % 3600) / 60);
    ss = (int)(rem % 60);
    snprintf(norm, 24, "%04d-%02d-%02d %02d:%02d:%02d", y, m, d, hh, mi, ss);
}

static int ig_read_digits(const char** p, int min_n, int max_n, int* out) {
    const char* s = *p;
    int n = 0, v = 0;
    while (n < max_n && s[n] >= '0' && s[n] <= '9') { v = v * 10 + (s[n] - '0'); n++; }
    if (n < min_n) return 0;
    *p = s + n;
    *out = v;
    return 1;
}

/* 解析时间字符串：数字时间戳(秒/毫秒/微秒)、
 * YYYY-MM-DD[ T]HH:MM[:SS[.fff]][Z|±HH[:MM]]、YYYY/MM/DD、YYYY年MM月DD日 等。
 * 无时区后缀按 UTC 解释。成功返回 1 并写 norm + epoch。 */
static int ig_parse_ts(const char* raw, char norm[24], long long* epoch_out) {
    char buf[128];
    char* p;
    size_t len;
    int i, nd = 0, numeric = 1;
    const char* q;
    int y, m, d, hh = 0, mm = 0, ss = 0;
    long long ep, days;
    int tz_min = 0;

    if (!raw || !raw[0]) return 0;
    ig_clip_utf8(buf, sizeof(buf), raw, 110);
    p = buf;
    while (*p == ' ' || *p == '\t') p++;
    len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) p[--len] = '\0';
    if (!len) return 0;

    /* 纯数字时间戳（秒/毫秒/微秒） */
    for (i = 0; i < (int)len; i++) {
        if (p[i] >= '0' && p[i] <= '9') { nd++; continue; }
        if (p[i] == '.' && nd > 0) {
            int k, ok = 1;
            for (k = i + 1; k < (int)len; k++) {
                if (!(p[k] >= '0' && p[k] <= '9')) { ok = 0; break; }
            }
            if (!ok) numeric = 0;
            break;
        }
        numeric = 0;
        break;
    }
    if (numeric && nd > 0) {
        long long v = 0;
        for (i = 0; i < (int)len && p[i] >= '0' && p[i] <= '9'; i++) {
            if (v > 400000000000000000LL) return 0;
            v = v * 10 + (p[i] - '0');
        }
        if (v >= 1000000000000000LL) v /= 1000000LL;
        else if (v >= 100000000000LL) v /= 1000LL;
        if (v < -62135596800LL || v > 253402300799LL) return 0;
        ig_format_epoch(v, norm);
        if (epoch_out) *epoch_out = v;
        return 1;
    }

    q = p;
    if (!ig_read_digits(&q, 4, 4, &y)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE5 && (unsigned char)q[1] == 0xB9 && (unsigned char)q[2] == 0xB4) q += 3; /* 年 */
    else return 0;
    if (!ig_read_digits(&q, 1, 2, &m)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE6 && (unsigned char)q[1] == 0x9C && (unsigned char)q[2] == 0x88) q += 3; /* 月 */
    else return 0;
    if (!ig_read_digits(&q, 1, 2, &d)) return 0;
    if ((unsigned char)*q == 0xE6 && (unsigned char)q[1] == 0x97 && (unsigned char)q[2] == 0xA5) q += 3; /* 日 */
    while (*q == ' ' || *q == '\t' || *q == 'T' || *q == 't') q++;
    if (*q >= '0' && *q <= '9') {
        if (!ig_read_digits(&q, 1, 2, &hh)) return 0;
        if (*q != ':') return 0;
        q++;
        if (!ig_read_digits(&q, 1, 2, &mm)) return 0;
        if (*q == ':') {
            q++;
            if (!ig_read_digits(&q, 1, 2, &ss)) return 0;
            if (*q == '.') {
                q++;
                while (*q >= '0' && *q <= '9') q++;
            }
        }
    }
    while (*q == ' ' || *q == '\t') q++;
    if (*q == 'Z' || *q == 'z') {
        q++;
    } else if (*q == '+' || *q == '-') {
        int sign = (*q == '-') ? -1 : 1;
        int th = 0, tm = 0;
        q++;
        if (ig_read_digits(&q, 1, 2, &th)) {
            if (*q == ':') q++;
            if (!ig_read_digits(&q, 0, 2, &tm)) tm = 0;
            if (th > 23 || tm > 59) return 0;
            tz_min = sign * (th * 60 + tm);
        } else return 0;
    }
    if (*q != '\0') return 0;
    if (y < 1000 || y > 9999) return 0;
    if (m < 1 || m > 12) return 0;
    if (d < 1 || d > ig_days_in_month(y, m)) return 0;
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    days = ig_days_from_civil(y, m, d);
    ep = days * 86400 + (long long)hh * 3600 + (long long)mm * 60 + ss - (long long)tz_min * 60;
    ig_format_epoch(ep, norm);
    if (epoch_out) *epoch_out = ep;
    return 1;
}

/* ================= 违规条目容器 ================= */
static void ig_vfree(IgVList* V) {
    if (!V) return;
    free(V->arr);
    V->arr = NULL;
    V->n = 0;
    V->cap = 0;
}

/* 追加一条违规；按 quote（非空）或 explanation（空 quote）去重；返回 1 表示新增 */
static int ig_vadd(IgVList* V, const char* cat, const char* risk, const char* quote,
                   const char* expl, const char* sugg, const char* basis, int from_llm) {
    int i;
    IgViol* nv;
    if (!V) return 0;
    if (V->n >= IG_MAX_VIOL) return 0;
    for (i = 0; i < V->n; i++) {
        if (quote && quote[0]) {
            if (!strcmp(V->arr[i].quote, quote)) return 0;
        } else {
            if (!V->arr[i].quote[0] && !strcmp(V->arr[i].explanation, expl ? expl : "")) return 0;
        }
    }
    if (V->n >= V->cap) {
        int nc = V->cap ? V->cap * 2 : 16;
        if (nc > IG_MAX_VIOL) nc = IG_MAX_VIOL;
        if (nc <= V->n) return 0;
        nv = (IgViol*)realloc(V->arr, (size_t)nc * sizeof(IgViol));
        if (!nv) return 0;
        V->arr = nv;
        V->cap = nc;
    }
    memset(&V->arr[V->n], 0, sizeof(IgViol));
    snprintf(V->arr[V->n].category, sizeof(V->arr[V->n].category), "%s", cat ? cat : IG_CAT_OTHER);
    snprintf(V->arr[V->n].risk, sizeof(V->arr[V->n].risk), "%s", risk ? risk : IG_RISK_MEDIUM);
    ig_copy_utf8_raw(V->arr[V->n].quote, sizeof(V->arr[V->n].quote), quote ? quote : "", IG_MAX_QUOTE - 1);
    ig_clip_utf8(V->arr[V->n].explanation, sizeof(V->arr[V->n].explanation), expl ? expl : "", 380);
    ig_clip_utf8(V->arr[V->n].suggestion, sizeof(V->arr[V->n].suggestion), sugg ? sugg : "", 380);
    ig_clip_utf8(V->arr[V->n].basis, sizeof(V->arr[V->n].basis), basis ? basis : "", 320);
    V->arr[V->n].from_llm = from_llm ? 1 : 0;
    V->n++;
    return 1;
}

/* 截取命中位置附近各约 12 个 UTF-8 字符的原文片段（逐字节子串，不改写） */
static void ig_quote_around(const char* text, size_t tlen, size_t hit, size_t kwlen, char* out, size_t cap) {
    size_t s = hit, e;
    int steps;
    if (!out || cap == 0) return;
    out[0] = '\0';
    for (steps = 0; steps < 12 && s > 0; steps++) {
        s--;
        while (s > 0 && ((unsigned char)text[s] & 0xC0) == 0x80) s--;
    }
    e = hit + kwlen;
    if (e > tlen) e = tlen;
    for (steps = 0; steps < 12 && e < tlen; steps++) {
        unsigned char c = (unsigned char)text[e];
        size_t cl = 1;
        if (c < 0x80) cl = 1;
        else if ((c & 0xE0) == 0xC0) cl = 2;
        else if ((c & 0xF0) == 0xE0) cl = 3;
        else if ((c & 0xF8) == 0xF0) cl = 4;
        if (e + cl > tlen) break;
        e += cl;
    }
    if (e <= s) return;
    if (e - s > cap - 1) {
        e = s + cap - 1;
        while (e > s && ((unsigned char)text[e] & 0xC0) == 0x80) e--;
    }
    memcpy(out, text + s, e - s);
    out[e - s] = '\0';
}

static void ig_rule_texts(const char* cat, const char* kw,
                          char* expl, size_t ecap, char* sugg, size_t scap, const char** basis) {
    if (!strcmp(cat, IG_CAT_THREAT)) {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌以威胁、恐吓方式施压取证", kw);
        snprintf(sugg, scap, "停止使用威胁性语言，依法告知权利义务，依据事实和证据开展讯问");
        *basis = IG_BASIS_EVID;
    } else if (!strcmp(cat, IG_CAT_INDUCE)) {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌以承诺利益、诱导认罪的方式取证", kw);
        snprintf(sugg, scap, "不得作出法律之外的承诺，应如实说明认罪认罚从宽等法定制度的适用条件");
        *basis = IG_BASIS_EVID;
    } else if (!strcmp(cat, IG_CAT_TRICK)) {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌以欺骗、指供诱供方式取证", kw);
        snprintf(sugg, scap, "如实说明程序与法律后果，不得以走形式、指定供述内容等方式取得供述或签字");
        *basis = IG_BASIS_EVID;
    } else if (!strcmp(cat, IG_CAT_COERCE)) {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌指供诱供或变相逼供", kw);
        snprintf(sugg, scap, "让被讯问人自主陈述，不得指定供述内容或以持续施压方式逼取口供");
        *basis = IG_BASIS_COERCE;
    } else if (!strcmp(cat, IG_CAT_FATIGUE)) {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌疲劳审讯或不保障饮食休息", kw);
        snprintf(sugg, scap, "保障被讯问人必要的饮食和休息时间，不得以不让睡眠、饮水、如厕等方式施压");
        *basis = IG_BASIS_FATIG;
    } else {
        snprintf(expl, ecap, "文本出现“%s”表述，涉嫌不文明用语或单人讯问等程序瑕疵", kw);
        snprintf(sugg, scap, "文明执法、尊重人格尊严；讯问应由不少于二名侦查人员进行并如实记录");
        *basis = IG_BASIS_OTHER;
    }
}

/* 确定性关键词初筛：每条规则最多 IG_PER_RULE_MAX 次，总命中不超过 IG_MAX_RULE_HITS */
static void ig_scan_rules(const char* text, IgVList* V) {
    size_t tlen;
    int ri, n_rules, total_hits = 0;
    if (!text || !text[0] || !V) return;
    tlen = strlen(text);
    n_rules = (int)(sizeof(IG_RULES) / sizeof(IG_RULES[0]));
    for (ri = 0; ri < n_rules; ri++) {
        const char* kw = IG_RULES[ri].kw;
        size_t kwlen = strlen(kw);
        const char* p = text;
        int cnt = 0;
        if (!kwlen) continue;
        while (cnt < IG_PER_RULE_MAX && total_hits < IG_MAX_RULE_HITS && V->n < IG_MAX_VIOL) {
            const char* hit = strstr(p, kw);
            char quote[IG_MAX_QUOTE];
            char expl[420], sugg[420];
            const char* basis = IG_BASIS_OTHER;
            size_t hitpos;
            if (!hit) break;
            hitpos = (size_t)(hit - text);
            ig_quote_around(text, tlen, hitpos, kwlen, quote, sizeof(quote));
            ig_rule_texts(IG_RULES[ri].cat, kw, expl, sizeof(expl), sugg, sizeof(sugg), &basis);
            if (ig_vadd(V, IG_RULES[ri].cat, IG_RULES[ri].risk, quote, expl, sugg, basis, 0)) {
                total_hits++;
            }
            cnt++;
            p = hit + kwlen;
        }
        if (total_hits >= IG_MAX_RULE_HITS) break;
    }
}

/* ================= 只读 DB：转写读取 ================= */
static const char* ig_txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static int ig_table_exists_locked(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !name) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

/* 追加字符串到缓冲；容量不足时按 UTF-8 边界截断并返回 0（已满） */
static int ig_buf_add(char* buf, size_t cap, size_t* used, const char* s) {
    size_t n = strlen(s);
    if (!buf || cap == 0 || !s) return 0;
    if (*used + n + 1 >= cap) {
        size_t room = (cap - 1 > *used) ? (cap - 1 - *used) : 0;
        size_t k = room;
        while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
        if (k > 0) {
            memcpy(buf + *used, s, k);
            *used += k;
            buf[*used] = '\0';
        }
        return 0;
    }
    memcpy(buf + *used, s, n);
    *used += n;
    buf[*used] = '\0';
    return 1;
}

/* 读取询问会话转写文本（inquiry_sessions / inquiry_segments）。
 * 返回 1 成功（*out_text 为 malloc 文本，可为空串），0 会话不存在，-1 错误（msg 填原因）。 */
static int ig_load_transcript(const char* sid,
                              char* out_case, int case_cap,
                              char* out_start, int st_cap,
                              char* out_end, int en_cap,
                              char** out_text, int* out_segs,
                              char* msg, int mcap) {
    sqlite3_stmt* st = NULL;
    char* buf;
    size_t used = 0;
    int segs = 0;
    int found = 0;
    int full = 0;

    if (out_text) *out_text = NULL;
    if (out_segs) *out_segs = 0;
    if (out_case && case_cap > 0) out_case[0] = '\0';
    if (out_start && st_cap > 0) out_start[0] = '\0';
    if (out_end && en_cap > 0) out_end[0] = '\0';
    if (!g_db) {
        snprintf(msg, (size_t)mcap, "数据库未就绪：无法读取转写记录");
        return -1;
    }
    DbLock();
    if (!ig_table_exists_locked("inquiry_sessions") || !ig_table_exists_locked("inquiry_segments")) {
        DbUnlock();
        snprintf(msg, (size_t)mcap, "数据库缺少 inquiry_sessions/inquiry_segments 表，无法读取转写记录");
        return -1;
    }
    if (S.prepare_v2(g_db, "SELECT case_id, started_at, ended_at FROM inquiry_sessions WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            if (out_case && case_cap > 0) ig_trim_copy(out_case, (size_t)case_cap, ig_txt_col(st, 0), 120);
            if (out_start && st_cap > 0) ig_trim_copy(out_start, (size_t)st_cap, ig_txt_col(st, 1), 56);
            if (out_end && en_cap > 0) ig_trim_copy(out_end, (size_t)en_cap, ig_txt_col(st, 2), 56);
        }
        S.finalize(st);
        st = NULL;
    }
    if (!found) {
        DbUnlock();
        return 0;
    }
    buf = (char*)malloc(IG_MAX_TRANS_TEXT + 16);
    if (!buf) {
        DbUnlock();
        snprintf(msg, (size_t)mcap, "内存不足，无法读取转写文本");
        return -1;
    }
    buf[0] = '\0';

    if (S.prepare_v2(g_db, "SELECT speaker, text FROM inquiry_segments WHERE session_id=?"
                           " ORDER BY seq ASC, id ASC LIMIT 2000", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, sid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* speaker = ig_txt_col(st, 0);
            const char* segtext = ig_txt_col(st, 1);
            segs++;
            if (full) continue;
            if (speaker && speaker[0]) {
                if (!ig_buf_add(buf, IG_MAX_TRANS_TEXT + 16, &used, speaker)) { full = 1; continue; }
                if (!ig_buf_add(buf, IG_MAX_TRANS_TEXT + 16, &used, "：")) { full = 1; continue; }
            }
            if (!ig_buf_add(buf, IG_MAX_TRANS_TEXT + 16, &used, segtext ? segtext : "")) { full = 1; continue; }
            if (!ig_buf_add(buf, IG_MAX_TRANS_TEXT + 16, &used, "\n")) { full = 1; continue; }
        }
        S.finalize(st);
    }
    DbUnlock();
    if (out_text) *out_text = buf;
    else free(buf);
    if (out_segs) *out_segs = segs;
    return 1;
}

/* ================= 大模型语义检查 ================= */
static const char* IG_AI_SYS =
    "你是公安讯问规范化辅助检查助手。仅依据用户消息给出的讯问/询问文本与结构化信息做合规风险提示，"
    "不得编造原文、事实、法条或条文号；不确定条文号时写明“具体条文请人工核对”。"
    "只输出严格 JSON，不要任何分析文字、不要代码块、不要 Markdown，直接以 { 开头："
    "{\"violations\":[{\"category\":\"threat|inducement|trickery|coercion|fatigue|other\","
    "\"quote\":\"必须逐字摘自输入文本的连续片段，不得改写\","
    "\"risk\":\"high|medium|low\","
    "\"explanation\":\"为什么存在违规或风险（中文）\","
    "\"suggestion\":\"合规改进建议（中文）\","
    "\"basis\":\"法律/规则依据或说明；不确定条文号时注明具体条文请人工核对\"}],"
    "\"summary\":\"总体结论（中文，1-3句）\","
    "\"overall_risk\":\"low|medium|high\"}。"
    "quote 必须能在输入文本中逐字找到，找不到的条目将被丢弃；无风险时 violations 为空数组；violations 最多 20 条。";

static const char* ig_bool_str(int has, int val) {
    if (!has) return "未提供";
    return val ? "是" : "否";
}

static char* ig_build_ai_user(const char* case_id,
                              const char* text, int text_len,
                              int duration_minutes,
                              int has_interrogators, int interrogators,
                              int has_rights, int rights_val,
                              int has_suspect, int has_minor, int minor_val,
                              int has_detained, int detained_val,
                              const IgVList* V) {
    size_t cap = IG_TEXT_FOR_LLM + 6000;
    char* buf;
    char* clipped;
    char head[1200];
    int i, listed = 0;
    int truncated = 0;

    if (cap < 8192) cap = 8192;
    buf = (char*)malloc(cap);
    clipped = (char*)malloc(IG_TEXT_FOR_LLM + 1);
    if (!buf || !clipped) {
        free(buf);
        free(clipped);
        return NULL;
    }
    buf[0] = '\0';
    clipped[0] = '\0';
    if (text && text[0]) {
        ig_clip_utf8(clipped, IG_TEXT_FOR_LLM + 1, text, IG_TEXT_FOR_LLM);
        if ((int)strlen(clipped) < text_len) truncated = 1;
    }
    {
        char dur_s[32];
        char per_s[32];
        if (duration_minutes >= 0) snprintf(dur_s, sizeof(dur_s), "%d", duration_minutes);
        else snprintf(dur_s, sizeof(dur_s), "未知/不可解析");
        if (has_interrogators) snprintf(per_s, sizeof(per_s), "%d", interrogators);
        else snprintf(per_s, sizeof(per_s), "未提供");
        snprintf(head, sizeof(head),
                 "【结构化信息】案件：%s；讯问时长（分钟）：%s；侦查人员人数：%s；权利告知：%s；未成年人：%s；在押：%s。\n"
                 "【规则初筛命中（关键词规则，可能不完整，仅作参考）】\n",
                 case_id && case_id[0] ? case_id : "未提供",
                 dur_s,
                 per_s,
                 has_rights ? (rights_val ? "已告知" : "未告知") : "未提供",
                 (has_suspect && has_minor) ? (minor_val ? "是" : "否") : "未提供",
                 ig_bool_str(has_detained, detained_val));
        ig_sappend(buf, cap, head);
    }
    if (V && V->n > 0) {
        for (i = 0; i < V->n && listed < 30; i++) {
            const IgViol* it = &V->arr[i];
            char line[720];
            char q[180], ex[180];
            ig_clip_utf8(q, sizeof(q), it->quote, 120);
            ig_clip_utf8(ex, sizeof(ex), it->explanation, 140);
            snprintf(line, sizeof(line), "- [%s/%s] quote=「%s」；说明=%s\n",
                     it->category, it->risk, q[0] ? q : "（空）", ex);
            ig_sappend(buf, cap, line);
            listed++;
        }
    } else {
        ig_sappend(buf, cap, "（无）\n");
    }
    {
        char t[200];
        snprintf(t, sizeof(t), "【讯问/询问文本（%s；quote 必须逐字摘自下方文本）】\n<<<TEXT\n",
                 truncated ? "已按 UTF-8 截断至 7000 字节以内" : "完整");
        ig_sappend(buf, cap, t);
    }
    ig_sappend(buf, cap, clipped);
    ig_sappend(buf, cap, "\nTEXT>>>\n请严格按系统要求仅输出 JSON（violations + summary + overall_risk），"
                         "quote 必须逐字存在于上面文本中，不得编造法条条文号。\n");
    free(clipped);
    return buf;
}

static char* ig_strip_fence(const char* s) {
    const char* a;
    const char* b;
    char* out;
    size_t n;
    if (!s) return NULL;
    a = strchr(s, '{');
    b = strrchr(s, '}');
    if (a && b && b >= a) {
        n = (size_t)(b - a + 1);
    } else {
        a = s;
        n = strlen(s);
    }
    out = (char*)malloc(n + 1);
    if (!out) return NULL;
    memcpy(out, a, n);
    out[n] = '\0';
    return out;
}

/* 规范化模型输出：quote 必须逐字存在于 full_text；返回 1 表示可用（summary/overall/新增违规 至少其一） */
static int ig_sanitize_llm(cJSON* model, const char* full_text, IgVList* V,
                           char* llm_summary, size_t smcap,
                           char* overall_out, size_t ocap) {
    cJSON* ja;
    int cnt = 0, i, added = 0;
    char summary[1400];
    if (!model || !cJSON_IsObject(model)) return 0;
    ig_clip_utf8(summary, sizeof(summary), ig_jstr(model, "summary"), 1200);
    overall_out[0] = '\0';
    {
        cJSON* jo = ig_get(model, "overall_risk");
        if (jo && cJSON_IsString(jo) && jo->valuestring) {
            char t[24];
            char* p;
            ig_clip_utf8(t, sizeof(t), jo->valuestring, 16);
            for (p = t; *p; p++) {
                if (*p >= 'A' && *p <= 'Z') *p = (char)(*p - 'A' + 'a');
            }
            if (!strcmp(t, "high") || !strcmp(t, "medium") || !strcmp(t, "low")) {
                snprintf(overall_out, ocap, "%s", t);
            }
        }
    }
    ja = ig_get(model, "violations");
    cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    for (i = 0; i < cnt && added < IG_MAX_LLM_VIOL; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char qbuf[IG_MAX_QUOTE];
        char expl[420], sugg[420], basis[360];
        const char* cat;
        const char* risk;
        cJSON* jq;
        if (!it || !cJSON_IsObject(it)) continue;
        jq = ig_get(it, "quote");
        if (!jq || !cJSON_IsString(jq) || !jq->valuestring) continue;
        {
            const char* qp = jq->valuestring;
            const char* qe;
            size_t qn;
            /* 仅裁剪首尾空白（保留内部换行），逐字校验后再按 UTF-8 边界截断存储 */
            while (*qp == ' ' || *qp == '\t' || *qp == '\r' || *qp == '\n') qp++;
            qe = qp + strlen(qp);
            while (qe > qp && (qe[-1] == ' ' || qe[-1] == '\t' || qe[-1] == '\r' || qe[-1] == '\n')) qe--;
            qn = (size_t)(qe - qp);
            if (qn < 2) continue;
            if (qn < IG_MAX_QUOTE) {
                memcpy(qbuf, qp, qn);
                qbuf[qn] = '\0';
            } else {
                ig_trim_copy_raw(qbuf, sizeof(qbuf), qp, IG_MAX_QUOTE - 1);
            }
        }
        if (strlen(qbuf) < 2) continue;
        if (!strstr(full_text, qbuf)) continue; /* 反幻觉：必须逐字存在于输入文本 */
        cat = ig_norm_category(ig_jstr(it, "category"));
        risk = ig_norm_risk(ig_jstr(it, "risk"));
        ig_clip_utf8(expl, sizeof(expl), ig_jstr(it, "explanation"), 360);
        ig_clip_utf8(sugg, sizeof(sugg), ig_jstr(it, "suggestion"), 360);
        ig_clip_utf8(basis, sizeof(basis), ig_jstr(it, "basis"), 300);
        if (!expl[0]) snprintf(expl, sizeof(expl), "大模型标记的语义风险（须人工复核）");
        if (!sugg[0]) snprintf(sugg, sizeof(sugg), "请人工复核并规范讯问用语与程序");
        if (!basis[0]) snprintf(basis, sizeof(basis), "具体条文请人工核对（模型未给出依据）");
        if (ig_vadd(V, cat, risk, qbuf, expl, sugg, basis, 1)) added++;
    }
    if (!summary[0] && !overall_out[0] && added == 0) return 0;
    snprintf(llm_summary, smcap, "%s", summary);
    return 1;
}

/* ================= 输出辅助 ================= */
static void ig_add_check(cJSON* arr, const char* item, int ok, const char* detail) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "item", item ? item : "");
    if (ok < 0) cJSON_AddNullToObject(o, "ok");
    else cJSON_AddBoolToObject(o, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddItemToArray(arr, o);
}

/* ================= 入口 ================= */
char* XzInterrogGuard(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* v;
    cJSON* jp;
    char case_in[136];
    char real_case[136];
    const char* req_text;
    char transcript_id[160];
    char start_raw[96];
    char end_raw[96];
    int has_start, has_end;
    int has_participants = 0, has_interrogators = 0, interrogators = 0;
    int has_recorders = 0, recorders = 0;
    int has_suspect = 0, has_minor = 0, minor_val = 0;
    int has_detained = 0, detained_val = 0;
    int has_guardian = 0, guardian_val = 0;
    int has_rights = 0, rights_val = 0;
    int has_use_ai = 0, use_ai = 1;
    int time_warn_hours = 8, time_limit_hours = 12;
    char* tr_text = NULL;
    int tr_segs = 0;
    const char* text;
    int has_text = 0;
    int duration_minutes = -1;
    char dur_note[200];
    int dur_state = -1;
    char dur_detail[360];
    int per_state = -1;
    char per_detail[240];
    int rights_state = -1;
    char rights_detail[240];
    int minor_state = -1;
    char minor_detail[300];
    int ai_enhanced = 0;
    char ai_error[700];
    char llm_summary[1400];
    char llm_overall[8];
    char risk_level[8];
    IgVList V;
    char summary[2048];
    char* result = NULL;
    int i;

    if (err && err_cap > 0) err[0] = '\0';
    memset(&V, 0, sizeof(V));
    case_in[0] = '\0';
    real_case[0] = '\0';
    req_text = "";
    transcript_id[0] = '\0';
    start_raw[0] = '\0';
    end_raw[0] = '\0';
    dur_note[0] = '\0';
    dur_detail[0] = '\0';
    per_detail[0] = '\0';
    rights_detail[0] = '\0';
    minor_detail[0] = '\0';
    ai_error[0] = '\0';
    llm_summary[0] = '\0';
    llm_overall[0] = '\0';
    snprintf(risk_level, sizeof(risk_level), "%s", IG_RISK_LOW);

    /* 1) 解析请求 */
    if (!req_json || !req_json[0]) return ig_err_json("BAD_REQUEST", "请求体为空", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return ig_err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    v = ig_get(root, "case_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "case_id 必须为字符串", err, err_cap);
        }
        ig_trim_copy(case_in, sizeof(case_in), v->valuestring, 128);
    }

    v = ig_get(root, "text");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "text 必须为字符串", err, err_cap);
        }
        req_text = v->valuestring ? v->valuestring : "";
    }

    v = ig_get(root, "transcript_id");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsString(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "transcript_id 必须为字符串", err, err_cap);
        }
        ig_trim_copy(transcript_id, sizeof(transcript_id), v->valuestring, 150);
    }

    v = ig_get(root, "start_at");
    has_start = 0;
    if (v && !cJSON_IsNull(v)) {
        if (cJSON_IsString(v) && v->valuestring) {
            ig_trim_copy(start_raw, sizeof(start_raw), v->valuestring, 80);
            has_start = start_raw[0] ? 1 : 0;
        } else if (cJSON_IsNumber(v)) {
            snprintf(start_raw, sizeof(start_raw), "%.0f", v->valuedouble);
            has_start = 1;
        } else {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "start_at 必须为字符串或数字时间戳", err, err_cap);
        }
    }
    v = ig_get(root, "end_at");
    has_end = 0;
    if (v && !cJSON_IsNull(v)) {
        if (cJSON_IsString(v) && v->valuestring) {
            ig_trim_copy(end_raw, sizeof(end_raw), v->valuestring, 80);
            has_end = end_raw[0] ? 1 : 0;
        } else if (cJSON_IsNumber(v)) {
            snprintf(end_raw, sizeof(end_raw), "%.0f", v->valuedouble);
            has_end = 1;
        } else {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "end_at 必须为字符串或数字时间戳", err, err_cap);
        }
    }

    v = ig_get(root, "rights_notified");
    if (v && !cJSON_IsNull(v)) {
        if (!ig_tri_bool(root, "rights_notified", &has_rights, &rights_val)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "rights_notified 必须为布尔值", err, err_cap);
        }
    }

    v = ig_get(root, "participants");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsObject(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "participants 必须为对象", err, err_cap);
        }
        has_participants = 1;
        jp = ig_get(v, "interrogators");
        if (jp && !cJSON_IsNull(jp)) {
            int iv = 0;
            if (!ig_parse_int(jp, &iv)) {
                cJSON_Delete(root);
                return ig_err_json("BAD_REQUEST", "participants.interrogators 必须为整数", err, err_cap);
            }
            if (iv < 0) iv = 0;
            if (iv > 9999) iv = 9999;
            has_interrogators = 1;
            interrogators = iv;
        }
        jp = ig_get(v, "recorders");
        if (jp && !cJSON_IsNull(jp)) {
            int iv = 0;
            if (!ig_parse_int(jp, &iv)) {
                cJSON_Delete(root);
                return ig_err_json("BAD_REQUEST", "participants.recorders 必须为整数", err, err_cap);
            }
            if (iv < 0) iv = 0;
            if (iv > 9999) iv = 9999;
            has_recorders = 1;
            recorders = iv;
        }
    }

    v = ig_get(root, "suspect");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsObject(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "suspect 必须为对象", err, err_cap);
        }
        has_suspect = 1;
        if (!ig_tri_bool(v, "minor", &has_minor, &minor_val) ||
            !ig_tri_bool(v, "is_detained", &has_detained, &detained_val) ||
            !ig_tri_bool(v, "guardian_present", &has_guardian, &guardian_val)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "suspect 的 minor/is_detained/guardian_present 必须为布尔值", err, err_cap);
        }
    }

    v = ig_get(root, "options");
    if (v && !cJSON_IsNull(v)) {
        if (!cJSON_IsObject(v)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "options 必须为对象", err, err_cap);
        }
        if (!ig_tri_bool(v, "use_ai", &has_use_ai, &use_ai)) {
            cJSON_Delete(root);
            return ig_err_json("BAD_REQUEST", "options.use_ai 必须为布尔值", err, err_cap);
        }
        if (!has_use_ai) use_ai = 1;
        jp = ig_get(v, "time_warn_hours");
        if (jp && !cJSON_IsNull(jp)) {
            int iv = 0;
            if (!ig_parse_int(jp, &iv)) {
                cJSON_Delete(root);
                return ig_err_json("BAD_REQUEST", "options.time_warn_hours 必须为整数", err, err_cap);
            }
            if (iv < 1) iv = 1;
            if (iv > 48) iv = 48;
            time_warn_hours = iv;
        }
        jp = ig_get(v, "time_limit_hours");
        if (jp && !cJSON_IsNull(jp)) {
            int iv = 0;
            if (!ig_parse_int(jp, &iv)) {
                cJSON_Delete(root);
                return ig_err_json("BAD_REQUEST", "options.time_limit_hours 必须为整数", err, err_cap);
            }
            if (iv < 1) iv = 1;
            if (iv > 48) iv = 48;
            time_limit_hours = iv;
        }
        if (time_limit_hours < time_warn_hours) time_limit_hours = time_warn_hours;
    }

    /* 2) 无任何输入 -> NO_INPUT */
    if (!ig_has_nonws(req_text) && !transcript_id[0] && !start_raw[0] && !end_raw[0] &&
        !has_participants && !has_suspect && !has_rights) {
        cJSON_Delete(root);
        return ig_err_json("NO_INPUT", "缺少检查输入：请提供 text/transcript_id 或讯问时长、人员、权利告知等结构化信息", err, err_cap);
    }

    /* 3) 读取转写（text 为空且提供 transcript_id 时） */
    if (!ig_has_nonws(req_text) && transcript_id[0]) {
        char tcase[136], tstart[96], tend[96], tmsg[512];
        int trc;
        trc = ig_load_transcript(transcript_id,
                                 tcase, (int)sizeof(tcase),
                                 tstart, (int)sizeof(tstart),
                                 tend, (int)sizeof(tend),
                                 &tr_text, &tr_segs, tmsg, (int)sizeof(tmsg));
        if (trc < 0) {
            cJSON_Delete(root);
            ig_vfree(&V);
            return ig_err_json("DB_UNAVAILABLE", tmsg[0] ? tmsg : "无法读取转写记录", err, err_cap);
        }
        if (trc == 0) {
            char m[260];
            snprintf(m, sizeof(m), "转写会话不存在：%s", transcript_id);
            cJSON_Delete(root);
            return ig_err_json("TRANSCRIPT_NOT_FOUND", m, err, err_cap);
        }
        if (!case_in[0] && tcase[0]) snprintf(case_in, sizeof(case_in), "%s", tcase);
        if (!start_raw[0] && tstart[0]) snprintf(start_raw, sizeof(start_raw), "%s", tstart);
        if (!end_raw[0] && tend[0]) snprintf(end_raw, sizeof(end_raw), "%s", tend);
        has_start = start_raw[0] ? 1 : 0;
        has_end = end_raw[0] ? 1 : 0;
    }
    text = (tr_text && req_text[0] == '\0' && transcript_id[0]) ? tr_text : req_text;
    has_text = ig_has_nonws(text) ? 1 : 0;

    /* 4) 案件解析（只读校验） */
    if (case_in[0]) {
        int found = 0;
        if (g_db) {
            sqlite3_stmt* st = NULL;
            DbLock();
            if (ig_table_exists_locked("cases") &&
                S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    ig_trim_copy(real_case, sizeof(real_case), ig_txt_col(st, 0), 120);
                    found = real_case[0] ? 1 : 0;
                }
                S.finalize(st);
            }
            DbUnlock();
        }
        if (g_db && !found) {
            char m[260];
            snprintf(m, sizeof(m), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
            free(tr_text);
            cJSON_Delete(root);
            return ig_err_json("CASE_NOT_FOUND", m, err, err_cap);
        }
        if (!found) snprintf(real_case, sizeof(real_case), "%s", case_in);
    }

    /* 5) 时长 */
    if (has_start && has_end) {
        char ns[24], ne[24];
        long long es = 0, ee = 0;
        int oks = ig_parse_ts(start_raw, ns, &es);
        int oke = ig_parse_ts(end_raw, ne, &ee);
        if (oks && oke && ee >= es) {
            long long diff = ee - es;
            duration_minutes = (int)((diff + 30) / 60);
            if (duration_minutes < 0) duration_minutes = 0;
        } else if (oks && oke && ee < es) {
            snprintf(dur_note, sizeof(dur_note), "结束时间早于开始时间，无法计算讯问时长，请人工核对");
        } else {
            snprintf(dur_note, sizeof(dur_note), "起止时间无法解析，无法计算讯问时长，请人工核实");
        }
    } else if (start_raw[0] || end_raw[0]) {
        snprintf(dur_note, sizeof(dur_note), "未同时提供开始与结束时间，无法计算讯问时长，请人工核实");
    } else {
        snprintf(dur_note, sizeof(dur_note), "未提供讯问起止时间，无法计算讯问时长，请人工核实");
    }

    if (duration_minutes < 0) {
        dur_state = -1;
        snprintf(dur_detail, sizeof(dur_detail), "%s", dur_note);
    } else if (duration_minutes > time_limit_hours * 60) {
        char expl[420];
        dur_state = 0;
        snprintf(dur_detail, sizeof(dur_detail), "讯问时长 %d 分钟，超过 %d 小时上限阈值", duration_minutes, time_limit_hours);
        snprintf(expl, sizeof(expl),
                 "讯问持续 %d 分钟（约 %.1f 小时），超过预设的 %d 小时上限阈值；如属传唤、拘传或被羁押人员，应特别注意法定讯问时限及饮食、休息保障。%s",
                 duration_minutes, (double)duration_minutes / 60.0, time_limit_hours,
                 (has_detained && detained_val) ? "对象处于在押/被羁押状态，还需核查提讯登记、还押时间与休息安排。" : "");
        ig_vadd(&V, IG_CAT_FATIGUE, IG_RISK_HIGH, "", expl,
                "依法及时结束讯问或办理相应审批/换押手续，安排必要的休息与饮食并记录在案",
                IG_BASIS_TIME, 0);
    } else if (duration_minutes > time_warn_hours * 60) {
        char expl[420];
        dur_state = 0;
        snprintf(dur_detail, sizeof(dur_detail), "讯问时长 %d 分钟，超过 %d 小时警醒阈值，应安排休息", duration_minutes, time_warn_hours);
        snprintf(expl, sizeof(expl),
                 "讯问持续 %d 分钟（约 %.1f 小时），超过预设的 %d 小时警醒阈值，存在疲劳审讯风险。%s",
                 duration_minutes, (double)duration_minutes / 60.0, time_warn_hours,
                 (has_detained && detained_val) ? "对象处于在押/被羁押状态，还需核查提讯登记、还押时间与休息安排。" : "");
        ig_vadd(&V, IG_CAT_FATIGUE, IG_RISK_MEDIUM, "", expl,
                "安排必要休息与饮食，避免连续疲劳讯问，并在笔录中记录休息时间",
                IG_BASIS_FATIG, 0);
    } else {
        dur_state = 1;
        snprintf(dur_detail, sizeof(dur_detail), "讯问时长 %d 分钟（约 %.1f 小时），未超过 %d 小时警醒阈值",
                 duration_minutes, (double)duration_minutes / 60.0, time_warn_hours);
    }
    /* dur_state 的 checklist.ok 语义：1=通过，0=不通过/违规，-1=信息不足待核实 */

    /* 6) 侦查人员人数 */
    if (has_interrogators) {
        if (interrogators < 2) {
            char expl[420];
            per_state = 0;
            snprintf(per_detail, sizeof(per_detail), "侦查人员 %d 人，少于法定二人要求", interrogators);
            snprintf(expl, sizeof(expl), "侦查人员人数不足：participants.interrogators=%d，少于二人；讯问时侦查人员不得少于二人", interrogators);
            ig_vadd(&V, IG_CAT_OTHER, IG_RISK_HIGH, "", expl,
                    "讯问应由不少于二名侦查人员进行，并在讯问笔录中如实记载",
                    IG_BASIS_PERSON, 0);
        } else {
            per_state = 1;
            snprintf(per_detail, sizeof(per_detail), "侦查人员 %d 人，符合不少于二人的要求", interrogators);
        }
    } else {
        per_state = -1;
        snprintf(per_detail, sizeof(per_detail), "未提供侦查人员人数，请人工核实是否不少于二人");
    }
    if (has_recorders && recorders == 0) {
        /* 仅提示，不单独作为违规（记录人员不必然是法定人数要求） */
        if (per_state == 1) {
            char t[80];
            snprintf(t, sizeof(t), "；recorders=0（记录人员请人工核实）");
            ig_sappend(per_detail, sizeof(per_detail), t);
        }
    }

    /* 7) 权利告知 */
    if (has_rights) {
        if (!rights_val) {
            rights_state = 0;
            snprintf(rights_detail, sizeof(rights_detail), "标记为未告知诉讼权利（rights_notified=false）");
            ig_vadd(&V, IG_CAT_OTHER, IG_RISK_HIGH, "",
                    "权利告知缺失：rights_notified=false，讯问时未告知犯罪嫌疑人诉讼权利",
                    "讯问开始时依法告知犯罪嫌疑人享有的诉讼权利及如实供述的法律后果，并在笔录/告知书中记录",
                    IG_BASIS_RIGHTS, 0);
        } else {
            rights_state = 1;
            snprintf(rights_detail, sizeof(rights_detail), "已标记告知诉讼权利（请核对告知书/笔录签字及同步录音录像）");
        }
    } else {
        rights_state = -1;
        snprintf(rights_detail, sizeof(rights_detail), "未提供权利告知情况，请人工核实是否依法告知并记录");
    }

    /* 8) 未成年人特别程序 */
    if (!has_suspect) {
        minor_state = -1;
        snprintf(minor_detail, sizeof(minor_detail), "未提供 suspect 信息，无法判断是否为未成年人");
    } else if (!has_minor) {
        minor_state = -1;
        snprintf(minor_detail, sizeof(minor_detail), "已提供 suspect 但未提供 minor 标记，请人工核实是否为未成年人");
    } else if (!minor_val) {
        minor_state = 1;
        snprintf(minor_detail, sizeof(minor_detail), "未标记为未成年人");
    } else {
        if (has_guardian) {
            if (guardian_val) {
                minor_state = 1;
                snprintf(minor_detail, sizeof(minor_detail), "涉案人员为未成年人，已标记法定代理人/合适成年人到场（请核对到场记录）");
            } else {
                minor_state = 0;
                snprintf(minor_detail, sizeof(minor_detail), "涉案人员为未成年人，且标记 guardian_present=false（未到场）");
                ig_vadd(&V, IG_CAT_OTHER, IG_RISK_HIGH, "",
                        "未成年人特别程序：涉案人员为未成年人（suspect.minor=true），且标记法定代理人/合适成年人未到场（guardian_present=false）",
                        "讯问未成年人时应通知其法定代理人到场；无法通知或法定代理人是共犯等情形，依法通知其他合适成年人到场并记录",
                        IG_BASIS_MINOR, 0);
            }
        } else {
            minor_state = -1;
            snprintf(minor_detail, sizeof(minor_detail), "涉案人员为未成年人，未提供法定代理人/合适成年人到场信息，须核实是否到场");
        }
    }

    /* 9) 文本规则初筛 */
    if (has_text) ig_scan_rules(text, &V);

    /* 10) 大模型语义检查（失败透明，绝不伪造） */
    if (!use_ai) {
        ai_error[0] = '\0';
    } else if (!has_text) {
        snprintf(ai_error, sizeof(ai_error), "无讯问/询问文本，跳过大模型语义检查（已执行结构化规则检查）");
    } else if (!AiHasDeepSeek()) {
        snprintf(ai_error, sizeof(ai_error), "大模型未配置：未配置 DeepSeek API Key（已返回确定性规则结果，请配置后重试）");
    } else {
        char* user_prompt = ig_build_ai_user(real_case, text, (int)strlen(text), duration_minutes,
                                             has_interrogators, interrogators,
                                             has_rights, rights_val,
                                             has_suspect, has_minor, minor_val,
                                             has_detained, detained_val, &V);
        char* model_out = (char*)malloc(IG_MODEL_OUT_CAP);
        if (!user_prompt || !model_out) {
            snprintf(ai_error, sizeof(ai_error), "内存不足，无法调用大模型（已返回确定性规则结果）");
        } else {
            char merr[600];
            int arc;
            model_out[0] = '\0';
            merr[0] = '\0';
            arc = AiJsonSimpleRoleMax("chat", real_case, IG_AI_SYS, user_prompt, 4096,
                                      model_out, IG_MODEL_OUT_CAP, merr, (int)sizeof(merr));
            if (!arc) {
                char m[420];
                ig_clip_utf8(m, sizeof(m), merr[0] ? merr : "未知错误", 360);
                snprintf(ai_error, sizeof(ai_error),
                         "调用大模型失败：%s（已返回确定性规则结果；请检查网络与模型配置后重试）", m);
            } else {
                char* cleaned = ig_strip_fence(model_out);
                if (!cleaned || !cleaned[0]) {
                    snprintf(ai_error, sizeof(ai_error), "大模型返回内容为空（已返回确定性规则结果）");
                } else {
                    cJSON* parsed = cJSON_Parse(cleaned);
                    if (!parsed || !cJSON_IsObject(parsed)) {
                        char snip[120];
                        ig_clip_utf8(snip, sizeof(snip), cleaned, 90);
                        snprintf(ai_error, sizeof(ai_error),
                                 "大模型返回内容不是合法 JSON 对象（可能被截断或格式不符），已返回确定性规则结果；返回摘要：%s",
                                 snip[0] ? snip : "（空）");
                    } else {
                        if (ig_sanitize_llm(parsed, text, &V, llm_summary, sizeof(llm_summary),
                                            llm_overall, sizeof(llm_overall))) {
                            ai_enhanced = 1;
                        } else {
                            snprintf(ai_error, sizeof(ai_error),
                                     "大模型返回 JSON 缺少有效内容（summary 为空且无可逐字核验的违规片段），已返回确定性规则结果");
                        }
                    }
                    if (parsed) cJSON_Delete(parsed);
                }
                free(cleaned);
            }
        }
        free(user_prompt);
        free(model_out);
    }

    /* 11) 文本合规 checklist、风险等级 */
    {
        int text_ok = -1;
        int text_hits = 0, rule_text_hits = 0, llm_hits = 0;
        char text_detail[300];
        for (i = 0; i < V.n; i++) {
            if (V.arr[i].from_llm) {
                text_hits++;
                llm_hits++;
            } else if (V.arr[i].quote[0]) {
                text_hits++;
                rule_text_hits++;
            }
        }
        if (!has_text) {
            text_ok = -1;
            snprintf(text_detail, sizeof(text_detail), "未提供讯问/询问文本，未进行文本合规检查");
        } else if (text_hits == 0) {
            text_ok = 1;
            if (ai_enhanced) {
                snprintf(text_detail, sizeof(text_detail),
                         "规则初筛与大模型语义检查未发现明显违规表述（关键词初筛可能漏报口语化/变相表达，须人工复核全文语境）");
            } else {
                snprintf(text_detail, sizeof(text_detail),
                         "规则初筛未发现明显违规表述（关键词初筛可能漏报口语化/变相表达；大模型语义检查未增强，须人工复核全文语境）");
            }
        } else {
            text_ok = 0;
            snprintf(text_detail, sizeof(text_detail),
                     "发现 %d 项文本风险（确定性规则 %d 项、大模型 %d 项），须人工复核语境与证据效力",
                     text_hits, rule_text_hits, llm_hits);
        }

        /* risk_level：取所有 violations 最高风险与模型 overall_risk 的较大者 */
        snprintf(risk_level, sizeof(risk_level), "%s", IG_RISK_LOW);
        for (i = 0; i < V.n; i++) {
            if (ig_risk_rank(V.arr[i].risk) > ig_risk_rank(risk_level)) {
                snprintf(risk_level, sizeof(risk_level), "%s", V.arr[i].risk);
            }
        }
        if (ai_enhanced && llm_overall[0] && ig_risk_rank(llm_overall) > ig_risk_rank(risk_level)) {
            snprintf(risk_level, sizeof(risk_level), "%s", llm_overall);
        }

        /* 12) 确定性 summary */
        {
            int ch = 0, cm = 0, cl = 0;
            char t[300];
            for (i = 0; i < V.n; i++) {
                if (!strcmp(V.arr[i].risk, IG_RISK_HIGH)) ch++;
                else if (!strcmp(V.arr[i].risk, IG_RISK_MEDIUM)) cm++;
                else cl++;
            }
            snprintf(summary, sizeof(summary),
                     "共发现 %d 项风险（high %d、medium %d、low %d），风险等级 %s。",
                     V.n, ch, cm, cl, risk_level);
            if (duration_minutes >= 0) {
                snprintf(t, sizeof(t), "讯问时长 %d 分钟；", duration_minutes);
            } else {
                snprintf(t, sizeof(t), "讯问时长不可计算；");
            }
            ig_sappend(summary, sizeof(summary), t);
            if (has_text) {
                if (tr_text && req_text[0] == '\0' && transcript_id[0]) {
                    snprintf(t, sizeof(t), "文本来源：转写会话 %s（%d 段）；", transcript_id, tr_segs);
                } else {
                    snprintf(t, sizeof(t), "文本来源：请求 text；");
                }
                ig_sappend(summary, sizeof(summary), t);
            } else {
                ig_sappend(summary, sizeof(summary), "未提供讯问/询问文本；");
            }
            ig_sappend(summary, sizeof(summary), ai_enhanced ? "已附大模型语义检查结果；" : "大模型语义检查未增强；");
            ig_sappend(summary, sizeof(summary), "人员、权利告知、未成年人程序详见 checklist。本结果仅为辅助提示，不替代法制审核，须由办案人员人工复核。");

            /* 13) 组装输出 */
            {
                cJSON* out = cJSON_CreateObject();
                cJSON* varr = cJSON_CreateArray();
                cJSON* carr = cJSON_CreateArray();
                if (!out || !varr || !carr) {
                    if (out) cJSON_Delete(out);
                    if (varr) cJSON_Delete(varr);
                    if (carr) cJSON_Delete(carr);
                    free(tr_text);
                    ig_vfree(&V);
                    cJSON_Delete(root);
                    return ig_err_json("BAD_REQUEST", "内存不足，无法构建检查结果", err, err_cap);
                }
                for (i = 0; i < V.n; i++) {
                    cJSON* o = cJSON_CreateObject();
                    char idbuf[16];
                    if (!o) continue;
                    snprintf(idbuf, sizeof(idbuf), "v%d", i + 1);
                    cJSON_AddStringToObject(o, "id", idbuf);
                    cJSON_AddStringToObject(o, "category", V.arr[i].category);
                    cJSON_AddStringToObject(o, "risk", V.arr[i].risk);
                    cJSON_AddStringToObject(o, "quote", V.arr[i].quote);
                    cJSON_AddStringToObject(o, "explanation", V.arr[i].explanation);
                    cJSON_AddStringToObject(o, "basis", V.arr[i].basis);
                    cJSON_AddStringToObject(o, "suggestion", V.arr[i].suggestion);
                    cJSON_AddStringToObject(o, "source", V.arr[i].from_llm ? "llm" : "rule");
                    cJSON_AddItemToArray(varr, o);
                }
                ig_add_check(carr, "讯问时长", dur_state, dur_detail);
                ig_add_check(carr, "侦查人员人数", per_state, per_detail);
                ig_add_check(carr, "权利告知", rights_state, rights_detail);
                ig_add_check(carr, "未成年人特别程序", minor_state, minor_detail);
                ig_add_check(carr, "讯问文本合规", text_ok, text_detail);

                cJSON_AddBoolToObject(out, "ok", 1);
                cJSON_AddStringToObject(out, "tool", "interrog_guard");
                cJSON_AddStringToObject(out, "case_id", real_case);
                if (duration_minutes >= 0) cJSON_AddNumberToObject(out, "duration_minutes", duration_minutes);
                else cJSON_AddNullToObject(out, "duration_minutes");
                cJSON_AddStringToObject(out, "risk_level", risk_level);
                cJSON_AddItemToObject(out, "violations", varr);
                cJSON_AddItemToObject(out, "checklist", carr);
                cJSON_AddStringToObject(out, "summary", summary);
                cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
                cJSON_AddStringToObject(out, "ai_error", ai_error);
                cJSON_AddStringToObject(out, "llm_summary", llm_summary);
                cJSON_AddBoolToObject(out, "requires_human_review", 1);
                result = cJSON_PrintUnformatted(out);
                cJSON_Delete(out);
            }
        }
    }

    free(tr_text);
    ig_vfree(&V);
    cJSON_Delete(root);
    if (!result) return ig_err_json("BAD_REQUEST", "检查结果序列化失败（内存不足）", err, err_cap);
    return result;
}
