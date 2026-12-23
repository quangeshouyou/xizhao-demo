/* xz_reconqa.c - 犀照「现场重建质检 / 补拍建议」（只读确定性检查 + 可选大模型补充建议）
 * 入口：char* XzReconQa(const char* req_json, char* err, int err_cap);
 * 建议 HTTP：POST /recon/qa -> XzReconQa（详见 xz_reconqa.h）。
 * 兼容：C99 / OHOS clang（无多字节字符常量；不用 Windows-only API；辅助函数全部 static）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_reconqa.h"

#define TOOL_NAME         "recon_qa"
#define MAX_ROWS          300
#define MODEL_OUT_CAP     (96 * 1024)
#define USER_PROMPT_CAP   (28000)
#define AI_SUMMARY_CAP    1200
#define AI_ITEM_CAP       360
#define MAX_AI_SUGG       8
#define MAX_AI_NOTES      6
#define AI_ATTEMPT_CAP    3

typedef struct {
    char id[128];
    char case_no[128];
    char title[320];
} CaseInfo;

typedef struct {
    char* id;
    char* provider;
    char* status;
    char* result_json;
    char* error;
    char* created_at;
    char sha[80];
    int provider_dup;
    int sha_dup;
} JobRow;

typedef struct {
    char* id;
    char* name;
    char* model_path;
    char* rl;
    char* rw;
    char* rh;
    char* sx;
    char* sy;
    char* sz;
    char* source;
    char* env;
    char* metadata;
} ModelRow;

typedef struct {
    char* id;
    char* title;
    char* status;
    char* wf;
    char* anchors;
    int merge_rev;
    char* result_json;
    char* join_expires;
} SessionRow;

typedef struct {
    char* id;
    char* title;
    char* status;
    char* stage;
    char* progress;
    char* mode;
    char* message;
    char* result_json;
    char* error;
    char* kind;
} PhotoRow;

typedef struct {
    int job_queried, job_total, job_ok, job_fail, job_running, job_other;
    int job_dup, job_vertex_metrics, job_quality_metrics;
    int model_queried, model_total, model_dim_ok, model_dim_bad, model_quality_metrics;
    int session_queried, session_total, session_frame_ok, session_anchor_ok, session_done;
    int expired_open;
    int frag_queried, frag_rows, frag_complete, frag_fail, frag_partial, frag_metrics;
    int photo_queried, photo_total, photo_ok;
    int ev_queried, ev_count;
    int ing_queried, ing_count, ing_ok;
} QaCtx;

typedef struct {
    char* p;
    size_t n;
    size_t cap;
    int oom;
    int truncated;
} StrBuf;

typedef struct {
    char summary[AI_SUMMARY_CAP + 16];
    cJSON* suggestions;
    cJSON* notes;
    int items;
} AiOut;

/* ================= 基础工具 ================= */
static void set_err(char* err, int err_cap, const char* msg) {
    if (err && err_cap > 0) snprintf(err, (size_t)err_cap, "%s", msg ? msg : "");
}

static char* dup_str(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static char* err_json(const char* code, const char* msg, char* err, int err_cap) {
    cJSON* r;
    char* out;
    set_err(err, err_cap, msg);
    r = cJSON_CreateObject();
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "tool", TOOL_NAME);
    cJSON_AddStringToObject(r, "code", code ? code : "DB_ERROR");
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

static int jnum_ok(cJSON* o, const char* k, double* out) {
    cJSON* v = obj_get(o, k);
    if (v && cJSON_IsNumber(v)) {
        if (out) *out = v->valuedouble;
        return 1;
    }
    return 0;
}

/* UTF-8 安全截断 + 控制字符清洗：不切坏汉字，非法 UTF-8 序列跳过 */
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

/* 去首尾空白 + UTF-8 截断；返回 1 表示非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[8192];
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
    return 1;
}

static int has_text(const char* s) {
    if (!s) return 0;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    return *s != 0;
}

static const char* ctext(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static char* dup_col(sqlite3_stmt* st, int idx) {
    return dup_str(ctext(st, idx));
}

static void copy_lower(char* dst, size_t cap, const char* src) {
    size_t i = 0;
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    while (src[i] && i + 1 < cap) {
        unsigned char c = (unsigned char)src[i];
        if (c >= 'A' && c <= 'Z') c = (unsigned char)(c - 'A' + 'a');
        dst[i] = (char)c;
        i++;
    }
    dst[i] = '\0';
}

/* ASCII 大小写不敏感子串查找（needle 需为小写） */
static int str_icontains(const char* hay, const char* needle_lower) {
    size_t nl;
    const char* p;
    if (!hay || !needle_lower) return 0;
    nl = strlen(needle_lower);
    if (nl == 0) return 1;
    for (p = hay; *p; p++) {
        size_t k = 0;
        while (k < nl && p[k]) {
            unsigned char a = (unsigned char)p[k];
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a - 'A' + 'a');
            if (a != (unsigned char)needle_lower[k]) break;
            k++;
        }
        if (k == nl) return 1;
    }
    return 0;
}

static int hex64_valid(const char* s) {
    int i;
    if (!s || strlen(s) != 64) return 0;
    for (i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static const char* base_name(const char* p) {
    const char* last = p;
    const char* q;
    if (!p) return "";
    for (q = p; *q; q++) {
        if (*q == '/' || *q == '\\') last = q + 1;
    }
    return last;
}

static int path_ext_is(const char* path, const char* ext) {
    size_t n, e;
    if (!path || !ext) return 0;
    n = strlen(path);
    e = strlen(ext);
    if (e == 0 || n < e) return 0;
    return str_icontains(path + n - e, ext) && strchr(path, '.') != NULL;
}

static int norm_dt(const char* in, char* out, size_t cap) {
    char tmp[64];
    int i;
    if (!out || cap < 20) return 0;
    out[0] = '\0';
    if (!trim_copy(tmp, sizeof(tmp), in, 40)) return 0;
    if (strlen(tmp) < 19) return 0;
    for (i = 0; i < 19; i++) {
        char c = tmp[i];
        if (c == 'T' || c == 't') c = ' ';
        else if (c == '/') c = '-';
        if (i == 4 || i == 7 || i == 13 || i == 16) {
            if (c != '-' && c != ':' && c != ' ') { if (i == 4 || i == 7) c = '-'; else c = ':'; }
        }
        out[i] = c;
    }
    out[19] = '\0';
    return 1;
}

static double dparse(const char* text, int* ok) {
    char* end = NULL;
    double v;
    if (ok) *ok = 0;
    if (!text || !text[0]) return 0.0;
    v = strtod(text, &end);
    if (end == text) return 0.0;
    while (end && (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')) end++;
    if (end && *end) return 0.0;
    if (ok) *ok = 1;
    return v;
}

static double dabs_x(double v) { return v < 0 ? -v : v; }

static void strbuf_init(StrBuf* b, size_t cap) {
    memset(b, 0, sizeof(*b));
    b->cap = cap ? cap : 4096;
    b->p = (char*)malloc(b->cap);
    if (b->p) b->p[0] = '\0';
    else b->oom = 1;
}

static void strbuf_add(StrBuf* b, const char* s) {
    size_t n;
    if (!b || !b->p || !s) return;
    n = strlen(s);
    if (b->n + n + 1 > b->cap) {
        size_t ncap = b->cap * 2;
        char* np;
        while (ncap < b->n + n + 1) ncap *= 2;
        np = (char*)realloc(b->p, ncap);
        if (!np) { b->oom = 1; return; }
        b->p = np;
        b->cap = ncap;
    }
    memcpy(b->p + b->n, s, n + 1);
    b->n += n;
}

static void strbuf_addf(StrBuf* b, const char* fmt, ...) {
    char tmp[2048];
    va_list ap;
    if (!b || !b->p || !fmt) return;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    tmp[sizeof(tmp) - 1] = '\0';
    strbuf_add(b, tmp);
}

static void strbuf_free(StrBuf* b) {
    if (b && b->p) { free(b->p); b->p = NULL; }
}

static void now_str(char* out, size_t cap) {
    time_t t = time(NULL);
    struct tm* lt = localtime(&t);
    if (lt) {
        snprintf(out, cap, "%04d-%02d-%02d %02d:%02d:%02d",
                 lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday,
                 lt->tm_hour, lt->tm_min, lt->tm_sec);
    } else {
        snprintf(out, cap, "1970-01-01 00:00:00");
    }
}

/* ================= 目标 / 检查 / 问题 ================= */
static cJSON* target_new(const char* type, const char* id, const char* name, const char* case_id, const char* ref) {
    cJSON* t = cJSON_CreateObject();
    cJSON* checks;
    cJSON* issues;
    cJSON* sugg;
    if (!t) return NULL;
    checks = cJSON_CreateArray();
    issues = cJSON_CreateArray();
    sugg = cJSON_CreateArray();
    if (!checks || !issues || !sugg) {
        if (checks) cJSON_Delete(checks);
        if (issues) cJSON_Delete(issues);
        if (sugg) cJSON_Delete(sugg);
        cJSON_Delete(t);
        return NULL;
    }
    cJSON_AddStringToObject(t, "type", type ? type : "");
    cJSON_AddStringToObject(t, "id", id ? id : "");
    cJSON_AddStringToObject(t, "name", name ? name : "");
    cJSON_AddStringToObject(t, "status", "unknown");
    cJSON_AddStringToObject(t, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(t, "ref", ref ? ref : "");
    cJSON_AddNumberToObject(t, "score", 0);
    cJSON_AddItemToObject(t, "checks", checks);
    cJSON_AddItemToObject(t, "issues", issues);
    cJSON_AddItemToObject(t, "suggestions", sugg);
    return t;
}

static cJSON* check_add(cJSON* target, const char* key, const char* item, const char* status,
                        const char* detail, const char* ref) {
    cJSON* arr;
    cJSON* c;
    if (!target) return NULL;
    arr = obj_get(target, "checks");
    if (!arr || !cJSON_IsArray(arr)) return NULL;
    c = cJSON_CreateObject();
    if (!c) return NULL;
    cJSON_AddStringToObject(c, "key", key ? key : "");
    cJSON_AddStringToObject(c, "item", item ? item : "");
    cJSON_AddStringToObject(c, "status", status ? status : "unknown");
    cJSON_AddStringToObject(c, "detail", detail ? detail : "");
    cJSON_AddStringToObject(c, "ref", ref ? ref : "");
    cJSON_AddItemToArray(arr, c);
    return c;
}

static int sugg_has(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !s || !s[0]) return 0;
    for (it = arr->child; it; it = it->next) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return 1;
    }
    return 0;
}

static void sugg_push(cJSON* arr, const char* s) {
    char buf[600];
    if (!arr || !s || !has_text(s)) return;
    clip_utf8(buf, sizeof(buf), s, 560);
    if (!buf[0] || sugg_has(arr, buf)) return;
    cJSON_AddItemToArray(arr, cJSON_CreateString(buf));
}

static void issue_add(cJSON* target, const char* sev, const char* detail, const char* suggestion) {
    cJSON* arr;
    cJSON* o;
    cJSON* sugg;
    char dbuf[700];
    char sbuf[600];
    if (!target) return;
    arr = obj_get(target, "issues");
    if (!arr || !cJSON_IsArray(arr)) return;
    o = cJSON_CreateObject();
    if (!o) return;
    clip_utf8(dbuf, sizeof(dbuf), detail ? detail : "", 640);
    clip_utf8(sbuf, sizeof(sbuf), suggestion ? suggestion : "", 540);
    cJSON_AddStringToObject(o, "severity", sev ? sev : "low");
    cJSON_AddStringToObject(o, "detail", dbuf);
    cJSON_AddStringToObject(o, "suggestion", sbuf);
    cJSON_AddItemToArray(arr, o);
    sugg = obj_get(target, "suggestions");
    if (sugg && cJSON_IsArray(sugg) && sbuf[0]) sugg_push(sugg, sbuf);
}

static void make_ref(char* out, size_t cap, const char* prefix, const char* id) {
    snprintf(out, cap, "%s:%s", prefix ? prefix : "", id ? id : "");
}

static int count_object_keys(cJSON* o, char* out, size_t cap) {
    cJSON* it;
    int n = 0, shown = 0;
    size_t used = 0;
    if (out && cap) out[0] = '\0';
    if (!o || !cJSON_IsObject(o)) return 0;
    for (it = o->child; it; it = it->next) {
        n++;
        if (out && cap && shown < 10 && it->string) {
            int w = snprintf(out + used, cap - used, "%s%s", shown ? "," : "", it->string);
            if (w > 0 && (size_t)w < cap - used) used += (size_t)w;
            shown++;
        }
    }
    if (out && cap && n > shown) {
        size_t rem = cap - used;
        if (rem > 4) snprintf(out + used, rem, ",...");
    }
    return n;
}

/* ================= 质量指标评估（仅真实存在的键） ================= */
static const char* metric_status_psnr(double v) { return v >= 22.0 ? "ok" : (v >= 18.0 ? "warn" : "fail"); }
static const char* metric_status_ssim(double v) { return v >= 0.85 ? "ok" : (v >= 0.70 ? "warn" : "fail"); }
static const char* metric_status_lpips(double v) { return v <= 0.20 ? "ok" : (v <= 0.35 ? "warn" : "fail"); }
static const char* metric_status_gauss(double v) { return v >= 100000.0 ? "ok" : (v >= 30000.0 ? "warn" : "fail"); }
static const char* metric_status_views(double v) { return v >= 100.0 ? "ok" : (v >= 30.0 ? "warn" : "fail"); }
static const char* metric_status_cov(double v) { return v >= 0.8 ? "ok" : (v >= 0.6 ? "warn" : "fail"); }
static const char* metric_status_holes(double v) { return v <= 0.0 ? "ok" : (v <= 10.0 ? "warn" : "fail"); }
static const char* metric_status_hole_ratio(double v) { return v <= 0.05 ? "ok" : (v <= 0.2 ? "warn" : "fail"); }
static const char* severe_of(const char* a, const char* b) {
    int ra, rb;
    if (!a) a = "unknown";
    if (!b) b = "unknown";
    if (strcmp(a, "fail") == 0) ra = 3; else if (strcmp(a, "warn") == 0) ra = 2;
    else if (strcmp(a, "unknown") == 0) ra = 1; else ra = 0;
    if (strcmp(b, "fail") == 0) rb = 3; else if (strcmp(b, "warn") == 0) rb = 2;
    else if (strcmp(b, "unknown") == 0) rb = 1; else rb = 0;
    return ra >= rb ? a : b;
}
static const char* sev_name_for_status(const char* st) {
    if (st && strcmp(st, "fail") == 0) return "high";
    if (st && strcmp(st, "warn") == 0) return "medium";
    return "low";
}

/* 评估 JSON 对象中真实存在的质量指标；返回识别的指标个数。
 * allow_vertices=0 时跳过 vertices（recon_job 已有独立 vertex_count 检查，避免重复计数）。 */
static int eval_quality_json(cJSON* m, const char* ref, cJSON* target, const char* prefix, int allow_vertices) {
    int n = 0;
    double v;
    char detail[512];
    char key[128];
    if (!m || !cJSON_IsObject(m) || !target) return 0;

    if (jnum_ok(m, "psnr_holdout", &v)) {
        const char* st = metric_status_psnr(v);
        snprintf(detail, sizeof(detail),
                 "%sPSNR（留出视角 psnr_holdout）= %.2f dB；阈值：>=22 通过，18..22 警告，<18 不通过",
                 prefix ? prefix : "", v);
        check_add(target, "metric_psnr", "PSNR（留出视角）", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍更多视角（增加重叠与近景），或提高照片分辨率后重新训练 3DGS，提升留出视角重建质量");
        n++;
    } else if (jnum_ok(m, "psnr", &v)) {
        const char* st = metric_status_psnr(v);
        snprintf(detail, sizeof(detail),
                 "%sPSNR = %.2f dB；阈值：>=22 通过，18..22 警告，<18 不通过", prefix ? prefix : "", v);
        check_add(target, "metric_psnr", "PSNR", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍更多视角（增加重叠与近景），或提高照片分辨率后重新训练 3DGS");
        n++;
    } else if (jnum_ok(m, "psnr_align", &v)) {
        const char* st = metric_status_psnr(v);
        snprintf(detail, sizeof(detail),
                 "%sPSNR（对齐视图 psnr_align）= %.2f dB；阈值：>=22 通过，18..22 警告，<18 不通过",
                 prefix ? prefix : "", v);
        check_add(target, "metric_psnr", "PSNR（对齐视图）", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍更多视角（增加重叠与近景），核对相机对齐/位姿后再训练");
        n++;
    }
    if (jnum_ok(m, "ssim", &v)) {
        const char* st = metric_status_ssim(v);
        snprintf(detail, sizeof(detail),
                 "%sSSIM = %.4f；阈值：>=0.85 通过，0.70..0.85 警告，<0.70 不通过", prefix ? prefix : "", v);
        check_add(target, "metric_ssim", "SSIM（结构相似度）", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍弱纹理/边缘区域视角并检查曝光清晰度，减少运动模糊后重新训练");
        n++;
    }
    if (jnum_ok(m, "lpips", &v)) {
        const char* st = metric_status_lpips(v);
        snprintf(detail, sizeof(detail),
                 "%sLPIPS = %.4f；阈值：<=0.20 通过，0.20..0.35 警告，>0.35 不通过（越低越好）",
                 prefix ? prefix : "", v);
        check_add(target, "metric_lpips", "LPIPS（感知差异）", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍视角覆盖不足的物体表面与细部，避免逆光/抖动，重新训练后复测");
        n++;
    }
    {
        double g = 0;
        int has_g = 0;
        const char* gk = "";
        if (jnum_ok(m, "gaussians", &g)) { has_g = 1; gk = "gaussians"; }
        else if (allow_vertices && jnum_ok(m, "vertices", &g)) { has_g = 1; gk = "vertices"; }
        if (has_g) {
            const char* st = metric_status_gauss(g);
            snprintf(detail, sizeof(detail),
                     "%s%s = %.0f；阈值：>=100000 通过，30000..100000 警告，<30000 不通过",
                     prefix ? prefix : "", gk, g);
            snprintf(key, sizeof(key), "metric_%s", gk);
            check_add(target, key, has_g ? (gk[0] == 'g' ? "高斯数量" : "顶点数量") : "数量", st, detail, ref);
            if (strcmp(st, "ok") != 0)
                issue_add(target, sev_name_for_status(st), detail,
                          "增加拍摄/扫描视角密度与分辨率，覆盖更多表面后重新重建");
            n++;
        }
    }
    if (jnum_ok(m, "views", &v)) {
        const char* st = metric_status_views(v);
        snprintf(detail, sizeof(detail),
                 "%sviews = %.0f；阈值：>=100 通过，30..100 警告，<30 不通过", prefix ? prefix : "", v);
        check_add(target, "metric_views", "采样视角数量", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "增加环绕与近景视角数量（建议>=100 个视角），避免仅拍少数固定角度");
        n++;
    }
    if (jnum_ok(m, "coverage", &v)) {
        const char* st;
        char extra[80];
        extra[0] = '\0';
        if (v < 0.0 || v > 1.0) {
            st = "warn";
            snprintf(extra, sizeof(extra), "（取值超出 0..1，单位未声明，需人工核对）");
        } else {
            st = metric_status_cov(v);
        }
        snprintf(detail, sizeof(detail),
                 "%scoverage = %.3f%s；阈值：>=0.8 通过，0.6..0.8 警告，<0.6 不通过（按 0..1 比例口径）",
                 prefix ? prefix : "", v, extra);
        check_add(target, "metric_coverage", "点云/模型覆盖率", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补扫覆盖缺失区域（墙角、天花板、遮挡背面），必要时增设站位");
        n++;
    }
    if (jnum_ok(m, "holes", &v) || jnum_ok(m, "hole_count", &v)) {
        const char* st = metric_status_holes(v);
        snprintf(detail, sizeof(detail),
                 "%sholes = %.0f；阈值：0 通过，1..10 警告，>10 不通过", prefix ? prefix : "", v);
        check_add(target, "metric_holes", "空洞数量", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "针对空洞区域补拍近景与多角度；遮挡部位可移动站位补扫后重新重建");
        n++;
    }
    if (jnum_ok(m, "hole_ratio", &v)) {
        const char* st = metric_status_hole_ratio(v);
        snprintf(detail, sizeof(detail),
                 "%shole_ratio = %.3f；阈值：<=0.05 通过，0.05..0.2 警告，>0.2 不通过",
                 prefix ? prefix : "", v);
        check_add(target, "metric_hole_ratio", "空洞比例", st, detail, ref);
        if (strcmp(st, "ok") != 0)
            issue_add(target, sev_name_for_status(st), detail,
                      "补拍空洞密集区域（地面交界、墙顶、遮挡物背面）后重新重建");
        n++;
    }
    return n;
}

/* ================= SQLite 只读辅助 ================= */
static int table_exists_locked(const char* name) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !name) return 0;
    if (S.prepare_v2(g_db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, name, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) found = 1;
        S.finalize(st);
    }
    return found;
}

static void add_arr_str(cJSON* arr, const char* s) {
    if (arr && s) cJSON_AddItemToArray(arr, cJSON_CreateString(s));
}

static void note_warning(cJSON* warnings, const char* msg) {
    char buf[500];
    if (!warnings || !msg) return;
    clip_utf8(buf, sizeof(buf), msg, 460);
    if (!buf[0]) return;
    add_arr_str(warnings, buf);
}

static void note_missing(cJSON* missing, const char* table) {
    if (!missing || !table) return;
    add_arr_str(missing, table);
}

/* ================= 行加载 ================= */
static void free_job_rows(JobRow* rows, int n) {
    int i;
    if (!rows) return;
    for (i = 0; i < n; i++) {
        free(rows[i].id); free(rows[i].provider); free(rows[i].status);
        free(rows[i].result_json); free(rows[i].error); free(rows[i].created_at);
    }
    free(rows);
}

static void free_model_rows(ModelRow* rows, int n) {
    int i;
    if (!rows) return;
    for (i = 0; i < n; i++) {
        free(rows[i].id); free(rows[i].name); free(rows[i].model_path);
        free(rows[i].rl); free(rows[i].rw); free(rows[i].rh);
        free(rows[i].sx); free(rows[i].sy); free(rows[i].sz);
        free(rows[i].source); free(rows[i].env); free(rows[i].metadata);
    }
    free(rows);
}

static void free_session_rows(SessionRow* rows, int n) {
    int i;
    if (!rows) return;
    for (i = 0; i < n; i++) {
        free(rows[i].id); free(rows[i].title); free(rows[i].status);
        free(rows[i].wf); free(rows[i].anchors); free(rows[i].result_json);
        free(rows[i].join_expires);
    }
    free(rows);
}

static void free_photo_rows(PhotoRow* rows, int n) {
    int i;
    if (!rows) return;
    for (i = 0; i < n; i++) {
        free(rows[i].id); free(rows[i].title); free(rows[i].status);
        free(rows[i].stage); free(rows[i].progress); free(rows[i].mode);
        free(rows[i].message); free(rows[i].result_json); free(rows[i].error);
        free(rows[i].kind);
    }
    free(rows);
}

static int load_jobs(const char* case_id, JobRow** out, int* out_n, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    JobRow* rows = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    *out_n = 0;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''), COALESCE(provider_job_id,''), COALESCE(status,''), "
            "COALESCE(result_json,''), COALESCE(error,''), COALESCE(created_at,'') "
            "FROM recon_jobs WHERE case_id=? ORDER BY COALESCE(created_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 recon_jobs 表失败（查询准备失败）；重建任务目标缺失。");
        return 0;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        if (n >= MAX_ROWS) { note_warning(warnings, "recon_jobs 记录超过 300 条，仅检查前 300 条。"); break; }
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 8;
            JobRow* nr = (JobRow*)realloc(rows, (size_t)ncap * sizeof(JobRow));
            if (!nr) break;
            rows = nr;
            cap = ncap;
        }
        memset(&rows[n], 0, sizeof(JobRow));
        rows[n].id = dup_col(q, 0);
        rows[n].provider = dup_col(q, 1);
        rows[n].status = dup_col(q, 2);
        rows[n].result_json = dup_col(q, 3);
        rows[n].error = dup_col(q, 4);
        rows[n].created_at = dup_col(q, 5);
        rows[n].sha[0] = '\0';
        if (rows[n].result_json && rows[n].result_json[0]) {
            cJSON* rj = cJSON_Parse(rows[n].result_json);
            if (rj) {
                trim_copy(rows[n].sha, sizeof(rows[n].sha), jstr(rj, "sha256"), 64);
                cJSON_Delete(rj);
            }
        }
        n++;
    }
    S.finalize(q);
    *out = rows;
    *out_n = n;
    return 1;
}

static int load_models(const char* case_id, ModelRow** out, int* out_n, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    ModelRow* rows = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    *out_n = 0;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''), COALESCE(name,''), COALESCE(model_path,''), "
            "COALESCE(real_length,''), COALESCE(real_width,''), COALESCE(real_height,''), "
            "COALESCE(scale_x,''), COALESCE(scale_y,''), COALESCE(scale_z,''), "
            "COALESCE(source,''), COALESCE(environment,''), COALESCE(metadata,'') "
            "FROM scene_models WHERE case_id=? ORDER BY COALESCE(created_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 scene_models 表失败（查询准备失败）；场景模型目标缺失。");
        return 0;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        if (n >= MAX_ROWS) { note_warning(warnings, "scene_models 记录超过 300 条，仅检查前 300 条。"); break; }
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 8;
            ModelRow* nr = (ModelRow*)realloc(rows, (size_t)ncap * sizeof(ModelRow));
            if (!nr) break;
            rows = nr;
            cap = ncap;
        }
        memset(&rows[n], 0, sizeof(ModelRow));
        rows[n].id = dup_col(q, 0);
        rows[n].name = dup_col(q, 1);
        rows[n].model_path = dup_col(q, 2);
        rows[n].rl = dup_col(q, 3);
        rows[n].rw = dup_col(q, 4);
        rows[n].rh = dup_col(q, 5);
        rows[n].sx = dup_col(q, 6);
        rows[n].sy = dup_col(q, 7);
        rows[n].sz = dup_col(q, 8);
        rows[n].source = dup_col(q, 9);
        rows[n].env = dup_col(q, 10);
        rows[n].metadata = dup_col(q, 11);
        n++;
    }
    S.finalize(q);
    *out = rows;
    *out_n = n;
    return 1;
}

static int load_sessions(const char* case_id, SessionRow** out, int* out_n, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    SessionRow* rows = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    *out_n = 0;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''), COALESCE(title,''), COALESCE(status,''), "
            "COALESCE(world_frame_json,''), COALESCE(anchors_json,''), COALESCE(merge_rev,0), "
            "COALESCE(result_json,''), COALESCE(join_expires_at,'') "
            "FROM scan_sessions WHERE case_id=? ORDER BY COALESCE(created_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 scan_sessions 表失败（查询准备失败）；扫描会话目标缺失。");
        return 0;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        if (n >= MAX_ROWS) { note_warning(warnings, "scan_sessions 记录超过 300 条，仅检查前 300 条。"); break; }
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 4;
            SessionRow* nr = (SessionRow*)realloc(rows, (size_t)ncap * sizeof(SessionRow));
            if (!nr) break;
            rows = nr;
            cap = ncap;
        }
        memset(&rows[n], 0, sizeof(SessionRow));
        rows[n].id = dup_col(q, 0);
        rows[n].title = dup_col(q, 1);
        rows[n].status = dup_col(q, 2);
        rows[n].wf = dup_col(q, 3);
        rows[n].anchors = dup_col(q, 4);
        rows[n].merge_rev = (int)S.column_int64(q, 5);
        rows[n].result_json = dup_col(q, 6);
        rows[n].join_expires = dup_col(q, 7);
        n++;
    }
    S.finalize(q);
    *out = rows;
    *out_n = n;
    return 1;
}

static int load_photos(const char* case_id, PhotoRow** out, int* out_n, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    PhotoRow* rows = NULL;
    int n = 0, cap = 0;
    *out = NULL;
    *out_n = 0;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''), COALESCE(title,''), COALESCE(status,''), COALESCE(stage,''), "
            "COALESCE(progress,''), COALESCE(mode,''), COALESCE(message,''), COALESCE(result_json,''), "
            "COALESCE(error,''), COALESCE(kind,'') "
            "FROM photo3d_jobs WHERE case_id=? ORDER BY COALESCE(created_at,''), id",
            -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 photo3d_jobs 表失败（查询准备失败）；照片重建目标缺失。");
        return 0;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        if (n >= MAX_ROWS) { note_warning(warnings, "photo3d_jobs 记录超过 300 条，仅检查前 300 条。"); break; }
        if (n >= cap) {
            int ncap = cap ? cap * 2 : 4;
            PhotoRow* nr = (PhotoRow*)realloc(rows, (size_t)ncap * sizeof(PhotoRow));
            if (!nr) break;
            rows = nr;
            cap = ncap;
        }
        memset(&rows[n], 0, sizeof(PhotoRow));
        rows[n].id = dup_col(q, 0);
        rows[n].title = dup_col(q, 1);
        rows[n].status = dup_col(q, 2);
        rows[n].stage = dup_col(q, 3);
        rows[n].progress = dup_col(q, 4);
        rows[n].mode = dup_col(q, 5);
        rows[n].message = dup_col(q, 6);
        rows[n].result_json = dup_col(q, 7);
        rows[n].error = dup_col(q, 8);
        rows[n].kind = dup_col(q, 9);
        n++;
    }
    S.finalize(q);
    *out = rows;
    *out_n = n;
    return 1;
}

/* ================= recon_job ================= */
static const char* job_status_kind(const char* status, char* low, size_t cap) {
    copy_lower(low, cap, status);
    if (!low[0]) return "unknown";
    if (strcmp(low, "succeeded") == 0 || strcmp(low, "success") == 0 ||
        strcmp(low, "done") == 0 || strcmp(low, "ok") == 0) return "ok";
    if (strcmp(low, "failed") == 0 || strcmp(low, "fail") == 0 || strcmp(low, "error") == 0 ||
        strcmp(low, "timeout") == 0 || strcmp(low, "canceled") == 0 ||
        strcmp(low, "cancelled") == 0 || strcmp(low, "aborted") == 0) return "fail";
    if (strcmp(low, "pending") == 0 || strcmp(low, "queued") == 0 || strcmp(low, "running") == 0 ||
        strcmp(low, "processing") == 0 || strcmp(low, "uploading") == 0 ||
        strcmp(low, "in_progress") == 0) return "warn";
    return "unknown";
}

static int parse_header_vertices(const char* hdr) {
    const char* p;
    long long v = 0;
    int digits = 0;
    if (!hdr) return -1;
    p = strstr(hdr, "element vertex ");
    if (!p) return -1;
    p += 15;
    while (*p == ' ' || *p == '\t') p++;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        digits++;
        p++;
        if (digits > 12) return -1;
    }
    if (!digits) return -1;
    return (int)v;
}

static void build_job_targets(QaCtx* qc, JobRow* jobs, int n, const char* case_id,
                              cJSON* targets, cJSON* warnings) {
    int i, j;
    (void)warnings;
    for (i = 0; i < n; i++) {
        JobRow* jr = &jobs[i];
        char ref[256];
        char name[320];
        cJSON* rj = NULL;
        cJSON* meta = NULL;
        cJSON* t;
        char low[96];
        const char* k;
        char detail[900];
        const char* errv;
        int dup_total = 1;

        /* 重复计数：同案 provider_job_id 或 sha256 非空相同 */
        for (j = 0; j < n; j++) {
            int match = 0;
            if (j == i) continue;
            if (jr->provider[0] && jobs[j].provider[0] && strcmp(jr->provider, jobs[j].provider) == 0) match = 1;
            if (!match && jr->sha[0] && jobs[j].sha[0] && strcmp(jr->sha, jobs[j].sha) == 0) match = 1;
            if (match) dup_total++;
        }
        if (dup_total > 1) qc->job_dup++;

        if (jr->result_json && jr->result_json[0]) rj = cJSON_Parse(jr->result_json);
        if (rj && cJSON_IsObject(rj)) meta = obj_get(rj, "meta");

        make_ref(ref, sizeof(ref), "recon", jr->id);
        if (meta && cJSON_IsObject(meta)) {
            const char* on = jstr(meta, "original_name");
            if (has_text(on)) trim_copy(name, sizeof(name), on, 120);
            else trim_copy(name, sizeof(name), base_name(jstr(rj, "ply")), 120);
        } else {
            trim_copy(name, sizeof(name), rj ? base_name(jstr(rj, "ply")) : "", 120);
        }
        if (!name[0]) snprintf(name, sizeof(name), "重建任务 %s", jr->id);

        t = target_new("recon_job", jr->id, name, case_id, ref);
        if (!t) continue;
        qc->job_total++;

        /* 1) job_status */
        k = job_status_kind(jr->status, low, sizeof(low));
        errv = jr->error ? jr->error : "";
        if (strcmp(k, "ok") == 0) {
            qc->job_ok++;
            snprintf(detail, sizeof(detail), "recon_jobs.status=%s，任务执行成功。",
                     jr->status && jr->status[0] ? jr->status : "(空)");
            check_add(t, "job_status", "重建任务执行状态", "ok", detail, ref);
        } else if (strcmp(k, "fail") == 0) {
            qc->job_fail++;
            snprintf(detail, sizeof(detail), "recon_jobs.status=%s，任务失败/取消/超时。%s%s",
                     jr->status && jr->status[0] ? jr->status : "(空)",
                     has_text(errv) ? "error=" : "",
                     has_text(errv) ? errv : "");
            check_add(t, "job_status", "重建任务执行状态", "fail", detail, ref);
            issue_add(t, "high", detail,
                      "查看任务错误信息并重试；改善现场光照/遮挡，或换更稳定的采集方式补拍后重新上传重建");
        } else if (strcmp(k, "warn") == 0) {
            qc->job_running++;
            snprintf(detail, sizeof(detail), "recon_jobs.status=%s，任务仍在进行中，结果尚未产出。",
                     jr->status && jr->status[0] ? jr->status : "(空)");
            check_add(t, "job_status", "重建任务执行状态", "warn", detail, ref);
            issue_add(t, "medium", detail, "等待任务完成后再执行质检；若长时间无进展请检查重建服务/任务队列");
        } else {
            qc->job_other++;
            snprintf(detail, sizeof(detail), "recon_jobs.status=%s（未识别的状态值，无法判断是否成功）。%s%s",
                     jr->status && jr->status[0] ? jr->status : "(空)",
                     has_text(errv) ? "error=" : "", has_text(errv) ? errv : "");
            check_add(t, "job_status", "重建任务执行状态", "unknown", detail, ref);
        }

        /* 2) job_dedup */
        if (dup_total > 1) {
            snprintf(detail, sizeof(detail),
                     "同案共 %d 个重建任务共享同一源（provider_job_id 或 result_json.sha256 相同），本任务为其中之一；可能为重复提交或多版本重建。",
                     dup_total);
            check_add(t, "job_dedup", "同源任务重复", "warn", detail, ref);
            issue_add(t, "low", detail,
                      "清理或停用重复的重建任务记录，明确最终采用的模型版本，避免证据版本混淆");
        } else {
            check_add(t, "job_dedup", "同源任务重复", "ok",
                      "未发现同案其他任务与本任务共享相同的 provider_job_id/sha256。", ref);
        }

        /* 3) 结果产物与元数据 */
        if (!jr->result_json || !jr->result_json[0]) {
            check_add(t, "result_artifact", "重建结果产物", "fail",
                      "recon_jobs.result_json 为空，任务未产出重建结果。", ref);
            issue_add(t, "high", "任务未产出重建结果（result_json 为空）",
                      "检查重建任务日志并在任务完成后重新导出 PLY/GLB，或重新执行重建");
        } else if (!rj || !cJSON_IsObject(rj)) {
            check_add(t, "result_artifact", "重建结果产物", "fail",
                      "recon_jobs.result_json 不是合法 JSON 对象，无法解析产物信息。", ref);
            issue_add(t, "high", "重建任务 result_json 不是合法 JSON，结果记录可能损坏",
                      "重新解析或重新导出重建结果并更新 result_json");
        } else {
            const char* ply = jstr(rj, "ply");
            const char* glb = jstr(rj, "glb");
            const char* source = jstr(rj, "source");
            const char* fmt = (meta && cJSON_IsObject(meta)) ? jstr(meta, "model_format") : "";
            double dv = 0;
            int has_size = (meta && cJSON_IsObject(meta)) ? jnum_ok(meta, "size_bytes", &dv) : 0;
            long long size_bytes = has_size ? (long long)dv : 0;
            int has_vertex = (meta && cJSON_IsObject(meta)) ? jnum_ok(meta, "vertices", &dv) : 0;
            long long vertices = has_vertex ? (long long)dv : 0;
            const char* sha = jstr(rj, "sha256");

            if (has_text(ply) || has_text(glb)) {
                snprintf(detail, sizeof(detail),
                         "产物：ply=%s；glb=%s；source=%s；model_format=%s；size_bytes=%lld（落库声明路径，未校验文件存在与可读性）",
                         has_text(ply) ? ply : "(空)", has_text(glb) ? glb : "(空)",
                         has_text(source) ? source : "(空)", has_text(fmt) ? fmt : "(空)", size_bytes);
                check_add(t, "result_artifact", "重建结果产物", "ok", detail, ref);
            } else {
                check_add(t, "result_artifact", "重建结果产物", "fail",
                          "result_json 已填充但 ply 与 glb 路径均为空，未定位到重建模型产物。", ref);
                issue_add(t, "high", "重建任务结果中 ply/glb 产物路径为空",
                          "检查重建输出目录与导出流程，重新导出 PLY/GLB 并回填 result_json");
            }

            /* result_checksum */
            if (hex64_valid(sha)) {
                snprintf(detail, sizeof(detail), "result_json.sha256=%s（64 位十六进制，格式有效）。", sha);
                check_add(t, "result_checksum", "产物校验和记录", "ok", detail, ref);
            } else {
                snprintf(detail, sizeof(detail), "result_json.sha256=%s（缺失或不是 64 位十六进制），无法核对产物哈希。",
                         has_text(sha) ? sha : "(空)");
                check_add(t, "result_checksum", "产物校验和记录", "warn", detail, ref);
                issue_add(t, "low", detail, "重建导出时记录产物 sha256，便于核对模型文件完整性");
            }

            /* model_format */
            if (has_text(fmt)) {
                char flow[32];
                copy_lower(flow, sizeof(flow), fmt);
                if (strcmp(flow, "ply") == 0 || strcmp(flow, "glb") == 0) {
                    snprintf(detail, sizeof(detail), "meta.model_format=%s，为可识别的三维模型格式。", fmt);
                    check_add(t, "model_format", "模型格式", "ok", detail, ref);
                } else {
                    snprintf(detail, sizeof(detail), "meta.model_format=%s（非 ply/glb，需人工确认查看器是否支持）。", fmt);
                    check_add(t, "model_format", "模型格式", "warn", detail, ref);
                    issue_add(t, "low", detail, "确认导出模型格式为 PLY 或 GLB，并补录 model_format");
                }
            } else if (path_ext_is(ply, ".ply") || path_ext_is(glb, ".glb")) {
                snprintf(detail, sizeof(detail), "meta.model_format 缺失，按产物扩展名识别为 %s。",
                         path_ext_is(ply, ".ply") ? "ply" : "glb");
                check_add(t, "model_format", "模型格式", "ok", detail, ref);
            } else {
                check_add(t, "model_format", "模型格式", "unknown",
                          "meta.model_format 缺失且无法按产物扩展名识别格式。", ref);
            }

            /* vertex_count */
            if (has_vertex) {
                const char* st;
                if (vertices >= 100000) st = "ok";
                else if (vertices >= 30000) st = "warn";
                else st = "fail";
                qc->job_vertex_metrics++;
                snprintf(detail, sizeof(detail),
                         "meta.vertices=%lld；阈值：>=100000 通过，30000..99999 警告，<30000 不通过",
                         vertices);
                check_add(t, "vertex_count", "模型顶点数（采样密度）", st, detail, ref);
                if (strcmp(st, "warn") == 0)
                    issue_add(t, "medium", detail, "补拍更多角度与近景后重新重建，提高点云/高斯采样密度");
                else if (strcmp(st, "fail") == 0)
                    issue_add(t, "high", detail, "顶点数过低，重建可能严重残缺：请补拍覆盖全场景并重新重建");
            } else {
                check_add(t, "vertex_count", "模型顶点数（采样密度）", "unknown",
                          "result_json/meta 未包含 vertices 顶点数（不编造）。", ref);
            }

            /* model_size */
            if (has_size) {
                const char* st;
                if (size_bytes >= 1048576) st = "ok";
                else if (size_bytes >= 262144) st = "warn";
                else st = "fail";
                snprintf(detail, sizeof(detail),
                         "meta.size_bytes=%lld 字节（约 %.2f MB）；阈值：>=1MB 通过，256KB..1MB 警告，<256KB 不通过",
                         size_bytes, (double)size_bytes / 1048576.0);
                check_add(t, "model_size", "模型文件大小", st, detail, ref);
                if (strcmp(st, "warn") == 0)
                    issue_add(t, "medium", detail, "确认重建文件是否被截断，必要时补拍并重新重建");
                else if (strcmp(st, "fail") == 0)
                    issue_add(t, "high", detail, "模型文件过小，可能重建不完整：请检查导出流程并补拍重建成");
            } else {
                check_add(t, "model_size", "模型文件大小", "unknown",
                          "meta.size_bytes 缺失（不编造）。", ref);
            }

            /* ply_header 一致性 */
            {
                const char* hdr = (meta && cJSON_IsObject(meta)) ? jstr(meta, "ply_header") : "";
                if (has_text(hdr)) {
                    int hv = parse_header_vertices(hdr);
                    if (hv >= 0 && has_vertex) {
                        if ((long long)hv == vertices) {
                            snprintf(detail, sizeof(detail),
                                     "meta.ply_header 声明 element vertex %d，与 meta.vertices=%lld 一致。", hv, vertices);
                            check_add(t, "ply_header", "PLY 头与元数据一致性", "ok", detail, ref);
                        } else {
                            snprintf(detail, sizeof(detail),
                                     "meta.ply_header 声明 element vertex %d，与 meta.vertices=%lld 不一致，元数据可能过期。",
                                     hv, vertices);
                            check_add(t, "ply_header", "PLY 头与元数据一致性", "warn", detail, ref);
                            issue_add(t, "low", detail, "重新解析模型文件并更新 meta 顶点数，避免质检依据过期元数据");
                        }
                    } else {
                        check_add(t, "ply_header", "PLY 头与元数据一致性", "unknown",
                                  "存在 meta.ply_header，但无法解析 element vertex 或缺少 meta.vertices。", ref);
                    }
                } else {
                    check_add(t, "ply_header", "PLY 头与元数据一致性", "unknown",
                              "meta.ply_header 缺失，无法校验 PLY 头与顶点数一致性。", ref);
                }
            }

            /* 质量指标：仅真实存在的键 */
            {
                int got = 0;
                if (meta && cJSON_IsObject(meta)) got += eval_quality_json(meta, ref, t, "", 0);
                if (got == 0) {
                    char keys[320];
                    int nk = meta ? count_object_keys(meta, keys, sizeof(keys)) : 0;
                    if (nk > 0)
                        snprintf(detail, sizeof(detail),
                                 "result_json/meta 中未包含 PSNR/SSIM/LPIPS/覆盖率/空洞等质量指标（meta 键：%s），不编造。",
                                 keys);
                    else
                        snprintf(detail, sizeof(detail),
                                 "result_json/meta 中未包含 PSNR/SSIM/LPIPS/覆盖率/空洞等质量指标，不编造。");
                    check_add(t, "quality_metrics", "重建质量指标（PSNR/覆盖率/空洞等）", "unknown", detail, ref);
                    issue_add(t, "low", "重建结果未记录 PSNR/SSIM/覆盖率等质量指标，无法量化评估重建质量",
                              "建议重建流程记录留出视角 PSNR/SSIM 或点云覆盖率等指标，便于后续质检对比");
                } else {
                    qc->job_quality_metrics++;
                }
            }
        }

        cJSON_AddItemToArray(targets, t);
        if (rj) cJSON_Delete(rj);
    }
}

/* ================= scene_model ================= */
static void build_model_targets(QaCtx* qc, ModelRow* models, int n, const char* case_id,
                                cJSON* targets) {
    int i;
    for (i = 0; i < n; i++) {
        ModelRow* mr = &models[i];
        char ref[256];
        char name[320];
        cJSON* t;
        cJSON* meta = NULL;
        int meta_ok = 0;
        char detail[900];

        make_ref(ref, sizeof(ref), "model", mr->id);
        trim_copy(name, sizeof(name), mr->name, 120);
        if (!name[0]) snprintf(name, sizeof(name), "场景模型 %s", mr->id);

        t = target_new("scene_model", mr->id, name, case_id, ref);
        if (!t) continue;
        qc->model_total++;

        /* model_path */
        if (has_text(mr->model_path)) {
            snprintf(detail, sizeof(detail),
                     "model_path=%s（落库声明路径；本模块不校验文件存在与可读性）。", mr->model_path);
            check_add(t, "model_path", "模型文件路径", "ok", detail, ref);
        } else {
            check_add(t, "model_path", "模型文件路径", "fail",
                      "scene_models.model_path 为空，未关联模型文件。", ref);
            issue_add(t, "high", "场景模型缺少 model_path 文件路径",
                      "检查模型上传/落库流程，补录模型文件并设置 model_path");
        }

        /* real_dimensions */
        {
            int o1 = 0, o2 = 0, o3 = 0;
            double l = dparse(mr->rl, &o1);
            double w = dparse(mr->rw, &o2);
            double h = dparse(mr->rh, &o3);
            double mx, mn;
            int pos = 0, zero = 0;
            const char* st = "ok";
            if (!o1) l = 0.0;
            if (!o2) w = 0.0;
            if (!o3) h = 0.0;
            if (l > 0) pos++; else zero++;
            if (w > 0) pos++; else zero++;
            if (h > 0) pos++; else zero++;
            snprintf(detail, sizeof(detail),
                     "real_length/width/height = %.3f × %.3f × %.3f（表未声明单位，按米口径核对）",
                     l, w, h);
            if (l < 0 || w < 0 || h < 0) {
                st = "fail";
                strncat(detail, "；存在负值尺寸，数据非法。", sizeof(detail) - strlen(detail) - 1);
                issue_add(t, "high", detail, "核对并重新录入真实尺寸（必须为正数，单位：米）");
            } else if (pos == 0) {
                st = "fail";
                strncat(detail, "；长/宽/高均为 0 或空，未录入真实尺寸（比例尺缺失）。", sizeof(detail) - strlen(detail) - 1);
                issue_add(t, "high", "场景模型未录入真实尺寸（长/宽/高均为 0 或空），比例尺缺失",
                          "现场补拍带卷尺/标尺的照片，实测并录入模型真实尺寸（real_length/real_width/real_height，单位：米），使比例尺为 1:1");
            } else if (zero > 0) {
                st = "warn";
                strncat(detail, "；部分尺寸分量为 0 或空，真实尺寸不完整。", sizeof(detail) - strlen(detail) - 1);
                issue_add(t, "medium", detail, "补测缺失的尺寸分量（为 0/空的宽或高或长）并录入真实尺寸（单位：米）");
            } else {
                mx = l; if (w > mx) mx = w; if (h > mx) mx = h;
                mn = l; if (w < mn) mn = w; if (h < mn) mn = h;
                if (mx > 50.0 || mn < 0.1) {
                    st = "warn";
                    snprintf(detail + strlen(detail), sizeof(detail) - strlen(detail),
                             "；尺寸数值异常（max=%.3f, min=%.3f），疑似非米单位或录入有误，需人工核对。", mx, mn);
                    issue_add(t, "medium", detail, "核对真实尺寸单位与数值（建议统一以米录入，如房间约 4×4×3 米），必要时用卷尺复测");
                } else {
                    strncat(detail, "；三向尺寸齐全且在合理范围（0.1..50 米）。", sizeof(detail) - strlen(detail) - 1);
                }
            }
            check_add(t, "real_dimensions", "真实尺寸/比例尺", st, detail, ref);
            if (strcmp(st, "ok") == 0) qc->model_dim_ok++;
            else if (strcmp(st, "warn") == 0) qc->model_dim_bad++;
            else if (strcmp(st, "fail") == 0) qc->model_dim_bad++;
        }

        /* scale */
        {
            int any = has_text(mr->sx) || has_text(mr->sy) || has_text(mr->sz);
            if (!any) {
                check_add(t, "scale", "模型缩放比例", "unknown",
                          "scale_x/scale_y/scale_z 均未设置（NULL/空）；按真实列记录，无法确认是否等同于 1（不编造）。", ref);
            } else {
                int o1 = 0, o2 = 0, o3 = 0;
                double sx = dparse(mr->sx, &o1);
                double sy = dparse(mr->sy, &o2);
                double sz = dparse(mr->sz, &o3);
                int bad = 0, all_one = 1;
                if (has_text(mr->sx) && (!o1 || sx <= 0)) bad = 1;
                if (has_text(mr->sy) && (!o2 || sy <= 0)) bad = 1;
                if (has_text(mr->sz) && (!o3 || sz <= 0)) bad = 1;
                if (!has_text(mr->sx) || !o1 || dabs_x(sx - 1.0) > 1e-6) all_one = 0;
                if (!has_text(mr->sy) || !o2 || dabs_x(sy - 1.0) > 1e-6) all_one = 0;
                if (!has_text(mr->sz) || !o3 || dabs_x(sz - 1.0) > 1e-6) all_one = 0;
                snprintf(detail, sizeof(detail),
                         "scale_x=%s, scale_y=%s, scale_z=%s；正常口径为 1（1:1）。",
                         has_text(mr->sx) ? mr->sx : "(空)", has_text(mr->sy) ? mr->sy : "(空)",
                         has_text(mr->sz) ? mr->sz : "(空)");
                if (bad) {
                    check_add(t, "scale", "模型缩放比例", "fail", detail, ref);
                    issue_add(t, "high", "模型缩放值非法（非数值或 <=0）",
                              "修正 scene_models.scale_x/y/z（必须为正数，正常应为 1），并结合真实尺寸重新校准");
                } else if (all_one) {
                    check_add(t, "scale", "模型缩放比例", "ok", detail, ref);
                } else {
                    check_add(t, "scale", "模型缩放比例", "warn", detail, ref);
                    issue_add(t, "medium", "模型缩放值偏离 1，可能改变真实比例",
                              "核对 scene_models.scale_x/y/z 是否应重置为 1，并结合真实尺寸重新校准模型");
                }
            }
        }

        /* model_source */
        if (has_text(mr->source)) {
            if (has_text(mr->env))
                snprintf(detail, sizeof(detail), "source=%s；environment=%s", mr->source, mr->env);
            else
                snprintf(detail, sizeof(detail), "source=%s", mr->source);
            check_add(t, "model_source", "模型来源记录", "ok", detail, ref);
        } else {
            check_add(t, "model_source", "模型来源记录", "unknown",
                      "scene_models.source 为空，未记录模型来源（不推断）。", ref);
        }

        /* metadata 质量指标 */
        if (has_text(mr->metadata)) {
            meta = cJSON_Parse(mr->metadata);
            if (meta && cJSON_IsObject(meta)) {
                int got = 0;
                meta_ok = 1;
                got += eval_quality_json(meta, ref, t, "metadata: ", 1);
                {
                    const char* note = jstr(meta, "note");
                    if (has_text(note)) {
                        char nb[500];
                        clip_utf8(nb, sizeof(nb), note, 460);
                        snprintf(detail, sizeof(detail), "metadata.note：%s", nb);
                        check_add(t, "metadata_note", "模型备注", "ok", detail, ref);
                    }
                }
                if (got == 0) {
                    char keys[320];
                    int nk = count_object_keys(meta, keys, sizeof(keys));
                    snprintf(detail, sizeof(detail),
                             "metadata 为合法 JSON，但未包含 PSNR/SSIM/LPIPS/高斯数/视角数等可评估质量指标（键：%s），不编造。",
                             nk > 0 ? keys : "(无)");
                    check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "unknown", detail, ref);
                    issue_add(t, "low", "模型 metadata 未记录 PSNR/SSIM/LPIPS 等质量指标，无法量化评估",
                              "建议在模型训练/重建后记录留出视角 PSNR/SSIM/LPIPS 或覆盖情况，写入 scene_models.metadata");
                } else {
                    qc->model_quality_metrics++;
                }
            } else {
                char clipv[160];
                clip_utf8(clipv, sizeof(clipv), mr->metadata, 140);
                snprintf(detail, sizeof(detail), "scene_models.metadata 不是合法 JSON 对象：%s", clipv);
                check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "warn", detail, ref);
                issue_add(t, "low", detail, "核对并修复 scene_models.metadata 的 JSON 内容，确保质量指标可解析");
            }
        } else {
            check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "unknown",
                      "scene_models.metadata 为空，无 PSNR/SSIM/LPIPS/高斯数等质量指标（不编造）。", ref);
            issue_add(t, "low", "场景模型未记录 metadata 质量指标（PSNR/SSIM/LPIPS/高斯数等）",
                      "建议在模型训练/重建后记录相关质量指标并写入 scene_models.metadata");
        }
        if (meta) cJSON_Delete(meta);

        cJSON_AddItemToArray(targets, t);
    }
}

/* ================= scan_session ================= */
static const char* session_status_kind(const char* status, char* low, size_t cap) {
    copy_lower(low, cap, status);
    if (!low[0]) return "unknown";
    if (strcmp(low, "done") == 0 || strcmp(low, "completed") == 0 || strcmp(low, "closed") == 0 ||
        strcmp(low, "finished") == 0 || strcmp(low, "merged") == 0) return "ok";
    if (strcmp(low, "open") == 0 || strcmp(low, "scanning") == 0 || strcmp(low, "uploading") == 0 ||
        strcmp(low, "merging") == 0 || strcmp(low, "active") == 0 || strcmp(low, "created") == 0) return "warn";
    if (strcmp(low, "failed") == 0 || strcmp(low, "error") == 0 || strcmp(low, "aborted") == 0 ||
        strcmp(low, "cancelled") == 0 || strcmp(low, "canceled") == 0) return "fail";
    return "unknown";
}

static int count_json_array(const char* json, cJSON** out_arr) {
    cJSON* a;
    int n;
    if (out_arr) *out_arr = NULL;
    if (!json || !json[0]) return -1;
    a = cJSON_Parse(json);
    if (!a) return -1;
    if (!cJSON_IsArray(a)) { cJSON_Delete(a); return -2; }
    n = cJSON_GetArraySize(a);
    if (out_arr) *out_arr = a;
    else cJSON_Delete(a);
    return n;
}

static void session_fragment_checks(SessionRow* sr, const char* ref, cJSON* t, QaCtx* qc,
                                    const char* status_kind, int frag_table_ok) {
    sqlite3_stmt* q = NULL;
    int total = 0, n_ok = 0, n_uploading = 0, n_rejected = 0, n_conflict = 0, n_other = 0;
    int incomplete = 0, metrics_n = 0;
    const char* fm_status = NULL;
    double min_ov = 0, min_in = 0, max_rmse = 0;
    int has_ov = 0, has_in = 0, has_rmse = 0;
    char detail[900];
    const char* fst;
    int is_done = (status_kind && strcmp(status_kind, "ok") == 0);

    if (!frag_table_ok) {
        check_add(t, "fragments", "扫描片段上传完整性", "unknown",
                  "scan_fragments 表不存在，无法检查扫描片段（不推断）。", ref);
        return;
    }
    if (!g_db || S.prepare_v2(g_db,
            "SELECT COALESCE(status,''), COALESCE(chunks_total,0), COALESCE(received_json,'[]'), "
            "COALESCE(metrics_json,'') FROM scan_fragments WHERE session_id=? ORDER BY rowid",
            -1, &q, NULL) != SQLITE_OK) {
        check_add(t, "fragments", "扫描片段上传完整性", "unknown",
                  "读取 scan_fragments 失败（查询准备失败），无法检查扫描片段。", ref);
        return;
    }
    S.bind_text(q, 1, sr->id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        char low[48];
        const char* stv = ctext(q, 0);
        long long chunks_total = S.column_int64(q, 1);
        const char* recv = ctext(q, 2);
        const char* mj = ctext(q, 3);
        int recv_n;
        cJSON* ma = NULL;
        total++;
        copy_lower(low, sizeof(low), stv);
        if (strcmp(low, "verified") == 0 || strcmp(low, "merged") == 0 || strcmp(low, "aligned") == 0) n_ok++;
        else if (strcmp(low, "uploading") == 0) n_uploading++;
        else if (strcmp(low, "rejected") == 0) n_rejected++;
        else if (strcmp(low, "conflict") == 0) n_conflict++;
        else n_other++;

        if (chunks_total > 0) {
            recv_n = count_json_array(recv, &ma);
            if (ma) cJSON_Delete(ma);
            if (recv_n < 0 || (long long)recv_n < chunks_total) incomplete++;
        } else if (strcmp(low, "uploading") != 0 && strcmp(low, "rejected") != 0) {
            /* chunks_total 未知但已进入校验/融合 */
            incomplete++;
        }

        if (has_text(mj)) {
            cJSON* mm = cJSON_Parse(mj);
            if (mm && cJSON_IsObject(mm)) {
                double v;
                int got = 0;
                if (jnum_ok(mm, "overlap", &v)) {
                    const char* s = v >= 0.4 ? "ok" : (v >= 0.2 ? "warn" : "fail");
                    if (!has_ov || v < min_ov) min_ov = v;
                    has_ov = 1; got = 1;
                    fm_status = fm_status ? severe_of(fm_status, s) : s;
                }
                if (jnum_ok(mm, "inlier_ratio", &v)) {
                    const char* s = v >= 0.5 ? "ok" : (v >= 0.3 ? "warn" : "fail");
                    if (!has_in || v < min_in) min_in = v;
                    has_in = 1; got = 1;
                    fm_status = fm_status ? severe_of(fm_status, s) : s;
                }
                if (jnum_ok(mm, "rmse", &v)) {
                    const char* s = v <= 0.03 ? "ok" : (v <= 0.1 ? "warn" : "fail");
                    if (!has_rmse || v > max_rmse) max_rmse = v;
                    has_rmse = 1; got = 1;
                    fm_status = fm_status ? severe_of(fm_status, s) : s;
                }
                if (got) metrics_n++;
                cJSON_Delete(mm);
            }
        }
    }
    S.finalize(q);
    qc->frag_rows += total;
    if (total == 0) {
        if (is_done) {
            check_add(t, "fragments", "扫描片段上传完整性", "fail",
                      "scan_fragments 按 session_id 查询为 0 条，但会话已标记完成，缺少扫描片段记录。", ref);
            issue_add(t, "high", "扫描会话已标记完成但没有任何扫描片段记录",
                      "检查设备上传流程与片段落库，补传扫描片段后重新融合；确认是否为空会话/测试数据");
            qc->frag_fail++;
        } else {
            snprintf(detail, sizeof(detail),
                     "scan_fragments 按 session_id=%s 查询为 0 条，尚无扫描设备上传片段。", sr->id);
            check_add(t, "fragments", "扫描片段上传完整性", "warn", detail, ref);
            issue_add(t, "medium", "扫描会话尚无任何扫描片段上传记录",
                      "请确认扫描设备已加入会话并完整上传片段；如会话已废弃，请关闭/清理该会话");
            qc->frag_partial++;
        }
        return;
    }

    if (n_rejected > 0 || n_conflict > 0 || incomplete > 0) {
        fst = "fail";
        qc->frag_fail++;
    } else if (n_uploading > 0 || n_other > 0 || n_ok < total) {
        fst = "warn";
        qc->frag_partial++;
    } else {
        fst = "ok";
        qc->frag_complete++;
    }
    snprintf(detail, sizeof(detail),
             "scan_fragments 共 %d 条：完成(verified/merged/aligned)=%d，uploading=%d，rejected=%d，conflict=%d，其他=%d；分片未接收完整=%d 条。",
             total, n_ok, n_uploading, n_rejected, n_conflict, n_other, incomplete);
    check_add(t, "fragments", "扫描片段上传完整性", fst, detail, ref);
    if (strcmp(fst, "fail") == 0) {
        issue_add(t, "high", detail,
                  "查看失败片段原因（校验失败/对齐冲突/分片缺失），补传缺失数据或换站位补扫后重新融合");
    } else if (strcmp(fst, "warn") == 0) {
        issue_add(t, "medium", detail, "检查设备网络与上传流程，补传未完成分片后再融合");
    }

    if (metrics_n > 0) {
        snprintf(detail, sizeof(detail),
                 "片段配准指标（%d 个片段）：最小 overlap=%.3f，最小 inlier_ratio=%.3f，最大 rmse=%.4f；阈值：overlap>=0.4/inlier_ratio>=0.5 ok(0.2/0.3 起 warn)；rmse<=0.03 ok(0.03..0.1 warn)。",
                 metrics_n, has_ov ? min_ov : 0.0, has_in ? min_in : 0.0, has_rmse ? max_rmse : 0.0);
        check_add(t, "fragment_metrics", "片段配准质量指标", fm_status ? fm_status : "unknown", detail, ref);
        qc->frag_metrics++;
        if (fm_status && strcmp(fm_status, "ok") != 0) {
            issue_add(t, sev_name_for_status(fm_status), detail,
                      "检查标定与重叠区域，补扫更多重叠视角并在门口/墙角布置锚点，提升配准重叠率与内点率");
        }
    } else {
        check_add(t, "fragment_metrics", "片段配准质量指标", "unknown",
                  "片段 metrics_json 均未记录 overlap/inlier_ratio/rmse 配准指标（不编造）。", ref);
    }
}

static void build_session_targets(QaCtx* qc, SessionRow* sessions, int n, const char* case_id,
                                  int include_fragments, int frag_table_ok, const char* generated_at,
                                  cJSON* targets) {
    int i;
    for (i = 0; i < n; i++) {
        SessionRow* sr = &sessions[i];
        char ref[256];
        char name[320];
        char low[96];
        const char* k;
        char detail[900];
        cJSON* t;
        int is_active, is_done;

        make_ref(ref, sizeof(ref), "scan", sr->id);
        trim_copy(name, sizeof(name), sr->title, 120);
        if (!name[0]) snprintf(name, sizeof(name), "扫描会话 %s", sr->id);

        t = target_new("scan_session", sr->id, name, case_id, ref);
        if (!t) continue;
        qc->session_total++;

        /* session_status */
        k = session_status_kind(sr->status, low, sizeof(low));
        is_active = (strcmp(k, "warn") == 0);
        is_done = (strcmp(k, "ok") == 0);
        if (is_done) {
            qc->session_done++;
            snprintf(detail, sizeof(detail), "scan_sessions.status=%s（已完成/关闭）。",
                     sr->status && sr->status[0] ? sr->status : "(空)");
            check_add(t, "session_status", "扫描会话状态", "ok", detail, ref);
        } else if (is_active) {
            snprintf(detail, sizeof(detail), "scan_sessions.status=%s，会话仍在进行中/未完成融合。",
                     sr->status && sr->status[0] ? sr->status : "(空)");
            check_add(t, "session_status", "扫描会话状态", "warn", detail, ref);
            issue_add(t, "medium", detail,
                      "确认现场扫描是否已结束：已结束请触发融合/关闭会话；未结束请补扫缺失区域后再融合");
        } else if (strcmp(k, "fail") == 0) {
            snprintf(detail, sizeof(detail), "scan_sessions.status=%s，会话失败/中止/取消。",
                     sr->status && sr->status[0] ? sr->status : "(空)");
            check_add(t, "session_status", "扫描会话状态", "fail", detail, ref);
            issue_add(t, "high", detail, "查看扫描/融合错误日志，重新创建会话并补扫现场");
        } else {
            snprintf(detail, sizeof(detail), "scan_sessions.status=%s（未识别状态值）。",
                     sr->status && sr->status[0] ? sr->status : "(空)");
            check_add(t, "session_status", "扫描会话状态", "unknown", detail, ref);
        }

        /* join_expiry */
        {
            char ex[32];
            if (!has_text(sr->join_expires)) {
                check_add(t, "join_expiry", "加入码有效期", "unknown",
                          "scan_sessions.join_expires_at 为空，未记录加入码有效期。", ref);
            } else if (!norm_dt(sr->join_expires, ex, sizeof(ex))) {
                snprintf(detail, sizeof(detail), "join_expires_at=%s 格式无法解析。", sr->join_expires);
                check_add(t, "join_expiry", "加入码有效期", "unknown", detail, ref);
            } else if (is_active && strcmp(ex, generated_at) < 0) {
                qc->expired_open++;
                snprintf(detail, sizeof(detail),
                         "会话仍为 %s（进行中），但加入码已于 %s 过期（当前 %s）。",
                         sr->status && sr->status[0] ? sr->status : "(空)", ex, generated_at);
                check_add(t, "join_expiry", "加入码有效期", "warn", detail, ref);
                issue_add(t, "medium", detail,
                          "若扫描已结束请关闭/融合会话；若需继续扫描请重新创建扫描会话并让设备重新加入，补扫缺失区域");
            } else if (is_active) {
                snprintf(detail, sizeof(detail), "加入码有效期至 %s（当前 %s，尚未过期）。", ex, generated_at);
                check_add(t, "join_expiry", "加入码有效期", "ok", detail, ref);
            } else {
                snprintf(detail, sizeof(detail), "加入码有效期至 %s；会话状态为 %s。",
                         ex, sr->status && sr->status[0] ? sr->status : "(空)");
                check_add(t, "join_expiry", "加入码有效期", "ok", detail, ref);
            }
        }

        /* world_frame */
        {
            cJSON* wf = NULL;
            int parsed = 0, empty_obj = 0;
            if (has_text(sr->wf)) wf = cJSON_Parse(sr->wf);
            if (wf && cJSON_IsObject(wf)) {
                parsed = 1;
                empty_obj = (count_object_keys(wf, NULL, 0) == 0);
            }
            if (!has_text(sr->wf)) {
                check_add(t, "world_frame", "世界坐标系", "warn",
                          "world_frame_json 为空，尚未建立世界坐标系。", ref);
                issue_add(t, "medium", "扫描会话尚未建立世界坐标系（world_frame_json 为空）",
                          "重扫时先设定世界坐标系（地面/墙角基准与朝向）并写入 world_frame，再继续扫描与融合");
            } else if (!wf) {
                char clipv[160];
                clip_utf8(clipv, sizeof(clipv), sr->wf, 140);
                snprintf(detail, sizeof(detail), "world_frame_json 不是合法 JSON：%s", clipv);
                check_add(t, "world_frame", "世界坐标系", "fail", detail, ref);
                issue_add(t, "medium", detail, "修复或重新录入世界坐标系 JSON（world_frame），再重新融合");
            } else if (empty_obj) {
                char clipv[160];
                clip_utf8(clipv, sizeof(clipv), sr->wf, 140);
                snprintf(detail, sizeof(detail), "world_frame_json=%s 为空对象，尚未建立世界坐标系。", clipv);
                check_add(t, "world_frame", "世界坐标系", "warn", detail, ref);
                issue_add(t, "medium", "扫描会话尚未建立世界坐标系（world_frame_json 为空对象）",
                          "重扫时先设定世界坐标系（地面/墙角基准与朝向）并写入 world_frame，再继续扫描与融合");
            } else {
                char keys[240];
                count_object_keys(wf, keys, sizeof(keys));
                qc->session_frame_ok++;
                snprintf(detail, sizeof(detail), "world_frame_json 已建立（键：%s）。", keys);
                check_add(t, "world_frame", "世界坐标系", "ok", detail, ref);
            }
            if (wf) cJSON_Delete(wf);
            (void)parsed;
        }

        /* anchors */
        {
            cJSON* an = NULL;
            if (!has_text(sr->anchors)) {
                check_add(t, "anchors", "锚点标记", "warn",
                          "anchors_json 为空，未设置锚点。", ref);
                issue_add(t, "medium", "扫描会话未设置锚点（anchors_json 为空）",
                          "重扫时在门口/四角/墙地交界处放置至少 2 个可识别锚点或标尺标记，并补拍/补扫覆盖锚点区域");
            } else {
                an = cJSON_Parse(sr->anchors);
                if (!an) {
                    char clipv[160];
                    clip_utf8(clipv, sizeof(clipv), sr->anchors, 140);
                    snprintf(detail, sizeof(detail), "anchors_json 不是合法 JSON：%s", clipv);
                    check_add(t, "anchors", "锚点标记", "fail", detail, ref);
                    issue_add(t, "medium", detail, "修复或重新录入锚点 JSON（anchors），再重新融合");
                } else if (cJSON_IsArray(an)) {
                    int ac = cJSON_GetArraySize(an);
                    if (ac == 0) {
                        char clipv[120];
                        clip_utf8(clipv, sizeof(clipv), sr->anchors, 100);
                        snprintf(detail, sizeof(detail), "anchors_json=%s 为空数组，未设置锚点。", clipv);
                        check_add(t, "anchors", "锚点标记", "warn", detail, ref);
                        issue_add(t, "medium", "扫描会话未设置锚点（anchors_json 为空数组）",
                                  "重扫时在门口/四角/墙地交界处放置至少 2 个可识别锚点或标尺标记，并补拍/补扫覆盖锚点区域");
                    } else if (ac == 1) {
                        snprintf(detail, sizeof(detail), "anchors_json 仅有 1 个锚点，难以稳定对齐（建议 >=2 个）。");
                        check_add(t, "anchors", "锚点标记", "warn", detail, ref);
                        issue_add(t, "medium", "扫描会话仅有 1 个锚点，难以稳定对齐",
                                  "在门口/墙角/地面补充第 2 个及以上可识别锚点或标尺标记，补拍/补扫覆盖锚点区域后重新融合");
                    } else {
                        qc->session_anchor_ok++;
                        snprintf(detail, sizeof(detail), "anchors_json 共 %d 个锚点（>=2，满足对齐需要）。", ac);
                        check_add(t, "anchors", "锚点标记", "ok", detail, ref);
                    }
                } else if (cJSON_IsObject(an)) {
                    cJSON* aa = obj_get(an, "anchors");
                    if (aa && cJSON_IsArray(aa)) {
                        int ac = cJSON_GetArraySize(aa);
                        snprintf(detail, sizeof(detail), "anchors 对象内 anchors 数组共 %d 个锚点。", ac);
                        if (ac >= 2) {
                            qc->session_anchor_ok++;
                            check_add(t, "anchors", "锚点标记", "ok", detail, ref);
                        } else {
                            check_add(t, "anchors", "锚点标记", "warn", detail, ref);
                            issue_add(t, "medium", "扫描会话锚点不足 2 个",
                                      "在门口/墙角/地面补充锚点或标尺标记，补拍/补扫覆盖锚点区域后重新融合");
                        }
                    } else {
                        check_add(t, "anchors", "锚点标记", "unknown",
                                  "anchors_json 为非数组对象且未找到 anchors 数组，无法统计锚点数（不推断）。", ref);
                    }
                } else {
                    check_add(t, "anchors", "锚点标记", "unknown",
                              "anchors_json 类型无法识别（非数组/对象），无法统计锚点数。", ref);
                }
                if (an) cJSON_Delete(an);
            }
        }

        /* merge_result */
        if (!has_text(sr->result_json)) {
            if (is_done) {
                check_add(t, "merge_result", "融合结果", "fail",
                          "会话状态为 done 但 result_json 为空，融合结果缺失。", ref);
                issue_add(t, "high", "扫描会话已完成但 result_json 为空，缺少融合结果",
                          "重新执行扫描融合并检查 merge 日志，确认融合输出已写入 result_json");
            } else {
                check_add(t, "merge_result", "融合结果", "warn",
                          "result_json 为空，尚未生成融合结果。", ref);
                issue_add(t, "medium", "扫描会话尚未生成融合结果（result_json 为空）",
                          "待扫描设备上传完整片段后执行融合（merge），并核对融合结果与 model 输出");
            }
        } else {
            cJSON* rj = cJSON_Parse(sr->result_json);
            if (!rj) {
                char clipv[160];
                clip_utf8(clipv, sizeof(clipv), sr->result_json, 140);
                snprintf(detail, sizeof(detail), "result_json 不是合法 JSON：%s", clipv);
                check_add(t, "merge_result", "融合结果", "fail", detail, ref);
                issue_add(t, "medium", detail, "检查融合流程输出并修复/重新生成 result_json");
            } else {
                char keys[240];
                count_object_keys(rj, keys, sizeof(keys));
                snprintf(detail, sizeof(detail), "result_json 已填充（%d 字节，键：%s）。",
                         (int)strlen(sr->result_json), keys);
                check_add(t, "merge_result", "融合结果", "ok", detail, ref);
                cJSON_Delete(rj);
            }
        }

        /* merge_rev */
        if (sr->merge_rev > 0) {
            snprintf(detail, sizeof(detail), "merge_rev=%d，已执行融合并记录版本。", sr->merge_rev);
            check_add(t, "merge_rev", "融合版本", "ok", detail, ref);
        } else if (is_done) {
            check_add(t, "merge_rev", "融合版本", "warn",
                      "merge_rev=0，但会话状态为 done，融合版本缺失。", ref);
            issue_add(t, "low", "会话已完成但 merge_rev=0，未记录融合版本",
                      "重新执行融合以生成 merge_rev 与融合结果，便于版本追溯");
        } else {
            check_add(t, "merge_rev", "融合版本", "unknown",
                      "merge_rev=0，尚未融合（会话未完成）。", ref);
        }

        /* fragments */
        if (!include_fragments) {
            check_add(t, "fragments", "扫描片段上传完整性", "unknown",
                      "options.include_fragments=false，已按请求跳过 scan_fragments 检查。", ref);
        } else {
            session_fragment_checks(sr, ref, t, qc, k, frag_table_ok);
        }

        cJSON_AddItemToArray(targets, t);
    }
}

/* ================= photo_recon (photo3d_jobs) ================= */
static void build_photo_targets(QaCtx* qc, PhotoRow* rows, int n, const char* case_id,
                                cJSON* targets) {
    int i;
    for (i = 0; i < n; i++) {
        PhotoRow* pr = &rows[i];
        char ref[256];
        char name[320];
        char low[96];
        const char* k;
        char detail[900];
        cJSON* t;

        make_ref(ref, sizeof(ref), "photo3d", pr->id);
        trim_copy(name, sizeof(name), pr->title, 120);
        if (!name[0]) snprintf(name, sizeof(name), "照片重建任务 %s", pr->id);

        t = target_new("photo_recon", pr->id, name, case_id, ref);
        if (!t) continue;
        qc->photo_total++;

        k = job_status_kind(pr->status, low, sizeof(low));
        if (strcmp(k, "ok") == 0) {
            qc->photo_ok++;
            snprintf(detail, sizeof(detail), "photo3d_jobs.status=%s，stage=%s，mode=%s，任务完成。",
                     pr->status && pr->status[0] ? pr->status : "(空)",
                     has_text(pr->stage) ? pr->stage : "(空)",
                     has_text(pr->mode) ? pr->mode : "(空)");
            check_add(t, "job_status", "照片重建任务状态", "ok", detail, ref);
        } else if (strcmp(k, "fail") == 0) {
            snprintf(detail, sizeof(detail), "photo3d_jobs.status=%s。%s%s",
                     pr->status && pr->status[0] ? pr->status : "(空)",
                     has_text(pr->error) ? "error=" : "", has_text(pr->error) ? pr->error : "");
            check_add(t, "job_status", "照片重建任务状态", "fail", detail, ref);
            issue_add(t, "high", detail, "查看照片重建错误信息并重试；检查照片清晰度与重叠度后补拍并重新提交");
        } else if (strcmp(k, "warn") == 0) {
            snprintf(detail, sizeof(detail),
                     "photo3d_jobs.status=%s，stage=%s，progress=%s，任务仍在进行中。",
                     pr->status && pr->status[0] ? pr->status : "(空)",
                     has_text(pr->stage) ? pr->stage : "(空)",
                     has_text(pr->progress) ? pr->progress : "(空)");
            check_add(t, "job_status", "照片重建任务状态", "warn", detail, ref);
            issue_add(t, "medium", detail, "等待照片重建任务完成后再质检");
        } else {
            snprintf(detail, sizeof(detail), "photo3d_jobs.status=%s（未识别状态值）。%s%s",
                     pr->status && pr->status[0] ? pr->status : "(空)",
                     has_text(pr->error) ? "error=" : "", has_text(pr->error) ? pr->error : "");
            check_add(t, "job_status", "照片重建任务状态", "unknown", detail, ref);
        }

        /* result_json */
        if (!has_text(pr->result_json)) {
            if (strcmp(k, "ok") == 0) {
                check_add(t, "result_result", "照片重建结果 JSON", "fail",
                          "任务状态为成功但 result_json 为空，结果缺失。", ref);
                issue_add(t, "high", "照片重建任务成功但 result_json 为空",
                          "检查重建输出与落库流程，重新导出模型并写入 result_json");
            } else {
                check_add(t, "result_result", "照片重建结果 JSON", "warn",
                          "result_json 为空，任务尚未产出结果。", ref);
            }
            check_add(t, "result_artifact", "照片重建结果产物", "unknown",
                      "result_json 为空，无法检查 model_path/ply/glb 产物字段。", ref);
            check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "unknown",
                      "result_json 为空，无质量指标可评估（不编造）。", ref);
        } else {
            cJSON* rj = cJSON_Parse(pr->result_json);
            if (!rj || !cJSON_IsObject(rj)) {
                char clipv[160];
                clip_utf8(clipv, sizeof(clipv), pr->result_json, 140);
                snprintf(detail, sizeof(detail), "result_json 不是合法 JSON 对象：%s", clipv);
                check_add(t, "result_result", "照片重建结果 JSON", "fail", detail, ref);
                issue_add(t, "medium", detail, "修复或重新生成 photo3d_jobs.result_json");
                check_add(t, "result_artifact", "照片重建结果产物", "unknown",
                          "result_json 无法解析，无法检查产物字段。", ref);
                check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "unknown",
                          "result_json 无法解析，无质量指标可评估（不编造）。", ref);
            } else {
                char keys[240];
                const char* mp = jstr(rj, "model_path");
                const char* ply = jstr(rj, "ply");
                const char* glb = jstr(rj, "glb");
                int got;
                count_object_keys(rj, keys, sizeof(keys));
                snprintf(detail, sizeof(detail), "result_json 已填充（%d 字节，键：%s）。",
                         (int)strlen(pr->result_json), keys);
                check_add(t, "result_result", "照片重建结果 JSON", "ok", detail, ref);
                if (has_text(mp) || has_text(ply) || has_text(glb)) {
                    snprintf(detail, sizeof(detail),
                             "产物字段：model_path=%s；ply=%s；glb=%s（落库声明路径，未校验文件存在与可读性）",
                             has_text(mp) ? mp : "(空)", has_text(ply) ? ply : "(空)",
                             has_text(glb) ? glb : "(空)");
                    check_add(t, "result_artifact", "照片重建结果产物", "ok", detail, ref);
                } else {
                    check_add(t, "result_artifact", "照片重建结果产物", "unknown",
                              "result_json 已填充但未包含 model_path/ply/glb 字段，无法定位产物（不推断）。", ref);
                }
                got = eval_quality_json(rj, ref, t, "result_json: ", 1);
                if (got == 0) {
                    check_add(t, "quality_metrics", "重建质量指标（PSNR/SSIM/LPIPS等）", "unknown",
                              "result_json 未包含 PSNR/SSIM/LPIPS/视角数等质量指标（不编造）。", ref);
                    issue_add(t, "low", "照片重建结果未记录 PSNR/SSIM/LPIPS 等质量指标，无法量化评估",
                              "建议照片重建输出 PSNR/SSIM/LPIPS 与视角数等指标并写入 result_json");
                }
                cJSON_Delete(rj);
            }
        }

        cJSON_AddItemToArray(targets, t);
    }
}

/* ================= 相关证据 / 入库文件统计 ================= */
static int recon_keyword_match(const char* hay) {
    if (!hay) return 0;
    if (strstr(hay, "三维") || strstr(hay, "重建") || strstr(hay, "点云") ||
        strstr(hay, "照片") || strstr(hay, "扫描") || strstr(hay, "模型")) return 1;
    if (str_icontains(hay, "3dgs") || str_icontains(hay, "3d") ||
        str_icontains(hay, ".ply") || str_icontains(hay, ".glb") ||
        str_icontains(hay, "ply") || str_icontains(hay, "glb")) return 1;
    return 0;
}

static int file_keyword_match(const char* hay) {
    if (!hay) return 0;
    if (strstr(hay, "三维") || strstr(hay, "重建") || strstr(hay, "点云")) return 1;
    if (str_icontains(hay, "3dgs") || str_icontains(hay, ".ply") ||
        str_icontains(hay, ".glb") || str_icontains(hay, "ply") ||
        str_icontains(hay, "glb")) return 1;
    return 0;
}

static void scan_related_evidence(QaCtx* qc, const char* case_id, char* detail, size_t cap,
                                  cJSON* missing, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    int total = 0, matched = 0;
    char codes[420];
    size_t used = 0;
    if (detail && cap) detail[0] = '\0';
    codes[0] = '\0';
    if (!table_exists_locked("evidence")) {
        note_missing(missing, "evidence");
        note_warning(warnings, "evidence 表不存在，已跳过相关三维/照片证据统计。");
        return;
    }
    qc->ev_queried = 1;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(code,''), COALESCE(type,''), COALESCE(description,'') "
            "FROM evidence WHERE case_id=? ORDER BY id", -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 evidence 表失败（查询准备失败）；相关证据统计按未知处理。");
        qc->ev_queried = 0;
        return;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        const char* code = ctext(q, 0);
        const char* type = ctext(q, 1);
        const char* desc = ctext(q, 2);
        char hay[1200];
        snprintf(hay, sizeof(hay), "%s %s", type, desc);
        total++;
        if (recon_keyword_match(hay)) {
            matched++;
            if (used < sizeof(codes) - 60 && has_text(code)) {
                int w = snprintf(codes + used, sizeof(codes) - used, "%s%s", used ? ", " : "", code);
                if (w > 0 && (size_t)w < sizeof(codes) - used) used += (size_t)w;
            }
        }
    }
    S.finalize(q);
    qc->ev_count = matched;
    if (detail && cap) {
        if (matched > 0)
            snprintf(detail, cap,
                     "evidence 共 %d 条，其中类型/描述含三维/重建/3D/点云/照片/扫描的记录 %d 条（%s）。",
                     total, matched, codes[0] ? codes : "无编号");
        else
            snprintf(detail, cap,
                     "evidence 共 %d 条，未发现三维/重建/3D/点云/照片/扫描类相关记录。", total);
    }
}

static void scan_related_ingested(QaCtx* qc, const char* case_id, char* detail, size_t cap,
                                  cJSON* missing, cJSON* warnings) {
    sqlite3_stmt* q = NULL;
    int total = 0, matched = 0, success = 0;
    if (detail && cap) detail[0] = '\0';
    if (!table_exists_locked("ingested_files")) {
        note_missing(missing, "ingested_files");
        note_warning(warnings, "ingested_files 表不存在，已跳过重建文件入库统计。");
        return;
    }
    qc->ing_queried = 1;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(name,''), COALESCE(mime,''), COALESCE(kind,''), "
            "COALESCE(title,''), COALESCE(status,'') FROM ingested_files WHERE case_id=? ORDER BY id",
            -1, &q, NULL) != SQLITE_OK) {
        note_warning(warnings, "读取 ingested_files 表失败（查询准备失败）；重建文件入库统计按未知处理。");
        qc->ing_queried = 0;
        return;
    }
    S.bind_text(q, 1, case_id, -1, SQLITE_TRANSIENT);
    while (S.step(q) == SQLITE_ROW) {
        char hay[900];
        const char* status = ctext(q, 4);
        snprintf(hay, sizeof(hay), "%s %s %s %s", ctext(q, 0), ctext(q, 1), ctext(q, 2), ctext(q, 3));
        total++;
        if (file_keyword_match(hay)) {
            char slow[32];
            matched++;
            copy_lower(slow, sizeof(slow), status);
            if (strcmp(slow, "success") == 0 || strcmp(slow, "done") == 0 || strcmp(slow, "ok") == 0) success++;
        }
    }
    S.finalize(q);
    qc->ing_count = matched;
    qc->ing_ok = success;
    if (detail && cap) {
        snprintf(detail, cap,
                 "ingested_files 共 %d 个，其中重建/模型相关文件 %d 个（导入成功 %d 个）。",
                 total, matched, success);
    }
}

/* ================= 汇总：target 状态 / stats / checklist / 建议 / 综述 ================= */
static cJSON* finalize_targets(cJSON* targets, char* overall, size_t overall_cap,
                               int* out_tc, int* out_issue_total) {
    int i, ok = 0, warn = 0, fail = 0, unknown = 0;
    int any_fail = 0, any_warn = 0, all_ok = 1;
    int tc = cJSON_GetArraySize(targets);
    int issue_total = 0;
    cJSON* st;
    for (i = 0; i < tc; i++) {
        cJSON* t = cJSON_GetArrayItem(targets, i);
        cJSON* checks = obj_get(t, "checks");
        cJSON* issues = obj_get(t, "issues");
        int cok = 0, cwarn = 0, cfail = 0, cunk = 0, ct = 0, j;
        const char* worst = "unknown";
        int score = 0;
        if (issues && cJSON_IsArray(issues)) issue_total += cJSON_GetArraySize(issues);
        if (checks && cJSON_IsArray(checks)) {
            ct = cJSON_GetArraySize(checks);
            for (j = 0; j < ct; j++) {
                cJSON* c = cJSON_GetArrayItem(checks, j);
                const char* s = jstr(c, "status");
                if (strcmp(s, "ok") == 0) cok++;
                else if (strcmp(s, "warn") == 0) cwarn++;
                else if (strcmp(s, "fail") == 0) cfail++;
                else cunk++;
            }
        }
        if (cfail > 0) worst = "fail";
        else if (cwarn > 0) worst = "warn";
        else if (ct > 0 && cok == ct) worst = "ok";
        else worst = "unknown";
        if (ct > 0) score = (int)((100.0 * (double)cok / (double)ct) + 0.5);
        cJSON_ReplaceItemInObjectCaseSensitive(t, "status", cJSON_CreateString(worst));
        cJSON_ReplaceItemInObjectCaseSensitive(t, "score", cJSON_CreateNumber(score));
        ok += cok; warn += cwarn; fail += cfail; unknown += cunk;
        if (strcmp(worst, "fail") == 0) any_fail = 1;
        if (strcmp(worst, "warn") == 0) any_warn = 1;
        if (strcmp(worst, "ok") != 0) all_ok = 0;
    }
    if (tc == 0) snprintf(overall, overall_cap, "unknown");
    else if (any_fail) snprintf(overall, overall_cap, "fail");
    else if (any_warn) snprintf(overall, overall_cap, "warn");
    else if (all_ok) snprintf(overall, overall_cap, "ok");
    else snprintf(overall, overall_cap, "unknown");

    st = cJSON_CreateObject();
    if (st) {
        cJSON_AddNumberToObject(st, "ok", ok);
        cJSON_AddNumberToObject(st, "warn", warn);
        cJSON_AddNumberToObject(st, "fail", fail);
        cJSON_AddNumberToObject(st, "unknown", unknown);
    }
    if (out_tc) *out_tc = tc;
    if (out_issue_total) *out_issue_total = issue_total;
    return st;
}

static void checklist_add(cJSON* arr, const char* item, int tri, const char* detail) {
    cJSON* o;
    if (!arr) return;
    o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "item", item);
    if (tri < 0) cJSON_AddNullToObject(o, "ok");
    else cJSON_AddBoolToObject(o, "ok", tri ? 1 : 0);
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddItemToArray(arr, o);
}

static void build_checklist(QaCtx* qc, int target_count, int include_fragments, int frag_table_ok,
                            int any_table_queried, const char* ev_detail, const char* ing_detail,
                            cJSON* checklist) {
    char d[900];

    if (!any_table_queried)
        checklist_add(checklist, "本案存在现场重建数据（任务/模型/扫描会话/照片重建）", -1,
                      "重建相关数据表均不存在或无法读取，未发现可检查的重建数据。");
    else {
        snprintf(d, sizeof(d), "recon_jobs=%d 条，scene_models=%d 条，scan_sessions=%d 条，photo3d_jobs=%d 条（本次共生成 %d 个质检目标）。",
                 qc->job_total, qc->model_total, qc->session_total, qc->photo_total, target_count);
        checklist_add(checklist, "本案存在现场重建数据（任务/模型/扫描会话/照片重建）", target_count > 0 ? 1 : 0, d);
    }

    if (!qc->job_queried || qc->job_total == 0)
        checklist_add(checklist, "重建任务执行成功", -1,
                      qc->job_queried ? "无 recon_jobs 记录，无法评估重建任务状态。" : "recon_jobs 表不存在，无法评估。");
    else {
        snprintf(d, sizeof(d), "recon_jobs 共 %d 条：成功 %d、失败 %d、进行中 %d、未知/其他 %d。",
                 qc->job_total, qc->job_ok, qc->job_fail, qc->job_running, qc->job_other);
        checklist_add(checklist, "重建任务执行成功",
                      (qc->job_fail == 0 && qc->job_running == 0 && qc->job_other == 0) ? 1 : 0, d);
    }

    if (!qc->model_queried || qc->model_total == 0)
        checklist_add(checklist, "场景模型真实尺寸完整（比例尺可用）", -1,
                      qc->model_queried ? "无 scene_models 记录，无法评估真实尺寸。" : "scene_models 表不存在，无法评估。");
    else {
        snprintf(d, sizeof(d), "scene_models 共 %d 个：真实尺寸/比例尺检查通过 %d 个，缺失或异常 %d 个。",
                 qc->model_total, qc->model_dim_ok, qc->model_dim_bad);
        checklist_add(checklist, "场景模型真实尺寸完整（比例尺可用）", qc->model_dim_bad == 0 ? 1 : 0, d);
    }

    if (!qc->session_queried || qc->session_total == 0)
        checklist_add(checklist, "扫描会话已建立世界坐标系与锚点", -1,
                      qc->session_queried ? "无 scan_sessions 记录，无法评估。" : "scan_sessions 表不存在，无法评估。");
    else {
        snprintf(d, sizeof(d), "scan_sessions 共 %d 个：世界坐标系完整 %d 个，锚点(>=2)完整 %d 个。",
                 qc->session_total, qc->session_frame_ok, qc->session_anchor_ok);
        checklist_add(checklist, "扫描会话已建立世界坐标系与锚点",
                      (qc->session_frame_ok == qc->session_total && qc->session_anchor_ok == qc->session_total) ? 1 : 0, d);
    }

    if (!include_fragments)
        checklist_add(checklist, "扫描碎片上传完整", -1, "options.include_fragments=false，已按请求跳过扫描片段检查。");
    else if (!frag_table_ok)
        checklist_add(checklist, "扫描碎片上传完整", -1, "scan_fragments 表不存在，无法评估片段上传情况。");
    else if (qc->session_total == 0)
        checklist_add(checklist, "扫描碎片上传完整", -1, "本案无 scan_sessions 记录，无法关联扫描片段。");
    else if (qc->frag_rows == 0)
        checklist_add(checklist, "扫描碎片上传完整", 0, "本案存在扫描会话但 scan_fragments 共 0 条（按会话关联查询），尚无切片上传。");
    else {
        snprintf(d, sizeof(d), "scan_fragments 共 %d 条：完整通过 %d、失败/冲突 %d、未完成 %d。",
                 qc->frag_rows, qc->frag_complete, qc->frag_fail, qc->frag_partial);
        checklist_add(checklist, "扫描碎片上传完整",
                      (qc->frag_fail == 0 && qc->frag_partial == 0 && qc->frag_complete == qc->frag_rows) ? 1 : 0, d);
    }

    {
        int quant = qc->job_vertex_metrics + qc->job_quality_metrics + qc->model_quality_metrics + qc->frag_metrics;
        if (target_count == 0)
            checklist_add(checklist, "存在可量化的重建质量指标（点数/PSNR/配准指标等）", -1,
                          "无重建目标，无法评估质量指标。");
        else {
            snprintf(d, sizeof(d),
                     "任务顶点数指标 %d 条、任务 PSNR/SSIM/覆盖率等指标 %d 条、模型 metadata 质量指标 %d 个、片段配准指标 %d 个。",
                     qc->job_vertex_metrics, qc->job_quality_metrics, qc->model_quality_metrics, qc->frag_metrics);
            checklist_add(checklist, "存在可量化的重建质量指标（点数/PSNR/配准指标等）", quant > 0 ? 1 : 0, d);
        }
    }

    if (!qc->ev_queried)
        checklist_add(checklist, "相关三维/照片重建证据已入库（evidence）", -1,
                      "evidence 表不存在或查询失败，无法统计。");
    else
        checklist_add(checklist, "相关三维/照片重建证据已入库（evidence）", qc->ev_count > 0 ? 1 : 0,
                      ev_detail && ev_detail[0] ? ev_detail : "未统计到相关证据。");

    if (!qc->ing_queried)
        checklist_add(checklist, "相关重建模型文件已入库（ingested_files）", -1,
                      "ingested_files 表不存在或查询失败，无法统计。");
    else
        checklist_add(checklist, "相关重建模型文件已入库（ingested_files）", qc->ing_count > 0 ? 1 : 0,
                      ing_detail && ing_detail[0] ? ing_detail : "未统计到相关入库文件。");
}

static void build_global_suggestions(cJSON* targets, cJSON* out, QaCtx* qc,
                                     int target_count, int issue_total) {
    int i, tc = cJSON_GetArraySize(targets);
    for (i = 0; i < tc; i++) {
        cJSON* t = cJSON_GetArrayItem(targets, i);
        cJSON* sg = obj_get(t, "suggestions");
        cJSON* it;
        if (!sg || !cJSON_IsArray(sg)) continue;
        for (it = sg->child; it; it = it->next) {
            if (cJSON_IsString(it) && it->valuestring) sugg_push(out, it->valuestring);
        }
    }
    if (qc->job_dup > 0) {
        char b[320];
        snprintf(b, sizeof(b),
                 "检测到 %d 个同源重复重建任务（共享 provider_job_id/sha256）：建议清理/停用重复任务，明确最终采用的模型版本，避免证据版本混淆。",
                 qc->job_dup);
        sugg_push(out, b);
    }
    if (qc->expired_open > 0) {
        char b[320];
        snprintf(b, sizeof(b),
                 "存在 %d 个仍为进行中（open）且加入码已过期的扫描会话：请关闭/融合或重新创建会话补扫，避免残留无效会话。",
                 qc->expired_open);
        sugg_push(out, b);
    }
    if (target_count == 0) {
        sugg_push(out, "本案暂无重建数据：如需现场重建，请先完成三维扫描上传并触发重建，或补拍带卷尺/标尺的现场照片后重新质检。");
    } else {
        if (issue_total == 0)
            sugg_push(out, "确定性检查未发现明显缺口：仍建议在三维查看器与现场核对模型比例、空洞与尺寸精度。");
        if (qc->job_quality_metrics == 0 && qc->model_quality_metrics == 0 && qc->frag_metrics == 0)
            sugg_push(out, "目前仅有顶点数/文件大小等基础指标：建议后续重建流程记录 PSNR/SSIM/LPIPS 或覆盖率等质量指标，便于量化质检对比。");
    }
}

static void build_summary(char* out, size_t cap, const CaseInfo* ci, QaCtx* qc,
                          int target_count, cJSON* stats, cJSON* suggestions, const char* overall) {
    int ok = 0, warn = 0, fail = 0, unknown = 0;
    size_t used = 0;
    double v;
    if (stats) {
        if (jnum_ok(stats, "ok", &v)) ok = (int)v;
        if (jnum_ok(stats, "warn", &v)) warn = (int)v;
        if (jnum_ok(stats, "fail", &v)) fail = (int)v;
        if (jnum_ok(stats, "unknown", &v)) unknown = (int)v;
    }
    snprintf(out, cap,
             "案件 %s（%s，%s）现场重建质检：共检查 %d 个目标（重建任务 %d、场景模型 %d、扫描会话 %d、照片重建 %d），检查项 %d 个：通过 %d、警告 %d、失败 %d、未知 %d，总体状态 %s。",
             ci->case_no[0] ? ci->case_no : ci->id,
             ci->title[0] ? ci->title : "(无标题)",
             ci->id,
             target_count, qc->job_total, qc->model_total, qc->session_total, qc->photo_total,
             ok + warn + fail + unknown, ok, warn, fail, unknown, overall ? overall : "unknown");
    used = strlen(out);
    if (target_count == 0) {
        snprintf(out + used, cap > used ? cap - used : 0,
                 "本案暂无 recon_jobs/scene_models/scan_sessions/photo3d_jobs 记录，无法评估重建质量；如已开展现场重建请确认数据是否入库。");
        used = strlen(out);
    } else {
        if (qc->job_fail > 0) {
            snprintf(out + used, cap > used ? cap - used : 0, "失败重建任务 %d 个；", qc->job_fail);
            used = strlen(out);
        }
        if (qc->job_running > 0) {
            snprintf(out + used, cap > used ? cap - used : 0, "进行中重建任务 %d 个；", qc->job_running);
            used = strlen(out);
        }
        if (qc->model_dim_bad > 0) {
            snprintf(out + used, cap > used ? cap - used : 0, "真实尺寸缺失或异常的模型 %d/%d 个；",
                     qc->model_dim_bad, qc->model_total);
            used = strlen(out);
        }
        if (qc->session_total > 0) {
            snprintf(out + used, cap > used ? cap - used : 0,
                     "扫描会话世界坐标系完整 %d/%d、锚点完整 %d/%d、片段记录 %d 条（失败/冲突会话项 %d 条）；",
                     qc->session_frame_ok, qc->session_total, qc->session_anchor_ok, qc->session_total,
                     qc->frag_rows, qc->frag_fail);
            used = strlen(out);
        }
        if (qc->job_quality_metrics + qc->model_quality_metrics + qc->frag_metrics == 0) {
            snprintf(out + used, cap > used ? cap - used : 0, "无可量化 PSNR/SSIM/覆盖率等质量指标（仅基础数量/尺寸记录）；");
            used = strlen(out);
        }
    }
    if (suggestions && cJSON_IsArray(suggestions) && cJSON_GetArraySize(suggestions) > 0) {
        snprintf(out + used, cap > used ? cap - used : 0, "已生成 %d 条补拍/补录建议。",
                 cJSON_GetArraySize(suggestions));
        used = strlen(out);
    }
    snprintf(out + used, cap > used ? cap - used : 0,
             "本结果为规则式辅助质检，实际重建效果、比例尺与尺寸精度须在三维查看器及现场人工核对。");
}

/* ================= 可选 AI 补充建议 ================= */
static const char* SYS_PROMPT =
    "你是现场三维重建质检助手。只依据用户给出的确定性检查结果做中文归纳，不编造任何指标、数值、文件路径或证据编号。"
    "请严格输出一个 JSON 对象：{\"summary\":\"不超过300字的中文总结\","
    "\"suggestions\":[\"可执行的补拍/补录建议，最多6条\"],\"notes\":[\"需人工核对事项，最多4条\"]}。"
    "只输出 JSON，不要 markdown 代码块或任何额外文字。";

static void aiout_init(AiOut* ao) {
    memset(ao, 0, sizeof(*ao));
    ao->suggestions = cJSON_CreateArray();
    ao->notes = cJSON_CreateArray();
}

static void aiout_free(AiOut* ao) {
    if (!ao) return;
    if (ao->suggestions) cJSON_Delete(ao->suggestions);
    if (ao->notes) cJSON_Delete(ao->notes);
    ao->suggestions = NULL;
    ao->notes = NULL;
}

static void build_ai_prompt(StrBuf* sb, const CaseInfo* ci, cJSON* targets, cJSON* stats,
                            cJSON* suggestions, const char* overall, int compact) {
    int i, tc = cJSON_GetArraySize(targets);
    size_t limit = compact ? 9000 : 16000;
    strbuf_addf(sb, "案件：%s（案号 %s，标题 %s）\n", ci->id,
                ci->case_no[0] ? ci->case_no : "(无)", ci->title[0] ? ci->title : "(无)");
    strbuf_addf(sb, "总体状态：%s\n", overall ? overall : "unknown");
    if (stats) {
        double ok = 0, warn = 0, fail = 0, unk = 0, v;
        if (jnum_ok(stats, "ok", &v)) ok = v;
        if (jnum_ok(stats, "warn", &v)) warn = v;
        if (jnum_ok(stats, "fail", &v)) fail = v;
        if (jnum_ok(stats, "unknown", &v)) unk = v;
        strbuf_addf(sb, "检查项：通过 %.0f、警告 %.0f、失败 %.0f、未知 %.0f\n", ok, warn, fail, unk);
    }
    strbuf_add(sb, "各目标确定性检查结果（仅可引用以下真实数据，不得编造）：\n");
    for (i = 0; i < tc; i++) {
        cJSON* t = cJSON_GetArrayItem(targets, i);
        cJSON* checks;
        cJSON* issues;
        cJSON* it;
        if (sb->n > limit) { strbuf_add(sb, "（目标过多，已截断）\n"); break; }
        strbuf_addf(sb, "[%d] %s id=%s name=%s status=%s\n", i + 1,
                    jstr(t, "type"), jstr(t, "id"), jstr(t, "name"), jstr(t, "status"));
        checks = obj_get(t, "checks");
        if (checks && cJSON_IsArray(checks)) {
            int k, n = cJSON_GetArraySize(checks);
            for (k = 0; k < n; k++) {
                cJSON* c = cJSON_GetArrayItem(checks, k);
                if (sb->n > limit) break;
                strbuf_addf(sb, "  - [%s] %s：%s\n", jstr(c, "status"), jstr(c, "item"), jstr(c, "detail"));
            }
        }
        issues = obj_get(t, "issues");
        if (issues && cJSON_IsArray(issues)) {
            for (it = issues->child; it; it = it->next) {
                if (sb->n > limit) break;
                strbuf_addf(sb, "  问题[%s]：%s -> %s\n", jstr(it, "severity"), jstr(it, "detail"), jstr(it, "suggestion"));
            }
        }
    }
    if (suggestions && cJSON_IsArray(suggestions)) {
        cJSON* it;
        strbuf_add(sb, "确定性建议汇总：\n");
        for (it = suggestions->child; it; it = it->next) {
            if (sb->n > limit) break;
            if (cJSON_IsString(it) && it->valuestring) strbuf_addf(sb, "- %s\n", it->valuestring);
        }
    }
    strbuf_add(sb, "请输出 JSON：{\"summary\":\"...\",\"suggestions\":[\"...\"],\"notes\":[\"...\"]}"
                   "（只可依据上方真实检查结果补充可执行的补拍/补录建议，不得编造指标或编号）。\n");
}

static int ai_parse_output(const char* text, AiOut* ao, char* snip, size_t snip_cap) {
    const char* p;
    const char* last = NULL;
    char* cut;
    cJSON* r;
    cJSON* js;
    cJSON* arr;
    int n = 0;
    if (snip && snip_cap) snip[0] = '\0';
    if (!text || !text[0]) return 0;
    p = strchr(text, '{');
    last = strrchr(text, '}');
    if (!p || !last || last <= p) {
        if (snip && snip_cap) clip_utf8(snip, snip_cap, text, 200);
        return 0;
    }
    cut = (char*)malloc((size_t)(last - p) + 2);
    if (!cut) return 0;
    memcpy(cut, p, (size_t)(last - p) + 1);
    cut[last - p + 1] = '\0';
    r = cJSON_Parse(cut);
    free(cut);
    if (!r || !cJSON_IsObject(r)) {
        if (r) cJSON_Delete(r);
        if (snip && snip_cap) clip_utf8(snip, snip_cap, text, 200);
        return 0;
    }
    js = obj_get(r, "summary");
    if (js && cJSON_IsString(js) && js->valuestring)
        trim_copy(ao->summary, sizeof(ao->summary), js->valuestring, AI_SUMMARY_CAP);
    arr = obj_get(r, "suggestions");
    if (arr && cJSON_IsArray(arr)) {
        cJSON* it;
        for (it = arr->child; it; it = it->next) {
            char buf[AI_ITEM_CAP + 8];
            if (n >= MAX_AI_SUGG) break;
            if (cJSON_IsString(it) && it->valuestring && trim_copy(buf, sizeof(buf), it->valuestring, AI_ITEM_CAP)) {
                cJSON_AddItemToArray(ao->suggestions, cJSON_CreateString(buf));
                n++;
                ao->items++;
            }
        }
    }
    arr = obj_get(r, "notes");
    if (arr && cJSON_IsArray(arr)) {
        cJSON* it;
        int m = 0;
        for (it = arr->child; it; it = it->next) {
            char buf[AI_ITEM_CAP + 8];
            if (m >= MAX_AI_NOTES) break;
            if (cJSON_IsString(it) && it->valuestring && trim_copy(buf, sizeof(buf), it->valuestring, AI_ITEM_CAP)) {
                cJSON_AddItemToArray(ao->notes, cJSON_CreateString(buf));
                m++;
                ao->items++;
            }
        }
    }
    cJSON_Delete(r);
    if (ao->summary[0] || ao->items > 0) return 1;
    if (snip && snip_cap) clip_utf8(snip, snip_cap, text, 200);
    return 0;
}

/* ================= 入口 ================= */
char* XzReconQa(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jopts = NULL;
    cJSON* ju = NULL;
    cJSON* jinc = NULL;
    cJSON* targets = NULL;
    cJSON* checklist = NULL;
    cJSON* missing = NULL;
    cJSON* warnings = NULL;
    cJSON* stats = NULL;
    cJSON* suggestions = NULL;
    cJSON* ai_sugg_out = NULL;
    cJSON* ai_notes_out = NULL;
    cJSON* out = NULL;
    sqlite3_stmt* q = NULL;
    CaseInfo ci;
    QaCtx qc;
    char case_in[160];
    char generated_at[48];
    char overall[24];
    char summary[2400];
    char ai_error[800];
    char ai_error_code[48];
    char ai_summary[AI_SUMMARY_CAP + 16];
    char ev_detail[600];
    char ing_detail[600];
    char* result = NULL;
    char* user_prompt = NULL;
    char* model_out = NULL;
    const char* fail_code = NULL;
    char fail_msg[600];
    int use_ai = 0;
    int include_fragments = 1;
    int locked = 0;
    int ai_enhanced = 0;
    int target_count = 0, issue_total = 0;
    int frag_table_ok = 0;
    int any_table_queried = 0;
    JobRow* jobs = NULL;
    int njobs = 0;
    ModelRow* models = NULL;
    int nmodels = 0;
    SessionRow* sessions = NULL;
    int nsessions = 0;
    PhotoRow* photos = NULL;
    int nphotos = 0;

    memset(&ci, 0, sizeof(ci));
    memset(&qc, 0, sizeof(qc));
    if (err && err_cap > 0) err[0] = '\0';
    case_in[0] = '\0';
    generated_at[0] = '\0';
    overall[0] = '\0';
    summary[0] = '\0';
    ai_error[0] = '\0';
    ai_error_code[0] = '\0';
    ai_summary[0] = '\0';
    ev_detail[0] = '\0';
    ing_detail[0] = '\0';
    fail_msg[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("NO_INPUT", "请求体为空：请输入包含 case_id 的 JSON 请求", err, err_cap);
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return err_json("BAD_REQUEST", "请求体不是合法 JSON 对象", err, err_cap);
    }
    jcase = obj_get(root, "case_id");
    if (!jcase || !cJSON_IsString(jcase) || !jcase->valuestring ||
        !trim_copy(case_in, sizeof(case_in), jcase->valuestring, 128)) {
        cJSON_Delete(root);
        return err_json("BAD_REQUEST", "缺少 case_id 字段或内容为空", err, err_cap);
    }
    jopts = obj_get(root, "options");
    if (jopts && !cJSON_IsNull(jopts)) {
        if (!cJSON_IsObject(jopts)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "options 必须是 JSON 对象", err, err_cap);
        }
        ju = obj_get(jopts, "use_ai");
        if (ju) {
            if (cJSON_IsBool(ju)) use_ai = cJSON_IsTrue(ju) ? 1 : 0;
            else if (cJSON_IsNumber(ju) && (ju->valuedouble == 0.0 || ju->valuedouble == 1.0))
                use_ai = ju->valuedouble == 0.0 ? 0 : 1;
            else {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "options.use_ai 必须是布尔值或 0/1", err, err_cap);
            }
        }
        jinc = obj_get(jopts, "include_fragments");
        if (jinc) {
            if (cJSON_IsBool(jinc)) include_fragments = cJSON_IsTrue(jinc) ? 1 : 0;
            else if (cJSON_IsNumber(jinc) && (jinc->valuedouble == 0.0 || jinc->valuedouble == 1.0))
                include_fragments = jinc->valuedouble == 0.0 ? 0 : 1;
            else {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "options.include_fragments 必须是布尔值或 0/1", err, err_cap);
            }
        }
    }
    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取重建质检数据", err, err_cap);
    }

    targets = cJSON_CreateArray();
    checklist = cJSON_CreateArray();
    missing = cJSON_CreateArray();
    warnings = cJSON_CreateArray();
    suggestions = cJSON_CreateArray();
    if (!targets || !checklist || !missing || !warnings || !suggestions) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法初始化重建质检结果。");
        goto done;
    }

    DbLock();
    locked = 1;
    if (!table_exists_locked("cases")) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "数据库缺少 cases 表，无法执行现场重建质检。");
        goto done;
    }
    q = NULL;
    if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(case_no,''), COALESCE(title,'') FROM cases "
            "WHERE id=? OR case_no=? ORDER BY CASE WHEN id=? THEN 0 ELSE 1 END LIMIT 1",
            -1, &q, NULL) != SQLITE_OK) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "cases 表查询失败，无法读取案件信息。");
        goto done;
    }
    S.bind_text(q, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(q, 2, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(q, 3, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(q) != SQLITE_ROW) {
        S.finalize(q);
        q = NULL;
        fail_code = "CASE_NOT_FOUND";
        snprintf(fail_msg, sizeof(fail_msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        goto done;
    }
    trim_copy(ci.id, sizeof(ci.id), ctext(q, 0), 127);
    trim_copy(ci.case_no, sizeof(ci.case_no), ctext(q, 1), 127);
    trim_copy(ci.title, sizeof(ci.title), ctext(q, 2), 300);
    S.finalize(q);
    q = NULL;
    if (!ci.id[0]) {
        fail_code = "DB_ERROR";
        snprintf(fail_msg, sizeof(fail_msg), "案件记录缺少 id，无法继续质检。");
        goto done;
    }
    now_str(generated_at, sizeof(generated_at));

    /* 1) recon_jobs */
    if (table_exists_locked("recon_jobs")) {
        qc.job_queried = 1;
        any_table_queried = 1;
        load_jobs(ci.id, &jobs, &njobs, warnings);
        if (njobs > 0) build_job_targets(&qc, jobs, njobs, ci.id, targets, warnings);
        free_job_rows(jobs, njobs);
        jobs = NULL; njobs = 0;
    } else {
        note_missing(missing, "recon_jobs");
        note_warning(warnings, "recon_jobs 表不存在，已跳过重建任务检查。");
    }

    /* 2) scene_models */
    if (table_exists_locked("scene_models")) {
        qc.model_queried = 1;
        any_table_queried = 1;
        load_models(ci.id, &models, &nmodels, warnings);
        if (nmodels > 0) build_model_targets(&qc, models, nmodels, ci.id, targets);
        free_model_rows(models, nmodels);
        models = NULL; nmodels = 0;
    } else {
        note_missing(missing, "scene_models");
        note_warning(warnings, "scene_models 表不存在，已跳过场景模型检查。");
    }

    /* 3) scan_sessions + scan_fragments */
    frag_table_ok = table_exists_locked("scan_fragments");
    if (!frag_table_ok && include_fragments) {
        note_missing(missing, "scan_fragments");
        note_warning(warnings, "scan_fragments 表不存在，扫描片段检查按 unknown 处理。");
    }
    if (table_exists_locked("scan_sessions")) {
        qc.session_queried = 1;
        any_table_queried = 1;
        load_sessions(ci.id, &sessions, &nsessions, warnings);
        if (nsessions > 0)
            build_session_targets(&qc, sessions, nsessions, ci.id, include_fragments,
                                  frag_table_ok, generated_at, targets);
        free_session_rows(sessions, nsessions);
        sessions = NULL; nsessions = 0;
    } else {
        note_missing(missing, "scan_sessions");
        note_warning(warnings, "scan_sessions 表不存在，已跳过扫描会话检查。");
    }

    /* 4) photo3d_jobs */
    if (table_exists_locked("photo3d_jobs")) {
        qc.photo_queried = 1;
        any_table_queried = 1;
        load_photos(ci.id, &photos, &nphotos, warnings);
        if (nphotos > 0) build_photo_targets(&qc, photos, nphotos, ci.id, targets);
        free_photo_rows(photos, nphotos);
        photos = NULL; nphotos = 0;
    } else {
        note_missing(missing, "photo3d_jobs");
        note_warning(warnings, "photo3d_jobs 表不存在，已跳过照片重建检查。");
    }

    /* 5) 相关证据与入库文件（仅 checklist 统计） */
    scan_related_evidence(&qc, ci.id, ev_detail, sizeof(ev_detail), missing, warnings);
    scan_related_ingested(&qc, ci.id, ing_detail, sizeof(ing_detail), missing, warnings);

    target_count = cJSON_GetArraySize(targets);
    stats = finalize_targets(targets, overall, sizeof(overall), &target_count, &issue_total);
    if (!stats) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法统计重建质检结果。");
        goto done;
    }
    build_checklist(&qc, target_count, include_fragments, frag_table_ok, any_table_queried,
                    ev_detail, ing_detail, checklist);
    build_global_suggestions(targets, suggestions, &qc, target_count, issue_total);
    build_summary(summary, sizeof(summary), &ci, &qc, target_count, stats, suggestions, overall);

    DbUnlock();
    locked = 0;

    /* 可选 AI 补充建议 */
    ai_sugg_out = cJSON_CreateArray();
    ai_notes_out = cJSON_CreateArray();
    if (!ai_sugg_out || !ai_notes_out) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法初始化 AI 结果字段。");
        goto done;
    }
    if (use_ai) {
        if (!AiHasDeepSeek()) {
            snprintf(ai_error_code, sizeof(ai_error_code), "LLM_UNAVAILABLE");
            snprintf(ai_error, sizeof(ai_error),
                     "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型后重试；确定性质检结果不受影响。",
                     ci.id);
        } else {
            int attempt;
            int done_ai = 0;
            for (attempt = 0; attempt < 2 && !done_ai; attempt++) {
                int max_tokens = attempt == 0 ? 4096 : 8192;
                int rc;
                char merr[512];
                StrBuf sb;
                AiOut ao;
                char snip[240];
                merr[0] = '\0';
                snip[0] = '\0';
                strbuf_init(&sb, 8192);
                if (sb.oom || !sb.p) {
                    strbuf_free(&sb);
                    snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                    snprintf(ai_error, sizeof(ai_error), "构造大模型请求失败（内存不足）；确定性质检结果不受影响。");
                    done_ai = 1;
                    break;
                }
                build_ai_prompt(&sb, &ci, targets, stats, suggestions, overall, attempt > 0);
                if (sb.oom || !sb.p) {
                    strbuf_free(&sb);
                    snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                    snprintf(ai_error, sizeof(ai_error), "构造大模型请求失败（内存不足）；确定性质检结果不受影响。");
                    done_ai = 1;
                    break;
                }
                user_prompt = sb.p;
                sb.p = NULL;
                if (!model_out) model_out = (char*)malloc(MODEL_OUT_CAP);
                if (!model_out) {
                    free(user_prompt);
                    user_prompt = NULL;
                    snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                    snprintf(ai_error, sizeof(ai_error), "内存不足，无法调用大模型；确定性质检结果不受影响。");
                    done_ai = 1;
                    break;
                }
                model_out[0] = '\0';
                rc = AiJsonSimpleRoleMax("chat", ci.id, SYS_PROMPT, user_prompt, max_tokens,
                                         model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
                free(user_prompt);
                user_prompt = NULL;
                if (!rc) {
                    if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_UNAVAILABLE");
                        snprintf(ai_error, sizeof(ai_error),
                                 "大模型未配置或不可用：%s；确定性质检结果不受影响。",
                                 merr[0] ? merr : "未配置 DeepSeek API Key");
                    } else {
                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_ERROR");
                        snprintf(ai_error, sizeof(ai_error),
                                 "调用大模型失败：%s；确定性质检结果不受影响。",
                                 merr[0] ? merr : "未知错误");
                    }
                    done_ai = 1;
                    break;
                }
                aiout_init(&ao);
                if (ai_parse_output(model_out, &ao, snip, sizeof(snip))) {
                    ai_enhanced = 1;
                    snprintf(ai_summary, sizeof(ai_summary), "%s", ao.summary);
                    cJSON_Delete(ai_sugg_out);
                    cJSON_Delete(ai_notes_out);
                    ai_sugg_out = ao.suggestions;
                    ai_notes_out = ao.notes;
                    ao.suggestions = NULL;
                    ao.notes = NULL;
                    aiout_free(&ao);
                    ai_error[0] = '\0';
                    ai_error_code[0] = '\0';
                    done_ai = 1;
                } else {
                    aiout_free(&ao);
                    if (attempt == 1) {
                        snprintf(ai_error_code, sizeof(ai_error_code), "LLM_INVALID_JSON");
                        snprintf(ai_error, sizeof(ai_error),
                                 "大模型返回内容不是合法 JSON 或缺少有效字段（已按 8192 tokens + 压缩提示重试 1 次）：%s；确定性质检结果不受影响。",
                                 snip[0] ? snip : "（空）");
                        done_ai = 1;
                    }
                }
            }
        }
    }

    out = cJSON_CreateObject();
    if (!out) {
        fail_code = "DB_UNAVAILABLE";
        snprintf(fail_msg, sizeof(fail_msg), "内存不足，无法序列化重建质检结果。");
        goto done;
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", TOOL_NAME);
    cJSON_AddStringToObject(out, "case_id", ci.id);
    cJSON_AddStringToObject(out, "case_no", ci.case_no);
    cJSON_AddStringToObject(out, "case_title", ci.title);
    cJSON_AddNumberToObject(out, "target_count", target_count);
    cJSON_AddItemToObject(out, "targets", targets); targets = NULL;
    cJSON_AddStringToObject(out, "overall_status", overall);
    cJSON_AddItemToObject(out, "stats", stats); stats = NULL;
    cJSON_AddItemToObject(out, "checklist", checklist); checklist = NULL;
    cJSON_AddItemToObject(out, "suggestions", suggestions); suggestions = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "warnings", warnings); warnings = NULL;
    cJSON_AddItemToObject(out, "missing_tables", missing); missing = NULL;
    cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
    cJSON_AddStringToObject(out, "ai_error", ai_error);
    cJSON_AddStringToObject(out, "ai_error_code", ai_error_code);
    cJSON_AddStringToObject(out, "ai_summary", ai_summary);
    cJSON_AddItemToObject(out, "ai_suggestions", ai_sugg_out); ai_sugg_out = NULL;
    cJSON_AddItemToObject(out, "ai_notes", ai_notes_out); ai_notes_out = NULL;
    cJSON_AddStringToObject(out, "generated_at", generated_at);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    result = cJSON_PrintUnformatted(out);

done:
    if (locked) DbUnlock();
    if (q) S.finalize(q);
    if (jobs) free_job_rows(jobs, njobs);
    if (models) free_model_rows(models, nmodels);
    if (sessions) free_session_rows(sessions, nsessions);
    if (photos) free_photo_rows(photos, nphotos);
    if (out) cJSON_Delete(out);
    if (stats) cJSON_Delete(stats);
    if (targets) cJSON_Delete(targets);
    if (checklist) cJSON_Delete(checklist);
    if (missing) cJSON_Delete(missing);
    if (warnings) cJSON_Delete(warnings);
    if (suggestions) cJSON_Delete(suggestions);
    if (ai_sugg_out) cJSON_Delete(ai_sugg_out);
    if (ai_notes_out) cJSON_Delete(ai_notes_out);
    if (user_prompt) free(user_prompt);
    if (model_out) free(model_out);
    if (root) cJSON_Delete(root);
    if (fail_code) {
        if (result) { free(result); result = NULL; }
        return err_json(fail_code, fail_msg[0] ? fail_msg : "现场重建质检失败", err, err_cap);
    }
    if (!result) {
        return err_json("DB_UNAVAILABLE", "重建质检结果序列化失败（内存不足）", err, err_cap);
    }
    return result;
}
