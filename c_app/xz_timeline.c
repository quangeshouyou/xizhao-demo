/* xz_timeline.c - 犀照「案件时间线自动重建引擎」
 * 只读汇总真实案件带时间记录 -> 统一时间解析 -> 稳定排序 -> 可选大模型增强（阶段/异常/关键时刻）。
 * 建议 HTTP：POST /timeline/build -> XzTimelineBuild（详见 xz_timeline.h）。
 * 不写库、不写文件；不读取密钥/敏感配置表；所有 SQL 均参数绑定 case_id。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_timeline.h"

#define MAX_ITEMS_HARD  300
#define MODEL_OUT_CAP   (64 * 1024)
#define MSG_CAP         1024

#define MAX_PHASES      6
#define MAX_ANOMALIES   8
#define MAX_KEYMOMENTS  10
#define MAX_AI_REFS     6
#define TS_UNSURE       "待核实"

/* 单条时间线记录（文本字段均按 UTF-8 边界截断、清洗控制字符/非法字节） */
typedef struct {
    long long ts_sort;        /* epoch 秒（仅 items） */
    char ts[24];              /* 规范 "YYYY-MM-DD HH:MM:SS" 或 undated 原值 */
    char source_type[16];
    char title[200];
    char detail[520];
    char ref_id[160];
    char created_at[48];
} TItem;

typedef struct {
    TItem* items;             /* 解析成功、可排序 */
    TItem* undated;           /* 解析失败，保留原值 */
    int n_items;
    int n_undated;
    int cap;
} TL;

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
    cJSON_AddStringToObject(r, "tool", "timeline_build");
    cJSON_AddStringToObject(r, "code", code ? code : "NO_DATA");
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

static int bool_of(cJSON* o, const char* k, int def) {
    cJSON* v = obj_get(o, k);
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        if (!strcmp(v->valuestring, "true") || !strcmp(v->valuestring, "1")) return 1;
        if (!strcmp(v->valuestring, "false") || !strcmp(v->valuestring, "0")) return 0;
    }
    return def;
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
            unsigned char cc;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            else { i++; continue; } /* 非法首字节丢弃 */
            if (j + need > max_bytes) break;
            for (k = 1; k < need; k++) {
                cc = (unsigned char)src[i + k];
                if (cc == 0 || (cc & 0xC0) != 0x80) break;
            }
            if (k < need) { i++; continue; } /* 不完整序列丢弃 */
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

/* 去首尾空白 + UTF-8 截断；返回 1 表示结果非空 */
static int trim_copy(char* dst, size_t cap, const char* src, size_t max_bytes) {
    char tmp[4096];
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

/* ================= 时间解析（不依赖时区/平台 timegm） ================= */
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

static int days_in_month(int y, int m) {
    static const int dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m < 1 || m > 12) return 0;
    if (m == 2) {
        int leap = ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0;
        return 28 + leap;
    }
    return dm[m - 1];
}

static void format_epoch(long long ep, char norm[20]) {
    long long days = ep / 86400;
    long long rem = ep % 86400;
    int y, m, d, hh, mi, ss;
    if (rem < 0) { rem += 86400; days -= 1; }
    civil_from_days(days, &y, &m, &d);
    hh = (int)(rem / 3600);
    mi = (int)((rem % 3600) / 60);
    ss = (int)(rem % 60);
    snprintf(norm, 20, "%04d-%02d-%02d %02d:%02d:%02d", y, m, d, hh, mi, ss);
}

static int read_digits(const char** p, int min_n, int max_n, int* out) {
    const char* s = *p;
    int n = 0, v = 0;
    while (n < max_n && s[n] >= '0' && s[n] <= '9') { v = v * 10 + (s[n] - '0'); n++; }
    if (n < min_n) return 0;
    *p = s + n;
    *out = v;
    return 1;
}

/* 解析时间字符串 -> norm("YYYY-MM-DD HH:MM:SS") + epoch 秒。成功返回 1，失败返回 0。 */
static int parse_ts(const char* raw, char norm[20], long long* epoch_out) {
    char buf[96];
    char* p;
    size_t len;
    int i, nd = 0, numeric = 1;
    const char* q;
    int y, m, d, hh = 0, mm = 0, ss = 0;
    long long ep, days;

    if (!raw || !raw[0]) return 0;
    clip_utf8(buf, sizeof(buf), raw, 80);
    p = buf;
    while (*p == ' ' || *p == '\t') p++;
    len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t' || p[len - 1] == '\r' || p[len - 1] == '\n')) p[--len] = '\0';
    if (!len) return 0;

    /* 数字 unix 时间戳：整数或带小数；按数值大小判断 秒/毫秒/微秒 */
    for (i = 0; i < (int)len; i++) {
        if (p[i] >= '0' && p[i] <= '9') { nd++; continue; }
        if (p[i] == '.' && nd > 0) {
            int k;
            for (k = i + 1; k < (int)len; k++) {
                if (!(p[k] >= '0' && p[k] <= '9')) { numeric = 0; break; }
            }
            if (numeric) break;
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
        if (v >= 1000000000000000LL) v /= 1000000LL;      /* 微秒 */
        else if (v >= 100000000000LL) v /= 1000LL;        /* 毫秒 */
        if (v < -62135596800LL || v > 253402300799LL) return 0;
        format_epoch(v, norm);
        if (epoch_out) *epoch_out = v;
        return 1;
    }

    /* 日期时间：YYYY-MM-DD / YYYY/MM/DD / YYYY年MM月DD日 [T|空格 HH:MM[:SS]] */
    q = p;
    if (!read_digits(&q, 4, 4, &y)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE5) q += 3; /* 年 */
    else return 0;
    if (!read_digits(&q, 1, 2, &m)) return 0;
    if (*q == '-' || *q == '/') q++;
    else if ((unsigned char)*q == 0xE6) q += 3; /* 月 */
    else return 0;
    if (!read_digits(&q, 1, 2, &d)) return 0;
    if ((unsigned char)*q == 0xE6) q += 3; /* 日 */
    while (*q == ' ' || *q == '\t') q++;
    if (*q == 'T' || *q == 't') { q++; while (*q == ' ' || *q == '\t') q++; }
    if (*q >= '0' && *q <= '9') {
        if (!read_digits(&q, 1, 2, &hh)) return 0;
        if (*q != ':') return 0;
        q++;
        if (!read_digits(&q, 1, 2, &mm)) return 0;
        if (*q == ':') {
            q++;
            if (!read_digits(&q, 1, 2, &ss)) return 0;
        }
    }
    if (y < 1000 || y > 9999) return 0;
    if (m < 1 || m > 12) return 0;
    if (d < 1 || d > days_in_month(y, m)) return 0;
    if (hh > 23 || mm > 59 || ss > 59) return 0;
    days = days_from_civil(y, m, d);
    ep = days * 86400 + (long long)hh * 3600 + (long long)mm * 60 + ss;
    snprintf(norm, 20, "%04d-%02d-%02d %02d:%02d:%02d", y, m, d, hh, mm, ss);
    if (epoch_out) *epoch_out = ep;
    return 1;
}

/* ================= 时间线容器 ================= */
static int cmp_item(const void* a, const void* b) {
    const TItem* x = (const TItem*)a;
    const TItem* y = (const TItem*)b;
    int c;
    if (x->ts_sort < y->ts_sort) return -1;
    if (x->ts_sort > y->ts_sort) return 1;
    c = strcmp(x->ref_id, y->ref_id);
    if (c) return c;
    c = strcmp(x->source_type, y->source_type);
    if (c) return c;
    return strcmp(x->title, y->title);
}

/* 添加一条记录。primary/fallback 为空或无法解析时：解析失败放入 undated（保留原值）；
 * 两者都为空则跳过（无时间不视为带时间记录）。返回 1 已加入 / 0 跳过。 */
static int tl_add(TL* tl, const char* source, const char* title, const char* detail,
                  const char* ref, const char* ts_primary, const char* ts_fallback,
                  const char* created_at) {
    char t[200], de[520], rf[160], cr[48], t1[64], t2[64], norm[20];
    long long ep = 0;
    int ok = 0;
    TItem* it;
    if (!tl || !source || !ref || !ref[0]) return 0;
    if (tl->n_items + tl->n_undated >= tl->cap) return 0;
    clip_utf8(t, sizeof(t), title, 160);
    clip_utf8(de, sizeof(de), detail, 400);
    clip_utf8(rf, sizeof(rf), ref, 130);
    clip_utf8(cr, sizeof(cr), created_at, 40);
    clip_utf8(t1, sizeof(t1), ts_primary, 56);
    clip_utf8(t2, sizeof(t2), ts_fallback, 56);
    if (!t[0]) snprintf(t, sizeof(t), "%s", source);
    if (!rf[0]) return 0;

    if (t1[0] && parse_ts(t1, norm, &ep)) ok = 1;
    else if (t2[0] && parse_ts(t2, norm, &ep)) ok = 1;

    if (ok) {
        it = &tl->items[tl->n_items++];
        memset(it, 0, sizeof(*it));
        it->ts_sort = ep;
        snprintf(it->ts, sizeof(it->ts), "%s", norm);
        snprintf(it->source_type, sizeof(it->source_type), "%s", source);
        snprintf(it->title, sizeof(it->title), "%s", t);
        snprintf(it->detail, sizeof(it->detail), "%s", de);
        snprintf(it->ref_id, sizeof(it->ref_id), "%s", rf);
        snprintf(it->created_at, sizeof(it->created_at), "%s", cr[0] ? cr : norm);
        return 1;
    } else {
        const char* raw = t1[0] ? t1 : t2;
        if (!raw[0]) return 0;
        it = &tl->undated[tl->n_undated++];
        memset(it, 0, sizeof(*it));
        it->ts_sort = 0;
        snprintf(it->ts, sizeof(it->ts), "%s", raw);
        snprintf(it->source_type, sizeof(it->source_type), "%s", source);
        snprintf(it->title, sizeof(it->title), "%s", t);
        snprintf(it->detail, sizeof(it->detail), "%s", de);
        snprintf(it->ref_id, sizeof(it->ref_id), "%s", rf);
        snprintf(it->created_at, sizeof(it->created_at), "%s", cr);
        return 1;
    }
}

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

static const char* pick_col_locked(const char* table, const char* const* names, int cnt) {
    int i;
    for (i = 0; i < cnt; i++) {
        if (col_exists_locked(table, names[i])) return names[i];
    }
    return NULL;
}

/* 读一个文本列到 dst（UTF-8 安全截断） */
static void read_col(sqlite3_stmt* st, int idx, char* dst, size_t cap, size_t max_bytes) {
    clip_utf8(dst, cap, txt_col(st, idx), max_bytes);
}

/* ================= 汇总该案件带时间记录（只读） =================
 * 返回值：>=0 正常（条目数）；-1 DB 未就绪；-2 数据库为空；-3 案件不存在。 */
static int collect_timeline(const char* case_in, TL* tl, char* out_case, int out_case_cap) {
    char sql[1024];
    sqlite3_stmt* st = NULL;
    char real_id[128] = "";
    int ok = 0;
    char b1[200], b2[520];
    char ref[160];
    int total = 0;

    if (out_case && out_case_cap > 0) out_case[0] = '\0';
    if (!g_db) return -1;

    DbLock();

    /* 0) cases 存在性 / 非空 */
    if (!table_exists_locked("cases")) { DbUnlock(); return -2; }
    if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM cases", -1, &st, NULL) == SQLITE_OK) {
        if (S.step(st) == SQLITE_ROW && (int)S.column_int(st, 0) > 0) ok = 1;
        S.finalize(st);
        st = NULL;
    }
    if (!ok) { DbUnlock(); return -2; }

    /* 1) cases（创建 / 案发时间） */
    if (S.prepare_v2(g_db,
        "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(type,''), COALESCE(status,''), "
        "COALESCE(severity,''), COALESCE(summary,''), COALESCE(occurred_at,''), COALESCE(created_at,'') "
        "FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            char idb[128], cn[96], ti[200], ty[64], sta[64], sev[64], su[520], occ[64], cre[64];
            read_col(st, 0, idb, sizeof(idb), 120);
            read_col(st, 1, cn, sizeof(cn), 80);
            read_col(st, 2, ti, sizeof(ti), 150);
            read_col(st, 3, ty, sizeof(ty), 48);
            read_col(st, 4, sta, sizeof(sta), 48);
            read_col(st, 5, sev, sizeof(sev), 48);
            read_col(st, 6, su, sizeof(su), 380);
            read_col(st, 7, occ, sizeof(occ), 56);
            read_col(st, 8, cre, sizeof(cre), 56);
            if (idb[0]) snprintf(real_id, sizeof(real_id), "%s", idb);
            if (real_id[0]) {
                char title[220], det[720];
                snprintf(title, sizeof(title), "%s", ti[0] ? ti : (cn[0] ? cn : real_id));
                det[0] = 0;
                if (cn[0]) { sappend(det, sizeof(det), "案号 "); sappend(det, sizeof(det), cn); sappend(det, sizeof(det), "；"); }
                if (ty[0]) { sappend(det, sizeof(det), "类型 "); sappend(det, sizeof(det), ty); sappend(det, sizeof(det), "；"); }
                if (sta[0]) { sappend(det, sizeof(det), "状态 "); sappend(det, sizeof(det), sta); sappend(det, sizeof(det), "；"); }
                if (sev[0]) { sappend(det, sizeof(det), "严重程度 "); sappend(det, sizeof(det), sev); sappend(det, sizeof(det), "；"); }
                if (su[0]) { sappend(det, sizeof(det), "摘要 "); sappend(det, sizeof(det), su); }
                snprintf(ref, sizeof(ref), "case:%s", real_id);
                total += tl_add(tl, "case", title, det, ref, cre, "", cre);
                if (occ[0]) {
                    char otitle[240];
                    snprintf(otitle, sizeof(otitle), "%s（案发时间）", title);
                    snprintf(ref, sizeof(ref), "case:%s#occurred", real_id);
                    total += tl_add(tl, "case", otitle, det, ref, occ, "", cre[0] ? cre : occ);
                }
            }
        }
        S.finalize(st);
        st = NULL;
    }
    if (!real_id[0]) { DbUnlock(); return -3; }
    if (out_case && out_case_cap > 0) snprintf(out_case, (size_t)out_case_cap, "%s", real_id);

    /* 2) evidence（collected_at） */
    if (table_exists_locked("evidence") && col_exists_locked("evidence", "collected_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(code,''), COALESCE(type,''), COALESCE(description,''), COALESCE(status,''), "
            "COALESCE(collected_at,'') FROM evidence WHERE case_id=? "
            "ORDER BY COALESCE(collected_at,'') DESC, id DESC LIMIT 40", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], code[96], typ[96], desc[400], sta[64], coll[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, code, sizeof(code), 80);
                read_col(st, 2, typ, sizeof(typ), 80);
                read_col(st, 3, desc, sizeof(desc), 360);
                read_col(st, 4, sta, sizeof(sta), 48);
                read_col(st, 5, coll, sizeof(coll), 56);
                if (!idb[0]) continue;
                b1[0] = 0;
                if (code[0] && typ[0]) snprintf(b1, sizeof(b1), "%s · %s", code, typ);
                else if (code[0]) snprintf(b1, sizeof(b1), "%s", code);
                else if (typ[0]) snprintf(b1, sizeof(b1), "%s证据", typ);
                else snprintf(b1, sizeof(b1), "证据");
                b2[0] = 0;
                if (desc[0]) { sappend(b2, sizeof(b2), desc); sappend(b2, sizeof(b2), "；"); }
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); }
                snprintf(ref, sizeof(ref), "evidence:%s", idb);
                total += tl_add(tl, "evidence", b1, b2, ref, coll, "", coll);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 3) documents（created_at） */
    if (table_exists_locked("documents") && col_exists_locked("documents", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(status,''), COALESCE(created_at,'') "
            "FROM documents WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 40",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], typ[96], ti[240], sta[64], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, typ, sizeof(typ), 80);
                read_col(st, 2, ti, sizeof(ti), 180);
                read_col(st, 3, sta, sizeof(sta), 48);
                read_col(st, 4, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b1[0] = 0;
                if (ti[0]) snprintf(b1, sizeof(b1), "%s", ti);
                else if (typ[0]) snprintf(b1, sizeof(b1), "%s", typ);
                else snprintf(b1, sizeof(b1), "文书");
                b2[0] = 0;
                if (typ[0]) { sappend(b2, sizeof(b2), "类型 "); sappend(b2, sizeof(b2), typ); sappend(b2, sizeof(b2), "；"); }
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); }
                snprintf(ref, sizeof(ref), "document:%s", idb);
                total += tl_add(tl, "document", b1, b2, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4) deadlines（due_at） */
    if (table_exists_locked("deadlines") && col_exists_locked("deadlines", "due_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(node_type,''), COALESCE(due_at,''), COALESCE(status,''), COALESCE(legal_basis,'') "
            "FROM deadlines WHERE case_id=? ORDER BY COALESCE(due_at,'') DESC, id DESC LIMIT 30",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], node[128], due[64], sta[64], basis[200];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, node, sizeof(node), 100);
                read_col(st, 2, due, sizeof(due), 56);
                read_col(st, 3, sta, sizeof(sta), 48);
                read_col(st, 4, basis, sizeof(basis), 160);
                if (!idb[0]) continue;
                b2[0] = 0;
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); sappend(b2, sizeof(b2), "；"); }
                if (basis[0]) { sappend(b2, sizeof(b2), "法律依据 "); sappend(b2, sizeof(b2), basis); }
                snprintf(ref, sizeof(ref), "deadline:%s", idb);
                total += tl_add(tl, "deadline", node[0] ? node : "期限内节点", b2, ref, due, "", due);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 4b) deadline_events（at，经 deadlines 归属案件） */
    if (table_exists_locked("deadline_events") && table_exists_locked("deadlines") &&
        col_exists_locked("deadline_events", "at")) {
        if (S.prepare_v2(g_db,
            "SELECT de.id, COALESCE(de.action,''), COALESCE(de.detail,''), COALESCE(de.at,''), COALESCE(de.actor,'') "
            "FROM deadline_events de JOIN deadlines d ON d.id = de.deadline_id WHERE d.case_id=? "
            "ORDER BY COALESCE(de.at,'') DESC, de.id DESC LIMIT 15", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[64], act[96], det[300], at[64], actor[80];
                read_col(st, 0, idb, sizeof(idb), 48);
                read_col(st, 1, act, sizeof(act), 80);
                read_col(st, 2, det, sizeof(det), 260);
                read_col(st, 3, at, sizeof(at), 56);
                read_col(st, 4, actor, sizeof(actor), 64);
                if (!idb[0]) continue;
                b1[0] = 0;
                sappend(b1, sizeof(b1), "期限动态：");
                sappend(b1, sizeof(b1), act[0] ? act : "节点更新");
                b2[0] = 0;
                if (det[0]) { sappend(b2, sizeof(b2), det); sappend(b2, sizeof(b2), "；"); }
                if (actor[0]) { sappend(b2, sizeof(b2), "经办 "); sappend(b2, sizeof(b2), actor); }
                snprintf(ref, sizeof(ref), "deadline_event:%s", idb);
                total += tl_add(tl, "event", b1, b2, ref, at, "", at);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 5) document_events（at，经 documents 归属案件） */
    if (table_exists_locked("document_events") && table_exists_locked("documents") &&
        col_exists_locked("document_events", "at")) {
        if (S.prepare_v2(g_db,
            "SELECT ev.id, COALESCE(ev.actor,''), COALESCE(ev.from_status,''), COALESCE(ev.to_status,''), "
            "COALESCE(ev.detail,''), COALESCE(ev.at,'') FROM document_events ev "
            "JOIN documents d ON d.id = ev.document_id WHERE d.case_id=? "
            "ORDER BY COALESCE(ev.at,'') DESC, ev.id DESC LIMIT 15", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[64], actor[80], fr[64], to[64], det[300], at[64];
                read_col(st, 0, idb, sizeof(idb), 48);
                read_col(st, 1, actor, sizeof(actor), 64);
                read_col(st, 2, fr, sizeof(fr), 48);
                read_col(st, 3, to, sizeof(to), 48);
                read_col(st, 4, det, sizeof(det), 260);
                read_col(st, 5, at, sizeof(at), 56);
                if (!idb[0]) continue;
                b1[0] = 0;
                sappend(b1, sizeof(b1), "文书状态：");
                if (fr[0] || to[0]) { sappend(b1, sizeof(b1), fr[0] ? fr : "-"); sappend(b1, sizeof(b1), " -> "); sappend(b1, sizeof(b1), to[0] ? to : "-"); }
                else sappend(b1, sizeof(b1), "更新");
                b2[0] = 0;
                if (det[0]) { sappend(b2, sizeof(b2), det); sappend(b2, sizeof(b2), "；"); }
                if (actor[0]) { sappend(b2, sizeof(b2), "经办 "); sappend(b2, sizeof(b2), actor); }
                snprintf(ref, sizeof(ref), "document_event:%s", idb);
                total += tl_add(tl, "event", b1, b2, ref, at, "", at);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 6) scene_annotations（observed_at 优先，回退 created_at） */
    if (table_exists_locked("scene_annotations") && col_exists_locked("scene_annotations", "created_at")) {
        int has_obs = col_exists_locked("scene_annotations", "observed_at");
        snprintf(sql, sizeof(sql),
            "SELECT id, COALESCE(kind,''), COALESCE(label,''), COALESCE(note,''), %s, COALESCE(created_at,'') "
            "FROM scene_annotations WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 40",
            has_obs ? "COALESCE(observed_at,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], kind[80], lab[160], note[360], obs[64], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, kind, sizeof(kind), 64);
                read_col(st, 2, lab, sizeof(lab), 120);
                read_col(st, 3, note, sizeof(note), 320);
                read_col(st, 4, obs, sizeof(obs), 56);
                read_col(st, 5, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b2[0] = 0;
                if (kind[0]) { sappend(b2, sizeof(b2), "类型 "); sappend(b2, sizeof(b2), kind); sappend(b2, sizeof(b2), "；"); }
                if (note[0]) sappend(b2, sizeof(b2), note);
                snprintf(ref, sizeof(ref), "annotation:%s", idb);
                total += tl_add(tl, "annotation", lab[0] ? lab : (kind[0] ? kind : "现场标注"), b2, ref, obs, cre, cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 7) inquiry_clues（列不固定：PRAGMA 自适应，表不存在安全跳过） */
    if (table_exists_locked("inquiry_clues") && col_exists_locked("inquiry_clues", "case_id")) {
        static const char* const label_names[] = { "label", "title", "name", "kind", "content", "payload" };
        static const char* const mod_names[] = { "modality", "kind", "source" };
        const char* lcol = pick_col_locked("inquiry_clues", label_names, (int)(sizeof(label_names) / sizeof(label_names[0])));
        const char* mcol = pick_col_locked("inquiry_clues", mod_names, (int)(sizeof(mod_names) / sizeof(mod_names[0])));
        const char* kcol = col_exists_locked("inquiry_clues", "kind") ? "kind" : NULL;
        const char* pcol = col_exists_locked("inquiry_clues", "payload") ? "payload" : NULL;
        const char* tcol = col_exists_locked("inquiry_clues", "ts") ? "ts" :
                           (col_exists_locked("inquiry_clues", "created_at") ? "created_at" : NULL);
        char id_expr[96], l_expr[128], m_expr[128], k_expr[128], p_expr[128], t_expr[128];
        if (col_exists_locked("inquiry_clues", "id"))
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(id AS TEXT),'')");
        else
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(rowid AS TEXT),'')");
        if (lcol) snprintf(l_expr, sizeof(l_expr), "COALESCE(CAST(%s AS TEXT),'')", lcol); else snprintf(l_expr, sizeof(l_expr), "''");
        if (mcol) snprintf(m_expr, sizeof(m_expr), "COALESCE(CAST(%s AS TEXT),'')", mcol); else snprintf(m_expr, sizeof(m_expr), "''");
        if (kcol) snprintf(k_expr, sizeof(k_expr), "COALESCE(CAST(%s AS TEXT),'')", kcol); else snprintf(k_expr, sizeof(k_expr), "''");
        if (pcol) snprintf(p_expr, sizeof(p_expr), "COALESCE(CAST(%s AS TEXT),'')", pcol); else snprintf(p_expr, sizeof(p_expr), "''");
        if (tcol) snprintf(t_expr, sizeof(t_expr), "COALESCE(CAST(%s AS TEXT),'')", tcol); else snprintf(t_expr, sizeof(t_expr), "''");
        if (!tcol) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 40",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY %s DESC, rowid DESC LIMIT 40",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr, t_expr);
        }
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], lab[160], mod[64], kind[64], pay[300], ts[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, lab, sizeof(lab), 120);
                read_col(st, 2, mod, sizeof(mod), 48);
                read_col(st, 3, kind, sizeof(kind), 48);
                read_col(st, 4, pay, sizeof(pay), 260);
                read_col(st, 5, ts, sizeof(ts), 56);
                if (!idb[0]) continue;
                b2[0] = 0;
                if (mod[0]) { sappend(b2, sizeof(b2), "模态 "); sappend(b2, sizeof(b2), mod); sappend(b2, sizeof(b2), "；"); }
                if (kind[0]) { sappend(b2, sizeof(b2), "类型 "); sappend(b2, sizeof(b2), kind); sappend(b2, sizeof(b2), "；"); }
                if (pay[0]) sappend(b2, sizeof(b2), pay);
                snprintf(ref, sizeof(ref), "clue:%s", idb);
                total += tl_add(tl, "clue", lab[0] ? lab : (kind[0] ? kind : "询问线索"), b2, ref, ts, "", ts);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 8) case_events（at） */
    if (table_exists_locked("case_events") && col_exists_locked("case_events", "at")) {
        if (S.prepare_v2(g_db,
            "SELECT seq, COALESCE(actor,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') "
            "FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 60", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[32], actor[80], kind[120], det[300], at[64];
                snprintf(idb, sizeof(idb), "%d", (int)S.column_int(st, 0));
                read_col(st, 1, actor, sizeof(actor), 64);
                read_col(st, 2, kind, sizeof(kind), 90);
                read_col(st, 3, det, sizeof(det), 260);
                read_col(st, 4, at, sizeof(at), 56);
                b2[0] = 0;
                if (det[0]) sappend(b2, sizeof(b2), det);
                if (actor[0]) { sappend(b2, sizeof(b2), "（经办 "); sappend(b2, sizeof(b2), actor); sappend(b2, sizeof(b2), "）"); }
                snprintf(ref, sizeof(ref), "event:%s", idb);
                total += tl_add(tl, "event", kind[0] ? kind : "案件事件", b2, ref, at, "", at);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 9) case_memory（created_at） */
    if (table_exists_locked("case_memory") && col_exists_locked("case_memory", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(kind,''), COALESCE(title,''), COALESCE(content,''), COALESCE(created_at,'') "
            "FROM case_memory WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], kind[64], ti[200], cont[340], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, kind, sizeof(kind), 48);
                read_col(st, 2, ti, sizeof(ti), 150);
                read_col(st, 3, cont, sizeof(cont), 300);
                read_col(st, 4, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b2[0] = 0;
                if (kind[0]) { sappend(b2, sizeof(b2), "["); sappend(b2, sizeof(b2), kind); sappend(b2, sizeof(b2), "] "); }
                if (cont[0]) sappend(b2, sizeof(b2), cont);
                snprintf(ref, sizeof(ref), "memory:%s", idb);
                total += tl_add(tl, "memory", ti[0] ? ti : (kind[0] ? kind : "案件记忆"), b2, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 10) memory_items（observed_at 优先，解析失败回退 created_at） */
    if (table_exists_locked("memory_items") && col_exists_locked("memory_items", "created_at")) {
        int has_obs = col_exists_locked("memory_items", "observed_at");
        snprintf(sql, sizeof(sql),
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(summary,''), %s, COALESCE(created_at,'') "
            "FROM memory_items WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 40",
            has_obs ? "COALESCE(observed_at,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], typ[64], ti[200], sum[340], obs[64], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, typ, sizeof(typ), 48);
                read_col(st, 2, ti, sizeof(ti), 150);
                read_col(st, 3, sum, sizeof(sum), 300);
                read_col(st, 4, obs, sizeof(obs), 56);
                read_col(st, 5, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b2[0] = 0;
                if (typ[0]) { sappend(b2, sizeof(b2), "["); sappend(b2, sizeof(b2), typ); sappend(b2, sizeof(b2), "] "); }
                if (sum[0]) sappend(b2, sizeof(b2), sum);
                snprintf(ref, sizeof(ref), "memitem:%s", idb);
                total += tl_add(tl, "memory", ti[0] ? ti : (typ[0] ? typ : "记忆条目"), b2, ref, obs, cre, cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 11) meetings（created_at） */
    if (table_exists_locked("meetings") && col_exists_locked("meetings", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(kind,''), COALESCE(status,''), COALESCE(created_at,'') "
            "FROM meetings WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], ti[200], kind[64], sta[48], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, ti, sizeof(ti), 150);
                read_col(st, 2, kind, sizeof(kind), 48);
                read_col(st, 3, sta, sizeof(sta), 40);
                read_col(st, 4, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b1[0] = 0;
                if (kind[0]) { sappend(b1, sizeof(b1), kind); sappend(b1, sizeof(b1), "："); }
                sappend(b1, sizeof(b1), ti[0] ? ti : "会议/讯问");
                b2[0] = 0;
                if (kind[0]) { sappend(b2, sizeof(b2), "类型 "); sappend(b2, sizeof(b2), kind); sappend(b2, sizeof(b2), "；"); }
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); }
                snprintf(ref, sizeof(ref), "meeting:%s", idb);
                total += tl_add(tl, "meeting", b1, b2, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 12) minutes（created_at，经 meetings 归属案件） */
    if (table_exists_locked("minutes") && table_exists_locked("meetings") &&
        col_exists_locked("minutes", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT mn.id, COALESCE(mn.overview,''), COALESCE(mn.created_at,''), COALESCE(mt.title,'') "
            "FROM minutes mn JOIN meetings mt ON mt.id = mn.meeting_id WHERE mt.case_id=? "
            "ORDER BY COALESCE(mn.created_at,'') DESC, mn.id DESC LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[64], ov[340], cre[64], mti[160];
                read_col(st, 0, idb, sizeof(idb), 48);
                read_col(st, 1, ov, sizeof(ov), 300);
                read_col(st, 2, cre, sizeof(cre), 56);
                read_col(st, 3, mti, sizeof(mti), 120);
                if (!idb[0]) continue;
                b1[0] = 0;
                sappend(b1, sizeof(b1), "会议纪要");
                if (mti[0]) { sappend(b1, sizeof(b1), "："); sappend(b1, sizeof(b1), mti); }
                snprintf(ref, sizeof(ref), "minute:%s", idb);
                total += tl_add(tl, "meeting", b1, ov, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 13) interrogation_reports（created_at） */
    if (table_exists_locked("interrogation_reports") && col_exists_locked("interrogation_reports", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(focus,''), COALESCE(overview,''), COALESCE(created_at,'') "
            "FROM interrogation_reports WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 10",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], focus[160], ov[340], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, focus, sizeof(focus), 120);
                read_col(st, 2, ov, sizeof(ov), 300);
                read_col(st, 3, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                snprintf(ref, sizeof(ref), "report:%s", idb);
                total += tl_add(tl, "other", focus[0] ? focus : "询问报告", ov, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 14) capture_sessions（created_at） */
    if (table_exists_locked("capture_sessions") && col_exists_locked("capture_sessions", "created_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(status,''), COALESCE(created_by,''), COALESCE(created_at,'') "
            "FROM capture_sessions WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 10",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], ti[160], sta[48], by[80], cre[64];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, ti, sizeof(ti), 120);
                read_col(st, 2, sta, sizeof(sta), 40);
                read_col(st, 3, by, sizeof(by), 64);
                read_col(st, 4, cre, sizeof(cre), 56);
                if (!idb[0]) continue;
                b1[0] = 0;
                sappend(b1, sizeof(b1), "采集会话");
                if (ti[0]) { sappend(b1, sizeof(b1), "："); sappend(b1, sizeof(b1), ti); }
                b2[0] = 0;
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); sappend(b2, sizeof(b2), "；"); }
                if (by[0]) { sappend(b2, sizeof(b2), "创建人 "); sappend(b2, sizeof(b2), by); }
                snprintf(ref, sizeof(ref), "capture:%s", idb);
                total += tl_add(tl, "other", b1, b2, ref, cre, "", cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 15) surveil_events（occurred_at 优先，回退 created_at） */
    if (table_exists_locked("surveil_events") && col_exists_locked("surveil_events", "case_id")) {
        int has_occ = col_exists_locked("surveil_events", "occurred_at");
        int has_cre = col_exists_locked("surveil_events", "created_at");
        int has_loc = col_exists_locked("surveil_events", "location");
        int has_des = col_exists_locked("surveil_events", "description");
        snprintf(sql, sizeof(sql),
            "SELECT id, %s, %s, %s, %s FROM surveil_events WHERE case_id=? ORDER BY rowid DESC LIMIT 20",
            has_occ ? "COALESCE(occurred_at,'')" : "''",
            has_cre ? "COALESCE(created_at,'')" : "''",
            has_loc ? "COALESCE(location,'')" : "''",
            has_des ? "COALESCE(description,'')" : "''");
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[64], occ[64], cre[64], loc[120], des[340];
                read_col(st, 0, idb, sizeof(idb), 48);
                read_col(st, 1, occ, sizeof(occ), 56);
                read_col(st, 2, cre, sizeof(cre), 56);
                read_col(st, 3, loc, sizeof(loc), 90);
                read_col(st, 4, des, sizeof(des), 300);
                if (!idb[0]) continue;
                b1[0] = 0;
                sappend(b1, sizeof(b1), "监控事件");
                if (loc[0]) { sappend(b1, sizeof(b1), "："); sappend(b1, sizeof(b1), loc); }
                snprintf(ref, sizeof(ref), "surveil_event:%s", idb);
                total += tl_add(tl, "other", b1, des, ref, occ, cre, cre);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    /* 16) measures（start_at） */
    if (table_exists_locked("measures") && col_exists_locked("measures", "start_at")) {
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(status,''), COALESCE(start_at,''), COALESCE(legal_basis,'') "
            "FROM measures WHERE case_id=? ORDER BY COALESCE(start_at,'') DESC, id DESC LIMIT 10",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, real_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char idb[128], typ[96], sta[48], start[64], basis[200];
                read_col(st, 0, idb, sizeof(idb), 120);
                read_col(st, 1, typ, sizeof(typ), 80);
                read_col(st, 2, sta, sizeof(sta), 40);
                read_col(st, 3, start, sizeof(start), 56);
                read_col(st, 4, basis, sizeof(basis), 160);
                if (!idb[0]) continue;
                b1[0] = 0;
                if (typ[0]) { sappend(b1, sizeof(b1), "强制措施："); sappend(b1, sizeof(b1), typ); }
                else sappend(b1, sizeof(b1), "强制措施");
                b2[0] = 0;
                if (sta[0]) { sappend(b2, sizeof(b2), "状态 "); sappend(b2, sizeof(b2), sta); sappend(b2, sizeof(b2), "；"); }
                if (basis[0]) { sappend(b2, sizeof(b2), "法律依据 "); sappend(b2, sizeof(b2), basis); }
                snprintf(ref, sizeof(ref), "measure:%s", idb);
                total += tl_add(tl, "other", b1, b2, ref, start, "", start);
            }
            S.finalize(st);
            st = NULL;
        }
    }

    DbUnlock();
    return total;
}

/* ================= 大模型增强 ================= */
static const char* const AI_SYS_PROMPT =
    "你是「犀照」案件时间线分析助手，仅作办案辅助，所有输出必须由办案人员人工复核。\n"
    "你会收到 user JSON：{\"case_id\":\"...\",\"items\":[{\"ts\":\"YYYY-MM-DD HH:MM:SS\",\"source_type\":\"...\",\"title\":\"...\",\"ref_id\":\"...\",\"detail\":\"...\"}]}，"
    "它们来自真实案件数据库的只读汇总，已按时间升序排列；每个条目有唯一 ref_id。\n"
    "\n"
    "硬性约束（必须遵守，违反即无效）：\n"
    "- 只依据 items 中的条目归纳，严禁编造任何时间、事件、人物或细节；不得补充 items 之外的信息。\n"
    "- phases[].start / phases[].end、anomalies[].ts、key_moments[].ts 必须逐字复制自某个条目的 ts 字段；"
    "无法确定时写字符串 \"待核实\"，不得猜测或改写时间。\n"
    "- anomalies[].refs 与 key_moments[].refs 必须是非空数组，元素逐字复制自 items 的 ref_id；"
    "每条异常/关键时刻至少引用 1 个真实 ref_id；找不到依据就不要输出该条。\n"
    "- 异常/矛盾仅指时间线条目之间可见的不一致或缺口（如时间倒置、期限届满早于立案、记录缺失），无依据时写“待核实”，不得臆测。\n"
    "- 不输出有罪推定、法律定性或量刑结论；只客观陈述时间线事实。\n"
    "- 所有文本使用中文。\n"
    "- phases 最多 4 个、anomalies 最多 5 条、key_moments 最多 6 条；每个字段文字简短（summary 不超过 100 字），总输出控制在 1500 字符以内；严禁输出任何分析/思考/英文解释，必须直接以 { 开头并保证 JSON 完整闭合。\n"
    "- 为适应输出长度限制：summary 不超过 150 字；phases 建议 2~4 个且 label 简短；anomalies 不超过 5 条且每条 description 不超过 80 字；"
    "key_moments 不超过 8 条且每条 text 不超过 50 字；必须单行紧凑输出，不要缩进、换行或多余空格。\n"
    "\n"
    "输出必须是且仅是一个严格 JSON 对象（不要 Markdown 代码块，不要解释文字，不要注释），schema 如下：\n"
    "{\n"
    "  \"summary\": \"时间线中文总述\",\n"
    "  \"phases\": [{\"label\": \"阶段名\", \"start\": \"ts\", \"end\": \"ts\"}],\n"
    "  \"anomalies\": [{\"ts\": \"ts\", \"description\": \"异常/矛盾\", \"refs\": [\"ref_id\"]}],\n"
    "  \"key_moments\": [{\"ts\": \"ts\", \"text\": \"关键时刻\", \"refs\": [\"ref_id\"]}]\n"
    "}\n";

/* 紧凑时间线 user JSON：条目过多时按时间均匀抽样（含首尾），避免 prompt 过长导致模型输出被截断 */
static char* build_ai_user(const char* case_id, const TItem* items, int n, int send_limit) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, sent = 0;
    int last_idx = -1;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "case_id", case_id ? case_id : "");
    arr = cJSON_CreateArray();
    cJSON_AddItemToObject(u, "items", arr);
    if (send_limit < 1) send_limit = 1;
    for (i = 0; i < n && sent < send_limit; i++) {
        int idx;
        cJSON* o;
        char det[140];
        if (n <= send_limit) idx = i;
        else idx = (int)(((long long)i * (long long)(n - 1)) / (long long)(send_limit - 1 > 0 ? send_limit - 1 : 1));
        if (idx <= last_idx) continue;
        last_idx = idx;
        o = cJSON_CreateObject();
        if (!o) continue;
        clip_utf8(det, sizeof(det), items[idx].detail, 110);
        cJSON_AddStringToObject(o, "ts", items[idx].ts);
        cJSON_AddStringToObject(o, "source_type", items[idx].source_type);
        cJSON_AddStringToObject(o, "title", items[idx].title);
        cJSON_AddStringToObject(o, "ref_id", items[idx].ref_id);
        cJSON_AddStringToObject(o, "detail", det);
        cJSON_AddItemToArray(arr, o);
        sent++;
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
}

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

static int ref_in_items(const TItem* items, int n, const char* ref) {
    int i;
    if (!ref || !ref[0]) return 0;
    for (i = 0; i < n; i++) {
        if (strcmp(items[i].ref_id, ref) == 0) return 1;
    }
    return 0;
}

static int ts_in_items(const TItem* items, int n, const char* tsn) {
    int i;
    if (!tsn || !tsn[0]) return 0;
    for (i = 0; i < n; i++) {
        if (strcmp(items[i].ts, tsn) == 0) return 1;
    }
    return 0;
}

/* 校验并规范化模型返回的 ts：必须能解析且与时间线某项 ts 逐字一致，否则 "待核实" */
static long long norm_ai_ts(const char* raw, const TItem* items, int n, char out[24]) {
    char norm[20];
    long long ep = 0;
    char tmp[64];
    clip_utf8(tmp, sizeof(tmp), raw ? raw : "", 56);
    if (tmp[0] && parse_ts(tmp, norm, &ep) && ts_in_items(items, n, norm)) {
        snprintf(out, 24, "%s", norm);
        return ep;
    }
    snprintf(out, 24, "%s", TS_UNSURE);
    return 0x7fffffffffffffffLL;
}

/* refs 过滤：仅保留存在于时间线 items 的 ref_id，去重，最多 max_refs 个；返回有效数量 */
static int filter_ai_refs(cJSON* jrefs, const TItem* items, int n, char out[][160], int max_refs) {
    int cnt, i, got = 0, j;
    if (!jrefs || !cJSON_IsArray(jrefs)) return 0;
    cnt = cJSON_GetArraySize(jrefs);
    for (i = 0; i < cnt && got < max_refs; i++) {
        cJSON* it = cJSON_GetArrayItem(jrefs, i);
        const char* ref = NULL;
        char rb[160];
        int dup = 0;
        if (cJSON_IsString(it) && it->valuestring) ref = it->valuestring;
        else if (it && cJSON_IsObject(it)) {
            const char* r1 = jstr(it, "ref_id");
            ref = r1[0] ? r1 : jstr(it, "ref");
        }
        if (!ref || !ref[0]) continue;
        clip_utf8(rb, sizeof(rb), ref, 140);
        if (!ref_in_items(items, n, rb)) continue;
        for (j = 0; j < got; j++) { if (strcmp(out[j], rb) == 0) { dup = 1; break; } }
        if (dup) continue;
        snprintf(out[got], 160, "%s", rb);
        got++;
    }
    return got;
}

typedef struct {
    char label[120];
    char start[24];
    char end[24];
    long long s_sort;
    long long e_sort;
    int idx;
} AIPhase;

static int cmp_phase(const void* a, const void* b) {
    const AIPhase* x = (const AIPhase*)a;
    const AIPhase* y = (const AIPhase*)b;
    if (x->s_sort < y->s_sort) return -1;
    if (x->s_sort > y->s_sort) return 1;
    if (x->e_sort < y->e_sort) return -1;
    if (x->e_sort > y->e_sort) return 1;
    return x->idx - y->idx;
}

typedef struct {
    char ts[24];
    char text[460];
    char refs[MAX_AI_REFS][160];
    int nrefs;
    long long sortv;
    int idx;
} AIRefNote;

static int cmp_refnote(const void* a, const void* b) {
    const AIRefNote* x = (const AIRefNote*)a;
    const AIRefNote* y = (const AIRefNote*)b;
    if (x->sortv < y->sortv) return -1;
    if (x->sortv > y->sortv) return 1;
    return x->idx - y->idx;
}

/* 校验模型输出 -> cJSON ai 对象；失败返回 NULL（不伪造） */
static cJSON* sanitize_ai(cJSON* model, const TItem* items, int n) {
    cJSON* out;
    cJSON* arr;
    char sum[1400];
    int i, usable = 0;

    if (!model) return NULL;
    clip_utf8(sum, sizeof(sum), jstr(model, "summary"), 1200);

    /* phases：最多 6 个，label 非空；start/end 经真实 ts 校验 */
    {
        AIPhase ph[MAX_PHASES];
        int np = 0;
        cJSON* jp = obj_get(model, "phases");
        int cnt = (jp && cJSON_IsArray(jp)) ? cJSON_GetArraySize(jp) : 0;
        for (i = 0; i < cnt && np < MAX_PHASES; i++) {
            cJSON* it = cJSON_GetArrayItem(jp, i);
            char lab[120], sraw[64], eraw[64];
            if (!it || !cJSON_IsObject(it)) continue;
            clip_utf8(lab, sizeof(lab), jstr(it, "label"), 100);
            if (!lab[0]) continue;
            clip_utf8(sraw, sizeof(sraw), jstr(it, "start"), 56);
            clip_utf8(eraw, sizeof(eraw), jstr(it, "end"), 56);
            memset(&ph[np], 0, sizeof(ph[np]));
            snprintf(ph[np].label, sizeof(ph[np].label), "%s", lab);
            ph[np].s_sort = norm_ai_ts(sraw, items, n, ph[np].start);
            ph[np].e_sort = norm_ai_ts(eraw, items, n, ph[np].end);
            ph[np].idx = np;
            np++;
        }
        qsort(ph, (size_t)np, sizeof(ph[0]), cmp_phase);
        arr = cJSON_CreateArray();
        for (i = 0; i < np; i++) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "label", ph[i].label);
            cJSON_AddStringToObject(o, "start", ph[i].start);
            cJSON_AddStringToObject(o, "end", ph[i].end);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(model, "__phases", arr); /* 暂存于 model，最终转移 */
        if (np > 0) usable = 1;
    }

    /* anomalies：最多 8 条；必须至少有 1 个有效真实 ref，否则丢弃 */
    {
        AIRefNote an[MAX_ANOMALIES];
        int na = 0;
        cJSON* ja = obj_get(model, "anomalies");
        int cnt = (ja && cJSON_IsArray(ja)) ? cJSON_GetArraySize(ja) : 0;
        for (i = 0; i < cnt && na < MAX_ANOMALIES; i++) {
            cJSON* it = cJSON_GetArrayItem(ja, i);
            char desc[460];
            if (!it || !cJSON_IsObject(it)) continue;
            clip_utf8(desc, sizeof(desc), jstr(it, "description"), 400);
            if (!desc[0]) continue;
            memset(&an[na], 0, sizeof(an[na]));
            an[na].sortv = norm_ai_ts(jstr(it, "ts"), items, n, an[na].ts);
            an[na].nrefs = filter_ai_refs(obj_get(it, "refs"), items, n, an[na].refs, MAX_AI_REFS);
            if (an[na].nrefs <= 0) continue; /* 无有效真实引用：不采信 */
            snprintf(an[na].text, sizeof(an[na].text), "%s", desc);
            an[na].idx = na;
            na++;
        }
        qsort(an, (size_t)na, sizeof(an[0]), cmp_refnote);
        arr = cJSON_CreateArray();
        for (i = 0; i < na; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON* ra = cJSON_CreateArray();
            int k;
            if (!o) continue;
            cJSON_AddStringToObject(o, "ts", an[i].ts);
            cJSON_AddStringToObject(o, "description", an[i].text);
            for (k = 0; k < an[i].nrefs; k++) {
                cJSON* rs = cJSON_CreateString(an[i].refs[k]);
                if (rs) cJSON_AddItemToArray(ra, rs);
            }
            cJSON_AddItemToObject(o, "refs", ra);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(model, "__anomalies", arr);
        if (na > 0) usable = 1;
    }

    /* key_moments：最多 10 条；必须至少有 1 个有效真实 ref，否则丢弃 */
    {
        AIRefNote km[MAX_KEYMOMENTS];
        int nk = 0;
        cJSON* jk = obj_get(model, "key_moments");
        int cnt = (jk && cJSON_IsArray(jk)) ? cJSON_GetArraySize(jk) : 0;
        for (i = 0; i < cnt && nk < MAX_KEYMOMENTS; i++) {
            cJSON* it = cJSON_GetArrayItem(jk, i);
            char tx[460];
            if (!it || !cJSON_IsObject(it)) continue;
            clip_utf8(tx, sizeof(tx), jstr(it, "text"), 400);
            if (!tx[0]) continue;
            memset(&km[nk], 0, sizeof(km[nk]));
            km[nk].sortv = norm_ai_ts(jstr(it, "ts"), items, n, km[nk].ts);
            km[nk].nrefs = filter_ai_refs(obj_get(it, "refs"), items, n, km[nk].refs, MAX_AI_REFS);
            if (km[nk].nrefs <= 0) continue;
            snprintf(km[nk].text, sizeof(km[nk].text), "%s", tx);
            km[nk].idx = nk;
            nk++;
        }
        qsort(km, (size_t)nk, sizeof(km[0]), cmp_refnote);
        arr = cJSON_CreateArray();
        for (i = 0; i < nk; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON* ra = cJSON_CreateArray();
            int k;
            if (!o) continue;
            cJSON_AddStringToObject(o, "ts", km[i].ts);
            cJSON_AddStringToObject(o, "text", km[i].text);
            for (k = 0; k < km[i].nrefs; k++) {
                cJSON* rs = cJSON_CreateString(km[i].refs[k]);
                if (rs) cJSON_AddItemToArray(ra, rs);
            }
            cJSON_AddItemToObject(o, "refs", ra);
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(model, "__key_moments", arr);
        if (nk > 0) usable = 1;
    }

    if (sum[0]) usable = 1;
    if (!usable) return NULL;

    out = cJSON_CreateObject();
    if (!out) return NULL;
    cJSON_AddStringToObject(out, "summary", sum);
    {
        cJSON* ph = cJSON_DetachItemFromObjectCaseSensitive(model, "__phases");
        cJSON* an = cJSON_DetachItemFromObjectCaseSensitive(model, "__anomalies");
        cJSON* km = cJSON_DetachItemFromObjectCaseSensitive(model, "__key_moments");
        if (!ph) ph = cJSON_CreateArray();
        if (!an) an = cJSON_CreateArray();
        if (!km) km = cJSON_CreateArray();
        if (ph) cJSON_AddItemToObject(out, "phases", ph);
        if (an) cJSON_AddItemToObject(out, "anomalies", an);
        if (km) cJSON_AddItemToObject(out, "key_moments", km);
    }
    return out;
}

/* ================= 输出组装 ================= */
static const char* const SOURCE_ORDER[] = {
    "case", "evidence", "document", "deadline", "event", "annotation", "clue", "memory", "meeting", "other"
};
#define N_SOURCES ((int)(sizeof(SOURCE_ORDER) / sizeof(SOURCE_ORDER[0])))

static void add_item_json(cJSON* arr, const TItem* it, int dated) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "ts", it->ts);
    if (dated) cJSON_AddNumberToObject(o, "ts_sort", (double)it->ts_sort);
    cJSON_AddStringToObject(o, "source_type", it->source_type);
    cJSON_AddStringToObject(o, "title", it->title);
    cJSON_AddStringToObject(o, "detail", it->detail);
    cJSON_AddStringToObject(o, "ref_id", it->ref_id);
    cJSON_AddStringToObject(o, "created_at", it->created_at);
    cJSON_AddItemToArray(arr, o);
}

/* ================= 入口 ================= */
char* XzTimelineBuild(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    char case_in[136] = "";
    char actual_case[136] = "";
    int use_ai = 1;
    int max_items = 200;
    TL* tl = NULL;
    int rc = 0;
    int i;
    char msg[MSG_CAP];
    char* result = NULL;
    int ai_enhanced = 0;
    cJSON* ai_obj = NULL;
    char ai_error[600] = "";

    if (err && err_cap > 0) err[0] = '\0';

    if (!req_json || !req_json[0])
        return err_json("BAD_REQUEST", "请求体为空", err, err_cap);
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
    use_ai = bool_of(root, "use_ai", 1);
    {
        cJSON* jm = obj_get(root, "max_items");
        if (jm && cJSON_IsNumber(jm)) {
            max_items = (int)jm->valuedouble;
            if (max_items < 1) max_items = 1;
            if (max_items > MAX_ITEMS_HARD) max_items = MAX_ITEMS_HARD;
        } else if (jm && cJSON_IsString(jm) && jm->valuestring) {
            int v = atoi(jm->valuestring);
            if (v >= 1) max_items = v > MAX_ITEMS_HARD ? MAX_ITEMS_HARD : v;
        }
    }

    if (!g_db) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }

    tl = (TL*)calloc(1, sizeof(TL));
    if (!tl) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建时间线", err, err_cap);
    }
    tl->cap = MAX_ITEMS_HARD;
    tl->items = (TItem*)calloc((size_t)tl->cap, sizeof(TItem));
    tl->undated = (TItem*)calloc((size_t)tl->cap, sizeof(TItem));
    if (!tl->items || !tl->undated) {
        free(tl->items); free(tl->undated); free(tl);
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建时间线", err, err_cap);
    }

    /* 1) 只读汇总 + 解析 */
    rc = collect_timeline(case_in, tl, actual_case, (int)sizeof(actual_case));
    if (rc == -1) {
        free(tl->items); free(tl->undated); free(tl); cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取案件数据", err, err_cap);
    }
    if (rc == -2) {
        free(tl->items); free(tl->undated); free(tl); cJSON_Delete(root);
        return err_json("DB_EMPTY", "数据库为空：未找到任何案件数据", err, err_cap);
    }
    if (rc == -3) {
        free(tl->items); free(tl->undated); free(tl); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s", case_in);
        return err_json("CASE_NOT_FOUND", msg, err, err_cap);
    }
    if (tl->n_items + tl->n_undated <= 0) {
        free(tl->items); free(tl->undated); free(tl); cJSON_Delete(root);
        snprintf(msg, sizeof(msg), "该案件没有任何带时间的记录（case_id=%s）", actual_case[0] ? actual_case : case_in);
        return err_json("NO_DATA", msg, err, err_cap);
    }

    /* 2) 排序 + 截断到 max_items（保留较新的日期条目） */
    if (tl->n_items > 1) qsort(tl->items, (size_t)tl->n_items, sizeof(TItem), cmp_item);
    if (tl->n_items + tl->n_undated > max_items) {
        int excess = tl->n_items + tl->n_undated - max_items;
        if (excess > tl->n_items) excess = tl->n_items;
        if (excess > 0) {
            memmove(tl->items, tl->items + excess, (size_t)(tl->n_items - excess) * sizeof(TItem));
            tl->n_items -= excess;
        }
        if (tl->n_items + tl->n_undated > max_items) tl->n_undated = max_items - tl->n_items;
    }

    /* 3) 可选大模型增强（失败不伪造，返回基础时间线 + ai_error）
     * 条目较多时先按均匀抽样（80 条）请求；若模型未返回合法 JSON，再用更紧凑的抽样（40/20 条）依次重试。 */
    if (use_ai) {
        if (!AiHasDeepSeek()) {
            snprintf(ai_error, sizeof(ai_error),
                     "大模型未配置：未配置 DeepSeek API Key（请在设置中配置大模型/DeepSeek 后重试）");
        } else if (tl->n_items <= 0) {
            snprintf(ai_error, sizeof(ai_error), "无可排序时间条目，跳过大模型增强");
        } else {
            static const int send_limits[3] = { 80, 40, 20 };
            int attempt;
            char last_err[600] = "";
            for (attempt = 0; attempt < 3 && !ai_enhanced; attempt++) {
                char* user_prompt = build_ai_user(actual_case, tl->items, tl->n_items, send_limits[attempt]);
                char* model_out;
                char merr[512];
                int arc;
                if (!user_prompt) {
                    snprintf(last_err, sizeof(last_err), "内存不足，无法构造大模型请求");
                    break;
                }
                model_out = (char*)malloc(MODEL_OUT_CAP);
                if (!model_out) {
                    free(user_prompt);
                    snprintf(last_err, sizeof(last_err), "内存不足，无法调用大模型");
                    break;
                }
                model_out[0] = 0;
                merr[0] = 0;
                arc = AiJsonSimpleRoleMax("chat", actual_case, AI_SYS_PROMPT, user_prompt,
                                          8192, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
                free(user_prompt);
                if (!arc) {
                    char m[420];
                    clip_utf8(m, sizeof(m), merr[0] ? merr : "未知错误", 360);
                    snprintf(last_err, sizeof(last_err),
                             "调用大模型失败：%s（已返回基础时间线；请检查网络与模型配置后重试）", m);
                    free(model_out);
                    break; /* 调用失败（网络/配置）不重试 */
                } else {
                    char* cleaned = strip_code_fence(model_out);
                    if (!cleaned[0]) {
                        snprintf(last_err, sizeof(last_err), "大模型返回内容为空，已返回基础时间线");
                    } else {
                        cJSON* parsed = parse_model_json(cleaned);
                        if (!parsed) {
                            char snip[120];
                            clip_utf8(snip, sizeof(snip), cleaned, 90);
                            snprintf(last_err, sizeof(last_err),
                                     "大模型返回内容不是合法 JSON 对象（可能被截断或格式不符），已返回基础时间线；返回摘要：%s",
                                     snip[0] ? snip : "（空）");
                        } else {
                            cJSON* sane = sanitize_ai(parsed, tl->items, tl->n_items);
                            cJSON_Delete(parsed);
                            if (!sane) {
                                snprintf(last_err, sizeof(last_err),
                                         "大模型返回 JSON 缺少有效内容（summary/phases/anomalies/key_moments 均为空或无有效真实引用），已返回基础时间线");
                            } else {
                                ai_obj = sane;
                                ai_enhanced = 1;
                            }
                        }
                    }
                }
                free(model_out);
            }
            if (!ai_enhanced) snprintf(ai_error, sizeof(ai_error), "%s", last_err[0] ? last_err : "大模型增强失败，已返回基础时间线");
        }
    }

    /* 4) 组装输出 */
    {
        cJSON* out = cJSON_CreateObject();
        cJSON* items = cJSON_CreateArray();
        cJSON* undated = cJSON_CreateArray();
        cJSON* counts = cJSON_CreateObject();
        cJSON* trange = cJSON_CreateObject();
        if (!out || !items || !undated || !counts || !trange) {
            if (out) cJSON_Delete(out);
            if (items) cJSON_Delete(items);
            if (undated) cJSON_Delete(undated);
            if (counts) cJSON_Delete(counts);
            if (trange) cJSON_Delete(trange);
        } else {
            int cnts[N_SOURCES];
            for (i = 0; i < N_SOURCES; i++) cnts[i] = 0;
            for (i = 0; i < tl->n_items; i++) {
                int s;
                add_item_json(items, &tl->items[i], 1);
                for (s = 0; s < N_SOURCES; s++) {
                    if (strcmp(tl->items[i].source_type, SOURCE_ORDER[s]) == 0) { cnts[s]++; break; }
                }
                if (s == N_SOURCES) cnts[N_SOURCES - 1]++;
            }
            for (i = 0; i < tl->n_undated; i++) {
                int s;
                add_item_json(undated, &tl->undated[i], 0);
                for (s = 0; s < N_SOURCES; s++) {
                    if (strcmp(tl->undated[i].source_type, SOURCE_ORDER[s]) == 0) { cnts[s]++; break; }
                }
                if (s == N_SOURCES) cnts[N_SOURCES - 1]++;
            }
            for (i = 0; i < N_SOURCES; i++) {
                if (cnts[i] > 0) cJSON_AddNumberToObject(counts, SOURCE_ORDER[i], cnts[i]);
            }
            if (tl->n_items > 0) {
                cJSON_AddStringToObject(trange, "start", tl->items[0].ts);
                cJSON_AddStringToObject(trange, "end", tl->items[tl->n_items - 1].ts);
            } else {
                cJSON_AddNullToObject(trange, "start");
                cJSON_AddNullToObject(trange, "end");
            }

            cJSON_AddBoolToObject(out, "ok", 1);
            cJSON_AddStringToObject(out, "tool", "timeline_build");
            cJSON_AddStringToObject(out, "case_id", actual_case[0] ? actual_case : case_in);
            cJSON_AddNumberToObject(out, "count", tl->n_items + tl->n_undated);
            cJSON_AddNumberToObject(out, "count_dated", tl->n_items);
            cJSON_AddNumberToObject(out, "count_undated", tl->n_undated);
            cJSON_AddItemToObject(out, "items", items);
            cJSON_AddItemToObject(out, "undated", undated);
            cJSON_AddItemToObject(out, "counts_by_source", counts);
            cJSON_AddItemToObject(out, "time_range", trange);
            cJSON_AddBoolToObject(out, "ai_enhanced", ai_enhanced ? 1 : 0);
            if (ai_obj) cJSON_AddItemToObject(out, "ai", ai_obj);
            else cJSON_AddNullToObject(out, "ai");
            cJSON_AddStringToObject(out, "ai_error", ai_error);
            cJSON_AddBoolToObject(out, "requires_human_review", 1);
            if (ai_enhanced) ai_obj = NULL; /* 所有权已转移 */
            result = cJSON_PrintUnformatted(out);
            cJSON_Delete(out);
        }
    }

    if (ai_obj) cJSON_Delete(ai_obj);
    free(tl->items);
    free(tl->undated);
    free(tl);
    cJSON_Delete(root);
    if (!result)
        return err_json("NO_DATA", "时间线结果序列化失败（内存不足）", err, err_cap);
    return result;
}
