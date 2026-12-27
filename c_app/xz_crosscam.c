/* xz_crosscam.c - 犀照「跨镜轨迹串联」（多路监控/事件同主体时空链 + 可达性判定 + 大模型关联依据）
 * 流程：候选收集（手动 observations + 只读 DB 候选）-> 主体分组 + 时间排序 + 确定性相邻可达性
 *      -> 真实大模型跨镜关联研判（严格 JSON）-> C 侧反幻觉校验/合并去重/回填 citations。
 * 建议 HTTP：POST /crosscam/link -> XzCrosscamLink（详见 xz_crosscam.h）。
 * 只读：不写 DB/文件；除大模型接口外不访问网络。兼容 C99 / OHOS clang（无多字节字符常量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_crosscam.h"

#define CC_MAX_OBS       120
#define CC_MAX_DET       240
#define CC_MAX_MLINK     120
#define CC_MAX_CITE      120
#define CC_MAX_OUT_LINKS 300
#define CC_MAX_TRACKS    30
#define CC_MAX_SIGHTS    30
#define CC_MAX_GAPS      8
#define CC_MAX_UNLINKED  60
#define CC_MODEL_OUT_CAP (64 * 1024)
#define CC_PROMPT_BUDGET 10000

/* ================= 数据结构 ================= */
typedef struct {
    char ref[96];        /* obs:<id> / event:<seq> / surveil:<id> / clue:<id> */
    char type[16];       /* obs / event / surveil / clue */
    char camera[96];
    char place[128];
    char time_raw[64];
    char subject[96];
    char appearance[160];
    char plate[40];
    char source[64];
    char title[160];
    char snippet[300];
    double x, y, z;
    int has_pos;
    long long t;
    int has_t;
} CcObs;

typedef struct {
    double walk, jog, run, drive, radius;
    double max_gap_min;  /* 分钟；<=0 表示不限 */
    int window_min;      /* 分钟；<=0 表示不按窗过滤 DB 候选 */
} CcOpt;

typedef struct {
    char from[96];
    char to[96];
    char subject[96];
    char status[16];
    char transport[32];
    char explanation[800];
    long long gap;
    int has_gap;
    double dist;
    int has_dist;
    double req;
    int has_req;
} CcLink;

typedef struct {
    char from[96];
    char to[96];
    char key[200];
    char status[16];
    char explanation[420];
    double gap, dist, req;
    int has_gap, has_dist, has_req;
    int idx_from, idx_to;
} CcMLink;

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
    cJSON_AddStringToObject(r, "tool", "crosscam_link");
    cJSON_AddStringToObject(r, "code", code ? code : "BAD_REQUEST");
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

static int jnum(cJSON* o, const char* k, double* out) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d == d && d < 1e300 && d > -1e300) { *out = d; return 1; }
    }
    return 0;
}

static double round3(double v) {
    if (v != v || v > 1e300 || v < -1e300) return 0.0;
    return floor(v * 1000.0 + 0.5) / 1000.0;
}

static int ascii_lower(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    return c;
}

/* UTF-8 安全截断 + 控制字符/非法序列清洗：最多写 max_bytes 字节（不切坏汉字） */
static void clip_utf8(char* dst, size_t cap, const char* src, size_t max_bytes) {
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

/* 去首尾 ASCII 空白 + UTF-8 安全截断；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[4096];
    char* p;
    size_t n;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!src) return 0;
    if (max_bytes > sizeof(tmp) - 1) max_bytes = sizeof(tmp) - 1;
    clip_utf8(tmp, sizeof(tmp), src, max_bytes);
    p = tmp;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (!n) return 0;
    snprintf(dst, cap, "%s", p);
    return dst[0] ? 1 : 0;
}

static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

/* 归一化：去 ASCII 空白 + 小写 ASCII */
static int norm_key(const char* s, char* dst, size_t cap) {
    size_t j = 0;
    if (!dst || cap == 0) return 0;
    dst[0] = '\0';
    if (!s) return 0;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { s++; continue; }
        if (j + 1 >= cap) break;
        dst[j++] = (char)ascii_lower(c);
        s++;
    }
    dst[j] = '\0';
    return (int)j;
}

static const char* ci_strstr(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle || !needle[0]) return NULL;
    nl = strlen(needle);
    for (; *hay; hay++) {
        size_t k = 0;
        while (k < nl && hay[k] &&
               ascii_lower((unsigned char)hay[k]) == ascii_lower((unsigned char)needle[k])) k++;
        if (k == nl) return hay;
    }
    return NULL;
}

/* ================= 时间解析（自实现 civil->days，跨平台） ================= */
static long long days_from_civil(int y, int m, int d) {
    long long yy = (long long)y - (m <= 2 ? 1 : 0);
    long long era = (yy >= 0 ? yy : yy - 399) / 400;
    unsigned yoe = (unsigned)(yy - era * 400);
    unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}

static void civil_from_days(long long z, int* yy, int* mm, int* dd) {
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

static const char* parse_digits(const char* p, int min_d, int max_d, int* out) {
    int v = 0, n = 0;
    while (n < max_d && *p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        p++;
        n++;
    }
    if (n < min_d) return NULL;
    *out = v;
    return p;
}

static int parse_hms(const char* p, int* hh, int* mm, int* ss) {
    int h = 0, m = 0, s = 0;
    const char* q;
    q = parse_digits(p, 1, 2, &h);
    if (!q || *q != ':') return 0;
    q = parse_digits(q + 1, 1, 2, &m);
    if (!q) return 0;
    if (*q == ':') {
        q = parse_digits(q + 1, 1, 2, &s);
        if (!q) return 0;
    }
    while (*q == ' ' || *q == '\t') q++;
    if (*q == 'Z' || *q == 'z') q++;
    while (*q == ' ' || *q == '\t') q++;
    if (*q != '\0') return 0;
    if (h < 0 || h > 23 || m < 0 || m > 59 || s < 0 || s > 59) return 0;
    *hh = h; *mm = m; *ss = s;
    return 1;
}

static int parse_time_epoch(const char* s, long long* out) {
    char buf[80];
    char* p;
    int has_date = 0;
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    long long days = 0;
    const char* q;
    if (!s || !out) return 0;
    if (!trim_copy(buf, sizeof(buf), s, 72)) return 0;
    p = buf;
    {
        const char* scan = p;
        while (*scan && *scan != ':') {
            if (*scan == '-' || *scan == '/') { has_date = 1; break; }
            scan++;
        }
    }
    if (has_date) {
        char sep;
        q = parse_digits(p, 4, 4, &y);
        if (!q || (q - p) != 4 || (*q != '-' && *q != '/')) return 0;
        sep = *q;
        q = parse_digits(q + 1, 1, 2, &mo);
        if (!q || *q != sep) return 0;
        q = parse_digits(q + 1, 1, 2, &d);
        if (!q) return 0;
        if (mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
        {
            int cy = 0, cm = 0, cd = 0;
            long long dd = days_from_civil(y, mo, d);
            civil_from_days(dd, &cy, &cm, &cd);
            if (cy != y || cm != mo || cd != d) return 0;
            days = dd;
        }
        if (*q == 'T' || *q == 't') {
            q++;
        } else if (*q == ' ' || *q == '\t') {
            while (*q == ' ' || *q == '\t') q++;
        } else if (*q == '\0') {
            *out = days * 86400LL;
            return 1;
        } else {
            return 0;
        }
        if (!parse_hms(q, &hh, &mm, &ss)) return 0;
    } else {
        if (!parse_hms(p, &hh, &mm, &ss)) return 0;
        days = 0;
    }
    *out = days * 86400LL + (long long)hh * 3600LL + (long long)mm * 60LL + ss;
    return 1;
}

/* ================= 位置解析（手动 observations 的 pos） ================= */
static int read_vec3(cJSON* v, double* x, double* y, double* z) {
    if (v && cJSON_IsArray(v) && cJSON_GetArraySize(v) == 3) {
        cJSON* a = cJSON_GetArrayItem(v, 0);
        cJSON* b = cJSON_GetArrayItem(v, 1);
        cJSON* c = cJSON_GetArrayItem(v, 2);
        if (a && b && c && cJSON_IsNumber(a) && cJSON_IsNumber(b) && cJSON_IsNumber(c)) {
            double ax = a->valuedouble, ay = b->valuedouble, az = c->valuedouble;
            if (ax == ax && ay == ay && az == az && ax < 1e300 && ax > -1e300 &&
                ay < 1e300 && ay > -1e300 && az < 1e300 && az > -1e300) {
                *x = ax; *y = ay; *z = az;
                return 1;
            }
        }
    }
    return 0;
}

static int parse_pos(cJSON* ev, double* x, double* y, double* z) {
    cJSON* p = obj_get(ev, "pos");
    if (!p || cJSON_IsNull(p)) return 0;
    if (read_vec3(p, x, y, z)) return 1;
    if (cJSON_IsObject(p) && jnum(p, "x", x) && jnum(p, "y", y) && jnum(p, "z", z)) return 1;
    if (cJSON_IsString(p) && p->valuestring) {
        char tmp[160];
        char* q;
        double v[3];
        int k = 0;
        clip_utf8(tmp, sizeof(tmp), p->valuestring, 140);
        for (q = tmp; *q; q++) if (*q == ',') *q = ' ';
        q = tmp;
        while (*q && k < 3) {
            char* endp = NULL;
            double d;
            while (*q == ' ' || *q == '\t') q++;
            if (!*q) break;
            d = strtod(q, &endp);
            if (endp == q) break;
            if (d != d || d > 1e300 || d < -1e300) break;
            v[k++] = d;
            q = endp;
        }
        while (*q == ' ' || *q == '\t') q++;
        if (k == 3 && *q == '\0') { *x = v[0]; *y = v[1]; *z = v[2]; return 1; }
    }
    return 0;
}

/* ================= 文本键值提取（DB 详情/描述中的「地点：/主体：/车牌：」等） ================= */
static int is_delim_at(const char* p) {
    if (*p == ';' || *p == ',' || *p == '\n' || *p == '\r' || *p == '|') return 1;
    if (strncmp(p, "。", 3) == 0) return 1;
    if (strncmp(p, "；", 3) == 0) return 1;
    if (strncmp(p, "，", 3) == 0) return 1;
    if (strncmp(p, "、", 3) == 0) return 1;
    return 0;
}

/* 在 text 中找 key，跳过可选冒号/等号，拷到分隔符；返回 1 表示提取非空 */
static int find_kv_utf8(const char* text, const char* key, char* out, size_t cap, size_t max_bytes) {
    const char* p;
    size_t kl;
    if (!text || !key || !key[0] || !out || cap == 0) return 0;
    out[0] = '\0';
    kl = strlen(key);
    p = text;
    while ((p = strstr(p, key)) != NULL) {
        const char* q = p + kl;
        size_t j = 0;
        while (*q == ' ' || *q == '\t') q++;
        if (strncmp(q, "：", 3) == 0) q += 3;
        else if (*q == ':' || *q == '=') q++;
        while (*q == ' ' || *q == '\t') q++;
        if (*q != '\0' && !is_delim_at(q)) {
            while (*q && !is_delim_at(q) && j < max_bytes && j + 1 < cap) {
                unsigned char c = (unsigned char)*q;
                if (c < 0x20) break;
                if (c < 0x80) { out[j++] = (char)c; q++; }
                else {
                    size_t need = (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
                    size_t k;
                    int ok = 1;
                    for (k = 1; k < need; k++) {
                        unsigned char cc = (unsigned char)q[k];
                        if (cc == 0 || (cc & 0xC0) != 0x80) { ok = 0; break; }
                    }
                    if (!ok) break;
                    if (j + need > max_bytes || j + need + 1 > cap) break;
                    memcpy(out + j, q, need);
                    j += need;
                    q += need;
                }
            }
            while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\t')) j--;
            out[j] = '\0';
            if (j > 0) return 1;
        }
        p += kl;
    }
    return 0;
}

/* 依次尝试多个 key（以 ASCII '|' 分隔的 UTF-8 key 列表） */
static int extract_field(const char* text, const char* keys_pipe, char* out, size_t cap, size_t max_bytes) {
    char key[64];
    size_t ki = 0;
    const char* p = keys_pipe;
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!text || !text[0] || !keys_pipe) return 0;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (c == '|') {
            key[ki] = '\0';
            if (ki > 0 && find_kv_utf8(text, key, out, cap, max_bytes)) return 1;
            ki = 0;
            p++;
            continue;
        }
        if (ki + 1 < sizeof(key)) key[ki++] = (char)c;
        p++;
    }
    key[ki] = '\0';
    if (ki > 0 && find_kv_utf8(text, key, out, cap, max_bytes)) return 1;
    return 0;
}

/* ================= 候选池操作 ================= */
static int find_obs(const CcObs* obs, int n, const char* ref) {
    int i;
    if (!ref || !ref[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(obs[i].ref, ref) == 0) return i;
    }
    return -1;
}

static int obs_ref_exists(const CcObs* obs, int n, const char* ref) {
    return find_obs(obs, n, ref) >= 0;
}

static void obs_compose_title(CcObs* o) {
    if (o->title[0]) return;
    if (o->camera[0] && o->place[0] && strcmp(o->camera, o->place) != 0)
        snprintf(o->title, sizeof(o->title), "%s · %s", o->camera, o->place);
    else if (o->camera[0]) snprintf(o->title, sizeof(o->title), "%s", o->camera);
    else if (o->place[0]) snprintf(o->title, sizeof(o->title), "%s", o->place);
    else if (o->subject[0]) snprintf(o->title, sizeof(o->title), "观察 %s", o->ref);
    else if (o->type[0] && strcmp(o->type, "obs") == 0) snprintf(o->title, sizeof(o->title), "人工观察 %s", o->ref);
    else snprintf(o->title, sizeof(o->title), "%s", o->ref);
}

static void obs_compose_snippet(CcObs* o) {
    if (o->snippet[0]) return;
    if (o->time_raw[0]) { sappend(o->snippet, sizeof(o->snippet), "时间 "); sappend(o->snippet, sizeof(o->snippet), o->time_raw); sappend(o->snippet, sizeof(o->snippet), "；"); }
    if (o->place[0]) { sappend(o->snippet, sizeof(o->snippet), "地点 "); sappend(o->snippet, sizeof(o->snippet), o->place); sappend(o->snippet, sizeof(o->snippet), "；"); }
    if (o->subject[0]) { sappend(o->snippet, sizeof(o->snippet), "主体 "); sappend(o->snippet, sizeof(o->snippet), o->subject); sappend(o->snippet, sizeof(o->snippet), "；"); }
    if (o->appearance[0]) { sappend(o->snippet, sizeof(o->snippet), "外貌 "); sappend(o->snippet, sizeof(o->snippet), o->appearance); sappend(o->snippet, sizeof(o->snippet), "；"); }
    if (o->plate[0]) { sappend(o->snippet, sizeof(o->snippet), "号牌 "); sappend(o->snippet, sizeof(o->snippet), o->plate); sappend(o->snippet, sizeof(o->snippet), "；"); }
    if (o->source[0]) { sappend(o->snippet, sizeof(o->snippet), "来源 "); sappend(o->snippet, sizeof(o->snippet), o->source); }
}

/* 追加候选（ref 重复则加 #n 后缀保证唯一）；返回 1 成功 */
static int add_obs(CcObs* obs, int* nobs, CcObs* c) {
    char base[96];
    int k;
    if (!obs || !nobs || !c || *nobs >= CC_MAX_OBS) return 0;
    if (!c->ref[0]) return 0;
    snprintf(base, sizeof(base), "%s", c->ref);
    k = 1;
    while (obs_ref_exists(obs, *nobs, c->ref)) {
        k++;
        snprintf(c->ref, sizeof(c->ref), "%s#%d", base, k);
    }
    obs_compose_title(c);
    obs_compose_snippet(c);
    obs[(*nobs)++] = *c;
    return 1;
}

/* ================= options ================= */
static void parse_options(cJSON* root, CcOpt* opt) {
    cJSON* o = obj_get(root, "options");
    double v;
    opt->walk = 1.5;
    opt->jog = 3.0;
    opt->run = 5.0;
    opt->drive = 12.0;
    opt->radius = 1.5;
    opt->max_gap_min = 120.0;
    opt->window_min = 180;
    if (jnum(o, "walk_mps", &v) && v > 0.0) opt->walk = v;
    if (jnum(o, "jog_mps", &v) && v > 0.0) opt->jog = v;
    if (jnum(o, "run_mps", &v) && v > 0.0) opt->run = v;
    if (jnum(o, "drive_mps", &v) && v > 0.0) opt->drive = v;
    if (jnum(o, "same_place_radius", &v) && v >= 0.0) opt->radius = v;
    if (jnum(o, "max_gap_minutes", &v) && v >= 0.0) opt->max_gap_min = v;
    if (jnum(root, "window_minutes", &v) && v >= 0.0 && v < 1e7) opt->window_min = (int)v;
    else if (jnum(o, "window_minutes", &v) && v >= 0.0 && v < 1e7) opt->window_min = (int)v;
}

/* ================= 手动 observations 解析 ================= */
static int load_manual(cJSON* arr, CcObs* obs, int* nobs) {
    int n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
    int idx;
    for (idx = 0; idx < n && *nobs < CC_MAX_OBS; idx++) {
        cJSON* it = cJSON_GetArrayItem(arr, idx);
        CcObs c;
        char idbuf[64];
        if (!cJSON_IsObject(it)) continue;
        memset(&c, 0, sizeof(c));
        if (!trim_copy(idbuf, sizeof(idbuf), jstr(it, "id"), 40))
            snprintf(idbuf, sizeof(idbuf), "o%d", idx + 1);
        snprintf(c.ref, sizeof(c.ref), "obs:%s", idbuf);
        snprintf(c.type, sizeof(c.type), "obs");
        trim_copy(c.camera, sizeof(c.camera), jstr(it, "camera"), 72);
        trim_copy(c.place, sizeof(c.place), jstr(it, "place"), 100);
        trim_copy(c.time_raw, sizeof(c.time_raw), jstr(it, "time"), 48);
        trim_copy(c.subject, sizeof(c.subject), jstr(it, "subject"), 72);
        trim_copy(c.appearance, sizeof(c.appearance), jstr(it, "appearance"), 140);
        trim_copy(c.plate, sizeof(c.plate), jstr(it, "plate"), 28);
        trim_copy(c.source, sizeof(c.source), jstr(it, "source"), 48);
        if (!trim_copy(c.snippet, sizeof(c.snippet), jstr(it, "snippet"), 240))
            trim_copy(c.snippet, sizeof(c.snippet), jstr(it, "description"), 240);
        c.has_pos = parse_pos(it, &c.x, &c.y, &c.z);
        c.has_t = parse_time_epoch(c.time_raw, &c.t);
        add_obs(obs, nobs, &c);
    }
    return *nobs;
}

/* ================= 只读 DB 候选 ================= */
static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static int table_exists_locked(const char* name) {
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

static int col_exists_locked(const char* table, const char* col) {
    char sql[128];
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !table || !col) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(%s)", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* nm = txt_col(st, 1);
            if (nm && strcmp(nm, col) == 0) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

static int resolve_case_locked(const char* case_in, char* out_id, int cap) {
    sqlite3_stmt* st = NULL;
    int rc = 0;
    if (out_id && cap > 0) out_id[0] = '\0';
    if (!table_exists_locked("cases")) return -1;
    if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) != SQLITE_OK)
        return -1;
    S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        const char* id = txt_col(st, 0);
        if (id && id[0]) {
            if (out_id && cap > 0) snprintf(out_id, (size_t)cap, "%s", id);
            rc = 1;
        } else rc = 0;
    } else {
        rc = 0;
    }
    S.finalize(st);
    return rc;
}

static int win_ok(const CcObs* c, int use_win, long long lo, long long hi) {
    if (!use_win) return 1;
    if (!c->has_t) return 0;
    return (c->t >= lo && c->t <= hi) ? 1 : 0;
}

static int load_case_events_locked(const char* real_id, const CcOpt* opt, int use_win,
                                   long long lo, long long hi, CcObs* obs, int* nobs) {
    sqlite3_stmt* st = NULL;
    int added = 0;
    if (!table_exists_locked("case_events")) return 0;
    if (!col_exists_locked("case_events", "case_id") || !col_exists_locked("case_events", "at")) return 0;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(seq AS TEXT),''), COALESCE(actor,''), COALESCE(kind,''), "
        "COALESCE(detail,''), COALESCE(at,'') FROM case_events WHERE case_id=? "
        "ORDER BY COALESCE(at,'') DESC, seq DESC LIMIT 60", -1, &st, NULL) != SQLITE_OK)
        return 0;
    S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW && added < 24 && *nobs < CC_MAX_OBS) {
        const char* seq = txt_col(st, 0);
        const char* actor = txt_col(st, 1);
        const char* kind = txt_col(st, 2);
        const char* detail = txt_col(st, 3);
        const char* at = txt_col(st, 4);
        CcObs c;
        if (!seq[0]) continue;
        memset(&c, 0, sizeof(c));
        snprintf(c.ref, sizeof(c.ref), "event:%s", seq);
        snprintf(c.type, sizeof(c.type), "event");
        trim_copy(c.camera, sizeof(c.camera), actor, 60);
        trim_copy(c.time_raw, sizeof(c.time_raw), at, 48);
        c.has_t = parse_time_epoch(c.time_raw, &c.t);
        if (!win_ok(&c, use_win, lo, hi)) continue;
        extract_field(detail, "地点|位置|place", c.place, sizeof(c.place), 90);
        extract_field(detail, "主体|人员|嫌疑人|subject|person", c.subject, sizeof(c.subject), 60);
        extract_field(detail, "外观|衣着|特征|appearance", c.appearance, sizeof(c.appearance), 100);
        extract_field(detail, "车牌|号牌|plate", c.plate, sizeof(c.plate), 24);
        trim_copy(c.title, sizeof(c.title), kind, 100);
        memset(c.snippet, 0, sizeof(c.snippet));
        trim_copy(c.snippet, sizeof(c.snippet), detail, 240);
        snprintf(c.source, sizeof(c.source), "case_events");
        if (add_obs(obs, nobs, &c)) added++;
    }
    S.finalize(st);
    return added;
}

static int json_obj_str(cJSON* o, const char* const* keys, int nk, char* out, size_t cap, size_t max_bytes) {
    int i;
    for (i = 0; i < nk; i++) {
        cJSON* v = obj_get(o, keys[i]);
        if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
            if (trim_copy(out, cap, v->valuestring, max_bytes)) return 1;
        }
    }
    return 0;
}

static int json_arr_first(cJSON* arr, const char* const* keys, int nk, char* out, size_t cap, size_t max_bytes) {
    int n, i;
    if (!arr || !cJSON_IsArray(arr)) return 0;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n && i < 8; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (!it) continue;
        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0])
            return trim_copy(out, cap, it->valuestring, max_bytes);
        if (cJSON_IsObject(it)) {
            if (json_obj_str(it, keys, nk, out, cap, max_bytes)) return 1;
            {
                cJSON* ch;
                for (ch = it->child; ch; ch = ch->next) {
                    if (ch && cJSON_IsString(ch) && ch->valuestring && ch->valuestring[0])
                        return trim_copy(out, cap, ch->valuestring, max_bytes);
                }
            }
        }
    }
    return 0;
}

static int json_first_from_text(const char* js, const char* const* keys, int nk, char* out, size_t cap, size_t max_bytes) {
    cJSON* p;
    int ok = 0;
    out[0] = '\0';
    if (!js || !js[0]) return 0;
    p = cJSON_Parse(js);
    if (!p) return 0;
    if (cJSON_IsArray(p)) ok = json_arr_first(p, keys, nk, out, cap, max_bytes);
    else if (cJSON_IsObject(p)) ok = json_obj_str(p, keys, nk, out, cap, max_bytes);
    else if (cJSON_IsString(p) && p->valuestring) ok = trim_copy(out, cap, p->valuestring, max_bytes);
    cJSON_Delete(p);
    return ok;
}

static int load_surveil_events_locked(const char* real_id, int use_win, long long lo, long long hi,
                                      CcObs* obs, int* nobs) {
    sqlite3_stmt* st = NULL;
    int added = 0;
    static const char* const person_keys[] = { "name", "label", "identity", "subject", "person", "desc" };
    static const char* const plate_keys[] = { "plate", "plate_no", "plateNo", "number", "text", "name" };
    if (!table_exists_locked("surveil_events")) return 0;
    if (!col_exists_locked("surveil_events", "id") || !col_exists_locked("surveil_events", "case_id") ||
        !col_exists_locked("surveil_events", "occurred_at") || !col_exists_locked("surveil_events", "location"))
        return 0;
    if (S.prepare_v2(g_db,
        "SELECT COALESCE(CAST(id AS TEXT),''), COALESCE(occurred_at,''), COALESCE(location,''), "
        "COALESCE(persons_json,''), COALESCE(vehicles_json,''), COALESCE(actions,''), "
        "COALESCE(description,''), COALESCE(analysis_id,'') FROM surveil_events WHERE case_id=? "
        "ORDER BY COALESCE(occurred_at,'') DESC, id DESC LIMIT 30", -1, &st, NULL) != SQLITE_OK)
        return 0;
    S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW && added < 20 && *nobs < CC_MAX_OBS) {
        const char* id = txt_col(st, 0);
        const char* occurred = txt_col(st, 1);
        const char* location = txt_col(st, 2);
        const char* persons = txt_col(st, 3);
        const char* vehicles = txt_col(st, 4);
        const char* actions = txt_col(st, 5);
        const char* desc = txt_col(st, 6);
        const char* aid = txt_col(st, 7);
        CcObs c;
        if (!id[0]) continue;
        memset(&c, 0, sizeof(c));
        snprintf(c.ref, sizeof(c.ref), "surveil:%s", id);
        snprintf(c.type, sizeof(c.type), "surveil");
        trim_copy(c.time_raw, sizeof(c.time_raw), occurred, 48);
        c.has_t = parse_time_epoch(c.time_raw, &c.t);
        if (!win_ok(&c, use_win, lo, hi)) continue;
        trim_copy(c.place, sizeof(c.place), location, 100);
        if (aid[0]) snprintf(c.camera, sizeof(c.camera), "监控分析 %.40s", aid);
        else trim_copy(c.camera, sizeof(c.camera), location, 72);
        if (!json_first_from_text(persons, person_keys, 6, c.subject, sizeof(c.subject), 60))
            extract_field(desc, "主体|人员|人员：|person", c.subject, sizeof(c.subject), 60);
        if (!json_first_from_text(vehicles, plate_keys, 6, c.plate, sizeof(c.plate), 24))
            extract_field(desc, "车牌|号牌|plate", c.plate, sizeof(c.plate), 24);
        trim_copy(c.appearance, sizeof(c.appearance), desc, 120);
        snprintf(c.title, sizeof(c.title), "监控事件 %s", id);
        if (actions[0]) { trim_copy(c.snippet, sizeof(c.snippet), actions, 100); sappend(c.snippet, sizeof(c.snippet), "；"); }
        if (desc[0]) {
            char dt[220];
            trim_copy(dt, sizeof(dt), desc, 200);
            sappend(c.snippet, sizeof(c.snippet), dt);
        }
        snprintf(c.source, sizeof(c.source), "surveil_events");
        if (add_obs(obs, nobs, &c)) added++;
    }
    S.finalize(st);
    return added;
}

static int load_clues_locked(const char* real_id, int use_win, long long lo, long long hi,
                             CcObs* obs, int* nobs) {
    sqlite3_stmt* st = NULL;
    int added = 0;
    char sql[768];
    char id_expr[80], ts_expr[80], mod_expr[80], kind_expr[80], label_expr[80], src_expr[80], pay_expr[80];
    if (!table_exists_locked("inquiry_clues")) return 0;
    if (!col_exists_locked("inquiry_clues", "case_id") || !col_exists_locked("inquiry_clues", "id")) return 0;
    snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(id AS TEXT),'')");
    if (col_exists_locked("inquiry_clues", "ts")) snprintf(ts_expr, sizeof(ts_expr), "COALESCE(CAST(ts AS TEXT),'')");
    else if (col_exists_locked("inquiry_clues", "created_at")) snprintf(ts_expr, sizeof(ts_expr), "COALESCE(CAST(created_at AS TEXT),'')");
    else snprintf(ts_expr, sizeof(ts_expr), "''");
    if (col_exists_locked("inquiry_clues", "modality")) snprintf(mod_expr, sizeof(mod_expr), "COALESCE(CAST(modality AS TEXT),'')");
    else snprintf(mod_expr, sizeof(mod_expr), "''");
    if (col_exists_locked("inquiry_clues", "kind")) snprintf(kind_expr, sizeof(kind_expr), "COALESCE(CAST(kind AS TEXT),'')");
    else snprintf(kind_expr, sizeof(kind_expr), "''");
    if (col_exists_locked("inquiry_clues", "label")) snprintf(label_expr, sizeof(label_expr), "COALESCE(CAST(label AS TEXT),'')");
    else snprintf(label_expr, sizeof(label_expr), "''");
    if (col_exists_locked("inquiry_clues", "source")) snprintf(src_expr, sizeof(src_expr), "COALESCE(CAST(source AS TEXT),'')");
    else snprintf(src_expr, sizeof(src_expr), "''");
    if (col_exists_locked("inquiry_clues", "payload")) snprintf(pay_expr, sizeof(pay_expr), "COALESCE(CAST(payload AS TEXT),'')");
    else snprintf(pay_expr, sizeof(pay_expr), "''");
    snprintf(sql, sizeof(sql), "SELECT %s, %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 20",
             id_expr, ts_expr, mod_expr, kind_expr, label_expr, src_expr, pay_expr);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
    while (S.step(st) == SQLITE_ROW && added < 16 && *nobs < CC_MAX_OBS) {
        const char* id = txt_col(st, 0);
        const char* ts = txt_col(st, 1);
        const char* modality = txt_col(st, 2);
        const char* kind = txt_col(st, 3);
        const char* label = txt_col(st, 4);
        const char* src = txt_col(st, 5);
        const char* payload = txt_col(st, 6);
        static const char* const k_time[] = { "time", "ts", "at", "occurred_at" };
        static const char* const k_place[] = { "place", "location", "地点" };
        static const char* const k_cam[] = { "camera", "监控", "摄像头" };
        static const char* const k_subj[] = { "subject", "person", "主体", "嫌疑人" };
        static const char* const k_app[] = { "appearance", "外貌", "衣着" };
        static const char* const k_plate[] = { "plate", "plate_no", "车牌", "号牌" };
        static const char* const k_snip[] = { "snippet", "description", "text", "content" };
        CcObs c;
        cJSON* pj = NULL;
        if (!id[0]) continue;
        memset(&c, 0, sizeof(c));
        snprintf(c.ref, sizeof(c.ref), "clue:%s", id);
        snprintf(c.type, sizeof(c.type), "clue");
        if (payload && payload[0] && (payload[0] == '{' || payload[0] == '[')) pj = cJSON_Parse(payload);
        if (!(pj && cJSON_IsObject(pj)) || !json_obj_str(pj, k_time, 4, c.time_raw, sizeof(c.time_raw), 48)) {
            if (!trim_copy(c.time_raw, sizeof(c.time_raw), ts, 48)) c.time_raw[0] = '\0';
        }
        c.has_t = parse_time_epoch(c.time_raw, &c.t);
        if (!win_ok(&c, use_win, lo, hi)) { if (pj) cJSON_Delete(pj); continue; }
        if (pj && cJSON_IsObject(pj)) {
            if (!json_obj_str(pj, k_place, 3, c.place, sizeof(c.place), 100))
                extract_field(payload, "地点|位置|place", c.place, sizeof(c.place), 90);
            if (!json_obj_str(pj, k_cam, 3, c.camera, sizeof(c.camera), 72))
                trim_copy(c.camera, sizeof(c.camera), src, 72);
            if (!json_obj_str(pj, k_subj, 4, c.subject, sizeof(c.subject), 60))
                extract_field(payload, "主体|人员|subject", c.subject, sizeof(c.subject), 60);
            if (!json_obj_str(pj, k_app, 3, c.appearance, sizeof(c.appearance), 120))
                extract_field(payload, "外貌|衣着|外观", c.appearance, sizeof(c.appearance), 100);
            if (!json_obj_str(pj, k_plate, 4, c.plate, sizeof(c.plate), 24))
                extract_field(payload, "车牌|号牌|plate", c.plate, sizeof(c.plate), 24);
            c.has_pos = parse_pos(pj, &c.x, &c.y, &c.z);
            if (!json_obj_str(pj, k_snip, 4, c.snippet, sizeof(c.snippet), 220))
                trim_copy(c.snippet, sizeof(c.snippet), payload, 220);
        } else {
            trim_copy(c.camera, sizeof(c.camera), src, 72);
            extract_field(payload, "地点|位置|place", c.place, sizeof(c.place), 90);
            extract_field(payload, "摄像头|监控点|camera", c.camera, sizeof(c.camera), 60);
            extract_field(payload, "主体|人员|subject", c.subject, sizeof(c.subject), 60);
            extract_field(payload, "外貌|衣着|外观", c.appearance, sizeof(c.appearance), 100);
            extract_field(payload, "车牌|号牌|plate", c.plate, sizeof(c.plate), 24);
            trim_copy(c.snippet, sizeof(c.snippet), payload, 220);
        }
        if (pj) cJSON_Delete(pj);
        if (!c.camera[0]) trim_copy(c.camera, sizeof(c.camera), modality, 48);
        if (label[0]) trim_copy(c.title, sizeof(c.title), label, 100);
        else if (kind[0]) trim_copy(c.title, sizeof(c.title), kind, 100);
        if (modality[0] && !c.source[0]) trim_copy(c.source, sizeof(c.source), modality, 48);
        else trim_copy(c.source, sizeof(c.source), src, 48);
        if (add_obs(obs, nobs, &c)) added++;
    }
    S.finalize(st);
    return added;
}

/* ================= 确定性可达性判定 ================= */
static void eval_pair(const CcObs* a, const CcObs* b, const CcOpt* opt, CcLink* out) {
    int has_gap = (a->has_t && b->has_t);
    int has_dist = 0;
    long long gap = 0, agap;
    double dist = 0.0, req = 0.0;
    int has_req = 0;
    const char* status = "unknown";
    const char* transport = "无法判断";
    char expl[760];

    memset(out, 0, sizeof(*out));
    snprintf(out->from, sizeof(out->from), "%s", a->ref);
    snprintf(out->to, sizeof(out->to), "%s", b->ref);
    if (a->subject[0]) snprintf(out->subject, sizeof(out->subject), "%s", a->subject);
    else if (b->subject[0]) snprintf(out->subject, sizeof(out->subject), "%s", b->subject);
    else if (a->plate[0] || b->plate[0]) snprintf(out->subject, sizeof(out->subject), "%s", a->plate[0] ? a->plate : b->plate);
    else if (a->appearance[0] || b->appearance[0]) snprintf(out->subject, sizeof(out->subject), "%s", a->appearance[0] ? a->appearance : b->appearance);

    if (has_gap) gap = b->t - a->t;
    if (a->has_pos && b->has_pos) {
        double dx = b->x - a->x, dy = b->y - a->y, dz = b->z - a->z;
        dist = sqrt(dx * dx + dy * dy + dz * dz);
        has_dist = 1;
    } else if (a->place[0] && b->place[0]) {
        char na[160], nb[160];
        norm_key(a->place, na, sizeof(na));
        norm_key(b->place, nb, sizeof(nb));
        if (na[0] && strcmp(na, nb) == 0) { dist = 0.0; has_dist = 1; }
    }
    agap = gap < 0 ? -gap : gap;
    expl[0] = '\0';

    if (!has_gap || !has_dist) {
        char why[420];
        size_t used = 0;
        why[0] = '\0';
        if (!a->has_t) { snprintf(why + used, sizeof(why) - used, "观察 %s 时间缺失或无法解析", a->ref); used = strlen(why); }
        if (!b->has_t) { snprintf(why + used, sizeof(why) - used, "%s观察 %s 时间缺失或无法解析", used ? "；" : "", b->ref); used = strlen(why); }
        if (!a->has_pos) { snprintf(why + used, sizeof(why) - used, "%s观察 %s 位置未知（无坐标且地点为空或无法匹配）", used ? "；" : "", a->ref); used = strlen(why); }
        if (!b->has_pos) { snprintf(why + used, sizeof(why) - used, "%s观察 %s 位置未知（无坐标且地点为空或无法匹配）", used ? "；" : "", b->ref); }
        snprintf(expl, sizeof(expl), "无法判定：%s，无法完成速度约束核验。", why);
    } else if (agap == 0 && dist > 0.0) {
        status = "impossible";
        transport = "无";
        snprintf(expl, sizeof(expl),
                 "两次观察时间相同但相距 %.3f 米：同一主体不可能同时出现在两地，判定为不可达；建议核查时间记录、地点描述或身份识别。",
                 dist);
    } else {
        long long denom = agap > 1 ? agap : 1;
        double max_gap_s = opt->max_gap_min * 60.0;
        req = dist / (double)denom;
        has_req = 1;
        if (max_gap_s > 0.0 && (double)agap > max_gap_s + 1e-9) {
            status = "unknown";
            transport = "超过关联时间窗";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒（所需速度 %.3f m/s），超过最大关联时间窗 %.0f 分钟，无法直接判定为同一轨迹的相邻点位；建议调取中间时段监控补齐",
                     dist, agap, req, opt->max_gap_min);
        } else if (req <= opt->walk + 1e-9) {
            status = "feasible";
            transport = "步行";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，不超过步行阈值 %.3f m/s，步行即可到达，物理可达。",
                     dist, agap, req, opt->walk);
        } else if (req <= opt->jog + 1e-9) {
            status = "tight";
            transport = "慢跑";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过步行阈值 %.3f m/s 但不超过慢跑阈值 %.3f m/s：需慢跑前往，时间紧张但物理可达，建议核实交通方式。",
                     dist, agap, req, opt->walk, opt->jog);
        } else if (req <= opt->run + 1e-9) {
            status = "tight";
            transport = "奔跑";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过慢跑阈值 %.3f m/s 但不超过奔跑阈值 %.3f m/s：需奔跑前往，时间紧张但物理可达，建议核实交通方式与监控。",
                     dist, agap, req, opt->jog, opt->run);
        } else if (req <= opt->drive + 1e-9) {
            status = "tight";
            transport = "驾车";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过奔跑阈值 %.3f m/s 但不超过驾车阈值 %.3f m/s：需驾车前往，建议核实交通工具、路线与用时。",
                     dist, agap, req, opt->run, opt->drive);
        } else {
            status = "impossible";
            transport = "超出驾车速度";
            snprintf(expl, sizeof(expl),
                     "两次观察相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过驾车阈值 %.3f m/s：物理不可达，建议核查监控/记录时间是否准确、地点描述与身份识别是否有误。",
                     dist, agap, req, opt->drive);
        }
    }
    snprintf(out->status, sizeof(out->status), "%s", status);
    snprintf(out->transport, sizeof(out->transport), "%s", transport);
    snprintf(out->explanation, sizeof(out->explanation), "%s", expl);
    out->has_gap = has_gap;
    out->gap = gap;
    out->has_dist = has_dist;
    out->dist = dist;
    out->has_req = has_req;
    out->req = req;
}

/* 主体分组键：subject -> plate -> appearance -> 自成一组的未标注主体 */
static void group_key(const CcObs* o, char* key, size_t cap) {
    char nk[220];
    if (o->subject[0]) {
        norm_key(o->subject, nk, sizeof(nk));
        if (nk[0]) { snprintf(key, cap, "S:%s", nk); return; }
    }
    if (o->plate[0]) {
        norm_key(o->plate, nk, sizeof(nk));
        if (nk[0]) { snprintf(key, cap, "P:%s", nk); return; }
    }
    if (o->appearance[0]) {
        norm_key(o->appearance, nk, sizeof(nk));
        if (nk[0]) { snprintf(key, cap, "A:%s", nk); return; }
    }
    snprintf(key, cap, "U:%s", o->ref);
}

static int idx_before(const CcObs* obs, int a, int b) {
    if (obs[a].has_t != obs[b].has_t) return obs[a].has_t ? 1 : 0;
    if (obs[a].has_t && obs[b].has_t) {
        if (obs[a].t != obs[b].t) return obs[a].t < obs[b].t ? 1 : 0;
    }
    return a < b ? 1 : 0;
}

/* 分组 + 组内排序 + 相邻对确定性判定；返回组数，det 输出相邻链接 */
static int build_det_links(const CcObs* obs, int nobs, const CcOpt* opt, CcLink* det, int maxdet, int* ndet) {
    int done[CC_MAX_OBS];
    int groups = 0;
    int i, j;
    memset(done, 0, sizeof(done));
    *ndet = 0;
    for (i = 0; i < nobs; i++) {
        char ki[220];
        int idxs[CC_MAX_OBS];
        int m = 0, k;
        if (done[i]) continue;
        done[i] = 1;
        group_key(&obs[i], ki, sizeof(ki));
        idxs[m++] = i;
        for (j = i + 1; j < nobs; j++) {
            char kj[220];
            if (done[j]) continue;
            group_key(&obs[j], kj, sizeof(kj));
            if (strcmp(ki, kj) == 0) {
                idxs[m++] = j;
                done[j] = 1;
            }
        }
        groups++;
        /* 插入排序：已知时间升序在前，未知时间按输入顺序在后 */
        for (k = 1; k < m; k++) {
            int cur = idxs[k];
            int q = k - 1;
            while (q >= 0 && !idx_before(obs, idxs[q], cur)) {
                idxs[q + 1] = idxs[q];
                q--;
            }
            idxs[q + 1] = cur;
        }
        for (k = 0; k + 1 < m; k++) {
            if (*ndet >= maxdet) return groups;
            eval_pair(&obs[idxs[k]], &obs[idxs[k + 1]], opt, &det[*ndet]);
            (*ndet)++;
        }
    }
    return groups;
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」跨镜轨迹串联研判助手（仅作办案辅助，须人工复核）。\n"
    "你会收到候选观察 observations（每条有唯一 ref_id，来自多路监控/事件/线索或人工录入）"
    "以及确定性可达性初判 deterministic_links（纯速度约束规则）。\n"
    "请基于候选观察，把疑似同一主体的点位按时间串联为跨镜轨迹，并给出关联依据。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/解释，必须直接以 { 开头。\n"
    "- schema：{\"tracks\":[{\"subject\":\"主体称谓\",\"sightings\":[{\"id\":\"候选ref_id\",\"camera\":\"\",\"time\":\"\",\"place\":\"\",\"quote\":\"可选原文\"}],"
    "\"link_basis\":\"关联依据（外貌/衣着/车辆/号牌/时空可达/同行等）\",\"confidence\":\"high|medium|low\",\"gaps\":[\"缺失环节/待调取摄像头\"]}],"
    "\"links\":[{\"from\":\"候选ref_id\",\"to\":\"候选ref_id\",\"status\":\"feasible|tight|impossible|unknown\","
    "\"time_gap_s\":N或null,\"distance_m\":N或null,\"required_mps\":N或null,\"explanation\":\"...\"}],"
    "\"unlinked\":[{\"id\":\"候选ref_id\",\"reason\":\"...\"}],\"summary\":\"一句话总结\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 所有 tracks[].sightings[].id、links[].from、links[].to、unlinked[].id 必须逐字复制 observations 中出现的 ref_id，严禁编造或改写 ref_id。\n"
    "- 不得编造候选观察中不存在的摄像头、时间、地点、车牌或外貌特征；无依据处写“待核实”。\n"
    "- 关联依据只写候选观察中实际可见/可推出的特征（外貌、衣着、车辆、号牌、时空可达、同行等）；依据不足时 confidence 用 low。\n"
    "- 可达性 status 只能取 feasible/tight/impossible/unknown：feasible=按速度阈值可达，tight=需慢跑/奔跑/驾车、时间紧张，"
    "impossible=物理不可达（同刻异地或超出驾车速度），unknown=时间或位置信息不足。\n"
    "- 不得作定罪、量刑、身份同一认定等结论，只说“疑似同一主体/疑似关联”。\n"
    "- 无法归入任何 track 的观察放入 unlinked 并说明原因；不得遗漏 observation_count 条候选中的关键观察而不作交代。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文；tracks 最多 10 条，每条 sightings 最多 20 条，links 最多 30 条，unlinked 最多 30 条；总输出控制在 3500 字符以内。\n";

static void add_clipped(cJSON* o, const char* k, const char* v, size_t maxb) {
    char buf[512];
    if (!o || !k || !v || !v[0]) return;
    if (maxb > sizeof(buf) - 1) maxb = sizeof(buf) - 1;
    if (trim_copy(buf, sizeof(buf), v, maxb)) cJSON_AddStringToObject(o, k, buf);
}

static char* build_user_prompt(const char* case_id, const CcObs* obs, int nobs,
                               const CcLink* det, int ndet, const CcOpt* opt, int compact) {
    int limit = nobs;
    int maxlim = compact ? 50 : 80;
    int try_i;
    size_t snip_cap = compact ? 56 : 130;
    size_t app_cap = compact ? 60 : 130;
    size_t expl_cap = compact ? 90 : 190;
    if (limit > maxlim) limit = maxlim;
    for (try_i = 0; try_i < 8; try_i++) {
        cJSON* u = cJSON_CreateObject();
        cJSON* arr;
        cJSON* dl;
        cJSON* jo;
        char* s;
        int i;
        if (!u) return NULL;
        if (case_id && case_id[0]) cJSON_AddStringToObject(u, "case_id", case_id);
        jo = cJSON_CreateObject();
        cJSON_AddNumberToObject(jo, "walk_mps", opt->walk);
        cJSON_AddNumberToObject(jo, "jog_mps", opt->jog);
        cJSON_AddNumberToObject(jo, "run_mps", opt->run);
        cJSON_AddNumberToObject(jo, "drive_mps", opt->drive);
        cJSON_AddNumberToObject(jo, "max_gap_minutes", opt->max_gap_min);
        cJSON_AddItemToObject(u, "options", jo);
        cJSON_AddNumberToObject(u, "total_observations", nobs);
        cJSON_AddNumberToObject(u, "included_observations", limit);
        arr = cJSON_CreateArray();
        for (i = 0; i < limit; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "ref_id", obs[i].ref);
            cJSON_AddStringToObject(o, "type", obs[i].type);
            add_clipped(o, "camera", obs[i].camera, 72);
            add_clipped(o, "place", obs[i].place, 90);
            add_clipped(o, "time", obs[i].time_raw, 40);
            add_clipped(o, "subject", obs[i].subject, 60);
            add_clipped(o, "appearance", obs[i].appearance, app_cap);
            add_clipped(o, "plate", obs[i].plate, 24);
            if (obs[i].has_pos) {
                cJSON* p = cJSON_CreateArray();
                cJSON_AddItemToArray(p, cJSON_CreateNumber(round3(obs[i].x)));
                cJSON_AddItemToArray(p, cJSON_CreateNumber(round3(obs[i].y)));
                cJSON_AddItemToArray(p, cJSON_CreateNumber(round3(obs[i].z)));
                cJSON_AddItemToObject(o, "pos", p);
            }
            add_clipped(o, "source", obs[i].source, 40);
            add_clipped(o, "snippet", obs[i].snippet, snip_cap);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(u, "observations", arr);
        dl = cJSON_CreateArray();
        for (i = 0; i < ndet; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "from", det[i].from);
            cJSON_AddStringToObject(o, "to", det[i].to);
            add_clipped(o, "subject", det[i].subject, 60);
            cJSON_AddStringToObject(o, "status", det[i].status);
            if (det[i].has_gap) cJSON_AddNumberToObject(o, "time_gap_s", round3((double)det[i].gap));
            else cJSON_AddNullToObject(o, "time_gap_s");
            if (det[i].has_dist) cJSON_AddNumberToObject(o, "distance_m", round3(det[i].dist));
            else cJSON_AddNullToObject(o, "distance_m");
            if (det[i].has_req) cJSON_AddNumberToObject(o, "required_mps", round3(det[i].req));
            else cJSON_AddNullToObject(o, "required_mps");
            add_clipped(o, "explanation", det[i].explanation, expl_cap);
            cJSON_AddItemToArray(dl, o);
        }
        cJSON_AddItemToObject(u, "deterministic_links", dl);
        s = cJSON_PrintUnformatted(u);
        cJSON_Delete(u);
        if (!s) return NULL;
        if ((int)strlen(s) <= CC_PROMPT_BUDGET || limit <= 8) return s;
        free(s);
        limit = limit * 3 / 4;
        if (limit < 8) limit = 8;
    }
    return NULL;
}

/* ================= 模型输出清洗/校验 ================= */
static char* trim_ws(char* s) {
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = '\0';
    return s;
}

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

static void norm_status(const char* raw, char* out, size_t cap) {
    char t[24];
    size_t i;
    out[0] = '\0';
    if (!raw) return;
    for (i = 0; i < sizeof(t) - 1 && raw[i]; i++) t[i] = (char)ascii_lower((unsigned char)raw[i]);
    t[i] = '\0';
    {
        char* p = t;
        size_t n;
        while (*p == ' ' || *p == '\t') p++;
        n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t')) p[--n] = '\0';
        if (strcmp(p, "feasible") == 0 || strcmp(p, "tight") == 0 ||
            strcmp(p, "impossible") == 0 || strcmp(p, "unknown") == 0)
            snprintf(out, cap, "%s", p);
    }
}

static const char* norm_confidence(const char* raw) {
    char t[24];
    size_t i;
    if (!raw) return "low";
    for (i = 0; i < sizeof(t) - 1 && raw[i]; i++) t[i] = (char)ascii_lower((unsigned char)raw[i]);
    t[i] = '\0';
    if (strcmp(t, "high") == 0) return "high";
    if (strcmp(t, "medium") == 0) return "medium";
    if (strcmp(t, "low") == 0) return "low";
    return "low";
}

static void pair_key(const char* a, const char* b, char* out, size_t cap) {
    if (strcmp(a, b) <= 0) snprintf(out, cap, "%s|%s", a, b);
    else snprintf(out, cap, "%s|%s", b, a);
}

static void cite_note(int idx, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= CC_MAX_OBS) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < CC_MAX_CITE) cite_order[(*cite_n)++] = idx;
}

static void add_link_fields(cJSON* o, const char* status, int has_gap, double gap,
                            int has_dist, double dist, int has_req, double req) {
    cJSON_AddStringToObject(o, "status", status);
    if (has_gap) cJSON_AddNumberToObject(o, "time_gap_s", round3(gap));
    else cJSON_AddNullToObject(o, "time_gap_s");
    if (has_dist) cJSON_AddNumberToObject(o, "distance_m", round3(dist));
    else cJSON_AddNullToObject(o, "distance_m");
    if (has_req) cJSON_AddNumberToObject(o, "required_mps", round3(req));
    else cJSON_AddNullToObject(o, "required_mps");
}

/* 组装成功响应；*had_content=0 表示模型输出无任何可用内容（调用方重试/报 LLM_INVALID_JSON） */
static char* build_response(const char* case_id, const CcObs* obs, int nobs, int subject_count,
                            const CcLink* det, int ndet, const CcOpt* opt, cJSON* model,
                            int* had_content) {
    cJSON* out = NULL;
    cJSON* jtracks = NULL;
    cJSON* junl = NULL;
    cJSON* jlinks = NULL;
    cJSON* jcits = NULL;
    CcMLink* mls = NULL;
    int nm = 0;
    int cite_used[CC_MAX_OBS];
    int cite_order[CC_MAX_CITE];
    int cite_n = 0;
    char summary[820];
    int i, ti, li;
    char* result = NULL;

    if (had_content) *had_content = 0;
    memset(cite_used, 0, sizeof(cite_used));
    memset(cite_order, 0, sizeof(cite_order));
    summary[0] = '\0';
    trim_copy(summary, sizeof(summary), jstr(model, "summary"), 700);

    out = cJSON_CreateObject();
    jtracks = cJSON_CreateArray();
    junl = cJSON_CreateArray();
    jlinks = cJSON_CreateArray();
    jcits = cJSON_CreateArray();
    mls = (CcMLink*)calloc(CC_MAX_MLINK, sizeof(CcMLink));
    if (!out || !jtracks || !junl || !jlinks || !jcits || !mls) goto cleanup;

    /* ---------- tracks ---------- */
    {
        cJSON* mt = obj_get(model, "tracks");
        int tn = (mt && cJSON_IsArray(mt)) ? cJSON_GetArraySize(mt) : 0;
        for (ti = 0; ti < tn && cJSON_GetArraySize(jtracks) < CC_MAX_TRACKS; ti++) {
            cJSON* it = cJSON_GetArrayItem(mt, ti);
            cJSON* ms;
            cJSON* ts;
            int sn, si, added = 0;
            int seen_local[CC_MAX_OBS];
            char subj[150], basis[520];
            if (!cJSON_IsObject(it)) continue;
            subj[0] = '\0'; basis[0] = '\0';
            trim_copy(subj, sizeof(subj), jstr(it, "subject"), 110);
            trim_copy(basis, sizeof(basis), jstr(it, "link_basis"), 380);
            ms = obj_get(it, "sightings");
            sn = (ms && cJSON_IsArray(ms)) ? cJSON_GetArraySize(ms) : 0;
            ts = cJSON_CreateArray();
            if (!ts) continue;
            memset(seen_local, 0, sizeof(seen_local));
            for (si = 0; si < sn && added < CC_MAX_SIGHTS; si++) {
                cJSON* s = cJSON_GetArrayItem(ms, si);
                char idbuf[96];
                const char* rid = "";
                const char* quote = "";
                int idx;
                cJSON* so;
                if (cJSON_IsObject(s)) {
                    rid = jstr(s, "id");
                    if (!rid[0]) rid = jstr(s, "ref_id");
                    if (!rid[0]) rid = jstr(s, "ref");
                    quote = jstr(s, "quote");
                    if (!quote[0]) quote = jstr(s, "snippet");
                } else if (cJSON_IsString(s) && s->valuestring) {
                    rid = s->valuestring;
                } else {
                    continue;
                }
                if (!trim_copy(idbuf, sizeof(idbuf), rid, 80)) continue;
                idx = find_obs(obs, nobs, idbuf);
                if (idx < 0) continue; /* 编造/改写 ref_id：丢弃 */
                if (seen_local[idx]) continue;
                seen_local[idx] = 1;
                cite_note(idx, cite_used, cite_order, &cite_n);
                so = cJSON_CreateObject();
                if (!so) continue;
                cJSON_AddStringToObject(so, "id", obs[idx].ref);
                cJSON_AddStringToObject(so, "camera", obs[idx].camera);
                cJSON_AddStringToObject(so, "time", obs[idx].time_raw);
                cJSON_AddStringToObject(so, "place", obs[idx].place);
                if (quote[0]) add_clipped(so, "quote", quote, 120);
                cJSON_AddItemToArray(ts, so);
                added++;
            }
            if (added == 0) { cJSON_Delete(ts); continue; }
            {
                cJSON* tr = cJSON_CreateObject();
                char sb[150]; /* subj 最长 110 字节，缓冲区需留余量避免截断多字节字符 */
                if (!subj[0]) {
                    /* 以首个 sighting 的候选主体回填 */
                    cJSON* first = cJSON_GetArrayItem(ts, 0);
                    const char* fid = first ? jstr(first, "id") : "";
                    int fi2 = find_obs(obs, nobs, fid);
                    if (fi2 >= 0 && obs[fi2].subject[0]) trim_copy(sb, sizeof(sb), obs[fi2].subject, 80);
                    else snprintf(sb, sizeof(sb), "疑似同一主体");
                } else snprintf(sb, sizeof(sb), "%s", subj);
                cJSON_AddStringToObject(tr, "subject", sb);
                cJSON_AddItemToObject(tr, "sightings", ts);
                cJSON_AddStringToObject(tr, "link_basis", basis);
                cJSON_AddStringToObject(tr, "confidence", norm_confidence(jstr(it, "confidence")));
                {
                    cJSON* ga = cJSON_CreateArray();
                    cJSON* mg = obj_get(it, "gaps");
                    int gn = (mg && cJSON_IsArray(mg)) ? cJSON_GetArraySize(mg) : 0;
                    int gi, ga_n = 0;
                    for (gi = 0; gi < gn && ga_n < CC_MAX_GAPS; gi++) {
                        cJSON* g = cJSON_GetArrayItem(mg, gi);
                        char gb[260];
                        if (cJSON_IsString(g) && g->valuestring) {
                            if (trim_copy(gb, sizeof(gb), g->valuestring, 200)) {
                                cJSON_AddItemToArray(ga, cJSON_CreateString(gb));
                                ga_n++;
                            }
                        }
                    }
                    cJSON_AddItemToObject(tr, "gaps", ga);
                }
                cJSON_AddItemToArray(jtracks, tr);
            }
        }
    }

    /* ---------- 模型 links（校验候选对） ---------- */
    {
        cJSON* ml = obj_get(model, "links");
        int ln = (ml && cJSON_IsArray(ml)) ? cJSON_GetArraySize(ml) : 0;
        for (li = 0; li < ln && nm < CC_MAX_MLINK; li++) {
            cJSON* it = cJSON_GetArrayItem(ml, li);
            char from[96], to[96], key[200], st[16];
            int fi, tj, dup = 0, q;
            CcMLink* m;
            double v;
            if (!cJSON_IsObject(it)) continue;
            if (!trim_copy(from, sizeof(from), jstr(it, "from"), 80)) continue;
            if (!trim_copy(to, sizeof(to), jstr(it, "to"), 80)) continue;
            fi = find_obs(obs, nobs, from);
            tj = find_obs(obs, nobs, to);
            if (fi < 0 || tj < 0 || fi == tj) continue;
            pair_key(obs[fi].ref, obs[tj].ref, key, sizeof(key));
            for (q = 0; q < nm; q++) {
                if (strcmp(mls[q].key, key) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            m = &mls[nm];
            memset(m, 0, sizeof(*m));
            snprintf(m->from, sizeof(m->from), "%s", obs[fi].ref);
            snprintf(m->to, sizeof(m->to), "%s", obs[tj].ref);
            snprintf(m->key, sizeof(m->key), "%s", key);
            norm_status(jstr(it, "status"), st, sizeof(st));
            snprintf(m->status, sizeof(m->status), "%s", st);
            trim_copy(m->explanation, sizeof(m->explanation), jstr(it, "explanation"), 380);
            if (jnum(it, "time_gap_s", &v)) { m->has_gap = 1; m->gap = v; }
            if (jnum(it, "distance_m", &v)) { m->has_dist = 1; m->dist = v; }
            if (jnum(it, "required_mps", &v)) { m->has_req = 1; m->req = v; }
            m->idx_from = fi;
            m->idx_to = tj;
            nm++;
            cite_note(fi, cite_used, cite_order, &cite_n);
            cite_note(tj, cite_used, cite_order, &cite_n);
        }
    }

    /* ---------- unlinked ---------- */
    {
        cJSON* mu = obj_get(model, "unlinked");
        int un = (mu && cJSON_IsArray(mu)) ? cJSON_GetArraySize(mu) : 0;
        int seen_u[CC_MAX_OBS];
        int ui;
        memset(seen_u, 0, sizeof(seen_u));
        for (ui = 0; ui < un && cJSON_GetArraySize(junl) < CC_MAX_UNLINKED; ui++) {
            cJSON* it = cJSON_GetArrayItem(mu, ui);
            const char* rid = "";
            const char* reason = "";
            char idbuf[96], rb[260];
            int idx;
            if (cJSON_IsObject(it)) {
                rid = jstr(it, "id");
                if (!rid[0]) rid = jstr(it, "ref_id");
                reason = jstr(it, "reason");
            } else if (cJSON_IsString(it) && it->valuestring) {
                rid = it->valuestring;
            } else {
                continue;
            }
            if (!trim_copy(idbuf, sizeof(idbuf), rid, 80)) continue;
            idx = find_obs(obs, nobs, idbuf);
            if (idx < 0) continue;
            if (seen_u[idx]) continue;
            seen_u[idx] = 1;
            rb[0] = '\0';
            trim_copy(rb, sizeof(rb), reason, 180);
            {
                cJSON* uo = cJSON_CreateObject();
                cJSON_AddStringToObject(uo, "id", obs[idx].ref);
                cJSON_AddStringToObject(uo, "reason", rb);
                cJSON_AddItemToArray(junl, uo);
            }
            cite_note(idx, cite_used, cite_order, &cite_n);
        }
    }

    if (summary[0] == '\0' && cJSON_GetArraySize(jtracks) == 0 &&
        cJSON_GetArraySize(junl) == 0 && nm == 0) {
        goto cleanup; /* 模型输出无任何有效内容 */
    }
    if (had_content) *had_content = 1;

    /* ---------- links 合并去重 ---------- */
    {
        int m_used[CC_MAX_MLINK];
        memset(m_used, 0, sizeof(m_used));
        for (i = 0; i < ndet && cJSON_GetArraySize(jlinks) < CC_MAX_OUT_LINKS; i++) {
            int mi = -1, q;
            char key[200];
            cJSON* lo;
            pair_key(det[i].from, det[i].to, key, sizeof(key));
            for (q = 0; q < nm; q++) {
                if (strcmp(mls[q].key, key) == 0) { mi = q; break; }
            }
            lo = cJSON_CreateObject();
            if (!lo) continue;
            cJSON_AddStringToObject(lo, "from", det[i].from);
            cJSON_AddStringToObject(lo, "to", det[i].to);
            cJSON_AddStringToObject(lo, "subject", det[i].subject);
            if (mi >= 0) {
                CcMLink* m = &mls[mi];
                const char* status = m->status[0] ? m->status : det[i].status;
                int has_gap = det[i].has_gap || m->has_gap;
                int has_dist = det[i].has_dist || m->has_dist;
                int has_req = det[i].has_req || m->has_req;
                double gap = det[i].has_gap ? (double)det[i].gap : m->gap;
                double dist = det[i].has_dist ? det[i].dist : m->dist;
                double req = det[i].has_req ? det[i].req : m->req;
                const char* expl = m->explanation[0] ? m->explanation : det[i].explanation;
                m_used[mi] = 1;
                add_link_fields(lo, status, has_gap, gap, has_dist, dist, has_req, req);
                cJSON_AddStringToObject(lo, "explanation", expl);
                cJSON_AddStringToObject(lo, "source", "merged");
                cJSON_AddStringToObject(lo, "rule_status", det[i].status);
                cJSON_AddStringToObject(lo, "transport", det[i].transport);
            } else {
                add_link_fields(lo, det[i].status, det[i].has_gap, (double)det[i].gap,
                                det[i].has_dist, det[i].dist, det[i].has_req, det[i].req);
                cJSON_AddStringToObject(lo, "explanation", det[i].explanation);
                cJSON_AddStringToObject(lo, "source", "rule");
                cJSON_AddStringToObject(lo, "rule_status", det[i].status);
                cJSON_AddStringToObject(lo, "transport", det[i].transport);
            }
            cJSON_AddItemToArray(jlinks, lo);
        }
        for (i = 0; i < nm && cJSON_GetArraySize(jlinks) < CC_MAX_OUT_LINKS; i++) {
            CcLink cl;
            CcMLink* m = &mls[i];
            const char* status;
            int has_gap, has_dist, has_req;
            double gap, dist, req;
            const char* expl;
            cJSON* lo;
            if (m_used[i]) continue;
            eval_pair(&obs[m->idx_from], &obs[m->idx_to], opt, &cl);
            status = m->status[0] ? m->status : cl.status;
            has_gap = cl.has_gap || m->has_gap;
            has_dist = cl.has_dist || m->has_dist;
            has_req = cl.has_req || m->has_req;
            gap = cl.has_gap ? (double)cl.gap : m->gap;
            dist = cl.has_dist ? cl.dist : m->dist;
            req = cl.has_req ? cl.req : m->req;
            expl = m->explanation[0] ? m->explanation : cl.explanation;
            lo = cJSON_CreateObject();
            if (!lo) continue;
            cJSON_AddStringToObject(lo, "from", m->from);
            cJSON_AddStringToObject(lo, "to", m->to);
            cJSON_AddStringToObject(lo, "subject", cl.subject);
            add_link_fields(lo, status, has_gap, gap, has_dist, dist, has_req, req);
            cJSON_AddStringToObject(lo, "explanation", expl);
            cJSON_AddStringToObject(lo, "source", "llm");
            cJSON_AddStringToObject(lo, "rule_status", cl.status);
            cJSON_AddStringToObject(lo, "transport", cl.transport);
            cJSON_AddItemToArray(jlinks, lo);
        }
    }

    /* ---------- citations（真实候选回填） ---------- */
    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        cJSON* c;
        if (idx < 0 || idx >= nobs) continue;
        c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddStringToObject(c, "ref_id", obs[idx].ref);
        cJSON_AddStringToObject(c, "type", obs[idx].type);
        cJSON_AddStringToObject(c, "title", obs[idx].title);
        cJSON_AddStringToObject(c, "snippet", obs[idx].snippet);
        cJSON_AddItemToArray(jcits, c);
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "crosscam_link");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddNumberToObject(out, "observation_count", nobs);
    cJSON_AddNumberToObject(out, "subject_count", subject_count);
    cJSON_AddItemToObject(out, "tracks", jtracks); jtracks = NULL;
    cJSON_AddItemToObject(out, "links", jlinks); jlinks = NULL;
    cJSON_AddItemToObject(out, "unlinked", junl); junl = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "citations", jcits); jcits = NULL;
    cJSON_AddBoolToObject(out, "ai_enhanced", 1);
    cJSON_AddStringToObject(out, "ai_error", "");
    cJSON_AddNumberToObject(out, "candidate_count", nobs);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    result = cJSON_PrintUnformatted(out);

cleanup:
    if (mls) free(mls);
    if (jtracks) cJSON_Delete(jtracks);
    if (jlinks) cJSON_Delete(jlinks);
    if (junl) cJSON_Delete(junl);
    if (jcits) cJSON_Delete(jcits);
    if (out) cJSON_Delete(out);
    if (had_content && !*had_content && result) { free(result); result = NULL; }
    return result;
}

/* ================= 主入口 ================= */
char* XzCrosscamLink(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jobs = NULL;
    char case_in[136] = "";
    char real_case[136] = "";
    CcObs* obs = NULL;
    int nobs = 0;
    CcOpt opt;
    CcLink* det = NULL;
    int ndet = 0;
    int groups = 0;
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    char merr[512];
    char msg[1024];
    int have_result = 0;

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空，无法解析 JSON。", err, err_cap);

    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象。", err, err_cap);
    }
    if (obj_get(root, "case_id")) {
        cJSON* jc = obj_get(root, "case_id");
        if (!cJSON_IsString(jc) || !jc->valuestring) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "case_id 必须是字符串。", err, err_cap);
        }
        trim_copy(case_in, sizeof(case_in), jc->valuestring, 128);
    }
    jobs = obj_get(root, "observations");
    if (jobs && !cJSON_IsNull(jobs) && !cJSON_IsArray(jobs)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "observations 必须是数组。", err, err_cap);
    }
    parse_options(root, &opt);

    obs = (CcObs*)calloc(CC_MAX_OBS, sizeof(CcObs));
    det = (CcLink*)calloc(CC_MAX_DET, sizeof(CcLink));
    if (!obs || !det) {
        free(obs); free(det); cJSON_Delete(root);
        return err_json("BAD_REQUEST", "内存分配失败。", err, err_cap);
    }

    /* 1) 手动观察 */
    if (jobs && cJSON_IsArray(jobs)) load_manual(jobs, obs, &nobs);

    /* 2) 只读 DB 候选（case_id 提供时） */
    if (case_in[0]) {
        int use_win = 0;
        long long tmin = 0, tmax = 0;
        int has_any_t = 0;
        int i;
        int rc_case, rc_load = 0;
        if (!g_db) {
            free(obs); free(det); cJSON_Delete(root);
            return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件监控/事件候选。", err, err_cap);
        }
        for (i = 0; i < nobs; i++) {
            if (!obs[i].has_t) continue;
            if (!has_any_t) { tmin = obs[i].t; tmax = obs[i].t; has_any_t = 1; }
            else {
                if (obs[i].t < tmin) tmin = obs[i].t;
                if (obs[i].t > tmax) tmax = obs[i].t;
            }
        }
        if (has_any_t && opt.window_min > 0) use_win = 1;
        {
            long long w = (long long)opt.window_min * 60LL;
            long long lo = tmin - w, hi = tmax + w;
            DbLock();
            rc_case = resolve_case_locked(case_in, real_case, (int)sizeof(real_case));
            if (rc_case == 1) {
                rc_load += load_case_events_locked(real_case, &opt, use_win, lo, hi, obs, &nobs);
                rc_load += load_surveil_events_locked(real_case, use_win, lo, hi, obs, &nobs);
                rc_load += load_clues_locked(real_case, use_win, lo, hi, obs, &nobs);
            }
            DbUnlock();
        }
        if (rc_case < 0) {
            free(obs); free(det); cJSON_Delete(root);
            return err_json("DB_ERROR", "读取案件表失败：数据库查询异常。", err, err_cap);
        }
        if (rc_case == 0) {
            free(obs); free(det); cJSON_Delete(root);
            snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
            return err_json("CASE_NOT_FOUND", msg, err, err_cap);
        }
        (void)rc_load;
    }

    if (nobs == 0) {
        free(obs); free(det); cJSON_Delete(root);
        return err_json("NO_INPUT", "没有可用于跨镜串联的候选观察：请在 observations 中提供监控观察，或提供含监控/事件/线索数据的 case_id。", err, err_cap);
    }

    /* 3) 确定性预处理：分组 + 相邻可达性 */
    groups = build_det_links(obs, nobs, &opt, det, CC_MAX_DET, &ndet);

    /* 4) 大模型检查与调用（失败透明，不降级假装） */
    if (!AiHasDeepSeek()) {
        free(obs); free(det); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", "大模型未配置：未配置 DeepSeek API Key，请在设置中配置大模型/DeepSeek 后重试。", err, err_cap);
    }
    model_out = (char*)malloc(CC_MODEL_OUT_CAP);
    if (!model_out) {
        free(obs); free(det); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足，无法调用大模型。", err, err_cap);
    }
    {
        int attempt;
        const char* llm_case = real_case[0] ? real_case : (case_in[0] ? case_in : "manual");
        char last_snip[220] = "";
        for (attempt = 0; attempt < 2 && !have_result; attempt++) {
            int compact = attempt ? 1 : 0;
            int max_tokens = compact ? 8192 : 4096;
            int rc;
            char* cleaned;
            cJSON* parsed;
            int had = 0;
            user_prompt = build_user_prompt(real_case[0] ? real_case : case_in, obs, nobs, det, ndet, &opt, compact);
            if (!user_prompt) {
                free(model_out); free(obs); free(det); cJSON_Delete(root);
                return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）。", err, err_cap);
            }
            model_out[0] = '\0';
            merr[0] = '\0';
            rc = AiJsonSimpleRoleMax("chat", llm_case, SYS_PROMPT, user_prompt, max_tokens,
                                     model_out, CC_MODEL_OUT_CAP, merr, (int)sizeof(merr));
            free(user_prompt);
            user_prompt = NULL;
            if (!rc) {
                int no_cfg = (!AiHasDeepSeek() || strstr(merr, "未配置")) ? 1 : 0;
                free(model_out); free(obs); free(det); cJSON_Delete(root);
                if (no_cfg)
                    return err_json("LLM_UNAVAILABLE", "大模型未配置：请在设置中配置大模型/DeepSeek 后重试。", err, err_cap);
                snprintf(msg, sizeof(msg), "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未知错误");
                return err_json("LLM_ERROR", msg, err, err_cap);
            }
            cleaned = strip_code_fence(model_out);
            if (cleaned[0]) {
                parsed = parse_model_json(cleaned);
                if (parsed) {
                    result = build_response(real_case[0] ? real_case : case_in, obs, nobs, groups,
                                            det, ndet, &opt, parsed, &had);
                    cJSON_Delete(parsed);
                    if (result) { have_result = 1; break; }
                }
            }
            clip_utf8(last_snip, sizeof(last_snip), cleaned[0] ? cleaned : model_out, 180);
        }
        if (!have_result) {
            free(model_out); free(obs); free(det); cJSON_Delete(root);
            snprintf(msg, sizeof(msg),
                     "大模型返回内容不是合法跨镜串联 JSON 或过滤后无有效内容（已以 max_tokens=8192 压缩候选重试 1 次仍失败）；返回摘要：%s",
                     last_snip[0] ? last_snip : "（空）");
            return err_json("LLM_INVALID_JSON", msg, err, err_cap);
        }
    }

    free(model_out);
    free(obs);
    free(det);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "跨镜轨迹拼接结果序列化失败（内存不足）。", err, err_cap);
    return result;
}
