/* linkage.c - 犀照「跨案串并 / 时空轨迹 / 通信资金异常分析」核心实现
 *
 * 纯 C + cJSON，不依赖数据库/网络；所有输出结论均基于输入 JSON 真实数据，
 * 引用 ID 全部来自输入（case_id / person.id / vehicle.id / event.id / transaction.id /
 * communication.id），不编造身份或事实，结果仅供侦查参考。
 *
 * 算法要点：
 *  - 实体碰撞：对 id_no/phone/bank_account/wechat（人员）与 plate/vin（车辆）做
 *    规范化（去空白与连字符、ASCII 转大写）后分组；同组节点 >=2 输出 link，
 *    涉及 >=2 个不同 case_id 时 cross_case=true；基于跨案 link 做并查集聚类。
 *  - 时空轨迹：人员/车辆关联的 events/transactions/communications 汇总为有序轨迹点；
 *    同一实体在 window_minutes（默认 30）内、location 均非空且规范化后不同的两点
 *    记一次 time_location_conflict（无法解析时间的点跳过，不臆断）。
 *  - 资金异常：24h 滑动窗口高频/大额；长度 2..6 的有向简单环且时间非递减、
 *    金额逐级不增；同一付款方同日向多个收款方小额多笔合计达大额阈值（拆分）；
 *    与案件人员 phone/bank_account/id 匹配的 key_account。
 *  - 通信异常：高频联系对、深夜时段占比高、与案件人员关联。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "linkage.h"
#include "cJSON.h"
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define LK_VERSION "linkage-1"
#define LK_DEFAULT_WINDOW_MIN 30.0
#define LK_DEFAULT_TXN_COUNT 5
#define LK_DEFAULT_TXN_AMOUNT 100000.0
#define LK_DEFAULT_COMM_COUNT 5
#define LK_DEFAULT_NIGHT_START 23
#define LK_DEFAULT_NIGHT_END 5
#define LK_CYCLE_MAX_LEN 6
#define LK_MAX_FIN_SIGNALS 128
#define LK_MAX_COMM_SIGNALS 128

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static char* LkDup(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static char* LkDupN(const char* s, size_t n) {
    char* p = (char*)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

static void LkSetErr(char** err_out, const char* msg) {
    if (err_out) *err_out = LkDup(msg);
}

static int LkAsciiLower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }
static int LkAsciiUpper(int c) { return (c >= 'a' && c <= 'z') ? c - 32 : c; }

static char* LkTrimDup(const char* s) {
    size_t n, a = 0, b;
    if (!s) return NULL;
    n = strlen(s);
    while (a < n && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    b = n;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    if (b == a) return NULL;
    return LkDupN(s + a, b - a);
}

/* 规范化键值：去除所有空白与 '-'，ASCII 转大写。空结果返回 NULL。 */
static char* LkNorm(const char* s) {
    char* out;
    size_t i, j = 0, n;
    if (!s) return NULL;
    n = strlen(s);
    out = (char*)malloc(n + 1);
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '-') continue;
        out[j++] = (char)LkAsciiUpper((int)c);
    }
    out[j] = 0;
    if (j == 0) { free(out); return NULL; }
    return out;
}

/* 地点规范化：去首尾空白、ASCII 小写，内部连续空白折叠为单个空格。空返回 NULL。 */
static char* LkLocNorm(const char* s) {
    char* t = LkTrimDup(s);
    char* out;
    size_t i, j = 0, n;
    int lastSp = 0;
    if (!t) return NULL;
    n = strlen(t);
    out = (char*)malloc(n + 1);
    if (!out) { free(t); return NULL; }
    for (i = 0; i < n; i++) {
        unsigned char c = (unsigned char)t[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (lastSp) continue;
            lastSp = 1;
            out[j++] = ' ';
        } else {
            lastSp = 0;
            out[j++] = (char)LkAsciiLower((int)c);
        }
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = 0;
    free(t);
    if (j == 0) { free(out); return NULL; }
    return out;
}

static double LkRound(double v, int digits) {
    double p = 1.0;
    int i;
    for (i = 0; i < digits; i++) p *= 10.0;
    return floor(v * p + 0.5) / p;
}

/* ================================================================== */
/* 字符串列表                                                          */
/* ================================================================== */

typedef struct {
    char** v;
    int n;
    int cap;
} StrList;

static void SLInit(StrList* l) { l->v = NULL; l->n = 0; l->cap = 0; }

static void SLFree(StrList* l) {
    int i;
    if (!l) return;
    for (i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    l->v = NULL; l->n = 0; l->cap = 0;
}

static int SLContains(const StrList* l, const char* s) {
    int i;
    if (!l || !s) return 0;
    for (i = 0; i < l->n; i++) {
        if (strcmp(l->v[i], s) == 0) return 1;
    }
    return 0;
}

static int SLAdd(StrList* l, const char* s) {
    if (!s) return 0;
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        char** nv = (char**)realloc(l->v, (size_t)nc * sizeof(char*));
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n] = LkDup(s);
    if (!l->v[l->n]) return -1;
    l->n++;
    return 0;
}

static int SLAddUnique(StrList* l, const char* s) {
    if (!s || !s[0]) return 0;
    if (SLContains(l, s)) return 0;
    return SLAdd(l, s);
}

static int SLCmp(const void* a, const void* b) {
    const char* sa = *(const char* const*)a;
    const char* sb = *(const char* const*)b;
    return strcmp(sa ? sa : "", sb ? sb : "");
}

static void SLSort(StrList* l) {
    if (l->n > 1) qsort(l->v, (size_t)l->n, sizeof(char*), SLCmp);
}

/* ================================================================== */
/* 动态文本缓冲                                                        */
/* ================================================================== */

typedef struct {
    char* buf;
    size_t len;
    size_t cap;
} StrBuf;

static void SBInit(StrBuf* b) { b->buf = NULL; b->len = 0; b->cap = 0; }

static void SBFree(StrBuf* b) {
    free(b->buf);
    b->buf = NULL; b->len = 0; b->cap = 0;
}

static int SBReserve(StrBuf* b, size_t extra) {
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return 0;
    {
        size_t nc = b->cap ? b->cap * 2 : 256;
        char* nb;
        while (nc < need) nc *= 2;
        nb = (char*)realloc(b->buf, nc);
        if (!nb) return -1;
        b->buf = nb;
        b->cap = nc;
    }
    return 0;
}

static void SBAdd(StrBuf* b, const char* s) {
    size_t n;
    if (!s) return;
    n = strlen(s);
    if (SBReserve(b, n) != 0) return;
    memcpy(b->buf + b->len, s, n);
    b->len += n;
    b->buf[b->len] = 0;
}

static void SBAddFmt(StrBuf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    tmp[sizeof(tmp) - 1] = 0;
    SBAdd(b, tmp);
}

/* ================================================================== */
/* 时间解析：ISO8601 / YYYY-MM-DD HH:MM:SS / YYYY-MM-DD                */
/* 返回 UTC 秒（时区偏移会换算）；无法解析返回 0。                     */
/* ================================================================== */

static long long LkDaysFromCivil(int y, int m, int d) {
    long long era, yoe, doy, doe;
    y -= (m <= 2);
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = (long long)y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int LkParseInt(const char** p, int digits, int* out) {
    int v = 0, i;
    const char* s = *p;
    for (i = 0; i < digits; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (s[i] - '0');
    }
    *p = s + digits;
    *out = v;
    return 1;
}

static int LkParseTime(const char* str, double* outSec) {
    const char* p;
    int y, mo, d, hh = 0, mi = 0, ss = 0;
    double frac = 0.0;
    int offSign = 1, offH = 0, offM = 0;
    long long days;
    double sec;

    if (!str || !outSec) return 0;
    p = str;
    while (*p == ' ' || *p == '\t') p++;
    if (!LkParseInt(&p, 4, &y)) return 0;
    if (*p != '-' && *p != '/') return 0;
    p++;
    if (!LkParseInt(&p, 2, &mo) || mo < 1 || mo > 12) return 0;
    if (*p != '-' && *p != '/') return 0;
    p++;
    if (!LkParseInt(&p, 2, &d) || d < 1 || d > 31) return 0;
    if (*p == 'T' || *p == 't' || *p == ' ') {
        p++;
        if (!LkParseInt(&p, 2, &hh) || hh < 0 || hh > 23) return 0;
        if (*p == ':') {
            p++;
            if (!LkParseInt(&p, 2, &mi) || mi < 0 || mi > 59) return 0;
            if (*p == ':') {
                p++;
                if (!LkParseInt(&p, 2, &ss) || ss < 0 || ss > 60) return 0;
                if (*p == '.') {
                    double fpow = 0.1;
                    p++;
                    while (*p >= '0' && *p <= '9') {
                        frac += (*p - '0') * fpow;
                        fpow *= 0.1;
                        p++;
                    }
                }
            }
        }
        if (*p == 'Z' || *p == 'z') {
            p++;
        } else if (*p == '+' || *p == '-') {
            offSign = (*p == '+') ? 1 : -1;
            p++;
            if (!LkParseInt(&p, 2, &offH) || offH > 23) return 0;
            if (*p == ':') p++;
            if (*p >= '0' && *p <= '9') {
                if (!LkParseInt(&p, 2, &offM) || offM > 59) return 0;
            }
        }
    }
    days = LkDaysFromCivil(y, mo, d);
    sec = (double)days * 86400.0 + hh * 3600.0 + mi * 60.0 + ss + frac
        - (double)offSign * (offH * 3600.0 + offM * 60.0);
    *outSec = sec;
    return 1;
}

/* 从原始时间串提取日期部分 YYYY-MM-DD；失败返回 0 */
static int LkDateOf(const char* s, char out[11]) {
    const char* p;
    int y, mo, d;
    if (!s) return 0;
    p = s;
    while (*p == ' ' || *p == '\t') p++;
    if (!LkParseInt(&p, 4, &y)) return 0;
    if (*p != '-' && *p != '/') return 0;
    p++;
    if (!LkParseInt(&p, 2, &mo) || mo < 1 || mo > 12) return 0;
    if (*p != '-' && *p != '/') return 0;
    p++;
    if (!LkParseInt(&p, 2, &d) || d < 1 || d > 31) return 0;
    sprintf(out, "%04d-%02d-%02d", y, mo, d);
    return 1;
}

static void LkNowIso(char out[32]) {
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _MSC_VER
    gmtime_s(&tmv, &t);
#else
    {
        struct tm* gp = gmtime(&t);
        if (gp) tmv = *gp; else memset(&tmv, 0, sizeof(tmv));
    }
#endif
    strftime(out, 32, "%Y-%m-%dT%H:%M:%SZ", &tmv);
}

/* ================================================================== */
/* JSON 读取辅助                                                       */
/* ================================================================== */

static cJSON* LkArr(cJSON* root, const char* key) {
    cJSON* it;
    if (!root) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(root, key);
    return (it && cJSON_IsArray(it)) ? it : NULL;
}

/* 字符串字段；数字/布尔转换为 buf 表示。空字符串视为 NULL。 */
static const char* LkScalar(cJSON* o, const char* key, char* buf, size_t bufsz) {
    cJSON* it;
    if (!o || !cJSON_IsObject(o)) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!it) return NULL;
    if (cJSON_IsString(it)) {
        if (!it->valuestring || !it->valuestring[0]) return NULL;
        return it->valuestring;
    }
    if (cJSON_IsNumber(it)) {
        snprintf(buf, bufsz, "%.15g", it->valuedouble);
        return buf;
    }
    if (cJSON_IsBool(it)) {
        return cJSON_IsTrue(it) ? "true" : "false";
    }
    return NULL;
}

static double LkNum(cJSON* o, const char* key, double defv) {
    cJSON* it;
    if (!o || !cJSON_IsObject(o)) return defv;
    it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!it) return defv;
    if (cJSON_IsNumber(it)) return it->valuedouble;
    if (cJSON_IsString(it) && it->valuestring) return atof(it->valuestring);
    return defv;
}

/* 读取字符串数组为 StrList（仅字符串元素） */
static void LkReadStrArray(cJSON* arr, StrList* out) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return;
    cJSON_ArrayForEach(it, arr) {
        char nb[64];
        const char* s = NULL;
        if (cJSON_IsString(it) && it->valuestring) s = it->valuestring;
        else if (cJSON_IsNumber(it)) { snprintf(nb, sizeof(nb), "%.15g", it->valuedouble); s = nb; }
        if (s && s[0]) SLAddUnique(out, s);
    }
}

/* ================================================================== */
/* 配置                                                                */
/* ================================================================== */

typedef struct {
    double window_minutes;
    int txn_count_threshold;
    double txn_amount_threshold;
    int comm_count_threshold;
    int night_start;
    int night_end;
} LkConfig;

static void LkDefaultConfig(LkConfig* c) {
    c->window_minutes = LK_DEFAULT_WINDOW_MIN;
    c->txn_count_threshold = LK_DEFAULT_TXN_COUNT;
    c->txn_amount_threshold = LK_DEFAULT_TXN_AMOUNT;
    c->comm_count_threshold = LK_DEFAULT_COMM_COUNT;
    c->night_start = LK_DEFAULT_NIGHT_START;
    c->night_end = LK_DEFAULT_NIGHT_END;
}

static void LkReadConfig(cJSON* root, LkConfig* c) {
    cJSON* cfg;
    LkDefaultConfig(c);
    if (!root) return;
    cfg = cJSON_GetObjectItemCaseSensitive(root, "config");
    if (!cfg || !cJSON_IsObject(cfg)) return;
    {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(cfg, "window_minutes");
        if (it && cJSON_IsNumber(it) && it->valuedouble > 0) c->window_minutes = it->valuedouble;
    }
    {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(cfg, "txn_count_threshold");
        if (it && cJSON_IsNumber(it) && it->valuedouble >= 1) c->txn_count_threshold = (int)it->valuedouble;
    }
    {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(cfg, "txn_amount_threshold");
        if (it && cJSON_IsNumber(it) && it->valuedouble > 0) c->txn_amount_threshold = it->valuedouble;
    }
    {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(cfg, "comm_count_threshold");
        if (it && cJSON_IsNumber(it) && it->valuedouble >= 1) c->comm_count_threshold = (int)it->valuedouble;
    }
    {
        cJSON* it = cJSON_GetObjectItemCaseSensitive(cfg, "night_hours");
        if (it && cJSON_IsArray(it) && cJSON_GetArraySize(it) >= 2) {
            cJSON* a = cJSON_GetArrayItem(it, 0);
            cJSON* b = cJSON_GetArrayItem(it, 1);
            if (cJSON_IsNumber(a) && cJSON_IsNumber(b)) {
                int s = (int)a->valuedouble, e = (int)b->valuedouble;
                if (s >= 0 && s <= 23 && e >= 0 && e <= 23) {
                    c->night_start = s;
                    c->night_end = e;
                }
            }
        }
    }
}

/* ================================================================== */
/* 数据模型                                                            */
/* ================================================================== */

typedef struct {
    const char* id;      /* 非持有，指向输入 cJSON */
    const char* name;
    const char* id_no;
    const char* phone;
    const char* wechat;
    const char* bank_account;
    const char* address;
    cJSON* raw;
    StrList cases;       /* 派生 case_id（需 free） */
} LPerson;

typedef struct {
    const char* id;
    const char* plate;
    const char* vin;
    const char* color;
    const char* owner_person_id;
    cJSON* raw;
    StrList cases;
} LVehicle;

typedef struct {
    const char* id;
    const char* case_id;
    const char* from;      /* 原始 */
    const char* to;
    double amount;
    const char* at;
    const char* source;
    char* from_n;          /* 规范化（持有） */
    char* to_n;
    double t;
    int has_t;
    int index;             /* 输入顺序 */
} LTxn;

typedef struct {
    const char* id;
    const char* case_id;
    const char* from;
    const char* to;
    const char* type;
    const char* at;
    const char* summary;
    char* from_n;
    char* to_n;
    double t;
    int has_t;
    int index;
} LComm;

typedef struct {
    double t;
    int has_t;
    const char* at;        /* 原始 at 字符串（非持有） */
    const char* case_id;
    const char* source_type;
    const char* source_id;
    const char* kind;
    const char* summary;   /* 非持有（事件 detail）或持有（交易/通信摘要） */
    char* summary_owned;
    const char* location;  /* 非持有 */
    int order;
} TPoint;

typedef struct {
    TPoint* v;
    int n;
    int cap;
} PointList;

static void PLInit(PointList* l) { l->v = NULL; l->n = 0; l->cap = 0; }

static void PLFree(PointList* l) {
    int i;
    if (!l) return;
    for (i = 0; i < l->n; i++) free(l->v[i].summary_owned);
    free(l->v);
    l->v = NULL; l->n = 0; l->cap = 0;
}

static int PLAdd(PointList* l, const TPoint* p) {
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 8;
        TPoint* nv = (TPoint*)realloc(l->v, (size_t)nc * sizeof(TPoint));
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = *p;
    return 0;
}

/* 案件信息（id -> case_no） */
typedef struct {
    const char* id;
    const char* case_no;
    const char* title;
} LCase;

typedef struct {
    LPerson* persons; int n_persons;
    LVehicle* vehicles; int n_vehicles;
    LCase* cases; int n_cases;
    LTxn* txns; int n_txns;
    LComm* comms; int n_comms;
} LData;

static const char* LkFindCaseNo(const LCase* cases, int n_cases, const char* case_id) {
    int i;
    if (!case_id) return NULL;
    for (i = 0; i < n_cases; i++) {
        if (cases[i].id && strcmp(cases[i].id, case_id) == 0) return cases[i].case_no;
    }
    return NULL;
}

static int LkCaseKnown(const LData* d, const char* case_id) {
    int i;
    if (!case_id || !case_id[0]) return 0;
    if (d->n_cases == 0) return 1;
    for (i = 0; i < d->n_cases; i++) {
        if (d->cases[i].id && strcmp(d->cases[i].id, case_id) == 0) return 1;
    }
    return 0;
}

static int LkPersonHasAlias(const LPerson* p, const char* normKey) {
    char* k;
    int hit = 0;
    if (!normKey) return 0;
    if (p->id) {
        k = LkNorm(p->id);
        if (k && strcmp(k, normKey) == 0) hit = 1;
        free(k);
    }
    if (!hit && p->phone) {
        k = LkNorm(p->phone);
        if (k && strcmp(k, normKey) == 0) hit = 1;
        free(k);
    }
    if (!hit && p->bank_account) {
        k = LkNorm(p->bank_account);
        if (k && strcmp(k, normKey) == 0) hit = 1;
        free(k);
    }
    return hit;
}

static int LkPersonHasCommAlias(const LPerson* p, const char* normKey) {
    char* k;
    int hit = 0;
    if (!normKey) return 0;
    if (LkPersonHasAlias(p, normKey)) return 1;
    if (p->wechat) {
        k = LkNorm(p->wechat);
        if (k && strcmp(k, normKey) == 0) hit = 1;
        free(k);
    }
    return hit;
}

/* 匹配交易主体到人员：返回人员下标；matchedField 返回 "id"/"phone"/"bank_account" */
static int LkMatchPersonByTxnKey(const LData* d, const char* normKey, const char** matchedField) {
    int i;
    if (!normKey) return -1;
    for (i = 0; i < d->n_persons; i++) {
        const LPerson* p = &d->persons[i];
        char* k;
        if (p->id) {
            k = LkNorm(p->id);
            if (k && strcmp(k, normKey) == 0) {
                free(k);
                if (matchedField) *matchedField = "id";
                return i;
            }
            free(k);
        }
        if (p->phone) {
            k = LkNorm(p->phone);
            if (k && strcmp(k, normKey) == 0) {
                free(k);
                if (matchedField) *matchedField = "phone";
                return i;
            }
            free(k);
        }
        if (p->bank_account) {
            k = LkNorm(p->bank_account);
            if (k && strcmp(k, normKey) == 0) {
                free(k);
                if (matchedField) *matchedField = "bank_account";
                return i;
            }
            free(k);
        }
    }
    if (matchedField) *matchedField = NULL;
    return -1;
}

static int LkMatchPersonByCommKey(const LData* d, const char* normKey, const char** matchedField) {
    int i;
    if (!normKey) return -1;
    {
        const char* f = NULL;
        int pi = LkMatchPersonByTxnKey(d, normKey, &f);
        if (pi >= 0) {
            if (matchedField) *matchedField = f;
            return pi;
        }
    }
    for (i = 0; i < d->n_persons; i++) {
        const LPerson* p = &d->persons[i];
        char* k;
        if (p->wechat) {
            k = LkNorm(p->wechat);
            if (k && strcmp(k, normKey) == 0) {
                free(k);
                if (matchedField) *matchedField = "wechat";
                return i;
            }
            free(k);
        }
    }
    if (matchedField) *matchedField = NULL;
    return -1;
}

/* 仅字符串字段（存储到结构体的字段用，避免临时缓冲悬垂） */
static const char* LkStrOnly(cJSON* o, const char* key) {
    cJSON* it;
    if (!o || !cJSON_IsObject(o)) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0])
        return it->valuestring;
    return NULL;
}

/* ================================================================== */
/* 数据装载                                                            */
/* ================================================================== */

static void LkAddCaseIfKnown(const LData* d, StrList* cases, const char* case_id) {
    if (!case_id || !case_id[0]) return;
    if (!LkCaseKnown(d, case_id)) return;
    SLAddUnique(cases, case_id);
}

static int LkLoadData(cJSON* root, LData* d) {
    cJSON* arr;
    int i;

    memset(d, 0, sizeof(*d));
    if (!root || !cJSON_IsObject(root)) return -1;

    /* cases */
    arr = LkArr(root, "cases");
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        cJSON* it;
        if (n > 0) {
            d->cases = (LCase*)calloc((size_t)n, sizeof(LCase));
            if (!d->cases) return -1;
        }
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) id = LkStrOnly(it, "case_id");
            if (!id) continue;
            d->cases[d->n_cases].id = id;
            d->cases[d->n_cases].case_no = LkStrOnly(it, "case_no");
            d->cases[d->n_cases].title = LkStrOnly(it, "title");
            d->n_cases++;
        }
    }

    /* persons */
    arr = LkArr(root, "persons");
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        cJSON* it;
        if (n > 0) {
            d->persons = (LPerson*)calloc((size_t)n, sizeof(LPerson));
            if (!d->persons) return -1;
        }
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            LPerson* p;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) continue;
            p = &d->persons[d->n_persons];
            memset(p, 0, sizeof(*p));
            p->id = id;
            p->name = LkStrOnly(it, "name");
            p->id_no = LkStrOnly(it, "id_no");
            p->phone = LkStrOnly(it, "phone");
            p->wechat = LkStrOnly(it, "wechat");
            p->bank_account = LkStrOnly(it, "bank_account");
            p->address = LkStrOnly(it, "address");
            p->raw = it;
            SLInit(&p->cases);
            {
                StrList tmp;
                int j;
                SLInit(&tmp);
                LkReadStrArray(cJSON_GetObjectItemCaseSensitive(it, "case_ids"), &tmp);
                for (j = 0; j < tmp.n; j++) LkAddCaseIfKnown(d, &p->cases, tmp.v[j]);
                SLFree(&tmp);
            }
            d->n_persons++;
        }
    }

    /* vehicles */
    arr = LkArr(root, "vehicles");
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        cJSON* it;
        if (n > 0) {
            d->vehicles = (LVehicle*)calloc((size_t)n, sizeof(LVehicle));
            if (!d->vehicles) return -1;
        }
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            LVehicle* v;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) continue;
            v = &d->vehicles[d->n_vehicles];
            memset(v, 0, sizeof(*v));
            v->id = id;
            v->plate = LkStrOnly(it, "plate");
            v->vin = LkStrOnly(it, "vin");
            v->color = LkStrOnly(it, "color");
            v->owner_person_id = LkStrOnly(it, "owner_person_id");
            v->raw = it;
            SLInit(&v->cases);
            {
                StrList tmp;
                int j;
                SLInit(&tmp);
                LkReadStrArray(cJSON_GetObjectItemCaseSensitive(it, "case_ids"), &tmp);
                for (j = 0; j < tmp.n; j++) LkAddCaseIfKnown(d, &v->cases, tmp.v[j]);
                SLFree(&tmp);
            }
            d->n_vehicles++;
        }
    }

    /* transactions */
    arr = LkArr(root, "transactions");
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        cJSON* it;
        if (n > 0) {
            d->txns = (LTxn*)calloc((size_t)n, sizeof(LTxn));
            if (!d->txns) return -1;
        }
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            LTxn* t;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) continue;
            t = &d->txns[d->n_txns];
            memset(t, 0, sizeof(*t));
            t->id = id;
            t->case_id = LkStrOnly(it, "case_id");
            t->from = LkStrOnly(it, "from");
            t->to = LkStrOnly(it, "to");
            t->amount = LkNum(it, "amount", 0.0);
            t->at = LkStrOnly(it, "at");
            t->source = LkStrOnly(it, "source");
            t->from_n = LkNorm(t->from);
            t->to_n = LkNorm(t->to);
            t->has_t = LkParseTime(t->at, &t->t);
            t->index = d->n_txns;
            d->n_txns++;
        }
    }

    /* communications */
    arr = LkArr(root, "communications");
    if (arr) {
        int n = cJSON_GetArraySize(arr);
        cJSON* it;
        if (n > 0) {
            d->comms = (LComm*)calloc((size_t)n, sizeof(LComm));
            if (!d->comms) return -1;
        }
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            LComm* c;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) continue;
            c = &d->comms[d->n_comms];
            memset(c, 0, sizeof(*c));
            c->id = id;
            c->case_id = LkStrOnly(it, "case_id");
            c->from = LkStrOnly(it, "from");
            c->to = LkStrOnly(it, "to");
            c->type = LkStrOnly(it, "type");
            c->at = LkStrOnly(it, "at");
            c->summary = LkStrOnly(it, "summary");
            c->from_n = LkNorm(c->from);
            c->to_n = LkNorm(c->to);
            c->has_t = LkParseTime(c->at, &c->t);
            c->index = d->n_comms;
            d->n_comms++;
        }
    }

    /* 从 events 反向补充人员/车辆的 case 关联 */
    arr = LkArr(root, "events");
    if (arr) {
        cJSON* ev;
        cJSON_ArrayForEach(ev, arr) {
            const char* case_id;
            cJSON* sub;
            if (!cJSON_IsObject(ev)) continue;
            case_id = LkStrOnly(ev, "case_id");
            if (!case_id || !LkCaseKnown(d, case_id)) continue;
            sub = cJSON_GetObjectItemCaseSensitive(ev, "persons");
            if (sub && cJSON_IsArray(sub)) {
                cJSON* pid;
                cJSON_ArrayForEach(pid, sub) {
                    const char* ps = NULL;
                    if (cJSON_IsString(pid)) ps = pid->valuestring;
                    if (!ps) continue;
                    for (i = 0; i < d->n_persons; i++) {
                        if (d->persons[i].id && strcmp(d->persons[i].id, ps) == 0)
                            LkAddCaseIfKnown(d, &d->persons[i].cases, case_id);
                    }
                }
            }
            sub = cJSON_GetObjectItemCaseSensitive(ev, "vehicles");
            if (sub && cJSON_IsArray(sub)) {
                cJSON* vid;
                cJSON_ArrayForEach(vid, sub) {
                    const char* vs = NULL;
                    if (cJSON_IsString(vid)) vs = vid->valuestring;
                    if (!vs) continue;
                    for (i = 0; i < d->n_vehicles; i++) {
                        if (d->vehicles[i].id && strcmp(d->vehicles[i].id, vs) == 0)
                            LkAddCaseIfKnown(d, &d->vehicles[i].cases, case_id);
                    }
                }
            }
        }
    }

    /* 从 transactions 反向补充人员 case 关联（from/to 匹配 id/phone/bank_account） */
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        int pi;
        if (!t->case_id || !LkCaseKnown(d, t->case_id)) continue;
        pi = LkMatchPersonByTxnKey(d, t->from_n, NULL);
        if (pi >= 0) LkAddCaseIfKnown(d, &d->persons[pi].cases, t->case_id);
        pi = LkMatchPersonByTxnKey(d, t->to_n, NULL);
        if (pi >= 0) LkAddCaseIfKnown(d, &d->persons[pi].cases, t->case_id);
    }
    /* 从 communications 反向补充人员 case 关联 */
    for (i = 0; i < d->n_comms; i++) {
        LComm* c = &d->comms[i];
        int pi;
        if (!c->case_id || !LkCaseKnown(d, c->case_id)) continue;
        pi = LkMatchPersonByCommKey(d, c->from_n, NULL);
        if (pi >= 0) LkAddCaseIfKnown(d, &d->persons[pi].cases, c->case_id);
        pi = LkMatchPersonByCommKey(d, c->to_n, NULL);
        if (pi >= 0) LkAddCaseIfKnown(d, &d->persons[pi].cases, c->case_id);
    }
    return 0;
}

static void LkFreeData(LData* d) {
    int i;
    if (!d) return;
    for (i = 0; i < d->n_persons; i++) SLFree(&d->persons[i].cases);
    for (i = 0; i < d->n_vehicles; i++) SLFree(&d->vehicles[i].cases);
    for (i = 0; i < d->n_txns; i++) {
        free(d->txns[i].from_n);
        free(d->txns[i].to_n);
    }
    for (i = 0; i < d->n_comms; i++) {
        free(d->comms[i].from_n);
        free(d->comms[i].to_n);
    }
    free(d->persons);
    free(d->vehicles);
    free(d->cases);
    free(d->txns);
    free(d->comms);
    memset(d, 0, sizeof(*d));
}

/* ================================================================== */
/* 一、实体碰撞 / 跨案串并线索                                         */
/* ================================================================== */

typedef struct {
    int key_type;       /* 0 id_no, 1 phone, 2 bank_account, 3 wechat, 4 plate, 5 vin */
    char* key;          /* 规范化键（持有） */
    int is_vehicle;
    int entity;
} KeyEntry;

static const char* kKeyTypeNames[] = { "id_no", "phone", "bank_account", "wechat", "plate", "vin" };
static const char* kKeyTypeCn[] = { "身份证号", "手机号", "银行账号", "微信号", "车牌号", "车架号" };
static const double kKeyTypeConf[] = { 0.95, 0.70, 0.80, 0.65, 0.75, 0.85 };

static int KeyEntryCmp(const void* a, const void* b) {
    const KeyEntry* ea = (const KeyEntry*)a;
    const KeyEntry* eb = (const KeyEntry*)b;
    if (ea->key_type != eb->key_type) return ea->key_type - eb->key_type;
    {
        int r = strcmp(ea->key ? ea->key : "", eb->key ? eb->key : "");
        if (r != 0) return r;
    }
    if (ea->is_vehicle != eb->is_vehicle) return ea->is_vehicle - eb->is_vehicle;
    return ea->entity - eb->entity;
}

static void LkEntityLabel(const LData* d, int is_vehicle, int entity, char* buf, size_t n) {
    if (is_vehicle) {
        const LVehicle* v = &d->vehicles[entity];
        if (v->plate && v->plate[0]) snprintf(buf, n, "%s", v->plate);
        else snprintf(buf, n, "%s", v->id ? v->id : "");
    } else {
        const LPerson* p = &d->persons[entity];
        if (p->name && p->name[0]) snprintf(buf, n, "%s", p->name);
        else snprintf(buf, n, "%s", p->id ? p->id : "");
    }
}

typedef struct {
    StrList cases;
    char* key_desc;
    double conf;
} LLinkInfo;

typedef struct {
    LLinkInfo* v;
    int n;
    int cap;
} LinkInfoList;

static void LILInit(LinkInfoList* l) { l->v = NULL; l->n = 0; l->cap = 0; }

static void LILFree(LinkInfoList* l) {
    int i;
    if (!l) return;
    for (i = 0; i < l->n; i++) {
        SLFree(&l->v[i].cases);
        free(l->v[i].key_desc);
    }
    free(l->v);
    l->v = NULL; l->n = 0; l->cap = 0;
}

static int LILAdd(LinkInfoList* l, LLinkInfo* info) {
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        LLinkInfo* nv = (LLinkInfo*)realloc(l->v, (size_t)nc * sizeof(LLinkInfo));
        if (!nv) return -1;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = *info;
    return 0;
}

static int LkAddKeyEntry(KeyEntry** entries, int* n, int* cap, int key_type, int is_vehicle,
                         int entity, const char* raw) {
    char* k;
    if (!raw) return 0;
    k = LkNorm(raw);
    if (!k) return 0;
    if (*n >= *cap) {
        int nc = *cap ? *cap * 2 : 64;
        KeyEntry* ne = (KeyEntry*)realloc(*entries, (size_t)nc * sizeof(KeyEntry));
        if (!ne) { free(k); return -1; }
        *entries = ne;
        *cap = nc;
    }
    (*entries)[*n].key_type = key_type;
    (*entries)[*n].key = k;
    (*entries)[*n].is_vehicle = is_vehicle;
    (*entries)[*n].entity = entity;
    (*n)++;
    return 0;
}

static void LkBuildLinks(const LData* d, cJSON* linksArr, LinkInfoList* infos) {
    int cap = 64, n = 0, i;
    KeyEntry* entries = (KeyEntry*)malloc((size_t)cap * sizeof(KeyEntry));
    if (!entries) return;

    for (i = 0; i < d->n_persons; i++) {
        const LPerson* p = &d->persons[i];
        LkAddKeyEntry(&entries, &n, &cap, 0, 0, i, p->id_no);
        LkAddKeyEntry(&entries, &n, &cap, 1, 0, i, p->phone);
        LkAddKeyEntry(&entries, &n, &cap, 2, 0, i, p->bank_account);
        LkAddKeyEntry(&entries, &n, &cap, 3, 0, i, p->wechat);
    }
    for (i = 0; i < d->n_vehicles; i++) {
        const LVehicle* v = &d->vehicles[i];
        LkAddKeyEntry(&entries, &n, &cap, 4, 1, i, v->plate);
        LkAddKeyEntry(&entries, &n, &cap, 5, 1, i, v->vin);
    }

    if (n > 1) qsort(entries, (size_t)n, sizeof(KeyEntry), KeyEntryCmp);

    i = 0;
    while (i < n) {
        int j = i + 1;
        int k;
        int kw = entries[i].key_type;
        int is_veh = entries[i].is_vehicle;
        int distinct_entities = 0;
        int total_nodes = 0;
        StrList nodeCases;
        cJSON* linkObj = NULL;
        cJSON* nodesArr = NULL;
        double conf;
        int cross_case = 0;
        char basis[600];

        while (j < n && entries[j].key_type == kw
            && strcmp(entries[j].key, entries[i].key) == 0
            && entries[j].is_vehicle == is_veh) {
            j++;
        }
        SLInit(&nodeCases);
        conf = kKeyTypeConf[kw];

        for (k = i; k < j; k++) {
            int e = entries[k].entity;
            const StrList* cs = is_veh ? &d->vehicles[e].cases : &d->persons[e].cases;
            const char* ref_id = is_veh ? d->vehicles[e].id : d->persons[e].id;
            int c;
            distinct_entities++;
            for (c = 0; c < cs->n; c++) {
                char label[256];
                char case_no_buf[128];
                const char* case_no;
                cJSON* nd;
                if (!ref_id || !ref_id[0]) continue;
                if (!linkObj) {
                    linkObj = cJSON_CreateObject();
                    nodesArr = cJSON_CreateArray();
                    cJSON_AddStringToObject(linkObj, "type", is_veh ? "vehicle" : "person");
                    cJSON_AddStringToObject(linkObj, "key_type", kKeyTypeNames[kw]);
                    cJSON_AddStringToObject(linkObj, "key", entries[i].key);
                    cJSON_AddItemToObject(linkObj, "nodes", nodesArr);
                }
                nd = cJSON_CreateObject();
                LkEntityLabel(d, is_veh, e, label, sizeof(label));
                cJSON_AddStringToObject(nd, "case_id", cs->v[c]);
                case_no = LkFindCaseNo(d->cases, d->n_cases, cs->v[c]);
                if (case_no) {
                    snprintf(case_no_buf, sizeof(case_no_buf), "%s", case_no);
                    cJSON_AddStringToObject(nd, "case_no", case_no_buf);
                }
                cJSON_AddStringToObject(nd, "ref_type", is_veh ? "vehicle" : "person");
                cJSON_AddStringToObject(nd, "ref_id", ref_id);
                cJSON_AddStringToObject(nd, "label", label);
                cJSON_AddItemToArray(nodesArr, nd);
                total_nodes++;
                SLAddUnique(&nodeCases, cs->v[c]);
            }
        }

        if (nodeCases.n >= 2) {
            LLinkInfo info;
            char kd[320];
            cross_case = 1;
            if (distinct_entities >= 2) conf += 0.03;
            conf = LkRound(conf > 0.99 ? 0.99 : conf, 3);
            snprintf(basis, sizeof(basis),
                "按%s规范化（去空白/连字符、ASCII 转大写）后一致：%s；涉及 %d 个案件、%d 条%s记录",
                kKeyTypeCn[kw], entries[i].key, nodeCases.n, distinct_entities,
                is_veh ? "车辆" : "人员");
            cJSON_AddBoolToObject(linkObj, "cross_case", 1);
            cJSON_AddNumberToObject(linkObj, "confidence", conf);
            cJSON_AddStringToObject(linkObj, "basis", basis);
            cJSON_AddItemToArray(linksArr, linkObj);

            SLInit(&info.cases);
            {
                int c;
                for (c = 0; c < nodeCases.n; c++) SLAddUnique(&info.cases, nodeCases.v[c]);
            }
            snprintf(kd, sizeof(kd), "%s:%s", kKeyTypeNames[kw], entries[i].key);
            info.key_desc = LkDup(kd);
            info.conf = conf;
            LILAdd(infos, &info);
        } else if (total_nodes >= 2) {
            cross_case = 0;
            conf = LkRound(conf, 3);
            snprintf(basis, sizeof(basis),
                "按%s规范化（去空白/连字符、ASCII 转大写）后一致：%s；同案内 %d 条%s记录共享该键（不构成跨案串并）",
                kKeyTypeCn[kw], entries[i].key, distinct_entities,
                is_veh ? "车辆" : "人员");
            cJSON_AddBoolToObject(linkObj, "cross_case", 0);
            cJSON_AddNumberToObject(linkObj, "confidence", conf);
            cJSON_AddStringToObject(linkObj, "basis", basis);
            cJSON_AddItemToArray(linksArr, linkObj);
        } else if (linkObj) {
            cJSON_Delete(linkObj);
        }
        SLFree(&nodeCases);
        i = j;
    }

    for (i = 0; i < n; i++) free(entries[i].key);
    free(entries);
}

/* 并查集 */
static int LkUFFind(int* parent, int x) {
    while (parent[x] != x) {
        parent[x] = parent[parent[x]];
        x = parent[x];
    }
    return x;
}

static int LkUFIndexOf(const StrList* ids, const char* s) {
    int i;
    for (i = 0; i < ids->n; i++) {
        if (strcmp(ids->v[i], s) == 0) return i;
    }
    return -1;
}

static void LkBuildClusters(cJSON* clustersArr, const LinkInfoList* infos) {
    StrList allCases;
    int* parent = NULL;
    unsigned char* inComp = NULL;
    int i;

    SLInit(&allCases);
    for (i = 0; i < infos->n; i++) {
        int c;
        for (c = 0; c < infos->v[i].cases.n; c++) SLAddUnique(&allCases, infos->v[i].cases.v[c]);
    }
    if (allCases.n < 2) { SLFree(&allCases); return; }
    SLSort(&allCases);
    parent = (int*)malloc((size_t)allCases.n * sizeof(int));
    inComp = (unsigned char*)calloc((size_t)allCases.n, 1);
    if (!parent || !inComp) { free(parent); free(inComp); SLFree(&allCases); return; }
    for (i = 0; i < allCases.n; i++) parent[i] = i;

    for (i = 0; i < infos->n; i++) {
        int c, first = -1;
        for (c = 0; c < infos->v[i].cases.n; c++) {
            int idx = LkUFIndexOf(&allCases, infos->v[i].cases.v[c]);
            if (idx < 0) continue;
            if (first < 0) first = idx;
            else {
                int ra = LkUFFind(parent, first);
                int rb = LkUFFind(parent, idx);
                if (ra != rb) parent[rb] = ra;
            }
        }
    }

    for (i = 0; i < allCases.n; i++) {
        int root = LkUFFind(parent, i);
        int cnt = 0, c;
        StrList shared;
        cJSON* cl;
        double sumConf = 0.0;
        int linkCnt = 0;
        double strength;
        if (inComp[root]) continue;
        for (c = 0; c < allCases.n; c++) {
            if (LkUFFind(parent, c) == root) cnt++;
        }
        if (cnt < 2) { inComp[root] = 1; continue; }
        inComp[root] = 1;

        SLInit(&shared);
        for (c = 0; c < infos->n; c++) {
            if (infos->v[c].cases.n == 0) continue;
            if (LkUFIndexOf(&allCases, infos->v[c].cases.v[0]) < 0) continue;
            if (LkUFFind(parent, LkUFIndexOf(&allCases, infos->v[c].cases.v[0])) == root) {
                if (infos->v[c].key_desc) SLAddUnique(&shared, infos->v[c].key_desc);
                sumConf += infos->v[c].conf;
                linkCnt++;
            }
        }
        SLSort(&shared);
        if (linkCnt > 0) {
            double avg = sumConf / linkCnt;
            strength = 0.6 * avg
                + 0.25 * (linkCnt >= 3 ? 1.0 : linkCnt / 3.0)
                + 0.15 * (shared.n >= 3 ? 1.0 : shared.n / 3.0);
        } else {
            strength = 0.5;
        }
        strength = LkRound(strength > 0.99 ? 0.99 : strength, 3);

        cl = cJSON_CreateObject();
        {
            cJSON* casesArr = cJSON_CreateArray();
            for (c = 0; c < allCases.n; c++) {
                if (LkUFFind(parent, c) == root)
                    cJSON_AddItemToArray(casesArr, cJSON_CreateString(allCases.v[c]));
            }
            cJSON_AddItemToObject(cl, "cases", casesArr);
        }
        {
            cJSON* skArr = cJSON_CreateArray();
            for (c = 0; c < shared.n; c++)
                cJSON_AddItemToArray(skArr, cJSON_CreateString(shared.v[c]));
            cJSON_AddItemToObject(cl, "shared_keys", skArr);
        }
        cJSON_AddNumberToObject(cl, "strength", strength);
        cJSON_AddNumberToObject(cl, "link_count", linkCnt);
        cJSON_AddItemToArray(clustersArr, cl);
        SLFree(&shared);
    }

    free(parent);
    free(inComp);
    SLFree(&allCases);
}

/* ================================================================== */
/* 二、时空轨迹与冲突                                                  */
/* ================================================================== */

static int TPointCmp(const void* a, const void* b) {
    const TPoint* pa = (const TPoint*)a;
    const TPoint* pb = (const TPoint*)b;
    if (pa->has_t != pb->has_t) return pb->has_t - pa->has_t; /* 可解析的在前 */
    if (pa->has_t) {
        if (pa->t < pb->t) return -1;
        if (pa->t > pb->t) return 1;
    }
    {
        int r = strcmp(pa->source_id ? pa->source_id : "", pb->source_id ? pb->source_id : "");
        if (r != 0) return r;
    }
    {
        int r = strcmp(pa->source_type ? pa->source_type : "", pb->source_type ? pb->source_type : "");
        if (r != 0) return r;
    }
    return pa->order - pb->order;
}

typedef struct {
    int pi;
    int pj;
    double delta;
} LConflictPair;

static int ConflictPairCmp(const void* a, const void* b) {
    const LConflictPair* ca = (const LConflictPair*)a;
    const LConflictPair* cb = (const LConflictPair*)b;
    if (ca->delta < cb->delta) return -1;
    if (ca->delta > cb->delta) return 1;
    if (ca->pi != cb->pi) return ca->pi - cb->pi;
    return ca->pj - cb->pj;
}

static cJSON* LkConflictPointObj(const TPoint* p) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "source_type", p->source_type ? p->source_type : "");
    cJSON_AddStringToObject(o, "source_id", p->source_id ? p->source_id : "");
    cJSON_AddStringToObject(o, "case_id", p->case_id ? p->case_id : "");
    cJSON_AddStringToObject(o, "at", p->at ? p->at : "");
    cJSON_AddStringToObject(o, "location", p->location ? p->location : "");
    cJSON_AddStringToObject(o, "kind", p->kind ? p->kind : "");
    return o;
}

static void LkEmitEntityTrajectory(const LData* d, const LkConfig* cfg, int is_vehicle,
                                   int entity, PointList* pl,
                                   cJSON* trajArr, cJSON* conflictsArr, int* conflictTotal) {
    char label[256];
    const char* entity_id = is_vehicle ? d->vehicles[entity].id : d->persons[entity].id;
    cJSON* tobj;
    cJSON* ptsArr;
    StrList cases;
    int i;
    int firstParsed = -1, lastParsed = -1;

    if (!entity_id || !pl || pl->n <= 0) return;
    qsort(pl->v, (size_t)pl->n, sizeof(TPoint), TPointCmp);
    if (pl->n > 1 && (pl->v[0].source_id == NULL || entity_id == NULL)) return;

    LkEntityLabel(d, is_vehicle, entity, label, sizeof(label));
    SLInit(&cases);
    tobj = cJSON_CreateObject();
    cJSON_AddStringToObject(tobj, "entity_type", is_vehicle ? "vehicle" : "person");
    cJSON_AddStringToObject(tobj, "entity_id", entity_id);
    cJSON_AddStringToObject(tobj, "label", label);
    ptsArr = cJSON_CreateArray();
    for (i = 0; i < pl->n; i++) {
        TPoint* p = &pl->v[i];
        cJSON* po = cJSON_CreateObject();
        cJSON_AddStringToObject(po, "at", p->at ? p->at : "");
        cJSON_AddStringToObject(po, "case_id", p->case_id ? p->case_id : "");
        cJSON_AddStringToObject(po, "source_type", p->source_type ? p->source_type : "");
        cJSON_AddStringToObject(po, "source_id", p->source_id ? p->source_id : "");
        cJSON_AddStringToObject(po, "kind", p->kind ? p->kind : "");
        cJSON_AddStringToObject(po, "summary", p->summary ? p->summary : "");
        if (p->location && p->location[0])
            cJSON_AddStringToObject(po, "location", p->location);
        cJSON_AddItemToArray(ptsArr, po);
        if (p->case_id && p->case_id[0]) SLAddUnique(&cases, p->case_id);
        if (p->has_t) {
            if (firstParsed < 0) firstParsed = i;
            lastParsed = i;
        }
    }
    cJSON_AddItemToObject(tobj, "points", ptsArr);
    if (firstParsed >= 0 && lastParsed >= 0) {
        cJSON* span = cJSON_CreateObject();
        double minutes = (pl->v[lastParsed].t - pl->v[firstParsed].t) / 60.0;
        if (minutes < 0) minutes = 0;
        cJSON_AddStringToObject(span, "from", pl->v[firstParsed].at ? pl->v[firstParsed].at : "");
        cJSON_AddStringToObject(span, "to", pl->v[lastParsed].at ? pl->v[lastParsed].at : "");
        cJSON_AddNumberToObject(span, "minutes", LkRound(minutes, 1));
        cJSON_AddItemToObject(tobj, "span", span);
    } else {
        cJSON_AddNullToObject(tobj, "span");
    }
    cJSON_AddNumberToObject(tobj, "case_count", cases.n);
    cJSON_AddNumberToObject(tobj, "point_count", pl->n);
    cJSON_AddItemToArray(trajArr, tobj);
    SLFree(&cases);

    /* 时空冲突：时间可解析、location 非空且不同、时间差 <= window */
    {
        LConflictPair* cp = NULL;
        int cpN = 0, cpCap = 0;
        double windowSec = cfg->window_minutes * 60.0;
        for (i = 0; i < pl->n; i++) {
            TPoint* a = &pl->v[i];
            int j;
            if (!a->has_t || !a->location || !a->location[0]) continue;
            for (j = i + 1; j < pl->n; j++) {
                TPoint* b = &pl->v[j];
                double dt;
                char* la;
                char* lb;
                if (!b->has_t || !b->location || !b->location[0]) continue;
                dt = fabs(a->t - b->t);
                if (dt > windowSec) continue;
                if (a->source_type && b->source_type && a->source_id && b->source_id &&
                    strcmp(a->source_type, b->source_type) == 0 &&
                    strcmp(a->source_id, b->source_id) == 0) continue;
                la = LkLocNorm(a->location);
                lb = LkLocNorm(b->location);
                if (!la || !lb) { free(la); free(lb); continue; }
                if (strcmp(la, lb) == 0) { free(la); free(lb); continue; }
                free(la);
                free(lb);
                if (cpN >= cpCap) {
                    int nc = cpCap ? cpCap * 2 : 8;
                    LConflictPair* np = (LConflictPair*)realloc(cp, (size_t)nc * sizeof(LConflictPair));
                    if (!np) break;
                    cp = np;
                    cpCap = nc;
                }
                cp[cpN].pi = i;
                cp[cpN].pj = j;
                cp[cpN].delta = LkRound(dt / 60.0, 1);
                cpN++;
            }
        }
        if (cpN > 0) {
            cJSON* cobj = cJSON_CreateObject();
            cJSON* carr = cJSON_CreateArray();
            if (cpN > 1) qsort(cp, (size_t)cpN, sizeof(LConflictPair), ConflictPairCmp);
            cJSON_AddStringToObject(cobj, "entity_id", entity_id);
            cJSON_AddStringToObject(cobj, "entity_type", is_vehicle ? "vehicle" : "person");
            cJSON_AddStringToObject(cobj, "label", label);
            for (i = 0; i < cpN; i++) {
                TPoint* a = &pl->v[cp[i].pi];
                TPoint* b = &pl->v[cp[i].pj];
                cJSON* co = cJSON_CreateObject();
                char reason[512];
                snprintf(reason, sizeof(reason),
                    "同一实体在 %.1f 分钟内分别出现于不同地点“%s”与“%s”（时间窗阈值 %.1f 分钟），二者不可并存，建议核实记录真实性或行程可能性",
                    cp[i].delta, a->location ? a->location : "", b->location ? b->location : "",
                    cfg->window_minutes);
                cJSON_AddItemToObject(co, "a", LkConflictPointObj(a));
                cJSON_AddItemToObject(co, "b", LkConflictPointObj(b));
                cJSON_AddNumberToObject(co, "delta_minutes", cp[i].delta);
                cJSON_AddStringToObject(co, "reason", reason);
                cJSON_AddItemToArray(carr, co);
                (*conflictTotal)++;
            }
            cJSON_AddItemToObject(cobj, "conflicts", carr);
            cJSON_AddItemToArray(conflictsArr, cobj);
        }
        free(cp);
    }
}

static void LkBuildTrajectories(cJSON* root, const LData* d, const LkConfig* cfg,
                                cJSON* trajArr, cJSON* conflictsArr, int* conflictTotal) {
    PointList* ppl = NULL;
    PointList* vpl = NULL;
    cJSON* evArr;
    int i;

    if (d->n_persons > 0) {
        ppl = (PointList*)calloc((size_t)d->n_persons, sizeof(PointList));
        if (!ppl) return;
        for (i = 0; i < d->n_persons; i++) PLInit(&ppl[i]);
    }
    if (d->n_vehicles > 0) {
        vpl = (PointList*)calloc((size_t)d->n_vehicles, sizeof(PointList));
        if (!vpl) { if (ppl) { for (i = 0; i < d->n_persons; i++) PLFree(&ppl[i]); free(ppl); } return; }
        for (i = 0; i < d->n_vehicles; i++) PLInit(&vpl[i]);
    }

    /* events */
    evArr = LkArr(root, "events");
    if (evArr) {
        cJSON* ev;
        int seq = 0;
        cJSON_ArrayForEach(ev, evArr) {
            const char* eid;
            const char* case_id;
            const char* at;
            const char* kind;
            const char* detail;
            const char* location;
            double t;
            int has_t;
            cJSON* sub;
            if (!cJSON_IsObject(ev)) continue;
            eid = LkStrOnly(ev, "id");
            at = LkStrOnly(ev, "at");
            if (!eid || !at) continue;
            case_id = LkStrOnly(ev, "case_id");
            kind = LkStrOnly(ev, "kind");
            detail = LkStrOnly(ev, "detail");
            location = LkStrOnly(ev, "location");
            has_t = LkParseTime(at, &t);

            sub = cJSON_GetObjectItemCaseSensitive(ev, "persons");
            if (sub && cJSON_IsArray(sub) && ppl) {
                cJSON* pid;
                cJSON_ArrayForEach(pid, sub) {
                    const char* ps = cJSON_IsString(pid) ? pid->valuestring : NULL;
                    int pi;
                    if (!ps) continue;
                    for (pi = 0; pi < d->n_persons; pi++) {
                        if (d->persons[pi].id && strcmp(d->persons[pi].id, ps) == 0) {
                            TPoint p;
                            memset(&p, 0, sizeof(p));
                            p.t = t; p.has_t = has_t; p.at = at; p.case_id = case_id;
                            p.source_type = "event"; p.source_id = eid;
                            p.kind = kind ? kind : "event"; p.summary = detail;
                            p.location = location;
                            p.order = seq;
                            PLAdd(&ppl[pi], &p);
                            break; /* id 唯一，找到即止 */
                        }
                    }
                }
            }
            sub = cJSON_GetObjectItemCaseSensitive(ev, "vehicles");
            if (sub && cJSON_IsArray(sub) && vpl) {
                cJSON* vid;
                cJSON_ArrayForEach(vid, sub) {
                    const char* vs = cJSON_IsString(vid) ? vid->valuestring : NULL;
                    int vi;
                    if (!vs) continue;
                    for (vi = 0; vi < d->n_vehicles; vi++) {
                        if (d->vehicles[vi].id && strcmp(d->vehicles[vi].id, vs) == 0) {
                            TPoint p;
                            memset(&p, 0, sizeof(p));
                            p.t = t; p.has_t = has_t; p.at = at; p.case_id = case_id;
                            p.source_type = "event"; p.source_id = eid;
                            p.kind = kind ? kind : "event"; p.summary = detail;
                            p.location = location;
                            p.order = seq;
                            PLAdd(&vpl[vi], &p);
                            break;
                        }
                    }
                }
            }
            seq++;
        }
    }

    /* transactions -> 人员轨迹点 */
    if (ppl) {
        for (i = 0; i < d->n_txns; i++) {
            LTxn* t = &d->txns[i];
            int pi;
            if (!t->at) continue;
            for (pi = 0; pi < d->n_persons; pi++) {
                LPerson* p = &d->persons[pi];
                int hitFrom, hitTo;
                if (!p->id) continue;
                hitFrom = LkPersonHasAlias(p, t->from_n);
                hitTo = LkPersonHasAlias(p, t->to_n);
                if (!hitFrom && !hitTo) continue;
                {
                    TPoint pt;
                    char* summary = (char*)malloc(256);
                    memset(&pt, 0, sizeof(pt));
                    if (!summary) continue;
                    snprintf(summary, 256, "转账 %s → %s，金额 %.2f",
                             t->from ? t->from : "?", t->to ? t->to : "?", t->amount);
                    pt.t = t->t; pt.has_t = t->has_t; pt.at = t->at; pt.case_id = t->case_id;
                    pt.source_type = "transaction"; pt.source_id = t->id;
                    pt.kind = "transaction";
                    pt.summary = summary; pt.summary_owned = summary;
                    pt.order = 100000 + t->index;
                    PLAdd(&ppl[pi], &pt);
                }
            }
        }
        /* communications -> 人员轨迹点 */
        for (i = 0; i < d->n_comms; i++) {
            LComm* c = &d->comms[i];
            int pi;
            if (!c->at) continue;
            for (pi = 0; pi < d->n_persons; pi++) {
                LPerson* p = &d->persons[pi];
                int hitFrom, hitTo;
                if (!p->id) continue;
                hitFrom = LkPersonHasCommAlias(p, c->from_n);
                hitTo = LkPersonHasCommAlias(p, c->to_n);
                if (!hitFrom && !hitTo) continue;
                {
                    TPoint pt;
                    char* summary;
                    memset(&pt, 0, sizeof(pt));
                    if (c->summary && c->summary[0]) {
                        pt.summary = c->summary;
                        pt.summary_owned = NULL;
                    } else {
                        summary = (char*)malloc(256);
                        if (!summary) continue;
                        snprintf(summary, 256, "通信 %s → %s（%s）",
                                 c->from ? c->from : "?", c->to ? c->to : "?", c->type ? c->type : "未知");
                        pt.summary = summary;
                        pt.summary_owned = summary;
                    }
                    pt.t = c->t; pt.has_t = c->has_t; pt.at = c->at; pt.case_id = c->case_id;
                    pt.source_type = "communication"; pt.source_id = c->id;
                    pt.kind = c->type ? c->type : "communication";
                    pt.order = 200000 + c->index;
                    PLAdd(&ppl[pi], &pt);
                }
            }
        }
    }

    if (ppl) {
        for (i = 0; i < d->n_persons; i++)
            LkEmitEntityTrajectory(d, cfg, 0, i, &ppl[i], trajArr, conflictsArr, conflictTotal);
    }
    if (vpl) {
        for (i = 0; i < d->n_vehicles; i++)
            LkEmitEntityTrajectory(d, cfg, 1, i, &vpl[i], trajArr, conflictsArr, conflictTotal);
    }

    if (ppl) {
        for (i = 0; i < d->n_persons; i++) PLFree(&ppl[i]);
        free(ppl);
    }
    if (vpl) {
        for (i = 0; i < d->n_vehicles; i++) PLFree(&vpl[i]);
        free(vpl);
    }
}

/* ================================================================== */
/* 三、资金异常                                                        */
/* ================================================================== */

static void LkPartyDisplay(const LData* d, const char* normKey, const LTxn* t, char* out, size_t n) {
    int pi = LkMatchPersonByTxnKey(d, normKey, NULL);
    if (pi >= 0 && d->persons[pi].id) {
        snprintf(out, n, "%s", d->persons[pi].id);
        return;
    }
    if (t) {
        const char* raw = NULL;
        if (t->from_n && normKey && strcmp(t->from_n, normKey) == 0) raw = t->from;
        else if (t->to_n && normKey && strcmp(t->to_n, normKey) == 0) raw = t->to;
        if (raw) {
            snprintf(out, n, "%s", raw);
            return;
        }
    }
    snprintf(out, n, "%s", normKey ? normKey : "");
}

typedef struct {
    const char* key;
    int txn;
    int side;
} PartyEntry;

static int PartyEntryCmp(const void* a, const void* b) {
    const PartyEntry* pa = (const PartyEntry*)a;
    const PartyEntry* pb = (const PartyEntry*)b;
    int r = strcmp(pa->key, pb->key);
    if (r != 0) return r;
    if (pa->txn != pb->txn) return pa->txn - pb->txn;
    return pa->side - pb->side;
}

/* 高频交易群：同一 from 或 to 在 24h 窗口内 >= 阈值笔数 或 >= 金额阈值 */
static void LkFinanceHighFrequency(const LData* d, const LkConfig* cfg, cJSON* sigArr) {
    PartyEntry* ent;
    int nEnt = 0;
    int i, k;
    unsigned char* marked;
    int* markedList;
    int markedN;

    if (d->n_txns <= 0) return;
    ent = (PartyEntry*)malloc((size_t)d->n_txns * 2 * sizeof(PartyEntry));
    if (!ent) return;
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        if (t->from_n) { ent[nEnt].key = t->from_n; ent[nEnt].txn = i; ent[nEnt].side = 0; nEnt++; }
        if (t->to_n) { ent[nEnt].key = t->to_n; ent[nEnt].txn = i; ent[nEnt].side = 1; nEnt++; }
    }
    if (nEnt == 0) { free(ent); return; }
    qsort(ent, (size_t)nEnt, sizeof(PartyEntry), PartyEntryCmp);
    marked = (unsigned char*)calloc((size_t)d->n_txns, 1);
    markedList = (int*)malloc((size_t)d->n_txns * sizeof(int));
    if (!marked || !markedList) { free(marked); free(markedList); free(ent); return; }

    i = 0;
    while (i < nEnt) {
        int j = i + 1;
        int* idx = NULL;
        int idxN = 0;
        int* sorted = NULL;
        double* prefix = NULL;
        int m = 0;
        const char* key = ent[i].key;
        while (j < nEnt && strcmp(ent[j].key, key) == 0) j++;

        /* 收集组内唯一交易（按输入序） */
        idx = (int*)malloc((size_t)(j - i) * sizeof(int));
        if (!idx) { i = j; continue; }
        for (k = i; k < j; k++) {
            if (idxN == 0 || idx[idxN - 1] != ent[k].txn) idx[idxN++] = ent[k].txn;
        }
        /* 仅时间可解析的交易进入 24h 窗口分析 */
        sorted = (int*)malloc((size_t)idxN * sizeof(int));
        if (!sorted) { free(idx); i = j; continue; }
        for (k = 0; k < idxN; k++) {
            if (d->txns[idx[k]].has_t) sorted[m++] = idx[k];
        }
        /* 按时间升序（简单插入排序，m 通常较小） */
        for (k = 1; k < m; k++) {
            int v = sorted[k];
            int p = k - 1;
            while (p >= 0) {
                const LTxn* a = &d->txns[sorted[p]];
                const LTxn* b = &d->txns[v];
                if (a->t < b->t || (a->t == b->t && a->index <= b->index)) break;
                sorted[p + 1] = sorted[p];
                p--;
            }
            sorted[p + 1] = v;
        }
        if (m > 0) {
            double maxSum = 0.0;
            int maxCnt = 0;
            int l = 0, r;
            int anyHit = 0;
            prefix = (double*)malloc((size_t)(m + 1) * sizeof(double));
            if (!prefix) { free(idx); free(sorted); i = j; continue; }
            prefix[0] = 0.0;
            for (k = 0; k < m; k++) {
                double amt = d->txns[sorted[k]].amount;
                if (amt < 0) amt = 0;
                prefix[k + 1] = prefix[k] + amt;
            }
            markedN = 0;
            for (r = 0; r < m; r++) {
                double sum;
                int cnt;
                while (l < r && d->txns[sorted[r]].t - d->txns[sorted[l]].t > 86400.0) l++;
                cnt = r - l + 1;
                sum = prefix[r + 1] - prefix[l];
                if (cnt > maxCnt) maxCnt = cnt;
                if (sum > maxSum) maxSum = sum;
                if (cnt >= cfg->txn_count_threshold || sum >= cfg->txn_amount_threshold) {
                    int q;
                    anyHit = 1;
                    for (q = l; q <= r; q++) {
                        int ti = sorted[q];
                        if (!marked[ti]) {
                            marked[ti] = 1;
                            markedList[markedN++] = ti;
                        }
                    }
                }
            }
            if (anyHit && markedN > 0) {
                /* 按输入序输出 refs */
                int q;
                double total = 0.0;
                char entity[256];
                char detail[768];
                cJSON* sig = cJSON_CreateObject();
                cJSON* refs = cJSON_CreateArray();
                cJSON* ents = cJSON_CreateArray();
                int both = 0;
                /* 标记排序（输入序） */
                for (q = 1; q < markedN; q++) {
                    int v = markedList[q];
                    int p = q - 1;
                    while (p >= 0 && markedList[p] > v) { markedList[p + 1] = markedList[p]; p--; }
                    markedList[p + 1] = v;
                }
                for (q = 0; q < markedN; q++) {
                    const LTxn* t = &d->txns[markedList[q]];
                    total += t->amount;
                    cJSON_AddItemToArray(refs, cJSON_CreateString(t->id));
                    marked[markedList[q]] = 0;
                }
                LkPartyDisplay(d, key, &d->txns[markedList[0]], entity, sizeof(entity));
                cJSON_AddStringToObject(sig, "type", "high_frequency");
                cJSON_AddItemToObject(sig, "refs", refs);
                cJSON_AddItemToArray(ents, cJSON_CreateString(entity));
                cJSON_AddItemToObject(sig, "entities", ents);
                cJSON_AddNumberToObject(sig, "amount_total", LkRound(total, 2));
                {
                    int hitCnt = maxCnt >= cfg->txn_count_threshold;
                    int hitAmt = maxSum >= cfg->txn_amount_threshold;
                    both = hitCnt && hitAmt;
                    snprintf(detail, sizeof(detail),
                        "主体 %s 在任意 24 小时时间窗内最多出现 %d 笔交易（窗口金额合计峰值 %.2f），达到高频阈值（笔数>=%d 或金额>=%.2f），命中交易合计 %.2f",
                        entity, maxCnt, maxSum, cfg->txn_count_threshold,
                        cfg->txn_amount_threshold, total);
                    cJSON_AddStringToObject(sig, "detail", detail);
                    cJSON_AddNumberToObject(sig, "confidence", LkRound(both ? 0.8 : 0.65, 3));
                }
                cJSON_AddItemToArray(sigArr, sig);
            }
            free(prefix);
        }
        free(idx);
        free(sorted);
        i = j;
    }
    free(marked);
    free(markedList);
    free(ent);
}

/* 循环转账检测上下文 */
typedef struct {
    int from;
    int to;
    int txn;
} LEdge;

typedef struct {
    const LData* d;
    int nNodes;
    LEdge* edges;
    int nEdges;
    const char** nodeKeys;     /* 非持有：txns[].from_n/to_n 或节点键（持有 dup） */
    char** nodeKeysOwned;
    const char** nodeDisplay;  /* 非持有：输入原始 from/to 字符串 */
    StrList seen;
    cJSON* sigArr;
    int limit;
    int count;
} CycleCtx;

static int LkNodeFind(const CycleCtx* c, const char* key) {
    int i;
    for (i = 0; i < c->nNodes; i++) {
        if (strcmp(c->nodeKeys[i], key) == 0) return i;
    }
    return -1;
}

static void LkCycleDfs(CycleCtx* c, int start, int depth, int* pathNodes, int* pathTxns,
                       unsigned char* visited) {
    int cur = pathNodes[depth - 1];
    int e;
    const LTxn* prev = (depth >= 2) ? &c->d->txns[pathTxns[depth - 2]] : NULL;
    for (e = 0; e < c->nEdges; e++) {
        LEdge* ed = &c->edges[e];
        const LTxn* t;
        int next;
        if (ed->from != cur) continue;
        if (c->count >= c->limit) return;
        next = ed->to;
        t = &c->d->txns[ed->txn];
        if (!t->has_t) continue;
        if (prev) {
            if (t->t < prev->t) continue;
            if (t->amount > prev->amount * 1.000001 + 1e-9) continue;
        }
        if (next == start) {
            if (depth >= 2 && depth <= LK_CYCLE_MAX_LEN) {
                /* 规范化环：旋转到最小节点键开头 */
                int minIdx = 0, i;
                char canon[1024];
                size_t pos = 0;
                double total = 0.0;
                for (i = 1; i < depth; i++) {
                    if (strcmp(c->nodeKeys[pathNodes[i]], c->nodeKeys[pathNodes[minIdx]]) < 0) minIdx = i;
                }
                canon[0] = 0;
                canon[sizeof(canon) - 1] = 0;
                for (i = 0; i < depth; i++) {
                    int ni = pathNodes[(minIdx + i) % depth];
                    const char* k = c->nodeKeys[ni];
                    size_t kl = strlen(k);
                    if (pos + kl + 2 >= sizeof(canon) - 1) break;
                    memcpy(canon + pos, k, kl);
                    pos += kl;
                    if (i + 1 < depth) canon[pos++] = '|';
                }
                canon[pos] = 0;
                if (!SLContains(&c->seen, canon)) {
                    cJSON* sig;
                    cJSON* refs;
                    cJSON* ents;
                    char detail[1024];
                    char disp[512];
                    size_t dpos = 0;
                    SLAdd(&c->seen, canon);
                    c->count++;
                    disp[0] = 0;
                    dpos = 0;
                    for (i = 0; i < depth; i++) {
                        const char* dv = c->nodeDisplay[pathNodes[i]];
                        if (dpos + strlen(dv) + 4 < sizeof(disp)) {
                            if (i > 0) disp[dpos++] = '>';
                            strcpy(disp + dpos, dv);
                            dpos += strlen(dv);
                        }
                    }
                    if (dpos + 4 < sizeof(disp)) {
                        const char* firstDv = c->nodeDisplay[pathNodes[0]];
                        if (dpos + strlen(firstDv) + 2 < sizeof(disp)) {
                            disp[dpos++] = '>';
                            strcpy(disp + dpos, firstDv);
                            dpos += strlen(firstDv);
                            disp[dpos] = 0;
                        }
                    }
                    refs = cJSON_CreateArray();
                    ents = cJSON_CreateArray();
                    for (i = 0; i < depth - 1; i++) {
                        const LTxn* pt = &c->d->txns[pathTxns[i]];
                        cJSON_AddItemToArray(refs, cJSON_CreateString(pt->id));
                        total += pt->amount;
                    }
                    cJSON_AddItemToArray(refs, cJSON_CreateString(t->id));
                    total += t->amount;
                    for (i = 0; i < depth; i++)
                        cJSON_AddItemToArray(ents, cJSON_CreateString(c->nodeDisplay[pathNodes[i]]));
                    sig = cJSON_CreateObject();
                    cJSON_AddStringToObject(sig, "type", "cycle");
                    cJSON_AddItemToObject(sig, "refs", refs);
                    cJSON_AddItemToObject(sig, "entities", ents);
                    cJSON_AddNumberToObject(sig, "amount_total", LkRound(total, 2));
                    snprintf(detail, sizeof(detail),
                        "资金循环 %s，共 %d 笔交易，时间非递减且金额逐级不增，金额合计 %.2f，疑似循环转账/资金回流",
                        disp, depth, total);
                    cJSON_AddStringToObject(sig, "detail", detail);
                    cJSON_AddNumberToObject(sig, "confidence", 0.75);
                    cJSON_AddItemToArray(c->sigArr, sig);
                }
            }
            continue;
        }
        if (depth >= LK_CYCLE_MAX_LEN) continue;
        if (visited[next]) continue;
        visited[next] = 1;
        pathNodes[depth] = next;
        pathTxns[depth - 1] = ed->txn;
        LkCycleDfs(c, start, depth + 1, pathNodes, pathTxns, visited);
        visited[next] = 0;
        if (c->count >= c->limit) return;
    }
}

static void LkFinanceCycles(const LData* d, cJSON* sigArr, int* signalCount) {
    StrList keys;
    CycleCtx c;
    int i, eN = 0;
    int* outStart = NULL;
    int* cursor = NULL;
    LEdge* tmpEdges = NULL;
    int* edgeOrder = NULL;

    if (d->n_txns <= 0) return;
    SLInit(&keys);
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        if (t->from_n) SLAddUnique(&keys, t->from_n);
        if (t->to_n) SLAddUnique(&keys, t->to_n);
    }
    SLSort(&keys);
    if (keys.n < 2) { SLFree(&keys); return; }

    memset(&c, 0, sizeof(c));
    c.d = d;
    c.nNodes = keys.n;
    c.nodeKeys = (const char**)malloc((size_t)keys.n * sizeof(char*));
    c.nodeKeysOwned = (char**)malloc((size_t)keys.n * sizeof(char*));
    c.nodeDisplay = (const char**)calloc((size_t)keys.n, sizeof(char*));
    if (!c.nodeKeys || !c.nodeKeysOwned || !c.nodeDisplay) {
        free(c.nodeKeys); free(c.nodeKeysOwned); free(c.nodeDisplay); SLFree(&keys);
        return;
    }
    for (i = 0; i < keys.n; i++) {
        c.nodeKeysOwned[i] = LkDup(keys.v[i]);
        c.nodeKeys[i] = c.nodeKeysOwned[i];
    }
    SLInit(&c.seen);
    c.sigArr = sigArr;
    c.limit = 64;
    if (*signalCount >= c.limit) { c.limit = 0; }

    /* 节点显示值：取输入中首个原始 from/to */
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        if (t->from_n) {
            int ni = LkNodeFind(&c, t->from_n);
            if (ni >= 0 && !c.nodeDisplay[ni] && t->from) c.nodeDisplay[ni] = t->from;
        }
        if (t->to_n) {
            int ni = LkNodeFind(&c, t->to_n);
            if (ni >= 0 && !c.nodeDisplay[ni] && t->to) c.nodeDisplay[ni] = t->to;
        }
    }
    for (i = 0; i < c.nNodes; i++)
        if (!c.nodeDisplay[i]) c.nodeDisplay[i] = c.nodeKeys[i];

    /* 收集有向边（from != to，且时间可解析；仅解析成功的边参与） */
    tmpEdges = (LEdge*)malloc((size_t)d->n_txns * sizeof(LEdge));
    if (!tmpEdges) goto cleanup;
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        int fi, ti;
        if (!t->from_n || !t->to_n) continue;
        if (strcmp(t->from_n, t->to_n) == 0) continue;
        if (!t->has_t) continue;
        fi = LkNodeFind(&c, t->from_n);
        ti = LkNodeFind(&c, t->to_n);
        if (fi < 0 || ti < 0) continue;
        tmpEdges[eN].from = fi;
        tmpEdges[eN].to = ti;
        tmpEdges[eN].txn = i;
        eN++;
    }
    if (eN == 0) goto cleanup;

    /* 按节点分组并按 (from, to, t, txnIndex) 排序 */
    outStart = (int*)calloc((size_t)c.nNodes + 1, sizeof(int));
    cursor = (int*)calloc((size_t)c.nNodes, sizeof(int));
    edgeOrder = (int*)malloc((size_t)eN * sizeof(int));
    c.edges = (LEdge*)malloc((size_t)eN * sizeof(LEdge));
    if (!outStart || !cursor || !edgeOrder || !c.edges) goto cleanup;
    for (i = 0; i < eN; i++) outStart[tmpEdges[i].from + 1]++;
    for (i = 0; i < c.nNodes; i++) outStart[i + 1] += outStart[i];
    for (i = 0; i < c.nNodes; i++) cursor[i] = outStart[i];
    for (i = 0; i < eN; i++) {
        int f = tmpEdges[i].from;
        c.edges[cursor[f]++] = tmpEdges[i];
    }
    /* 每个节点的出边按 (to, t, txnIndex) 插入排序 */
    for (i = 0; i < c.nNodes; i++) {
        int s = outStart[i], en = outStart[i + 1], a, b;
        for (a = s + 1; a < en; a++) {
            LEdge v = c.edges[a];
            const LTxn* vt = &d->txns[v.txn];
            b = a - 1;
            while (b >= s) {
                const LEdge* u = &c.edges[b];
                const LTxn* ut = &d->txns[u->txn];
                int cmp = 0;
                if (u->to != v.to) cmp = u->to - v.to;
                else if (ut->t != vt->t) cmp = (ut->t < vt->t) ? -1 : 1;
                else cmp = u->txn - v.txn;
                if (cmp <= 0) break;
                c.edges[b + 1] = c.edges[b];
                b--;
            }
            c.edges[b + 1] = v;
        }
    }
    c.nEdges = eN;

    if (c.limit > 0) {
        unsigned char* visited = (unsigned char*)calloc((size_t)c.nNodes, 1);
        int* pathNodes = (int*)malloc((LK_CYCLE_MAX_LEN + 2) * sizeof(int));
        int* pathTxns = (int*)malloc((LK_CYCLE_MAX_LEN + 2) * sizeof(int));
        if (visited && pathNodes && pathTxns) {
            int start;
            for (start = 0; start < c.nNodes; start++) {
                visited[start] = 1;
                pathNodes[0] = start;
                LkCycleDfs(&c, start, 1, pathNodes, pathTxns, visited);
                visited[start] = 0;
                if (c.count >= c.limit) break;
            }
        }
        free(visited);
        free(pathNodes);
        free(pathTxns);
    }

cleanup:
    *signalCount += c.count;
    SLFree(&c.seen);
    for (i = 0; i < c.nNodes; i++) free(c.nodeKeysOwned ? c.nodeKeysOwned[i] : NULL);
    free(c.nodeKeysOwned);
    free(c.nodeKeys);
    free(c.nodeDisplay);
    free(tmpEdges);
    free(outStart);
    free(cursor);
    free(edgeOrder);
    free(c.edges);
    SLFree(&keys);
}

/* 拆分转账：同一付款方同日向多个收款方小额多笔合计大额 */
typedef struct {
    const char* payer;
    char date[11];
    int txn;
} StructEntry;

static int StructEntryCmp(const void* a, const void* b) {
    const StructEntry* sa = (const StructEntry*)a;
    const StructEntry* sb = (const StructEntry*)b;
    int r = strcmp(sa->payer, sb->payer);
    if (r != 0) return r;
    r = strcmp(sa->date, sb->date);
    if (r != 0) return r;
    return sa->txn - sb->txn;
}

static void LkFinanceStructuring(const LData* d, const LkConfig* cfg, cJSON* sigArr, int* signalCount) {
    StructEntry* ent;
    int n = 0, i;
    if (d->n_txns <= 0) return;
    ent = (StructEntry*)malloc((size_t)d->n_txns * sizeof(StructEntry));
    if (!ent) return;
    for (i = 0; i < d->n_txns; i++) {
        LTxn* t = &d->txns[i];
        char date[11];
        if (!t->from_n || !t->to_n) continue;
        if (strcmp(t->from_n, t->to_n) == 0) continue;
        if (!t->has_t) continue;
        if (t->amount <= 0) continue;
        if (t->amount >= cfg->txn_amount_threshold) continue; /* 仅小额笔 */
        if (!LkDateOf(t->at, date)) continue;
        ent[n].payer = t->from_n;
        memcpy(ent[n].date, date, 11);
        ent[n].txn = i;
        n++;
    }
    if (n == 0) { free(ent); return; }
    qsort(ent, (size_t)n, sizeof(StructEntry), StructEntryCmp);

    i = 0;
    while (i < n) {
        int j = i + 1;
        int k;
        double total = 0.0;
        StrList receivers;
        while (j < n && strcmp(ent[j].payer, ent[i].payer) == 0
            && strcmp(ent[j].date, ent[i].date) == 0) j++;
        if (j - i >= 3) {
            SLInit(&receivers);
            for (k = i; k < j; k++) {
                double amt = d->txns[ent[k].txn].amount;
                total += amt;
                if (d->txns[ent[k].txn].to_n) SLAddUnique(&receivers, d->txns[ent[k].txn].to_n);
            }
            if (receivers.n >= 2 && total >= cfg->txn_amount_threshold) {
                cJSON* sig = cJSON_CreateObject();
                cJSON* refs = cJSON_CreateArray();
                cJSON* ents = cJSON_CreateArray();
                char payerDisp[256];
                char detail[768];
                LkPartyDisplay(d, ent[i].payer, &d->txns[ent[i].txn], payerDisp, sizeof(payerDisp));
                cJSON_AddStringToObject(sig, "type", "structuring");
                for (k = i; k < j; k++)
                    cJSON_AddItemToArray(refs, cJSON_CreateString(d->txns[ent[k].txn].id));
                cJSON_AddItemToObject(sig, "refs", refs);
                cJSON_AddItemToArray(ents, cJSON_CreateString(payerDisp));
                /* 收款方显示值（去重，保留输入顺序） */
                {
                    StrList addedDisp;
                    SLInit(&addedDisp);
                    for (k = i; k < j; k++) {
                        const LTxn* t = &d->txns[ent[k].txn];
                        if (t->to_n && !SLContains(&addedDisp, t->to_n)) {
                            char rdisp[256];
                            int foundPi = LkMatchPersonByTxnKey(d, t->to_n, NULL);
                            if (foundPi >= 0 && d->persons[foundPi].id)
                                snprintf(rdisp, sizeof(rdisp), "%s", d->persons[foundPi].id);
                            else
                                snprintf(rdisp, sizeof(rdisp), "%s", t->to ? t->to : t->to_n);
                            SLAdd(&addedDisp, t->to_n);
                            cJSON_AddItemToArray(ents, cJSON_CreateString(rdisp));
                        }
                    }
                    SLFree(&addedDisp);
                }
                cJSON_AddItemToObject(sig, "entities", ents);
                cJSON_AddNumberToObject(sig, "amount_total", LkRound(total, 2));
                snprintf(detail, sizeof(detail),
                    "付款方 %s 于 %s 向 %d 个收款方分 %d 笔小额转账（单笔均低于 %.2f），合计 %.2f 达到大额阈值 %.2f，疑似拆分转账",
                    payerDisp, ent[i].date, receivers.n, j - i,
                    cfg->txn_amount_threshold, total, cfg->txn_amount_threshold);
                cJSON_AddStringToObject(sig, "detail", detail);
                cJSON_AddNumberToObject(sig, "confidence", 0.7);
                cJSON_AddItemToArray(sigArr, sig);
                (*signalCount)++;
            }
            SLFree(&receivers);
        }
        i = j;
    }
    free(ent);
}

/* 与案件人员关联的资金账户（from/to 匹配 id/phone/bank_account） */
static void LkFinanceKeyAccounts(const LData* d, cJSON* sigArr, int* signalCount) {
    int pi, i;
    for (pi = 0; pi < d->n_persons; pi++) {
        LPerson* p = &d->persons[pi];
        int* hits;
        int hitN = 0;
        double total = 0.0;
        int fields = 0; /* bit: 1 id, 2 phone, 4 bank */
        if (!p->id) continue;
        hits = (int*)malloc((size_t)(d->n_txns > 0 ? d->n_txns : 1) * sizeof(int));
        if (!hits) continue;
        for (i = 0; i < d->n_txns; i++) {
            LTxn* t = &d->txns[i];
            int matched = 0;
            if (LkPersonHasAlias(p, t->from_n) || LkPersonHasAlias(p, t->to_n)) matched = 1;
            if (!matched) continue;
            hits[hitN++] = i;
            total += t->amount;
            if (p->id) {
                char* k = LkNorm(p->id);
                if (k && ((t->from_n && strcmp(k, t->from_n) == 0) || (t->to_n && strcmp(k, t->to_n) == 0))) fields |= 1;
                free(k);
            }
            if (p->phone) {
                char* k = LkNorm(p->phone);
                if (k && ((t->from_n && strcmp(k, t->from_n) == 0) || (t->to_n && strcmp(k, t->to_n) == 0))) fields |= 2;
                free(k);
            }
            if (p->bank_account) {
                char* k = LkNorm(p->bank_account);
                if (k && ((t->from_n && strcmp(k, t->from_n) == 0) || (t->to_n && strcmp(k, t->to_n) == 0))) fields |= 4;
                free(k);
            }
        }
        if (hitN > 0) {
            cJSON* sig = cJSON_CreateObject();
            cJSON* refs = cJSON_CreateArray();
            cJSON* ents = cJSON_CreateArray();
            char fieldsBuf[128];
            char detail[768];
            fieldsBuf[0] = 0;
            if (fields & 1) strcat(fieldsBuf, "id");
            if (fields & 2) { if (fieldsBuf[0]) strcat(fieldsBuf, "/"); strcat(fieldsBuf, "phone"); }
            if (fields & 4) { if (fieldsBuf[0]) strcat(fieldsBuf, "/"); strcat(fieldsBuf, "bank_account"); }
            if (!fieldsBuf[0]) strcpy(fieldsBuf, "未知");
            cJSON_AddStringToObject(sig, "type", "key_account");
            for (i = 0; i < hitN; i++)
                cJSON_AddItemToArray(refs, cJSON_CreateString(d->txns[hits[i]].id));
            cJSON_AddItemToObject(sig, "refs", refs);
            cJSON_AddItemToArray(ents, cJSON_CreateString(p->id));
            cJSON_AddItemToObject(sig, "entities", ents);
            cJSON_AddNumberToObject(sig, "amount_total", LkRound(total, 2));
            snprintf(detail, sizeof(detail),
                "交易记录与案件人员 %s（%s）关联：from/to 匹配其 %s，共 %d 笔交易，金额合计 %.2f，建议核查账户实名与资金往来",
                (p->name && p->name[0]) ? p->name : p->id, p->id, fieldsBuf, hitN, total);
            cJSON_AddStringToObject(sig, "detail", detail);
            cJSON_AddNumberToObject(sig, "confidence", 0.65);
            cJSON_AddItemToArray(sigArr, sig);
            (*signalCount)++;
        }
        free(hits);
    }
}

/* ================================================================== */
/* 四、通信异常                                                        */
/* ================================================================== */

static int LkHourOfDay(double t) {
    long long s = (long long)floor(t);
    long long r = s % 86400;
    if (r < 0) r += 86400;
    return (int)(r / 3600);
}

static int LkIsNight(const LkConfig* cfg, double t) {
    int h = LkHourOfDay(t);
    if (cfg->night_start == cfg->night_end) return 0;
    if (cfg->night_start < cfg->night_end) return h >= cfg->night_start && h < cfg->night_end;
    return h >= cfg->night_start || h < cfg->night_end;
}

typedef struct {
    const char* a;
    const char* b;
    int comm;
} CommPairEntry;

static int CommPairCmp(const void* x, const void* y) {
    const CommPairEntry* pa = (const CommPairEntry*)x;
    const CommPairEntry* pb = (const CommPairEntry*)y;
    int r = strcmp(pa->a, pb->a);
    if (r != 0) return r;
    r = strcmp(pa->b, pb->b);
    if (r != 0) return r;
    return pa->comm - pb->comm;
}

static void LkBuildCommSignals(const LData* d, const LkConfig* cfg, cJSON* sigArr) {
    CommPairEntry* ent;
    int nEnt = 0, i, pi;
    int signalCount;

    if (d->n_comms <= 0) return;

    ent = (CommPairEntry*)malloc((size_t)d->n_comms * sizeof(CommPairEntry));
    if (!ent) return;
    for (i = 0; i < d->n_comms; i++) {
        LComm* c = &d->comms[i];
        if (!c->from_n || !c->to_n) continue;
        if (strcmp(c->from_n, c->to_n) <= 0) { ent[nEnt].a = c->from_n; ent[nEnt].b = c->to_n; }
        else { ent[nEnt].a = c->to_n; ent[nEnt].b = c->from_n; }
        ent[nEnt].comm = i;
        nEnt++;
    }
    if (nEnt > 0) {
        qsort(ent, (size_t)nEnt, sizeof(CommPairEntry), CommPairCmp);
        i = 0;
        while (i < nEnt) {
            int j = i + 1;
            int k;
            int total = j - i;
            int parsed = 0, night = 0;
            const LComm* first = &d->comms[ent[i].comm];
            while (j < nEnt && strcmp(ent[j].a, ent[i].a) == 0 && strcmp(ent[j].b, ent[i].b) == 0) j++;
            total = j - i;
            for (k = i; k < j; k++) {
                const LComm* c = &d->comms[ent[k].comm];
                if (c->has_t) {
                    parsed++;
                    if (LkIsNight(cfg, c->t)) night++;
                }
            }
            if (total >= cfg->comm_count_threshold) {
                cJSON* sig = cJSON_CreateObject();
                cJSON* refs = cJSON_CreateArray();
                cJSON* ents = cJSON_CreateArray();
                char detail[512];
                cJSON_AddStringToObject(sig, "type", "high_frequency");
                for (k = i; k < j; k++)
                    cJSON_AddItemToArray(refs, cJSON_CreateString(d->comms[ent[k].comm].id));
                cJSON_AddItemToObject(sig, "refs", refs);
                cJSON_AddItemToArray(ents, cJSON_CreateString(first->from ? first->from : ent[i].a));
                cJSON_AddItemToArray(ents, cJSON_CreateString(first->to ? first->to : ent[i].b));
                cJSON_AddItemToObject(sig, "entities", ents);
                cJSON_AddNumberToObject(sig, "count", total);
                snprintf(detail, sizeof(detail),
                    "通信双方 %s 与 %s 之间共有 %d 条通信记录，达到高频联系阈值 %d",
                    first->from ? first->from : ent[i].a, first->to ? first->to : ent[i].b,
                    total, cfg->comm_count_threshold);
                cJSON_AddStringToObject(sig, "detail", detail);
                cJSON_AddNumberToObject(sig, "confidence", 0.7);
                cJSON_AddItemToArray(sigArr, sig);
            }
            if (parsed >= 3 && night >= 2 && night * 2 >= parsed) {
                cJSON* sig = cJSON_CreateObject();
                cJSON* refs = cJSON_CreateArray();
                cJSON* ents = cJSON_CreateArray();
                char detail[512];
                double ratio = (double)night / parsed;
                cJSON_AddStringToObject(sig, "type", "night_high_ratio");
                for (k = i; k < j; k++) {
                    const LComm* c = &d->comms[ent[k].comm];
                    if (c->has_t && LkIsNight(cfg, c->t))
                        cJSON_AddItemToArray(refs, cJSON_CreateString(c->id));
                }
                cJSON_AddItemToObject(sig, "refs", refs);
                cJSON_AddItemToArray(ents, cJSON_CreateString(first->from ? first->from : ent[i].a));
                cJSON_AddItemToArray(ents, cJSON_CreateString(first->to ? first->to : ent[i].b));
                cJSON_AddItemToObject(sig, "entities", ents);
                cJSON_AddNumberToObject(sig, "count", night);
                cJSON_AddNumberToObject(sig, "total_count", parsed);
                cJSON_AddNumberToObject(sig, "ratio", LkRound(ratio, 3));
                snprintf(detail, sizeof(detail),
                    "通信双方 %s 与 %s 的 %d 条可解析时间通信中 %d 条发生于 %02d:00-%02d:00 深夜时段（占比 %.1f%%）",
                    first->from ? first->from : ent[i].a, first->to ? first->to : ent[i].b,
                    parsed, night, cfg->night_start, cfg->night_end, ratio * 100.0);
                cJSON_AddStringToObject(sig, "detail", detail);
                cJSON_AddNumberToObject(sig, "confidence", 0.65);
                cJSON_AddItemToArray(sigArr, sig);
            }
            i = j;
        }
    }
    free(ent);

    /* 与案件人员关联的通信 */
    signalCount = cJSON_GetArraySize(sigArr);
    for (pi = 0; pi < d->n_persons && signalCount < LK_MAX_COMM_SIGNALS; pi++) {
        LPerson* p = &d->persons[pi];
        int* hits = (int*)malloc((size_t)d->n_comms * sizeof(int));
        int hitN = 0;
        if (!hits || !p->id) { free(hits); continue; }
        for (i = 0; i < d->n_comms; i++) {
            LComm* c = &d->comms[i];
            if (LkPersonHasCommAlias(p, c->from_n) || LkPersonHasCommAlias(p, c->to_n))
                hits[hitN++] = i;
        }
        if (hitN > 0) {
            cJSON* sig = cJSON_CreateObject();
            cJSON* refs = cJSON_CreateArray();
            cJSON* ents = cJSON_CreateArray();
            char detail[512];
            cJSON_AddStringToObject(sig, "type", "core_person_link");
            for (i = 0; i < hitN; i++)
                cJSON_AddItemToArray(refs, cJSON_CreateString(d->comms[hits[i]].id));
            cJSON_AddItemToObject(sig, "refs", refs);
            cJSON_AddItemToArray(ents, cJSON_CreateString(p->id));
            cJSON_AddItemToObject(sig, "entities", ents);
            cJSON_AddNumberToObject(sig, "count", hitN);
            snprintf(detail, sizeof(detail),
                "通信记录 from/to 匹配案件人员 %s（%s），共涉及 %d 条通信，建议核查通信内容与双方关系",
                (p->name && p->name[0]) ? p->name : p->id, p->id, hitN);
            cJSON_AddStringToObject(sig, "detail", detail);
            cJSON_AddNumberToObject(sig, "confidence", 0.6);
            cJSON_AddItemToArray(sigArr, sig);
            signalCount++;
        }
        free(hits);
    }
}

/* ================================================================== */
/* 主分析入口                                                          */
/* ================================================================== */

char* LinkageAnalyze(const char* input_json, char** err_out) {
    cJSON* root = NULL;
    cJSON* result = NULL;
    cJSON* linksArr = NULL, *clustersArr = NULL, *trajArr = NULL;
    cJSON* conflictsArr = NULL, *finArr = NULL, *commArr = NULL;
    cJSON* stats = NULL;
    LData data;
    LkConfig cfg;
    LinkInfoList infos;
    int conflictTotal = 0;
    int finCount = 0;
    char nowIso[32];
    char* out = NULL;

    if (err_out) *err_out = NULL;
    if (!input_json || !input_json[0]) {
        LkSetErr(err_out, "输入为空：需要 JSON 文本");
        return NULL;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        LkSetErr(err_out, "JSON 解析失败：输入不是合法 JSON");
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        LkSetErr(err_out, "输入 JSON 顶层必须是对象");
        return NULL;
    }
    if (LkLoadData(root, &data) != 0) {
        LkFreeData(&data);
        cJSON_Delete(root);
        LkSetErr(err_out, "内存分配失败：装载输入数据时出错");
        return NULL;
    }
    LkReadConfig(root, &cfg);
    LILInit(&infos);

    result = cJSON_CreateObject();
    linksArr = cJSON_CreateArray();
    clustersArr = cJSON_CreateArray();
    trajArr = cJSON_CreateArray();
    conflictsArr = cJSON_CreateArray();
    finArr = cJSON_CreateArray();
    commArr = cJSON_CreateArray();
    if (!result || !linksArr || !clustersArr || !trajArr || !conflictsArr || !finArr || !commArr) {
        LkFreeData(&data);
        LILFree(&infos);
        cJSON_Delete(result);
        if (linksArr) cJSON_Delete(linksArr);
        if (clustersArr) cJSON_Delete(clustersArr);
        if (trajArr) cJSON_Delete(trajArr);
        if (conflictsArr) cJSON_Delete(conflictsArr);
        if (finArr) cJSON_Delete(finArr);
        if (commArr) cJSON_Delete(commArr);
        cJSON_Delete(root);
        LkSetErr(err_out, "内存分配失败：创建结果对象时出错");
        return NULL;
    }

    LkBuildLinks(&data, linksArr, &infos);
    LkBuildClusters(clustersArr, &infos);
    LkBuildTrajectories(root, &data, &cfg, trajArr, conflictsArr, &conflictTotal);

    LkFinanceHighFrequency(&data, &cfg, finArr);
    finCount = cJSON_GetArraySize(finArr);
    LkFinanceCycles(&data, finArr, &finCount);
    finCount = cJSON_GetArraySize(finArr);
    LkFinanceStructuring(&data, &cfg, finArr, &finCount);
    LkFinanceKeyAccounts(&data, finArr, &finCount);
    LkBuildCommSignals(&data, &cfg, commArr);

    LkNowIso(nowIso);
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddStringToObject(result, "version", LK_VERSION);
    cJSON_AddStringToObject(result, "generated_at", nowIso);
    cJSON_AddNumberToObject(result, "case_count", data.n_cases);

    stats = cJSON_CreateObject();
    cJSON_AddNumberToObject(stats, "cross_case_links", cJSON_GetArraySize(linksArr));
    cJSON_AddNumberToObject(stats, "clusters", cJSON_GetArraySize(clustersArr));
    cJSON_AddNumberToObject(stats, "trajectories", cJSON_GetArraySize(trajArr));
    cJSON_AddNumberToObject(stats, "conflicts", conflictTotal);
    cJSON_AddNumberToObject(stats, "finance_signals", cJSON_GetArraySize(finArr));
    cJSON_AddNumberToObject(stats, "comm_signals", cJSON_GetArraySize(commArr));
    cJSON_AddItemToObject(result, "stats", stats);

    cJSON_AddItemToObject(result, "cross_case_links", linksArr);
    cJSON_AddItemToObject(result, "suspect_case_clusters", clustersArr);
    cJSON_AddItemToObject(result, "trajectories", trajArr);
    cJSON_AddItemToObject(result, "time_location_conflicts", conflictsArr);
    cJSON_AddItemToObject(result, "finance_signals", finArr);
    cJSON_AddItemToObject(result, "comm_signals", commArr);

    {
        cJSON* dis = cJSON_CreateArray();
        cJSON_AddItemToArray(dis, cJSON_CreateString("本结果仅为线索分析，不构成事实认定，须人工核实"));
        cJSON_AddItemToArray(dis, cJSON_CreateString("所有评分/阈值可通过参数 configuration 调整"));
        cJSON_AddItemToObject(result, "disclaimers", dis);
    }

    out = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    LILFree(&infos);
    LkFreeData(&data);
    cJSON_Delete(root);
    if (!out) {
        LkSetErr(err_out, "内存分配失败：序列化结果时出错");
        return NULL;
    }
    return out;
}

/* ================================================================== */
/* 中文简报                                                            */
/* ================================================================== */

static const char* LkKeyTypeCn(const char* kt) {
    int i;
    if (!kt) return "未知键";
    for (i = 0; i < 6; i++) {
        if (strcmp(kt, kKeyTypeNames[i]) == 0) return kKeyTypeCn[i];
    }
    return kt;
}

static const char* LkFinTypeCn(const char* t) {
    if (!t) return "异常";
    if (strcmp(t, "high_frequency") == 0) return "高频交易";
    if (strcmp(t, "cycle") == 0) return "循环转账";
    if (strcmp(t, "structuring") == 0) return "拆分转账";
    if (strcmp(t, "key_account") == 0) return "关键账户关联";
    return t;
}

static const char* LkCommTypeCn(const char* t) {
    if (!t) return "异常";
    if (strcmp(t, "high_frequency") == 0) return "高频联系";
    if (strcmp(t, "night_high_ratio") == 0) return "深夜通信占比高";
    if (strcmp(t, "core_person_link") == 0) return "涉及案件人员";
    return t;
}

static void LkCaseNoFromRoot(cJSON* inRoot, const char* case_id, char* out, size_t n) {
    cJSON* arr;
    if (!case_id) case_id = "";
    snprintf(out, n, "%s", case_id);
    if (!inRoot) return;
    arr = LkArr(inRoot, "cases");
    if (!arr) return;
    {
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* id;
            const char* no;
            if (!cJSON_IsObject(it)) continue;
            id = LkStrOnly(it, "id");
            if (!id) id = LkStrOnly(it, "case_id");
            if (!id || strcmp(id, case_id) != 0) continue;
            no = LkStrOnly(it, "case_no");
            if (no && no[0]) snprintf(out, n, "%s", no);
            return;
        }
    }
}

static void LkJoinStrArray(cJSON* arr, StrBuf* sb) {
    cJSON* it;
    int first = 1;
    if (!arr || !cJSON_IsArray(arr)) return;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring) {
            if (!first) SBAdd(sb, "、");
            SBAdd(sb, it->valuestring);
            first = 0;
        }
    }
}

char* LinkageSummaryText(const char* input_json, char** err_out) {
    char* analysis_json;
    cJSON* res = NULL;
    cJSON* inRoot = NULL;
    StrBuf sb;
    cJSON* arr;

    if (err_out) *err_out = NULL;
    analysis_json = LinkageAnalyze(input_json, err_out);
    if (!analysis_json) return NULL;
    res = cJSON_Parse(analysis_json);
    inRoot = cJSON_Parse(input_json);
    if (!res) {
        free(analysis_json);
        cJSON_Delete(inRoot);
        LkSetErr(err_out, "内部错误：分析结果解析失败");
        return NULL;
    }

    SBInit(&sb);
    SBAdd(&sb, "【跨案串并 / 时空轨迹 / 通信资金异常分析简报】\n");
    {
        const char* gen = LkStrOnly(res, "generated_at");
        double cc = LkNum(res, "case_count", 0);
        cJSON* stats = cJSON_GetObjectItemCaseSensitive(res, "stats");
        SBAddFmt(&sb, "生成时间：%s\n", gen ? gen : "未知");
        SBAddFmt(&sb, "分析范围：%d 起案件\n", (int)cc);
        if (inRoot) {
            cJSON* carr = LkArr(inRoot, "cases");
            if (carr && cJSON_GetArraySize(carr) > 0) {
                cJSON* ci;
                int first = 1;
                SBAdd(&sb, "涉及案件：");
                cJSON_ArrayForEach(ci, carr) {
                    const char* cid;
                    const char* cno;
                    if (!cJSON_IsObject(ci)) continue;
                    cid = LkStrOnly(ci, "id");
                    if (!cid) cid = LkStrOnly(ci, "case_id");
                    cno = LkStrOnly(ci, "case_no");
                    if (!cid && !cno) continue;
                    if (!first) SBAdd(&sb, "、");
                    if (cno && cid) SBAddFmt(&sb, "%s（%s）", cno, cid);
                    else SBAdd(&sb, cno ? cno : cid);
                    first = 0;
                }
                SBAdd(&sb, "\n");
            }
        }
        if (stats) {
            cJSON* lk = cJSON_GetObjectItemCaseSensitive(res, "cross_case_links");
            int crossN = 0;
            if (lk && cJSON_IsArray(lk)) {
                cJSON* lo;
                cJSON_ArrayForEach(lo, lk) {
                    cJSON* cf = cJSON_GetObjectItemCaseSensitive(lo, "cross_case");
                    if (cf && cJSON_IsTrue(cf)) crossN++;
                }
            }
            SBAddFmt(&sb, "线索统计：串并线索 %d 条（其中跨案 %d 条），案件簇 %d 个，轨迹 %d 条，时空冲突 %d 处，资金异常 %d 条，通信异常 %d 条\n\n",
                     (int)LkNum(stats, "cross_case_links", 0), crossN,
                     (int)LkNum(stats, "clusters", 0),
                     (int)LkNum(stats, "trajectories", 0),
                     (int)LkNum(stats, "conflicts", 0),
                     (int)LkNum(stats, "finance_signals", 0),
                     (int)LkNum(stats, "comm_signals", 0));
        }
    }

    SBAdd(&sb, "一、实体碰撞 / 跨案串并线索\n");
    arr = cJSON_GetObjectItemCaseSensitive(res, "cross_case_links");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "（无）\n");
    } else {
        cJSON* lk;
        cJSON_ArrayForEach(lk, arr) {
            const char* kt = LkStrOnly(lk, "key_type");
            const char* key = LkStrOnly(lk, "key");
            const char* basis = LkStrOnly(lk, "basis");
            cJSON* cf = cJSON_GetObjectItemCaseSensitive(lk, "cross_case");
            cJSON* nodes = cJSON_GetObjectItemCaseSensitive(lk, "nodes");
            double conf = LkNum(lk, "confidence", 0);
            int isCross = cf && cJSON_IsTrue(cf);
            SBAddFmt(&sb, "- [%s] %s %s（置信度 %.2f）：", isCross ? "跨案" : "同案",
                     LkKeyTypeCn(kt), key ? key : "", conf);
            if (nodes && cJSON_IsArray(nodes)) {
                cJSON* nd;
                int firstCase = 1, firstRef = 1;
                StrList seenCases;
                SLInit(&seenCases);
                cJSON_ArrayForEach(nd, nodes) {
                    const char* cid = LkStrOnly(nd, "case_id");
                    const char* cno = LkStrOnly(nd, "case_no");
                    char cbuf[128];
                    if (!cno) {
                        LkCaseNoFromRoot(inRoot, cid, cbuf, sizeof(cbuf));
                        cno = cbuf;
                    }
                    if (cid && !SLContains(&seenCases, cid)) {
                        SLAdd(&seenCases, cid);
                        if (!firstCase) SBAdd(&sb, "、");
                        SBAdd(&sb, cno ? cno : "");
                        firstCase = 0;
                    }
                }
                SBAdd(&sb, "；引用");
                cJSON_ArrayForEach(nd, nodes) {
                    const char* rt = LkStrOnly(nd, "ref_type");
                    const char* rid = LkStrOnly(nd, "ref_id");
                    const char* lb = LkStrOnly(nd, "label");
                    if (!firstRef) SBAdd(&sb, "、");
                    SBAddFmt(&sb, " %s:%s(%s)", rt ? rt : "ref", rid ? rid : "", lb ? lb : "");
                    firstRef = 0;
                }
                SLFree(&seenCases);
            }
            if (basis && basis[0]) SBAddFmt(&sb, "；依据：%s", basis);
            SBAdd(&sb, "\n");
        }
    }

    SBAdd(&sb, "\n二、疑似串并案件簇\n");
    arr = cJSON_GetObjectItemCaseSensitive(res, "suspect_case_clusters");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "（无）\n");
    } else {
        cJSON* cl;
        cJSON_ArrayForEach(cl, arr) {
            cJSON* cases = cJSON_GetObjectItemCaseSensitive(cl, "cases");
            cJSON* sk = cJSON_GetObjectItemCaseSensitive(cl, "shared_keys");
            double strength = LkNum(cl, "strength", 0);
            SBAdd(&sb, "- 案件簇：");
            if (cases && cJSON_IsArray(cases)) {
                cJSON* ci;
                int first = 1;
                cJSON_ArrayForEach(ci, cases) {
                    if (cJSON_IsString(ci) && ci->valuestring) {
                        char cbuf[128];
                        LkCaseNoFromRoot(inRoot, ci->valuestring, cbuf, sizeof(cbuf));
                        if (!first) SBAdd(&sb, "、");
                        SBAdd(&sb, cbuf);
                        first = 0;
                    }
                }
            }
            SBAddFmt(&sb, "；共享键：");
            LkJoinStrArray(sk, &sb);
            SBAddFmt(&sb, "；强度 %.2f，仅供串并线索参考\n", strength);
        }
    }

    SBAdd(&sb, "\n三、时空轨迹与冲突\n");
    arr = cJSON_GetObjectItemCaseSensitive(res, "trajectories");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "轨迹：（无）\n");
    } else {
        cJSON* tr;
        cJSON_ArrayForEach(tr, arr) {
            const char* et = LkStrOnly(tr, "entity_type");
            const char* eid = LkStrOnly(tr, "entity_id");
            const char* lb = LkStrOnly(tr, "label");
            cJSON* pts = cJSON_GetObjectItemCaseSensitive(tr, "points");
            cJSON* span = cJSON_GetObjectItemCaseSensitive(tr, "span");
            double pc = LkNum(tr, "point_count", 0);
            double cc = LkNum(tr, "case_count", 0);
            SBAddFmt(&sb, "- 轨迹 %s（%s:%s）：%d 个时空点，涉及 %d 起案件", lb ? lb : "", et ? et : "", eid ? eid : "", (int)pc, (int)cc);
            if (span && cJSON_IsObject(span)) {
                double mins = LkNum(span, "minutes", 0);
                const char* from = LkStrOnly(span, "from");
                const char* to = LkStrOnly(span, "to");
                SBAddFmt(&sb, "，时间跨度 %.1f 分钟（%s → %s）", mins, from ? from : "", to ? to : "");
            } else {
                SBAdd(&sb, "，时间跨度未知（时间不可解析）");
            }
            if (pts && cJSON_IsArray(pts)) {
                cJSON* pt;
                int n = 0;
                SBAdd(&sb, "；来源：");
                cJSON_ArrayForEach(pt, pts) {
                    const char* st = LkStrOnly(pt, "source_type");
                    const char* sid = LkStrOnly(pt, "source_id");
                    if (n > 0) SBAdd(&sb, "、");
                    if (n >= 8) { SBAdd(&sb, "…"); break; }
                    SBAddFmt(&sb, "%s:%s", st ? st : "src", sid ? sid : "");
                    n++;
                }
            }
            SBAdd(&sb, "\n");
        }
    }
    arr = cJSON_GetObjectItemCaseSensitive(res, "time_location_conflicts");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "时空冲突：（无）\n");
    } else {
        cJSON* en;
        cJSON_ArrayForEach(en, arr) {
            const char* eid = LkStrOnly(en, "entity_id");
            const char* lb = LkStrOnly(en, "label");
            cJSON* cs = cJSON_GetObjectItemCaseSensitive(en, "conflicts");
            cJSON* co;
            cJSON_ArrayForEach(co, cs) {
                cJSON* a = cJSON_GetObjectItemCaseSensitive(co, "a");
                cJSON* b = cJSON_GetObjectItemCaseSensitive(co, "b");
                double delta = LkNum(co, "delta_minutes", 0);
                SBAddFmt(&sb, "- 时空冲突 %s（%s）：%.1f 分钟内分别出现于“%s”（%s:%s）与“%s”（%s:%s），需人工核实记录真实性\n",
                         lb ? lb : "", eid ? eid : "", delta,
                         a ? (LkStrOnly(a, "location") ? LkStrOnly(a, "location") : "") : "",
                         a ? (LkStrOnly(a, "source_type") ? LkStrOnly(a, "source_type") : "") : "",
                         a ? (LkStrOnly(a, "source_id") ? LkStrOnly(a, "source_id") : "") : "",
                         b ? (LkStrOnly(b, "location") ? LkStrOnly(b, "location") : "") : "",
                         b ? (LkStrOnly(b, "source_type") ? LkStrOnly(b, "source_type") : "") : "",
                         b ? (LkStrOnly(b, "source_id") ? LkStrOnly(b, "source_id") : "") : "");
            }
        }
    }

    SBAdd(&sb, "\n四、资金异常线索\n");
    arr = cJSON_GetObjectItemCaseSensitive(res, "finance_signals");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "（无）\n");
    } else {
        cJSON* fs;
        cJSON_ArrayForEach(fs, arr) {
            const char* type = LkStrOnly(fs, "type");
            const char* detail = LkStrOnly(fs, "detail");
            cJSON* refs = cJSON_GetObjectItemCaseSensitive(fs, "refs");
            cJSON* ents = cJSON_GetObjectItemCaseSensitive(fs, "entities");
            double total = LkNum(fs, "amount_total", 0);
            double conf = LkNum(fs, "confidence", 0);
            SBAddFmt(&sb, "- [%s] %s（置信度 %.2f，金额合计 %.2f）", LkFinTypeCn(type), detail ? detail : "", conf, total);
            SBAdd(&sb, "；引用交易：");
            LkJoinStrArray(refs, &sb);
            SBAdd(&sb, "；涉及主体：");
            LkJoinStrArray(ents, &sb);
            SBAdd(&sb, "\n");
        }
    }

    SBAdd(&sb, "\n五、通信异常线索\n");
    arr = cJSON_GetObjectItemCaseSensitive(res, "comm_signals");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        SBAdd(&sb, "（无）\n");
    } else {
        cJSON* cs;
        cJSON_ArrayForEach(cs, arr) {
            const char* type = LkStrOnly(cs, "type");
            const char* detail = LkStrOnly(cs, "detail");
            cJSON* refs = cJSON_GetObjectItemCaseSensitive(cs, "refs");
            double conf = LkNum(cs, "confidence", 0);
            SBAddFmt(&sb, "- [%s] %s（置信度 %.2f）；引用通信：", LkCommTypeCn(type), detail ? detail : "", conf);
            LkJoinStrArray(refs, &sb);
            SBAdd(&sb, "\n");
        }
    }

    SBAdd(&sb, "\n六、声明\n");
    SBAdd(&sb, "- 本结果仅为线索分析，不构成事实认定，须人工核实\n");
    SBAdd(&sb, "- 仅供侦查参考/线索，需人工核实；不做身份或事实认定\n");
    SBAdd(&sb, "- 所有评分/阈值可通过参数 configuration 调整\n");

    free(analysis_json);
    cJSON_Delete(res);
    cJSON_Delete(inRoot);
    {
        char* out = sb.buf;
        if (!out) out = LkDup("");
        return out;
    }
}

void LinkageFree(void* p) {
    free(p);
}

const char* LinkageVersion(void) {
    return LK_VERSION;
}
