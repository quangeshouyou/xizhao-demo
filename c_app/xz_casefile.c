/* xz_casefile.c - 犀照「卷宗一键组卷 / 归档体检」
 * 只读汇总真实案件数据 -> 确定性三卷组卷 -> 缺项体检 -> 可选大模型补充（反幻觉、失败透明）
 * -> C 侧拼装 Markdown。不写 DB/文件。详见 xz_casefile.h。
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /casefile/build -> XzCaseFile（只读计算）
 * 兼容：C99 / OHOS clang（无多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_casefile.h"

#define MAX_DOCS       80
#define MAX_EVID       80
#define MAX_EITEMS     40
#define MAX_REPS       24
#define MAX_MSRS       24
#define MAX_DLS        32
#define MAX_ITEMS      160
#define MAX_CAND       120
#define CAND_BUDGET    6400
#define MAX_MISSING    40
#define MAX_CHECK      24
#define MAX_WARN       10
#define MAX_AI_MISSING 8
#define MAX_AI_NOTES   5
#define MODEL_OUT_CAP  (64 * 1024)
#define MSG_CAP        1024

/* ================= 数据结构 ================= */
typedef struct {
    char ref_id[160];
    char type[24];
    char title[180];
    char snippet[320];
} Cand;

typedef struct {
    char id[96];
    char type[96];
    char title[200];
    char status[32];
    char date[32];
    char snippet[200];
    int pages;
    int cls;
} DocRec;

typedef struct {
    char id[96];
    char code[64];
    char type[96];
    char date[32];
    char desc[220];
    int pages;
    int cls;
} EvRec;

typedef struct {
    char id[96];
    char kind[48];
    char label[160];
    char note[200];
    char date[32];
    int pages;
} EItemRec;

typedef struct {
    char id[96];
    char title[160];
    char date[32];
    int pages;
} RepRec;

typedef struct {
    char id[96];
    char type[96];
    char status[32];
    char date[32];
} MsrRec;

typedef struct {
    char id[96];
    char node[120];
    char due[32];
    char status[32];
} DlRec;

enum {
    DC_EDOC = 0, DC_LIST, DC_CONCLUSION, DC_EXPERT, DC_INSPECT, DC_INTERROG,
    DC_INQUIRY, DC_MEASURE, DC_ACCEPT, DC_REPORT, DC_OTHER, DC_N
};
enum { EC_AUDIO = 0, EC_SCENE, EC_ELEC, EC_PHYS, EC_N };

typedef struct {
    int order;
    char title[200];
    char doc_type[64];
    char ref[160];
    char date[32];
    int pages_estimate;
    int missing;
    char source[16];
} Item;

typedef struct {
    int volume_no;
    char name[64];
    Item items[MAX_ITEMS];
    int n_items;
    int pages_total;
} Volume;

typedef struct {
    char item[160];
    char category[48];
    char reason[400];
    char priority[12];
    char suggestion[300];
    char refs[4][160];
    int n_refs;
} Missing;

typedef struct {
    char item[160];
    int ok; /* 1=true 0=false 2=unknown */
    char detail[300];
} Check;

typedef struct {
    char case_id[128];
    char case_no[96];
    char case_title[240];
    char case_type[64];
    char case_status[48];
    char severity[32];
    char owner[96];
    char occurred[32];
    char created[32];
    char case_summary[600];

    DocRec docs[MAX_DOCS];
    int n_docs;
    int docs_trunc;
    EvRec evid[MAX_EVID];
    int n_evid;
    int evid_trunc;
    EItemRec eitems[MAX_EITEMS];
    int n_eitems;
    RepRec reps[MAX_REPS];
    int n_reps;
    MsrRec msrs[MAX_MSRS];
    int n_msrs;
    DlRec dls[MAX_DLS];
    int n_dls;
    int has_accept_event;
    int finance_count;
    int db_error;

    Cand cands[MAX_CAND];
    int n_cands;
    int cand_bytes;

    Volume vols[3];
    int vol_trunc;

    Missing missing[MAX_MISSING];
    int n_missing;
    Check checks[MAX_CHECK];
    int n_check;
    char warnings[MAX_WARN][240];
    int n_warn;

    int include_pages;
    int ai_enhanced;
    char ai_error[520];
    char ai_summary[300];
    char ai_notes[MAX_AI_NOTES][220];
    int n_ai_notes;
} State;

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
    cJSON_AddStringToObject(r, "tool", "case_file");
    cJSON_AddStringToObject(r, "code", code ? code : "DB_ERROR");
    cJSON_AddStringToObject(r, "message", msg ? msg : "未知错误");
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

static cJSON* obj_get(cJSON* o, const char* k) {
    return (o && cJSON_IsObject(o)) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
}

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

static const char* txt_col(sqlite3_stmt* st, int idx) {
    const unsigned char* v = S.column_text(st, idx);
    return v ? (const char*)v : "";
}

static void sappend(char* buf, size_t cap, const char* s) {
    size_t n;
    if (!buf || cap == 0 || !s || !s[0]) return;
    n = strlen(buf);
    if (n + 1 >= cap) return;
    snprintf(buf + n, cap - n, "%s", s);
}

static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[2048];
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

static int ci_eq(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
        a++; b++;
    }
    return (*a == '\0' && *b == '\0');
}

/* 动态字符串缓冲（Markdown 拼装） */
typedef struct {
    char* p;
    size_t len;
    size_t cap;
    int oom;
} Buf;

static void buf_init(Buf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }

static void buf_reserve(Buf* b, size_t extra) {
    size_t need, nc;
    char* np;
    if (b->oom) return;
    need = b->len + extra + 1;
    if (need <= b->cap) return;
    nc = b->cap ? b->cap * 2 : 2048;
    while (nc < need) nc *= 2;
    np = (char*)realloc(b->p, nc);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = nc;
}

static void buf_addn(Buf* b, const char* s, size_t n) {
    if (b->oom || !s || n == 0) return;
    buf_reserve(b, n);
    if (b->oom) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void buf_add(Buf* b, const char* s) {
    if (s) buf_addn(b, s, strlen(s));
}

static void buf_addf(Buf* b, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= sizeof(tmp)) n = (int)sizeof(tmp) - 1;
    buf_addn(b, tmp, (size_t)n);
}

static void buf_cell(Buf* b, const char* s) {
    const char* p;
    if (!s) return;
    for (p = s; *p; p++) {
        if (*p == '|') buf_add(b, "\\|");
        else if (*p == '\n' || *p == '\r' || *p == '\t') buf_add(b, " ");
        else buf_addn(b, p, 1);
    }
}

static void buf_free(Buf* b) { if (b->p) free(b->p); b->p = NULL; b->len = 0; b->cap = 0; }

/* ================= 只读 DB 辅助 ================= */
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

static int str_has_any(const char* s, const char* const* keys, int n) {
    int i;
    if (!s || !s[0]) return 0;
    for (i = 0; i < n; i++) {
        if (keys[i] && keys[i][0] && strstr(s, keys[i])) return 1;
    }
    return 0;
}

static int dt_has(const char* type, const char* title, const char* const* keys, int n) {
    return str_has_any(type, keys, n) || str_has_any(title, keys, n);
}

/* 文书归类（第一卷/第二卷/第三卷槽位） */
static const char* const K_EDOC_CN[] = { "视听资料", "电子数据", "电子物证", "提取说明", "检查笔录" };
static const char* const K_LIST_CN[] = { "扣押", "清单", "发还", "移交", "调取" };
static const char* const K_CONC_CN[] = { "起诉", "结案", "撤销", "终止侦查" };
static const char* const K_EXPERT_CN[] = { "鉴定", "认定", "评估", "检验" };
static const char* const K_INSPECT_CN[] = { "勘验", "勘查", "检查", "辨认", "现场" };
static const char* const K_INTERROG_CN[] = { "讯问", "审讯" };
static const char* const K_INQUIRY_CN[] = { "询问", "证人", "证言" };
static const char* const K_MEASURE_CN[] = { "拘留", "逮捕", "取保", "监视居住", "拘传", "传唤", "强制措施" };
static const char* const K_ACCEPT_CN[] = { "立案", "受案" };
static const char* const K_REPORT_CN[] = { "报案", "控告", "举报", "移送" };
static const char* const K_AUDIO_CN[] = { "视频", "监控", "录像", "录音", "音频", "视听" };
static const char* const K_SCENE_CN[] = { "三维", "点云", "现场", "照片", "勘验", "勘查", "重建" };
static const char* const K_ELEC_CN[] = { "电子", "数据", "手机", "电脑", "网络", "存储", "介质", "通讯", "聊天", "交易" };
static const char* const K_FIN_CN[] = { "资金", "流水", "银行", "转账", "交易", "支付" };
static const char* const K_AVDOC_CN[] = { "视听", "录音", "录像", "视频", "调取" };
static const char* const K_EDDOC_CN[] = { "电子数据", "电子物证", "检查笔录", "提取说明" };

static int classify_doc(const char* type, const char* title) {
    if (dt_has(type, title, K_EDOC_CN, 5)) return DC_EDOC;
    if (dt_has(type, title, K_LIST_CN, 5)) return DC_LIST;
    if (dt_has(type, title, K_CONC_CN, 4)) return DC_CONCLUSION;
    if (dt_has(type, title, K_EXPERT_CN, 4)) return DC_EXPERT;
    if (dt_has(type, title, K_INSPECT_CN, 5)) return DC_INSPECT;
    if (dt_has(type, title, K_INTERROG_CN, 2)) return DC_INTERROG;
    if (dt_has(type, title, K_INQUIRY_CN, 3)) return DC_INQUIRY;
    if (dt_has(type, title, K_MEASURE_CN, 7)) return DC_MEASURE;
    if (dt_has(type, title, K_ACCEPT_CN, 2)) return DC_ACCEPT;
    if (dt_has(type, title, K_REPORT_CN, 4)) return DC_REPORT;
    return DC_OTHER;
}

static int classify_evidence(const char* type, const char* desc) {
    if (str_has_any(type, K_AUDIO_CN, 6) || str_has_any(desc, K_AUDIO_CN, 6)) return EC_AUDIO;
    if (str_has_any(type, K_SCENE_CN, 7) || str_has_any(desc, K_SCENE_CN, 7)) return EC_SCENE;
    if (str_has_any(type, K_ELEC_CN, 10) || str_has_any(desc, K_ELEC_CN, 10)) return EC_ELEC;
    return EC_PHYS;
}

static int est_pages_from_len(size_t len, int per_page, int cap) {
    size_t p = (len + (size_t)per_page) / (size_t)(per_page + 1);
    if (p < 1) p = 1;
    if (p > (size_t)cap) p = (size_t)cap;
    return (int)p;
}

static void cand_add(State* st, const char* ref, const char* type, const char* title, const char* snippet) {
    int i, cost;
    if (!st || !ref || !ref[0]) return;
    if (st->n_cands >= MAX_CAND) return;
    for (i = 0; i < st->n_cands; i++) {
        if (strcmp(st->cands[i].ref_id, ref) == 0) return;
    }
    if (st->cand_bytes >= CAND_BUDGET) return;
    memset(&st->cands[st->n_cands], 0, sizeof(st->cands[st->n_cands]));
    clip_utf8(st->cands[st->n_cands].ref_id, sizeof(st->cands[st->n_cands].ref_id), ref, 150);
    snprintf(st->cands[st->n_cands].type, sizeof(st->cands[st->n_cands].type), "%s", type ? type : "item");
    clip_utf8(st->cands[st->n_cands].title, sizeof(st->cands[st->n_cands].title), title, 96);
    clip_utf8(st->cands[st->n_cands].snippet, sizeof(st->cands[st->n_cands].snippet), snippet, 192);
    cost = 40 + (int)strlen(st->cands[st->n_cands].ref_id) + (int)strlen(st->cands[st->n_cands].title) + (int)strlen(st->cands[st->n_cands].snippet);
    if (st->cand_bytes + cost > CAND_BUDGET) return;
    st->cand_bytes += cost;
    st->n_cands++;
}

static int cand_find(const State* st, const char* ref) {
    int i;
    if (!ref || !ref[0]) return -1;
    for (i = 0; i < st->n_cands; i++) {
        if (strcmp(st->cands[i].ref_id, ref) == 0) return i;
    }
    return -1;
}

static void warn_add(State* st, const char* msg) {
    if (st->n_warn >= MAX_WARN || !msg || !msg[0]) return;
    clip_utf8(st->warnings[st->n_warn], 230, msg, 220);
    if (st->warnings[st->n_warn][0]) st->n_warn++;
}

/* ================= 数据加载（只读，调用方持 DbLock） ================= */
static int load_case(State* st, const char* case_in) {
    sqlite3_stmt* stmt = NULL;
    int rc = 0;
    if (!table_exists_locked("cases")) return -1;
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
        "COALESCE(severity,''), COALESCE(owner,''), COALESCE(summary,''), COALESCE(occurred_at,''), "
        "COALESCE(created_at,'') FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &stmt, NULL) != SQLITE_OK)
        return -1;
    S.bind_text(stmt, 1, case_in, -1, SQLITE_TRANSIENT);
    S.bind_text(stmt, 2, case_in, -1, SQLITE_TRANSIENT);
    if (S.step(stmt) == SQLITE_ROW) {
        snprintf(st->case_id, sizeof(st->case_id), "%s", txt_col(stmt, 0));
        clip_utf8(st->case_no, sizeof(st->case_no), txt_col(stmt, 1), 90);
        clip_utf8(st->case_title, sizeof(st->case_title), txt_col(stmt, 2), 230);
        clip_utf8(st->case_type, sizeof(st->case_type), txt_col(stmt, 3), 60);
        clip_utf8(st->case_status, sizeof(st->case_status), txt_col(stmt, 4), 44);
        clip_utf8(st->severity, sizeof(st->severity), txt_col(stmt, 5), 28);
        clip_utf8(st->owner, sizeof(st->owner), txt_col(stmt, 6), 90);
        clip_utf8(st->case_summary, sizeof(st->case_summary), txt_col(stmt, 7), 580);
        clip_utf8(st->occurred, sizeof(st->occurred), txt_col(stmt, 8), 30);
        clip_utf8(st->created, sizeof(st->created), txt_col(stmt, 9), 30);
        rc = 1;
    }
    S.finalize(stmt);
    return rc;
}

static void load_docs(State* st) {
    sqlite3_stmt* stmt = NULL;
    char sql[512];
    if (!table_exists_locked("documents")) return;
    snprintf(sql, sizeof(sql),
        "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(content,''), "
        "COALESCE(created_at,'') FROM documents WHERE case_id=? ORDER BY created_at ASC, id ASC");
    if (S.prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) { st->db_error = 1; return; }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        DocRec* d;
        char ref[160], snip[400], tbuf[300];
        if (st->n_docs >= MAX_DOCS) { st->docs_trunc = 1; break; }
        d = &st->docs[st->n_docs];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", txt_col(stmt, 0));
        clip_utf8(d->type, sizeof(d->type), txt_col(stmt, 1), 90);
        clip_utf8(d->title, sizeof(d->title), txt_col(stmt, 2), 190);
        clip_utf8(d->status, sizeof(d->status), txt_col(stmt, 3), 28);
        clip_utf8(d->date, sizeof(d->date), txt_col(stmt, 5), 30);
        d->pages = est_pages_from_len(strlen(txt_col(stmt, 4)), 799, 100);
        d->cls = classify_doc(d->type, d->title);
        snprintf(ref, sizeof(ref), "document:%s", d->id);
        snip[0] = 0;
        if (d->type[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), d->type); sappend(snip, sizeof(snip), "；"); }
        if (d->status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), d->status); sappend(snip, sizeof(snip), "；"); }
        if (d->date[0]) { sappend(snip, sizeof(snip), "日期 "); sappend(snip, sizeof(snip), d->date); sappend(snip, sizeof(snip), "；"); }
        if (st->n_cands < MAX_CAND) {
            clip_utf8(snip + strlen(snip), sizeof(snip) - strlen(snip), txt_col(stmt, 4), 100);
        }
        if (d->title[0]) snprintf(tbuf, sizeof(tbuf), "%s", d->title);
        else snprintf(tbuf, sizeof(tbuf), "%s", d->type[0] ? d->type : "未命名文书");
        cand_add(st, ref, "document", tbuf, snip);
        st->n_docs++;
    }
    S.finalize(stmt);
}

static void load_evidence(State* st) {
    sqlite3_stmt* stmt = NULL;
    char sql[512];
    if (!table_exists_locked("evidence")) return;
    snprintf(sql, sizeof(sql),
        "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(status,''), COALESCE(source,''), "
        "COALESCE(description,''), COALESCE(collected_at,'') FROM evidence WHERE case_id=? "
        "ORDER BY collected_at ASC, id ASC");
    if (S.prepare_v2(g_db, sql, -1, &stmt, NULL) != SQLITE_OK) { st->db_error = 1; return; }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        EvRec* e;
        char ref[160], snip[400], tbuf[300];
        if (st->n_evid >= MAX_EVID) { st->evid_trunc = 1; break; }
        e = &st->evid[st->n_evid];
        memset(e, 0, sizeof(*e));
        snprintf(e->id, sizeof(e->id), "%s", txt_col(stmt, 0));
        clip_utf8(e->code, sizeof(e->code), txt_col(stmt, 1), 60);
        clip_utf8(e->type, sizeof(e->type), txt_col(stmt, 2), 90);
        clip_utf8(e->date, sizeof(e->date), txt_col(stmt, 6), 30);
        clip_utf8(e->desc, sizeof(e->desc), txt_col(stmt, 5), 210);
        e->pages = 1;
        e->cls = classify_evidence(e->type, e->desc);
        snprintf(ref, sizeof(ref), "evidence:%s", e->id);
        snip[0] = 0;
        if (txt_col(stmt, 3)[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), txt_col(stmt, 3)); sappend(snip, sizeof(snip), "；"); }
        if (txt_col(stmt, 4)[0]) { sappend(snip, sizeof(snip), "来源 "); sappend(snip, sizeof(snip), txt_col(stmt, 4)); sappend(snip, sizeof(snip), "；"); }
        if (e->date[0]) { sappend(snip, sizeof(snip), "采集 "); sappend(snip, sizeof(snip), e->date); sappend(snip, sizeof(snip), "；"); }
        if (e->desc[0]) sappend(snip, sizeof(snip), e->desc);
        tbuf[0] = 0;
        if (e->code[0]) { sappend(tbuf, sizeof(tbuf), e->code); sappend(tbuf, sizeof(tbuf), " "); }
        sappend(tbuf, sizeof(tbuf), e->type[0] ? e->type : "证据");
        cand_add(st, ref, "evidence", tbuf, snip);
        st->n_evid++;
    }
    S.finalize(stmt);
}

static void load_eitems(State* st) {
    sqlite3_stmt* stmt = NULL;
    if (!table_exists_locked("evidence_items")) return;
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(kind,''), COALESCE(label,''), COALESCE(note,''), COALESCE(created_at,'') "
        "FROM evidence_items WHERE case_id=? ORDER BY created_at ASC, id ASC", -1, &stmt, NULL) != SQLITE_OK) {
        st->db_error = 1; return;
    }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        EItemRec* it;
        char ref[160], snip[300], tbuf[200];
        if (st->n_eitems >= MAX_EITEMS) break;
        it = &st->eitems[st->n_eitems];
        memset(it, 0, sizeof(*it));
        snprintf(it->id, sizeof(it->id), "%s", txt_col(stmt, 0));
        clip_utf8(it->kind, sizeof(it->kind), txt_col(stmt, 1), 44);
        clip_utf8(it->label, sizeof(it->label), txt_col(stmt, 2), 150);
        clip_utf8(it->note, sizeof(it->note), txt_col(stmt, 3), 190);
        clip_utf8(it->date, sizeof(it->date), txt_col(stmt, 4), 30);
        it->pages = 1;
        snprintf(ref, sizeof(ref), "evidence_item:%s", it->id);
        snip[0] = 0;
        if (it->kind[0]) { sappend(snip, sizeof(snip), "类别 "); sappend(snip, sizeof(snip), it->kind); sappend(snip, sizeof(snip), "；"); }
        if (it->note[0]) sappend(snip, sizeof(snip), it->note);
        if (it->label[0]) snprintf(tbuf, sizeof(tbuf), "%s", it->label);
        else snprintf(tbuf, sizeof(tbuf), "%s", it->kind[0] ? it->kind : "证物条目");
        cand_add(st, ref, "evidence_item", tbuf, snip);
        st->n_eitems++;
    }
    S.finalize(stmt);
}

static void load_reports(State* st) {
    sqlite3_stmt* stmt = NULL;
    if (!table_exists_locked("interrogation_reports")) return;
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(focus,''), COALESCE(overview,''), COALESCE(created_at,'') "
        "FROM interrogation_reports WHERE case_id=? ORDER BY created_at ASC, id ASC", -1, &stmt, NULL) != SQLITE_OK) {
        st->db_error = 1; return;
    }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        RepRec* r;
        char ref[160], snip[400], tbuf[300];
        if (st->n_reps >= MAX_REPS) break;
        r = &st->reps[st->n_reps];
        memset(r, 0, sizeof(*r));
        snprintf(r->id, sizeof(r->id), "%s", txt_col(stmt, 0));
        clip_utf8(r->title, sizeof(r->title), txt_col(stmt, 1), 150);
        clip_utf8(r->date, sizeof(r->date), txt_col(stmt, 3), 30);
        r->pages = est_pages_from_len(strlen(txt_col(stmt, 2)), 1199, 30);
        snprintf(ref, sizeof(ref), "report:%s", r->id);
        snip[0] = 0;
        if (r->date[0]) { sappend(snip, sizeof(snip), "日期 "); sappend(snip, sizeof(snip), r->date); sappend(snip, sizeof(snip), "；"); }
        clip_utf8(snip + strlen(snip), sizeof(snip) - strlen(snip), txt_col(stmt, 2), 140);
        if (r->title[0]) snprintf(tbuf, sizeof(tbuf), "%s", r->title);
        else snprintf(tbuf, sizeof(tbuf), "%s", "讯问/询问报告");
        cand_add(st, ref, "report", tbuf, snip);
        st->n_reps++;
    }
    S.finalize(stmt);
}

static void load_measures(State* st) {
    sqlite3_stmt* stmt = NULL;
    if (!table_exists_locked("measures")) return;
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(type,''), COALESCE(status,''), COALESCE(start_at,''), COALESCE(legal_basis,'') "
        "FROM measures WHERE case_id=? ORDER BY start_at ASC, id ASC", -1, &stmt, NULL) != SQLITE_OK) {
        st->db_error = 1; return;
    }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        MsrRec* m;
        char ref[160], snip[300], tbuf[240];
        if (st->n_msrs >= MAX_MSRS) break;
        m = &st->msrs[st->n_msrs];
        memset(m, 0, sizeof(*m));
        snprintf(m->id, sizeof(m->id), "%s", txt_col(stmt, 0));
        clip_utf8(m->type, sizeof(m->type), txt_col(stmt, 1), 90);
        clip_utf8(m->status, sizeof(m->status), txt_col(stmt, 2), 28);
        clip_utf8(m->date, sizeof(m->date), txt_col(stmt, 3), 30);
        snprintf(ref, sizeof(ref), "measure:%s", m->id);
        snip[0] = 0;
        if (m->status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), m->status); sappend(snip, sizeof(snip), "；"); }
        if (m->date[0]) { sappend(snip, sizeof(snip), "开始 "); sappend(snip, sizeof(snip), m->date); sappend(snip, sizeof(snip), "；"); }
        if (txt_col(stmt, 4)[0]) { sappend(snip, sizeof(snip), "依据 "); sappend(snip, sizeof(snip), txt_col(stmt, 4)); }
        snprintf(tbuf, sizeof(tbuf), "强制措施：%s", m->type[0] ? m->type : "未注明");
        cand_add(st, ref, "measure", tbuf, snip);
        st->n_msrs++;
    }
    S.finalize(stmt);
}

static void load_deadlines(State* st) {
    sqlite3_stmt* stmt = NULL;
    if (!table_exists_locked("deadlines")) return;
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,'') "
        "FROM deadlines WHERE case_id=? ORDER BY due_at ASC, id ASC", -1, &stmt, NULL) != SQLITE_OK) {
        st->db_error = 1; return;
    }
    S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
    while (S.step(stmt) == SQLITE_ROW) {
        DlRec* d;
        char ref[160], snip[240], tbuf[160];
        if (st->n_dls >= MAX_DLS) break;
        d = &st->dls[st->n_dls];
        memset(d, 0, sizeof(*d));
        snprintf(d->id, sizeof(d->id), "%s", txt_col(stmt, 0));
        clip_utf8(d->node, sizeof(d->node), txt_col(stmt, 1), 110);
        clip_utf8(d->due, sizeof(d->due), txt_col(stmt, 2), 30);
        clip_utf8(d->status, sizeof(d->status), txt_col(stmt, 3), 28);
        snprintf(ref, sizeof(ref), "deadline:%s", d->id);
        snip[0] = 0;
        if (d->due[0]) { sappend(snip, sizeof(snip), "到期 "); sappend(snip, sizeof(snip), d->due); sappend(snip, sizeof(snip), "；"); }
        if (d->status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), d->status); }
        snprintf(tbuf, sizeof(tbuf), "%s", d->node[0] ? d->node : "期限节点");
        cand_add(st, ref, "deadline", tbuf, snip);
        st->n_dls++;
    }
    S.finalize(stmt);
}

static void load_events_and_finance(State* st) {
    sqlite3_stmt* stmt = NULL;
    if (table_exists_locked("case_events")) {
        if (S.prepare_v2(g_db, "SELECT COALESCE(kind,'') FROM case_events WHERE case_id=? ORDER BY seq ASC LIMIT 300",
                         -1, &stmt, NULL) == SQLITE_OK) {
            S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
            while (S.step(stmt) == SQLITE_ROW) {
                if (strstr(txt_col(stmt, 0), "受理")) st->has_accept_event = 1;
            }
            S.finalize(stmt);
            stmt = NULL;
        }
    }
    if (table_exists_locked("finance_transactions")) {
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM finance_transactions WHERE case_id=?", -1, &stmt, NULL) == SQLITE_OK) {
            S.bind_text(stmt, 1, st->case_id, -1, SQLITE_TRANSIENT);
            if (S.step(stmt) == SQLITE_ROW) st->finance_count = (int)S.column_int(stmt, 0);
            S.finalize(stmt);
            stmt = NULL;
        }
    }
}

/* ================= 确定性组卷 ================= */
static void vol_add(State* st, Volume* v, const char* title, const char* doc_type,
                    const char* ref, const char* date, int pages, int missing, const char* source) {
    Item* it;
    if (v->n_items >= MAX_ITEMS) { st->vol_trunc = 1; return; }
    it = &v->items[v->n_items];
    memset(it, 0, sizeof(*it));
    it->order = v->n_items + 1;
    clip_utf8(it->title, sizeof(it->title), title ? title : "", 190);
    clip_utf8(it->doc_type, sizeof(it->doc_type), doc_type ? doc_type : "", 56);
    snprintf(it->ref, sizeof(it->ref), "%s", ref ? ref : "");
    clip_utf8(it->date, sizeof(it->date), date ? date : "", 26);
    if (!st->include_pages) pages = 0;
    it->pages_estimate = pages;
    it->missing = missing ? 1 : 0;
    snprintf(it->source, sizeof(it->source), "%s", source ? source : "placeholder");
    v->pages_total += it->pages_estimate;
    v->n_items++;
}

static void vol_add_ph(State* st, Volume* v, const char* title, const char* doc_type) {
    vol_add(st, v, title, doc_type, "", "", 0, 1, "placeholder");
}

static void build_volumes(State* st) {
    Volume* v;
    int i;
    char ref[160], tbuf[300];

    memset(st->vols, 0, sizeof(st->vols));

    /* ---------- 第一卷 诉讼文书卷 ---------- */
    v = &st->vols[0];
    v->volume_no = 1;
    snprintf(v->name, sizeof(v->name), "%s", "第一卷 诉讼文书卷");
    vol_add(st, v, "卷宗封面", "卷宗封面", "", "", 1, 0, "placeholder");
    vol_add(st, v, "卷内目录", "卷内目录", "", "", 1, 0, "placeholder");

    /* 受案/立案文书 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_ACCEPT) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "受案登记表/立案决定书", "受案立案文书");
    }
    /* 报案/控告/移送材料 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_REPORT) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "报案/控告/移送材料", "案件来源材料");
    }
    /* 询问笔录 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_INQUIRY) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "询问笔录/证人证言", "询问笔录");
    }
    /* 讯问笔录/讯问报告 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_INTERROG) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        for (i = 0; i < st->n_reps; i++) {
            RepRec* r = &st->reps[i];
            snprintf(ref, sizeof(ref), "report:%s", r->id);
            snprintf(tbuf, sizeof(tbuf), "讯问/询问报告：%s", r->title[0] ? r->title : "未命名");
            vol_add(st, v, tbuf, "讯问/询问报告", ref, r->date, r->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "讯问笔录/讯问报告", "讯问笔录");
    }
    /* 勘验检查/辨认笔录 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_INSPECT) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "勘验检查/辨认笔录", "勘验检查笔录");
    }
    /* 鉴定意见 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_EXPERT) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "鉴定意见（如适用）", "鉴定意见");
    }
    /* 强制措施文书 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_MEASURE) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        for (i = 0; i < st->n_msrs; i++) {
            MsrRec* m = &st->msrs[i];
            snprintf(ref, sizeof(ref), "measure:%s", m->id);
            snprintf(tbuf, sizeof(tbuf), "强制措施：%s", m->type[0] ? m->type : "未注明");
            vol_add(st, v, tbuf, "强制措施文书", ref, m->date, 1, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "强制措施文书", "强制措施文书");
    }
    /* 起诉意见书/结案文书 */
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_CONCLUSION) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "起诉意见书/结案文书", "结案文书");
    }
    /* 其他文书 */
    for (i = 0; i < st->n_docs; i++) {
        DocRec* d = &st->docs[i];
        if (d->cls != DC_OTHER) continue;
        snprintf(ref, sizeof(ref), "document:%s", d->id);
        vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
    }

    /* ---------- 第二卷 证据材料卷 ---------- */
    v = &st->vols[1];
    v->volume_no = 2;
    snprintf(v->name, sizeof(v->name), "%s", "第二卷 证据材料卷");
    {
        int n = 0;
        for (i = 0; i < st->n_evid; i++) {
            EvRec* e = &st->evid[i];
            if (e->cls != EC_PHYS) continue;
            snprintf(ref, sizeof(ref), "evidence:%s", e->id);
            snprintf(tbuf, sizeof(tbuf), "%s%s%s", e->code[0] ? e->code : "", e->code[0] ? " " : "", e->type[0] ? e->type : "证据");
            vol_add(st, v, tbuf, "物证/书证", ref, e->date, e->pages, 0, "real");
            n++;
        }
        for (i = 0; i < st->n_eitems; i++) {
            EItemRec* it = &st->eitems[i];
            snprintf(ref, sizeof(ref), "evidence_item:%s", it->id);
            snprintf(tbuf, sizeof(tbuf), "%s", it->label[0] ? it->label : "证物条目");
            vol_add(st, v, tbuf, it->kind[0] ? it->kind : "物证", ref, it->date, it->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "物证/书证材料", "物证/书证");
    }
    {
        int n = 0;
        for (i = 0; i < st->n_evid; i++) {
            EvRec* e = &st->evid[i];
            if (e->cls != EC_SCENE) continue;
            snprintf(ref, sizeof(ref), "evidence:%s", e->id);
            snprintf(tbuf, sizeof(tbuf), "%s%s%s", e->code[0] ? e->code : "", e->code[0] ? " " : "", e->type[0] ? e->type : "现场材料");
            vol_add(st, v, tbuf, "现场勘验/图像材料", ref, e->date, e->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "现场勘验/照片/三维模型材料", "现场勘验材料");
    }
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_LIST) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "证据清单/扣押决定及扣押清单", "扣押清单");
    }

    /* ---------- 第三卷 视听资料与电子数据卷 ---------- */
    v = &st->vols[2];
    v->volume_no = 3;
    snprintf(v->name, sizeof(v->name), "%s", "第三卷 视听资料与电子数据卷");
    {
        int n = 0;
        for (i = 0; i < st->n_evid; i++) {
            EvRec* e = &st->evid[i];
            if (e->cls != EC_AUDIO) continue;
            snprintf(ref, sizeof(ref), "evidence:%s", e->id);
            snprintf(tbuf, sizeof(tbuf), "%s%s%s", e->code[0] ? e->code : "", e->code[0] ? " " : "", e->type[0] ? e->type : "视听资料");
            vol_add(st, v, tbuf, "视听资料", ref, e->date, e->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "视听资料", "视听资料");
    }
    {
        int n = 0;
        for (i = 0; i < st->n_evid; i++) {
            EvRec* e = &st->evid[i];
            if (e->cls != EC_ELEC) continue;
            snprintf(ref, sizeof(ref), "evidence:%s", e->id);
            snprintf(tbuf, sizeof(tbuf), "%s%s%s", e->code[0] ? e->code : "", e->code[0] ? " " : "", e->type[0] ? e->type : "电子数据");
            vol_add(st, v, tbuf, "电子数据", ref, e->date, e->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "电子数据", "电子数据");
    }
    {
        int n = 0;
        for (i = 0; i < st->n_docs; i++) {
            DocRec* d = &st->docs[i];
            if (d->cls != DC_EDOC) continue;
            snprintf(ref, sizeof(ref), "document:%s", d->id);
            vol_add(st, v, d->title, d->type, ref, d->date, d->pages, 0, "real");
            n++;
        }
        if (!n) vol_add_ph(st, v, "视听资料说明/电子数据检查笔录", "视听电子说明");
    }
}

/* ================= 归档体检 ================= */
static void add_missing(State* st, const char* item, const char* category, const char* reason,
                        const char* priority, const char* suggestion, const char* ref) {
    int i;
    Missing* m;
    if (!st || st->n_missing >= MAX_MISSING || !item || !item[0]) return;
    for (i = 0; i < st->n_missing; i++) {
        if (strcmp(st->missing[i].item, item) == 0) return;
    }
    m = &st->missing[st->n_missing];
    memset(m, 0, sizeof(*m));
    clip_utf8(m->item, sizeof(m->item), item, 150);
    clip_utf8(m->category, sizeof(m->category), category ? category : "通用", 44);
    clip_utf8(m->reason, sizeof(m->reason), reason ? reason : "", 380);
    snprintf(m->priority, sizeof(m->priority), "%s", priority ? priority : "medium");
    clip_utf8(m->suggestion, sizeof(m->suggestion), suggestion ? suggestion : "", 290);
    if (ref && ref[0]) {
        snprintf(m->refs[0], sizeof(m->refs[0]), "%s", ref);
        m->n_refs = 1;
    }
    st->n_missing++;
}

static void add_check(State* st, const char* item, int ok, const char* detail) {
    Check* c;
    if (!st || st->n_check >= MAX_CHECK || !item || !item[0]) return;
    c = &st->checks[st->n_check];
    memset(c, 0, sizeof(*c));
    clip_utf8(c->item, sizeof(c->item), item, 150);
    c->ok = ok;
    clip_utf8(c->detail, sizeof(c->detail), detail ? detail : "", 290);
    st->n_check++;
}

static void build_checks(State* st) {
    int c_cls[DC_N];
    int e_cls[EC_N];
    int i, n = 0;
    int c_accept, c_report, c_inquiry, c_interrog, c_inspect, c_expert, c_measure, c_conclusion, c_list, c_edoc;
    int c_draft = 0, c_sealed = 0, c_overdue = 0;
    int e_audio, e_scene, e_elec, e_phys;
    int has_av_doc = 0, has_ed_doc = 0, has_fin = 0;
    int has_evidence;
    int is_transferred;
    int early_stage;
    int is_theft, is_fraud;
    char ref[160], tbuf[420], now[32] = "", first_overdue[160] = "", first_draft[160] = "";
    int first_overdue_set = 0, first_draft_set = 0;
    time_t tnow;
    struct tm* lt;
    const char* cid_ref;

    memset(c_cls, 0, sizeof(c_cls));
    memset(e_cls, 0, sizeof(e_cls));
    snprintf(ref, sizeof(ref), "case:%s", st->case_id);
    cid_ref = ref;

    for (i = 0; i < st->n_docs; i++) {
        DocRec* d = &st->docs[i];
        if (d->cls >= 0 && d->cls < DC_N) c_cls[d->cls]++;
        if (ci_eq(d->status, "DRAFT")) {
            c_draft++;
            if (!first_draft_set) { snprintf(first_draft, sizeof(first_draft), "document:%s", d->id); first_draft_set = 1; }
        } else if (ci_eq(d->status, "SEALED")) {
            c_sealed++;
        }
        if (dt_has(d->type, d->title, K_AVDOC_CN, 5)) has_av_doc = 1;
        if (dt_has(d->type, d->title, K_EDDOC_CN, 4)) has_ed_doc = 1;
        if (dt_has(d->type, d->title, K_FIN_CN, 6)) has_fin = 1;
    }
    for (i = 0; i < st->n_evid; i++) {
        EvRec* e = &st->evid[i];
        if (e->cls >= 0 && e->cls < EC_N) e_cls[e->cls]++;
        if (str_has_any(e->type, K_FIN_CN, 6) || str_has_any(e->desc, K_FIN_CN, 6)) has_fin = 1;
    }
    c_accept = c_cls[DC_ACCEPT];
    c_report = c_cls[DC_REPORT];
    c_inquiry = c_cls[DC_INQUIRY];
    c_interrog = c_cls[DC_INTERROG];
    c_inspect = c_cls[DC_INSPECT];
    c_expert = c_cls[DC_EXPERT];
    c_measure = c_cls[DC_MEASURE];
    c_conclusion = c_cls[DC_CONCLUSION];
    c_list = c_cls[DC_LIST];
    c_edoc = c_cls[DC_EDOC];
    e_audio = e_cls[EC_AUDIO];
    e_scene = e_cls[EC_SCENE];
    e_elec = e_cls[EC_ELEC];
    e_phys = e_cls[EC_PHYS];
    has_evidence = (st->n_evid + st->n_eitems) > 0;
    is_transferred = ci_eq(st->case_status, "TRANSFERRED");
    early_stage = ci_eq(st->case_status, "ACCEPTED") || ci_eq(st->case_status, "REGISTERED");
    is_theft = strstr(st->case_type, "THEFT") != NULL || strstr(st->case_title, "盗窃") != NULL;
    is_fraud = strstr(st->case_type, "FRAUD") != NULL || strstr(st->case_title, "诈骗") != NULL;

    tnow = time(NULL);
    lt = localtime(&tnow);
    if (lt) strftime(now, sizeof(now), "%Y-%m-%d %H:%M:%S", lt);
    for (i = 0; i < st->n_dls; i++) {
        DlRec* d = &st->dls[i];
        if (ci_eq(d->status, "PENDING") && d->due[0] && now[0] && strcmp(d->due, now) < 0) {
            c_overdue++;
            if (!first_overdue_set) { snprintf(first_overdue, sizeof(first_overdue), "deadline:%s", d->id); first_overdue_set = 1; }
        }
    }

    /* ---------- 缺项（按高/中/低插入） ---------- */
    if (!c_accept) {
        add_missing(st, "立案/不予立案决定文书", "受案立案",
                    "未在文书中检索到立案决定书或不予立案通知书",
                    "high", "补充受案登记表、立案决定书或不予立案通知书，并完成审批与签章", cid_ref);
    }
    if (!has_evidence) {
        add_missing(st, "证据材料", "证据材料",
                    "未登记任何证据（evidence / evidence_items 均为空）",
                    "high", "录入物证、书证、视听资料、电子数据等证据并完善提取与保管记录", cid_ref);
    }
    if (!(c_interrog > 0 || st->n_reps > 0)) {
        add_missing(st, "讯问笔录/讯问报告", "讯问询问",
                    "未检索到讯问类文书或讯问/询问报告",
                    "high", "补充犯罪嫌疑人讯问笔录或讯问报告，并由办案人员与当事人核对签名", cid_ref);
    }
    if (!c_conclusion) {
        if (is_transferred) {
            add_missing(st, "起诉意见书/结案文书", "结案文书",
                        "案件状态为 TRANSFERRED，但未检索到起诉意见书或结案文书",
                        "high", "补充起诉意见书或结案文书并完成签章", cid_ref);
        } else if (!early_stage) {
            add_missing(st, "起诉意见书/结案文书", "结案文书",
                        "案件尚未检索到起诉意见书或结案文书（侦查中可后续补充）",
                        "medium", "侦查终结时补充起诉意见书或结案文书并完成签章", cid_ref);
        }
    }
    if (!(st->n_msrs > 0 || c_measure > 0)) {
        if (!early_stage) {
            add_missing(st, "强制措施文书", "强制措施",
                        "案件已进入后续阶段，但未登记强制措施或检索到强制措施文书",
                        "high", "如已采取强制措施，补充拘留证、逮捕证、取保候审决定书等文书；如未采取请补充说明", cid_ref);
        }
    } else if (st->n_msrs > 0 && c_measure == 0) {
        add_missing(st, "强制措施法律文书", "强制措施",
                    "已登记强制措施但未检索到对应强制措施法律文书（如拘留证、逮捕证、取保候审决定书）",
                    "medium", "补充强制措施审批表及法律文书，并与措施登记核对一致", cid_ref);
    }
    if (!c_inquiry) {
        add_missing(st, "询问笔录/证人证言", "讯问询问",
                    "未检索到询问类文书或证人证言材料",
                    "medium", "如有被害人、证人，补充询问笔录并由被询问人核对签名", cid_ref);
    }
    if (!(c_inspect > 0 || e_scene > 0)) {
        add_missing(st, "勘验检查/辨认笔录", "现场勘查",
                    "未检索到现场勘验、检查、辨认笔录，也未登记现场照片/三维重建材料",
                    "medium", "补充现场勘验检查笔录、现场照片、现场图或辨认笔录", cid_ref);
    }
    if (!c_report) {
        add_missing(st, "报案/控告/移送材料", "案件来源",
                    "未检索到报案、控告、举报或移送等案件来源材料",
                    "medium", "补充报案笔录、受案登记表或移送案件通知书等来源材料（如系现场抓获/自首请补充说明）", cid_ref);
    }
    if (has_evidence && !c_list) {
        add_missing(st, "证据清单/扣押决定及扣押清单", "证据材料",
                    "已登记证据，但未检索到扣押决定、扣押清单或证据清单",
                    "medium", "对扣押、调取的证据补充扣押决定书、扣押清单、调取证据通知书，并逐项核对清单", cid_ref);
    }
    if (!c_expert && is_theft) {
        add_missing(st, "鉴定意见/价格认定", "类型专项",
                    "盗窃案件未检索到鉴定意见或价格认定材料",
                    "medium", "补充涉案财物价格认定/鉴定意见（如不涉及专门性问题请说明）", cid_ref);
    }
    if (e_audio > 0 && !has_av_doc) {
        add_missing(st, "视听资料调取/说明材料", "视听资料",
                    "已登记视听资料，但未检索到调取通知、提取说明或制作说明等材料",
                    "medium", "补充视听资料的调取手续、原始载体说明及制作说明，并记录完整性校验值", cid_ref);
    }
    if (e_elec > 0 && !has_ed_doc) {
        add_missing(st, "电子数据检查笔录", "电子数据",
                    "已登记电子数据，但未检索到电子数据检查笔录或提取固定清单",
                    "medium", "补充电子数据检查笔录、提取固定清单及完整性校验记录", cid_ref);
    }
    if (is_fraud && st->finance_count == 0 && !has_fin) {
        add_missing(st, "资金流向/交易记录材料", "类型专项",
                    "诈骗案件未检索到资金流水、交易记录或相关证据",
                    "medium", "补充涉案账户流水、转账记录、支付凭证等资金流向证据", cid_ref);
    }
    if (c_draft > 0) {
        snprintf(tbuf, sizeof(tbuf), "存在 %d 份状态为 DRAFT 的文书（草稿未签章），归档前须审核定稿并签章", c_draft);
        add_missing(st, "未签章/草稿文书", "文书签章", tbuf, "medium",
                    "对草稿状态文书审核定稿并完成审批签章（SEALED）后归档", first_draft_set ? first_draft : cid_ref);
    }
    if (c_overdue > 0) {
        snprintf(tbuf, sizeof(tbuf), "存在 %d 个已到期但仍未办结（PENDING）的期限节点", c_overdue);
        add_missing(st, "逾期未办结期限节点", "期限管理", tbuf, "medium",
                    "立即核对期限节点并补办相应法定手续，避免超期", first_overdue_set ? first_overdue : cid_ref);
    }
    if (!c_expert && is_fraud) {
        add_missing(st, "鉴定/审计意见（如适用）", "类型专项",
                    "诈骗案件未检索到电子数据鉴定或资金审计类意见（如适用可补充）",
                    "low", "如涉及电子数据、资金审计等专门性问题，补充相应鉴定/审计意见", cid_ref);
    }
    (void)n; (void)e_phys; (void)c_edoc;

    /* ---------- 检查清单 ---------- */
    {
        int info_ok = (st->case_no[0] && st->case_title[0] && st->case_type[0] && st->owner[0]);
        snprintf(tbuf, sizeof(tbuf), "案号 %s / 标题 %s / 类型 %s / 承办人 %s（%s）",
                 st->case_no[0] ? st->case_no : "缺", st->case_title[0] ? st->case_title : "缺",
                 st->case_type[0] ? st->case_type : "缺", st->owner[0] ? st->owner : "缺",
                 info_ok ? "基本齐全" : "存在缺项");
        add_check(st, "案件基本信息", info_ok ? 1 : 0, tbuf);
    }
    {
        int ok = (st->has_accept_event || c_accept > 0);
        if (st->has_accept_event) snprintf(tbuf, sizeof(tbuf), "案件事件记录中检索到受理登记；受案/立案类文书 %d 份", c_accept);
        else if (c_accept > 0) snprintf(tbuf, sizeof(tbuf), "检索到受案/立案类文书 %d 份（未检索到受理事件记录）", c_accept);
        else snprintf(tbuf, sizeof(tbuf), "未检索到受案登记事件记录或受案/立案类文书");
        add_check(st, "受案登记", ok ? 1 : 0, tbuf);
    }
    {
        if (c_accept > 0) snprintf(tbuf, sizeof(tbuf), "检索到立案/不予立案类文书 %d 份", c_accept);
        else snprintf(tbuf, sizeof(tbuf), "未检索到立案决定书或不予立案通知书");
        add_check(st, "立案/不予立案决定文书", c_accept > 0 ? 1 : 0, tbuf);
    }
    {
        if (c_report > 0) snprintf(tbuf, sizeof(tbuf), "检索到案件来源类文书 %d 份", c_report);
        else snprintf(tbuf, sizeof(tbuf), "未检索到报案/控告/移送材料（如系现场抓获或自首，请补充情况说明）");
        add_check(st, "案件来源材料（报案/控告/移送）", c_report > 0 ? 1 : 2, tbuf);
    }
    {
        int cnt = c_interrog + st->n_reps;
        if (cnt > 0) snprintf(tbuf, sizeof(tbuf), "讯问类文书 %d 份、讯问/询问报告 %d 份", c_interrog, st->n_reps);
        else snprintf(tbuf, sizeof(tbuf), "未检索到讯问笔录或讯问/询问报告");
        add_check(st, "讯问笔录/讯问报告", cnt > 0 ? 1 : 0, tbuf);
    }
    {
        if (c_inquiry > 0) snprintf(tbuf, sizeof(tbuf), "检索到询问类文书 %d 份", c_inquiry);
        else snprintf(tbuf, sizeof(tbuf), "未检索到询问笔录或证人证言材料");
        add_check(st, "询问笔录/证人证言", c_inquiry > 0 ? 1 : 0, tbuf);
    }
    {
        int cnt = c_inspect + e_scene;
        if (cnt > 0) snprintf(tbuf, sizeof(tbuf), "勘验检查类文书 %d 份、现场照片/三维重建材料 %d 项", c_inspect, e_scene);
        else snprintf(tbuf, sizeof(tbuf), "未检索到勘验检查/辨认笔录或现场材料");
        add_check(st, "现场勘验检查/辨认材料", cnt > 0 ? 1 : 0, tbuf);
    }
    {
        if (c_expert > 0) snprintf(tbuf, sizeof(tbuf), "检索到鉴定/认定/检验类文书 %d 份", c_expert);
        else snprintf(tbuf, sizeof(tbuf), "未检索到鉴定意见（如不涉及专门性问题可不适用，请人工确认）");
        add_check(st, "鉴定/认定意见（如适用）", c_expert > 0 ? 1 : 2, tbuf);
    }
    {
        int cnt = st->n_msrs + c_measure;
        if (cnt > 0) snprintf(tbuf, sizeof(tbuf), "强制措施登记 %d 项、强制措施类文书 %d 份", st->n_msrs, c_measure);
        else snprintf(tbuf, sizeof(tbuf), "未登记强制措施，也未检索到强制措施文书");
        add_check(st, "强制措施文书", cnt > 0 ? 1 : 0, tbuf);
    }
    {
        if (has_evidence) snprintf(tbuf, sizeof(tbuf), "证据 %d 项、证物条目 %d 项（其中视听资料 %d、电子数据 %d、现场材料 %d、物证/书证 %d）",
                                   st->n_evid, st->n_eitems, e_audio, e_elec, e_scene, e_phys);
        else snprintf(tbuf, sizeof(tbuf), "未登记任何证据或证物条目");
        add_check(st, "证据材料", has_evidence ? 1 : 0, tbuf);
    }
    {
        if (c_list > 0) snprintf(tbuf, sizeof(tbuf), "检索到扣押/清单/调取类文书 %d 份", c_list);
        else if (has_evidence) snprintf(tbuf, sizeof(tbuf), "已登记证据但未检索到扣押决定、扣押清单或证据清单");
        else snprintf(tbuf, sizeof(tbuf), "未检索到证据清单/扣押清单（无证据登记时请人工确认）");
        add_check(st, "证据清单/扣押清单", c_list > 0 ? 1 : (has_evidence ? 0 : 2), tbuf);
    }
    {
        if (e_audio == 0) add_check(st, "视听资料调取/说明材料", 2, "本案暂未登记视听资料类证据");
        else if (has_av_doc) add_check(st, "视听资料调取/说明材料", 1, "已登记视听资料，且检索到调取/说明类文书");
        else add_check(st, "视听资料调取/说明材料", 0, "已登记视听资料，但未检索到调取/说明类文书");
    }
    {
        if (e_elec == 0) add_check(st, "电子数据检查笔录", 2, "本案暂未登记电子数据类证据");
        else if (has_ed_doc || c_edoc > 0) add_check(st, "电子数据检查笔录", 1, "已登记电子数据，且检索到检查笔录/提取说明类文书");
        else add_check(st, "电子数据检查笔录", 0, "已登记电子数据，但未检索到检查笔录/提取说明类文书");
    }
    {
        if (c_conclusion > 0) snprintf(tbuf, sizeof(tbuf), "检索到起诉/结案类文书 %d 份", c_conclusion);
        else if (is_transferred) snprintf(tbuf, sizeof(tbuf), "案件状态 TRANSFERRED，但未检索到起诉意见书/结案文书");
        else snprintf(tbuf, sizeof(tbuf), "案件状态 %s，尚未检索到起诉意见书/结案文书", st->case_status[0] ? st->case_status : "未知");
        add_check(st, "起诉意见书/结案文书", c_conclusion > 0 ? 1 : (is_transferred ? 0 : 2), tbuf);
    }
    {
        if (st->n_docs == 0) add_check(st, "文书签章状态", 2, "本案暂无文书");
        else if (c_draft > 0) {
            snprintf(tbuf, sizeof(tbuf), "共 %d 份文书，其中 DRAFT 草稿 %d 份、SEALED 已签章 %d 份", st->n_docs, c_draft, c_sealed);
            add_check(st, "文书签章状态", 0, tbuf);
        } else {
            snprintf(tbuf, sizeof(tbuf), "共 %d 份文书，其中 SEALED 已签章 %d 份，无 DRAFT 草稿", st->n_docs, c_sealed);
            add_check(st, "文书签章状态", 1, tbuf);
        }
    }
    {
        if (st->n_dls == 0) add_check(st, "办案期限节点", 2, "未登记办案期限节点");
        else if (c_overdue > 0) {
            snprintf(tbuf, sizeof(tbuf), "共 %d 个期限节点，其中 %d 个已到期但未办结", st->n_dls, c_overdue);
            add_check(st, "办案期限节点", 0, tbuf);
        } else {
            snprintf(tbuf, sizeof(tbuf), "共 %d 个期限节点，无逾期未办结", st->n_dls);
            add_check(st, "办案期限节点", 1, tbuf);
        }
    }
    if (is_theft || is_fraud) {
        snprintf(tbuf, sizeof(tbuf), "案件类型 %s：%s",
                 is_theft ? "盗窃" : "诈骗",
                 is_theft ? (c_expert > 0 ? "已具备鉴定/认定类材料" : "未检索到价格认定/鉴定意见")
                          : ((st->finance_count > 0 || has_fin) ? "已检索到资金流向/交易类材料" : "未检索到资金流向/交易记录材料"));
        add_check(st, "案件类型专项材料", is_theft ? (c_expert > 0 ? 1 : 0)
                  : ((st->finance_count > 0 || has_fin) ? 1 : 0), tbuf);
    }
}

/* ================= 大模型补充（可选，失败透明） ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」卷宗归档体检助手（仅作办案辅助，须人工复核）。\n"
    "你会收到从真实案件数据库只读汇总的案件信息、候选材料（candidates，每个有唯一 ref_id、type、title、snippet）"
    "以及确定性规则已发现的缺项名称（existing_missing）。\n"
    "请只依据 candidates 中的真实数据，补充确定性规则未覆盖的卷宗缺项与整理建议，不得编造。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/解释，必须直接以 { 开头；总输出控制在 1200 字符以内。\n"
    "- schema：{\"missing_extra\":[{\"item\":\"缺项名称\",\"reason\":\"缺失原因\",\"priority\":\"high|medium|low\",\"refs\":[\"候选ref_id\"]}],"
    "\"notes\":[\"整理建议\"],\"summary\":\"一句话总结\"}\n"
    "- missing_extra 最多 5 条，notes 最多 4 条，summary 60 字以内；每条 item/reason 简洁（60 字以内）。\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 不得编造证据、日期、案号、法条或候选数据中不存在的事实；无依据处写“待核实”。\n"
    "- 不得作定罪、量刑等结论，只客观指出卷宗归档材料的缺项与整理建议。\n"
    "- 每条 missing_extra 的 refs 必须逐字复制 candidates 中出现的 ref_id，至少 1 个，严禁编造或改写 ref_id；refs 指向与该缺项最相关的现有候选。\n"
    "- 不要重复 existing_missing 中已有的缺项名称。\n"
    "- 除 ref_id 与 JSON 字段名外全部用中文。\n";

static char* build_ai_prompt(const State* st) {
    cJSON* u = cJSON_CreateObject();
    cJSON* jc;
    cJSON* arr;
    cJSON* em;
    cJSON* vn;
    char* s;
    int i;
    if (!u) return NULL;
    jc = cJSON_CreateObject();
    if (!jc) { cJSON_Delete(u); return NULL; }
    cJSON_AddStringToObject(jc, "case_id", st->case_id);
    cJSON_AddStringToObject(jc, "case_no", st->case_no);
    cJSON_AddStringToObject(jc, "title", st->case_title);
    cJSON_AddStringToObject(jc, "type", st->case_type);
    cJSON_AddStringToObject(jc, "status", st->case_status);
    cJSON_AddItemToObject(u, "case", jc);

    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "candidates", arr);
    for (i = 0; i < st->n_cands; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "ref_id", st->cands[i].ref_id);
        cJSON_AddStringToObject(o, "type", st->cands[i].type);
        cJSON_AddStringToObject(o, "title", st->cands[i].title);
        cJSON_AddStringToObject(o, "snippet", st->cands[i].snippet);
        cJSON_AddItemToArray(arr, o);
    }

    em = cJSON_CreateArray();
    if (em) {
        cJSON_AddItemToObject(u, "existing_missing", em);
        for (i = 0; i < st->n_missing; i++) {
            cJSON_AddItemToArray(em, cJSON_CreateString(st->missing[i].item));
        }
    }
    vn = cJSON_CreateArray();
    if (vn) {
        cJSON_AddItemToObject(u, "volume_names", vn);
        for (i = 0; i < 3; i++) cJSON_AddItemToArray(vn, cJSON_CreateString(st->vols[i].name));
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

static cJSON* parse_model_output(const char* raw) {
    char* buf;
    char* p;
    size_t n;
    cJSON* j = NULL;
    if (!raw || !raw[0]) return NULL;
    n = strlen(raw);
    buf = (char*)malloc(n + 1);
    if (!buf) return NULL;
    memcpy(buf, raw, n + 1);
    p = buf;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (strncmp(p, "```", 3) == 0) {
        char* nl = strchr(p, '\n');
        if (nl) p = nl + 1;
        else p += 3;
    }
    n = strlen(p);
    while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    if (n >= 3 && strcmp(p + n - 3, "```") == 0) {
        p[n - 3] = '\0';
        n = strlen(p);
        while (n > 0 && (p[n - 1] == ' ' || p[n - 1] == '\t' || p[n - 1] == '\r' || p[n - 1] == '\n')) p[--n] = '\0';
    }
    j = cJSON_Parse(p);
    if (j && !cJSON_IsObject(j)) { cJSON_Delete(j); j = NULL; }
    if (!j) {
        char* lb = strchr(p, '{');
        char* rb = strrchr(p, '}');
        if (lb && rb && rb > lb) {
            char save = rb[1];
            rb[1] = '\0';
            j = cJSON_Parse(lb);
            rb[1] = save;
            if (j && !cJSON_IsObject(j)) { cJSON_Delete(j); j = NULL; }
        }
    }
    free(buf);
    return j;
}

static int normalize_priority(const char* in, char* out, size_t cap) {
    char tmp[32];
    int i = 0;
    if (!in) { snprintf(out, cap, "%s", "medium"); return 0; }
    while (*in && i < (int)sizeof(tmp) - 1) { tmp[i++] = (char)tolower((unsigned char)*in); in++; }
    tmp[i] = '\0';
    if (strcmp(tmp, "high") == 0 || strcmp(tmp, "medium") == 0 || strcmp(tmp, "low") == 0) {
        snprintf(out, cap, "%s", tmp);
        return 1;
    }
    snprintf(out, cap, "%s", "medium");
    return 0;
}

/* 合并模型补充建议；返回 1=采纳，0=无有效内容（不含任何半采纳状态） */
static int ai_merge(State* st, cJSON* parsed) {
    cJSON* extra = obj_get(parsed, "missing_extra");
    cJSON* notes = obj_get(parsed, "notes");
    cJSON* jsum = obj_get(parsed, "summary");
    Missing tmp[MAX_AI_MISSING];
    int ntmp = 0, raw_extra = 0;
    int accepted = 0;
    int i, k;

    memset(tmp, 0, sizeof(tmp));
    if (extra && cJSON_IsArray(extra)) {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, extra) {
            char item[160], reason[400], prio[12];
            char refs[4][160];
            int nrefs = 0;
            cJSON* jrefs;
            cJSON* r;
            if (!cJSON_IsObject(it)) continue;
            raw_extra++;
            if (ntmp >= MAX_AI_MISSING) continue;
            if (!trim_copy(item, sizeof(item), obj_get(it, "item") && cJSON_IsString(obj_get(it, "item")) ? obj_get(it, "item")->valuestring : "", 140)) continue;
            trim_copy(reason, sizeof(reason), obj_get(it, "reason") && cJSON_IsString(obj_get(it, "reason")) ? obj_get(it, "reason")->valuestring : "", 260);
            if (!reason[0]) snprintf(reason, sizeof(reason), "%s", "大模型补充缺项建议（须人工核实）");
            normalize_priority(obj_get(it, "priority") && cJSON_IsString(obj_get(it, "priority")) ? obj_get(it, "priority")->valuestring : "", prio, sizeof(prio));
            jrefs = obj_get(it, "refs");
            if (jrefs && cJSON_IsArray(jrefs)) {
                cJSON_ArrayForEach(r, jrefs) {
                    char ref[160];
                    int dup = 0;
                    if (nrefs >= 4) break;
                    if (!cJSON_IsString(r) || !r->valuestring) continue;
                    if (!trim_copy(ref, sizeof(ref), r->valuestring, 150)) continue;
                    if (cand_find(st, ref) < 0) continue; /* 反幻觉：必须逐字命中候选池 */
                    for (k = 0; k < nrefs; k++) if (strcmp(refs[k], ref) == 0) { dup = 1; break; }
                    if (dup) continue;
                    snprintf(refs[nrefs], sizeof(refs[nrefs]), "%s", ref);
                    nrefs++;
                }
            }
            if (nrefs < 1) continue; /* 不可追溯的条目不保留 */
            {
                int dup = 0;
                for (k = 0; k < st->n_missing; k++) {
                    if (strcmp(st->missing[k].item, item) == 0) { dup = 1; break; }
                }
                for (k = 0; k < ntmp && !dup; k++) {
                    if (strcmp(tmp[k].item, item) == 0) dup = 1;
                }
                if (dup) continue;
            }
            snprintf(tmp[ntmp].item, sizeof(tmp[ntmp].item), "%s", item);
            snprintf(tmp[ntmp].category, sizeof(tmp[ntmp].category), "%s", "AI补充");
            snprintf(tmp[ntmp].reason, sizeof(tmp[ntmp].reason), "%s", reason);
            snprintf(tmp[ntmp].priority, sizeof(tmp[ntmp].priority), "%s", prio);
            snprintf(tmp[ntmp].suggestion, sizeof(tmp[ntmp].suggestion), "%s", "请结合卷内材料人工核实并补充；AI 建议仅供参考");
            for (k = 0; k < nrefs; k++) snprintf(tmp[ntmp].refs[k], sizeof(tmp[ntmp].refs[k]), "%s", refs[k]);
            tmp[ntmp].n_refs = nrefs;
            ntmp++;
        }
    }
    /* 模型给出了 missing_extra 但全部无有效 refs（编造引用/无引用）=> 整条响应判无效，
     * 不采纳 notes/summary，避免把不可追溯的补充当作增强结果。 */
    if (raw_extra > 0 && ntmp == 0) return 0;

    for (i = 0; i < ntmp; i++) {
        if (st->n_missing >= MAX_MISSING) break;
        st->missing[st->n_missing] = tmp[i];
        st->n_missing++;
        accepted = 1;
    }
    if (notes && cJSON_IsArray(notes)) {
        cJSON* nt = NULL;
        cJSON_ArrayForEach(nt, notes) {
            char tmps[220];
            if (st->n_ai_notes >= MAX_AI_NOTES) break;
            if (!cJSON_IsString(nt) || !nt->valuestring) continue;
            if (!trim_copy(tmps, sizeof(tmps), nt->valuestring, 190)) continue;
            snprintf(st->ai_notes[st->n_ai_notes], sizeof(st->ai_notes[st->n_ai_notes]), "%s", tmps);
            st->n_ai_notes++;
            accepted = 1;
        }
    }
    if (jsum && cJSON_IsString(jsum) && jsum->valuestring) {
        char tmps[300];
        if (trim_copy(tmps, sizeof(tmps), jsum->valuestring, 240)) {
            snprintf(st->ai_summary, sizeof(st->ai_summary), "%s", tmps);
            accepted = 1;
        }
    }
    return accepted;
}

static void run_ai(State* st) {
    char* user_prompt = NULL;
    char* model_out = NULL;
    char merr[512] = "";
    char code[32] = "";
    char msg[MSG_CAP];
    cJSON* parsed = NULL;
    int rc = 0;
    int tries = 0;
    int enhanced = 0;
    int attempts = 0;

    st->ai_enhanced = 0;
    st->ai_error[0] = '\0';
    if (!AiHasDeepSeek()) {
        snprintf(st->ai_error, sizeof(st->ai_error),
                 "LLM_UNAVAILABLE: 大模型未配置（未配置 DeepSeek API Key），已返回确定性组卷与缺项体检结果；可设置 options.use_ai=false 关闭 AI 补充。");
        return;
    }
    user_prompt = build_ai_prompt(st);
    if (!user_prompt) {
        snprintf(st->ai_error, sizeof(st->ai_error), "LLM_ERROR: 构造大模型请求失败（内存不足）");
        return;
    }
    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(user_prompt);
        snprintf(st->ai_error, sizeof(st->ai_error), "LLM_ERROR: 内存不足");
        return;
    }
    /* 4096 首次；失败、截断或解析后无有效内容时用 8192 重试 1 次 */
    for (tries = 0; tries < 2 && !enhanced; tries++) {
        int max_tokens = (tries == 0) ? 4096 : 8192;
        attempts++;
        model_out[0] = '\0';
        merr[0] = '\0';
        code[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", st->case_id, SYS_PROMPT, user_prompt, max_tokens,
                                 model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
        if (!rc) {
            if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                snprintf(code, sizeof(code), "%s", "LLM_UNAVAILABLE");
                break; /* 未配置不重试 */
            }
            snprintf(code, sizeof(code), "%s", "LLM_ERROR");
            continue;
        }
        parsed = parse_model_output(model_out);
        if (!parsed) {
            snprintf(code, sizeof(code), "%s", "LLM_INVALID_JSON");
            continue;
        }
        if (ai_merge(st, parsed)) {
            enhanced = 1;
            cJSON_Delete(parsed);
            parsed = NULL;
            break;
        }
        cJSON_Delete(parsed);
        parsed = NULL;
        snprintf(code, sizeof(code), "%s", "LLM_INVALID_JSON");
    }
    st->ai_enhanced = enhanced;
    if (!enhanced) {
        if (strcmp(code, "LLM_UNAVAILABLE") == 0) {
            snprintf(st->ai_error, sizeof(st->ai_error),
                     "LLM_UNAVAILABLE: 大模型未配置或不可用：%s", merr[0] ? merr : "未配置 DeepSeek API Key");
        } else if (strcmp(code, "LLM_INVALID_JSON") == 0) {
            char snip[160] = "";
            clip_utf8(snip, sizeof(snip), model_out, 120);
            snprintf(st->ai_error, sizeof(st->ai_error),
                     "LLM_INVALID_JSON: 大模型返回内容不是合法 JSON 对象，或缺少有效字段（missing_extra 的 refs 未逐字命中候选池，notes/summary 为空），%s返回摘要：%s",
                     attempts > 1 ? "已用 8192 tokens 重试 1 次仍失败；" : "",
                     snip[0] ? snip : "（空）");
        } else {
            snprintf(msg, sizeof(msg),
                     "LLM_ERROR: 调用大模型失败：%s（%s）",
                     merr[0] ? merr : "未知错误",
                     attempts > 1 ? "已用 8192 tokens 重试 1 次仍失败" : "未重试");
            snprintf(st->ai_error, sizeof(st->ai_error), "%s", msg);
        }
    }
    free(model_out);
    free(user_prompt);
}

/* ================= Markdown 拼装（C 侧，不依赖大模型） ================= */
static const char* prio_label(const char* p) {
    if (strcmp(p, "high") == 0) return "高";
    if (strcmp(p, "low") == 0) return "低";
    return "中";
}

static char* build_markdown(const State* st) {
    Buf b;
    int v, i;
    buf_init(&b);

    buf_add(&b, "# 卷宗（自动组卷参考）\n\n");
    buf_add(&b, "## 卷宗封面\n\n");
    buf_addf(&b, "- 案件名称：%s\n", st->case_title[0] ? st->case_title : "（未命名）");
    buf_addf(&b, "- 案号：%s\n", st->case_no[0] ? st->case_no : "（未填写）");
    buf_addf(&b, "- 案件类型：%s\n", st->case_type[0] ? st->case_type : "（未填写）");
    buf_addf(&b, "- 案件状态：%s\n", st->case_status[0] ? st->case_status : "（未填写）");
    buf_addf(&b, "- 严重程度：%s\n", st->severity[0] ? st->severity : "（未填写）");
    buf_addf(&b, "- 承办人：%s\n", st->owner[0] ? st->owner : "（未填写）");
    if (st->occurred[0]) buf_addf(&b, "- 发案时间：%s\n", st->occurred);
    buf_addf(&b, "- 登记时间：%s\n", st->created[0] ? st->created : "（未填写）");
    buf_addf(&b, "- 案件标识：%s\n", st->case_id);
    if (st->case_summary[0]) buf_addf(&b, "- 案情摘要：%s\n", st->case_summary);
    buf_add(&b, "\n## 卷内目录\n\n");
    for (v = 0; v < 3; v++) {
        const Volume* vol = &st->vols[v];
        buf_addf(&b, "### %s（页数估算合计 %d 页）\n\n", vol->name, vol->pages_total);
        buf_add(&b, "| 序号 | 材料名称 | 类型 | 日期 | 页数估算 | 来源 | 参考 |\n");
        buf_add(&b, "| --- | --- | --- | --- | --- | --- | --- |\n");
        for (i = 0; i < vol->n_items; i++) {
            const Item* it = &vol->items[i];
            const char* src = "自动生成";
            if (strcmp(it->source, "real") == 0) src = "真实";
            else if (it->missing) src = "缺失占位";
            buf_addf(&b, "| %d | ", it->order);
            buf_cell(&b, it->title);
            buf_add(&b, " | ");
            buf_cell(&b, it->doc_type);
            buf_add(&b, " | ");
            buf_cell(&b, it->date);
            buf_addf(&b, " | %d | %s | ", it->pages_estimate, src);
            buf_cell(&b, it->ref);
            buf_add(&b, " |\n");
        }
        buf_add(&b, "\n");
    }
    buf_add(&b, "## 归档体检（缺项）\n\n");
    if (st->n_missing == 0) {
        buf_add(&b, "- （未发现缺项）\n\n");
    } else {
        for (i = 0; i < st->n_missing; i++) {
            const Missing* m = &st->missing[i];
            int k;
            buf_addf(&b, "- [%s] %s（%s）：%s；建议：%s", prio_label(m->priority), m->item, m->category, m->reason, m->suggestion);
            if (m->n_refs > 0) {
                buf_add(&b, " 参考：");
                for (k = 0; k < m->n_refs; k++) {
                    if (k) buf_add(&b, ", ");
                    buf_add(&b, m->refs[k]);
                }
            }
            buf_add(&b, "\n");
        }
        buf_add(&b, "\n");
    }
    buf_add(&b, "## 检查清单\n\n");
    buf_add(&b, "| 项目 | 状态 | 说明 |\n");
    buf_add(&b, "| --- | --- | --- |\n");
    for (i = 0; i < st->n_check; i++) {
        const Check* c = &st->checks[i];
        const char* stt = c->ok == 1 ? "通过" : (c->ok == 0 ? "缺失" : "待核实");
        buf_add(&b, "| ");
        buf_cell(&b, c->item);
        buf_addf(&b, " | %s | ", stt);
        buf_cell(&b, c->detail);
        buf_add(&b, " |\n");
    }
    buf_add(&b, "\n");
    if (st->n_ai_notes > 0 || st->ai_summary[0]) {
        buf_add(&b, "## AI 补充建议（大模型生成，须人工核实）\n\n");
        if (st->ai_summary[0]) buf_addf(&b, "- 总结：%s\n", st->ai_summary);
        for (i = 0; i < st->n_ai_notes; i++) buf_addf(&b, "- %s\n", st->ai_notes[i]);
        buf_add(&b, "\n");
    }
    buf_add(&b, "## 说明\n\n");
    buf_add(&b, "- 页码为估算值（文书按内容长度折算、证据/证物/强制措施按固定值、报告按摘要长度折算），仅供整卷参考，须人工核对实际页数。\n");
    buf_add(&b, "- 缺失材料以占位条目表示（标记为“缺失占位”），未虚构任何文书内容、编号或日期；卷宗封面/卷内目录为自动生成。\n");
    buf_add(&b, "- 缺项体检依据通用归档规范与案件类型专项规则生成，不引用具体法条号，仅作办案辅助，不构成法律意见，须办案人员复核。\n");
    if (st->ai_enhanced) buf_add(&b, "- AI 补充建议已合并到缺项体检与本节，仍须人工核实。\n");
    else if (st->ai_error[0]) buf_addf(&b, "- AI 补充未启用或失败：%s\n", st->ai_error);
    else buf_add(&b, "- 未启用 AI 补充（options.use_ai=false）。\n");
    buf_add(&b, "\n> 本卷宗为系统辅助整理，须办案人员人工复核后归档。\n");

    if (b.oom) { buf_free(&b); return NULL; }
    if (!b.p) { b.p = (char*)malloc(1); if (b.p) b.p[0] = '\0'; }
    return b.p;
}

/* ================= 响应组装 ================= */
static cJSON* build_citations(const State* st) {
    cJSON* arr = cJSON_CreateArray();
    int used[MAX_CAND];
    int i, k;
    if (!arr) return NULL;
    memset(used, 0, sizeof(used));
    for (i = 0; i < st->n_missing; i++) {
        for (k = 0; k < st->missing[i].n_refs; k++) {
            int idx = cand_find(st, st->missing[i].refs[k]);
            if (idx >= 0 && !used[idx]) {
                cJSON* o = cJSON_CreateObject();
                used[idx] = 1;
                if (!o) continue;
                cJSON_AddStringToObject(o, "ref_id", st->cands[idx].ref_id);
                cJSON_AddStringToObject(o, "type", st->cands[idx].type);
                cJSON_AddStringToObject(o, "title", st->cands[idx].title);
                cJSON_AddStringToObject(o, "snippet", st->cands[idx].snippet);
                cJSON_AddItemToArray(arr, o);
            }
        }
    }
    return arr;
}

static char* build_response(const State* st) {
    cJSON* r = cJSON_CreateObject();
    cJSON* vols;
    cJSON* missing;
    cJSON* checks;
    cJSON* cits;
    cJSON* warns;
    char* md;
    char* out;
    char summary[900];
    int v, i, k;
    int material_count = 0, real_count = 0, ph_missing = 0;
    int total_pages = 0;
    int n_high = 0, n_med = 0, n_low = 0;

    if (!r) return NULL;
    for (v = 0; v < 3; v++) {
        total_pages += st->vols[v].pages_total;
        for (i = 0; i < st->vols[v].n_items; i++) {
            material_count++;
            if (strcmp(st->vols[v].items[i].source, "real") == 0) real_count++;
            else if (st->vols[v].items[i].missing) ph_missing++;
        }
    }
    for (i = 0; i < st->n_missing; i++) {
        if (strcmp(st->missing[i].priority, "high") == 0) n_high++;
        else if (strcmp(st->missing[i].priority, "low") == 0) n_low++;
        else n_med++;
    }
    snprintf(summary, sizeof(summary),
        "本案《%s》（案号 %s，类型 %s，状态 %s）自动组卷共 %d 卷 %d 项材料（真实 %d 项、缺失占位 %d 项），页数估算 %d 页；归档体检发现缺项 %d 项（高 %d / 中 %d / 低 %d），检查清单 %d 项；须人工复核后归档。",
        st->case_title[0] ? st->case_title : "未命名案件",
        st->case_no[0] ? st->case_no : "未填写",
        st->case_type[0] ? st->case_type : "未填写",
        st->case_status[0] ? st->case_status : "未填写",
        3, material_count, real_count, ph_missing, total_pages,
        st->n_missing, n_high, n_med, n_low, st->n_check);

    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "tool", "case_file");
    cJSON_AddStringToObject(r, "case_id", st->case_id);
    cJSON_AddStringToObject(r, "case_no", st->case_no);
    cJSON_AddStringToObject(r, "case_title", st->case_title);

    vols = cJSON_CreateArray();
    cJSON_AddItemToObject(r, "volumes", vols);
    for (v = 0; v < 3; v++) {
        const Volume* vol = &st->vols[v];
        cJSON* jv = cJSON_CreateObject();
        cJSON* arr;
        if (!jv) continue;
        cJSON_AddNumberToObject(jv, "volume_no", vol->volume_no);
        cJSON_AddStringToObject(jv, "name", vol->name);
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(jv, "items", arr);
        for (i = 0; i < vol->n_items; i++) {
            const Item* it = &vol->items[i];
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddNumberToObject(o, "order", it->order);
            cJSON_AddStringToObject(o, "title", it->title);
            cJSON_AddStringToObject(o, "doc_type", it->doc_type);
            cJSON_AddStringToObject(o, "ref", it->ref);
            cJSON_AddStringToObject(o, "date", it->date);
            cJSON_AddNumberToObject(o, "pages_estimate", it->pages_estimate);
            cJSON_AddBoolToObject(o, "missing", it->missing ? 1 : 0);
            cJSON_AddStringToObject(o, "source", it->source);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddNumberToObject(jv, "pages_total", vol->pages_total);
        cJSON_AddItemToArray(vols, jv);
    }
    cJSON_AddNumberToObject(r, "total_pages_estimate", total_pages);
    cJSON_AddNumberToObject(r, "material_count", material_count);

    missing = cJSON_CreateArray();
    cJSON_AddItemToObject(r, "missing", missing);
    for (i = 0; i < st->n_missing; i++) {
        const Missing* m = &st->missing[i];
        cJSON* o = cJSON_CreateObject();
        cJSON* refs;
        if (!o) continue;
        cJSON_AddStringToObject(o, "item", m->item);
        cJSON_AddStringToObject(o, "category", m->category);
        cJSON_AddStringToObject(o, "reason", m->reason);
        cJSON_AddStringToObject(o, "priority", m->priority);
        cJSON_AddStringToObject(o, "suggestion", m->suggestion);
        refs = cJSON_CreateArray();
        cJSON_AddItemToObject(o, "refs", refs);
        for (k = 0; k < m->n_refs; k++) cJSON_AddItemToArray(refs, cJSON_CreateString(m->refs[k]));
        cJSON_AddItemToArray(missing, o);
    }

    checks = cJSON_CreateArray();
    cJSON_AddItemToObject(r, "checklist", checks);
    for (i = 0; i < st->n_check; i++) {
        const Check* c = &st->checks[i];
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "item", c->item);
        if (c->ok == 1) cJSON_AddBoolToObject(o, "ok", 1);
        else if (c->ok == 0) cJSON_AddBoolToObject(o, "ok", 0);
        else cJSON_AddStringToObject(o, "ok", "unknown");
        cJSON_AddStringToObject(o, "detail", c->detail);
        cJSON_AddItemToArray(checks, o);
    }

    cits = build_citations(st);
    if (cits) cJSON_AddItemToObject(r, "citations", cits);
    else cJSON_AddItemToObject(r, "citations", cJSON_CreateArray());

    {
        char sum2[1100];
        if (st->ai_enhanced && st->ai_summary[0]) {
            snprintf(sum2, sizeof(sum2), "%s AI 补充总结：%s", summary, st->ai_summary);
            cJSON_AddStringToObject(r, "summary", sum2);
        } else {
            cJSON_AddStringToObject(r, "summary", summary);
        }
    }

    md = build_markdown(st);
    cJSON_AddStringToObject(r, "markdown", md ? md : "");
    if (md) free(md);

    cJSON_AddBoolToObject(r, "ai_enhanced", st->ai_enhanced ? 1 : 0);
    cJSON_AddStringToObject(r, "ai_error", st->ai_error);

    warns = cJSON_CreateArray();
    cJSON_AddItemToObject(r, "warnings", warns);
    for (i = 0; i < st->n_warn; i++) cJSON_AddItemToArray(warns, cJSON_CreateString(st->warnings[i]));

    cJSON_AddNumberToObject(r, "candidate_count", st->n_cands);
    cJSON_AddBoolToObject(r, "requires_human_review", 1);

    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out;
}

/* ================= 唯一入口 ================= */
char* XzCaseFile(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase;
    cJSON* jopts;
    char case_in[136] = "";
    char msg[MSG_CAP];
    State* st = NULL;
    int use_ai = 1;
    int include_pages = 1;
    int found = 0;
    char* result = NULL;

    if (err && err_cap > 0) err[0] = '\0';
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
    if (jopts && cJSON_IsObject(jopts)) {
        cJSON* v = obj_get(jopts, "use_ai");
        if (v && cJSON_IsBool(v)) use_ai = cJSON_IsTrue(v) ? 1 : 0;
        v = obj_get(jopts, "include_pages");
        if (v && cJSON_IsBool(v)) include_pages = cJSON_IsTrue(v) ? 1 : 0;
    }

    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    st = (State*)calloc(1, sizeof(State));
    if (!st) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法加载案件数据", err, err_cap);
    }
    st->include_pages = include_pages;

    /* 1) 只读汇总（整个读取期间持 DB 锁；AI 调用前释放） */
    DbLock();
    found = load_case(st, case_in);
    if (found == 1) {
        load_docs(st);
        load_evidence(st);
        load_eitems(st);
        load_reports(st);
        load_measures(st);
        load_deadlines(st);
        load_events_and_finance(st);
    }
    DbUnlock();

    if (found < 0) {
        free(st);
        cJSON_Delete(root);
        return err_json("DB_ERROR", "读取案件数据失败：数据库结构异常或查询失败", err, err_cap);
    }
    if (found == 0) {
        free(st);
        cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        return err_json("CASE_NOT_FOUND", msg, err, err_cap);
    }
    if (st->db_error) {
        free(st);
        cJSON_Delete(root);
        return err_json("DB_ERROR", "读取案件材料失败：部分表查询异常", err, err_cap);
    }

    /* 2) 案件候选（case 条目放最前，便于 AI 引用） */
    {
        char ref[160], snip[700], tbuf[300];
        snprintf(ref, sizeof(ref), "case:%s", st->case_id);
        snip[0] = 0;
        if (st->case_no[0]) { sappend(snip, sizeof(snip), "案号 "); sappend(snip, sizeof(snip), st->case_no); sappend(snip, sizeof(snip), "；"); }
        if (st->case_type[0]) { sappend(snip, sizeof(snip), "类型 "); sappend(snip, sizeof(snip), st->case_type); sappend(snip, sizeof(snip), "；"); }
        if (st->case_status[0]) { sappend(snip, sizeof(snip), "状态 "); sappend(snip, sizeof(snip), st->case_status); sappend(snip, sizeof(snip), "；"); }
        if (st->severity[0]) { sappend(snip, sizeof(snip), "严重程度 "); sappend(snip, sizeof(snip), st->severity); sappend(snip, sizeof(snip), "；"); }
        if (st->owner[0]) { sappend(snip, sizeof(snip), "承办人 "); sappend(snip, sizeof(snip), st->owner); sappend(snip, sizeof(snip), "；"); }
        if (st->created[0]) { sappend(snip, sizeof(snip), "登记时间 "); sappend(snip, sizeof(snip), st->created); sappend(snip, sizeof(snip), "；"); }
        if (st->case_summary[0]) sappend(snip, sizeof(snip), st->case_summary);
        if (st->case_title[0]) snprintf(tbuf, sizeof(tbuf), "%s", st->case_title);
        else if (st->case_no[0]) snprintf(tbuf, sizeof(tbuf), "%s", st->case_no);
        else snprintf(tbuf, sizeof(tbuf), "%s", st->case_id);
        cand_add(st, ref, "case", tbuf, snip);
    }

    /* 3) 确定性组卷 + 归档体检 */
    build_volumes(st);
    build_checks(st);

    /* 4) 可选 AI 补充（失败透明，不影响确定性结果） */
    if (use_ai) run_ai(st);
    else snprintf(st->ai_error, sizeof(st->ai_error), "%s", "");

    /* 5) warnings */
    warn_add(st, "页码为估算值（文书按内容长度折算、证据/证物/强制措施按固定值、报告按摘要长度折算），仅供整卷参考，须人工核对实际页数");
    warn_add(st, "组卷目录与缺项体检依据通用归档规范与案件类型专项规则生成，不构成法律意见，须办案人员复核后归档");
    if (st->docs_trunc) warn_add(st, "本案文书数量超出展示上限，部分文书未纳入本次组卷，请人工补充核对");
    if (st->evid_trunc) warn_add(st, "本案证据数量超出展示上限，部分证据未纳入本次组卷，请人工补充核对");
    if (st->vol_trunc) warn_add(st, "单卷材料条目超出上限，部分条目未纳入，请人工补充核对");
    if (st->n_cands >= MAX_CAND || st->cand_bytes >= CAND_BUDGET) warn_add(st, "候选材料池达到上限，AI 补充仅基于已纳入的候选材料");

    result = build_response(st);
    free(st);
    cJSON_Delete(root);
    if (!result)
        return err_json("DB_ERROR", "卷宗组卷结果序列化失败（内存不足）", err, err_cap);
    return result;
}
