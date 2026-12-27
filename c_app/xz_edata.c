/* xz_edata.c - 犀照「多源电子数据解析」（话单/账单/聊天记录/行踪文本 -> 归一记录 + 统计 + 大模型可疑点分析）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /edata/analyze -> XzEdataAnalyze（只读计算，不写 DB）
 * 入口：char* XzEdataAnalyze(const char* req_json, char* err, int err_cap);
 * 详细请求/响应/解析规则/限制/错误码见 xz_edata.h。
 *
 * 流程：
 *   1) 纯 C 宽松解析 content / files[].content（自动识别 CSV / JSON / 纯文本行；不依赖大模型），
 *      输出归一记录（type/time/from/to/amount/direction/duration/content/raw），记录上限 200，
 *      失败行/元素入 unparsed（file/line/reason/text），真实告警入 warnings。
 *   2) 确定性统计：类型分布、时间范围、去重主体、通话次数与总时长、交易笔数/总额/流入/流出、
 *      大额（amount > options.large_amount，默认 5000）与夜间（22:00-06:00）计数。
 *   3) 真实调用 AiJsonSimpleRoleMax("chat", case_id, system, user, 4096, ...)，输入记录摘要
 *      <=12000 字节（按条截断并说明）；解析失败/截断自动以 max_tokens=8192 + 压缩记录重试 1 次。
 *   4) C 侧反幻觉：model 的 record_ids 逐字命中真实记录 id 才保留（去重），无效则 record_ids 置 []；
 *      citations 按有效 record_ids 首次出现顺序回填真实记录的 type/title/snippet；
 *      risk/role 白名单归一；requires_human_review 固定 true。
 *   5) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级假装成功。
 *   6) 只读校验 case_id（存在则取真实 id/标题上下文）；DB 未就绪且未传 case_id 仍可纯解析 + 大模型分析。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；中文标点判断用 UTF-8 字符串 strstr/strcmp）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_edata.h"

/* ================= 常量 ================= */
#define MODEL_OUT_CAP        (64 * 1024)
#define MSG_CAP              1024
#define MAX_RECORDS          200
#define MAX_UNPARSED         50
#define MAX_WARNINGS         30
#define MAX_PREVIEW          50
#define MAX_SUBJECTS         100
#define MAX_SUSPICIOUS       10
#define MAX_PERSONS          10
#define MAX_SUBS_PER_ITEM    8
#define MAX_REFS_PER_ITEM    8
#define MAX_CITS             MAX_RECORDS
#define MAX_CSV_FIELDS       32
#define CSV_FIELD_CAP        512
#define LINE_BUF_CAP         4096
#define DEFAULT_LARGE_AMOUNT 5000.0
#define LLM_INPUT_BUDGET     12000
#define COMPACT_INPUT_BUDGET 6000
#define COMPACT_MAX_RECORDS  120
#define NK(a)                ((int)(sizeof(a) / sizeof((a)[0])))

#define U8_BOM       "\xEF\xBB\xBF"
#define U8_YEN       "\xC2\xA5"              /* ¥ */
#define U8_YEN_FW    "\xEF\xBF\xA5"          /* ￥ */
#define U8_COLON_FW  "\xEF\xBC\x9A"          /* ： */
#define U8_SEP_YEAR  "\xE5\xB9\xB4"          /* 年 */
#define U8_SEP_MONTH "\xE6\x9C\x88"          /* 月 */
#define U8_SEP_DAY   "\xE6\x97\xA5"          /* 日 */
#define U8_SEP_HOUR  "\xE6\x97\xB6"          /* 时 */
#define U8_SEP_MIN   "\xE5\x88\x86"          /* 分 */
#define U8_SEP_MINU  "\xE5\x88\x86\xE9\x92\x9F" /* 分钟 */
#define U8_SEP_SEC   "\xE7\xA7\x92"          /* 秒 */
#define U8_SEP_HR    "\xE5\xB0\x8F\xE6\x97\xB6" /* 小时 */
#define U8_YUAN      "\xE5\x85\x83"          /* 元 */
#define U8_KUAI      "\xE5\x9D\x97"          /* 块 */
#define U8_ROUND     "\xE5\x9C\x86"          /* 圆 */
#define U8_RMB       "\xE4\xBA\xBA\xE6\xB0\x91\xE5\xB8\x81" /* 人民币 */

static const char* const TYPE_NAMES[6] = { "call", "sms", "transaction", "chat", "location", "other" };

/* ================= 数据结构 ================= */
typedef struct {
    char id[8];
    char type[12];
    char time[32];
    char from[80];
    char to[80];
    int has_amount;
    double amount;
    char direction[8];   /* "in" | "out" | "" */
    int has_duration;
    int duration;        /* 秒 */
    char content[320];
    char raw[320];
    int has_time;
    int hour;            /* 0..23，-1 表示无明确时刻 */
} Rec;

typedef struct {
    char file[80];
    int line;
    char reason[120];
    char text[100];
} Unp;

typedef struct {
    Rec recs[MAX_RECORDS];
    int n;
    int truncated;
    int total_seen;
    Unp unparsed[MAX_UNPARSED];
    int n_unparsed;
    int unparsed_total;
    char warnings[MAX_WARNINGS][220];
    int n_warnings;
} Ctx;

typedef struct {
    int type_count[6];
    char time_from[32];
    char time_to[32];
    int has_time_range;
    char subjects[MAX_SUBJECTS][80];
    int subject_n;
    int subject_total;
    int call_count;
    int call_duration_total;
    int transaction_count;
    double transaction_total;
    double in_total;
    double out_total;
    int large_count;
    int night_count;
    double large_threshold;
} Stats;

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
    cJSON_AddStringToObject(r, "tool", "edata_analyze");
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

/* UTF-8 安全截断 + 控制字符清洗：最多写 max_bytes 字节（保证不切坏汉字） */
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

static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

static void trim_inplace(char* s) {
    size_t n, i = 0;
    if (!s) return;
    while (s[i] == ' ' || s[i] == '\t' || s[i] == '\r' || s[i] == '\n') i++;
    if (i) memmove(s, s + i, strlen(s + i) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
}

/* 去除首尾空白，UTF-8 安全截断到 max_bytes；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[1024];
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

/* 仅 ASCII 转小写（中文 UTF-8 字节原样保留，可安全用于 strstr 关键词） */
static void lower_copy(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src) return;
    while (src[i] && i + 1 < cap) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[i++] = c;
    }
    dst[i] = '\0';
}

static int ascii_word_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_';
}

/* ASCII 词边界匹配（对 lc 小写副本使用） */
static int has_word_ascii(const char* lc, const char* word) {
    size_t wl = strlen(word);
    const char* p = lc;
    if (!lc || !word || !wl) return 0;
    while ((p = strstr(p, word)) != NULL) {
        int before = (p == lc) || !ascii_word_char(p[-1]);
        int after = !ascii_word_char(p[wl]);
        if (before && after) return 1;
        p += 1;
    }
    return 0;
}

static double round2(double x) {
    if (x >= 0) return (double)((long long)(x * 100.0 + 0.5)) / 100.0;
    return -(double)((long long)(-x * 100.0 + 0.5)) / 100.0;
}

static void add_warning(Ctx* c, const char* fmt, ...) {
    va_list ap;
    if (!c || c->n_warnings >= MAX_WARNINGS) return;
    va_start(ap, fmt);
    vsnprintf(c->warnings[c->n_warnings], sizeof(c->warnings[0]), fmt, ap);
    va_end(ap);
    c->warnings[c->n_warnings][sizeof(c->warnings[0]) - 1] = '\0';
    c->n_warnings++;
}

static void unparsed_add(Ctx* c, const char* file, int line, const char* reason, const char* text) {
    Unp* u;
    c->unparsed_total++;
    if (c->n_unparsed >= MAX_UNPARSED) return;
    u = &c->unparsed[c->n_unparsed++];
    clip_utf8(u->file, sizeof(u->file), file ? file : "", 60);
    u->line = line;
    clip_utf8(u->reason, sizeof(u->reason), reason ? reason : "", 100);
    clip_utf8(u->text, sizeof(u->text), text ? text : "", 80);
}

/* ================= 时间解析 ================= */
static int parse_uint_digits(const char* p, int maxd, int* val, int* used) {
    int n = 0, v = 0;
    while (n < maxd && p[n] >= '0' && p[n] <= '9') { v = v * 10 + (p[n] - '0'); n++; }
    if (n == 0) return 0;
    *val = v; *used = n; return 1;
}

/* 在 s 起始处尝试解析日期时间，成功写出 "YYYY-MM-DD HH:MM:SS" 并返回已消费字节数；失败返回 0 */
static int parse_time_at(const char* s, char* out, int out_cap, int* has_clock, int* hour) {
    int y = 0, mo = 0, d = 0, used = 0, pos = 0;
    int hh = 0, mi = 0, ss = 0, clk = 0;
    if (!s) return 0;
    if (!parse_uint_digits(s, 4, &y, &used) || used != 4) return 0;
    pos = 4;
    if (strncmp(s + pos, U8_SEP_YEAR, 3) == 0) pos += 3;
    else if (s[pos] == '-' || s[pos] == '/' || s[pos] == '.') pos++;
    else return 0;
    if (!parse_uint_digits(s + pos, 2, &mo, &used)) return 0;
    pos += used;
    if (strncmp(s + pos, U8_SEP_MONTH, 3) == 0) pos += 3;
    else if (s[pos] == '-' || s[pos] == '/' || s[pos] == '.') pos++;
    else return 0;
    if (!parse_uint_digits(s + pos, 2, &d, &used)) return 0;
    pos += used;
    if (strncmp(s + pos, U8_SEP_DAY, 3) == 0) pos += 3;
    if (y < 1900 || y > 2199 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
    /* 可选时间部分 */
    {
        const char* q = s + pos;
        int save = pos;
        int qp = 0;
        while (q[0] == ' ' || q[0] == '\t') q++;
        if (q[0] == 'T' || q[0] == 't') q++;
        if (q[0] >= '0' && q[0] <= '9') {
            if (parse_uint_digits(q, 2, &hh, &used)) {
                qp = used;
                if (q[qp] == ':') qp++;
                else if (strncmp(q + qp, U8_SEP_HOUR, 3) == 0) qp += 3;
                else qp = -1;
                if (qp >= 0 && parse_uint_digits(q + qp, 2, &mi, &used)) {
                    qp += used;
                    if (q[qp] == ':') {
                        qp++;
                        if (parse_uint_digits(q + qp, 2, &ss, &used)) qp += used;
                    } else if (strncmp(q + qp, U8_SEP_MIN, 3) == 0) {
                        qp += 3;
                        if (parse_uint_digits(q + qp, 2, &ss, &used)) qp += used;
                    }
                    if (hh >= 0 && hh <= 23 && mi >= 0 && mi <= 59 && ss >= 0 && ss <= 59) {
                        clk = 1;
                        pos = save + (int)(q - (s + save)) + qp;
                    }
                }
            }
        }
    }
    snprintf(out, (size_t)out_cap, "%04d-%02d-%02d %02d:%02d:%02d", y, mo, d, clk ? hh : 0, clk ? mi : 0, clk ? ss : 0);
    if (has_clock) *has_clock = clk;
    if (hour) *hour = clk ? hh : -1;
    return pos > 0 ? pos : 1;
}

/* 在 raw 中寻找首个可归一的时间片段；成功返回 1 */
static int normalize_time(const char* raw, char* out, int out_cap, int* has_clock, int* hour) {
    int i = 0;
    if (!raw || !raw[0]) return 0;
    while (raw[i]) {
        if (raw[i] >= '0' && raw[i] <= '9' && (i == 0 || !(raw[i - 1] >= '0' && raw[i - 1] <= '9'))) {
            char buf[32];
            int clk = 0, h = -1;
            if (parse_time_at(raw + i, buf, (int)sizeof(buf), &clk, &h)) {
                snprintf(out, (size_t)out_cap, "%s", buf);
                if (has_clock) *has_clock = clk;
                if (hour) *hour = h;
                return 1;
            }
        }
        i++;
    }
    return 0;
}

/* ================= 数值/金额/时长解析 ================= */
/* 解析数字 token（允许千分位逗号与一个小数点），返回 1 并输出消费字节数 */
static int parse_number_token(const char* p, double* out, int* used) {
    int i = 0, digits = 0, dots = 0;
    char buf[64];
    int j = 0;
    while (p[i]) {
        char c = p[i];
        if (c >= '0' && c <= '9') { if (j < 60) buf[j++] = c; digits++; i++; }
        else if (c == ',' && p[i + 1] >= '0' && p[i + 1] <= '9') { i++; }
        else if (c == '.' && dots == 0) { if (j < 60) buf[j++] = '.'; dots++; i++; }
        else break;
    }
    if (!digits) return 0;
    buf[j] = '\0';
    *out = strtod(buf, NULL);
    if (used) *used = i;
    return 1;
}

/* 金额字符串 -> double（去掉空白、千分位、货币/单位符号；支持正负号和小数） */
static int parse_amount_str(const char* s, double* out) {
    char buf[128];
    int j = 0, i = 0;
    if (!s) return 0;
    while (s[i] && j < (int)sizeof(buf) - 1) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == ',') { i++; continue; }
        if (strncmp(s + i, U8_YEN, 2) == 0) { i += 2; continue; }
        if (strncmp(s + i, U8_YEN_FW, 3) == 0) { i += 3; continue; }
        if (strncmp(s + i, U8_RMB, 9) == 0) { i += 9; continue; }
        if (strncmp(s + i, U8_YUAN, 3) == 0 || strncmp(s + i, U8_KUAI, 3) == 0 || strncmp(s + i, U8_ROUND, 3) == 0) { i += 3; continue; }
        buf[j++] = (char)c;
        i++;
    }
    buf[j] = '\0';
    if (!j) return 0;
    {
        int k = 0, digits = 0, dots = 0;
        if (buf[k] == '+' || buf[k] == '-') k++;
        for (; buf[k]; k++) {
            if (buf[k] >= '0' && buf[k] <= '9') digits++;
            else if (buf[k] == '.' && dots == 0) dots++;
            else return 0;
        }
        if (!digits) return 0;
    }
    {
        double v = strtod(buf, NULL);
        if (v != v || v > 1e14 || v < -1e14) return 0;
        *out = v;
        return 1;
    }
}

/* 解析时长：支持 "320"、"5分钟"、"1小时20分"、"5分30秒"、"90秒"、"00:05:30"、"05:30"；
 * is_min=1 表示无单位数字按分钟；require_unit=1 表示必须带中文/字母单位（纯文本行用）。 */
static int parse_duration_from(const char* s, int is_min, int require_unit, int* sec, int* used) {
    const char* p = s;
    int total = 0, got = 0;
    if (!s || !s[0]) return 0;
    /* 冒号格式（仅非 require_unit）：HH:MM:SS 或 MM:SS */
    if (!require_unit && p[0] >= '0' && p[0] <= '9') {
        const char* q = p;
        int parts[3] = { 0, 0, 0 }, np = 0, colon = 0;
        while (*q && ((*q >= '0' && *q <= '9') || *q == ':')) {
            if (*q == ':') { colon = 1; q++; continue; }
            {
                int v = 0;
                while (*q >= '0' && *q <= '9') { v = v * 10 + (*q - '0'); q++; }
                if (np < 3) parts[np++] = v;
            }
        }
        if (colon && np >= 2 && (q == p || *q == '\0' || *q == ' ' || *q == '\t')) {
            if (np == 2) total = parts[0] * 60 + parts[1];
            else total = parts[0] * 3600 + parts[1] * 60 + parts[2];
            *sec = total;
            if (used) *used = (int)(q - p);
            return 1;
        }
    }
    while (*p) {
        if (*p >= '0' && *p <= '9') {
            double v = 0;
            int u = 0, mult = 0;
            if (!parse_number_token(p, &v, &u)) break;
            p += u;
            while (*p == ' ' || *p == '\t') p++;
            if (strncmp(p, U8_SEP_HR, 6) == 0) { mult = 3600; p += 6; }
            else if (p[0] == 'h' || p[0] == 'H') { mult = 3600; p++; }
            else if (strncmp(p, U8_SEP_MINU, 6) == 0) { mult = 60; p += 6; }
            else if (strncmp(p, U8_SEP_MIN, 3) == 0) { mult = 60; p += 3; }
            else if (strncmp(p, "min", 3) == 0) { mult = 60; p += 3; }
            else if (p[0] == 'm' || p[0] == 'M') { mult = 60; p++; }
            else if (strncmp(p, U8_SEP_SEC, 3) == 0) { mult = 1; p += 3; }
            else if (strncmp(p, "sec", 3) == 0) { mult = 1; p += 3; }
            else if (p[0] == 's' || p[0] == 'S') { mult = 1; p++; }
            else {
                if (require_unit) continue;
                mult = is_min ? 60 : 1;
            }
            if (v < 0) v = 0;
            total += (int)(v * (double)mult + 0.5);
            got = 1;
        } else {
            p++;
        }
    }
    if (!got) return 0;
    if (total < 0) total = 0;
    if (total > 86400 * 30) total = 86400 * 30;
    *sec = total;
    if (used) *used = (int)(p - s);
    return 1;
}

/* ================= 关键词/类型/方向 ================= */
static const char* detect_type_text(const char* lc) {
    if (strstr(lc, "通话") || strstr(lc, "主叫") || strstr(lc, "被叫") || strstr(lc, "来电") || strstr(lc, "去电")
        || strstr(lc, "呼入") || strstr(lc, "呼出") || strstr(lc, "电话") || strstr(lc, "拨打")
        || has_word_ascii(lc, "call") || has_word_ascii(lc, "cdr")) return "call";
    if (strstr(lc, "短信") || strstr(lc, "彩信") || has_word_ascii(lc, "sms")) return "sms";
    if (strstr(lc, "转账") || strstr(lc, "汇款") || strstr(lc, "交易") || strstr(lc, "消费") || strstr(lc, "支付")
        || strstr(lc, "收款") || strstr(lc, "付款") || strstr(lc, "转入") || strstr(lc, "转出")
        || strstr(lc, "收入") || strstr(lc, "支出") || strstr(lc, "入账") || strstr(lc, "出账")
        || strstr(lc, "流水") || has_word_ascii(lc, "transaction") || has_word_ascii(lc, "transfer")
        || has_word_ascii(lc, "payment")) return "transaction";
    if (strstr(lc, "消息") || strstr(lc, "聊天") || strstr(lc, "微信") || has_word_ascii(lc, "qq")
        || has_word_ascii(lc, "chat") || has_word_ascii(lc, "message")) return "chat";
    if (strstr(lc, "行踪") || strstr(lc, "定位") || strstr(lc, "位置") || strstr(lc, "轨迹") || strstr(lc, "地点")
        || strstr(lc, "卡口") || has_word_ascii(lc, "location") || has_word_ascii(lc, "gps")) return "location";
    return NULL;
}

/* 形如 "张三: 文本" / "张三：文本" 的聊天行（冒号不与数字相邻，排除时间 21:00） */
static int looks_like_chat_line(const char* s) {
    int i = 0;
    while (s[i]) {
        if (strncmp(s + i, U8_COLON_FW, 3) == 0) {
            int pre = i, post = i + 3;
            return pre >= 1 && pre <= 40 && s[post] != 0;
        }
        if (s[i] == ':') {
            int prev_d = (i > 0 && s[i - 1] >= '0' && s[i - 1] <= '9');
            int next_d = (s[i + 1] >= '0' && s[i + 1] <= '9');
            if (!prev_d && !next_d) {
                int pre = i;
                if (pre >= 1 && pre <= 40 && s[i + 1] != 0) {
                    if (!(pre >= 4 && (strncmp(s + pre - 4, "http", 4) == 0 || strncmp(s + pre - 4, "HTTP", 4) == 0))) return 1;
                }
            }
        }
        i++;
    }
    return 0;
}

static const char* detect_direction(const char* s) {
    char lc[1024];
    if (!s || !s[0]) return "";
    lower_copy(lc, sizeof(lc), s);
    if (strstr(lc, "收入") || strstr(lc, "转入") || strstr(lc, "入账") || strstr(lc, "到账") || strstr(lc, "收到")
        || strstr(lc, "收款") || strstr(lc, "贷方") || strstr(lc, "贷记")
        || has_word_ascii(lc, "credit") || has_word_ascii(lc, "in")) return "in";
    if (strstr(lc, "支出") || strstr(lc, "转出") || strstr(lc, "出账") || strstr(lc, "付款") || strstr(lc, "支付")
        || strstr(lc, "消费") || strstr(lc, "提现") || strstr(lc, "转给") || strstr(lc, "借方") || strstr(lc, "借记")
        || has_word_ascii(lc, "debit") || has_word_ascii(lc, "out")) return "out";
    return "";
}

/* src_hint: 1 话单 2 银行流水 3 聊天 4 行踪 */
static int detect_src_hint(const char* s) {
    char lc[512];
    if (!s || !s[0]) return 0;
    lower_copy(lc, sizeof(lc), s);
    if (strstr(lc, "话单") || strstr(lc, "通话") || strstr(lc, "电信") || strstr(lc, "联通") || strstr(lc, "移动")
        || has_word_ascii(lc, "cdr") || has_word_ascii(lc, "call")) return 1;
    if (strstr(lc, "银行") || strstr(lc, "流水") || strstr(lc, "账单") || strstr(lc, "交易") || strstr(lc, "支付")
        || strstr(lc, "明细") || has_word_ascii(lc, "bank") || has_word_ascii(lc, "trans")) return 2;
    if (strstr(lc, "聊天") || strstr(lc, "微信") || strstr(lc, "消息") || has_word_ascii(lc, "chat")
        || has_word_ascii(lc, "wechat") || has_word_ascii(lc, "qq")) return 3;
    if (strstr(lc, "行踪") || strstr(lc, "轨迹") || strstr(lc, "定位") || strstr(lc, "位置")
        || has_word_ascii(lc, "location") || has_word_ascii(lc, "gps") || has_word_ascii(lc, "track")) return 4;
    return 0;
}

static const char* detect_type(const char* type_raw, const char* text, int src_hint,
                               int has_amount, int has_duration, int has_location, int allow_chat_colon) {
    char lc[512];
    const char* t;
    if (type_raw && type_raw[0]) {
        lower_copy(lc, sizeof(lc), type_raw);
        t = detect_type_text(lc);
        if (t) return t;
    }
    if (src_hint == 1) return "call";
    if (src_hint == 2) return "transaction";
    if (src_hint == 3) return "chat";
    if (src_hint == 4) return "location";
    if (text && text[0]) {
        lower_copy(lc, sizeof(lc), text);
        t = detect_type_text(lc);
        if (t) return t;
        if (allow_chat_colon && looks_like_chat_line(text)) return "chat";
    }
    if (has_location) return "location";
    if (has_amount) return "transaction";
    if (has_duration) return "call";
    return "other";
}

/* ================= CSV 表头与切分 ================= */
enum { FH_NONE = 0, FH_TIME, FH_FROM, FH_TO, FH_AMOUNT, FH_TYPE, FH_DIR, FH_DURATION, FH_CONTENT, FH_LOCATION, FH_IDENTITY };

static int classify_header(const char* h) {
    char lc[256];
    lower_copy(lc, sizeof(lc), h);
    if (!lc[0]) return FH_NONE;
    if (strstr(lc, "对方") || strstr(lc, "被叫") || strstr(lc, "收款") || strstr(lc, "对手")
        || has_word_ascii(lc, "to") || has_word_ascii(lc, "target") || has_word_ascii(lc, "receiver")
        || has_word_ascii(lc, "callee") || has_word_ascii(lc, "dst")) return FH_TO;
    if (strstr(lc, "主叫") || strstr(lc, "付款") || strstr(lc, "发起") || strstr(lc, "本方") || strstr(lc, "转出方")
        || has_word_ascii(lc, "from") || has_word_ascii(lc, "sender") || has_word_ascii(lc, "caller")
        || has_word_ascii(lc, "src")) return FH_FROM;
    if (strstr(lc, "时间") || strstr(lc, "日期") || strstr(lc, "time") || strstr(lc, "date")
        || has_word_ascii(lc, "ts") || has_word_ascii(lc, "at")) return FH_TIME;
    if (strstr(lc, "金额") || strstr(lc, "发生额") || strstr(lc, "交易额") || strstr(lc, "数额")
        || strstr(lc, "amount") || strstr(lc, "money") || has_word_ascii(lc, "value")) return FH_AMOUNT;
    if (strstr(lc, "类型") || strstr(lc, "类别") || strstr(lc, "业务") || strstr(lc, "type") || has_word_ascii(lc, "kind")) return FH_TYPE;
    if (strstr(lc, "方向") || strstr(lc, "收支") || strstr(lc, "借贷") || strstr(lc, "debit") || strstr(lc, "credit")) return FH_DIR;
    if (strstr(lc, "时长") || strstr(lc, "duration")) return FH_DURATION;
    if (strstr(lc, "地点") || strstr(lc, "位置") || strstr(lc, "地址") || strstr(lc, "place")
        || strstr(lc, "location") || strstr(lc, "address")) return FH_LOCATION;
    if (strstr(lc, "内容") || strstr(lc, "摘要") || strstr(lc, "描述") || strstr(lc, "备注") || strstr(lc, "说明")
        || strstr(lc, "正文") || strstr(lc, "description") || strstr(lc, "summary") || strstr(lc, "content")
        || strstr(lc, "remark") || strstr(lc, "message") || has_word_ascii(lc, "msg") || has_word_ascii(lc, "note")) return FH_CONTENT;
    if (strstr(lc, "号码") || strstr(lc, "账号") || strstr(lc, "账户") || strstr(lc, "卡号") || strstr(lc, "姓名")
        || strstr(lc, "用户") || strstr(lc, "机主") || strstr(lc, "name") || strstr(lc, "account")
        || strstr(lc, "phone") || strstr(lc, "mobile")) return FH_IDENTITY;
    return FH_NONE;
}

static int split_csv_line(const char* line, char sep, char fields[][CSV_FIELD_CAP], int max_fields) {
    int n = 0;
    const char* p = line;
    if (!line) return 0;
    while (n < max_fields) {
        int j = 0;
        if (*p == '"') {
            p++;
            while (*p) {
                if (*p == '"') {
                    if (p[1] == '"') { if (j < CSV_FIELD_CAP - 1) fields[n][j++] = '"'; p += 2; continue; }
                    p++;
                    break;
                }
                if (j < CSV_FIELD_CAP - 1) fields[n][j++] = *p;
                p++;
            }
            while (*p && *p != sep) p++;
        } else {
            while (*p && *p != sep) {
                if (j < CSV_FIELD_CAP - 1) fields[n][j++] = *p;
                p++;
            }
        }
        fields[n][j] = '\0';
        trim_inplace(fields[n]);
        n++;
        if (*p == sep) { p++; continue; }
        break;
    }
    return n;
}

/* 读一行（自动去 \r）；返回 1 表示读到一行，0 到末尾。*truncated 标记该行超过 cap 被截断 */
static int next_line(const char** pp, char* buf, int cap, int* truncated) {
    const char* p = *pp;
    int j = 0;
    *truncated = 0;
    if (!p || !*p) return 0;
    while (*p && *p != '\n') {
        if (j < cap - 1) buf[j++] = *p;
        else *truncated = 1;
        p++;
    }
    if (*p == '\n') p++;
    buf[j] = '\0';
    if (j > 0 && buf[j - 1] == '\r') buf[j - 1] = '\0';
    *pp = p;
    return 1;
}

/* ================= 记录构造/收尾 ================= */
static void rec_finalize(Rec* r) {
    char tmp[400];
    char tb[32];
    int clk = 0, hr = -1;
    int i;
    if (r->time[0]) {
        if (normalize_time(r->time, tb, (int)sizeof(tb), &clk, &hr)) {
            snprintf(r->time, sizeof(r->time), "%s", tb);
            r->has_time = 1;
            r->hour = clk ? hr : -1;
        } else {
            clip_utf8(tmp, sizeof(tmp), r->time, 29);
            trim_inplace(tmp);
            snprintf(r->time, sizeof(r->time), "%s", tmp);
            r->has_time = 0;
            r->hour = -1;
        }
    } else {
        r->has_time = 0;
        r->hour = -1;
    }
    clip_utf8(tmp, sizeof(tmp), r->from, 60); trim_inplace(tmp); snprintf(r->from, sizeof(r->from), "%s", tmp);
    clip_utf8(tmp, sizeof(tmp), r->to, 60); trim_inplace(tmp); snprintf(r->to, sizeof(r->to), "%s", tmp);
    clip_utf8(tmp, sizeof(tmp), r->content, 290); trim_inplace(tmp); snprintf(r->content, sizeof(r->content), "%s", tmp);
    if (!r->raw[0] && r->content[0]) snprintf(r->raw, sizeof(r->raw), "%s", r->content);
    clip_utf8(tmp, sizeof(tmp), r->raw, 290); trim_inplace(tmp); snprintf(r->raw, sizeof(r->raw), "%s", tmp);
    {
        int ok = 0;
        for (i = 0; i < 6; i++) if (strcmp(r->type, TYPE_NAMES[i]) == 0) { ok = 1; break; }
        if (!ok) snprintf(r->type, sizeof(r->type), "%s", "other");
    }
    if (strcmp(r->direction, "in") != 0 && strcmp(r->direction, "out") != 0) r->direction[0] = '\0';
    if (r->has_amount) {
        if (r->amount < 0) {
            r->amount = -r->amount;
            if (!r->direction[0]) snprintf(r->direction, sizeof(r->direction), "%s", "out");
        }
        r->amount = round2(r->amount);
    } else {
        r->amount = 0;
    }
    if (r->has_duration) {
        if (r->duration < 0) r->duration = 0;
    } else {
        r->duration = 0;
    }
}

static void ctx_add_rec(Ctx* c, Rec* r) {
    rec_finalize(r);
    if (c->n >= MAX_RECORDS) {
        c->truncated = 1;
        c->total_seen++;
        return;
    }
    c->recs[c->n] = *r;
    snprintf(c->recs[c->n].id, sizeof(c->recs[c->n].id), "r%d", c->n + 1);
    c->n++;
    c->total_seen++;
}

/* ================= 纯文本行解析 ================= */
static int is_han_lead(unsigned char c) { return c >= 0xE4 && c <= 0xE9; }

static int han_len_at(const unsigned char* p) {
    if (is_han_lead(p[0]) && p[1] && p[2] && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) return 3;
    return 0;
}

static int has_text_chars(const char* s) {
    int i = 0;
    while (s[i]) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) return 1;
        if (is_han_lead(c)) return 1;
        i++;
    }
    return 0;
}

static const char* const SPLIT_KWS[] = {
    "通话", "主叫", "被叫", "来电", "去电", "呼入", "呼出", "电话", "拨打", "短信", "彩信",
    "转账", "汇款", "交易", "消费", "支付", "收款", "付款", "转入", "转出", "收入", "支出", "入账", "出账", "流水",
    "消息", "聊天", "微信", "行踪", "定位", "位置", "轨迹", "地点", "备注", "内容", "金额", "分钟", "小时", "时间", "日期",
    "记录", "对方", "号码", "账号", "姓名", "账户", "卡号", "银行", "然后", "以及", "我们", "他们", "这个", "那个",
    "已经", "可以", "但是", "因为", "所以", "如果", "表示", "认为", "没有", "不是", "就是", "什么", "怎么", "为什么",
    "上午", "下午", "晚上", "凌晨", "昨天", "今天", "明天", "小时", "分钟"
};

static int keyword_len_at(const char* p, int remain) {
    int i, best = 0;
    for (i = 0; i < NK(SPLIT_KWS); i++) {
        int l = (int)strlen(SPLIT_KWS[i]);
        if (l <= remain && strncmp(p, SPLIT_KWS[i], (size_t)l) == 0 && l > best) best = l;
    }
    return best;
}

static int is_stopword(const char* s) {
    int i;
    for (i = 0; i < NK(SPLIT_KWS); i++) if (strcmp(s, SPLIT_KWS[i]) == 0) return 1;
    return 0;
}

typedef struct {
    char id[64];
    int pos;
} Ident;

static void ident_try_add(Ident* out, int* n, int max, int pos, const char* s, int len) {
    char tmp[32];
    if (*n >= max || len <= 0 || len >= (int)sizeof(tmp)) return;
    memcpy(tmp, s, (size_t)len);
    tmp[len] = '\0';
    if (is_stopword(tmp)) return;
    {
        int i;
        for (i = 0; i < *n; i++) if (strcmp(out[i].id, tmp) == 0) return;
    }
    snprintf(out[*n].id, sizeof(out[*n].id), "%s", tmp);
    out[*n].pos = pos;
    (*n)++;
}

static int extract_identities(const char* line, Ident* out, int max) {
    int n = 0, i = 0;
    /* 11 位手机号 */
    while (line[i] && n < max) {
        if (line[i] >= '0' && line[i] <= '9' && (i == 0 || !(line[i - 1] >= '0' && line[i - 1] <= '9'))) {
            int j = i;
            while (line[j] >= '0' && line[j] <= '9') j++;
            if (j - i == 11 && line[i] == '1' && line[i + 1] >= '3' && line[i + 1] <= '9') {
                ident_try_add(out, &n, max, i, line + i, 11);
            }
            i = j;
            continue;
        }
        i++;
    }
    /* 2~4 个连续汉字（按关键词切分并排除停用词） */
    i = 0;
    while (line[i] && n < max) {
        int l = han_len_at((const unsigned char*)(line + i));
        if (l == 3) {
            int start = i, end = i;
            int seg, p;
            while (line[end]) {
                int l2 = han_len_at((const unsigned char*)(line + end));
                if (l2 == 3) end += 3;
                else break;
            }
            seg = start;
            p = start;
            while (p < end) {
                int mlen = keyword_len_at(line + p, end - p);
                if (mlen > 0) {
                    int sl = p - seg;
                    if (sl >= 6 && sl <= 12) ident_try_add(out, &n, max, seg, line + seg, sl);
                    p += mlen;
                    seg = p;
                } else {
                    p += 3;
                }
            }
            if (end - seg >= 6 && end - seg <= 12) ident_try_add(out, &n, max, seg, line + seg, end - seg);
            i = end;
            continue;
        }
        i += (l == 3) ? 3 : 1;
    }
    /* 按出现位置排序（插入排序） */
    for (i = 1; i < n; i++) {
        Ident key = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].pos > key.pos) { out[j + 1] = out[j]; j--; }
        out[j + 1] = key;
    }
    return n;
}

/* 跳过空白/标点/货币符号后解析金额 */
static int try_amount_after(const char* r, double* v, int* used) {
    int k = 0;
    for (;;) {
        char c = r[k];
        if (c == ' ' || c == '\t' || c == ':' || c == '=' || c == '$') { k++; continue; }
        if (strncmp(r + k, U8_COLON_FW, 3) == 0) { k += 3; continue; }
        if (strncmp(r + k, U8_YEN, 2) == 0) { k += 2; continue; }
        if (strncmp(r + k, U8_YEN_FW, 3) == 0) { k += 3; continue; }
        if (strncmp(r + k, U8_RMB, 9) == 0) { k += 9; continue; }
        if (strncmp(r + k, "\xE4\xB8\xBA", 3) == 0) { k += 3; continue; } /* 为 */
        break;
    }
    {
        int sign = 1;
        double vv = 0;
        int u = 0;
        if (r[k] == '-') { sign = -1; k++; }
        else if (r[k] == '+') k++;
        if (!parse_number_token(r + k, &vv, &u)) return 0;
        k += u;
        if (r[k] >= '0' && r[k] <= '9') return 0;
        *v = sign * vv;
        if (used) *used = k;
        return 1;
    }
}

static int find_amount_in_line(const char* line, double* out) {
    static const char* const AKWS[] = {
        "转账", "汇款", "金额", "支付", "消费", "收款", "收入", "支出", "转入", "转出", "付款", "转给", "提现", "到账"
    };
    int i = 0;
    while (line[i]) {
        int k, hit = 0;
        for (k = 0; k < NK(AKWS); k++) {
            int m = (int)strlen(AKWS[k]);
            if (strncmp(line + i, AKWS[k], (size_t)m) == 0) {
                double v = 0;
                int u = 0;
                if (try_amount_after(line + i + m, &v, &u)) { *out = v; return 1; }
                hit = 1;
            }
        }
        if (!hit) {
            if (strncmp(line + i, U8_YEN, 2) == 0 || strncmp(line + i, U8_YEN_FW, 3) == 0) {
                int skip = (strncmp(line + i, U8_YEN, 2) == 0) ? 2 : 3;
                double v = 0;
                int u = 0;
                if (try_amount_after(line + i + skip, &v, &u)) { *out = v; return 1; }
            }
            if (line[i] >= '0' && line[i] <= '9' && (i == 0 || !(line[i - 1] >= '0' && line[i - 1] <= '9'))) {
                double v = 0;
                int u = 0;
                if (parse_number_token(line + i, &v, &u)) {
                    const char* q = line + i + u;
                    while (*q == ' ' || *q == '\t') q++;
                    if (strncmp(q, U8_YUAN, 3) == 0 || strncmp(q, U8_KUAI, 3) == 0 || strncmp(q, U8_ROUND, 3) == 0) {
                        *out = v;
                        return 1;
                    }
                }
            }
        }
        i++;
    }
    return 0;
}

/* 首个非时间冒号之后的文本；无则返回 NULL */
static const char* content_after_colon(const char* line) {
    int i = 0;
    while (line[i]) {
        if (strncmp(line + i, U8_COLON_FW, 3) == 0) return line + i + 3;
        if (line[i] == ':') {
            int pd = (i > 0 && line[i - 1] >= '0' && line[i - 1] <= '9');
            int nd = (line[i + 1] >= '0' && line[i + 1] <= '9');
            if (!pd && !nd) return line + i + 1;
        }
        i++;
    }
    return NULL;
}

static void parse_text_one(Ctx* c, const char* file, const char* rawline, int line_no, int src_hint) {
    char line[LINE_BUF_CAP];
    Rec r;
    char tbuf[32];
    int clk = 0, hr = -1;
    Ident ids[8];
    int n_ids, i;
    const char* after;
    double amt = 0;
    int dur = 0;

    if (!trim_copy(line, sizeof(line), rawline, 1500)) return; /* 空行：忽略 */
    if (!has_text_chars(line)) {
        unparsed_add(c, file, line_no, "无可识别内容（仅符号或过短）", line);
        return;
    }
    memset(&r, 0, sizeof(r));
    r.hour = -1;

    if (normalize_time(line, tbuf, (int)sizeof(tbuf), &clk, &hr)) {
        snprintf(r.time, sizeof(r.time), "%s", tbuf);
        r.has_time = 1;
        r.hour = clk ? hr : -1;
    } else {
        clip_utf8(r.time, sizeof(r.time), line, 29);
        trim_inplace(r.time);
    }
    if (find_amount_in_line(line, &amt)) { r.has_amount = 1; r.amount = amt; }
    if (parse_duration_from(line, 0, 1, &dur, NULL)) { r.has_duration = 1; r.duration = dur; }

    after = content_after_colon(line);
    /* 身份识别只扫描冒号前的抬头部分（聊天的正文里常含普通名词，避免误当姓名） */
    if (after && (after - line) > 0) {
        char prefix[LINE_BUF_CAP];
        int plen = (int)(after - line);
        if (plen >= (int)sizeof(prefix)) plen = (int)sizeof(prefix) - 1;
        memcpy(prefix, line, (size_t)plen);
        prefix[plen] = '\0';
        n_ids = extract_identities(prefix, ids, 8);
    } else {
        n_ids = extract_identities(line, ids, 8);
    }
    if (n_ids > 0) {
        clip_utf8(r.from, sizeof(r.from), ids[0].id, 60);
        for (i = 1; i < n_ids; i++) {
            if (strcmp(ids[i].id, ids[0].id) != 0) {
                clip_utf8(r.to, sizeof(r.to), ids[i].id, 60);
                break;
            }
        }
    }
    if (after) trim_copy(r.content, sizeof(r.content), after, 280);
    if (!r.content[0]) clip_utf8(r.content, sizeof(r.content), line, 280);

    snprintf(r.type, sizeof(r.type), "%s",
             detect_type(NULL, line, src_hint, r.has_amount, r.has_duration, 0, 1));
    if (strcmp(r.type, "transaction") == 0) {
        const char* dd = detect_direction(line);
        snprintf(r.direction, sizeof(r.direction), "%s", dd);
    }
    clip_utf8(r.raw, sizeof(r.raw), line, 290);
    ctx_add_rec(c, &r);
}

static void parse_text_lines(Ctx* c, const char* file, const char* content, int src_hint) {
    const char* p = content;
    char line[LINE_BUF_CAP];
    int line_no = 0;
    int warned_long = 0;
    while (*p) {
        int trunc = 0;
        if (!next_line(&p, line, (int)sizeof(line), &trunc)) break;
        line_no++;
        if (line_no == 1 && strncmp(line, U8_BOM, 3) == 0) memmove(line, line + 3, strlen(line + 3) + 1);
        if (trunc && !warned_long) {
            add_warning(c, "存在过长行（超过 %d 字节）已截断解析：%s", LINE_BUF_CAP - 1, file);
            warned_long = 1;
        }
        parse_text_one(c, file, line, line_no, src_hint);
    }
}

/* ================= CSV 解析 ================= */
static int parse_csv(Ctx* c, const char* file, const char* content, int src_hint) {
    const char* p = content;
    char line[LINE_BUF_CAP];
    char header[MAX_CSV_FIELDS][CSV_FIELD_CAP];
    char fields[MAX_CSV_FIELDS][CSV_FIELD_CAP];
    int line_no = 0, i;
    char sep = ',';
    int header_n = 0;
    int col_time = -1, col_from = -1, col_to = -1, col_amount = -1, col_type = -1;
    int col_dir = -1, col_dur = -1, col_content = -1, col_loc = -1;
    int mapped = 0, dur_min = 0, warned_long = 0, first = 1;
    int found_hdr = 0;

    /* 找到表头行（首个非空行） */
    while (*p) {
        int trunc = 0;
        if (!next_line(&p, line, (int)sizeof(line), &trunc)) break;
        line_no++;
        if (first) {
            first = 0;
            if (strncmp(line, U8_BOM, 3) == 0) memmove(line, line + 3, strlen(line + 3) + 1);
        }
        trim_inplace(line);
        if (!line[0]) continue;
        found_hdr = 1;
        break;
    }
    if (!found_hdr) return 0;

    /* 选择分隔符 */
    {
        int nc = 0, nt = 0, ns = 0, inq = 0;
        for (i = 0; line[i]; i++) {
            char ch = line[i];
            if (ch == '"') { inq = !inq; continue; }
            if (inq) continue;
            if (ch == ',') nc++;
            else if (ch == '\t') nt++;
            else if (ch == ';') ns++;
        }
        if (nt >= nc && nt >= ns && nt > 0) sep = '\t';
        else if (nc >= ns && nc > 0) sep = ',';
        else if (ns > 0) sep = ';';
        else return 0;
    }
    header_n = split_csv_line(line, sep, header, MAX_CSV_FIELDS);
    if (header_n < 2) return 0;
    for (i = 0; i < header_n; i++) {
        int fh = classify_header(header[i]);
        if (fh == FH_TIME && col_time < 0) { col_time = i; mapped++; }
        else if (fh == FH_FROM && col_from < 0) { col_from = i; mapped++; }
        else if (fh == FH_TO && col_to < 0) { col_to = i; mapped++; }
        else if (fh == FH_AMOUNT && col_amount < 0) { col_amount = i; mapped++; }
        else if (fh == FH_TYPE && col_type < 0) { col_type = i; mapped++; }
        else if (fh == FH_DIR && col_dir < 0) { col_dir = i; mapped++; }
        else if (fh == FH_DURATION && col_dur < 0) {
            char hlc[128];
            col_dur = i;
            mapped++;
            lower_copy(hlc, sizeof(hlc), header[i]);
            if (strstr(hlc, "分") || has_word_ascii(hlc, "min")) dur_min = 1;
        }
        else if (fh == FH_CONTENT && col_content < 0) { col_content = i; mapped++; }
        else if (fh == FH_LOCATION && col_loc < 0) { col_loc = i; mapped++; }
        else if (fh == FH_IDENTITY) {
            if (col_from < 0) { col_from = i; mapped++; }
            else if (col_to < 0) { col_to = i; mapped++; }
        }
    }
    if (mapped < 1) return 0;

    /* 数据行 */
    while (*p) {
        int trunc = 0, cnt, j, any = 0, has_loc = 0;
        Rec r;
        if (!next_line(&p, line, (int)sizeof(line), &trunc)) break;
        line_no++;
        if (trunc && !warned_long) {
            add_warning(c, "存在过长行（超过 %d 字节）已截断解析：%s", LINE_BUF_CAP - 1, file);
            warned_long = 1;
        }
        trim_inplace(line);
        if (!line[0]) continue;
        cnt = split_csv_line(line, sep, fields, MAX_CSV_FIELDS);
        if (cnt != header_n) {
            unparsed_add(c, file, line_no, "列数与表头不一致", line);
            continue;
        }
        for (j = 0; j < cnt; j++) if (fields[j][0]) { any = 1; break; }
        if (!any) continue;
        memset(&r, 0, sizeof(r));
        r.hour = -1;
        if (col_time >= 0 && fields[col_time][0]) clip_utf8(r.time, sizeof(r.time), fields[col_time], 29);
        if (col_from >= 0 && fields[col_from][0]) clip_utf8(r.from, sizeof(r.from), fields[col_from], 60);
        if (col_to >= 0 && fields[col_to][0]) clip_utf8(r.to, sizeof(r.to), fields[col_to], 60);
        if (col_amount >= 0 && fields[col_amount][0]) {
            double v = 0;
            if (parse_amount_str(fields[col_amount], &v)) { r.has_amount = 1; r.amount = v; }
        }
        if (col_dur >= 0 && fields[col_dur][0]) {
            int sec = 0;
            if (parse_duration_from(fields[col_dur], dur_min, 0, &sec, NULL)) { r.has_duration = 1; r.duration = sec; }
        }
        if (col_content >= 0 && fields[col_content][0]) clip_utf8(r.content, sizeof(r.content), fields[col_content], 280);
        if (col_loc >= 0 && fields[col_loc][0]) {
            has_loc = 1;
            if (!r.content[0]) clip_utf8(r.content, sizeof(r.content), fields[col_loc], 280);
        }
        {
            const char* type_raw = (col_type >= 0) ? fields[col_type] : "";
            const char* dir_raw = (col_dir >= 0) ? fields[col_dir] : "";
            snprintf(r.type, sizeof(r.type), "%s",
                     detect_type(type_raw, r.content, src_hint, r.has_amount, r.has_duration, has_loc, 0));
            if (strcmp(r.type, "transaction") == 0) {
                const char* dd = detect_direction(dir_raw);
                if (!dd[0]) dd = detect_direction(type_raw);
                if (!dd[0] && r.has_amount && r.content[0]) dd = detect_direction(r.content);
                snprintf(r.direction, sizeof(r.direction), "%s", dd);
            }
        }
        if (!r.time[0] && !r.from[0] && !r.to[0] && !r.has_amount && !r.has_duration && !r.content[0]) {
            unparsed_add(c, file, line_no, "已映射列均为空，无法识别字段", line);
            continue;
        }
        clip_utf8(r.raw, sizeof(r.raw), line, 290);
        ctx_add_rec(c, &r);
    }
    return 1;
}

/* ================= JSON 解析 ================= */
static const char* const J_TIME[] = { "time", "timestamp", "ts", "date", "datetime", "交易时间", "通话时间", "发生时间", "时间", "日期", "at", "time_str" };
static const char* const J_FROM[] = { "from", "sender", "caller", "from_no", "from_name", "主叫", "主叫号码", "付款方", "付款人", "号码", "账号", "姓名", "name", "account", "phone", "用户" };
static const char* const J_TO[] = { "to", "receiver", "callee", "target", "to_no", "to_name", "被叫", "被叫号码", "收款方", "收款人", "对方", "对方号码", "对方账号" };
static const char* const J_AMOUNT[] = { "amount", "money", "value", "金额", "交易金额", "发生额", "数额" };
static const char* const J_TYPE[] = { "type", "kind", "类型", "业务类型", "交易类型" };
static const char* const J_CONTENT[] = { "content", "text", "message", "msg", "description", "summary", "remark", "note", "摘要", "内容", "备注", "说明", "描述" };
static const char* const J_LOCATION[] = { "location", "place", "address", "地点", "位置", "地址" };
static const char* const J_DURATION[] = { "duration", "duration_sec", "duration_min", "时长", "通话时长" };
static const char* const J_DIRECTION[] = { "direction", "dir", "收支", "方向", "借贷" };

static cJSON* jget_any(cJSON* o, const char* const* keys, int nk, const char** matched_key) {
    int i;
    for (i = 0; i < nk; i++) {
        cJSON* v = obj_get(o, keys[i]);
        if (v && !cJSON_IsNull(v)) {
            if (matched_key) *matched_key = keys[i];
            return v;
        }
    }
    return NULL;
}

static int jval_to_str(cJSON* v, char* out, int cap) {
    if (!v || cap <= 0) return 0;
    if (cJSON_IsString(v) && v->valuestring) return trim_copy(out, (size_t)cap, v->valuestring, (size_t)cap - 1);
    if (cJSON_IsNumber(v)) { snprintf(out, (size_t)cap, "%.15g", v->valuedouble); return out[0] ? 1 : 0; }
    if (cJSON_IsBool(v)) { snprintf(out, (size_t)cap, "%s", cJSON_IsTrue(v) ? "true" : "false"); return 1; }
    return 0;
}

static int jget_str(cJSON* o, const char* const* keys, int nk, char* out, int cap, const char** matched) {
    const char* mk = NULL;
    cJSON* v = jget_any(o, keys, nk, &mk);
    if (!v) return 0;
    if (matched) *matched = mk;
    return jval_to_str(v, out, cap);
}

static int jget_amount(cJSON* o, const char* const* keys, int nk, double* out) {
    cJSON* v = jget_any(o, keys, nk, NULL);
    if (!v) return 0;
    if (cJSON_IsNumber(v)) { *out = v->valuedouble; return 1; }
    if (cJSON_IsString(v) && v->valuestring) return parse_amount_str(v->valuestring, out);
    return 0;
}

static int jget_duration(cJSON* o, int* sec_out) {
    const char* mk = NULL;
    cJSON* v = jget_any(o, J_DURATION, NK(J_DURATION), &mk);
    char buf[64];
    int is_min = 0, sec = 0;
    if (!v) return 0;
    if (mk) {
        char lc[64];
        lower_copy(lc, sizeof(lc), mk);
        if (strstr(lc, "min") || strstr(lc, "分")) is_min = 1;
    }
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        sec = (int)((is_min ? d * 60.0 : d) + 0.5);
        if (sec < 0) sec = 0;
        *sec_out = sec;
        return 1;
    }
    if (!jval_to_str(v, buf, (int)sizeof(buf))) return 0;
    if (parse_duration_from(buf, is_min, 0, &sec, NULL)) { *sec_out = sec; return 1; }
    return 0;
}

static void parse_json_element(Ctx* c, const char* file, cJSON* elem, int idx, int src_hint) {
    Rec r;
    char buf[512], tbuf[256], lbuf[512], dbuf[64];
    double amt = 0;
    int dur = 0, has_type = 0, has_content = 0, has_loc = 0;
    if (cJSON_IsString(elem) && elem->valuestring) {
        parse_text_one(c, file, elem->valuestring, idx, src_hint);
        return;
    }
    if (!cJSON_IsObject(elem)) {
        unparsed_add(c, file, idx, "JSON 元素不是对象或字符串", "");
        return;
    }
    memset(&r, 0, sizeof(r));
    r.hour = -1;
    if (jget_str(elem, J_TIME, NK(J_TIME), buf, (int)sizeof(buf), NULL)) clip_utf8(r.time, sizeof(r.time), buf, 29);
    if (jget_str(elem, J_FROM, NK(J_FROM), buf, (int)sizeof(buf), NULL)) clip_utf8(r.from, sizeof(r.from), buf, 60);
    if (jget_str(elem, J_TO, NK(J_TO), buf, (int)sizeof(buf), NULL)) clip_utf8(r.to, sizeof(r.to), buf, 60);
    if (jget_amount(elem, J_AMOUNT, NK(J_AMOUNT), &amt)) { r.has_amount = 1; r.amount = amt; }
    if (jget_duration(elem, &dur)) { r.has_duration = 1; r.duration = dur; }
    tbuf[0] = 0;
    has_type = jget_str(elem, J_TYPE, NK(J_TYPE), tbuf, (int)sizeof(tbuf), NULL);
    has_content = jget_str(elem, J_CONTENT, NK(J_CONTENT), r.content, (int)sizeof(r.content), NULL);
    lbuf[0] = 0;
    has_loc = jget_str(elem, J_LOCATION, NK(J_LOCATION), lbuf, (int)sizeof(lbuf), NULL);
    if (has_loc && !r.content[0]) clip_utf8(r.content, sizeof(r.content), lbuf, 280);
    dbuf[0] = 0;
    jget_str(elem, J_DIRECTION, NK(J_DIRECTION), dbuf, (int)sizeof(dbuf), NULL);

    if (!has_type && !has_content && !has_loc && !r.time[0] && !r.from[0] && !r.to[0] && !r.has_amount && !r.has_duration) {
        unparsed_add(c, file, idx, "JSON 对象缺少可识别字段", "");
        return;
    }
    snprintf(r.type, sizeof(r.type), "%s",
             detect_type(has_type ? tbuf : NULL, has_loc ? lbuf : (r.content[0] ? r.content : ""),
                         src_hint, r.has_amount, r.has_duration, has_loc, 1));
    if (strcmp(r.type, "transaction") == 0) {
        const char* dd = detect_direction(dbuf);
        if (!dd[0]) dd = detect_direction(has_type ? tbuf : "");
        if (!dd[0] && r.has_amount && r.content[0]) dd = detect_direction(r.content);
        snprintf(r.direction, sizeof(r.direction), "%s", dd);
    }
    {
        char* raw = cJSON_PrintUnformatted(elem);
        if (raw) {
            clip_utf8(r.raw, sizeof(r.raw), raw, 290);
            free(raw);
        }
    }
    ctx_add_rec(c, &r);
}

static int looks_like_record_obj(cJSON* root) {
    return jget_any(root, J_TIME, NK(J_TIME), NULL) || jget_any(root, J_FROM, NK(J_FROM), NULL)
        || jget_any(root, J_TO, NK(J_TO), NULL) || jget_any(root, J_AMOUNT, NK(J_AMOUNT), NULL)
        || jget_any(root, J_TYPE, NK(J_TYPE), NULL) || jget_any(root, J_CONTENT, NK(J_CONTENT), NULL);
}

static int parse_json(Ctx* c, const char* file, const char* content, int src_hint) {
    cJSON* root = cJSON_Parse(content);
    int i, cnt;
    if (!root) return 0;
    if (cJSON_IsArray(root)) {
        cnt = cJSON_GetArraySize(root);
        if (cnt == 0) add_warning(c, "JSON 数组为空：%s", file);
        for (i = 0; i < cnt; i++) parse_json_element(c, file, cJSON_GetArrayItem(root, i), i + 2, src_hint);
    } else if (cJSON_IsObject(root)) {
        static const char* const AKEYS[] = { "records", "data", "items", "list", "messages", "rows" };
        cJSON* arr = NULL;
        for (i = 0; i < NK(AKEYS); i++) {
            cJSON* v = obj_get(root, AKEYS[i]);
            if (v && cJSON_IsArray(v)) { arr = v; break; }
        }
        if (arr) {
            cnt = cJSON_GetArraySize(arr);
            if (cnt == 0) add_warning(c, "JSON 记录数组为空：%s", file);
            for (i = 0; i < cnt; i++) parse_json_element(c, file, cJSON_GetArrayItem(arr, i), i + 2, src_hint);
        } else if (looks_like_record_obj(root)) {
            parse_json_element(c, file, root, 1, src_hint);
        } else {
            unparsed_add(c, file, 1, "JSON 对象未包含 records 数组或记录字段", "");
            add_warning(c, "JSON 结构未识别（缺少 records/data/items/list/messages 数组）：%s", file);
        }
    } else {
        unparsed_add(c, file, 1, "JSON 顶层不是对象或数组", "");
    }
    cJSON_Delete(root);
    return 1;
}

/* ================= 内容块分发（fmt: 0 auto 1 csv 2 json 3 text） ================= */
static void parse_chunk(Ctx* c, const char* file, const char* content, int fmt, int src_hint) {
    const char* p = content;
    if (!content) return;
    if (strncmp(p, U8_BOM, 3) == 0) p += 3;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (!*p) return;
    if (fmt == 2) {
        if (!parse_json(c, file, p, src_hint)) {
            unparsed_add(c, file, 1, "JSON 解析失败", p);
            add_warning(c, "JSON 解析失败：%s", file);
        }
        return;
    }
    if (fmt == 3) { parse_text_lines(c, file, p, src_hint); return; }
    if (fmt == 1) {
        if (!parse_csv(c, file, p, src_hint)) {
            add_warning(c, "CSV 表头未能识别，已按纯文本解析：%s", file);
            parse_text_lines(c, file, p, src_hint);
        }
        return;
    }
    if (*p == '[' || *p == '{') {
        if (parse_json(c, file, p, src_hint)) return;
        add_warning(c, "JSON 解析失败，已按纯文本解析：%s", file);
        parse_text_lines(c, file, p, src_hint);
        return;
    }
    if (parse_csv(c, file, p, src_hint)) return;
    parse_text_lines(c, file, p, src_hint);
}

/* ================= 确定性统计 ================= */
static int type_index(const char* t) {
    if (strcmp(t, "call") == 0) return 0;
    if (strcmp(t, "sms") == 0) return 1;
    if (strcmp(t, "transaction") == 0) return 2;
    if (strcmp(t, "chat") == 0) return 3;
    if (strcmp(t, "location") == 0) return 4;
    return 5;
}

static void stats_add_subject(Stats* st, const char* s) {
    int i;
    if (!s || !s[0]) return;
    for (i = 0; i < st->subject_n; i++) if (strcmp(st->subjects[i], s) == 0) return;
    st->subject_total++;
    if (st->subject_n < MAX_SUBJECTS) {
        snprintf(st->subjects[st->subject_n], sizeof(st->subjects[0]), "%s", s);
        st->subject_n++;
    }
}

static void compute_stats(const Ctx* c, Stats* st, double large_threshold) {
    int i;
    memset(st, 0, sizeof(*st));
    st->large_threshold = large_threshold;
    for (i = 0; i < c->n; i++) {
        const Rec* r = &c->recs[i];
        st->type_count[type_index(r->type)]++;
        if (r->has_time) {
            if (!st->has_time_range) {
                snprintf(st->time_from, sizeof(st->time_from), "%s", r->time);
                snprintf(st->time_to, sizeof(st->time_to), "%s", r->time);
                st->has_time_range = 1;
            } else {
                if (strcmp(r->time, st->time_from) < 0) snprintf(st->time_from, sizeof(st->time_from), "%s", r->time);
                if (strcmp(r->time, st->time_to) > 0) snprintf(st->time_to, sizeof(st->time_to), "%s", r->time);
            }
            if (r->hour >= 22 || (r->hour >= 0 && r->hour < 6)) st->night_count++;
        }
        if (r->from[0]) stats_add_subject(st, r->from);
        if (r->to[0]) stats_add_subject(st, r->to);
        if (strcmp(r->type, "call") == 0) {
            st->call_count++;
            if (r->has_duration) st->call_duration_total += r->duration;
        }
        if (strcmp(r->type, "transaction") == 0) {
            st->transaction_count++;
            if (r->has_amount) {
                double a = r->amount < 0 ? -r->amount : r->amount;
                st->transaction_total += a;
                if (strcmp(r->direction, "in") == 0) st->in_total += a;
                else if (strcmp(r->direction, "out") == 0) st->out_total += a;
                if (a > large_threshold) st->large_count++;
            }
        }
    }
    st->transaction_total = round2(st->transaction_total);
    st->in_total = round2(st->in_total);
    st->out_total = round2(st->out_total);
}

static cJSON* stats_to_json(const Stats* st) {
    cJSON* o = cJSON_CreateObject();
    cJSON* tr;
    cJSON* subj;
    int i;
    if (!o) return NULL;
    tr = cJSON_CreateObject();
    if (tr) {
        cJSON_AddStringToObject(tr, "from", st->has_time_range ? st->time_from : "");
        cJSON_AddStringToObject(tr, "to", st->has_time_range ? st->time_to : "");
        cJSON_AddItemToObject(o, "time_range", tr);
    }
    subj = cJSON_CreateArray();
    if (subj) {
        for (i = 0; i < st->subject_n; i++) {
            cJSON* s = cJSON_CreateString(st->subjects[i]);
            if (s) cJSON_AddItemToArray(subj, s);
        }
        cJSON_AddItemToObject(o, "subjects", subj);
    }
    cJSON_AddNumberToObject(o, "subject_count", st->subject_total);
    cJSON_AddNumberToObject(o, "call_count", st->call_count);
    cJSON_AddNumberToObject(o, "call_duration_total", st->call_duration_total);
    cJSON_AddNumberToObject(o, "transaction_count", st->transaction_count);
    cJSON_AddNumberToObject(o, "transaction_total", st->transaction_total);
    cJSON_AddNumberToObject(o, "in_total", st->in_total);
    cJSON_AddNumberToObject(o, "out_total", st->out_total);
    cJSON_AddNumberToObject(o, "large_count", st->large_count);
    cJSON_AddNumberToObject(o, "large_threshold", st->large_threshold);
    cJSON_AddNumberToObject(o, "night_count", st->night_count);
    return o;
}

static cJSON* stats_to_prompt_json(const Ctx* c, const Stats* st) {
    cJSON* o = cJSON_CreateObject();
    cJSON* rt;
    cJSON* tr;
    cJSON* subj;
    int i;
    if (!o) return NULL;
    cJSON_AddNumberToObject(o, "record_count", c->n);
    cJSON_AddNumberToObject(o, "unparsed_count", c->unparsed_total);
    rt = cJSON_CreateObject();
    if (rt) {
        for (i = 0; i < 6; i++) cJSON_AddNumberToObject(rt, TYPE_NAMES[i], st->type_count[i]);
        cJSON_AddItemToObject(o, "record_types", rt);
    }
    tr = cJSON_CreateObject();
    if (tr) {
        cJSON_AddStringToObject(tr, "from", st->has_time_range ? st->time_from : "");
        cJSON_AddStringToObject(tr, "to", st->has_time_range ? st->time_to : "");
        cJSON_AddItemToObject(o, "time_range", tr);
    }
    cJSON_AddNumberToObject(o, "subject_count", st->subject_total);
    subj = cJSON_CreateArray();
    if (subj) {
        for (i = 0; i < st->subject_n && i < 20; i++) {
            cJSON* s = cJSON_CreateString(st->subjects[i]);
            if (s) cJSON_AddItemToArray(subj, s);
        }
        cJSON_AddItemToObject(o, "subjects_sample", subj);
    }
    cJSON_AddNumberToObject(o, "call_count", st->call_count);
    cJSON_AddNumberToObject(o, "call_duration_total", st->call_duration_total);
    cJSON_AddNumberToObject(o, "transaction_count", st->transaction_count);
    cJSON_AddNumberToObject(o, "transaction_total", st->transaction_total);
    cJSON_AddNumberToObject(o, "in_total", st->in_total);
    cJSON_AddNumberToObject(o, "out_total", st->out_total);
    cJSON_AddNumberToObject(o, "large_count", st->large_count);
    cJSON_AddNumberToObject(o, "large_threshold", st->large_threshold);
    cJSON_AddNumberToObject(o, "night_count", st->night_count);
    return o;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」电子数据分析助手（仅作办案辅助，须人工复核）。\n"
    "你会收到从电子数据（话单/银行流水/聊天记录/行踪等）中由程序规则解析出的归一记录 records，以及确定性统计 stats。\n"
    "每条记录有唯一 id（如 r1）、type（call/sms/transaction/chat/location/other）、time、from、to、amount（金额，可为 null）、"
    "direction（in/out，可空）、duration（秒，可为 null）、content。\n"
    "请只依据 records 与 stats 中的真实数据，识别可疑点并归纳涉及人员。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头；总输出控制在 1800 字符以内。\n"
    "- schema："
    "{\"suspicious\":[{\"type\":\"可疑类型（如：深夜频繁通话/大额异常转账/涉案人员资金往来/删除聊天记录等）\","
    "\"subjects\":[\"涉及人员/号码/账户\"],\"description\":\"具体说明(120字内)\","
    "\"record_ids\":[\"r1\",\"r2\"],\"risk\":\"high|medium|low\",\"suggestion\":\"核查建议(80字内)\"}],"
    "\"persons\":[{\"name\":\"姓名或号码\",\"role\":\"嫌疑人|同伙|关联人|未知\",\"summary\":\"角色说明(60字内)\"}],"
    "\"summary\":\"一句话总体判断(80字内)\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造 records 中不存在的记录、时间、金额、人物或事实；候选数据中没有的写“待核实”。\n"
    "- suspicious[].record_ids 只能逐字复制 records 中出现的 id（如 r1），严禁编造或改写 id；找不到关联记录时用空数组 []。\n"
    "- 不得作定罪、量刑、情绪测谎等结论，只客观指出数据异常并给出核查建议。\n"
    "- suspicious 最多 8 条，按 risk 从高到低排列；persons 最多 10 条；subjects 与 record_ids 每项最多 8 个。\n"
    "- 若 records 较少或被截断，就如实基于已给记录分析，不要补全猜测。\n"
    "- 除 record_ids、字段名与枚举值（type/risk/role）外全部用中文。\n";

/* 构造模型输入（JSON 字符串，malloc）：base + 记录摘要 <= budget 字节，按条截断并说明 */
static char* build_user_prompt(const char* case_id, const char* case_title, const char* source,
                               const Ctx* c, const Stats* st, int compact) {
    cJSON* u = cJSON_CreateObject();
    cJSON* stj;
    cJSON* arr;
    char* s;
    char* base;
    int base_len = 0, budget, used = 0, included = 0, truncated = 0, i;
    int content_cap = compact ? 28 : 60;
    if (!u) return NULL;
    if (case_id && case_id[0]) cJSON_AddStringToObject(u, "case_id", case_id);
    if (case_title && case_title[0]) cJSON_AddStringToObject(u, "case_title", case_title);
    if (source && source[0]) cJSON_AddStringToObject(u, "source", source);
    stj = stats_to_prompt_json(c, st);
    if (stj) cJSON_AddItemToObject(u, "stats", stj);
    base = cJSON_PrintUnformatted(u);
    base_len = base ? (int)strlen(base) : 0;
    if (base) free(base);
    budget = (compact ? COMPACT_INPUT_BUDGET : LLM_INPUT_BUDGET) - base_len - 256;

    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "records", arr);
    for (i = 0; i < c->n; i++) {
        const Rec* r = &c->recs[i];
        cJSON* it = cJSON_CreateObject();
        char* its;
        int cost;
        char fb[80], tb[80], cb[160];
        if (!it) { truncated = 1; break; }
        cJSON_AddStringToObject(it, "id", r->id);
        cJSON_AddStringToObject(it, "type", r->type);
        if (r->time[0]) cJSON_AddStringToObject(it, "time", r->time);
        clip_utf8(fb, sizeof(fb), r->from, compact ? 32 : 48);
        if (fb[0]) cJSON_AddStringToObject(it, "from", fb);
        clip_utf8(tb, sizeof(tb), r->to, compact ? 32 : 48);
        if (tb[0]) cJSON_AddStringToObject(it, "to", tb);
        if (r->has_amount) cJSON_AddNumberToObject(it, "amount", r->amount);
        if (r->direction[0]) cJSON_AddStringToObject(it, "direction", r->direction);
        if (r->has_duration) cJSON_AddNumberToObject(it, "duration", r->duration);
        clip_utf8(cb, sizeof(cb), r->content, (size_t)content_cap);
        if (cb[0]) cJSON_AddStringToObject(it, "content", cb);
        its = cJSON_PrintUnformatted(it);
        cost = its ? (int)strlen(its) + 1 : 64;
        if (its) free(its);
        if (used + cost > budget || (compact && included >= COMPACT_MAX_RECORDS)) {
            cJSON_Delete(it);
            truncated = 1;
            break;
        }
        cJSON_AddItemToArray(arr, it);
        used += cost;
        included++;
    }
    cJSON_AddNumberToObject(u, "records_total", c->n);
    cJSON_AddNumberToObject(u, "records_included", included);
    cJSON_AddBoolToObject(u, "records_truncated", truncated ? 1 : 0);
    if (truncated) {
        char note[240];
        snprintf(note, sizeof(note), "输入预算限制：records 仅包含前 %d 条（共 %d 条），其余记录未发送给模型；请只基于已给记录分析。",
                 included, c->n);
        cJSON_AddStringToObject(u, "truncation_note", note);
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

/* ================= 模型输出清洗/校验 ================= */
static char* trim_ws_ptr(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

static char* strip_code_fence(char* s) {
    char* p = trim_ws_ptr(s);
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p = p + 3;
        p = trim_ws_ptr(p);
        {
            size_t n = strlen(p);
            if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
                p[n - 3] = '\0';
                p = trim_ws_ptr(p);
            } else {
                char* last = NULL;
                char* q = p;
                while ((q = strstr(q, "```")) != NULL) { last = q; q += 3; }
                if (last) { *last = '\0'; p = trim_ws_ptr(p); }
            }
        }
    }
    return p;
}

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

static int find_rec(const Ctx* c, const char* id) {
    int i;
    if (!id || !id[0]) return -1;
    for (i = 0; i < c->n; i++) if (strcmp(c->recs[i].id, id) == 0) return i;
    return -1;
}

static void cite_note(int idx, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= MAX_RECORDS) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < MAX_CITS) cite_order[(*cite_n)++] = idx;
}

static void norm_risk(const char* raw, char* out, int cap) {
    char t[64], lc[64];
    if (!trim_copy(t, sizeof(t), raw, 48)) { snprintf(out, (size_t)cap, "medium"); return; }
    lower_copy(lc, sizeof(lc), t);
    if (strstr(lc, "high") || strstr(lc, "critical") || strstr(lc, "urgent") || strstr(t, "高")) snprintf(out, (size_t)cap, "high");
    else if (strstr(lc, "low") || strstr(t, "低")) snprintf(out, (size_t)cap, "low");
    else snprintf(out, (size_t)cap, "medium");
}

static void norm_role(const char* raw, char* out, int cap) {
    char t[64];
    if (!trim_copy(t, sizeof(t), raw, 48)) { snprintf(out, (size_t)cap, "未知"); return; }
    if (strstr(t, "嫌疑") || strstr(t, "主犯") || strstr(t, "suspect")) snprintf(out, (size_t)cap, "嫌疑人");
    else if (strstr(t, "同伙") || strstr(t, "共犯") || strstr(t, "同案") || strstr(t, "accomplice") || strstr(t, "partner")) snprintf(out, (size_t)cap, "同伙");
    else if (strstr(t, "关联") || strstr(t, "关系") || strstr(t, "证人") || strstr(t, "被害") || strstr(t, "related") || strstr(t, "witness") || strstr(t, "associate")) snprintf(out, (size_t)cap, "关联人");
    else snprintf(out, (size_t)cap, "未知");
}

static void rec_digest(const Rec* r, char* out, int cap) {
    if (r->content[0]) { clip_utf8(out, (size_t)cap, r->content, (size_t)cap - 1); return; }
    if (r->raw[0]) { clip_utf8(out, (size_t)cap, r->raw, (size_t)cap - 1); return; }
    {
        char buf[400];
        buf[0] = '\0';
        if (r->time[0]) { sappend(buf, sizeof(buf), r->time); sappend(buf, sizeof(buf), " "); }
        sappend(buf, sizeof(buf), r->type);
        if (r->from[0]) { sappend(buf, sizeof(buf), " "); sappend(buf, sizeof(buf), r->from); }
        if (r->to[0]) { sappend(buf, sizeof(buf), " -> "); sappend(buf, sizeof(buf), r->to); }
        if (r->has_amount) {
            char ab[40];
            snprintf(ab, sizeof(ab), " %.2f", r->amount);
            sappend(buf, sizeof(buf), ab);
        }
        clip_utf8(out, (size_t)cap, buf, (size_t)cap - 1);
    }
}

/* 收集字符串数组（支持字符串数组 / 单个字符串 / 对象内 name|subject|label），去重、截断 */
static void collect_strings(cJSON* arr, cJSON* out, int max_n, int cap, int dedupe) {
    int cnt, k, added = 0;
    if (!arr) return;
    if (cJSON_IsString(arr)) { cnt = 1; }
    else if (cJSON_IsArray(arr)) { cnt = cJSON_GetArraySize(arr); }
    else return;
    for (k = 0; k < cnt && added < max_n; k++) {
        cJSON* v = cJSON_IsString(arr) ? arr : cJSON_GetArrayItem(arr, k);
        const char* s = NULL;
        char buf[256];
        if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
        else if (cJSON_IsObject(v)) {
            s = jstr(v, "name");
            if (!s[0]) s = jstr(v, "subject");
            if (!s[0]) s = jstr(v, "label");
        }
        if (!s || !s[0]) continue;
        if (!trim_copy(buf, sizeof(buf), s, (size_t)cap)) continue;
        if (dedupe) {
            int d, dup = 0;
            int on = cJSON_GetArraySize(out);
            for (d = 0; d < on; d++) {
                cJSON* e = cJSON_GetArrayItem(out, d);
                if (e && e->valuestring && strcmp(e->valuestring, buf) == 0) { dup = 1; break; }
            }
            if (dup) continue;
        }
        {
            cJSON* ns = cJSON_CreateString(buf);
            if (ns) { cJSON_AddItemToArray(out, ns); added++; }
        }
    }
}

/* 收集 record_ids（反幻觉：只保留真实记录池中的 id，去重，并登记 citations 顺序） */
static int collect_record_ids(cJSON* arr, const Ctx* c, cJSON* out_ids, int max_n,
                              int* cite_used, int* cite_order, int* cite_n) {
    int cnt, k, added = 0;
    if (!arr) return 0;
    if (cJSON_IsString(arr)) cnt = 1;
    else if (cJSON_IsArray(arr)) cnt = cJSON_GetArraySize(arr);
    else return 0;
    for (k = 0; k < cnt && added < max_n; k++) {
        cJSON* v = cJSON_IsString(arr) ? arr : cJSON_GetArrayItem(arr, k);
        const char* s = NULL;
        char buf[32];
        int idx, d, dup = 0;
        if (cJSON_IsString(v) && v->valuestring) s = v->valuestring;
        else if (cJSON_IsObject(v)) {
            s = jstr(v, "record_id");
            if (!s[0]) s = jstr(v, "id");
            if (!s[0]) s = jstr(v, "record");
        }
        if (!s || !s[0]) continue;
        if (!trim_copy(buf, sizeof(buf), s, 24)) continue;
        idx = find_rec(c, buf);
        if (idx < 0) continue; /* 反幻觉：编造/改写 id 剔除 */
        {
            int on = cJSON_GetArraySize(out_ids);
            for (d = 0; d < on; d++) {
                cJSON* e = cJSON_GetArrayItem(out_ids, d);
                if (e && e->valuestring && strcmp(e->valuestring, buf) == 0) { dup = 1; break; }
            }
        }
        if (dup) continue;
        {
            cJSON* ns = cJSON_CreateString(c->recs[idx].id);
            if (ns) {
                cJSON_AddItemToArray(out_ids, ns);
                added++;
                cite_note(idx, cite_used, cite_order, cite_n);
            }
        }
    }
    return added;
}

/* 校验并组装 AI 部分（suspicious/persons/summary/citations）。
 * 返回 NULL 且 *had_content==0 表示模型对象中没有任何可用字段；OOM 也返回 NULL 且 had_content==0。 */
static cJSON* build_ai_part(const Ctx* c, cJSON* model, int* had_content) {
    cJSON* out = NULL;
    cJSON* susp = NULL;
    cJSON* persons = NULL;
    cJSON* cits = NULL;
    int cite_used[MAX_RECORDS];
    int cite_order[MAX_RECORDS];
    int cite_n = 0;
    char summary[500];
    cJSON* ja;
    int cnt, i, added;

    if (had_content) *had_content = 0;
    memset(cite_used, 0, sizeof(cite_used));
    memset(cite_order, 0, sizeof(cite_order));
    summary[0] = '\0';
    trim_copy(summary, sizeof(summary), jstr(model, "summary"), 400);

    susp = cJSON_CreateArray();
    persons = cJSON_CreateArray();
    cits = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!susp || !persons || !cits || !out) goto cleanup;

    /* ---- suspicious ---- */
    ja = obj_get(model, "suspicious");
    cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    added = 0;
    for (i = 0; i < cnt && added < MAX_SUSPICIOUS; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char type_buf[200], desc[700], risk[16], sug[600];
        const char* raw;
        cJSON* jsubs;
        cJSON* jids;
        cJSON* o;
        cJSON* rids;
        if (!it || !cJSON_IsObject(it)) continue;
        raw = jstr(it, "type");
        if (!raw[0]) raw = jstr(it, "name");
        if (!raw[0]) raw = jstr(it, "title");
        if (!trim_copy(type_buf, sizeof(type_buf), raw, 120)) continue;
        raw = jstr(it, "description");
        if (!raw[0]) raw = jstr(it, "detail");
        if (!raw[0]) raw = jstr(it, "reason");
        if (!raw[0]) raw = jstr(it, "text");
        if (!trim_copy(desc, sizeof(desc), raw, 400)) continue;
        norm_risk(jstr(it, "risk"), risk, (int)sizeof(risk));
        raw = jstr(it, "suggestion");
        if (!raw[0]) raw = jstr(it, "advice");
        if (!raw[0]) raw = jstr(it, "recommendation");
        trim_copy(sug, sizeof(sug), raw, 300);
        jsubs = cJSON_CreateArray();
        jids = cJSON_CreateArray();
        o = cJSON_CreateObject();
        if (!jsubs || !jids || !o) {
            if (jsubs) cJSON_Delete(jsubs);
            if (jids) cJSON_Delete(jids);
            if (o) cJSON_Delete(o);
            continue;
        }
        collect_strings(obj_get(it, "subjects"), jsubs, MAX_SUBS_PER_ITEM, 60, 1);
        if (cJSON_GetArraySize(jsubs) == 0) {
            collect_strings(obj_get(it, "subject"), jsubs, MAX_SUBS_PER_ITEM, 60, 1);
            collect_strings(obj_get(it, "names"), jsubs, MAX_SUBS_PER_ITEM, 60, 1);
        }
        rids = obj_get(it, "record_ids");
        if (!rids) rids = obj_get(it, "record_id");
        if (!rids) rids = obj_get(it, "refs");
        if (!rids) rids = obj_get(it, "records");
        collect_record_ids(rids, c, jids, MAX_REFS_PER_ITEM, cite_used, cite_order, &cite_n);
        cJSON_AddStringToObject(o, "type", type_buf);
        cJSON_AddItemToObject(o, "subjects", jsubs);
        cJSON_AddStringToObject(o, "description", desc);
        cJSON_AddItemToObject(o, "record_ids", jids);
        cJSON_AddStringToObject(o, "risk", risk);
        cJSON_AddStringToObject(o, "suggestion", sug);
        cJSON_AddItemToArray(susp, o);
        added++;
    }

    /* ---- persons ---- */
    ja = obj_get(model, "persons");
    cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
    added = 0;
    for (i = 0; i < cnt && added < MAX_PERSONS; i++) {
        cJSON* it = cJSON_GetArrayItem(ja, i);
        char name[100], role[24], psum[300];
        const char* raw;
        cJSON* o;
        int d, dup = 0;
        if (!it || !cJSON_IsObject(it)) continue;
        raw = jstr(it, "name");
        if (!raw[0]) raw = jstr(it, "person");
        if (!raw[0]) raw = jstr(it, "subject");
        if (!trim_copy(name, sizeof(name), raw, 60)) continue;
        {
            int pn = cJSON_GetArraySize(persons);
            for (d = 0; d < pn; d++) {
                cJSON* e = cJSON_GetArrayItem(persons, d);
                if (e && strcmp(jstr(e, "name"), name) == 0) { dup = 1; break; }
            }
        }
        if (dup) continue;
        norm_role(jstr(it, "role"), role, (int)sizeof(role));
        raw = jstr(it, "summary");
        if (!raw[0]) raw = jstr(it, "description");
        if (!raw[0]) raw = jstr(it, "reason");
        trim_copy(psum, sizeof(psum), raw, 200);
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "name", name);
        cJSON_AddStringToObject(o, "role", role);
        cJSON_AddStringToObject(o, "summary", psum);
        cJSON_AddItemToArray(persons, o);
        added++;
    }

    if (!summary[0] && cJSON_GetArraySize(susp) == 0 && cJSON_GetArraySize(persons) == 0) {
        goto cleanup; /* 无任何可用字段 / OOM */
    }
    if (had_content) *had_content = 1;

    /* ---- citations：按有效 record_ids 首次出现顺序，取真实记录字段 ---- */
    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        const Rec* r;
        char digest[600], title[128], snip[256], rid[32];
        cJSON* ci;
        if (idx < 0 || idx >= c->n) continue;
        r = &c->recs[idx];
        rec_digest(r, digest, (int)sizeof(digest));
        clip_utf8(title, sizeof(title), digest, 60);
        clip_utf8(snip, sizeof(snip), digest, 120);
        ci = cJSON_CreateObject();
        if (!ci) continue;
        snprintf(rid, sizeof(rid), "record:%s", r->id);
        cJSON_AddStringToObject(ci, "ref_id", rid);
        cJSON_AddStringToObject(ci, "type", r->type);
        cJSON_AddStringToObject(ci, "title", title);
        cJSON_AddStringToObject(ci, "snippet", snip);
        cJSON_AddItemToArray(cits, ci);
    }

    cJSON_AddItemToObject(out, "suspicious", susp); susp = NULL;
    cJSON_AddItemToObject(out, "persons", persons); persons = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "citations", cits); cits = NULL;
    return out;

cleanup:
    if (susp) cJSON_Delete(susp);
    if (persons) cJSON_Delete(persons);
    if (cits) cJSON_Delete(cits);
    if (out) cJSON_Delete(out);
    return NULL;
}

/* ================= 只读案件校验 ================= */
static int table_exists_ed_lock(const char* name) {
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

/* 返回 1 找到（输出真实 id/标题），0 未找到，-1 DB 未就绪 */
static int check_case_exists(const char* case_in, char* real_id, int rcap, char* title, int tcap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (real_id && rcap > 0) real_id[0] = '\0';
    if (title && tcap > 0) title[0] = '\0';
    if (!g_db || !case_in || !case_in[0]) return -1;
    DbLock();
    if (!table_exists_ed_lock("cases")) { DbUnlock(); return 0; }
    if (S.prepare_v2(g_db, "SELECT id, COALESCE(title,'') FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* v0 = S.column_text(st, 0);
            const unsigned char* v1 = S.column_text(st, 1);
            if (v0 && real_id && rcap > 0) clip_utf8(real_id, (size_t)rcap, (const char*)v0, (size_t)rcap - 1);
            if (v1 && title && tcap > 0) clip_utf8(title, (size_t)tcap, (const char*)v1, (size_t)tcap - 1);
            found = 1;
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}

/* ================= 入口 ================= */
char* XzEdataAnalyze(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jc = NULL;
    cJSON* jsource = NULL;
    cJSON* jformat = NULL;
    cJSON* jcontent = NULL;
    cJSON* jfiles = NULL;
    cJSON* joptions = NULL;
    cJSON* parsed = NULL;
    cJSON* ai_part = NULL;
    cJSON* out = NULL;
    char case_in[140] = "";
    char actual_case[140] = "";
    char case_title[220] = "";
    char source[170] = "";
    char format_s[20] = "";
    int format_mode = 0;
    double large_thresh = DEFAULT_LARGE_AMOUNT;
    Ctx* ctx = NULL;
    Stats stats;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* cleaned = NULL;
    char* result = NULL;
    char merr[512] = "";
    char msg[MSG_CAP];
    char last_snip[240] = "";
    int rc = 0, attempt = 0, had_content = 0;
    int has_input = 0;

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0])
        return err_json("NO_INPUT", "请求体为空：请提供包含 content 或 files 的 JSON 请求", err, err_cap);

    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }

    /* 1) case_id（可选） */
    jc = obj_get(root, "case_id");
    if (jc && !cJSON_IsNull(jc)) {
        if (!cJSON_IsString(jc) || !jc->valuestring) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 字段必须为字符串", err, err_cap);
        }
        trim_copy(case_in, sizeof(case_in), jc->valuestring, 128);
    }
    jsource = obj_get(root, "source");
    if (jsource && cJSON_IsString(jsource) && jsource->valuestring)
        trim_copy(source, sizeof(source), jsource->valuestring, 160);
    jformat = obj_get(root, "format");
    if (jformat && !cJSON_IsNull(jformat)) {
        char flc[20];
        if (!cJSON_IsString(jformat) || !jformat->valuestring) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "format 字段必须为字符串（auto|csv|json|text）", err, err_cap);
        }
        trim_copy(format_s, sizeof(format_s), jformat->valuestring, 15);
        lower_copy(flc, sizeof(flc), format_s);
        if (!flc[0] || strcmp(flc, "auto") == 0) format_mode = 0;
        else if (strcmp(flc, "csv") == 0) format_mode = 1;
        else if (strcmp(flc, "json") == 0) format_mode = 2;
        else if (strcmp(flc, "text") == 0) format_mode = 3;
        else {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "format 仅支持 auto|csv|json|text", err, err_cap);
        }
    }
    joptions = obj_get(root, "options");
    if (joptions && cJSON_IsObject(joptions)) {
        cJSON* jla = obj_get(joptions, "large_amount");
        double v = 0;
        if (jla && cJSON_IsNumber(jla) && jla->valuedouble > 0) large_thresh = jla->valuedouble;
        else if (jla && cJSON_IsString(jla) && parse_amount_str(jla->valuestring, &v) && v > 0) large_thresh = v;
    }

    /* 2) content / files 校验 */
    jcontent = obj_get(root, "content");
    if (jcontent && !cJSON_IsNull(jcontent) && !cJSON_IsString(jcontent)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "content 字段必须为字符串", err, err_cap);
    }
    jfiles = obj_get(root, "files");
    if (jfiles && !cJSON_IsNull(jfiles) && !cJSON_IsArray(jfiles)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "files 字段必须为数组", err, err_cap);
    }
    if (jcontent && cJSON_IsString(jcontent) && jcontent->valuestring && jcontent->valuestring[0] && has_text_chars(jcontent->valuestring))
        has_input = 1;
    if (jfiles && cJSON_IsArray(jfiles)) {
        int fi, fcnt = cJSON_GetArraySize(jfiles);
        for (fi = 0; fi < fcnt; fi++) {
            cJSON* it = cJSON_GetArrayItem(jfiles, fi);
            if (it && cJSON_IsObject(it)) {
                const char* fc = jstr(it, "content");
                if (fc[0] && has_text_chars(fc)) { has_input = 1; break; }
            } else if (it && cJSON_IsString(it) && it->valuestring && has_text_chars(it->valuestring)) {
                has_input = 1;
                break;
            }
        }
    }
    if (!has_input) {
        cJSON_Delete(root);
        return err_json("NO_INPUT", "缺少待分析内容：请提供非空的 content 或 files[].content（话单/账单/聊天记录/行踪文本）", err, err_cap);
    }

    /* 3) case_id 只读校验（DB 可用时） */
    if (case_in[0]) {
        if (g_db) {
            int cr = check_case_exists(case_in, actual_case, (int)sizeof(actual_case), case_title, (int)sizeof(case_title));
            if (cr == 0) {
                snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
                cJSON_Delete(root);
                return err_json("CASE_NOT_FOUND", msg, err, err_cap);
            }
            if (cr < 0 || !actual_case[0]) snprintf(actual_case, sizeof(actual_case), "%s", case_in);
        } else {
            snprintf(actual_case, sizeof(actual_case), "%s", case_in);
        }
    }

    /* 4) 纯 C 宽松解析 */
    ctx = (Ctx*)calloc(1, sizeof(Ctx));
    if (!ctx) {
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足，无法解析输入", err, err_cap);
    }
    if (jcontent && cJSON_IsString(jcontent) && jcontent->valuestring && jcontent->valuestring[0]) {
        char combined[320];
        int hint;
        snprintf(combined, sizeof(combined), "%s %s", source, "content");
        hint = detect_src_hint(combined);
        parse_chunk(ctx, source[0] ? source : "content", jcontent->valuestring, format_mode, hint);
    }
    if (jfiles && cJSON_IsArray(jfiles)) {
        int fi, fcnt = cJSON_GetArraySize(jfiles);
        for (fi = 0; fi < fcnt; fi++) {
            cJSON* it = cJSON_GetArrayItem(jfiles, fi);
            char nbuf[96];
            const char* fcontent = NULL;
            char combined[320];
            int hint;
            if (it && cJSON_IsObject(it)) {
                const char* nm = jstr(it, "name");
                if (nm[0]) clip_utf8(nbuf, sizeof(nbuf), nm, 60);
                else snprintf(nbuf, sizeof(nbuf), "file%d", fi + 1);
                fcontent = jstr(it, "content");
                if (!fcontent[0]) {
                    add_warning(ctx, "files[%d] 缺少 content，已跳过：%s", fi, nbuf);
                    continue;
                }
            } else if (it && cJSON_IsString(it) && it->valuestring) {
                snprintf(nbuf, sizeof(nbuf), "file%d", fi + 1);
                fcontent = it->valuestring;
            } else {
                add_warning(ctx, "files[%d] 不是对象或字符串，已跳过", fi);
                continue;
            }
            snprintf(combined, sizeof(combined), "%s %s", source, nbuf);
            hint = detect_src_hint(combined);
            parse_chunk(ctx, nbuf, fcontent, format_mode, hint);
        }
    }
    if (ctx->truncated)
        add_warning(ctx, "记录数超过上限 %d 条，已截断（共发现 %d 条，仅前 %d 条参与统计与分析）", MAX_RECORDS, ctx->total_seen, MAX_RECORDS);
    if (ctx->unparsed_total > ctx->n_unparsed)
        add_warning(ctx, "解析失败共 %d 行/元素，unparsed 仅列出前 %d 条", ctx->unparsed_total, MAX_UNPARSED);

    if (ctx->n == 0) {
        snprintf(msg, sizeof(msg),
                 "未能从输入内容中解析出任何记录（解析失败 %d 行/元素）；请检查内容格式，或粘贴话单/银行流水/聊天记录/行踪文本",
                 ctx->unparsed_total);
        free(ctx);
        cJSON_Delete(root);
        return err_json("NO_INPUT", msg, err, err_cap);
    }

    /* 5) 确定性统计 */
    compute_stats(ctx, &stats, large_thresh);

    /* 6) 模型配置检查：未配置直接透明失败 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key%s，请在设置中配置大模型/DeepSeek 后重试。",
                 (actual_case[0] || case_in[0]) ? "（已解析记录，但无法进行可疑点分析）" : "");
        free(ctx);
        cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    /* 7) 调用大模型；失败解析时压缩 + 8192 重试 1 次 */
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(ctx);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }
    for (attempt = 0; attempt < 2; attempt++) {
        int compact = (attempt == 1);
        int max_tokens = compact ? 8192 : 4096;
        user_prompt = build_user_prompt(actual_case[0] ? actual_case : case_in, case_title, source, ctx, &stats, compact);
        if (!user_prompt) {
            free(model_out);
            free(ctx);
            cJSON_Delete(root);
            return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        model_out[0] = '\0';
        merr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", actual_case[0] ? actual_case : case_in, SYS_PROMPT, user_prompt,
                                 max_tokens, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
        free(user_prompt);
        user_prompt = NULL;
        if (!rc) {
            if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                snprintf(msg, sizeof(msg),
                         "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未配置 DeepSeek API Key");
                free(model_out);
                free(ctx);
                cJSON_Delete(root);
                return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
            }
            snprintf(msg, sizeof(msg),
                     "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未知错误");
            free(model_out);
            free(ctx);
            cJSON_Delete(root);
            return err_json("LLM_ERROR", msg, err, err_cap);
        }
        cleaned = strip_code_fence(model_out);
        if (cleaned[0]) parsed = parse_model_json(cleaned);
        if (parsed) break;
        clip_utf8(last_snip, sizeof(last_snip), cleaned && cleaned[0] ? cleaned : model_out, 180);
    }
    if (!parsed) {
        snprintf(msg, sizeof(msg),
                 "大模型返回内容不是合法 JSON 对象，无法解析（已自动提高 max_tokens 重试 1 次仍失败；可能被截断或格式不符）；"
                 "请在设置中确认大模型/DeepSeek 可用。返回摘要：%s",
                 last_snip[0] ? last_snip : "（空）");
        free(model_out);
        free(ctx);
        cJSON_Delete(root);
        return err_json("LLM_INVALID_JSON", msg, err, err_cap);
    }

    /* 8) C 侧反幻觉校验 + 回填 citations */
    ai_part = build_ai_part(ctx, parsed, &had_content);
    cJSON_Delete(parsed);
    free(model_out);
    if (!ai_part) {
        free(ctx);
        cJSON_Delete(root);
        if (had_content) return err_json("LLM_ERROR", "电子数据分析结果序列化失败（内存不足）", err, err_cap);
        return err_json("LLM_INVALID_JSON",
                        "大模型返回 JSON 缺少有效字段（suspicious/persons/summary 均为空或全部无效），无法生成可疑点分析结果。",
                        err, err_cap);
    }

    /* 9) 组装最终响应 */
    out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(ai_part);
        free(ctx);
        cJSON_Delete(root);
        return err_json("LLM_ERROR", "结果序列化失败（内存不足）", err, err_cap);
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "edata_analyze");
    cJSON_AddStringToObject(out, "case_id", actual_case[0] ? actual_case : case_in);
    cJSON_AddStringToObject(out, "source", source);
    cJSON_AddNumberToObject(out, "parsed_count", ctx->n);
    cJSON_AddNumberToObject(out, "unparsed_count", ctx->unparsed_total);
    {
        cJSON* w = cJSON_CreateArray();
        int i;
        if (w) {
            for (i = 0; i < ctx->n_warnings; i++) {
                cJSON* s = cJSON_CreateString(ctx->warnings[i]);
                if (s) cJSON_AddItemToArray(w, s);
            }
            cJSON_AddItemToObject(out, "warnings", w);
        }
    }
    {
        cJSON* u = cJSON_CreateArray();
        int i;
        if (u) {
            for (i = 0; i < ctx->n_unparsed; i++) {
                cJSON* e = cJSON_CreateObject();
                if (!e) continue;
                cJSON_AddStringToObject(e, "file", ctx->unparsed[i].file);
                cJSON_AddNumberToObject(e, "line", ctx->unparsed[i].line);
                cJSON_AddStringToObject(e, "reason", ctx->unparsed[i].reason);
                cJSON_AddStringToObject(e, "text", ctx->unparsed[i].text);
                cJSON_AddItemToArray(u, e);
            }
            cJSON_AddItemToObject(out, "unparsed", u);
        }
    }
    {
        cJSON* rt = cJSON_CreateObject();
        int i;
        if (rt) {
            for (i = 0; i < 6; i++) cJSON_AddNumberToObject(rt, TYPE_NAMES[i], stats.type_count[i]);
            cJSON_AddItemToObject(out, "record_types", rt);
        }
    }
    {
        cJSON* stj = stats_to_json(&stats);
        if (stj) cJSON_AddItemToObject(out, "stats", stj);
    }
    {
        cJSON* pv = cJSON_CreateArray();
        int i, lim = ctx->n < MAX_PREVIEW ? ctx->n : MAX_PREVIEW;
        if (pv) {
            for (i = 0; i < lim; i++) {
                const Rec* r = &ctx->recs[i];
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", r->id);
                cJSON_AddStringToObject(o, "type", r->type);
                cJSON_AddStringToObject(o, "time", r->time);
                cJSON_AddStringToObject(o, "from", r->from);
                cJSON_AddStringToObject(o, "to", r->to);
                if (r->has_amount) cJSON_AddNumberToObject(o, "amount", r->amount);
                else cJSON_AddNullToObject(o, "amount");
                cJSON_AddStringToObject(o, "direction", r->direction);
                if (r->has_duration) cJSON_AddNumberToObject(o, "duration", r->duration);
                else cJSON_AddNullToObject(o, "duration");
                cJSON_AddStringToObject(o, "content", r->content);
                cJSON_AddStringToObject(o, "raw", r->raw);
                cJSON_AddItemToArray(pv, o);
            }
            cJSON_AddItemToObject(out, "records_preview", pv);
        }
    }
    {
        cJSON* tmp = cJSON_DetachItemFromObjectCaseSensitive(ai_part, "suspicious");
        if (tmp) cJSON_AddItemToObject(out, "suspicious", tmp);
        else cJSON_AddItemToObject(out, "suspicious", cJSON_CreateArray());
        tmp = cJSON_DetachItemFromObjectCaseSensitive(ai_part, "persons");
        if (tmp) cJSON_AddItemToObject(out, "persons", tmp);
        else cJSON_AddItemToObject(out, "persons", cJSON_CreateArray());
        cJSON_AddStringToObject(out, "summary", jstr(ai_part, "summary"));
        tmp = cJSON_DetachItemFromObjectCaseSensitive(ai_part, "citations");
        if (tmp) cJSON_AddItemToObject(out, "citations", tmp);
        else cJSON_AddItemToObject(out, "citations", cJSON_CreateArray());
    }
    cJSON_AddBoolToObject(out, "ai_enhanced", 1);
    cJSON_AddStringToObject(out, "ai_error", "");
    cJSON_AddNumberToObject(out, "candidate_count", ctx->n);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);

    result = cJSON_PrintUnformatted(out);
    cJSON_Delete(out);
    cJSON_Delete(ai_part);
    free(ctx);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "电子数据分析结果序列化失败（内存不足）", err, err_cap);
    return result;
}
