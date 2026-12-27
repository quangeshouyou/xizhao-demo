/* 犀照·鸿蒙取证插件原生实现：UFDR（zip + report.xml）解析 */
#include "xz_fx_common.h"
#include "xz_fx_xml.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ---------------- 有序字符串 KV ---------------- */
typedef struct {
    char* key;
    char* val;
} FxKv;

typedef struct {
    FxKv* items;
    int n, cap;
} FxKvList;

static void kv_free(FxKvList* l) {
    for (int i = 0; i < l->n; i++) { free(l->items[i].key); free(l->items[i].val); }
    free(l->items);
    l->items = NULL;
    l->n = l->cap = 0;
}

static int kv_find(const FxKvList* l, const char* key) {
    for (int i = 0; i < l->n; i++)
        if (strcmp(l->items[i].key, key) == 0) return i;
    return -1;
}

static const char* kv_get(const FxKvList* l, const char* key) {
    int i = kv_find(l, key);
    return i >= 0 ? l->items[i].val : NULL;
}

static void kv_set_take(FxKvList* l, char* key, char* val) {
    if (!key) { free(val); return; }
    if (!val) val = XzFxStrDup("");
    int i = kv_find(l, key);
    if (i >= 0) {
        free(key);
        free(l->items[i].val);
        l->items[i].val = val;
        return;
    }
    if (l->n >= l->cap) {
        int ncap = l->cap ? l->cap * 2 : 8;
        FxKv* ni = (FxKv*)realloc(l->items, (size_t)ncap * sizeof(FxKv));
        if (!ni) { free(key); free(val); return; }
        l->items = ni;
        l->cap = ncap;
    }
    l->items[l->n].key = key;
    l->items[l->n].val = val;
    l->n++;
}

static void kv_set(FxKvList* l, const char* key, const char* val) {
    kv_set_take(l, XzFxStrDup(key), XzFxStrDup(val ? val : ""));
}

static char* dup_prefix_cp(const char* s, size_t maxcp) {
    if (!s) return XzFxStrDup("");
    if (XzFxUtf8Count(s) > maxcp) {
        size_t pb = XzFxUtf8PrefixBytes(s, maxcp);
        char* r = (char*)malloc(pb + 1);
        if (!r) return XzFxStrDup("");
        memcpy(r, s, pb);
        r[pb] = 0;
        return r;
    }
    return XzFxStrDup(s);
}

/* ---------------- 分类 ---------------- */
typedef struct { const char* key; const char* cat; } CatMap;

static const CatMap UFDR_DIRECT[] = {
    {"device","device"},{"deviceinfo","device"},{"device_info","device"},{"phone","device"},{"handset","device"},
    {"account","account"},{"user","account"},{"profile","account"},{"identity","account"},
    {"message","message"},{"msg","message"},{"sms","message"},{"mms","message"},{"chat","message"},{"email","message"},{"im","message"},
    {"call","call"},{"callevent","call"},{"calllog","call"},{"call_log","call"},
    {"contact","contact"},{"person","contact"},{"addressbook","contact"},
    {"file","file"},{"attachment","file"},{"media","file"},{"document","file"},
    {"location","location"},{"gps","location"},{"position","location"},{"geo","location"},
    {"event","event"},{"timeline","event"},{"log","event"},
    {NULL,NULL}
};

static const char* UFDR_IGNORE[] = {
    "report","reports","extraction","extractionreport","case","cases",
    "evidence","evidenceitems","items","records","data","dataset",
    "header","metadata","summary","meta","info","config","configuration", NULL
};

static int in_list(const char* s, const char* const* list) {
    for (int i = 0; list[i]; i++) if (strcmp(s, list[i]) == 0) return 1;
    return 0;
}

static const char* ufdr_classify(const char* tag) {
    char* lt = XzFxLocalTagDup(tag);
    char* st = XzFxStripDup(lt);
    free(lt);
    if (!st) return NULL;
    XzFxAsciiLowerInplace(st);
    const char* res = NULL;
    if (!st[0]) { free(st); return NULL; }
    for (int i = 0; UFDR_DIRECT[i].key; i++) {
        if (strcmp(st, UFDR_DIRECT[i].key) == 0) { res = UFDR_DIRECT[i].cat; break; }
    }
    if (!res && in_list(st, UFDR_IGNORE)) { free(st); return NULL; }
    if (!res) {
        size_t sl = strlen(st);
        if (sl > 3 && st[sl - 1] == 's') { free(st); return NULL; }
        static const char* fuzzy[][4] = {
            {"device","device","handset",NULL},
            {"account","account",NULL,NULL},
            {"message","message","sms","mms"},
            {"call","call",NULL,NULL},
            {"contact","contact",NULL,NULL},
            {"file","file","attachment",NULL},
            {"location","location","gps",NULL},
            {"event","event",NULL,NULL},
        };
        /* message 需要 chat 关键词，单独处理 */
        for (int i = 0; i < 8 && !res; i++) {
            for (int k = 1; k < 4 && fuzzy[i][k]; k++) {
                if (strstr(st, fuzzy[i][k])) { res = fuzzy[i][0]; break; }
            }
            if (!res && i == 2 && strstr(st, "chat")) res = "message";
        }
    }
    free(st);
    return res;
}

/* ---------------- 时间 ---------------- */
static int is_digits_len(const char* s, size_t n) {
    if (strlen(s) != n) return 0;
    for (size_t i = 0; i < n; i++) if (s[i] < '0' || s[i] > '9') return 0;
    return 1;
}

static char* ufdr_norm_time(const char* val) {
    if (!val || !val[0]) return XzFxStrDup("");
    char* v = XzFxStripDup(val);
    if (!v) return XzFxStrDup("");
    size_t vl = strlen(v);
    if (is_digits_len(v, 10)) {
        long long sec = atoll(v);
        char out[40] = { 0 };
        XzFxFmtIsoFromUs(sec * 1000000LL, 0, 0, out, sizeof(out));
        free(v);
        return XzFxStrDup(out);
    }
    if (is_digits_len(v, 13)) {
        long long ms = atoll(v);
        long long sec = ms / 1000;
        char out[40] = { 0 };
        XzFxFmtIsoFromUs(sec * 1000000LL, 0, 0, out, sizeof(out));
        free(v);
        return XzFxStrDup(out);
    }
    if (vl >= 10 && v[4] == '-' && v[7] == '-' &&
        v[0] >= '0' && v[0] <= '9' && v[1] >= '0' && v[1] <= '9' &&
        v[2] >= '0' && v[2] <= '9' && v[3] >= '0' && v[3] <= '9' &&
        v[5] >= '0' && v[5] <= '9' && v[6] >= '0' && v[6] <= '9' &&
        v[8] >= '0' && v[8] <= '9' && v[9] >= '0' && v[9] <= '9') {
        int keep = 0;
        if (vl > 0 && v[vl - 1] == 'Z') keep = 1;
        if (!keep) {
            for (size_t i = 10; i < vl; i++)
                if (v[i] == '+') { keep = 1; break; }
        }
        if (keep) return v;
        for (char* p = v; *p; p++) if (*p == ' ') *p = 'T';
        return v;
    }
    free(v);
    return XzFxStrDup("");
}

static void ufdr_pick_time(const FxKvList* attrs, char** t_raw, char** t_iso) {
    *t_raw = *t_iso = NULL;
    for (int i = 0; i < attrs->n; i++) {
        const char* k = attrs->items[i].key;
        const char* v = attrs->items[i].val;
        char* kl = XzFxAsciiLowerDup(k, strlen(k));
        if (!kl) kl = XzFxStrDup("");
        int match = (strstr(kl, "time") != NULL) || (strstr(kl, "date") != NULL) ||
                    strcmp(kl, "when") == 0 || strcmp(kl, "timestamp") == 0 ||
                    strcmp(kl, "sent_at") == 0 || strcmp(kl, "created_at") == 0;
        free(kl);
        if (match && v && v[0]) {
            *t_raw = XzFxStrDup(v);
            *t_iso = ufdr_norm_time(v);
            return;
        }
    }
    *t_raw = XzFxStrDup("");
    *t_iso = XzFxStrDup("");
}

/* ---------------- collect_attrs ---------------- */
static int str_isupper_py(const char* s) {
    int cased = 0, lower = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if (*p >= 'A' && *p <= 'Z') cased = 1;
        else if (*p >= 'a' && *p <= 'z') { cased = 1; lower = 1; }
    }
    return cased && !lower;
}

static void ufdr_collect_attrs(const XzXmlElem* elem, FxKvList* attrs) {
    memset(attrs, 0, sizeof(*attrs));
    for (XzXmlAttr* a = elem->attrs; a; a = a->next) {
        char* lt = XzFxLocalTagDup(a->name);
        char* key = XzFxStripDup(lt);
        free(lt);
        if (!key) continue;
        if (!key[0]) { free(key); continue; }
        if (str_isupper_py(key)) XzFxAsciiLowerInplace(key);
        kv_set_take(attrs, key, XzFxStrDup(a->value ? a->value : ""));
    }
    for (int ci = 0; ci < elem->nchild; ci++) {
        XzXmlElem* ch = elem->children[ci];
        char* lt = XzFxLocalTagDup(ch->tag);
        char* st = XzFxStripDup(lt);
        free(lt);
        if (!st) continue;
        XzFxAsciiLowerInplace(st);
        if (!st[0]) { free(st); continue; }
        if (ch->nchild == 0) {
            char* val = XzFxStripDup(ch->text ? ch->text : "");
            if (val && val[0]) {
                const char* prev = kv_get(attrs, st);
                if (prev) {
                    if (XzFxUtf8Count(prev) < 2000) {
                        char* vp = dup_prefix_cp(val, 500);
                        size_t pl = strlen(prev), vl = strlen(vp ? vp : "");
                        char* nv = (char*)malloc(pl + 3 + vl + 1);
                        if (nv) {
                            memcpy(nv, prev, pl);
                            memcpy(nv + pl, " | ", 3);
                            if (vp) memcpy(nv + pl + 3, vp, vl);
                            nv[pl + 3 + vl] = 0;
                            kv_set_take(attrs, XzFxStrDup(st), nv);
                        }
                        free(vp);
                    }
                } else {
                    kv_set_take(attrs, XzFxStrDup(st), dup_prefix_cp(val, 2000));
                }
            }
            free(val);
        } else {
            char* txt = XzFxStripDup(ch->text ? ch->text : "");
            if (txt && txt[0] && !kv_get(attrs, st)) {
                kv_set_take(attrs, XzFxStrDup(st), dup_prefix_cp(txt, 500));
            }
            free(txt);
        }
        free(st);
    }
}

static cJSON* kv_to_json(const FxKvList* l) {
    cJSON* o = cJSON_CreateObject();
    for (int i = 0; i < l->n; i++)
        cJSON_AddStringToObject(o, l->items[i].key, l->items[i].val);
    return o;
}

/* 上下文辅助 */
typedef struct {
    XzFxCtx* ctx;
    /* 分类计数（有序） */
    char** cat_names;
    int* cat_counts;
    int ncat, catcap;
    int unknown_count;
    /* 账号索引 */
    FxKvList account_index;
    /* 待建链接 */
    char** pl_from;
    char** pl_key;
    int npl, plcap;
} UfdrState;

static int ufdr_cat_inc(UfdrState* st, const char* cat) {
    for (int i = 0; i < st->ncat; i++) {
        if (strcmp(st->cat_names[i], cat) == 0) return ++st->cat_counts[i];
    }
    if (st->ncat >= st->catcap) {
        int ncap = st->catcap ? st->catcap * 2 : 8;
        char** nn = (char**)realloc(st->cat_names, (size_t)ncap * sizeof(char*));
        if (!nn) return 0;
        st->cat_names = nn;
        int* nc = (int*)realloc(st->cat_counts, (size_t)ncap * sizeof(int));
        if (!nc) return 0;
        st->cat_counts = nc;
        st->catcap = ncap;
    }
    st->cat_names[st->ncat] = XzFxStrDup(cat);
    st->cat_counts[st->ncat] = 1;
    st->ncat++;
    return 1;
}

static void ufdr_pl_add(UfdrState* st, const char* from, const char* key) {
    if (st->npl >= st->plcap) {
        int ncap = st->plcap ? st->plcap * 2 : 16;
        char** nf = (char**)realloc(st->pl_from, (size_t)ncap * sizeof(char*));
        if (!nf) return;
        st->pl_from = nf;
        char** nk = (char**)realloc(st->pl_key, (size_t)ncap * sizeof(char*));
        if (!nk) return;
        st->pl_key = nk;
        st->plcap = ncap;
    }
    char* f = XzFxStrDup(from);
    char* k = XzFxStrDup(key);
    if (!f || !k) { free(f); free(k); return; }
    st->pl_from[st->npl] = f;
    st->pl_key[st->npl] = k;
    st->npl++;
}

static char* ufdr_make_eid(const char* cat, const char* raw_id, int idx) {
    XzFxBuf b;
    XzFxBufInit(&b);
    XzFxBufAppendStr(&b, "ufdr-");
    XzFxBufAppendStr(&b, cat);
    XzFxBufAppendc(&b, '-');
    if (raw_id && raw_id[0]) {
        /* re.sub(r"[^A-Za-z0-9._\-]", "_", raw_id)[:80]（按码点替换） */
        size_t n = strlen(raw_id);
        size_t i = 0;
        int cnt = 0;
        while (i < n && cnt < 80) {
            unsigned char c = (unsigned char)raw_id[i];
            if (c < 0x80) {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')
                    XzFxBufAppendc(&b, (char)c);
                else XzFxBufAppendc(&b, '_');
                i++;
            } else {
                XzFxBufAppendc(&b, '_');
                i++;
                while (i < n && (((unsigned char)raw_id[i] & 0xC0) == 0x80)) i++;
            }
            cnt++;
        }
    } else {
        char nb[32];
        snprintf(nb, sizeof(nb), "%d", idx);
        XzFxBufAppendStr(&b, nb);
    }
    return XzFxBufTake(&b);
}

static void ufdr_process_record(UfdrState* st, const XzXmlElem* elem, const char* cat) {
    FxKvList attrs;
    ufdr_collect_attrs(elem, &attrs);
    const char* raw_id = NULL;
    static const char* idkeys[] = { "id", "uid", "guid", "recordid", "record_id", NULL };
    for (int i = 0; idkeys[i]; i++) {
        const char* v = kv_get(&attrs, idkeys[i]);
        if (v && v[0]) { raw_id = v; break; }
    }
    int idx = ufdr_cat_inc(st, cat);
    char* eid = ufdr_make_eid(cat, raw_id, idx);
    char* t_raw = NULL, *t_iso = NULL;
    ufdr_pick_time(&attrs, &t_raw, &t_iso);
    char* elem_lt = XzFxLocalTagDup(elem->tag);
    XzFxBuf loc;
    XzFxBufInit(&loc);
    XzFxBufAppendStr(&loc, "report.xml:");
    XzFxBufAppendStr(&loc, elem_lt);
    XzFxBufAppendc(&loc, '#');
    char nb[32];
    snprintf(nb, sizeof(nb), "%d", idx);
    XzFxBufAppendStr(&loc, nb);
    char* locs = XzFxBufTake(&loc);
    cJSON* attrs_json = kv_to_json(&attrs);
    char final_id[512] = { 0 };
    int emitted = XzFxEntity(st->ctx, cat, eid ? eid : "", attrs_json,
                             locs ? locs : "", "zip+report.xml+ElementTree",
                             0.85, "parsed", t_iso ? t_iso : "", t_raw ? t_raw : "",
                             final_id, sizeof(final_id));
    free(locs);
    free(elem_lt);
    if (emitted && strcmp(cat, "account") == 0) {
        static const char* keys[] = { "username","email","identifier","account","user","address","phone","number", NULL };
        for (int i = 0; keys[i]; i++) {
            const char* v = kv_get(&attrs, keys[i]);
            if (v && v[0]) {
                char* sv = XzFxStripDup(v);
                if (sv) {
                    XzFxAsciiLowerInplace(sv);
                    kv_set_take(&st->account_index, sv, XzFxStrDup(final_id));
                }
            }
        }
    }
    if (emitted && (strcmp(cat, "message") == 0 || strcmp(cat, "call") == 0 ||
                    strcmp(cat, "contact") == 0 || strcmp(cat, "event") == 0)) {
        static const char* keys[] = { "from","to","sender","receiver","address","number","username","email","account", NULL };
        for (int i = 0; keys[i]; i++) {
            const char* v = kv_get(&attrs, keys[i]);
            if (v && v[0]) {
                char* sv = XzFxStripDup(v);
                if (sv) {
                    XzFxAsciiLowerInplace(sv);
                    ufdr_pl_add(st, final_id, sv);
                    free(sv);
                }
            }
        }
    }
    free(t_raw); free(t_iso); free(eid);
    kv_free(&attrs);
}

static void ufdr_walk(UfdrState* st, const XzXmlElem* elem) {
    char* tag = XzFxLocalTagDup(elem->tag);
    if (!tag) return;
    if (!tag[0]) { free(tag); return; }
    const char* cat = ufdr_classify(tag);
    if (cat) {
        ufdr_process_record(st, elem, cat);
        free(tag);
        return;
    }
    if (elem->nchild == 0) {
        char* tl = XzFxAsciiLowerDup(tag, strlen(tag));
        int ignored = tl && in_list(tl, UFDR_IGNORE);
        free(tl);
        if (!ignored) {
            if (st->unknown_count < 200) {
                st->unknown_count++;
                FxKvList attrs;
                memset(&attrs, 0, sizeof(attrs));
                for (XzXmlAttr* a = elem->attrs; a; a = a->next) {
                    char* lt = XzFxLocalTagDup(a->name);
                    kv_set_take(&attrs, lt, XzFxStrDup(a->value ? a->value : ""));
                }
                char* txt = XzFxStripDup(elem->text ? elem->text : "");
                if (txt && txt[0]) kv_set_take(&attrs, XzFxStrDup("text"), dup_prefix_cp(txt, 1000));
                free(txt);
                if (attrs.n > 0) {
                    cJSON* ao = cJSON_CreateObject();
                    cJSON* attrs_j = kv_to_json(&attrs);
                    cJSON_AddStringToObject(ao, "tag", tag);
                    cJSON_AddItemToObject(ao, "attributes_or_text", attrs_j);
                    char idbuf[64], loc[64];
                    snprintf(idbuf, sizeof(idbuf), "ufdr-unknown-%d", st->unknown_count);
                    snprintf(loc, sizeof(loc), "report.xml:unknown:%d", st->unknown_count);
                    XzFxEntity(st->ctx, "artifact", idbuf, ao, loc, "xml-leaf-fuzzy-unknown",
                               0.3, "heuristic", "", "", NULL, 0);
                }
                kv_free(&attrs);
            } else {
                st->ctx->partial = 1;
                st->ctx->truncated = 1;
            }
        }
    }
    for (int i = 0; i < elem->nchild; i++) ufdr_walk(st, elem->children[i]);
    free(tag);
}

int XzFxRunUfdr(XzFxCtx* c, const char* input_path) {
    XzFxZip z;
    memset(&z, 0, sizeof(z));
    char err[512] = { 0 };
    if (!XzFxZipOpenFile(input_path, &z, err, sizeof(err))) {
        char msg[700];
        snprintf(msg, sizeof(msg), "UFDR 不是有效 zip: %s", err[0] ? err : "File is not a zip file");
        XzFxFail(c, "E_BAD_INPUT", msg);
        return 2;
    }
    char lcode[64], lmsg[512];
    if (XzFxZipCheckLimits(&z, lcode, sizeof(lcode), lmsg, sizeof(lmsg))) {
        XzFxFail(c, lcode, lmsg);
        XzFxZipClose(&z);
        return 2;
    }
    int xml_idx = -1;
    for (int i = 0; i < z.count; i++) {
        char* low = XzFxAsciiLowerDup(z.entries[i].name, strlen(z.entries[i].name));
        if (low && strcmp(low, "report.xml") == 0) { xml_idx = i; free(low); break; }
        free(low);
    }
    if (xml_idx < 0) {
        for (int i = 0; i < z.count; i++) {
            char* low = XzFxAsciiLowerDup(z.entries[i].name, strlen(z.entries[i].name));
            size_t ll = low ? strlen(low) : 0;
            int hit = ll >= 10 && strcmp(low + ll - 10, "report.xml") == 0;
            free(low);
            if (hit) { xml_idx = i; break; }
        }
    }
    if (xml_idx < 0) {
        XzFxFail(c, "E_BAD_INPUT", "UFDR 内缺少 report.xml");
        XzFxZipClose(&z);
        return 2;
    }
    unsigned char* blob = NULL;
    size_t blen = 0;
    char rerr[256] = { 0 };
    int rr = XzFxZipReadEntry(&z, xml_idx, &blob, &blen, 64ULL * 1024 * 1024, rerr, sizeof(rerr));
    if (rr == -2) {
        size_t pb = XzFxUtf8PrefixBytes(z.entries[xml_idx].name, 120);
        char nm[160];
        if (pb >= sizeof(nm)) pb = sizeof(nm) - 1;
        memcpy(nm, z.entries[xml_idx].name, pb);
        nm[pb] = 0;
        char msg[256];
        snprintf(msg, sizeof(msg), "ZIP 成员 %s 超过上限", nm);
        XzFxFail(c, "E_LIMIT", msg);
        XzFxZipClose(&z);
        return 2;
    }
    if (rr != 0) {
        char msg[400];
        snprintf(msg, sizeof(msg), "读取 report.xml 失败: %s", rerr[0] ? rerr : "bad member");
        XzFxFail(c, "E_BAD_INPUT", msg);
        XzFxZipClose(&z);
        return 2;
    }
    if (blen > 128ULL * 1024 * 1024) {
        XzFxFail(c, "E_BAD_INPUT", "report.xml 超过 128MB 上限");
        free(blob);
        XzFxZipClose(&z);
        return 2;
    }
    char xerr[256] = { 0 };
    XzXmlElem* root = XzFxXmlParse(blob, blen, xerr, sizeof(xerr));
    if (!root) {
        char msg[400];
        snprintf(msg, sizeof(msg), "report.xml 不是有效 XML: %s", xerr[0] ? xerr : "parse error");
        XzFxFail(c, "E_BAD_INPUT", msg);
        free(blob);
        XzFxZipClose(&z);
        return 2;
    }
    cJSON* mextra = cJSON_CreateObject();
    cJSON_AddStringToObject(mextra, "report_xml", z.entries[xml_idx].name);
    cJSON_AddNumberToObject(mextra, "entries", z.count);
    XzFxMeta(c, "ufdr", mextra);

    UfdrState st;
    memset(&st, 0, sizeof(st));
    st.ctx = c;
    ufdr_walk(&st, root);
    if (st.unknown_count >= 200) {
        c->partial = 1;
        c->truncated = 1;
        XzFxNote(c, "未知节点超过 200 条已截断");
    }
    for (int i = 0; i < st.npl; i++) {
        const char* aid = kv_get(&st.account_index, st.pl_key[i]);
        if (aid && aid[0] && strcmp(aid, st.pl_from[i]) != 0)
            XzFxLink(c, st.pl_from[i], aid, "references_account", 0.6, "heuristic");
    }
    cJSON* lim = cJSON_CreateArray();
    cJSON_AddItemToArray(lim, cJSON_CreateString("UFDR 仅解析 zip 内 report.xml"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("标签按名称大小写不敏感模糊匹配，未知叶子节点以低置信 artifact 输出"));
    cJSON_AddItemToArray(lim, cJSON_CreateString("不解析附件文件内容"));
    cJSON* ex2 = cJSON_CreateObject();
    int total_rec = 0;
    cJSON* perc = cJSON_CreateObject();
    for (int i = 0; i < st.ncat; i++) {
        total_rec += st.cat_counts[i];
        cJSON_AddNumberToObject(perc, st.cat_names[i], st.cat_counts[i]);
    }
    cJSON_AddNumberToObject(ex2, "records", total_rec);
    cJSON_AddItemToObject(ex2, "per_category", perc);
    cJSON_AddNumberToObject(ex2, "unknown_artifacts", st.unknown_count);
    XzFxSummary(c, lim, ex2);

    for (int i = 0; i < st.npl; i++) { free(st.pl_from[i]); free(st.pl_key[i]); }
    free(st.pl_from); free(st.pl_key);
    for (int i = 0; i < st.ncat; i++) free(st.cat_names[i]);
    free(st.cat_names); free(st.cat_counts);
    kv_free(&st.account_index);
    XzFxXmlFree(root);
    free(blob);
    XzFxZipClose(&z);
    return 0;
}
