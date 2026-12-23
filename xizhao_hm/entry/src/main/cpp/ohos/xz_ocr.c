/* xz_ocr.c - ocr_pages.py 的纯 C 原生实现（API-first 视觉 OCR + PDF/图片/DOCX/文本解析） */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "xz_ocr.h"
#include "xz_util.h"
#include "xz_image.h"
#include "xz_pdf.h"
#include "xz_zip.h"
#include "xz_xml.h"
#include "cJSON.h"
#include "db.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

#define OCR_MAX_PAGES 200
#define OCR_MAX_PAGE_TEXT (512u * 1024u)
#define OCR_MAX_ZIP_MEMBER (64u * 1024u * 1024u)
#define OCR_VISION_TIMEOUT_DEFAULT 60.0
#define OCR_VISION_URL_ENV "XIZHAO_VISION_URL"
#define OCR_VISION_DEFAULT_BASE "http://127.0.0.1:8766"
#define OCR_TOKEN_ENV "XIZHAO_SYNC_TOKEN"

/* 鸿蒙 compat 层提供的同步 HTTP 桥（由 ArkTS @ohos.net.http 实际执行） */
extern int XizhaoHttpRequest(const char* method, const char* url, const char* headers, const char* body,
                             int connect_to, int read_to, int* status, char** resp_headers, char** resp_body,
                             int* resp_len, char** err);

/* ---------------- 通用小工具 ---------------- */
static char* dup_vprintf(const char* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) return xz_strdup("");
    char* p = (char*)malloc((size_t)n + 1);
    if (!p) return NULL;
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    return p;
}

static char* dup_printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char* r = dup_vprintf(fmt, ap);
    va_end(ap);
    return r;
}

/* ---------------- 笔记 / 引擎 / 页面列表 ---------------- */
typedef struct {
    char** v;
    int n, cap;
} NoteList;

static void notes_init(NoteList* nl) { nl->v = NULL; nl->n = 0; nl->cap = 0; }
static void notes_free(NoteList* nl) {
    for (int i = 0; i < nl->n; i++) free(nl->v[i]);
    free(nl->v);
    nl->v = NULL;
    nl->n = nl->cap = 0;
}
static void notes_add_take(NoteList* nl, char* s) {
    if (!s || !s[0]) { free(s); return; }
    if (nl->n >= nl->cap) {
        int nc = nl->cap ? nl->cap * 2 : 16;
        char** nv = (char**)realloc(nl->v, (size_t)nc * sizeof(char*));
        if (!nv) { free(s); return; }
        nl->v = nv;
        nl->cap = nc;
    }
    nl->v[nl->n++] = s;
}
static void notes_addf(NoteList* nl, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char* s = dup_vprintf(fmt, ap);
    va_end(ap);
    notes_add_take(nl, s);
}

typedef struct {
    char* name;
    char* version;
} EngItem;

typedef struct {
    EngItem* v;
    int n, cap;
} EngList;

static void engines_init(EngList* el) { el->v = NULL; el->n = 0; el->cap = 0; }
static void engines_free(EngList* el) {
    for (int i = 0; i < el->n; i++) { free(el->v[i].name); free(el->v[i].version); }
    free(el->v);
    el->v = NULL;
    el->n = el->cap = 0;
}
static void engines_append(EngList* el, const char* name, const char* version) {
    if (!name) return;
    for (int i = 0; i < el->n; i++) {
        if (strcmp(el->v[i].name, name) == 0) {
            if (!el->v[i].version && version) {
                free(el->v[i].version);
                el->v[i].version = xz_strdup(version);
            }
            return;
        }
    }
    if (el->n >= el->cap) {
        int nc = el->cap ? el->cap * 2 : 8;
        EngItem* nv = (EngItem*)realloc(el->v, (size_t)nc * sizeof(EngItem));
        if (!nv) return;
        el->v = nv;
        el->cap = nc;
    }
    el->v[el->n].name = xz_strdup(name);
    el->v[el->n].version = version ? xz_strdup(version) : NULL;
    el->n++;
}

typedef struct {
    int page_no;
    char* text;
    char* method;
    int needs_ocr, needs_vision;
    int has_conf;
    double conf;
    char* engine;
    int has_width, width;
    int has_height, height;
    char* notes;
} OPage;

typedef struct {
    OPage* v;
    int n, cap;
} PageList;

static void pages_init(PageList* pl) { pl->v = NULL; pl->n = 0; pl->cap = 0; }
static void page_free(OPage* pg) {
    free(pg->text);
    free(pg->method);
    free(pg->engine);
    free(pg->notes);
    memset(pg, 0, sizeof(*pg));
}
static void pages_free(PageList* pl) {
    for (int i = 0; i < pl->n; i++) page_free(&pl->v[i]);
    free(pl->v);
    pl->v = NULL;
    pl->n = pl->cap = 0;
}
static OPage* pages_add(PageList* pl) {
    if (pl->n >= pl->cap) {
        int nc = pl->cap ? pl->cap * 2 : 16;
        OPage* nv = (OPage*)realloc(pl->v, (size_t)nc * sizeof(OPage));
        if (!nv) return NULL;
        pl->v = nv;
        pl->cap = nc;
    }
    OPage* pg = &pl->v[pl->n];
    memset(pg, 0, sizeof(*pg));
    pl->n++;
    return pg;
}
static void page_set_text(OPage* pg, char* text) { free(pg->text); pg->text = xz_strdup(text ? text : ""); }
static void page_set_method(OPage* pg, const char* m) { free(pg->method); pg->method = xz_strdup(m ? m : "unknown"); }
static void page_set_engine(OPage* pg, const char* e) { free(pg->engine); pg->engine = xz_strdup(e ? e : ""); }
static void page_set_notes(OPage* pg, const char* n) { free(pg->notes); pg->notes = n ? xz_strdup(n) : NULL; }
static void page_note_append(OPage* pg, const char* add) {
    if (!add || !add[0]) return;
    if (pg->notes && pg->notes[0]) {
        char* s = dup_printf("%s；%s", pg->notes, add);
        free(pg->notes);
        pg->notes = s;
    } else {
        free(pg->notes);
        pg->notes = xz_strdup(add);
    }
}

/* ---------------- 运行上下文 ---------------- */
typedef struct {
    char ocr_mode[16];
    char engine[24];
    char engine_requested[24];
    char* token;
    char* vision_url;
    double vision_timeout;
    char* case_id;
    char* evidence_id;
    char* db_path;
    int api_used;
} OcrCtx;

static char* clean_strip_cap(const char* s, size_t max_cps) {
    if (!s) return xz_strdup("");
    char* c = xz_clean_text(s, strlen(s), max_cps);
    char* t = xz_trim_ws(c);
    free(c);
    return t;
}

static char* read_token_from_db_path(const char* path) {
    if (!path || !path[0]) return NULL;
    if (!xz_file_exists(path)) return NULL;
    if (!S.open_v2) return NULL;
    sqlite3* db = NULL;
    if (S.open_v2(path, &db, SQLITE_OPEN_READONLY, NULL) != SQLITE_OK) {
        if (db && S.close) S.close(db);
        return NULL;
    }
    char* out = NULL;
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(db, "SELECT v FROM app_settings WHERE k='sync_token'", -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* t = S.column_text(st, 0);
            if (t && t[0]) out = xz_strdup((const char*)t);
        }
        S.finalize(st);
    }
    S.close(db);
    return out;
}

static char* resolve_token(const XzOcrOpts* opts) {
    if (opts && opts->token && opts->token[0]) return xz_strdup(opts->token);
    const char* env = xz_env(OCR_TOKEN_ENV);
    if (env && env[0]) return xz_strdup(env);
    if (opts && opts->db && opts->db[0]) {
        char* t = read_token_from_db_path(opts->db);
        if (t && t[0]) return t;
        free(t);
        return xz_strdup("");
    }
    /* 自动探测：应用内 g_db -> XIZHAO_DB -> 基础目录/data/xizhao.db -> ./data/xizhao.db */
    if (g_db) {
        char* t = DbScalar("SELECT v FROM app_settings WHERE k='sync_token'", NULL, 0);
        if (t && t[0]) return t;
        free(t);
    }
    char* cands[4];
    int nc = 0;
    const char* envdb = xz_env("XIZHAO_DB");
    char base_path[1200];
    if (envdb && envdb[0]) cands[nc++] = xz_strdup(envdb);
    const char* base = XizhaoGetBaseDir();
    if (base && base[0]) {
        snprintf(base_path, sizeof(base_path), "%s/data/xizhao.db", base);
        cands[nc++] = xz_strdup(base_path);
    }
    cands[nc++] = xz_strdup("data/xizhao.db");
    cands[nc++] = xz_strdup("../data/xizhao.db");
    for (int i = 0; i < nc; i++) {
        char* t = read_token_from_db_path(cands[i]);
        if (t && t[0]) {
            for (int k = 0; k < nc; k++) free(cands[k]);
            return t;
        }
        free(t);
    }
    for (int i = 0; i < nc; i++) free(cands[i]);
    return xz_strdup("");
}

static char* vision_endpoint_dup(const OcrCtx* ctx) {
    const char* u = NULL;
    char* tmp = NULL;
    if (ctx->vision_url && ctx->vision_url[0]) u = ctx->vision_url;
    else {
        const char* e = xz_env(OCR_VISION_URL_ENV);
        if (e && e[0]) { tmp = xz_trim_ws(e); u = tmp; }
    }
    if (!u || !u[0]) u = OCR_VISION_DEFAULT_BASE;
    size_t len = strlen(u);
    while (len > 0 && (u[len - 1] == ' ' || u[len - 1] == '\t' || u[len - 1] == '\n' || u[len - 1] == '\r')) len--;
    char* base = xz_strndup(u, len);
    free(tmp);
    if (!base || !base[0]) { free(base); return xz_strdup(OCR_VISION_DEFAULT_BASE "/vision/analyze"); }
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = 0;
    const char* suffix = "/vision/analyze";
    if (bl >= strlen(suffix) && strcmp(base + bl - strlen(suffix), suffix) == 0) return base;
    char* ep = dup_printf("%s%s", base, suffix);
    free(base);
    return ep;
}

static double resolve_vision_timeout(const OcrCtx* ctx) {
    if (ctx->vision_timeout > 0) return ctx->vision_timeout;
    const char* names[2] = { "XIZHAO_VISION_TIMEOUT", "XIZHAO_VISION_TIMEOUT_SEC" };
    for (int i = 0; i < 2; i++) {
        const char* v = xz_env(names[i]);
        if (v && v[0]) {
            char* end = NULL;
            double d = strtod(v, &end);
            if (end && end != v && d > 0) return d;
        }
    }
    return OCR_VISION_TIMEOUT_DEFAULT;
}

/* ---------------- 视觉 OCR 调用 ---------------- */
typedef struct {
    int ok;
    char* text;
    int status;
    char* reason;
    char* error;
} VisResp;

static void vis_free(VisResp* r) {
    free(r->text);
    free(r->reason);
    free(r->error);
    memset(r, 0, sizeof(*r));
}

static int str_contains_ci(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    size_t nl = strlen(needle);
    if (nl == 0) return 1;
    for (const char* p = hay; *p; p++) {
        size_t k = 0;
        while (k < nl && p[k] && (p[k] | 32) == (needle[k] | 32)) k++;
        if (k == nl) return 1;
    }
    return 0;
}

static char* extract_vision_msg(cJSON* parsed, const char* raw, size_t rawlen) {
    if (parsed && cJSON_IsObject(parsed)) {
        const char* keys[3] = { "message", "msg", "error" };
        for (int i = 0; i < 3; i++) {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(parsed, keys[i]);
            if (v && cJSON_IsString(v) && v->valuestring) {
                char* t = xz_trim_ws(v->valuestring);
                if (t && t[0]) return t;
                free(t);
            }
        }
    }
    if (!raw) return xz_strdup("");
    size_t lim = rawlen;
    char* s = xz_strndup(raw, lim > 65536 ? 65536 : lim);
    char* t = xz_trim_ws(s);
    free(s);
    /* 截断到 200 个字符 */
    if (t) {
        size_t cps = 0, i = 0;
        while (t[i] && cps < 200) {
            uint32_t cp;
            int k = xz_utf8_decode(t + i, t + strlen(t), &cp);
            if (k <= 0) break;
            i += (size_t)k;
            cps++;
        }
        if (t[i]) t[i] = 0;
    }
    return t ? t : xz_strdup("");
}

static VisResp vision_call_bytes(OcrCtx* ctx, const uint8_t* img, size_t imglen, const char* mime,
                                 double timeout_override) {
    VisResp r;
    memset(&r, 0, sizeof(r));
    r.text = xz_strdup("");
    r.reason = xz_strdup("");
    r.error = xz_strdup("");
    char* endpoint = vision_endpoint_dup(ctx);
    const char* token = ctx->token ? ctx->token : "";
    double timeout = timeout_override > 0 ? timeout_override : resolve_vision_timeout(ctx);
    if (timeout <= 0) timeout = OCR_VISION_TIMEOUT_DEFAULT;
    char* b64 = xz_base64_encode(img, imglen);
    if (!b64) {
        free(r.text); r.text = xz_strdup("");
        free(r.reason); r.reason = xz_strdup("error");
        free(r.error); r.error = xz_strdup("视觉 OCR 请求异常：内存不足");
        free(endpoint);
        return r;
    }
    cJSON* payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "image", b64);
    cJSON_AddStringToObject(payload, "mime", (mime && mime[0]) ? mime : "image/png");
    cJSON_AddStringToObject(payload, "mode", "ocr");
    if (ctx->case_id && ctx->case_id[0]) cJSON_AddStringToObject(payload, "case_id", ctx->case_id);
    if (ctx->evidence_id && ctx->evidence_id[0]) cJSON_AddStringToObject(payload, "evidence_id", ctx->evidence_id);
    char* body = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    free(b64);
    XzBuf hdr;
    xz_buf_init(&hdr);
    xz_buf_puts(&hdr, "Content-Type: application/json\r\n");
    if (token[0]) {
        xz_buf_puts(&hdr, "X-Sync-Token: ");
        xz_buf_puts(&hdr, token);
        xz_buf_puts(&hdr, "\r\n");
    }
    int to_ms = (int)(timeout * 1000.0);
    if (to_ms < 10) to_ms = 10;
    if (to_ms > 600000) to_ms = 600000;
    int status = 0, rlen = 0;
    char* reshdr = NULL;
    char* respbody = NULL;
    char* errstr = NULL;
    int64_t t0 = xz_now_ms_mono();
    int rc = XizhaoHttpRequest("POST", endpoint, xz_buf_cstr(&hdr), body, to_ms, to_ms,
                               &status, &reshdr, &respbody, &rlen, &errstr);
    int64_t elapsed = xz_now_ms_mono() - t0;
    free(reshdr);
    xz_buf_free(&hdr);
    free(body);
    if (rc != 0 || status <= 0) {
        if (rlen < 0) rlen = 0;
        int timeout_hit = (elapsed >= (int64_t)(to_ms * 0.8) && elapsed >= 100) ||
                          (errstr && (str_contains_ci(errstr, "timeout") || str_contains_ci(errstr, "timed out") ||
                                      str_contains_ci(errstr, "2300028") || str_contains_ci(errstr, "超时")));
        if (errstr && (str_contains_ci(errstr, "timeout") || str_contains_ci(errstr, "timed out") ||
                       str_contains_ci(errstr, "2300028") || str_contains_ci(errstr, "超时"))) timeout_hit = 1;
        free(r.reason); free(r.error);
        if (timeout_hit) {
            r.reason = xz_strdup("timeout");
            r.error = dup_printf("视觉 OCR 请求超时（%.1fs）", timeout);
        } else {
            r.reason = xz_strdup("unreachable");
            r.error = dup_printf("视觉 OCR 服务不可达（%s）：%s", endpoint,
                                 (errstr && errstr[0]) ? errstr : "网络请求失败");
        }
        r.status = 0;
        r.ok = 0;
        free(respbody);
        free(errstr);
        free(endpoint);
        return r;
    }
    size_t rawlen = (respbody && rlen > 0) ? (size_t)rlen : (respbody ? strlen(respbody) : 0);
    cJSON* parsed = NULL;
    if (respbody && rawlen > 0) parsed = cJSON_ParseWithLength(respbody, rawlen);
    /* 兼容 cJSON 无 ParseWithLength 时（本仓库有） */
    if (!parsed && respbody && rawlen > 0) parsed = cJSON_Parse(respbody);
    char* msg = extract_vision_msg(parsed, respbody, rawlen);
    free(respbody);
    free(errstr);
    r.status = status;
    if (status == 401) {
        free(r.reason); free(r.error);
        r.reason = xz_strdup("unauthorized");
        if (!token[0]) r.error = xz_strdup("未找到同步令牌（--token / " OCR_TOKEN_ENV " / app_settings.sync_token 均不可用），视觉 OCR 令牌校验失败（401）");
        else r.error = dup_printf("视觉 OCR 令牌校验失败（401）：%s", (msg && msg[0]) ? msg : "令牌无效");
        free(msg); if (parsed) cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    if (status == 503) {
        free(r.reason); free(r.error);
        r.reason = xz_strdup("not_configured");
        r.error = dup_printf("视觉 OCR 服务未配置（503）：%s", (msg && msg[0]) ? msg : "未配置视觉服务");
        free(msg); if (parsed) cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    if (status != 200) {
        free(r.reason); free(r.error);
        r.reason = dup_printf("http_%d", status);
        r.error = dup_printf("视觉 OCR 服务错误（HTTP %d）：%s", status, (msg && msg[0]) ? msg : "未知错误");
        free(msg); if (parsed) cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    if (!parsed || !cJSON_IsObject(parsed)) {
        free(r.reason); free(r.error);
        r.reason = xz_strdup("bad_json");
        r.error = xz_strdup("视觉 OCR 返回非 JSON 响应（HTTP 200）");
        free(msg); if (parsed) cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    cJSON* okv = cJSON_GetObjectItemCaseSensitive(parsed, "ok");
    if (okv && cJSON_IsFalse(okv)) {
        free(r.reason); free(r.error);
        r.reason = xz_strdup("api_failed");
        r.error = dup_printf("视觉 OCR 返回失败：%s", (msg && msg[0]) ? msg : "ok=false");
        free(msg); cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    const char* textp = NULL;
    cJSON* tv = cJSON_GetObjectItemCaseSensitive(parsed, "text");
    if (tv && cJSON_IsString(tv) && tv->valuestring) textp = tv->valuestring;
    if (textp) {
        char* tr = xz_trim_ws(textp);
        int empty = !tr || !tr[0];
        free(tr);
        if (empty) textp = NULL;
    }
    if (!textp) {
        cJSON* mv = cJSON_GetObjectItemCaseSensitive(parsed, "message");
        if (mv && cJSON_IsString(mv) && mv->valuestring) {
            char* tr = xz_trim_ws(mv->valuestring);
            int empty = !tr || !tr[0];
            if (!empty) textp = mv->valuestring;
            free(tr);
        }
    }
    if (!textp) {
        free(r.reason); free(r.error);
        r.reason = xz_strdup("empty");
        r.error = xz_strdup("视觉 OCR 未返回文本");
        free(msg); cJSON_Delete(parsed); free(endpoint);
        return r;
    }
    char* cleaned = clean_strip_cap(textp, OCR_MAX_PAGE_TEXT);
    free(r.text);
    r.text = cleaned ? cleaned : xz_strdup("");
    r.ok = 1;
    free(r.reason); r.reason = xz_strdup("");
    free(r.error); r.error = xz_strdup("");
    free(msg);
    cJSON_Delete(parsed);
    free(endpoint);
    return r;
}

/* ---------------- 页面解析：图片 ---------------- */
static void set_page_api_failure(OPage* pg, const char* why) {
    page_set_text(pg, "");
    pg->needs_ocr = 1;
    pg->needs_vision = 0;
    char* add = dup_printf("视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）", why ? why : "未知错误");
    if (add) {
        page_note_append(pg, add);
        free(add);
    }
}

static void image_dims_file(const char* path, int* w, int* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    size_t n = 0;
    int trunc = 0;
    unsigned char* head = xz_read_file(path, 65536, &n, &trunc);
    (void)trunc;
    if (!head) return;
    xz_image_dims_mem(head, n, w, h);
    free(head);
}

static int parse_image_api(OcrCtx* ctx, const char* path, const char* ext, PageList* pages,
                           char** engine_out, NoteList* notes, EngList* engines, char** err_out) {
    char* err = xz_strdup("");
    int w = 0, h = 0;
    image_dims_file(path, &w, &h);
    size_t rawlen = 0;
    int trunc = 0;
    unsigned char* raw = xz_read_file(path, XZ_IMG_MAX_BYTES, &rawlen, &trunc);
    (void)trunc;
    if (!raw) {
        free(err);
        *err_out = dup_printf("读取图片失败：无法读取文件 %s", path);
        *engine_out = xz_strdup("none");
        return 0;
    }
    const char* mime = xz_sniff_mime(raw, rawlen, ext);
    uint8_t* cbytes = NULL;
    size_t clen = 0;
    const char* cmime = mime;
    xz_image_compress_for_vision(raw, rawlen, mime, &cbytes, &clen, &cmime);
    free(raw);
    if (clen > XZ_IMG_MAX_VISION_B64_INPUT) {
        char* why = dup_printf("图片过大（%zu 字节），超过视觉 OCR 发送上限", clen);
        notes_add_take(notes, why ? xz_strdup(why) : xz_strdup("图片过大，超过视觉 OCR 发送上限"));
        OPage* pg = pages_add(pages);
        pg->page_no = 1;
        page_set_text(pg, "");
        page_set_method(pg, "image_vision");
        pg->needs_ocr = 1;
        pg->needs_vision = 1;
        char* pn = dup_printf("视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）",
                              why ? why : "图片过大，超过视觉 OCR 发送上限");
        page_set_notes(pg, pn);
        free(pn);
        free(why);
        if (w > 0) { pg->has_width = 1; pg->width = w; }
        if (h > 0) { pg->has_height = 1; pg->height = h; }
        free(cbytes);
        free(err);
        *engine_out = xz_strdup("none");
        *err_out = xz_strdup("");
        return 1;
    }
    VisResp resp = vision_call_bytes(ctx, cbytes, clen, cmime ? cmime : "image/png", 0);
    free(cbytes);
    if (resp.ok && resp.text && resp.text[0]) {
        char* txt = clean_strip_cap(resp.text, OCR_MAX_PAGE_TEXT);
        if (txt && txt[0]) {
            OPage* pg = pages_add(pages);
            pg->page_no = 1;
            page_set_text(pg, txt);
            page_set_method(pg, "api_ocr");
            pg->needs_ocr = 0;
            pg->needs_vision = 0;
            page_set_engine(pg, "vision_api");
            page_set_notes(pg, "图片经视觉 OCR API 识别（engine=vision_api）");
            if (w > 0) { pg->has_width = 1; pg->width = w; }
            if (h > 0) { pg->has_height = 1; pg->height = h; }
            ctx->api_used = 1;
            engines_append(engines, "vision_api", NULL);
            *engine_out = xz_strdup("vision_api");
            *err_out = xz_strdup("");
            free(txt);
            vis_free(&resp);
            free(err);
            return 1;
        }
        free(txt);
    }
    const char* why = (resp.error && resp.error[0]) ? resp.error : "视觉 OCR 未返回有效文本";
    notes_addf(notes, "图片视觉 OCR 失败：%s（保持 needs_ocr=true，不执行离线 OCR）", why);
    OPage* pg = pages_add(pages);
    pg->page_no = 1;
    page_set_text(pg, "");
    page_set_method(pg, "image_vision");
    pg->needs_ocr = 1;
    pg->needs_vision = 1;
    char* pn = dup_printf("视觉 OCR 失败：%s（不执行离线 OCR，不伪造文本）", why);
    page_set_notes(pg, pn);
    free(pn);
    if (w > 0) { pg->has_width = 1; pg->width = w; }
    if (h > 0) { pg->has_height = 1; pg->height = h; }
    vis_free(&resp);
    *engine_out = xz_strdup("none");
    *err_out = xz_strdup("");
    free(err);
    return 1;
}

static const char* RAPID_REASON = "未安装 RapidOCR（需要 rapidocr_onnxruntime 或 rapidocr 以及 onnxruntime）";

static int parse_image_offline(const OcrCtx* ctx, const char* path, const char* ext, PageList* pages,
                               char** engine_out, NoteList* notes, EngList* engines, char** err_out) {
    (void)engines;
    (void)ext;
    const char* mode = ctx->ocr_mode;
    int w = 0, h = 0;
    image_dims_file(path, &w, &h);
    if (strcmp(mode, "off") == 0) {
        notes_addf(notes, "OCR 已禁用（--ocr off）：图片未执行 OCR，标记 needs_ocr=true（不伪造文本）");
        OPage* pg = pages_add(pages);
        pg->page_no = 1;
        page_set_text(pg, "");
        page_set_method(pg, "image_vision");
        pg->needs_ocr = 1;
        pg->needs_vision = 1;
        page_set_notes(pg, "OCR 已禁用（--ocr off），未执行任何 OCR（不伪造文本）");
        if (w > 0) { pg->has_width = 1; pg->width = w; }
        if (h > 0) { pg->has_height = 1; pg->height = h; }
        *engine_out = xz_strdup("none");
        *err_out = xz_strdup("");
        return 1;
    }
    const char* req = ctx->engine_requested;
    int allow_rapid = strcmp(req, "auto") == 0 || strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0;
    int allow_tess = strcmp(req, "auto") == 0 || strcmp(req, "tesseract") == 0;
    if (allow_rapid) {
        const char* prefix = (strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0)
                                 ? "请求引擎 RapidOCR 不可用" : "RapidOCR 不可用";
        notes_addf(notes, "%s：%s", prefix, RAPID_REASON);
    }
    if (allow_tess) {
        if (strcmp(req, "tesseract") == 0) notes_addf(notes, "请求引擎 tesseract 不可用：未找到 tesseract 可执行文件");
        else if (strcmp(req, "auto") == 0) notes_addf(notes, "未找到 tesseract 可执行文件");
    }
    const char* why;
    if (strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0)
        why = "请求的 RapidOCR 引擎不可用或未识别出文本";
    else if (strcmp(req, "tesseract") == 0)
        why = "请求的 tesseract 引擎不可用或未识别出文本";
    else
        why = "未配置视觉服务（" OCR_VISION_URL_ENV "）且无可用本地 OCR 引擎（RapidOCR/tesseract）";
    notes_addf(notes, "%s，标记 needs_vision=true（不伪造文本）", why);
    OPage* pg = pages_add(pages);
    pg->page_no = 1;
    page_set_text(pg, "");
    page_set_method(pg, "image_vision");
    pg->needs_ocr = 0;
    pg->needs_vision = 1;
    page_set_notes(pg, "无可用 OCR 结果，需视觉服务识别（不伪造文本）");
    if (w > 0) { pg->has_width = 1; pg->width = w; }
    if (h > 0) { pg->has_height = 1; pg->height = h; }
    *engine_out = xz_strdup("none");
    *err_out = xz_strdup("");
    return 1;
}

/* ---------------- 页面解析：PDF ---------------- */
typedef struct {
    int* v;
    int n, cap;
} IntList;
static void il_push(IntList* l, int v) {
    if (l->n >= l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        int* nv = (int*)realloc(l->v, (size_t)nc * sizeof(int));
        if (!nv) return;
        l->v = nv;
        l->cap = nc;
    }
    l->v[l->n++] = v;
}

static int parse_pdf(OcrCtx* ctx, const char* path, PageList* pages, char** engine_out,
                     NoteList* notes, EngList* engines, char** err_out) {
    size_t flen = 0;
    int trunc = 0;
    unsigned char* data = xz_read_file(path, 512u * 1024u * 1024u, &flen, &trunc);
    (void)trunc;
    if (!data) {
        *engine_out = xz_strdup("pdftotext");
        *err_out = xz_strdup("pdftotext 调用失败：无法读取文件");
        return 0;
    }
    char err[256] = { 0 };
    char** texts = NULL;
    int ntexts = 0;
    if (xz_pdf_extract_text(data, flen, &texts, &ntexts, err, sizeof(err)) != 0) {
        free(data);
        *engine_out = xz_strdup("pdftotext");
        *err_out = dup_printf("pdftotext 解析失败：%s", err[0] ? err : "无法解析 PDF");
        return 0;
    }
    engines_append(engines, "pdftotext", NULL);
    int nchunks = ntexts;
    if (nchunks > OCR_MAX_PAGES) {
        notes_addf(notes, "PDF 共 %d 页，超过上限 %d，仅解析前 %d 页", nchunks, OCR_MAX_PAGES, OCR_MAX_PAGES);
        for (int i = OCR_MAX_PAGES; i < ntexts; i++) free(texts[i]);
        nchunks = OCR_MAX_PAGES;
    }
    IntList low;
    memset(&low, 0, sizeof(low));
    for (int i = 0; i < nchunks; i++) {
        char* cleaned = xz_clean_text(texts[i] ? texts[i] : "", texts[i] ? strlen(texts[i]) : 0, OCR_MAX_PAGE_TEXT);
        free(texts[i]);
        texts[i] = NULL;
        char* txt = xz_strip_chars(cleaned, "\r\n");
        free(cleaned);
        size_t eff = xz_effective_len(txt);
        int needs_ocr = eff < 20;
        OPage* pg = pages_add(pages);
        pg->page_no = i + 1;
        page_set_text(pg, txt);
        page_set_method(pg, "pdf_text");
        pg->needs_ocr = needs_ocr;
        pg->needs_vision = 0;
        if (needs_ocr) {
            il_push(&low, i);
            char* nf = dup_printf("页面有效字符不足 20（%zu），可能为扫描件需 OCR", eff);
            page_set_notes(pg, nf);
            free(nf);
        }
        free(txt);
    }
    for (int i = nchunks; i < ntexts; i++) free(texts[i]);
    free(texts);
    int low_n = low.n;
    const char* mode = ctx->ocr_mode;
    int engine_has_api = 0;
    if (low_n > 0) {
        if (strcmp(mode, "off") == 0) {
            notes_addf(notes, "OCR 已禁用（--ocr off）：共 %d 页有效字符不足 20，保持 needs_ocr=true", low_n);
        } else if (strcmp(mode, "api") == 0) {
            engines_append(engines, "pypdfium2", NULL);
            for (int k = 0; k < low_n; k++) {
                int idx = low.v[k];
                OPage* pg = &pages->v[idx];
                uint8_t* img = NULL;
                size_t imglen = 0;
                const char* imime = "image/png";
                int iw = 0, ih = 0;
                char rerr[256] = { 0 };
                if (xz_pdf_render_page_image(data, flen, idx, 300, XZ_IMG_MAX_VISION_EDGE,
                                             &img, &imglen, &imime, &iw, &ih, rerr, sizeof(rerr)) != 0) {
                    char* why = dup_printf("PDF 页渲染失败：%s", rerr[0] ? rerr : "未知错误");
                    notes_addf(notes, "第 %d 页渲染失败：%s；保持 needs_ocr=true", idx + 1, why);
                    set_page_api_failure(pg, why);
                    free(why);
                    continue;
                }
                VisResp resp = vision_call_bytes(ctx, img, imglen, imime, 0);
                free(img);
                if (resp.ok && resp.text && resp.text[0]) {
                    char* txt = clean_strip_cap(resp.text, OCR_MAX_PAGE_TEXT);
                    if (!txt || !txt[0]) {
                        set_page_api_failure(pg, "视觉 OCR 未返回有效文本");
                        notes_addf(notes, "第 %d 页视觉 OCR 未返回有效文本；保持 needs_ocr=true", idx + 1);
                        free(txt);
                        vis_free(&resp);
                        continue;
                    }
                    page_set_text(pg, txt);
                    page_set_method(pg, "api_ocr");
                    pg->needs_ocr = 0;
                    pg->needs_vision = 0;
                    page_set_engine(pg, "vision_api");
                    if (iw > 0) { pg->has_width = 1; pg->width = iw; }
                    if (ih > 0) { pg->has_height = 1; pg->height = ih; }
                    page_set_notes(pg, "由 pypdfium2 渲染后经视觉 OCR API 识别（engine=vision_api）");
                    free(txt);
                    ctx->api_used = 1;
                    engine_has_api = 1;
                    engines_append(engines, "vision_api", NULL);
                    vis_free(&resp);
                } else {
                    const char* why = (resp.error && resp.error[0]) ? resp.error : "视觉 OCR 调用失败";
                    notes_addf(notes, "第 %d 页视觉 OCR 失败：%s（保持 needs_ocr=true，不执行离线 OCR）", idx + 1, why);
                    set_page_api_failure(pg, why);
                    vis_free(&resp);
                }
            }
            int resolved = 0;
            for (int k = 0; k < low_n; k++) {
                if (!pages->v[low.v[k]].needs_ocr) resolved++;
            }
            if (resolved > 0) {
                notes_addf(notes, "共 %d 页文本层有效字符不足 20，其中 %d 页经视觉 OCR API 识别成功（api_ocr）",
                           low_n, resolved);
            }
            if (resolved < low_n) {
                notes_addf(notes, "共 %d 页有效字符不足 20 仍未解决，保持 needs_ocr=true（视觉 OCR API 不可用或失败，不执行离线 OCR，不伪造文本）",
                           low_n - resolved);
            }
        } else {
            /* offline 模式：鸿蒙端无 RapidOCR / tesseract / pypdfium2 */
            const char* req = ctx->engine_requested;
            int allow_rapid = strcmp(req, "auto") == 0 || strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0;
            int allow_tess = strcmp(req, "auto") == 0 || strcmp(req, "tesseract") == 0;
            if (allow_rapid) {
                const char* prefix = (strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0)
                                         ? "请求引擎 RapidOCR 不可用" : "RapidOCR 不可用";
                notes_addf(notes, "%s：%s", prefix, RAPID_REASON);
            }
            if (allow_tess) {
                if (strcmp(req, "tesseract") == 0) notes_addf(notes, "请求引擎 tesseract 不可用：未找到 tesseract 可执行文件");
                else if (strcmp(req, "auto") == 0) notes_addf(notes, "未找到 tesseract 可执行文件");
            }
            const char* why;
            if (strcmp(req, "tesseract") == 0) why = "tesseract 不可用";
            else if (strcmp(req, "rapidocr") == 0 || strcmp(req, "pdfium_rapidocr") == 0) why = "RapidOCR 不可用";
            else why = "RapidOCR 与 tesseract 均不可用";
            notes_addf(notes, "共 %d 页需 OCR，但%s，未执行 OCR，保持 needs_ocr=true（不伪造文本）", low_n, why);
        }
    }
    (void)engine_has_api;
    free(low.v);
    free(data);
    char eng[64];
    snprintf(eng, sizeof(eng), "%s", "pdftotext");
    int any_api = 0;
    for (int i = 0; i < engines->n; i++) if (strcmp(engines->v[i].name, "vision_api") == 0) any_api = 1;
    if (any_api) {
        /* 仅当至少一页成功经 API 识别时使用 pdftotext+api_ocr（由 resolved 判定） */
        int resolved = 0, total_low = 0;
        for (int i = 0; i < pages->n; i++) if (!pages->v[i].needs_ocr && strcmp(pages->v[i].method, "api_ocr") == 0) resolved++;
        total_low = low_n;
        if (resolved > 0 && total_low > 0) snprintf(eng, sizeof(eng), "pdftotext+api_ocr");
    }
    *engine_out = xz_strdup(eng);
    *err_out = xz_strdup("");
    return 1;
}

/* ---------------- 页面解析：DOCX ---------------- */
typedef struct {
    XzBuf* pages;
    int n, cap;
} DocxPages;

static void docx_add_page(DocxPages* dp) {
    if (dp->n >= dp->cap) {
        int nc = dp->cap ? dp->cap * 2 : 8;
        XzBuf* nv = (XzBuf*)realloc(dp->pages, (size_t)nc * sizeof(XzBuf));
        if (!nv) return;
        dp->pages = nv;
        dp->cap = nc;
    }
    xz_buf_init(&dp->pages[dp->n++]);
}
static void docx_free(DocxPages* dp) {
    for (int i = 0; i < dp->n; i++) xz_buf_free(&dp->pages[i]);
    free(dp->pages);
    dp->pages = NULL;
    dp->n = dp->cap = 0;
}
static void docx_add_line(DocxPages* dp, const char* s, size_t len) {
    if (dp->n == 0) docx_add_page(dp);
    if (dp->n == 0) return;
    XzBuf* p = &dp->pages[dp->n - 1];
    if (p->len > 0) xz_buf_putc(p, '\n');
    xz_buf_append(p, s, len);
}

static void docx_walk_elem(XzXmlNode* node, DocxPages* dp, XzBuf* buf) {
    if (!node || node->is_text) return;
    const char* lt = node->name ? node->name : "";
    if (strcmp(lt, "t") == 0) {
        const char* t = xz_xml_text(node);
        if (t && t[0]) xz_buf_puts(buf, t);
    } else if (strcmp(lt, "tab") == 0) {
        xz_buf_putc(buf, '\t');
    } else if (strcmp(lt, "br") == 0) {
        const char* type = xz_xml_attr(node, "type");
        if (type && strcmp(type, "page") == 0) {
            if (buf->len > 0) { docx_add_line(dp, buf->p ? buf->p : "", buf->len); buf->len = 0; if (buf->p) buf->p[0] = 0; }
            docx_add_page(dp);
        } else {
            xz_buf_putc(buf, '\n');
        }
    } else if (strcmp(lt, "cr") == 0) {
        xz_buf_putc(buf, '\n');
    } else if (strcmp(lt, "lastRenderedPageBreak") == 0) {
        if (buf->len > 0) { docx_add_line(dp, buf->p ? buf->p : "", buf->len); buf->len = 0; if (buf->p) buf->p[0] = 0; }
        docx_add_page(dp);
    }
    for (int i = 0; i < node->nkids; i++) {
        if (node->kids[i] && !node->kids[i]->is_text) docx_walk_elem(node->kids[i], dp, buf);
    }
}

static void docx_walk_para(XzXmlNode* p, DocxPages* dp) {
    XzBuf buf;
    xz_buf_init(&buf);
    docx_walk_elem(p, dp, &buf);
    if (buf.len > 0) docx_add_line(dp, buf.p ? buf.p : "", buf.len);
    xz_buf_free(&buf);
}

static void docx_find_paras_in_order(XzXmlNode* node, DocxPages* dp) {
    if (!node || node->is_text) return;
    if (node->name && strcmp(node->name, "p") == 0) {
        docx_walk_para(node, dp);
        /* 不再深入遍历该 p 内部的其他 p（正常文档无嵌套段），但仍可递归 */
    }
    for (int i = 0; i < node->nkids; i++) {
        if (node->kids[i] && !node->kids[i]->is_text) docx_find_paras_in_order(node->kids[i], dp);
    }
}

static int parse_docx(const char* path, PageList* pages, char** engine_out, NoteList* notes,
                      EngList* engines, char** err_out) {
    engines_append(engines, "docx", NULL);
    size_t flen = 0;
    int trunc = 0;
    unsigned char* fdata = xz_read_file(path, 512u * 1024u * 1024u, &flen, &trunc);
    (void)trunc;
    if (!fdata) {
        *engine_out = xz_strdup("docx");
        *err_out = xz_strdup("解析异常：读取文件失败");
        return 0;
    }
    XzZip zip;
    if (xz_zip_open(&zip, fdata, flen) != 0) {
        free(fdata);
        *engine_out = xz_strdup("docx");
        *err_out = xz_strdup("文件不是有效的 DOCX/ZIP 包");
        return 0;
    }
    char zerr[512] = { 0 };
    if (xz_zip_check_safety(&zip, zerr, sizeof(zerr)) != 0) {
        char* e = dup_printf("ZIP 安全校验失败：%s", zerr);
        xz_zip_close(&zip);
        free(fdata);
        *engine_out = xz_strdup("docx");
        *err_out = e ? e : xz_strdup("ZIP 安全校验失败");
        return 0;
    }
    int idx = xz_zip_find(&zip, "word/document.xml");
    if (idx < 0) {
        xz_zip_close(&zip);
        free(fdata);
        *engine_out = xz_strdup("docx");
        *err_out = xz_strdup("DOCX 缺少 word/document.xml");
        return 0;
    }
    uint8_t* xml = NULL;
    size_t xmllen = 0;
    int rc = xz_zip_read(&zip, idx, OCR_MAX_ZIP_MEMBER, &xml, &xmllen, zerr, sizeof(zerr));
    xz_zip_close(&zip);
    free(fdata);
    if (rc != 0) {
        *engine_out = xz_strdup("docx");
        if (rc == -1) *err_out = dup_printf("ZIP 安全校验失败：%s", zerr);
        else if (rc == -3) *err_out = xz_strdup("解析异常：内存不足");
        else *err_out = xz_strdup("文件不是有效的 DOCX/ZIP 包");
        return 0;
    }
    char xerr[256] = { 0 };
    XzXmlNode* root = xz_xml_parse(xml, xmllen, xerr, sizeof(xerr));
    free(xml);
    if (!root) {
        *engine_out = xz_strdup("docx");
        *err_out = dup_printf("DOCX XML 解析失败：%s", xerr[0] ? xerr : "XML 解析失败");
        return 0;
    }
    XzXmlNode* body = xz_xml_find_first(root, "body");
    if (!body) {
        xz_xml_free(root);
        *engine_out = xz_strdup("docx");
        *err_out = xz_strdup("DOCX 缺少 body 节点");
        return 0;
    }
    DocxPages dp;
    memset(&dp, 0, sizeof(dp));
    docx_add_page(&dp);
    for (int i = 0; i < body->nkids; i++) {
        XzXmlNode* child = body->kids[i];
        if (!child || child->is_text) continue;
        const char* lt = child->name ? child->name : "";
        if (strcmp(lt, "p") == 0) {
            docx_walk_para(child, &dp);
        } else if (strcmp(lt, "tbl") == 0) {
            docx_find_paras_in_order(child, &dp);
        }
    }
    /* 去掉末尾连续空页（仅保留至少 1 页） */
    while (dp.n > 1) {
        XzBuf* last = &dp.pages[dp.n - 1];
        char* t = xz_strndup(last->p ? last->p : "", last->len);
        char* tw = xz_trim_ws(t);
        int empty = !tw || !tw[0];
        free(tw);
        free(t);
        if (!empty) break;
        xz_buf_free(last);
        dp.n--;
    }
    if (dp.n > OCR_MAX_PAGES) {
        notes_addf(notes, "DOCX 共 %d 页，超过上限 %d，仅保留前 %d 页", dp.n, OCR_MAX_PAGES, OCR_MAX_PAGES);
        for (int i = OCR_MAX_PAGES; i < dp.n; i++) xz_buf_free(&dp.pages[i]);
        dp.n = OCR_MAX_PAGES;
    }
    for (int i = 0; i < dp.n; i++) {
        char* txt = xz_clean_text(dp.pages[i].p ? dp.pages[i].p : "", dp.pages[i].len, OCR_MAX_PAGE_TEXT);
        OPage* pg = pages_add(pages);
        pg->page_no = i + 1;
        page_set_text(pg, txt);
        page_set_method(pg, "docx");
        pg->needs_ocr = 0;
        pg->needs_vision = 0;
        free(txt);
    }
    docx_free(&dp);
    xz_xml_free(root);
    *engine_out = xz_strdup("docx");
    *err_out = xz_strdup("");
    return 1;
}

/* ---------------- 页面解析：纯文本 ---------------- */
static int parse_plain(const char* path, PageList* pages, char** engine_out, NoteList* notes,
                       EngList* engines, char** err_out) {
    engines_append(engines, "plain", NULL);
    size_t rawlen = 0;
    int trunc = 0;
    unsigned char* raw = xz_read_file(path, OCR_MAX_ZIP_MEMBER, &rawlen, &trunc);
    if (!raw) {
        *engine_out = xz_strdup("plain");
        *err_out = xz_strdup("解析异常：读取文件失败");
        return 0;
    }
    char enc[32];
    char* txt = xz_decode_text_bytes(raw, rawlen, enc, sizeof(enc));
    free(raw);
    if (!txt) {
        *engine_out = xz_strdup("plain");
        *err_out = xz_strdup("解析异常：内存不足");
        return 0;
    }
    notes_addf(notes, "文本编码：%s", enc);
    /* 先规范换行，再按 \f 分页 */
    XzBuf norm;
    xz_buf_init(&norm);
    for (size_t i = 0; i < strlen(txt); i++) {
        char c = txt[i];
        if (c == '\r') {
            if (i + 1 < strlen(txt) && txt[i + 1] == '\n') i++;
            xz_buf_putc(&norm, '\n');
        } else {
            xz_buf_putc(&norm, c);
        }
    }
    free(txt);
    const char* data = norm.p ? norm.p : "";
    size_t dlen = norm.len;
    /* 拆分 \f 分页 */
    char** chunks = NULL;
    int nch = 0, capch = 0;
    size_t start = 0;
    for (size_t i = 0; i <= dlen; i++) {
        if (i == dlen || data[i] == '\f') {
            if (nch >= capch) {
                int nc = capch ? capch * 2 : 8;
                char** nv = (char**)realloc(chunks, (size_t)nc * sizeof(char*));
                if (!nv) break;
                chunks = nv;
                capch = nc;
            }
            chunks[nch++] = xz_strndup(data + start, i - start);
            start = i + 1;
        }
    }
    xz_buf_free(&norm);
    if (nch > 1 && chunks[nch - 1] && chunks[nch - 1][0] == 0) {
        free(chunks[--nch]);
    }
    if (nch == 0) {
        chunks = (char**)malloc(sizeof(char*));
        if (chunks) { chunks[0] = xz_strdup(""); nch = 1; }
    }
    if (nch > OCR_MAX_PAGES) {
        notes_addf(notes, "文本共 %d 页（分页符），超过上限 %d，仅解析前 %d 页", nch, OCR_MAX_PAGES, OCR_MAX_PAGES);
        for (int i = OCR_MAX_PAGES; i < nch; i++) free(chunks[i]);
        nch = OCR_MAX_PAGES;
    }
    for (int i = 0; i < nch; i++) {
        char* cleaned = xz_clean_text(chunks[i] ? chunks[i] : "", chunks[i] ? strlen(chunks[i]) : 0, OCR_MAX_PAGE_TEXT);
        free(chunks[i]);
        chunks[i] = NULL;
        char* txtp = xz_strip_chars(cleaned, "\n");
        free(cleaned);
        OPage* pg = pages_add(pages);
        pg->page_no = i + 1;
        page_set_text(pg, txtp);
        page_set_method(pg, "plain");
        pg->needs_ocr = 0;
        pg->needs_vision = 0;
        free(txtp);
    }
    free(chunks);
    *engine_out = xz_strdup("plain");
    *err_out = xz_strdup("");
    return 1;
}

/* ---------------- 类型嗅探 ---------------- */
static int ext_in(const char* ext, const char* const* list) {
    for (int i = 0; list[i]; i++) if (strcmp(ext, list[i]) == 0) return 1;
    return 0;
}

static int sniff_kind(const char* path, const char* ext) {
    unsigned char head[64];
    size_t hn = 0;
    FILE* f = fopen(path, "rb");
    if (f) {
        hn = fread(head, 1, sizeof(head), f);
        fclose(f);
    }
    if (hn >= 5 && memcmp(head, "%PDF", 4) == 0) return 1; /* pdf */
    if (hn >= 4 && memcmp(head, "PK\x03\x04", 4) == 0) return 2; /* zip */
    if (hn >= 8 && memcmp(head, "\x89PNG\r\n\x1a\n", 8) == 0) return 3; /* image */
    if (hn >= 3 && head[0] == 0xFF && head[1] == 0xD8 && head[2] == 0xFF) return 3;
    if (hn >= 4 && memcmp(head, "GIF8", 4) == 0) return 3;
    if (hn >= 2 && memcmp(head, "BM", 2) == 0) return 3;
    if (hn >= 4 && ((head[0] == 'I' && head[1] == 'I' && head[2] == 0x2A && head[3] == 0) ||
                    (head[0] == 'M' && head[1] == 'M' && head[2] == 0 && head[3] == 0x2A))) return 3;
    static const char* imgs[] = { "png", "jpg", "jpeg", "gif", "bmp", "webp", "tif", "tiff", NULL };
    if (ext_in(ext, imgs)) return 3;
    static const char* texts[] = { "txt", "log", "md", "markdown", "csv", "json", "jsonl", "html", "htm", "xml", "yaml", "yml", NULL };
    if (ext_in(ext, texts)) return 4;
    if (!ext[0] && hn > 0) {
        int has_nul = 0;
        for (size_t i = 0; i < hn; i++) if (head[i] == 0) { has_nul = 1; break; }
        if (!has_nul) return 4;
    }
    return 0; /* other */
}

/* ---------------- 结果 JSON ---------------- */
static cJSON* page_to_json(const OPage* pg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "page_no", pg->page_no);
    cJSON_AddStringToObject(o, "text", pg->text ? pg->text : "");
    cJSON_AddStringToObject(o, "method", pg->method ? pg->method : "unknown");
    cJSON_AddBoolToObject(o, "needs_ocr", pg->needs_ocr ? 1 : 0);
    cJSON_AddBoolToObject(o, "needs_vision", pg->needs_vision ? 1 : 0);
    if (pg->has_conf) cJSON_AddNumberToObject(o, "conf", pg->conf);
    if (pg->engine && pg->engine[0]) cJSON_AddStringToObject(o, "engine", pg->engine);
    if (pg->has_width && pg->width) cJSON_AddNumberToObject(o, "width", pg->width);
    if (pg->has_height && pg->height) cJSON_AddNumberToObject(o, "height", pg->height);
    if (pg->notes && pg->notes[0]) cJSON_AddStringToObject(o, "notes", pg->notes);
    return o;
}

static char* build_result_json(const OcrCtx* ctx, int ok, const char* engine, const PageList* pages,
                               const char* error, const NoteList* notes, const EngList* engines) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", ok ? 1 : 0);
    cJSON_AddStringToObject(root, "engine", (engine && engine[0]) ? engine : "none");
    cJSON_AddStringToObject(root, "engine_requested", ctx->engine_requested[0] ? ctx->engine_requested : "auto");
    cJSON* ea = cJSON_CreateArray();
    if (engines) {
        for (int i = 0; i < engines->n; i++) {
            cJSON* eo = cJSON_CreateObject();
            cJSON_AddStringToObject(eo, "name", engines->v[i].name ? engines->v[i].name : "");
            if (engines->v[i].version) cJSON_AddStringToObject(eo, "version", engines->v[i].version);
            else cJSON_AddNullToObject(eo, "version");
            cJSON_AddItemToArray(ea, eo);
        }
    }
    cJSON_AddItemToObject(root, "engines_used", ea);
    cJSON_AddBoolToObject(root, "ocr_api_used", ctx->api_used ? 1 : 0);
    cJSON_AddStringToObject(root, "ocr_mode", ctx->ocr_mode[0] ? ctx->ocr_mode : "api");
    cJSON* pa = cJSON_CreateArray();
    int total = 0;
    if (pages) {
        for (int i = 0; i < pages->n; i++) {
            cJSON_AddItemToArray(pa, page_to_json(&pages->v[i]));
            total++;
        }
    }
    cJSON_AddItemToObject(root, "pages", pa);
    cJSON_AddNumberToObject(root, "total_pages", total);
    XzBuf nb;
    xz_buf_init(&nb);
    if (notes) {
        for (int i = 0; i < notes->n; i++) {
            if (i > 0) xz_buf_puts(&nb, "；");
            xz_buf_puts(&nb, notes->v[i]);
        }
    }
    cJSON_AddStringToObject(root, "notes", nb.p ? nb.p : "");
    xz_buf_free(&nb);
    cJSON_AddStringToObject(root, "error", error ? error : "");
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static char* build_result_from_pages(const OcrCtx* ctx, int ok, const char* engine, const PageList* pages,
                                     const char* error, const NoteList* notes, const EngList* engines) {
    return build_result_json(ctx, ok, engine, pages, error, notes, engines);
}

/* ---------------- 主入口 ---------------- */
char* XzOcrPagesJson(const char* in_path, const XzOcrOpts* opts) {
    OcrCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    const char* engine = (opts && opts->engine && opts->engine[0]) ? opts->engine : "auto";
    static const char* valid_engines[] = { "auto", "rapidocr", "tesseract", "pdfium_rapidocr", NULL };
    if (!ext_in(engine, valid_engines)) engine = "auto";
    const char* ocr_opt = (opts && opts->ocr && opts->ocr[0]) ? opts->ocr : NULL;
    const char* mode;
    if (ocr_opt) mode = ocr_opt;
    else if (strcmp(engine, "auto") != 0) mode = "offline";
    else mode = "api";
    if (strcmp(mode, "api") != 0 && strcmp(mode, "offline") != 0 && strcmp(mode, "off") != 0) mode = "api";
    snprintf(ctx.ocr_mode, sizeof(ctx.ocr_mode), "%s", mode);
    snprintf(ctx.engine, sizeof(ctx.engine), "%s", engine);
    if (strcmp(engine, "auto") != 0) snprintf(ctx.engine_requested, sizeof(ctx.engine_requested), "%s", engine);
    else if (strcmp(mode, "api") == 0) snprintf(ctx.engine_requested, sizeof(ctx.engine_requested), "%s", "api");
    else if (strcmp(mode, "off") == 0) snprintf(ctx.engine_requested, sizeof(ctx.engine_requested), "%s", "off");
    else snprintf(ctx.engine_requested, sizeof(ctx.engine_requested), "%s", "auto");
    ctx.token = resolve_token(opts);
    if (opts && opts->vision_url && opts->vision_url[0]) ctx.vision_url = xz_strdup(opts->vision_url);
    ctx.vision_timeout = (opts && opts->vision_timeout > 0) ? opts->vision_timeout : 0;
    if (opts && opts->case_id && opts->case_id[0]) ctx.case_id = xz_strdup(opts->case_id);
    else {
        const char* e = xz_env("XIZHAO_CASE_ID");
        if (e && e[0]) ctx.case_id = xz_strdup(e);
    }
    if (opts && opts->evidence_id && opts->evidence_id[0]) ctx.evidence_id = xz_strdup(opts->evidence_id);
    else {
        const char* e = xz_env("XIZHAO_EVIDENCE_ID");
        if (e && e[0]) ctx.evidence_id = xz_strdup(e);
    }
    if (opts && opts->db && opts->db[0]) ctx.db_path = xz_strdup(opts->db);

    PageList pages;
    pages_init(&pages);
    NoteList notes;
    notes_init(&notes);
    EngList engines;
    engines_init(&engines);
    char* engine_out = NULL;
    char* err_out = NULL;

    char* js = NULL;
    if (!in_path || !in_path[0] || !xz_file_exists(in_path)) {
        char* e = dup_printf("文件不存在：%s", in_path ? in_path : "");
        js = build_result_json(&ctx, 0, "none", NULL, e, &notes, &engines);
        free(e);
    } else {
        char ext[32];
        xz_get_ext_lower(in_path, ext, sizeof(ext));
        int kind = sniff_kind(in_path, ext);
        if (kind == 2) {
            /* 检查是否为 docx（zip 中存在 word/ 前缀成员） */
            size_t flen = 0;
            int trunc = 0;
            unsigned char* fd = xz_read_file(in_path, 512u * 1024u * 1024u, &flen, &trunc);
            (void)trunc;
            int is_docx = 0;
            if (fd) {
                XzZip z;
                if (xz_zip_open(&z, fd, flen) == 0) {
                    if (xz_zip_has_prefix(&z, "word/")) is_docx = 1;
                    xz_zip_close(&z);
                }
                free(fd);
            }
            kind = is_docx ? 5 : 0;
        }
        int ok = 0;
        if (kind == 1) {
            ok = parse_pdf(&ctx, in_path, &pages, &engine_out, &notes, &engines, &err_out);
        } else if (kind == 5) {
            ok = parse_docx(in_path, &pages, &engine_out, &notes, &engines, &err_out);
        } else if (kind == 3) {
            if (strcmp(ctx.ocr_mode, "api") == 0)
                ok = parse_image_api(&ctx, in_path, ext, &pages, &engine_out, &notes, &engines, &err_out);
            else
                ok = parse_image_offline(&ctx, in_path, ext, &pages, &engine_out, &notes, &engines, &err_out);
        } else if (kind == 4) {
            ok = parse_plain(in_path, &pages, &engine_out, &notes, &engines, &err_out);
        } else {
            char* e = dup_printf("不支持的文件类型：%s", ext[0] ? ext : "unknown");
            js = build_result_from_pages(&ctx, 0, "none", &pages, e, &notes, &engines);
            free(e);
        }
        if (!js) {
            js = build_result_from_pages(&ctx, ok, engine_out ? engine_out : "none", &pages,
                                         err_out ? err_out : "", &notes, &engines);
        }
    }
    free(engine_out);
    free(err_out);
    pages_free(&pages);
    notes_free(&notes);
    engines_free(&engines);
    free(ctx.token);
    free(ctx.vision_url);
    free(ctx.case_id);
    free(ctx.evidence_id);
    free(ctx.db_path);
    return js;
}
