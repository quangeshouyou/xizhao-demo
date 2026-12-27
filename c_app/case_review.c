/* case_review.c - 犀照「案件卷宗六维审查引擎」核心实现
 *
 * 纯 C + cJSON，不依赖数据库/网络。六个维度：
 *   procedure   程序维度
 *   evidence    证据维度
 *   deadline    期限维度
 *   document    文书维度
 *   consistency 一致性维度
 *   facts       事实要素维度（七何）
 *
 * 所有规则均基于输入 JSON 的真实字段做确定性检测，不做随机/硬编码命中。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "case_review.h"
#include "cJSON.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <windows.h>
#endif

/* ------------------------------------------------------------------ */
/* 基础工具                                                            */
/* ------------------------------------------------------------------ */

static char* CrDup(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

static void CrTrim(char* s) {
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

static int CrContains(const char* hay, const char* needle) {
    if (!hay || !needle || !*needle) return 0;
    return strstr(hay, needle) != NULL;
}

static int CrAsciiLower(int c) { return (c >= 'A' && c <= 'Z') ? c + 32 : c; }

/* ASCII 大小写不敏感子串查找 */
static int CrIContains(const char* hay, const char* needle) {
    size_t m, i, j;
    if (!hay || !needle || !*needle) return 0;
    m = strlen(needle);
    for (i = 0; hay[i]; i++) {
        for (j = 0; j < m; j++) {
            if (!hay[i + j]) return 0;
            if (CrAsciiLower((unsigned char)hay[i + j]) != CrAsciiLower((unsigned char)needle[j])) break;
        }
        if (j == m) return 1;
    }
    return 0;
}

static int CrContainsAny(const char* hay, const char* const* kws, int n) {
    int i;
    for (i = 0; i < n; i++) if (CrContains(hay, kws[i])) return 1;
    return 0;
}

static cJSON* CrGet(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

/* 读取字段为字符串（字符串/数字/布尔），并去除首尾空白。
 * 返回传入的 buf；若字段不存在或类型不支持则返回空串。 */
static const char* CrStr(cJSON* obj, const char* key, char* buf, size_t cap) {
    cJSON* v;
    if (!buf || cap == 0) return "";
    buf[0] = 0;
    v = CrGet(obj, key);
    if (!v) return buf;
    if (cJSON_IsString(v) && v->valuestring) {
        snprintf(buf, cap, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        /* 整数按整数输出，避免 %g 把较大的数字 id/编号变成科学计数法造成匹配错误 */
        if (d > -9e15 && d < 9e15 && d == (double)(long long)d) snprintf(buf, cap, "%lld", (long long)d);
        else snprintf(buf, cap, "%g", d);
    } else if (cJSON_IsBool(v)) {
        snprintf(buf, cap, "%s", cJSON_IsTrue(v) ? "true" : "false");
    }
    CrTrim(buf);
    return buf;
}

static cJSON* CrArr(cJSON* root, const char* key) {
    cJSON* a = CrGet(root, key);
    if (!a || !cJSON_IsArray(a)) return NULL;
    return a;
}

static int CrArrSize(cJSON* a) {
    return (a && cJSON_IsArray(a)) ? cJSON_GetArraySize(a) : 0;
}

/* 实体 id 转字符串（可能为数字） */
static const char* CrIdStr(cJSON* obj, char* buf, size_t cap) {
    if (!buf || cap == 0) return "";
    CrStr(obj, "id", buf, cap);
    return buf;
}

/* ---- 页面级文书文本：动态拼接（不截断，总长上限 2MB）并记录每页偏移 ---- */
#define CR_MAX_DOC_BYTES (2u * 1024u * 1024u)

typedef struct {
    char* buf;
    size_t len;
    size_t cap;
    int truncated;
    int nonempty;
    int npages;
    int* page_no;
    size_t* page_off;
    size_t* page_len;
} CrDocText;

static void CrDocTextFree(CrDocText* dt) {
    if (!dt) return;
    free(dt->buf);
    free(dt->page_no);
    free(dt->page_off);
    free(dt->page_len);
    memset(dt, 0, sizeof(*dt));
}

static int CrDtReserve(CrDocText* dt, size_t need) {
    size_t nc;
    char* nb;
    if (need + 1 <= dt->cap) return 1;
    nc = dt->cap ? dt->cap : 256;
    while (nc < need + 1) nc *= 2;
    nb = (char*)realloc(dt->buf, nc);
    if (!nb) return 0;
    dt->buf = nb;
    dt->cap = nc;
    return 1;
}

/* 追加文本，返回实际追加字节数（受 2MB 上限限制，超出置 truncated=1）。 */
static size_t CrDtAppend(CrDocText* dt, const char* s, size_t slen) {
    size_t allow, i;
    if (!dt) return 0;
    if (!dt->buf) {
        if (!CrDtReserve(dt, 0)) return 0;
        dt->buf[0] = 0;
    }
    if (!s || slen == 0) return 0;
    if (dt->len >= CR_MAX_DOC_BYTES) { dt->truncated = 1; return 0; }
    allow = CR_MAX_DOC_BYTES - dt->len;
    if (slen > allow) { slen = allow; dt->truncated = 1; }
    if (!CrDtReserve(dt, dt->len + slen)) return 0;
    memcpy(dt->buf + dt->len, s, slen);
    dt->len += slen;
    dt->buf[dt->len] = 0;
    for (i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') { dt->nonempty = 1; break; }
    }
    return slen;
}

static const char* CrRawStr(cJSON* obj, const char* key) {
    cJSON* v = CrGet(obj, key);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return NULL;
}

/* 构建文书有效正文：优先 pages:[{page_no,text}] 逐页拼接并记录偏移；
 * 否则取 content 作为第 1 页。 */
static void CrDocTextBuild(CrDocText* dt, cJSON* doc) {
    cJSON* pages;
    memset(dt, 0, sizeof(*dt));
    if (CrDtReserve(dt, 0)) dt->buf[0] = 0;
    pages = CrGet(doc, "pages");
    if (pages && cJSON_IsArray(pages) && cJSON_GetArraySize(pages) > 0) {
        int n = cJSON_GetArraySize(pages);
        int i;
        dt->page_no = (int*)calloc((size_t)n, sizeof(int));
        dt->page_off = (size_t*)calloc((size_t)n, sizeof(size_t));
        dt->page_len = (size_t*)calloc((size_t)n, sizeof(size_t));
        for (i = 0; i < n; i++) {
            cJSON* pg = cJSON_GetArrayItem(pages, i);
            const char* txt = "";
            size_t got;
            int pno = i + 1;
            if (!dt->page_no || !dt->page_off || !dt->page_len) break;
            if (cJSON_IsString(pg)) {
                txt = pg->valuestring ? pg->valuestring : "";
            } else if (pg && cJSON_IsObject(pg)) {
                const char* s = CrRawStr(pg, "text");
                cJSON* pn;
                if (s) txt = s;
                pn = CrGet(pg, "page_no");
                if (pn && cJSON_IsNumber(pn) && pn->valueint > 0) pno = pn->valueint;
                else if (pn && cJSON_IsString(pn) && pn->valuestring && atoi(pn->valuestring) > 0)
                    pno = atoi(pn->valuestring);
            }
            if (dt->len > 0) CrDtAppend(dt, "\n", 1);
            dt->page_no[dt->npages] = pno;
            dt->page_off[dt->npages] = dt->len;
            got = CrDtAppend(dt, txt, strlen(txt));
            dt->page_len[dt->npages] = got;
            dt->npages++;
        }
    } else {
        const char* ct = CrRawStr(doc, "content");
        if (ct && ct[0]) {
            dt->page_no = (int*)calloc(1, sizeof(int));
            dt->page_off = (size_t*)calloc(1, sizeof(size_t));
            dt->page_len = (size_t*)calloc(1, sizeof(size_t));
            if (dt->page_no && dt->page_off && dt->page_len) {
                dt->page_no[0] = 1;
                dt->page_off[0] = 0;
                dt->page_len[0] = CrDtAppend(dt, ct, strlen(ct));
                dt->npages = 1;
            }
        }
    }
}

/* 在页文本中定位子串首次出现位置，返回页码（未命中返回 0），并输出上下文片段。 */
static int CrDocLocate(const CrDocText* dt, const char* needle, char* snip, size_t snipcap) {
    const char* p;
    size_t pos, s, e, n, k;
    int i;
    if (!dt || !dt->buf || !needle || !*needle || !dt->npages) return 0;
    p = strstr(dt->buf, needle);
    if (!p) return 0;
    pos = (size_t)(p - dt->buf);
    for (i = 0; i < dt->npages; i++) {
        size_t po = dt->page_off[i];
        size_t pl = dt->page_len[i];
        if (pos >= po && (pos < po + pl || (pl == 0 && pos == po))) break;
    }
    if (i >= dt->npages) i = dt->npages - 1;
    if (snip && snipcap > 1) {
        s = pos > 24 ? pos - 24 : 0;
        e = pos + strlen(needle) + 24;
        if (e > dt->len) e = dt->len;
        while (s < pos && ((unsigned char)dt->buf[s] & 0xC0) == 0x80) s++;
        while (e < dt->len && ((unsigned char)dt->buf[e] & 0xC0) == 0x80) e++;
        n = e - s;
        if (n >= snipcap) n = snipcap - 1;
        memcpy(snip, dt->buf + s, n);
        snip[n] = 0;
        for (k = 0; k < n; k++) {
            if (snip[k] == '\r' || snip[k] == '\n' || snip[k] == '\t') snip[k] = ' ';
        }
    }
    return dt->page_no[i];
}

/* 解析 ISO 风格时间：YYYY-MM-DD[ T]HH:MM:SS / YYYY-MM-DD / YYYY/MM/DD，按 UTC 处理。
 * 成功返回 1 并写入 *out，失败返回 0。 */
static int CrParseTime(const char* s_in, time_t* out) {
    char s[64];
    int Y = 0, M = 0, D = 0, h = 0, mi = 0, sec = 0, n = 0;
    struct tm tm;
    size_t i;
    if (!s_in) return 0;
    snprintf(s, sizeof(s), "%s", s_in);
    CrTrim(s);
    if (!s[0]) return 0;
    for (i = 0; s[i]; i++) {
        if (s[i] == '/') s[i] = '-';
        else if (s[i] == 'T' || s[i] == 't') s[i] = ' ';
    }
    n = sscanf(s, "%d-%d-%d %d:%d:%d", &Y, &M, &D, &h, &mi, &sec);
    if (n < 3) {
        n = sscanf(s, "%d-%d-%d %d:%d", &Y, &M, &D, &h, &mi);
        if (n < 3) return 0;
        sec = 0;
    }
    if (Y < 1900 || Y > 2200) return 0;
    if (M < 1 || M > 12 || D < 1 || D > 31) return 0;
    if (h < 0 || h > 23 || mi < 0 || mi > 59 || sec < 0 || sec > 60) return 0;
    memset(&tm, 0, sizeof(tm));
    tm.tm_year = Y - 1900;
    tm.tm_mon = M - 1;
    tm.tm_mday = D;
    tm.tm_hour = h;
    tm.tm_min = mi;
    tm.tm_sec = sec;
    if (out) {
#ifdef _WIN32
        *out = _mkgmtime(&tm);
#else
        *out = timegm(&tm);
#endif
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 审查结果构建                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    const char* key;
    const char* name;
    const char* desc;
    cJSON* findings;
    int crit;
    int warn;
    int info;
    int no_data;
} CrDim;

typedef struct {
    CrDim dims[6];
    int ndims;
    time_t now;
} CrCtx;

static void CrDimInit(CrCtx* ctx, int idx, const char* key, const char* name, const char* desc) {
    CrDim* d = &ctx->dims[idx];
    memset(d, 0, sizeof(*d));
    d->key = key;
    d->name = name;
    d->desc = desc;
    d->findings = cJSON_CreateArray();
    ctx->ndims = idx + 1;
}

static void CrAddId(cJSON* finding, const char* key, const char* id) {
    cJSON* arr;
    cJSON* it;
    if (!finding || !id || !*id) return;
    arr = CrGet(finding, key);
    if (!arr) {
        arr = cJSON_CreateArray();
        if (!arr) return;
        cJSON_AddItemToObject(finding, key, arr);
    }
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && strcmp(it->valuestring, id) == 0) return;
    }
    cJSON_AddItemToArray(arr, cJSON_CreateString(id));
}

/* 新增一条 finding；未使用的 id 传 NULL 或空串即可。返回 finding 便于追加多 id。 */
static cJSON* CrFind(CrDim* d, const char* rule_id, const char* severity,
                     const char* title, const char* detail, const char* suggestion,
                     const char* case_id, const char* ev_id, const char* doc_id,
                     const char* dl_id, const char* meeting_id, const char* measure_id) {
    cJSON* f = cJSON_CreateObject();
    if (!f) return NULL;
    cJSON_AddStringToObject(f, "rule_id", rule_id ? rule_id : "");
    cJSON_AddStringToObject(f, "severity", severity ? severity : "info");
    cJSON_AddStringToObject(f, "title", title ? title : "");
    cJSON_AddStringToObject(f, "detail", detail ? detail : "");
    if (case_id && *case_id) cJSON_AddStringToObject(f, "case_id", case_id);
    CrAddId(f, "evidence_ids", ev_id);
    CrAddId(f, "document_ids", doc_id);
    CrAddId(f, "deadline_ids", dl_id);
    CrAddId(f, "meeting_ids", meeting_id);
    CrAddId(f, "measure_ids", measure_id);
    if (suggestion) cJSON_AddStringToObject(f, "suggestion", suggestion);
    if (d && d->findings) cJSON_AddItemToArray(d->findings, f);
    if (d) {
        if (strcmp(severity, "critical") == 0) d->crit++;
        else if (strcmp(severity, "warning") == 0) d->warn++;
        else d->info++;
    }
    return f;
}

static int CrDimScore(CrDim* d) {
    int s = 100 - d->crit * 25 - d->warn * 10 - d->info * 3;
    if (s < 0) s = 0;
    if (d->no_data && s > 55) s = 55;
    return s;
}

/* ------------------------------------------------------------------ */
/* 通用状态判定                                                        */
/* ------------------------------------------------------------------ */

static int CrIsDoneStatus(const char* st) {
    if (!st || !*st) return 0;
    if (CrContains(st, "未完成") || CrContains(st, "未办结") || CrContains(st, "待")) return 0;
    if (CrIContains(st, "done") || CrContains(st, "已完成") || CrContains(st, "已办结") ||
        CrContains(st, "已履行") || CrContains(st, "已结束") || CrContains(st, "完成") ||
        CrContains(st, "办结")) return 1;
    return 0;
}

static int CrIsSealedStatus(const char* st) {
    if (!st || !*st) return 0;
    if (CrContains(st, "待封") || CrContains(st, "未封") || CrContains(st, "待入库") ||
        CrContains(st, "未入库")) return 0;
    return CrContains(st, "封存") || CrContains(st, "已封") || CrContains(st, "密封") ||
           CrContains(st, "入库");
}

static int CrCaseMoved(const char* case_status) {
    if (!case_status || !*case_status) return 0;
    return CrContains(case_status, "移送") || CrContains(case_status, "起诉");
}

static int CrCaseNoCase(const char* case_status) {
    if (!case_status || !*case_status) return 0;
    return CrContains(case_status, "不予立案") || CrContains(case_status, "不立案");
}

/* ================================================================== */
/* 维度 1：程序维度                                                    */
/* ================================================================== */

static void CrCheckProcedure(CrCtx* ctx, cJSON* root, cJSON* cj, const char* case_id) {
    CrDim* d = &ctx->dims[0];
    cJSON* docs = CrArr(root, "documents");
    cJSON* measures = CrArr(root, "measures");
    cJSON* deadlines = CrArr(root, "deadlines");
    char case_no[128], title[256], status[128], type[128];
    char detail[512];
    int has_case = (cj != NULL);

    CrStr(cj, "case_no", case_no, sizeof(case_no));
    CrStr(cj, "title", title, sizeof(title));
    CrStr(cj, "status", status, sizeof(status));
    CrStr(cj, "type", type, sizeof(type));

    if (!has_case && CrArrSize(docs) == 0 && CrArrSize(measures) == 0 && CrArrSize(deadlines) == 0) {
        d->no_data = 1;
        CrFind(d, "PROC_DATA_INSUFFICIENT", "warning", "数据不足：缺少案件程序信息",
               "输入未包含 case、documents、measures、deadlines 中的任何数据，无法审查程序合法性。",
               "请补充案件基本信息、文书、强制措施及期限数据后重试。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    if (has_case) {
        if (!case_no[0]) {
            CrFind(d, "PROC_CASE_NO_MISSING", "critical", "案件编号缺失",
                   "案件基本信息中缺少 case_no（案件编号），无法唯一标识卷宗。",
                   "请在案件登记信息中补充规范的案件编号。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
        if (!title[0]) {
            CrFind(d, "PROC_CASE_TITLE_MISSING", "warning", "案件标题缺失",
                   "案件基本信息中缺少 title（案件标题/案由），卷宗检索与展示不完整。",
                   "请补充案件标题（如“张三盗窃案”）。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }

    /* 状态与要素不匹配：已移送但无起诉意见书类文书 */
    if (has_case && CrCaseMoved(status)) {
        int found = 0;
        cJSON* doc;
        cJSON_ArrayForEach(doc, docs) {
            char dt[128], tt[256];
            CrStr(doc, "type", dt, sizeof(dt));
            CrStr(doc, "title", tt, sizeof(tt));
            if (CrContains(dt, "起诉意见书") || CrContains(tt, "起诉意见书")) { found = 1; break; }
        }
        if (!found) {
            CrFind(d, "PROC_MOVED_NO_OPINION", "critical", "已移送但缺少起诉意见书类文书",
                   "案件状态为“已移送/审查起诉”，但文书中未发现起诉意见书（type 或 title 含“起诉意见书”）。",
                   "移送审查起诉前应制作并随案移送起诉意见书。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }

    /* 状态与要素不匹配：不予立案但无依据说明 */
    if (has_case && CrCaseNoCase(status)) {
        int found = 0;
        cJSON* doc;
        cJSON_ArrayForEach(doc, docs) {
            char dt[128], tt[256];
            CrDocText dct;
            CrStr(doc, "type", dt, sizeof(dt));
            CrStr(doc, "title", tt, sizeof(tt));
            CrDocTextBuild(&dct, doc);
            if (dct.nonempty && (CrContains(dct.buf, "依据") || CrContains(dct.buf, "理由") ||
                                 CrContains(dct.buf, "说明") ||
                                 CrContains(dt, "不予立案") || CrContains(tt, "不予立案") ||
                                 CrContains(dt, "不立案") || CrContains(tt, "不立案"))) {
                found = 1;
            }
            CrDocTextFree(&dct);
            if (found) break;
        }
        if (!found) {
            CrFind(d, "PROC_NOPROSEC_NO_BASIS", "critical", "不予立案但缺少依据说明",
                   "案件状态为“不予立案”，但未发现载明不立案依据/理由的文书内容。",
                   "不予立案应制作不予立案决定书或通知书，并在文书中写明法律依据与理由。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }

    /* 文书状态非法 / 立案与不予立案冲突 */
    {
        cJSON* doc;
        const char* allowed[] = {
            "草稿", "拟稿", "审核", "签发", "签章", "送达", "归档", "有效", "无效",
            "撤销", "作出", "立案", "结案", "公开", "发布", "出具", "制作", "批复",
            "备案", "移交", "用印", "审批"
        };
        cJSON* first_pos = NULL;
        cJSON* first_neg = NULL;
        cJSON_ArrayForEach(doc, docs) {
            char dt[128], tt[256], st[128], id[64];
            CrStr(doc, "type", dt, sizeof(dt));
            CrStr(doc, "title", tt, sizeof(tt));
            CrStr(doc, "status", st, sizeof(st));
            CrIdStr(doc, id, sizeof(id));
            if (st[0] && !CrContainsAny(st, allowed, (int)(sizeof(allowed) / sizeof(allowed[0])))) {
                snprintf(detail, sizeof(detail),
                         "文书 %s（类型：%s）状态为“%s”，不属于合法办理状态集合。", id, dt, st);
                CrFind(d, "PROC_DOC_STATUS_INVALID", "warning", "文书状态非法",
                       detail, "请核对文书状态流转（草稿→审核→签发→送达→归档）。",
                       case_id, NULL, id, NULL, NULL, NULL);
            }
            if ((CrContains(dt, "立案决定书") || CrContains(tt, "立案决定书")) &&
                !CrContains(dt, "不予立案") && !CrContains(dt, "不立案") &&
                !CrContains(tt, "不予立案") && !CrContains(tt, "不立案")) {
                if (!first_pos) first_pos = doc;
            }
            if (CrContains(dt, "不予立案") || CrContains(tt, "不予立案") ||
                CrContains(dt, "不立案") || CrContains(tt, "不立案") ||
                CrContains(st, "不予立案") || CrContains(st, "不立案")) {
                if (!first_neg) first_neg = doc;
            }
        }
        if (first_pos && first_neg) {
            char idp[64], idn[64], tp[256], tn[256];
            cJSON* fp;
            CrIdStr(first_pos, idp, sizeof(idp));
            CrIdStr(first_neg, idn, sizeof(idn));
            CrStr(first_pos, "title", tp, sizeof(tp));
            CrStr(first_neg, "title", tn, sizeof(tn));
            snprintf(detail, sizeof(detail),
                     "同一案件中并存立案文书“%s”（id=%s）与不予立案文书“%s”（id=%s），立案状态相互矛盾。",
                     tp, idp, tn, idn);
            fp = CrFind(d, "PROC_DOC_STATUS_CONFLICT", "critical", "立案与不予立案文书并存",
                        detail, "核实立案与否的真实决定，及时撤销或归并矛盾文书。",
                        case_id, NULL, idp, NULL, NULL, NULL);
            CrAddId(fp, "document_ids", idn);
        }
    }

    /* 措施无对应期限 / 期限法律依据缺失 */
    {
        cJSON* m;
        cJSON_ArrayForEach(m, measures) {
            char mt[128], mid[64];
            cJSON* dl;
            int matched = 0;
            int basis_ok = 0;
            CrStr(m, "type", mt, sizeof(mt));
            CrIdStr(m, mid, sizeof(mid));
            cJSON_ArrayForEach(dl, deadlines) {
                char nt[128];
                CrStr(dl, "node_type", nt, sizeof(nt));
                if ((mt[0] && nt[0] && (CrContains(nt, mt) || CrContains(mt, nt))) ||
                    (mid[0] && (CrContains(nt, mid) || CrContains(nt, "措施")))) {
                    char basis[256];
                    matched = 1;
                    CrStr(dl, "legal_basis", basis, sizeof(basis));
                    if (basis[0]) basis_ok = 1;
                    if (!basis[0]) {
                        char dlid[64];
                        CrIdStr(dl, dlid, sizeof(dlid));
                        snprintf(detail, sizeof(detail),
                                 "措施 %s（%s）对应的期限节点 %s 缺少 legal_basis（法律依据）。",
                                 mid, mt, dlid);
                        CrFind(d, "PROC_MEASURE_NO_LEGAL_BASIS", "warning", "措施期限缺少法律依据",
                               detail, "为强制措施对应的期限节点补充法律依据条款。",
                               case_id, NULL, NULL, dlid, NULL, mid);
                    }
                }
            }
            if (!matched) {
                snprintf(detail, sizeof(detail),
                         "强制措施 %s（类型：%s）未找到对应的期限节点（deadlines 中无匹配 node_type）。",
                         mid, mt);
                CrFind(d, "PROC_MEASURE_NO_DEADLINE", "warning", "措施缺少对应期限",
                       detail, "为每项强制措施配置法定期限节点并明确起止时间与法律依据。",
                       case_id, NULL, NULL, NULL, NULL, mid);
            } else if (!basis_ok) {
                /* 已在上面逐条报告缺失法律依据，此处不重复 */
            }
        }
    }
}

/* ================================================================== */
/* 维度 2：证据维度                                                    */
/* ================================================================== */

static int CrCustodyHasLoss(const char* s) {
    return CrContains(s, "遗失") || CrContains(s, "丢失") || CrContains(s, "损毁") ||
           CrContains(s, "灭失") || CrContains(s, "被盗") || CrContains(s, "断裂") ||
           CrContains(s, "中断");
}

static void CrCheckEvidence(CrCtx* ctx, cJSON* root, cJSON* cj, const char* case_id) {
    CrDim* d = &ctx->dims[1];
    cJSON* evs = CrArr(root, "evidences");
    char case_status[128];
    char detail[512];
    int moved;
    int nev = CrArrSize(evs);
    int i, j;

    CrStr(cj, "status", case_status, sizeof(case_status));
    moved = CrCaseMoved(case_status);

    if (nev == 0) {
        d->no_data = 1;
        CrFind(d, "EVID_DATA_INSUFFICIENT", "warning", "数据不足：未提供证据材料",
               "输入中 evidences 为空或缺失，无法审查证据完整性、封存与保管链。",
               "请补充随案证据清单（编号、哈希、描述、状态、收集时间等）。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    for (i = 0; i < nev; i++) {
        cJSON* e = cJSON_GetArrayItem(evs, i);
        char id[64], code[64], st[128], hash[256], desc[512];
        CrIdStr(e, id, sizeof(id));
        CrStr(e, "code", code, sizeof(code));
        CrStr(e, "status", st, sizeof(st));
        CrStr(e, "hash", hash, sizeof(hash));
        CrStr(e, "description", desc, sizeof(desc));
        if (!desc[0]) {
            char src2[256];
            CrStr(e, "source", src2, sizeof(src2));
            if (src2[0]) snprintf(desc, sizeof(desc), "%s", src2);
        }

        /* 证据缺哈希 */
        if (!hash[0]) {
            snprintf(detail, sizeof(detail), "证据 %s（编号：%s）缺少 hash 字段，无法校验完整性。",
                     id, code[0] ? code : "无编号");
            CrFind(d, "EVID_MISSING_HASH", "critical", "证据缺少哈希值",
                   detail, "对证据原始文件计算 SHA-256/SM3 并写入证据登记信息。",
                   case_id, id, NULL, NULL, NULL, NULL);
        }

        /* 证据无描述/来源 */
        if (!desc[0]) {
            snprintf(detail, sizeof(detail), "证据 %s（编号：%s）缺少 description/来源说明。",
                     id, code[0] ? code : "无编号");
            CrFind(d, "EVID_MISSING_DESCRIPTION", "warning", "证据缺少描述或来源",
                   detail, "补充证据名称、特征、提取地点及来源说明。",
                   case_id, id, NULL, NULL, NULL, NULL);
        }

        /* 未封存即移送 */
        if (CrContains(st, "移送") && !CrIsSealedStatus(st)) {
            snprintf(detail, sizeof(detail),
                     "证据 %s（编号：%s）状态为“%s”，显示已移送但未包含封存/入库标记。",
                     id, code[0] ? code : "无编号", st);
            CrFind(d, "EVID_TRANSFER_UNSEALED", "critical", "证据未封存即移送",
                   detail, "移送前应对实物证据封存并记录封存状态，随案办理交接手续。",
                   case_id, id, NULL, NULL, NULL, NULL);
        } else if (moved && !CrIsSealedStatus(st)) {
            snprintf(detail, sizeof(detail),
                     "案件已移送，但证据 %s（编号：%s）状态仍为“%s”，未处于封存/入库状态。",
                     id, code[0] ? code : "无编号", st[0] ? st : "空");
            CrFind(d, "EVID_TRANSFER_UNSEALED", "critical", "证据未封存即移送",
                   detail, "移送前应对证据完成封存并同步更新证据状态。",
                   case_id, id, NULL, NULL, NULL, NULL);
        }

        /* 证据状态与案件状态不匹配：已移送案件证据仍在发现/提取态 */
        if (moved && (CrContains(st, "发现") || CrContains(st, "待提取") ||
                      CrContains(st, "提取中") || CrContains(st, "未提取"))) {
            snprintf(detail, sizeof(detail),
                     "案件状态为“%s”，但证据 %s（编号：%s）状态仍为“%s”（发现/提取阶段）。",
                     case_status, id, code[0] ? code : "无编号", st);
            CrFind(d, "EVID_STATUS_MISMATCH", "warning", "证据状态与案件状态不匹配",
                   detail, "随案移送时证据应完成提取、固定并更新为已封存/随案状态。",
                   case_id, id, NULL, NULL, NULL, NULL);
        }

        /* 编号重复 */
        if (code[0]) {
            for (j = 0; j < i; j++) {
                cJSON* e2 = cJSON_GetArrayItem(evs, j);
                char code2[64], id2[64];
                CrStr(e2, "code", code2, sizeof(code2));
                if (strcmp(code, code2) == 0) {
                    cJSON* f;
                    CrIdStr(e2, id2, sizeof(id2));
                    snprintf(detail, sizeof(detail),
                             "证据编号“%s”重复出现：%s 与 %s。", code, id2[0] ? id2 : "?", id[0] ? id : "?");
                    f = CrFind(d, "EVID_DUPLICATE_CODE", "warning", "证据编号重复",
                               detail, "对证据重新编号，确保每条证据具有唯一编号。",
                               case_id, id2, NULL, NULL, NULL, NULL);
                    CrAddId(f, "evidence_ids", id);
                    break;
                }
            }
        }

        /* 保管链：若存在 custody 事件数组，按时间与状态检测 */
        {
            cJSON* cust = CrGet(e, "custody");
            if (cust && cJSON_IsArray(cust)) {
                int n = cJSON_GetArraySize(cust);
                time_t prev = 0;
                int have_prev = 0;
                int ci;
                if (n == 0) {
                    snprintf(detail, sizeof(detail), "证据 %s（编号：%s）存在 custody 字段但记录为空。",
                             id, code[0] ? code : "无编号");
                    CrFind(d, "EVID_CUSTODY_EMPTY", "info", "证据保管链记录为空",
                           detail, "补充证据提取、封存、移交、退还等各环节保管记录。",
                           case_id, id, NULL, NULL, NULL, NULL);
                }
                for (ci = 0; ci < n; ci++) {
                    cJSON* ev = cJSON_GetArrayItem(cust, ci);
                    char ts[64] = "", cst[256] = "";
                    time_t t = 0;
                    int has_t = 0;
                    if (cJSON_IsString(ev) && ev->valuestring) {
                        snprintf(cst, sizeof(cst), "%s", ev->valuestring);
                    } else if (cJSON_IsObject(ev)) {
                        CrStr(ev, "time", ts, sizeof(ts));
                        if (!ts[0]) CrStr(ev, "at", ts, sizeof(ts));
                        if (!ts[0]) CrStr(ev, "timestamp", ts, sizeof(ts));
                        CrStr(ev, "status", cst, sizeof(cst));
                        if (!cst[0]) CrStr(ev, "action", cst, sizeof(cst));
                        if (!cst[0]) CrStr(ev, "note", cst, sizeof(cst));
                        if (ts[0]) {
                            if (CrParseTime(ts, &t)) has_t = 1;
                        }
                    }
                    if (CrCustodyHasLoss(cst)) {
                        snprintf(detail, sizeof(detail),
                                 "证据 %s（编号：%s）保管链第 %d 条记录出现异常状态：“%s”。",
                                 id, code[0] ? code : "无编号", ci + 1, cst);
                        CrFind(d, "EVID_CUSTODY_BROKEN", "critical", "证据保管链断裂",
                               detail, "立即核查证据去向并补正保管链条，必要时重新提取或说明。",
                               case_id, id, NULL, NULL, NULL, NULL);
                    }
                    if (has_t) {
                        if (have_prev && t < prev) {
                            snprintf(detail, sizeof(detail),
                                     "证据 %s（编号：%s）保管链第 %d 条记录时间（%s）早于前序记录，保管链时间倒挂。",
                                     id, code[0] ? code : "无编号", ci + 1, ts);
                            CrFind(d, "EVID_CUSTODY_TIME_ORDER", "warning", "证据保管链时间倒挂",
                                   detail, "核对保管记录时间，按实际交接顺序更正记录。",
                                   case_id, id, NULL, NULL, NULL, NULL);
                        }
                        prev = t;
                        have_prev = 1;
                    }
                }
            }
        }
    }
}

/* ================================================================== */
/* 维度 3：期限维度                                                    */
/* ================================================================== */

static void CrCheckDeadlines(CrCtx* ctx, cJSON* root, const char* case_id) {
    CrDim* d = &ctx->dims[2];
    cJSON* dls = CrArr(root, "deadlines");
    int n = CrArrSize(dls);
    int i, j;
    char detail[512];

    if (n == 0) {
        d->no_data = 1;
        CrFind(d, "DL_DATA_INSUFFICIENT", "warning", "数据不足：未提供期限节点",
               "输入中 deadlines 为空或缺失，无法审查超期、临期与法律依据。",
               "请补充案件各诉讼节点期限（node_type、due_at、status、legal_basis）。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    for (i = 0; i < n; i++) {
        cJSON* dl = cJSON_GetArrayItem(dls, i);
        char id[64], nt[128], due[64], st[128], basis[256];
        time_t due_t = 0;
        int due_ok;
        int done;
        CrIdStr(dl, id, sizeof(id));
        CrStr(dl, "node_type", nt, sizeof(nt));
        CrStr(dl, "due_at", due, sizeof(due));
        CrStr(dl, "status", st, sizeof(st));
        CrStr(dl, "legal_basis", basis, sizeof(basis));
        due_ok = CrParseTime(due, &due_t);
        done = CrIsDoneStatus(st);

        if (!due[0] || !due_ok) {
            snprintf(detail, sizeof(detail),
                     "期限节点 %s（%s）的 due_at“%s”缺失或不是可解析的时间格式。",
                     id, nt[0] ? nt : "未命名节点", due[0] ? due : "空");
            CrFind(d, "DL_INVALID_DUE_AT", "warning", "期限缺少有效到期时间",
                   detail, "请以 YYYY-MM-DD HH:MM:SS 格式填写到期时间。",
                   case_id, NULL, NULL, id, NULL, NULL);
        } else if (!done) {
            long long diff = (long long)due_t - (long long)ctx->now;
            if (diff < 0) {
                long long h = (-diff) / 3600;
                snprintf(detail, sizeof(detail),
                         "期限节点 %s（%s）已于 %s 到期，当前状态为“%s”，已超期约 %lld 小时。",
                         id, nt[0] ? nt : "未命名节点", due, st[0] ? st : "空", h);
                CrFind(d, "DL_OVERDUE", "critical", "期限超期未完成",
                       detail, "立即办理该期限节点或依法办理延长手续并留存审批记录。",
                       case_id, NULL, NULL, id, NULL, NULL);
            } else if (diff <= 24LL * 3600) {
                snprintf(detail, sizeof(detail),
                         "期限节点 %s（%s）将于 %s 到期（24 小时内），当前状态“%s”。",
                         id, nt[0] ? nt : "未命名节点", due, st[0] ? st : "空");
                CrFind(d, "DL_NEAR_24H", "warning", "期限临近超期（24小时内）",
                       detail, "尽快完成该节点工作，避免超期。",
                       case_id, NULL, NULL, id, NULL, NULL);
            } else if (diff <= 72LL * 3600) {
                snprintf(detail, sizeof(detail),
                         "期限节点 %s（%s）将于 %s 到期（72 小时内），当前状态“%s”。",
                         id, nt[0] ? nt : "未命名节点", due, st[0] ? st : "空");
                CrFind(d, "DL_NEAR_72H", "info", "期限临近超期（72小时内）",
                       detail, "提前安排该节点办理进度。",
                       case_id, NULL, NULL, id, NULL, NULL);
            }
        }

        if (!basis[0]) {
            if (done) {
                snprintf(detail, sizeof(detail),
                         "期限节点 %s（%s）状态为“%s”，但未填写 legal_basis（法律依据）。",
                         id, nt[0] ? nt : "未命名节点", st);
                CrFind(d, "DL_DONE_NO_BASIS", "warning", "已完成节点缺少法律依据",
                       detail, "补充该节点办理所依据的法律条款及完成情况说明。",
                       case_id, NULL, NULL, id, NULL, NULL);
            } else {
                snprintf(detail, sizeof(detail),
                         "期限节点 %s（%s）缺少 legal_basis（法律依据）。",
                         id, nt[0] ? nt : "未命名节点");
                CrFind(d, "DL_NO_LEGAL_BASIS", "warning", "期限缺少法律依据",
                       detail, "在期限节点中补充对应法律条款依据。",
                       case_id, NULL, NULL, id, NULL, NULL);
            }
        }

        /* 重复节点异常 */
        if (nt[0]) {
            for (j = 0; j < i; j++) {
                cJSON* dl2 = cJSON_GetArrayItem(dls, j);
                char nt2[128], id2[64];
                CrStr(dl2, "node_type", nt2, sizeof(nt2));
                if (strcmp(nt, nt2) == 0) {
                    cJSON* f;
                    CrIdStr(dl2, id2, sizeof(id2));
                    snprintf(detail, sizeof(detail),
                             "期限节点类型“%s”重复出现：%s 与 %s。", nt, id2[0] ? id2 : "?", id[0] ? id : "?");
                    f = CrFind(d, "DL_DUPLICATE_NODE", "warning", "期限节点重复",
                               detail, "核实是否存在重复登记或应合并的诉讼节点。",
                               case_id, NULL, NULL, id2, NULL, NULL);
                    CrAddId(f, "deadline_ids", id);
                    break;
                }
            }
        }
    }
}

/* ================================================================== */
/* 维度 4：文书维度                                                    */
/* ================================================================== */

typedef struct {
    const char* name;
    const char* kws[6];
} CrDocKind;

/* 关键词按“更具辨识度优先”排列 */
static const CrDocKind g_doc_kinds[] = {
    {"不予立案决定书", {"不予立案决定", "不予立案通知", "不立案决定", "不予立案", "不立案", NULL}},
    {"起诉意见书", {"起诉意见书", "起诉书", NULL}},
    {"立案决定书", {"立案决定书", "立案通知", "受案登记", "立案", NULL}},
    {"证据目录", {"证据目录", "证据清单", "证据卷", NULL}},
    {"讯问笔录", {"讯问笔录", NULL}},
    {"询问笔录", {"询问笔录", NULL}},
    {"拘留证", {"拘留证", "拘留通知", NULL}},
    {"逮捕证", {"逮捕证", "逮捕决定", NULL}},
    {"取保候审决定书", {"取保候审", NULL}},
    {"会议纪要", {"会议纪要", "纪要", NULL}},
    {"鉴定意见", {"鉴定意见", "鉴定书", "鉴定报告", NULL}},
    {"勘验笔录", {"勘验笔录", "勘验检查", NULL}},
    {"搜查证", {"搜查证", NULL}},
    {"扣押决定书", {"扣押决定", "扣押清单", NULL}},
    {"起诉书", {"起诉书", NULL}},
    {"判决书", {"判决书", NULL}}
};

static int CrMatchDocKind(const char* text) {
    int i, k;
    if (!text || !*text) return -1;
    for (i = 0; i < (int)(sizeof(g_doc_kinds) / sizeof(g_doc_kinds[0])); i++) {
        for (k = 0; k < 6 && g_doc_kinds[i].kws[k]; k++) {
            if (CrContains(text, g_doc_kinds[i].kws[k])) return i;
        }
    }
    return -1;
}

static int CrDocPresent(cJSON* docs, const char* kw, int exclude_neg) {
    cJSON* doc;
    cJSON_ArrayForEach(doc, docs) {
        char dt[128], tt[256];
        CrStr(doc, "type", dt, sizeof(dt));
        CrStr(doc, "title", tt, sizeof(tt));
        if (!CrContains(dt, kw) && !CrContains(tt, kw)) continue;
        if (exclude_neg && (CrContains(dt, "不予立案") || CrContains(dt, "不立案") ||
                            CrContains(tt, "不予立案") || CrContains(tt, "不立案"))) continue;
        return 1;
    }
    return 0;
}

static void CrCheckDocuments(CrCtx* ctx, cJSON* root, cJSON* cj, const char* case_id) {
    CrDim* d = &ctx->dims[3];
    cJSON* docs = CrArr(root, "documents");
    cJSON* evs = CrArr(root, "evidences");
    char status[128], type[128];
    char detail[512];
    int n = CrArrSize(docs);
    int i, nev = CrArrSize(evs);

    CrStr(cj, "status", status, sizeof(status));
    CrStr(cj, "type", type, sizeof(type));

    if (n == 0) {
        d->no_data = 1;
        CrFind(d, "DOC_DATA_INSUFFICIENT", "warning", "数据不足：未提供文书材料",
               "输入中 documents 为空或缺失，无法审查文书齐备性、内容与签章送达。",
               "请补充案件文书清单（类型、标题、状态、内容、制作时间）。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    /* 必需文书缺件（按案件类型/状态映射的内置规则表） */
    if (CrCaseNoCase(status)) {
        if (!CrDocPresent(docs, "不予立案", 0) && !CrDocPresent(docs, "不立案", 0)) {
            CrFind(d, "DOC_REQUIRED_MISSING", "critical", "必需文书缺件：不予立案决定书",
                   "案件状态为“不予立案”，但文书中未发现不予立案决定书/通知书。",
                   "补充制作不予立案决定书并送达控告人。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    } else {
        if (!CrDocPresent(docs, "立案决定书", 1) && !CrDocPresent(docs, "立案通知", 0) &&
            !CrDocPresent(docs, "受案登记", 0)) {
            CrFind(d, "DOC_REQUIRED_MISSING", "critical", "必需文书缺件：立案决定书",
                   "案件未发现立案决定书/立案通知书等立案文书。",
                   "补充立案决定书并注明立案日期与法律依据。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }
    if (CrCaseMoved(status) || CrContains(type, "起诉")) {
        if (!CrDocPresent(docs, "起诉意见书", 0)) {
            CrFind(d, "DOC_REQUIRED_MISSING", "critical", "必需文书缺件：起诉意见书",
                   "案件已移送审查起诉，但文书中缺少起诉意见书。",
                   "补充制作起诉意见书并随案移送。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }
    if (nev > 0) {
        if (!CrDocPresent(docs, "证据目录", 0) && !CrDocPresent(docs, "证据清单", 0) &&
            !CrDocPresent(docs, "证据卷", 0)) {
            CrFind(d, "DOC_REQUIRED_MISSING", "warning", "必需文书缺件：证据目录",
                   "案件已有证据材料，但文书中未发现证据目录/证据清单。",
                   "补充制作证据目录，列明证据编号、名称、来源及证明事项。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
    }

    for (i = 0; i < n; i++) {
        cJSON* doc = cJSON_GetArrayItem(docs, i);
        char id[64], dt[128], tt[256], st[128], created[64];
        CrDocText dct;
        const char* ct;
        int j;
        CrIdStr(doc, id, sizeof(id));
        CrStr(doc, "type", dt, sizeof(dt));
        CrStr(doc, "title", tt, sizeof(tt));
        CrStr(doc, "status", st, sizeof(st));
        CrDocTextBuild(&dct, doc);
        ct = (dct.buf && dct.nonempty) ? dct.buf : "";
        CrStr(doc, "created_at", created, sizeof(created));

        /* 内容为空 */
        if (!ct[0]) {
            snprintf(detail, sizeof(detail), "文书 %s（类型：%s，标题：%s）content 为空。",
                     id, dt[0] ? dt : "未填", tt[0] ? tt : "未填");
            CrFind(d, "DOC_CONTENT_EMPTY", "warning", "文书内容为空",
                   detail, "补充文书正文内容，确保文书要素完整。",
                   case_id, NULL, id, NULL, NULL, NULL);
        }

        /* 标题与类型不符 */
        if (dt[0] && tt[0]) {
            int kt = CrMatchDocKind(dt);
            int ki = CrMatchDocKind(tt);
            if (kt >= 0 && ki >= 0 && kt != ki) {
                snprintf(detail, sizeof(detail),
                         "文书 %s 类型为“%s”，但标题“%s”对应“%s”类文书，标题与类型不一致。",
                         id, dt, tt, g_doc_kinds[ki].name);
                CrFind(d, "DOC_TITLE_TYPE_MISMATCH", "warning", "文书标题与类型不符",
                       detail, "核对文书类型与标题，确保与文书实际内容一致。",
                       case_id, NULL, id, NULL, NULL, NULL);
            }
        }

        /* 未签章即送达（状态流转不一致） */
        if (CrContains(st, "送达")) {
            int signed_mark = 0;
            if (CrContains(st, "签") || CrContains(ct, "签章") || CrContains(ct, "盖章") ||
                CrContains(ct, "签名") || CrContains(ct, "签字") || CrContains(ct, "签发") ||
                CrContains(tt, "签章") || CrContains(dt, "签章")) {
                signed_mark = 1;
            }
            if (!signed_mark) {
                for (j = 0; j < n && !signed_mark; j++) {
                    cJSON* d2 = cJSON_GetArrayItem(docs, j);
                    char st2[128], dt2[128];
                    CrStr(d2, "status", st2, sizeof(st2));
                    CrStr(d2, "type", dt2, sizeof(dt2));
                    if (dt2[0] && strcmp(dt2, dt) == 0 &&
                        (CrContains(st2, "签章") || CrContains(st2, "已签发"))) {
                        signed_mark = 1;
                    }
                }
            }
            if (!signed_mark) {
                snprintf(detail, sizeof(detail),
                         "文书 %s（类型：%s）状态为“%s”，但正文与状态中均未发现签章/签发记录。",
                         id, dt[0] ? dt : "未填", st);
                CrFind(d, "DOC_UNSIGNED_DELIVERED", "warning", "未签章即送达",
                       detail, "送达前完成签发、用印/签章手续并留存记录。",
                       case_id, NULL, id, NULL, NULL, NULL);
            }
        }
        CrDocTextFree(&dct);
    }
}

/* ================================================================== */
/* 维度 5：一致性维度                                                  */
/* ================================================================== */

/* 收集人员姓名用于文本扫描 */
static int CrTextHasAnyPersonName(const char* text, cJSON* persons) {
    cJSON* p;
    cJSON_ArrayForEach(p, persons) {
        char name[128];
        CrStr(p, "name", name, sizeof(name));
        if (name[0] && CrContains(text, name)) return 1;
    }
    return 0;
}

static int CrCodeExists(cJSON* evs, const char* tok, size_t toklen) {
    cJSON* e;
    cJSON_ArrayForEach(e, evs) {
        char code[64], id[64];
        CrStr(e, "code", code, sizeof(code));
        CrIdStr(e, id, sizeof(id));
        if ((code[0] && strlen(code) == toklen && _strnicmp(code, tok, toklen) == 0) ||
            (id[0] && strlen(id) == toklen && _strnicmp(id, tok, toklen) == 0)) return 1;
    }
    return 0;
}

/* 判断 ASCII token 是否形如证据编号：字母前缀(1-5)+可选分隔+数字(1-8)+可选后缀 */
static int CrIsCodeLike(const char* tok) {
    size_t i = 0, n;
    int letters = 0, digits = 0, dash = 0;
    n = strlen(tok);
    if (n < 3 || n > 24) return 0;
    while (isalpha((unsigned char)tok[i]) && i < n && letters < 10) { letters++; i++; }
    if (letters < 1 || letters > 5) return 0;
    if (i < n && (tok[i] == '-' || tok[i] == '_')) { dash = 1; i++; }
    while (i < n && isdigit((unsigned char)tok[i]) && digits < 12) { digits++; i++; }
    if (digits < 1 || digits > 8) return 0;
    if (i < n && (tok[i] == '-' || tok[i] == '_')) { dash = 1; i++; }
    while (i < n && isalnum((unsigned char)tok[i])) i++;
    if (i != n) return 0;
    (void)dash;
    return 1;
}

/* 在文本中查找形如证据编号但不存在于证据清单的引用；返回第一个未知编号到 out */
static int CrFindUnknownCodeRef(const char* text, cJSON* evs, char* out, size_t cap) {
    size_t i = 0, n;
    if (!text || !evs) return 0;
    n = strlen(text);
    while (i < n) {
        unsigned char c = (unsigned char)text[i];
        if (isalpha(c)) {
            size_t s = i, e;
            while (i < n && (isalnum((unsigned char)text[i]) || text[i] == '-' || text[i] == '_')) i++;
            e = i;
            if (e - s >= 3 && e - s <= 24) {
                char tok[32];
                size_t len = e - s;
                if (len >= sizeof(tok)) len = sizeof(tok) - 1;
                memcpy(tok, text + s, len);
                tok[len] = 0;
                if (CrIsCodeLike(tok) && !CrCodeExists(evs, tok, len)) {
                    snprintf(out, cap, "%s", tok);
                    return 1;
                }
            }
        } else {
            i++;
        }
    }
    return 0;
}

static void CrScanRefs(CrDim* d, cJSON* evs, const char* text, const char* case_id,
                       const char* ev_id, const char* doc_id, const char* meeting_id,
                       const char* source_label) {
    char tok[32];
    char detail[512];
    if (!text || !text[0]) return;
    if (CrFindUnknownCodeRef(text, evs, tok, sizeof(tok))) {
        snprintf(detail, sizeof(detail),
                 "%s中引用了证据编号“%s”，但证据清单中不存在该编号。",
                 source_label ? source_label : "文本", tok);
        CrFind(d, "CONS_EVID_CODE_REF_UNKNOWN", "warning", "引用的证据编号不存在",
               detail, "核对文本中的证据编号引用，或补充对应证据材料/更正编号。",
               case_id, ev_id, doc_id, NULL, meeting_id, NULL);
    }
}

static void CrCheckConsistency(CrCtx* ctx, cJSON* root, cJSON* cj, const char* case_id) {
    CrDim* d = &ctx->dims[4];
    cJSON* persons = CrArr(root, "persons");
    cJSON* meetings = CrArr(root, "meetings");
    cJSON* docs = CrArr(root, "documents");
    cJSON* evs = CrArr(root, "evidences");
    cJSON* measures = CrArr(root, "measures");
    cJSON* utts = CrArr(root, "utterances");
    char case_status[128], summary[2048], occurred[64];
    char detail[512];
    time_t occ_t = 0;
    int occ_ok;
    int np = CrArrSize(persons), nm = CrArrSize(meetings), nd = CrArrSize(docs);
    int ne = CrArrSize(evs), nm2 = CrArrSize(measures), nu = CrArrSize(utts);
    int i;

    CrStr(cj, "status", case_status, sizeof(case_status));
    CrStr(cj, "summary", summary, sizeof(summary));
    CrStr(cj, "occurred_at", occurred, sizeof(occurred));
    occ_ok = CrParseTime(occurred, &occ_t);

    if (!cj && np == 0 && nm == 0 && nd == 0 && ne == 0) {
        d->no_data = 1;
        CrFind(d, "CONS_DATA_INSUFFICIENT", "warning", "数据不足：缺少一致性比对数据",
               "输入未包含案件、人员、会议、文书、证据等任一数据，无法进行一致性审查。",
               "请补充完整卷宗数据后重试。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    /* 人员角色覆盖：嫌疑人必要条件；证人/被害人可选但文本提及应覆盖 */
    if (cj) {
        int has_suspect = 0, has_witness = 0, has_victim = 0;
        cJSON* p;
        cJSON_ArrayForEach(p, persons) {
            char role[128];
            CrStr(p, "role", role, sizeof(role));
            if (CrContains(role, "嫌疑") || CrContains(role, "犯罪嫌疑") || CrContains(role, "被告")) has_suspect = 1;
            if (CrContains(role, "证人")) has_witness = 1;
            if (CrContains(role, "被害人") || CrContains(role, "受害人")) has_victim = 1;
        }
        if (!CrCaseNoCase(case_status) && !has_suspect) {
            CrFind(d, "CONS_ROLE_NO_SUSPECT", "warning", "人员角色缺少嫌疑人",
                   "案件已立案/流转，但人员名单中未发现角色为“嫌疑人/犯罪嫌疑人”的人员。",
                   "补充犯罪嫌疑人身份信息及角色标注。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
        if (!has_witness) {
            int mentioned = CrContains(summary, "证人");
            cJSON* doc;
            cJSON_ArrayForEach(doc, docs) {
                CrDocText dct;
                if (mentioned) break;
                CrDocTextBuild(&dct, doc);
                if (dct.nonempty && CrContains(dct.buf, "证人")) mentioned = 1;
                CrDocTextFree(&dct);
            }
            if (mentioned) {
                CrFind(d, "CONS_ROLE_NO_WITNESS", "info", "文本提及证人但人员名单缺少证人角色",
                       "案件概要或文书正文提及“证人”，但 persons 中无 role 包含“证人”的人员。",
                       "补充证人身份及角色信息，或核实文本表述。",
                       case_id, NULL, NULL, NULL, NULL, NULL);
            }
        }
        if (!has_victim) {
            int mentioned = CrContains(summary, "被害人");
            cJSON* doc;
            cJSON_ArrayForEach(doc, docs) {
                CrDocText dct;
                if (mentioned) break;
                CrDocTextBuild(&dct, doc);
                if (dct.nonempty && CrContains(dct.buf, "被害人")) mentioned = 1;
                CrDocTextFree(&dct);
            }
            if (mentioned) {
                CrFind(d, "CONS_ROLE_NO_VICTIM", "info", "文本提及被害人但人员名单缺少被害人角色",
                       "案件概要或文书正文提及“被害人”，但 persons 中无 role 包含“被害人”的人员。",
                       "补充被害人身份及角色信息。",
                       case_id, NULL, NULL, NULL, NULL, NULL);
            }
        }
    }

    /* 会议待办：缺责任人 / 缺期限 / 与纪要、文书不一致 */
    {
        for (i = 0; i < nm; i++) {
            cJSON* m = cJSON_GetArrayItem(meetings, i);
            char mid[64], mmid[64], mtitle[256], overview[2048], mid_full[128];
            cJSON* actions = CrGet(m, "actions");
            int na = CrArrSize(actions), ai;
            CrIdStr(m, mid, sizeof(mid));
            CrStr(m, "meeting_id", mmid, sizeof(mmid));
            CrStr(m, "title", mtitle, sizeof(mtitle));
            CrStr(m, "minutes_overview", overview, sizeof(overview));
            if (!mid[0]) snprintf(mid, sizeof(mid), "%s", mmid);
            snprintf(mid_full, sizeof(mid_full), "%s", mid);
            if (na > 0 && !overview[0]) {
                snprintf(detail, sizeof(detail),
                         "会议 %s（%s）存在 %d 条待办，但 minutes_overview（纪要概览）为空。",
                         mid_full, mtitle, na);
                CrFind(d, "CONS_MINUTES_MISSING", "warning", "会议有待办但纪要概览缺失",
                       detail, "补充会议纪要概览，记录议定事项与待办分工。",
                       case_id, NULL, NULL, NULL, mid_full, NULL);
            }
            for (ai = 0; ai < na; ai++) {
                cJSON* act = cJSON_GetArrayItem(actions, ai);
                char desc[512], owner[128], dueText[128];
                CrStr(act, "description", desc, sizeof(desc));
                CrStr(act, "ownerName", owner, sizeof(owner));
                CrStr(act, "dueText", dueText, sizeof(dueText));
                if (!owner[0]) {
                    snprintf(detail, sizeof(detail),
                             "会议 %s 的待办“%s”未指定 ownerName（责任人）。",
                             mid_full, desc[0] ? desc : "未命名待办");
                    CrFind(d, "CONS_ACTION_NO_OWNER", "warning", "会议待办缺少责任人",
                           detail, "为每条待办明确责任人并落实到人。",
                           case_id, NULL, NULL, NULL, mid_full, NULL);
                }
                if (!dueText[0]) {
                    snprintf(detail, sizeof(detail),
                             "会议 %s 的待办“%s”未填写 dueText（完成期限）。",
                             mid_full, desc[0] ? desc : "未命名待办");
                    CrFind(d, "CONS_ACTION_NO_DUE", "warning", "会议待办缺少完成期限",
                           detail, "为每条待办设定明确完成期限。",
                           case_id, NULL, NULL, NULL, mid_full, NULL);
                }
                if (desc[0]) {
                    int in_minutes = CrContains(overview, desc);
                    int in_docs = 0;
                    cJSON* doc;
                    if (!in_minutes) {
                        cJSON_ArrayForEach(doc, docs) {
                            char dt[128], tt[256];
                            CrDocText dct;
                            CrStr(doc, "type", dt, sizeof(dt));
                            CrStr(doc, "title", tt, sizeof(tt));
                            CrDocTextBuild(&dct, doc);
                            if ((CrContains(dt, "纪要") || CrContains(dt, "会议") ||
                                 CrContains(tt, "纪要") || CrContains(tt, "会议")) &&
                                dct.nonempty && CrContains(dct.buf, desc)) {
                                in_docs = 1;
                            }
                            CrDocTextFree(&dct);
                            if (in_docs) break;
                        }
                    }
                    if (overview[0] && !in_minutes && !in_docs) {
                        snprintf(detail, sizeof(detail),
                                 "会议 %s 的待办“%s”未在 minutes_overview 或会议纪要类文书中体现，记录不一致。",
                                 mid_full, desc);
                        CrFind(d, "CONS_ACTION_INCONSISTENT", "info", "会议待办与纪要/文书不一致",
                               detail, "统一会议待办与纪要、文书中的表述，避免遗漏或冲突。",
                               case_id, NULL, NULL, NULL, mid_full, NULL);
                    }
                }
            }
        }
    }

    /* 日期逻辑倒挂：事件/收集/创建/开始时间晚于当前或早于立案（以 occurred_at 为基准） */
    {
        cJSON* doc;
        cJSON* e;
        cJSON* m;
        cJSON* p;
        cJSON* u;
        if (occ_ok && occ_t > ctx->now) {
            CrFind(d, "CONS_DATE_FUTURE", "warning", "案件发生时间晚于当前时间",
                   "案件 occurred_at 晚于当前系统时间，日期逻辑异常。",
                   "核对案件发生/立案时间录入是否正确。",
                   case_id, NULL, NULL, NULL, NULL, NULL);
        }
        cJSON_ArrayForEach(e, evs) {
            char id[64], ca[64];
            time_t t;
            CrIdStr(e, id, sizeof(id));
            CrStr(e, "collected_at", ca, sizeof(ca));
            if (CrParseTime(ca, &t)) {
                if (t > ctx->now) {
                    snprintf(detail, sizeof(detail), "证据 %s 的 collected_at（%s）晚于当前时间。", id, ca);
                    CrFind(d, "CONS_DATE_FUTURE", "warning", "证据收集时间晚于当前时间",
                           detail, "核对证据收集时间录入。", case_id, id, NULL, NULL, NULL, NULL);
                }
                if (occ_ok && t < occ_t) {
                    snprintf(detail, sizeof(detail),
                             "证据 %s 的 collected_at（%s）早于案件发生/立案时间（%s）。", id, ca, occurred);
                    CrFind(d, "CONS_DATE_BEFORE_INCIDENT", "warning", "证据收集时间早于立案时间",
                           detail, "核对案件发生时间与证据收集时间，必要时补充前置证据来源说明。",
                           case_id, id, NULL, NULL, NULL, NULL);
                }
            }
        }
        cJSON_ArrayForEach(doc, docs) {
            char id[64], ca[64];
            time_t t;
            CrIdStr(doc, id, sizeof(id));
            CrStr(doc, "created_at", ca, sizeof(ca));
            if (CrParseTime(ca, &t)) {
                if (t > ctx->now) {
                    snprintf(detail, sizeof(detail), "文书 %s 的 created_at（%s）晚于当前时间。", id, ca);
                    CrFind(d, "CONS_DATE_FUTURE", "warning", "文书创建时间晚于当前时间",
                           detail, "核对文书制作时间录入。", case_id, NULL, id, NULL, NULL, NULL);
                }
                if (occ_ok && t < occ_t) {
                    snprintf(detail, sizeof(detail),
                             "文书 %s 的 created_at（%s）早于案件发生/立案时间（%s）。", id, ca, occurred);
                    CrFind(d, "CONS_DATE_BEFORE_INCIDENT", "warning", "文书创建时间早于立案时间",
                           detail, "核对文书制作时间与立案时间先后顺序。",
                           case_id, NULL, id, NULL, NULL, NULL);
                }
            }
        }
        cJSON_ArrayForEach(m, measures) {
            char id[64], sa[64];
            time_t t;
            CrIdStr(m, id, sizeof(id));
            CrStr(m, "start_at", sa, sizeof(sa));
            if (CrParseTime(sa, &t)) {
                if (t > ctx->now) {
                    snprintf(detail, sizeof(detail), "措施 %s 的 start_at（%s）晚于当前时间。", id, sa);
                    CrFind(d, "CONS_DATE_FUTURE", "warning", "措施开始时间晚于当前时间",
                           detail, "核对强制措施起始时间录入。", case_id, NULL, NULL, NULL, NULL, id);
                }
                if (occ_ok && t < occ_t) {
                    snprintf(detail, sizeof(detail),
                             "措施 %s 的 start_at（%s）早于案件发生/立案时间（%s）。", id, sa, occurred);
                    CrFind(d, "CONS_DATE_BEFORE_INCIDENT", "warning", "措施开始时间早于立案时间",
                           detail, "核对强制措施适用时间与立案时间先后顺序。",
                           case_id, NULL, NULL, NULL, NULL, id);
                }
            }
        }
        /* 未被引用的数组变量，保持 cJSON 宏一致性 */
        (void)p; (void)u; (void)nm2; (void)nu;
    }

    /* 证据编号引用检查：描述/文本引用了不存在的证据编号 */
    if (ne > 0) {
        cJSON* e;
        cJSON* doc;
        cJSON* m;
        cJSON* u;
        CrScanRefs(d, evs, summary, case_id, NULL, NULL, NULL, "案件概要(summary)");
        cJSON_ArrayForEach(e, evs) {
            char id[64], desc[1024];
            CrIdStr(e, id, sizeof(id));
            CrStr(e, "description", desc, sizeof(desc));
            CrScanRefs(d, evs, desc, case_id, id, NULL, NULL, "证据描述(description)");
        }
        cJSON_ArrayForEach(doc, docs) {
            char id[64];
            CrDocText dct;
            CrIdStr(doc, id, sizeof(id));
            CrDocTextBuild(&dct, doc);
            if (dct.nonempty) CrScanRefs(d, evs, dct.buf, case_id, NULL, id, NULL, "文书正文(content)");
            CrDocTextFree(&dct);
        }
        cJSON_ArrayForEach(m, meetings) {
            char id[64], mmid[64], ov[2048];
            char idbuf[128];
            CrIdStr(m, id, sizeof(id));
            CrStr(m, "meeting_id", mmid, sizeof(mmid));
            if (!id[0]) snprintf(idbuf, sizeof(idbuf), "%s", mmid);
            else snprintf(idbuf, sizeof(idbuf), "%s", id);
            CrStr(m, "minutes_overview", ov, sizeof(ov));
            CrScanRefs(d, evs, ov, case_id, NULL, NULL, idbuf, "会议纪要概览(minutes_overview)");
        }
        cJSON_ArrayForEach(u, utts) {
            char mmid[64], text[2048];
            CrStr(u, "meeting_id", mmid, sizeof(mmid));
            CrStr(u, "text", text, sizeof(text));
            CrScanRefs(d, evs, text, case_id, NULL, NULL, mmid[0] ? mmid : NULL, "会议转写(utterances)");
        }
    }
}

/* ================================================================== */
/* 维度 6：事实要素维度（七何）                                        */
/* ================================================================== */

enum {
    FACT_WHEN = 0, FACT_WHERE, FACT_WHO, FACT_WHAT, FACT_HOW, FACT_WHY, FACT_OBJECT, FACT_TOTAL
};

static int CrHasDatePattern(const char* s) {
    size_t i, n;
    if (!s) return 0;
    n = strlen(s);
    for (i = 0; i + 3 < n; i++) {
        if (isdigit((unsigned char)s[i]) && isdigit((unsigned char)s[i + 1]) &&
            isdigit((unsigned char)s[i + 2]) && isdigit((unsigned char)s[i + 3])) {
            size_t j = i + 4;
            if (j < n && (s[j] == '-' || s[j] == '/' || s[j] == '.')) return 1;
            /* YYYY年 */
            if (j + 2 < n && (unsigned char)s[j] == 0xE5 && (unsigned char)s[j + 1] == 0xB9 &&
                (unsigned char)s[j + 2] == 0xB4) return 1;
        }
        if (isdigit((unsigned char)s[i])) {
            /* M月D日 */
            size_t j = i;
            while (j < n && isdigit((unsigned char)s[j])) j++;
            if (j + 2 < n && (unsigned char)s[j] == 0xE6 && (unsigned char)s[j + 1] == 0x9C &&
                (unsigned char)s[j + 2] == 0x88) return 1;
        }
    }
    return 0;
}

static void CrScanFactText(const char* text, int* mask, cJSON* persons) {
    static const char* k_when[] = {"凌晨", "上午", "下午", "中午", "晚上", "傍晚", "深夜", "凌晨",
                                   "当日", "当天", "昨日", "昨天", "次日", "案发当晚", "时许"};
    static const char* k_where[] = {"市", "县", "区", "镇", "乡", "村", "路", "街", "巷", "号",
                                    "楼", "室", "小区", "停车场", "酒店", "宾馆", "旅馆", "网吧",
                                    "现场", "场所", "学校", "医院", "公司", "工地", "仓库", "商店",
                                    "超市", "广场", "公园", "车站", "机场", "码头", "住所", "家中",
                                    "房内", "屋内", "店内"};
    static const char* k_who_role[] = {"嫌疑人", "犯罪嫌疑人", "被害人", "受害人", "证人", "被告人",
                                       "报案人", "行为人", "某人", "某某"};
    static const char* k_what[] = {"盗窃", "诈骗", "抢劫", "抢夺", "故意伤害", "伤害", "杀人", "杀害",
                                   "贩毒", "贩卖毒品", "吸毒", "强奸", "绑架", "敲诈", "勒索",
                                   "寻衅滋事", "聚众斗殴", "毁坏", "非法拘禁", "非法", "犯罪",
                                   "作案", "实施", "殴打", "威胁", "骗取", "窃取", "交易", "运输",
                                   "持有", "销赃", "掩饰", "隐瞒", "侵占", "职务侵占", "放火",
                                   "爆炸", "投毒", "猥亵", "侮辱", "诽谤", "妨害", "肇事", "醉驾",
                                   "危险驾驶", "砍伤", "刺伤"};
    static const char* k_how[] = {"通过", "利用", "采用", "方式", "手段", "持械", "持刀", "持枪",
                                  "撬", "翻窗", "潜入", "驾驶", "使用", "冒充", "虚构", "伪造",
                                  "变造", "微信", "支付宝", "网络", "电话", "短信", "捆绑", "胁迫",
                                  "秘密", "趁", "强行", "暴力", "欺骗", "诱骗", "配制"};
    static const char* k_why[] = {"因为", "由于", "为了", "目的", "动机", "报复", "图财", "牟利",
                                  "纠纷", "矛盾", "泄愤", "贪", "怀恨", "不满", "筹钱", "还债",
                                  "借钱", "因"};
    static const char* k_object[] = {"现金", "手机", "财物", "赃物", "刀", "枪", "棍", "工具",
                                     "毒品", "车辆", "汽车", "轿车", "电脑", "物品", "钥匙",
                                     "包", "证件", "银行卡", "香烟", "黄金", "首饰", "手表", "项链",
                                     "摩托", "电动车", "人民币", "元", "赃款", "作案工具", "财物"};
    if (!text || !text[0]) return;

    if (CrHasDatePattern(text) ||
        CrContainsAny(text, k_when, (int)(sizeof(k_when) / sizeof(k_when[0]))) ||
        (CrContains(text, "时") && CrContains(text, "分"))) {
        *mask |= (1 << FACT_WHEN);
    }
    if (CrContainsAny(text, k_where, (int)(sizeof(k_where) / sizeof(k_where[0])))) {
        *mask |= (1 << FACT_WHERE);
    }
    if (CrContainsAny(text, k_who_role, (int)(sizeof(k_who_role) / sizeof(k_who_role[0]))) ||
        CrTextHasAnyPersonName(text, persons)) {
        *mask |= (1 << FACT_WHO);
    }
    if (CrContainsAny(text, k_what, (int)(sizeof(k_what) / sizeof(k_what[0])))) {
        *mask |= (1 << FACT_WHAT);
    }
    if (CrContainsAny(text, k_how, (int)(sizeof(k_how) / sizeof(k_how[0])))) {
        *mask |= (1 << FACT_HOW);
    }
    if (CrContainsAny(text, k_why, (int)(sizeof(k_why) / sizeof(k_why[0])))) {
        *mask |= (1 << FACT_WHY);
    }
    if (CrContainsAny(text, k_object, (int)(sizeof(k_object) / sizeof(k_object[0])))) {
        *mask |= (1 << FACT_OBJECT);
    }
}

static void CrCheckFacts(CrCtx* ctx, cJSON* root, cJSON* cj, const char* case_id, int* covered_out) {
    CrDim* d = &ctx->dims[5];
    cJSON* docs = CrArr(root, "documents");
    cJSON* utts = CrArr(root, "utterances");
    cJSON* persons = CrArr(root, "persons");
    char summary[4096];
    int mask = 0;
    int text_count = 0;
    int k;
    static const char* names[FACT_TOTAL] = {"何时", "何地", "何人", "何事", "如何", "为何", "何物"};
    static const char* rules[FACT_TOTAL] = {
        "FACT_MISSING_WHEN", "FACT_MISSING_WHERE", "FACT_MISSING_WHO", "FACT_MISSING_WHAT",
        "FACT_MISSING_HOW", "FACT_MISSING_WHY", "FACT_MISSING_OBJECT"
    };
    static const char* hints[FACT_TOTAL] = {
        "补充案发时间（年月日、时段或“时许”等表述）。",
        "补充案发/行为地点（省市区、街道门牌或具体场所）。",
        "补充涉案人员姓名及其角色（嫌疑人、被害人、证人等）。",
        "补充行为性质或主要事实经过（如盗窃、诈骗、伤害等）。",
        "补充作案手段或方式（如利用、持械、撬锁、冒充等）。",
        "补充行为原因或动机（如图财、报复、纠纷等）。",
        "补充涉案物品、工具或赃款赃物（如现金、手机、刀具等）。"
    };

    CrStr(cj, "summary", summary, sizeof(summary));
    if (summary[0]) text_count++;
    CrScanFactText(summary, &mask, persons);

    {
        cJSON* doc;
        cJSON_ArrayForEach(doc, docs) {
            CrDocText dct;
            CrDocTextBuild(&dct, doc);
            if (dct.nonempty) {
                text_count++;
                CrScanFactText(dct.buf, &mask, persons);
            }
            CrDocTextFree(&dct);
        }
    }
    {
        cJSON* u;
        cJSON_ArrayForEach(u, utts) {
            char text[4096];
            CrStr(u, "text", text, sizeof(text));
            if (text[0]) {
                text_count++;
                CrScanFactText(text, &mask, persons);
            }
        }
    }

    if (text_count == 0) {
        d->no_data = 1;
        if (covered_out) *covered_out = 0;
        CrFind(d, "FACT_DATA_INSUFFICIENT", "warning", "数据不足：缺少可用于要素检测的文本",
               "案件概要 summary、文书 content 与转写 utterances 均为空，无法检测“七何”事实要素。",
               "请补充案件概要、主要文书正文或讯问/会议转写文本。",
               case_id, NULL, NULL, NULL, NULL, NULL);
        return;
    }

    {
        int covered = 0;
        for (k = 0; k < FACT_TOTAL; k++) if (mask & (1 << k)) covered++;
        if (covered_out) *covered_out = covered;
        for (k = 0; k < FACT_TOTAL; k++) {
            if (!(mask & (1 << k))) {
                char detail[300];
                snprintf(detail, sizeof(detail),
                         "已扫描案件概要、文书正文及转写文本 %d 段，未识别到“%s”要素的关键词/日期/地点/人员/手段等表述。",
                         text_count, names[k]);
                CrFind(d, rules[k], "warning", "事实要素缺失",
                       detail, hints[k], case_id, NULL, NULL, NULL, NULL, NULL);
            }
        }
    }
}

/* ================================================================== */
/* 页面级定位：为每条 finding 附加 locations                           */
/* ================================================================== */

/* 从 detail 中提取首个 “...” 引号内文本（UTF-8 弯引号 U+201C/U+201D） */
static int CrExtractQuoted(const char* detail, char* out, size_t cap) {
    const char* L = "\xE2\x80\x9C";
    const char* R = "\xE2\x80\x9D";
    const char* a;
    const char* b;
    size_t n;
    if (!detail || !out || cap == 0) return 0;
    out[0] = 0;
    a = strstr(detail, L);
    if (!a) return 0;
    a += 3;
    b = strstr(a, R);
    if (!b) return 0;
    n = (size_t)(b - a);
    if (n >= cap) n = cap - 1;
    memcpy(out, a, n);
    out[n] = 0;
    CrTrim(out);
    return out[0] != 0;
}

static void CrAddLocation(cJSON* f, const char* doc_id, int has_page, int page_no,
                          const char* snippet, const char* locator) {
    cJSON* locs = CrGet(f, "locations");
    cJSON* o;
    if (!locs || !cJSON_IsArray(locs)) {
        locs = cJSON_CreateArray();
        if (!locs) return;
        cJSON_AddItemToObject(f, "locations", locs);
    }
    o = cJSON_CreateObject();
    if (!o) return;
    if (doc_id && *doc_id) cJSON_AddStringToObject(o, "document_id", doc_id);
    else cJSON_AddNullToObject(o, "document_id");
    if (has_page) cJSON_AddNumberToObject(o, "page_no", page_no);
    else cJSON_AddNullToObject(o, "page_no");
    cJSON_AddStringToObject(o, "snippet", snippet ? snippet : "");
    cJSON_AddStringToObject(o, "locator", locator ? locator : (has_page ? "page" : "document"));
    cJSON_AddItemToArray(locs, o);
}

static cJSON* CrFindDocById(cJSON* docs, const char* id) {
    cJSON* doc;
    if (!docs || !id || !*id) return NULL;
    cJSON_ArrayForEach(doc, docs) {
        char did[128];
        CrIdStr(doc, did, sizeof(did));
        if (did[0] && strcmp(did, id) == 0) return doc;
    }
    return NULL;
}

static int CrIsDocLevelRule(const char* r) {
    return strcmp(r, "DOC_CONTENT_EMPTY") == 0 || strcmp(r, "DOC_TITLE_TYPE_MISMATCH") == 0 ||
           strcmp(r, "DOC_UNSIGNED_DELIVERED") == 0 || strcmp(r, "PROC_DOC_STATUS_INVALID") == 0 ||
           strcmp(r, "PROC_DOC_STATUS_CONFLICT") == 0;
}

static int CrIsMissingRule(const char* r) {
    return strcmp(r, "DOC_REQUIRED_MISSING") == 0 || strcmp(r, "PROC_MOVED_NO_OPINION") == 0 ||
           strcmp(r, "PROC_NOPROSEC_NO_BASIS") == 0;
}

static void CrAttachLocations(CrCtx* ctx, cJSON* root) {
    cJSON* docs = CrArr(root, "documents");
    int di;
    for (di = 0; di < ctx->ndims; di++) {
        CrDim* d = &ctx->dims[di];
        cJSON* f;
        if (!d->findings) continue;
        cJSON_ArrayForEach(f, d->findings) {
            const char* rule = "";
            const char* detail = "";
            cJSON* rv = CrGet(f, "rule_id");
            cJSON* dv = CrGet(f, "detail");
            cJSON* docids;
            cJSON* locs = cJSON_CreateArray();
            char needle[512];
            int found_any = 0;
            if (rv && cJSON_IsString(rv) && rv->valuestring) rule = rv->valuestring;
            if (dv && cJSON_IsString(dv) && dv->valuestring) detail = dv->valuestring;
            if (locs) cJSON_AddItemToObject(f, "locations", locs);
            needle[0] = 0;
            if (strcmp(rule, "CONS_ROLE_NO_WITNESS") == 0) snprintf(needle, sizeof(needle), "%s", "证人");
            else if (strcmp(rule, "CONS_ROLE_NO_VICTIM") == 0) snprintf(needle, sizeof(needle), "%s", "被害人");
            else if (strcmp(rule, "CONS_EVID_CODE_REF_UNKNOWN") == 0 ||
                     strcmp(rule, "CONS_ACTION_INCONSISTENT") == 0) {
                CrExtractQuoted(detail, needle, sizeof(needle));
            }
            docids = CrGet(f, "document_ids");
            if (docids && cJSON_IsArray(docids) && cJSON_GetArraySize(docids) > 0) {
                cJSON* idv;
                cJSON_ArrayForEach(idv, docids) {
                    cJSON* doc;
                    int located = 0;
                    if (!cJSON_IsString(idv) || !idv->valuestring) continue;
                    doc = CrFindDocById(docs, idv->valuestring);
                    if (doc && needle[0] && !CrIsDocLevelRule(rule)) {
                        CrDocText dt;
                        char snip[256];
                        int pno;
                        CrDocTextBuild(&dt, doc);
                        pno = CrDocLocate(&dt, needle, snip, sizeof(snip));
                        if (pno > 0) {
                            CrAddLocation(f, idv->valuestring, 1, pno, snip, "page");
                            located = 1;
                        }
                        CrDocTextFree(&dt);
                    }
                    if (!located) {
                        CrAddLocation(f, idv->valuestring, 0, 0, "", "document");
                    }
                    found_any = 1;
                }
            } else if (needle[0]) {
                /* 无 document_ids 但带关键词（如 CONS_ROLE_NO_WITNESS / CONS_ACTION_INCONSISTENT）：
                 * 扫描所有文书定位命中页 */
                cJSON* doc;
                cJSON_ArrayForEach(doc, docs) {
                    CrDocText dt;
                    char snip[256];
                    char did[128];
                    int pno;
                    CrIdStr(doc, did, sizeof(did));
                    CrDocTextBuild(&dt, doc);
                    pno = CrDocLocate(&dt, needle, snip, sizeof(snip));
                    if (pno > 0) {
                        CrAddLocation(f, did, 1, pno, snip, "page");
                        found_any = 1;
                    }
                    CrDocTextFree(&dt);
                }
            }
            if (!found_any && CrIsMissingRule(rule)) {
                CrAddLocation(f, NULL, 0, 0, "", "document");
            }
        }
    }
}

/* ================================================================== */
/* 对外 API                                                            */
/* ================================================================== */

static char* CrSetErr(char** err_out, const char* msg) {
    if (err_out) *err_out = CrDup(msg);
    return NULL;
}

char* CaseReviewDimsJson(void) {
    static const struct { const char* key; const char* name; const char* desc; } dims[6] = {
        {"procedure", "程序维度", "案件基础信息、状态与要素匹配、文书状态合法性、强制措施与期限/依据对应"},
        {"evidence", "证据维度", "证据哈希、描述来源、封存移送、编号唯一性、保管链、证据与案件状态匹配"},
        {"deadline", "期限维度", "期限超期、临近超期、完成依据、法律依据、重复节点"},
        {"document", "文书维度", "必需文书齐备性、正文内容、标题类型一致性、签章送达流转"},
        {"consistency", "一致性维度", "人员角色覆盖、会议待办责任人/期限、纪要一致性、日期逻辑、证据编号引用"},
        {"facts", "事实要素维度", "基于案件概要与文书/转写文本扫描“何时/何地/何人/何事/如何/为何/何物”七何要素覆盖度"}
    };
    cJSON* arr = cJSON_CreateArray();
    char* out;
    int i;
    if (!arr) return NULL;
    for (i = 0; i < 6; i++) {
        cJSON* o = cJSON_CreateObject();
        if (!o) { cJSON_Delete(arr); return NULL; }
        cJSON_AddStringToObject(o, "key", dims[i].key);
        cJSON_AddStringToObject(o, "name", dims[i].name);
        cJSON_AddStringToObject(o, "description", dims[i].desc);
        cJSON_AddItemToArray(arr, o);
    }
    out = cJSON_PrintUnformatted(arr);
    cJSON_Delete(arr);
    return out;
}

void CaseReviewFree(void* p) {
    free(p);
}

int CaseReviewRun(const char* input_json, char** result_json_out, char** err_out) {
    cJSON* root = NULL;
    cJSON* case_obj = NULL;
    char case_id[128] = "";
    char case_status[128] = "";
    cJSON* result = NULL;
    cJSON* dims_arr = NULL;
    cJSON* stats = NULL;
    CrCtx ctx;
    int i;
    int total_score = 0;
    int total_crit = 0, total_warn = 0, total_info = 0, total_findings = 0;
    int fact_covered = 0;
    char* printed;
    char summary_txt[512];

    if (result_json_out) *result_json_out = NULL;
    if (err_out) *err_out = NULL;

    if (!input_json || !*input_json) {
        CrSetErr(err_out, "输入为空：input_json 不能为空字符串或 NULL");
        return -1;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        CrSetErr(err_out, "输入不是合法 JSON：解析失败，请检查语法与引号/逗号/括号匹配");
        return -1;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        CrSetErr(err_out, "输入顶层必须为 JSON 对象（包含 case/evidences/documents 等字段）");
        return -1;
    }

    case_obj = CrGet(root, "case");
    if (case_obj && !cJSON_IsObject(case_obj)) case_obj = NULL;
    if (case_obj) {
        CrIdStr(case_obj, case_id, sizeof(case_id));
        CrStr(case_obj, "status", case_status, sizeof(case_status));
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.now = time(NULL);
    CrDimInit(&ctx, 0, "procedure", "程序维度", "案件基础信息、状态与要素匹配、文书状态合法性、强制措施与期限/依据对应");
    CrDimInit(&ctx, 1, "evidence", "证据维度", "证据哈希、描述来源、封存移送、编号唯一性、保管链、证据与案件状态匹配");
    CrDimInit(&ctx, 2, "deadline", "期限维度", "期限超期、临近超期、完成依据、法律依据、重复节点");
    CrDimInit(&ctx, 3, "document", "文书维度", "必需文书齐备性、正文内容、标题类型一致性、签章送达流转");
    CrDimInit(&ctx, 4, "consistency", "一致性维度", "人员角色覆盖、会议待办责任人/期限、纪要一致性、日期逻辑、证据编号引用");
    CrDimInit(&ctx, 5, "facts", "事实要素维度", "基于案件概要与文书/转写文本扫描七何要素覆盖度");

    CrCheckProcedure(&ctx, root, case_obj, case_id);
    CrCheckEvidence(&ctx, root, case_obj, case_id);
    CrCheckDeadlines(&ctx, root, case_id);
    CrCheckDocuments(&ctx, root, case_obj, case_id);
    CrCheckConsistency(&ctx, root, case_obj, case_id);
    CrCheckFacts(&ctx, root, case_obj, case_id, &fact_covered);

    /* 页面级定位：为每条 finding 附加 locations */
    CrAttachLocations(&ctx, root);

    result = cJSON_CreateObject();
    dims_arr = cJSON_CreateArray();
    if (!result || !dims_arr) {
        if (result) cJSON_Delete(result);
        if (dims_arr) cJSON_Delete(dims_arr);
        for (i = 0; i < 6; i++) if (ctx.dims[i].findings) cJSON_Delete(ctx.dims[i].findings);
        cJSON_Delete(root);
        CrSetErr(err_out, "内存分配失败");
        return -1;
    }
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddStringToObject(result, "case_id", case_id);
    cJSON_AddItemToObject(result, "dimensions", dims_arr);

    for (i = 0; i < ctx.ndims; i++) {
        CrDim* d = &ctx.dims[i];
        cJSON* dobj = cJSON_CreateObject();
        int score = CrDimScore(d);
        cJSON_AddStringToObject(dobj, "key", d->key);
        cJSON_AddStringToObject(dobj, "name", d->name);
        cJSON_AddNumberToObject(dobj, "score", score);
        cJSON_AddItemToObject(dobj, "findings", d->findings);
        d->findings = NULL; /* 所有权转移给结果树 */
        cJSON_AddItemToArray(dims_arr, dobj);
        total_score += score;
        total_crit += d->crit;
        total_warn += d->warn;
        total_info += d->info;
        total_findings += d->crit + d->warn + d->info;
    }
    total_score = (total_score + ctx.ndims / 2) / (ctx.ndims ? ctx.ndims : 1);
    if (total_score < 0) total_score = 0;
    if (total_score > 100) total_score = 100;

    cJSON_AddNumberToObject(result, "score", total_score);

    if (total_findings == 0) {
        snprintf(summary_txt, sizeof(summary_txt),
                 "六维审查完成：综合评分 %d 分，未发现异常规则命中。", total_score);
    } else {
        snprintf(summary_txt, sizeof(summary_txt),
                 "六维审查完成：综合评分 %d 分，共发现问题 %d 项（critical %d、warning %d、info %d）。",
                 total_score, total_findings, total_crit, total_warn, total_info);
    }
    cJSON_AddStringToObject(result, "summary", summary_txt);

    stats = cJSON_CreateObject();
    if (stats) {
        cJSON_AddNumberToObject(stats, "total_findings", total_findings);
        cJSON_AddNumberToObject(stats, "critical", total_crit);
        cJSON_AddNumberToObject(stats, "warning", total_warn);
        cJSON_AddNumberToObject(stats, "info", total_info);
        cJSON_AddBoolToObject(stats, "case_present", case_obj != NULL ? 1 : 0);
        cJSON_AddNumberToObject(stats, "evidences", CrArrSize(CrArr(root, "evidences")));
        cJSON_AddNumberToObject(stats, "documents", CrArrSize(CrArr(root, "documents")));
        cJSON_AddNumberToObject(stats, "deadlines", CrArrSize(CrArr(root, "deadlines")));
        cJSON_AddNumberToObject(stats, "measures", CrArrSize(CrArr(root, "measures")));
        cJSON_AddNumberToObject(stats, "persons", CrArrSize(CrArr(root, "persons")));
        cJSON_AddNumberToObject(stats, "meetings", CrArrSize(CrArr(root, "meetings")));
        cJSON_AddNumberToObject(stats, "utterances", CrArrSize(CrArr(root, "utterances")));
        cJSON_AddNumberToObject(stats, "fact_elements_covered", fact_covered);
        cJSON_AddNumberToObject(stats, "fact_elements_total", FACT_TOTAL);
        cJSON_AddItemToObject(result, "stats", stats);
    }

    printed = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    cJSON_Delete(root);
    if (!printed) {
        CrSetErr(err_out, "结果序列化失败");
        return -1;
    }
    if (!result_json_out) {
        free(printed);
        CrSetErr(err_out, "result_json_out 为 NULL，无法返回结果");
        return -1;
    }
    *result_json_out = printed;
    return 0;
}
