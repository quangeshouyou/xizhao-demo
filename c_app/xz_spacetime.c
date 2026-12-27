/* xz_spacetime.c - 犀照「时空轨迹可达性推理引擎」
 * 纯算法（仅 cJSON）：位置解析（pos / 场景对象·房间·锚点）-> 时间解析（自实现 civil->days）
 * -> 同主体相邻事件对速度约束判定（欧氏距离 / 时间差 / 所需速度）-> 多主体同现检测。
 * 建议 HTTP：POST /spacetime/check -> XzSpacetimeCheck（详见 xz_spacetime.h）。
 * 不读数据库、不写文件、不访问网络；不编造任何数据。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <math.h>
#include <limits.h>
#include "cJSON.h"
#include "xz_spacetime.h"

#define SP_MAX_EVENTS       512
#define SP_MAX_PLACES       256
#define SP_MAX_CLAR         64
#define SP_MAX_COINC        12
#define SP_MAX_GROUP_EVENTS 64
#define SP_MAX_LIST_JOIN    6

/* ================= 基础结构 ================= */
typedef struct {
    char id[64];
    char name[96];
    char nid[64];     /* 归一化 id（去空白+小写 ASCII） */
    char nname[96];   /* 归一化 name */
    int kind;         /* 0=object 1=room 2=anchor */
    int valid;        /* 坐标是否可用 */
    int needs_dims;   /* 锚点缺少/无效 dims */
    double cx, cy, cz;
} SpPlace;

typedef struct {
    char id[32];
    char subject[96];
    char time_raw[64];
    char place_raw[128];
    char place_label[128];  /* 输出用地点描述 */
    char source[64];
    char object_id[64];     /* 匹配到的场景对象/房间 id（锚点与 pos 为空） */
    long long t;
    int has_t;
    long long t_end;
    int has_end;
    double x, y, z;
    int has_pos;
} SpEvent;

typedef struct {
    double walk, jog, run, drive;
    double radius, window;
} SpOpt;

typedef struct {
    char key[176];
    char place[128];
    char object_id[64];
    char events[SP_MAX_GROUP_EVENTS][32];
    int n_events;
    char subjects[SP_MAX_GROUP_EVENTS][96];
    int n_subjects;
    double max_dt;
    double min_dist;
    int has_min_dist;
    int same_obj;
    int by_overlap;
    int has_any_end;
    int has_span;
    long long max_start;
    long long min_end;
} SpCoinc;

typedef struct {
    char items[SP_MAX_CLAR][400];
    int n;
} SpClar;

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
    cJSON_AddStringToObject(r, "tool", "spacetime_check");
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
    char tmp[1024];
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

static void clar_add(SpClar* c, const char* fmt, ...) {
    va_list ap;
    if (!c || c->n >= SP_MAX_CLAR) return;
    va_start(ap, fmt);
    vsnprintf(c->items[c->n], sizeof(c->items[c->n]), fmt, ap);
    va_end(ap);
    c->items[c->n][sizeof(c->items[c->n]) - 1] = '\0';
    c->n++;
}

static double round3(double v) {
    if (v != v || v > 1e300 || v < -1e300) return 0.0;
    return floor(v * 1000.0 + 0.5) / 1000.0;
}

static int ascii_lower(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A' + 'a';
    return c;
}

/* 归一化：去 ASCII 空白（空格/制表/换行）+ 小写 ASCII；返回字节数（超容量截断） */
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

/* 忽略 ASCII 大小写的子串查找（needle 非空） */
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

/* ================= 时间解析（自实现 civil->days，不依赖 timegm/localtime） ================= */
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

/* 解析 hh:mm[:ss]；严格到字符串末尾（允许尾随空白与 'Z'） */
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

/* 支持 "YYYY-MM-DD HH:MM:SS"、"YYYY-MM-DDTHH:MM:SS"、"YYYY/MM/DD HH:MM:SS"、
 * "HH:MM:SS"（同一天，自 00:00 起，day=0）；秒可省略按 0；忽略末尾 Z。失败返回 0。 */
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
            if (cy != y || cm != mo || cd != d) return 0; /* 非法日期（如 2 月 30 日） */
            days = dd;
        }
        if (*q == 'T' || *q == 't') {
            q++;
        } else if (*q == ' ' || *q == '\t') {
            while (*q == ' ' || *q == '\t') q++;
        } else if (*q == '\0') {
            *out = days * 86400LL; /* 仅日期按 00:00:00 */
            return 1;
        } else {
            return 0;
        }
        if (!parse_hms(q, &hh, &mm, &ss)) return 0;
    } else {
        if (!parse_hms(p, &hh, &mm, &ss)) return 0;
        days = 0; /* 同一天，自 00:00 起 */
    }
    *out = days * 86400LL + (long long)hh * 3600LL + (long long)mm * 60LL + ss;
    return 1;
}

/* ================= 场景与位置解析 ================= */
static void place_finalize(SpPlace* p) {
    norm_key(p->id, p->nid, sizeof(p->nid));
    norm_key(p->name, p->nname, sizeof(p->nname));
}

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

static void add_places_from_array(cJSON* arr, int kind, SpPlace* pl, int* np, int max) {
    int i, n;
    if (!arr || !cJSON_IsArray(arr)) return;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n && *np < max; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        SpPlace p;
        double ax, ay, az, bx, by, bz;
        if (!cJSON_IsObject(it)) continue;
        memset(&p, 0, sizeof(p));
        trim_copy(p.id, sizeof(p.id), jstr(it, "id"), 40);
        trim_copy(p.name, sizeof(p.name), jstr(it, "name"), 72);
        if (!p.id[0] && !p.name[0]) continue;
        if (!p.name[0]) snprintf(p.name, sizeof(p.name), "%s", p.id);
        if (!p.id[0]) snprintf(p.id, sizeof(p.id), "%s", p.name);
        p.kind = kind;
        p.valid = 0;
        if (read_vec3(obj_get(it, "min"), &ax, &ay, &az) &&
            read_vec3(obj_get(it, "max"), &bx, &by, &bz)) {
            /* AABB 中心 */
            p.cx = (ax + bx) * 0.5;
            p.cy = (ay + by) * 0.5;
            p.cz = (az + bz) * 0.5;
            p.valid = 1;
        } else if (jnum(it, "x", &ax) && jnum(it, "y", &ay) && jnum(it, "z", &az)) {
            p.cx = ax; p.cy = ay; p.cz = az;
            p.valid = 1;
        } else if (read_vec3(obj_get(it, "center"), &ax, &ay, &az)) {
            p.cx = ax; p.cy = ay; p.cz = az;
            p.valid = 1;
        }
        place_finalize(&p);
        pl[(*np)++] = p;
    }
}

/* 生成候选地点文本：原文本 + 简单别名替换（门口->门/入口、入口->门、窗边/窗户->窗） */
static int add_cand_unique(char (*cand)[200], int n, int maxc, const char* s) {
    int i;
    if (!s || !s[0] || n >= maxc) return n;
    for (i = 0; i < n; i++) if (strcmp(cand[i], s) == 0) return n;
    snprintf(cand[n], 200, "%s", s);
    return n + 1;
}

static const char* replace_all_ci(const char* base, const char* from, const char* to, char* dst, size_t cap) {
    size_t fl = strlen(from);
    size_t j = 0;
    int changed = 0;
    const char* p = base;
    if (!fl) return NULL;
    dst[0] = '\0';
    while (*p) {
        if (ci_strstr(p, from) == p) {
            size_t tl = strlen(to);
            if (j + tl + 1 >= cap) break;
            memcpy(dst + j, to, tl);
            j += tl;
            p += fl;
            changed = 1;
        } else {
            if (j + 2 >= cap) break;
            dst[j++] = *p++;
        }
    }
    dst[j] = '\0';
    return changed ? dst : NULL;
}

static int build_candidates(const char* raw, char (*cand)[200], int maxc) {
    static const char* const PAIRS[7][2] = {
        { "门口", "门" },
        { "门口", "入口" },
        { "入口", "门" },
        { "窗边", "窗" },
        { "窗边", "窗户" },
        { "窗户", "窗" },
        { "窗", "窗边" }
    };
    char base[160];
    int n = 0;
    int i;
    if (norm_key(raw, base, sizeof(base)) == 0) return 0;
    n = add_cand_unique(cand, n, maxc, base);
    for (i = 0; i < 7; i++) {
        char rep[200];
        const char* r = replace_all_ci(base, PAIRS[i][0], PAIRS[i][1], rep, sizeof(rep));
        if (r) n = add_cand_unique(cand, n, maxc, r);
    }
    return n;
}

/* 地点文本匹配场景对象/房间/锚点；返回最佳下标或 -1 */
static int match_place(const SpPlace* pl, int np, const char* raw, int* out_score) {
    char cand[12][200];
    int nc = build_candidates(raw, cand, 12);
    int ci, i;
    int best = -1;
    int best_score = 0;
    for (ci = 0; ci < nc; ci++) {
        const char* c = cand[ci];
        if (!c[0]) continue;
        for (i = 0; i < np; i++) {
            int sc = 0;
            if (!pl[i].valid && !pl[i].needs_dims) continue;
            if (pl[i].nid[0] && strcmp(pl[i].nid, c) == 0) sc = 400;
            else if (pl[i].nname[0] && strcmp(pl[i].nname, c) == 0) sc = 350;
            else if (pl[i].nname[0]) {
                if (ci_strstr(pl[i].nname, c) || ci_strstr(c, pl[i].nname)) {
                    size_t ln = strlen(pl[i].nname);
                    sc = 100 + (int)(ln > 140 ? 140 : ln);
                }
            }
            if (sc > best_score) {
                best_score = sc;
                best = i;
            }
        }
    }
    if (out_score) *out_score = best_score;
    return best;
}

/* 事件 pos 解析：支持 [x,y,z]、{"x":..,"y":..,"z":..}、"x,y,z" 字符串 */
static int parse_pos(cJSON* ev, double* x, double* y, double* z, int* bad) {
    cJSON* p = obj_get(ev, "pos");
    if (bad) *bad = 0;
    if (!p || cJSON_IsNull(p)) return 0;
    if (read_vec3(p, x, y, z)) return 1;
    if (cJSON_IsObject(p)) {
        if (jnum(p, "x", x) && jnum(p, "y", y) && jnum(p, "z", z)) return 1;
    }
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
    if (bad) *bad = 1;
    return 0;
}

/* 解析 options（非法值回退默认并记录 clarification） */
static void parse_options(cJSON* root, SpOpt* opt, SpClar* clar) {
    cJSON* o = obj_get(root, "options");
    struct { const char* key; double* dst; double def; int allow_zero; } tbl[6];
    int i;
    opt->walk = 1.5; opt->jog = 3.0; opt->run = 5.0; opt->drive = 12.0;
    opt->radius = 1.5; opt->window = 60.0;
    tbl[0].key = "walk_mps"; tbl[0].dst = &opt->walk; tbl[0].def = 1.5; tbl[0].allow_zero = 0;
    tbl[1].key = "jog_mps"; tbl[1].dst = &opt->jog; tbl[1].def = 3.0; tbl[1].allow_zero = 0;
    tbl[2].key = "run_mps"; tbl[2].dst = &opt->run; tbl[2].def = 5.0; tbl[2].allow_zero = 0;
    tbl[3].key = "drive_mps"; tbl[3].dst = &opt->drive; tbl[3].def = 12.0; tbl[3].allow_zero = 0;
    tbl[4].key = "same_place_radius"; tbl[4].dst = &opt->radius; tbl[4].def = 1.5; tbl[4].allow_zero = 1;
    tbl[5].key = "coincide_window_s"; tbl[5].dst = &opt->window; tbl[5].def = 60.0; tbl[5].allow_zero = 1;
    if (!o || !cJSON_IsObject(o)) return;
    for (i = 0; i < 6; i++) {
        cJSON* v = obj_get(o, tbl[i].key);
        if (!v || cJSON_IsNull(v)) continue;
        if (cJSON_IsNumber(v)) {
            double d = v->valuedouble;
            int ok = (d == d && d < 1e300 && d > -1e300);
            if (ok) {
                if (tbl[i].allow_zero) ok = (d >= 0.0);
                else ok = (d > 0.0);
            }
            if (ok) { *tbl[i].dst = d; continue; }
        }
        clar_add(clar, "选项 %s 非法，已使用默认值 %.3f。", tbl[i].key, tbl[i].def);
    }
}

/* 列表文本拼接（最多前 SP_MAX_LIST_JOIN 项，超出加“等”） */
static void join_str_list(char* dst, size_t cap, char (*arr)[96], int n, const char* sep) {
    int i;
    size_t used = 0;
    size_t sl = strlen(sep);
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    for (i = 0; i < n && i < SP_MAX_LIST_JOIN; i++) {
        size_t l = strlen(arr[i]);
        if (used + l + sl + 8 >= cap) break;
        if (i > 0) { memcpy(dst + used, sep, sl); used += sl; }
        memcpy(dst + used, arr[i], l);
        used += l;
        dst[used] = '\0';
    }
    if (n > SP_MAX_LIST_JOIN && used + 8 < cap) strncat(dst, "等", cap - strlen(dst) - 1);
}

static void join_id_list(char* dst, size_t cap, char (*arr)[32], int n, const char* sep) {
    int i;
    size_t used = 0;
    size_t sl = strlen(sep);
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    for (i = 0; i < n && i < SP_MAX_LIST_JOIN; i++) {
        size_t l = strlen(arr[i]);
        if (used + l + sl + 8 >= cap) break;
        if (i > 0) { memcpy(dst + used, sep, sl); used += sl; }
        memcpy(dst + used, arr[i], l);
        used += l;
        dst[used] = '\0';
    }
    if (n > SP_MAX_LIST_JOIN && used + 8 < cap) strncat(dst, "等", cap - strlen(dst) - 1);
}

static void add_sug(cJSON* arr, const char* s) {
    cJSON_AddItemToArray(arr, cJSON_CreateString(s));
}

/* ================= 主入口 ================= */
char* XzSpacetimeCheck(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* evarr = NULL;
    SpPlace* places = NULL;
    SpEvent* evs = NULL;
    SpOpt opt;
    SpClar clar;
    cJSON* out = NULL;
    cJSON* jpairs = NULL;
    cJSON* jcoinc = NULL;
    cJSON* jsummary = NULL;
    cJSON* jsug = NULL;
    cJSON* jclar = NULL;
    int np = 0;
    int ne = 0;
    int i, j;
    int n_pairs = 0, c_feasible = 0, c_tight = 0, c_impossible = 0, c_unknown = 0;
    SpCoinc* groups = NULL;
    int ng = 0;
    int coinc_overflow = 0;
    int done[SP_MAX_EVENTS];

    if (err && err_cap > 0) err[0] = '\0';
    if (!req_json || !req_json[0]) return err_json("BAD_REQUEST", "请求体为空，无法解析 JSON。", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root) return err_json("BAD_REQUEST", "请求体不是合法 JSON。", err, err_cap);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体根节点必须是 JSON 对象。", err, err_cap);
    }
    evarr = obj_get(root, "events");
    if (!evarr || cJSON_IsNull(evarr)) {
        cJSON_Delete(root);
        return err_json("NO_INPUT", "events 为空或缺失，请提供至少一个事件。", err, err_cap);
    }
    if (!cJSON_IsArray(evarr)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "events 必须是数组。", err, err_cap);
    }
    if (cJSON_GetArraySize(evarr) <= 0) {
        cJSON_Delete(root);
        return err_json("NO_INPUT", "events 为空数组，请提供至少一个事件。", err, err_cap);
    }

    memset(&clar, 0, sizeof(clar));
    places = (SpPlace*)calloc(SP_MAX_PLACES, sizeof(SpPlace));
    evs = (SpEvent*)calloc(SP_MAX_EVENTS, sizeof(SpEvent));
    groups = (SpCoinc*)calloc(SP_MAX_COINC, sizeof(SpCoinc));
    if (!places || !evs || !groups) {
        free(places); free(evs); free(groups);
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "内存分配失败。", err, err_cap);
    }
    parse_options(root, &opt, &clar);

    /* ---------- 场景解析 ---------- */
    {
        cJSON* scene = obj_get(root, "scene");
        double dx = 0, dy = 0, dz = 0;
        int has_dims = 0;
        if (scene && cJSON_IsObject(scene)) {
            if (jnum(obj_get(scene, "dims"), "x", &dx) &&
                jnum(obj_get(scene, "dims"), "y", &dy) &&
                jnum(obj_get(scene, "dims"), "z", &dz) &&
                dx > 0 && dy > 0 && dz > 0) {
                has_dims = 1;
            }
            add_places_from_array(obj_get(scene, "objects"), 0, places, &np, SP_MAX_PLACES);
            add_places_from_array(obj_get(scene, "rooms"), 1, places, &np, SP_MAX_PLACES);
            /* 锚点：归一化坐标 × dims（小 AABB 中心即该点） */
            {
                cJSON* anchors = obj_get(scene, "anchors");
                int an = (anchors && cJSON_IsArray(anchors)) ? cJSON_GetArraySize(anchors) : 0;
                int k;
                for (k = 0; k < an && np < SP_MAX_PLACES; k++) {
                    cJSON* it = cJSON_GetArrayItem(anchors, k);
                    SpPlace p;
                    double nx, ny, nz;
                    if (!cJSON_IsObject(it)) continue;
                    memset(&p, 0, sizeof(p));
                    trim_copy(p.id, sizeof(p.id), jstr(it, "id"), 40);
                    trim_copy(p.name, sizeof(p.name), jstr(it, "label"), 72);
                    if (!p.name[0]) trim_copy(p.name, sizeof(p.name), jstr(it, "name"), 72);
                    if (!p.id[0] && !p.name[0]) continue;
                    if (!p.name[0]) snprintf(p.name, sizeof(p.name), "%s", p.id);
                    if (!p.id[0]) snprintf(p.id, sizeof(p.id), "%s", p.name);
                    p.kind = 2;
                    if (jnum(it, "x", &nx) && jnum(it, "y", &ny) && jnum(it, "z", &nz)) {
                        if (has_dims) {
                            p.cx = nx * dx;
                            p.cy = ny * dy;
                            p.cz = nz * dz;
                            p.valid = 1;
                        } else {
                            p.needs_dims = 1;
                        }
                    }
                    place_finalize(&p);
                    places[np++] = p;
                }
            }
        }
    }

    /* ---------- 事件解析 ---------- */
    {
        int n = cJSON_GetArraySize(evarr);
        int idx;
        for (idx = 0; idx < n; idx++) {
            cJSON* it = cJSON_GetArrayItem(evarr, idx);
            SpEvent* e;
            int bad_pos = 0;
            const char* s;
            if (ne >= SP_MAX_EVENTS) {
                clar_add(&clar, "事件数量超过上限 %d，仅处理前 %d 条。", SP_MAX_EVENTS, SP_MAX_EVENTS);
                break;
            }
            if (!cJSON_IsObject(it)) {
                clar_add(&clar, "events 第 %d 项不是对象，已跳过。", idx + 1);
                continue;
            }
            e = &evs[ne];
            memset(e, 0, sizeof(*e));
            trim_copy(e->id, sizeof(e->id), jstr(it, "id"), 24);
            if (!e->id[0]) snprintf(e->id, sizeof(e->id), "e%d", ne + 1);
            trim_copy(e->subject, sizeof(e->subject), jstr(it, "subject"), 72);
            trim_copy(e->source, sizeof(e->source), jstr(it, "source"), 48);
            trim_copy(e->time_raw, sizeof(e->time_raw), jstr(it, "time"), 48);
            e->has_t = parse_time_epoch(e->time_raw, &e->t);
            s = jstr(it, "end");
            if (s && s[0]) {
                long long te = 0;
                if (parse_time_epoch(s, &te) && e->has_t && te >= e->t) {
                    e->t_end = te;
                    e->has_end = 1;
                } else {
                    char rawend[64];
                    trim_copy(rawend, sizeof(rawend), s, 40);
                    clar_add(&clar, "事件 %s 的结束时间「%s」无法解析或早于开始时间，已忽略区间。", e->id, rawend);
                }
            }
            trim_copy(e->place_raw, sizeof(e->place_raw), jstr(it, "place"), 96);
            if (parse_pos(it, &e->x, &e->y, &e->z, &bad_pos)) {
                e->has_pos = 1;
                e->object_id[0] = '\0';
                if (e->place_raw[0]) snprintf(e->place_label, sizeof(e->place_label), "%s", e->place_raw);
                else snprintf(e->place_label, sizeof(e->place_label), "坐标(%.3f,%.3f,%.3f)", e->x, e->y, e->z);
            } else {
                if (bad_pos) clar_add(&clar, "事件 %s 的 pos 格式无效（需 3 个数值），已尝试按 place 解析。", e->id);
                if (e->place_raw[0]) {
                    int pi = match_place(places, np, e->place_raw, NULL);
                    snprintf(e->place_label, sizeof(e->place_label), "%s", e->place_raw);
                    if (pi >= 0) {
                        if (places[pi].valid) {
                            e->x = places[pi].cx;
                            e->y = places[pi].cy;
                            e->z = places[pi].cz;
                            e->has_pos = 1;
                            if (places[pi].kind != 2) snprintf(e->object_id, sizeof(e->object_id), "%s", places[pi].id);
                        } else if (places[pi].needs_dims) {
                            clar_add(&clar, "事件 %s 的锚点「%s」需要场景 dims 才能归一化，位置未知。", e->id, e->place_raw);
                        } else {
                            clar_add(&clar, "事件 %s 匹配到的场景对象「%s」缺少有效坐标（min/max），位置未知。", e->id, e->place_raw);
                        }
                    } else {
                        clar_add(&clar, "事件 %s 地点「%s」未在场景对象/房间/锚点中找到匹配，位置未知。", e->id, e->place_raw);
                    }
                } else {
                    e->place_label[0] = '\0';
                    clar_add(&clar, "事件 %s 缺少位置信息（pos 与 place 均为空），位置未知。", e->id);
                }
            }
            if (!e->has_t) clar_add(&clar, "事件 %s 时间「%s」缺失或无法解析，时间未知。", e->id, e->time_raw);
            ne++;
        }
    }
    if (ne == 0) {
        free(places); free(evs); free(groups);
        cJSON_Delete(root);
        return err_json("NO_INPUT", "events 中没有有效的事件对象。", err, err_cap);
    }

    out = cJSON_CreateObject();
    jpairs = cJSON_CreateArray();
    jcoinc = cJSON_CreateArray();
    jsug = cJSON_CreateArray();
    jclar = cJSON_CreateArray();
    if (!out || !jpairs || !jcoinc || !jsug || !jclar) {
        /* 此时各对象尚未互相挂接，逐个释放避免部分为 NULL 时其他对象泄漏 */
        if (out) cJSON_Delete(out);
        if (jpairs) cJSON_Delete(jpairs);
        if (jcoinc) cJSON_Delete(jcoinc);
        if (jsug) cJSON_Delete(jsug);
        if (jclar) cJSON_Delete(jclar);
        free(places); free(evs); free(groups);
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "内存分配失败。", err, err_cap);
    }

    /* ---------- 同一主体相邻事件对判定 ---------- */
    memset(done, 0, sizeof(done));
    for (i = 0; i < ne; i++) {
        int idxs[SP_MAX_EVENTS];
        int m = 0;
        int k;
        if (done[i]) continue;
        done[i] = 1;
        if (!evs[i].subject[0]) {
            clar_add(&clar, "事件 %s 缺少主体，未参与同一主体速度可达性核验。", evs[i].id);
            continue;
        }
        idxs[m++] = i;
        for (j = i + 1; j < ne; j++) {
            if (!done[j] && evs[j].subject[0] && strcmp(evs[j].subject, evs[i].subject) == 0) {
                idxs[m++] = j;
                done[j] = 1;
            }
        }
        /* 插入排序：已知时间按升序在前，未知时间按原输入顺序排在后面 */
        for (k = 1; k < m; k++) {
            int cur = idxs[k];
            int q = k - 1;
            while (q >= 0) {
                int a = idxs[q];
                int b = cur;
                int before;
                if (evs[a].has_t != evs[b].has_t) before = evs[a].has_t ? 1 : 0;
                else if (evs[a].has_t && evs[b].has_t) {
                    if (evs[a].t < evs[b].t) before = 1;
                    else if (evs[a].t == evs[b].t) before = (a < b) ? 1 : 0;
                    else before = 0;
                } else {
                    before = (a < b) ? 1 : 0;
                }
                if (before) break;
                idxs[q + 1] = idxs[q];
                q--;
            }
            idxs[q + 1] = cur;
        }
        /* 相邻对评估 */
        for (k = 0; k + 1 < m; k++) {
            SpEvent* a = &evs[idxs[k]];
            SpEvent* b = &evs[idxs[k + 1]];
            cJSON* pr = cJSON_CreateObject();
            const char* status = "unknown";
            const char* transport = "无法判断";
            char expl[700];
            int has_gap = (a->has_t && b->has_t);
            int has_dist = (a->has_pos && b->has_pos);
            long long gap = 0;
            double dist = 0.0;
            double req = 0.0;
            int has_req = 0;

            expl[0] = '\0';
            if (has_gap) gap = b->t - a->t;
            if (has_dist) {
                double dx = b->x - a->x, dy = b->y - a->y, dz = b->z - a->z;
                dist = sqrt(dx * dx + dy * dy + dz * dz);
            }
            if (!has_gap || !has_dist) {
                char why[420];
                size_t used = 0;
                why[0] = '\0';
                status = "unknown";
                transport = "无法判断";
                c_unknown++;
                if (!a->has_t) {
                    snprintf(why + used, sizeof(why) - used, "事件 %s 时间缺失或无法解析", a->id);
                    used = strlen(why);
                }
                if (!b->has_t) {
                    snprintf(why + used, sizeof(why) - used, "%s事件 %s 时间缺失或无法解析",
                             used ? "；" : "", b->id);
                    used = strlen(why);
                }
                if (!a->has_pos) {
                    snprintf(why + used, sizeof(why) - used, "%s事件 %s 位置未知（未匹配到场景对象/房间/锚点且无坐标）",
                             used ? "；" : "", a->id);
                    used = strlen(why);
                }
                if (!b->has_pos) {
                    snprintf(why + used, sizeof(why) - used, "%s事件 %s 位置未知（未匹配到场景对象/房间/锚点且无坐标）",
                             used ? "；" : "", b->id);
                }
                snprintf(expl, sizeof(expl), "无法判定：%s，无法完成速度约束核验。", why);
            } else if (gap <= 0 && dist > 0.0) {
                status = "impossible";
                transport = "无";
                c_impossible++;
                snprintf(expl, sizeof(expl),
                         "两事件时间相同（时间差 %lld 秒）但相距 %.3f 米：同一主体不可能同时出现在两地，判定为不可达；建议核查时间记录、地点描述或身份识别。",
                         gap, dist);
            } else {
                long long denom = gap > 1 ? gap : 1;
                req = dist / (double)denom;
                has_req = 1;
                if (req <= opt.walk + 1e-9) {
                    status = "feasible";
                    transport = "步行";
                    c_feasible++;
                    snprintf(expl, sizeof(expl),
                             "两事件相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，不超过步行阈值 %.3f m/s，步行即可到达，物理可达。",
                             dist, gap, req, opt.walk);
                } else if (req <= opt.jog + 1e-9) {
                    status = "tight";
                    transport = "慢跑";
                    c_tight++;
                    snprintf(expl, sizeof(expl),
                             "两事件相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过步行阈值 %.3f m/s 但不超过慢跑阈值 %.3f m/s：需慢跑前往，时间紧张但物理可达，建议核实交通方式。",
                             dist, gap, req, opt.walk, opt.jog);
                } else if (req <= opt.run + 1e-9) {
                    status = "tight";
                    transport = "奔跑";
                    c_tight++;
                    snprintf(expl, sizeof(expl),
                             "两事件相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过慢跑阈值 %.3f m/s 但不超过奔跑阈值 %.3f m/s：需奔跑前往，时间紧张但物理可达，建议核实交通方式与监控。",
                             dist, gap, req, opt.jog, opt.run);
                } else if (req <= opt.drive + 1e-9) {
                    status = "tight";
                    transport = "驾车";
                    c_tight++;
                    snprintf(expl, sizeof(expl),
                             "两事件相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过奔跑阈值 %.3f m/s 但不超过驾车阈值 %.3f m/s：需驾车前往，建议核实交通工具、路线与用时。",
                             dist, gap, req, opt.run, opt.drive);
                } else {
                    status = "impossible";
                    transport = "超出驾车速度";
                    c_impossible++;
                    snprintf(expl, sizeof(expl),
                             "两事件相距 %.3f 米、间隔 %lld 秒，所需最低速度 %.3f m/s，超过驾车阈值 %.3f m/s：物理不可达，建议核查监控/记录时间是否准确、地点描述与身份识别是否有误。",
                             dist, gap, req, opt.drive);
                }
            }
            n_pairs++;
            cJSON_AddStringToObject(pr, "a", a->id);
            cJSON_AddStringToObject(pr, "b", b->id);
            cJSON_AddStringToObject(pr, "subject", a->subject);
            cJSON_AddStringToObject(pr, "t1", a->time_raw);
            cJSON_AddStringToObject(pr, "t2", b->time_raw);
            cJSON_AddStringToObject(pr, "place1", a->place_label);
            cJSON_AddStringToObject(pr, "place2", b->place_label);
            if (has_gap) cJSON_AddNumberToObject(pr, "time_gap_s", round3((double)gap));
            else cJSON_AddNullToObject(pr, "time_gap_s");
            if (has_dist) cJSON_AddNumberToObject(pr, "distance_m", round3(dist));
            else cJSON_AddNullToObject(pr, "distance_m");
            if (has_req) cJSON_AddNumberToObject(pr, "required_mps", round3(req));
            else cJSON_AddNullToObject(pr, "required_mps");
            cJSON_AddStringToObject(pr, "status", status);
            cJSON_AddStringToObject(pr, "transport", transport);
            cJSON_AddStringToObject(pr, "explanation", expl);
            cJSON_AddStringToObject(pr, "a_source", a->source);
            cJSON_AddStringToObject(pr, "b_source", b->source);
            cJSON_AddItemToArray(jpairs, pr);
        }
    }

    /* ---------- 多主体同现检测 ---------- */
    for (i = 0; i < ne; i++) {
        SpEvent* a = &evs[i];
        if (!a->subject[0] || !a->has_pos || !a->has_t) continue;
        for (j = i + 1; j < ne; j++) {
            SpEvent* b = &evs[j];
            double dx, dy, dz, dist;
            int same_obj, place_same, time_close, by_overlap = 0;
            long long ea, eb, os, oe, ov;
            int pair_has_end;
            double dt;
            char key[176];
            char ev_place_key[160];
            int gi = -1, g;
            const char* place_display = NULL;

            if (!b->subject[0] || !b->has_pos || !b->has_t) continue;
            if (strcmp(a->subject, b->subject) == 0) continue; /* 需不同主体 */
            dx = b->x - a->x; dy = b->y - a->y; dz = b->z - a->z;
            dist = sqrt(dx * dx + dy * dy + dz * dz);
            same_obj = (a->object_id[0] && b->object_id[0] && strcmp(a->object_id, b->object_id) == 0);
            place_same = same_obj || (dist <= opt.radius + 1e-9);
            if (!place_same) continue;

            dt = fabs((double)(b->t - a->t));
            time_close = (dt <= opt.window + 1e-9);
            ea = (a->has_end && a->t_end > a->t) ? a->t_end : a->t;
            eb = (b->has_end && b->t_end > b->t) ? b->t_end : b->t;
            pair_has_end = (ea > a->t) || (eb > b->t);
            os = a->t > b->t ? a->t : b->t;
            oe = ea < eb ? ea : eb;
            ov = oe - os;
            if (!time_close) {
                if (pair_has_end && ov >= 0) by_overlap = 1;
                else continue;
            }

            /* 归组键：同一对象 -> O:<objid>；否则 P:<归一化地点> */
            if (same_obj) {
                snprintf(key, sizeof(key), "O:%s", a->object_id);
                for (g = 0; g < np; g++) {
                    if (places[g].id[0] && strcmp(places[g].id, a->object_id) == 0) {
                        place_display = places[g].name;
                        break;
                    }
                }
                if (!place_display) place_display = a->place_label[0] ? a->place_label : b->place_label;
            } else {
                const char* rawp;
                if (a->place_raw[0]) rawp = a->place_raw;
                else if (a->object_id[0] && a->place_label[0]) rawp = a->place_label;
                else if (b->place_raw[0]) rawp = b->place_raw;
                else if (a->place_label[0]) rawp = a->place_label;
                else if (b->place_label[0]) rawp = b->place_label;
                else rawp = "坐标位置";
                norm_key(rawp, ev_place_key, sizeof(ev_place_key));
                if (!ev_place_key[0]) snprintf(ev_place_key, sizeof(ev_place_key), "pos");
                snprintf(key, sizeof(key), "P:%s", ev_place_key);
                place_display = rawp;
            }
            for (g = 0; g < ng; g++) {
                if (strcmp(groups[g].key, key) == 0) { gi = g; break; }
            }
            if (gi < 0) {
                char pbuf[128];
                if (ng >= SP_MAX_COINC) { coinc_overflow = 1; continue; }
                gi = ng++;
                memset(&groups[gi], 0, sizeof(groups[gi]));
                snprintf(groups[gi].key, sizeof(groups[gi].key), "%s", key);
                trim_copy(pbuf, sizeof(pbuf), place_display ? place_display : "", 84);
                snprintf(groups[gi].place, sizeof(groups[gi].place), "%s", pbuf);
                if (same_obj) snprintf(groups[gi].object_id, sizeof(groups[gi].object_id), "%s", a->object_id);
            }
            {
                SpCoinc* gc = &groups[gi];
                SpEvent* adders[2];
                int na = 2, q;
                adders[0] = a;
                adders[1] = b;
                for (q = 0; q < na; q++) {
                    SpEvent* e = adders[q];
                    int seen = 0, r;
                    for (r = 0; r < gc->n_events; r++) {
                        if (strcmp(gc->events[r], e->id) == 0) { seen = 1; break; }
                    }
                    if (!seen && gc->n_events < SP_MAX_GROUP_EVENTS) {
                        snprintf(gc->events[gc->n_events], sizeof(gc->events[gc->n_events]), "%s", e->id);
                        gc->n_events++;
                    }
                    seen = 0;
                    for (r = 0; r < gc->n_subjects; r++) {
                        if (strcmp(gc->subjects[r], e->subject) == 0) { seen = 1; break; }
                    }
                    if (!seen && gc->n_subjects < SP_MAX_GROUP_EVENTS) {
                        snprintf(gc->subjects[gc->n_subjects], sizeof(gc->subjects[gc->n_subjects]), "%s", e->subject);
                        gc->n_subjects++;
                    }
                    {
                        long long s = e->t;
                        long long en = (e->has_end && e->t_end > e->t) ? e->t_end : e->t;
                        if (en > s) gc->has_any_end = 1;
                        if (!gc->has_span) {
                            gc->has_span = 1;
                            gc->max_start = s;
                            gc->min_end = en;
                        } else {
                            if (s > gc->max_start) gc->max_start = s;
                            if (en < gc->min_end) gc->min_end = en;
                        }
                    }
                }
                if (dt > gc->max_dt) gc->max_dt = dt;
                if (!gc->has_min_dist || dist < gc->min_dist) {
                    gc->min_dist = dist;
                    gc->has_min_dist = 1;
                }
                if (same_obj) gc->same_obj = 1;
                if (by_overlap) gc->by_overlap = 1;
            }
        }
    }
    if (coinc_overflow) clar_add(&clar, "多主体同现组超过上限 %d 组，仅输出前 %d 组。", SP_MAX_COINC, SP_MAX_COINC);

    /* ---------- 输出 coincidences ---------- */
    {
        int g;
        for (g = 0; g < ng; g++) {
            SpCoinc* gc = &groups[g];
            cJSON* cj = cJSON_CreateObject();
            char subs[520], evs_txt[300], expl[1000], tbuf[300], posbuf[160];
            double ovs = 0.0;
            int has_ovs = 0;
            if (gc->has_span && gc->min_end > gc->max_start) {
                ovs = (double)(gc->min_end - gc->max_start);
                has_ovs = 1;
            }
            join_str_list(subs, sizeof(subs), gc->subjects, gc->n_subjects, "、");
            join_id_list(evs_txt, sizeof(evs_txt), gc->events, gc->n_events, "、");
            if (gc->by_overlap) {
                snprintf(tbuf, sizeof(tbuf), "时间相差最大 %.0f 秒（阈值 %.0f 秒），且事件时间区间存在重叠（重叠约 %.0f 秒）",
                         gc->max_dt, opt.window, ovs);
            } else {
                snprintf(tbuf, sizeof(tbuf), "时间相差最大 %.0f 秒（阈值 %.0f 秒）", gc->max_dt, opt.window);
            }
            if (gc->same_obj) {
                snprintf(posbuf, sizeof(posbuf), "同一场景对象 %s，相距最小 %.3f 米",
                         gc->object_id, gc->has_min_dist ? gc->min_dist : 0.0);
            } else {
                snprintf(posbuf, sizeof(posbuf), "直线距离在阈值内，相距最小 %.3f 米（阈值 %.3f 米）",
                         gc->has_min_dist ? gc->min_dist : 0.0, opt.radius);
            }
            snprintf(expl, sizeof(expl),
                     "主体 %s 在「%s」同现（事件 %s）：%s，位置相同（%s）；建议核查相关人员是否同行、接头或存在其他关联。",
                     subs, gc->place, evs_txt, tbuf, posbuf);
            cJSON_AddStringToObject(cj, "place", gc->place);
            cJSON_AddStringToObject(cj, "object_id", gc->object_id);
            {
                cJSON* ea = cJSON_CreateArray();
                int r;
                for (r = 0; r < gc->n_events; r++) cJSON_AddItemToArray(ea, cJSON_CreateString(gc->events[r]));
                cJSON_AddItemToObject(cj, "events", ea);
            }
            {
                cJSON* sa = cJSON_CreateArray();
                int r;
                for (r = 0; r < gc->n_subjects; r++) cJSON_AddItemToArray(sa, cJSON_CreateString(gc->subjects[r]));
                cJSON_AddItemToObject(cj, "subjects", sa);
            }
            if (has_ovs) cJSON_AddNumberToObject(cj, "overlap_s", round3(ovs));
            cJSON_AddStringToObject(cj, "explanation", expl);
            cJSON_AddItemToArray(jcoinc, cj);
        }
    }

    /* ---------- summary / suggestions / clarifications ---------- */
    jsummary = cJSON_CreateObject();
    {
        char stext[360];
        snprintf(stext, sizeof(stext),
                 "共核验 %d 对相邻事件：可达(feasible) %d 对、时间紧张(tight) %d 对、不可达(impossible) %d 对、无法判断(unknown) %d 对；多主体同现 %d 组。",
                 n_pairs, c_feasible, c_tight, c_impossible, c_unknown, ng);
        cJSON_AddNumberToObject(jsummary, "total_pairs", n_pairs);
        cJSON_AddNumberToObject(jsummary, "feasible", c_feasible);
        cJSON_AddNumberToObject(jsummary, "tight", c_tight);
        cJSON_AddNumberToObject(jsummary, "impossible", c_impossible);
        cJSON_AddNumberToObject(jsummary, "unknown", c_unknown);
        cJSON_AddNumberToObject(jsummary, "coincidence_count", ng);
        cJSON_AddStringToObject(jsummary, "text", stext);
    }
    {
        char sb[420];
        if (n_pairs == 0) {
            add_sug(jsug, "同一主体的事件不足 2 条（或无有效相邻事件对），未生成可达性判定；请为同一主体补充带时间与地点的多个事件。");
        }
        if (c_impossible > 0) {
            snprintf(sb, sizeof(sb),
                     "存在 %d 对物理不可达的相邻事件：建议核查监控/记录时间是否准确、证人所述位置是否有误、身份识别是否有误，并核实是否有未记录的交通方式或路线。",
                     c_impossible);
            add_sug(jsug, sb);
        }
        if (c_tight > 0) {
            snprintf(sb, sizeof(sb),
                     "存在 %d 对时间紧张（需慢跑/奔跑/驾车）的相邻事件：建议核实交通方式与实际路线用时，并结合监控或证人证言佐证。",
                     c_tight);
            add_sug(jsug, sb);
        }
        if (c_unknown > 0) {
            snprintf(sb, sizeof(sb),
                     "存在 %d 对无法判断的事件：建议补充精确坐标或完善场景对象/房间/锚点定义，并核对时间格式后重新核验。",
                     c_unknown);
            add_sug(jsug, sb);
        }
        if (ng > 0) {
            snprintf(sb, sizeof(sb),
                     "发现 %d 组多主体同现：建议核查同现人员之间是否存在同行、接头或其他关联，并结合通讯/监控记录进一步验证。",
                     ng);
            add_sug(jsug, sb);
        }
        if (n_pairs > 0 && c_impossible == 0 && c_tight == 0) {
            add_sug(jsug, "相邻事件在所设速度阈值下均可达，未发现明显速度矛盾；建议结合监控、通讯记录等其他证据综合判断。");
        }
        add_sug(jsug, "以上判定基于直线距离与匀速假设，未考虑道路阻隔、楼层垂直交通与停留时间；结果仅供办案参考，需结合现场情况人工复核。");
    }
    {
        int k;
        for (k = 0; k < clar.n; k++) cJSON_AddItemToArray(jclar, cJSON_CreateString(clar.items[k]));
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "spacetime_check");
    cJSON_AddNumberToObject(out, "event_count", ne);
    cJSON_AddItemToObject(out, "pairs", jpairs);
    cJSON_AddItemToObject(out, "coincidences", jcoinc);
    cJSON_AddItemToObject(out, "summary", jsummary);
    cJSON_AddItemToObject(out, "suggestions", jsug);
    cJSON_AddItemToObject(out, "clarifications", jclar);
    {
        char* js = cJSON_PrintUnformatted(out);
        cJSON_Delete(out);
        free(places); free(evs); free(groups);
        cJSON_Delete(root);
        if (!js) {
            set_err(err, err_cap, "结果序列化失败");
            return NULL;
        }
        return js;
    }
}
