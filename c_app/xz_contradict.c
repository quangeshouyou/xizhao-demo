/* xz_contradict.c - 犀照「口供/陈述矛盾矩阵」（只读 DB 汇总真实陈述来源 + 大模型逐点对齐 + 原文反幻觉校验）
 *
 * 建议 HTTP 接入（主线程 agent_api.c）：POST /testimony/contradict -> XzContradict（只读计算，可 viewer 放行）
 * 入口：char* XzContradict(const char* req_json, char* err, int err_cap);
 * 详细契约见 xz_contradict.h。
 *
 * 流程：
 *   1) 解析请求（case_id/source_types/limit/options/statements）。
 *   2) 先纳入请求内手动 statements（statement:<id>），再只读扫描该案件真实 SQLite 来源
 *      （DbLock + S.prepare_v2；绝不写库）：
 *        transcript:<session> = inquiry_sessions + inquiry_segments
 *        interview:<meeting>  = meetings + utterances
 *        document:<id>        = documents.content（正文）
 *        clue:<id>            = inquiry_clues（PRAGMA 自适应列）
 *        event:<seq>          = case_events（仅陈述性关键词事件）
 *      每条正文截断到 max_source_bytes（默认 1500 字节），总正文预算 16000 字节，候选数上限 limit（默认 40）。
 *      不读取 app_settings/users/auth_sessions 等密钥/敏感表。
 *   3) 调用 AiJsonSimpleRoleMax("chat", case_id, sys, user, 4096, out, 64KB, ...)；
 *      若返回非 JSON 或事实点全部未通过反幻觉校验，则用更紧凑提示 + max_tokens=8192 重试 1 次。
 *   4) C 侧强制校验：source_id 逐字命中候选池；quote 必须在对应来源 text 中逐字连续出现（strstr）；
 *      无效说法丢弃，无有效说法的事实点整条丢弃；refs 仅保留候选池 source_id；
 *      citations 由保留说法顺序去重回填真实来源元信息；requires_human_review=true。
 *   5) 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR / NO_INPUT / CASE_NOT_FOUND / DB_ERROR。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_contradict.h"

#define MODEL_OUT_CAP        (64 * 1024)
#define MSG_CAP              1024
#define MAX_SRC              64
#define MAX_MANUAL           24
#define SRC_DEFAULT_BYTES    1500
#define SRC_MIN_BYTES        200
#define SRC_MAX_BYTES        4500
#define TOTAL_SRC_BUDGET     16000
#define DEFAULT_FACT_MAX     12
#define FACT_MAX_LIMIT       20
#define MAX_STMTS_PER_FACT   12
#define MAX_REFS_PER_FACT    8
#define SRC_TEXT_CAP         4608

typedef struct {
    char source_id[96];
    char type[16];
    char title[160];
    char time_s[64];
    char text[SRC_TEXT_CAP];
} Source;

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
    cJSON_AddStringToObject(r, "tool", "testimony_contradict");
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

/* 去除首尾空白，UTF-8 安全截断到 max_bytes；返回 1 表示结果非空 */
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

static void lower_ascii(const char* src, char* dst, int cap) {
    int i = 0;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = '\0'; return; }
    while (src[i] && i < cap - 1) {
        char c = src[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        dst[i] = c;
        i++;
    }
    dst[i] = '\0';
}

/* ================= 来源候选池 ================= */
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

static int find_source(const Source* srcs, int n, const char* id) {
    int i;
    if (!srcs || !id || !id[0]) return -1;
    for (i = 0; i < n; i++) {
        if (strcmp(srcs[i].source_id, id) == 0) return i;
    }
    return -1;
}

/* 追加来源：返回 1 成功 / 0 跳过（重复、空文本或空 id）/ -1 达到数量或预算上限 */
static int source_add(Source* srcs, int* n, int max, int* used, int budget,
                      const char* id, const char* type, const char* title,
                      const char* time_s, const char* text, int text_cap) {
    char idbuf[96], tbuf[160], tmbuf[64];
    const char* typ;
    int remain, overhead, cap, i;
    if (!srcs || !n || !used || *n >= max || *n >= MAX_SRC) return -1;
    if (!id || !id[0] || !text) return 0;
    if (!trim_copy(idbuf, sizeof(idbuf), id, 84)) return 0;
    for (i = 0; i < *n; i++) {
        if (strcmp(srcs[i].source_id, idbuf) == 0) return 0;
    }
    typ = (type && type[0]) ? type : "source";
    if (!trim_copy(tbuf, sizeof(tbuf), title, 140)) snprintf(tbuf, sizeof(tbuf), "%s", typ);
    tmbuf[0] = '\0';
    if (time_s && time_s[0]) trim_copy(tmbuf, sizeof(tmbuf), time_s, 56);
    remain = budget - *used;
    overhead = 96 + (int)strlen(idbuf) + (int)strlen(typ) + (int)strlen(tbuf) + (int)strlen(tmbuf);
    if (remain - overhead < 120) {
        if (remain - overhead < 0) return -1;
        if (remain < 160) return -1;
    }
    cap = text_cap;
    if (cap > remain - overhead) cap = remain - overhead;
    if (cap < 120) return -1;
    if (cap > SRC_TEXT_CAP - 1) cap = SRC_TEXT_CAP - 1;
    memset(&srcs[*n], 0, sizeof(srcs[*n]));
    snprintf(srcs[*n].source_id, sizeof(srcs[*n].source_id), "%s", idbuf);
    snprintf(srcs[*n].type, sizeof(srcs[*n].type), "%s", typ);
    snprintf(srcs[*n].title, sizeof(srcs[*n].title), "%s", tbuf);
    snprintf(srcs[*n].time_s, sizeof(srcs[*n].time_s), "%s", tmbuf);
    clip_utf8(srcs[*n].text, sizeof(srcs[*n].text), text, (size_t)cap);
    if (!srcs[*n].text[0]) return 0;
    (*n)++;
    *used += overhead + (int)strlen(srcs[*n].text);
    return 1;
}

static void app_line(char* buf, size_t cap, const char* who, const char* line) {
    sappend(buf, cap, (who && who[0]) ? who : "说话人");
    sappend(buf, cap, "：");
    sappend(buf, cap, line ? line : "");
    sappend(buf, cap, "\n");
}

static int contains_any(const char* s, const char* const* keys, int cnt) {
    int i;
    if (!s || !s[0]) return 0;
    for (i = 0; i < cnt; i++) {
        if (keys[i] && keys[i][0] && strstr(s, keys[i]) != NULL) return 1;
    }
    return 0;
}

/* 解析案件：返回 1 找到 / 0 未找到 / -1 DB 未就绪 / -2 DB 查询异常 */
static int resolve_case(const char* case_in, char* out_id, int cap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (out_id && cap > 0) out_id[0] = '\0';
    if (!g_db) return -1;
    DbLock();
    if (!table_exists_locked("cases")) { DbUnlock(); return 0; }
    if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, case_in, -1, SQLITE_TRANSIENT);
        {
            int sr = S.step(st);
            if (sr == SQLITE_ROW) {
                const char* id = txt_col(st, 0);
                if (id && id[0]) {
                    if (out_id && cap > 0) snprintf(out_id, (size_t)cap, "%s", id);
                    found = 1;
                }
            } else if (sr != SQLITE_DONE) {
                S.finalize(st);
                DbUnlock();
                return -2;
            }
        }
        S.finalize(st);
        DbUnlock();
        return found;
    }
    DbUnlock();
    return -2;
}

/* 只读扫描 DB 来源并追加到候选池（want: 0 transcript,1 interview,2 document,3 clue,4 event） */
static void build_db_sources(const char* case_id, const int* want, Source* srcs, int* n,
                             int max, int* used, int budget, int text_cap) {
    sqlite3_stmt* st = NULL;
    if (!g_db || !case_id || !case_id[0] || !srcs || !n || !used) return;

    DbLock();

    /* 1) transcript：询问实时转写会话（inquiry_sessions + inquiry_segments） */
    if (want[0] && table_exists_locked("inquiry_sessions") && col_exists_locked("inquiry_sessions", "case_id")) {
        int has_seg = table_exists_locked("inquiry_segments");
        st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(started_at,''), COALESCE(created_at,'') "
            "FROM inquiry_sessions WHERE case_id=? ORDER BY COALESCE(created_at,'') DESC, rowid DESC LIMIT 16",
            -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* sid = txt_col(st, 0);
                const char* title = txt_col(st, 1);
                const char* started = txt_col(st, 2);
                const char* created = txt_col(st, 3);
                char raw[12000], ref[128], tbuf[160];
                sqlite3_stmt* st2 = NULL;
                int has_any = 0, ar;
                if (!sid[0]) continue;
                if (*n >= max || budget - *used < 200) break;
                raw[0] = '\0';
                if (has_seg && S.prepare_v2(g_db,
                    "SELECT COALESCE(speaker,''), COALESCE(text,'') FROM inquiry_segments "
                    "WHERE session_id=? ORDER BY seq ASC, id ASC LIMIT 200", -1, &st2, NULL) == SQLITE_OK) {
                    S.bind_text(st2, 1, sid, -1, SQLITE_TRANSIENT);
                    while (S.step(st2) == SQLITE_ROW) {
                        const char* sp = txt_col(st2, 0);
                        const char* tx = txt_col(st2, 1);
                        if (!tx[0]) continue;
                        app_line(raw, sizeof(raw), sp[0] ? sp : "说话人", tx);
                        has_any = 1;
                        if (strlen(raw) > sizeof(raw) - 300) break;
                    }
                    S.finalize(st2);
                }
                if (!has_any) continue;
                snprintf(ref, sizeof(ref), "transcript:%s", sid);
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "询问转写");
                ar = source_add(srcs, n, max, used, budget, ref, "transcript", tbuf,
                                started[0] ? started : created, raw, text_cap);
                if (ar < 0) break;
            }
            S.finalize(st);
        }
    }

    /* 2) interview：讯问/会议发言转写（meetings + utterances） */
    if (want[1] && table_exists_locked("meetings") && table_exists_locked("utterances") &&
        col_exists_locked("meetings", "case_id")) {
        st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(title,''), COALESCE(created_at,'') FROM meetings WHERE case_id=? "
            "ORDER BY COALESCE(created_at,'') DESC, rowid DESC LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* mid = txt_col(st, 0);
                const char* title = txt_col(st, 1);
                const char* created = txt_col(st, 2);
                char raw[12000], ref[128], tbuf[160];
                sqlite3_stmt* st2 = NULL;
                int has_any = 0, ar;
                if (!mid[0]) continue;
                if (*n >= max || budget - *used < 200) break;
                raw[0] = '\0';
                if (S.prepare_v2(g_db,
                    "SELECT COALESCE(speaker,0), COALESCE(text,'') FROM utterances "
                    "WHERE meeting_id=? ORDER BY rowid ASC LIMIT 300", -1, &st2, NULL) == SQLITE_OK) {
                    S.bind_text(st2, 1, mid, -1, SQLITE_TRANSIENT);
                    while (S.step(st2) == SQLITE_ROW) {
                        const char* tx = txt_col(st2, 1);
                        char spk[32];
                        if (!tx[0]) continue;
                        snprintf(spk, sizeof(spk), "发言人%d", (int)S.column_int(st2, 0));
                        app_line(raw, sizeof(raw), spk, tx);
                        has_any = 1;
                        if (strlen(raw) > sizeof(raw) - 300) break;
                    }
                    S.finalize(st2);
                }
                if (!has_any) continue;
                snprintf(ref, sizeof(ref), "interview:%s", mid);
                snprintf(tbuf, sizeof(tbuf), "%s", title[0] ? title : "讯问转写");
                ar = source_add(srcs, n, max, used, budget, ref, "interview", tbuf, created, raw, text_cap);
                if (ar < 0) break;
            }
            S.finalize(st);
        }
    }

    /* 3) document：文书/笔录/情况说明正文 */
    if (want[2] && table_exists_locked("documents") && col_exists_locked("documents", "case_id")) {
        int added = 0;
        st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT id, COALESCE(type,''), COALESCE(title,''), COALESCE(content,''), COALESCE(created_at,'') "
            "FROM documents WHERE case_id=? AND COALESCE(content,'')<>'' "
            "ORDER BY COALESCE(created_at,'') DESC, id DESC LIMIT 24", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 12) {
                const char* id = txt_col(st, 0);
                const char* typ = txt_col(st, 1);
                const char* title = txt_col(st, 2);
                const char* content = txt_col(st, 3);
                const char* created = txt_col(st, 4);
                char ref[128], tbuf[160], chk[32];
                int ar;
                if (!id[0] || !content[0]) continue;
                if (!trim_copy(chk, sizeof(chk), content, 24)) continue;
                snprintf(ref, sizeof(ref), "document:%s", id);
                if (title[0]) snprintf(tbuf, sizeof(tbuf), "%s", title);
                else if (typ[0]) snprintf(tbuf, sizeof(tbuf), "%s", typ);
                else snprintf(tbuf, sizeof(tbuf), "文书");
                ar = source_add(srcs, n, max, used, budget, ref, "document", tbuf, created, content, text_cap);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
        }
    }

    /* 4) clue：inquiry_clues（列不固定，PRAGMA 自适应） */
    if (want[3] && table_exists_locked("inquiry_clues") && col_exists_locked("inquiry_clues", "case_id")) {
        static const char* const label_names[] = { "label", "title", "name", "kind", "content", "payload" };
        static const char* const mod_names[] = { "modality", "kind", "source" };
        const char* lcol = pick_col_locked("inquiry_clues", label_names, (int)(sizeof(label_names) / sizeof(label_names[0])));
        const char* mcol = pick_col_locked("inquiry_clues", mod_names, (int)(sizeof(mod_names) / sizeof(mod_names[0])));
        const char* kcol = col_exists_locked("inquiry_clues", "kind") ? "kind" : NULL;
        const char* pcol = col_exists_locked("inquiry_clues", "payload") ? "payload" : NULL;
        const char* tcol = col_exists_locked("inquiry_clues", "ts") ? "ts" :
                           (col_exists_locked("inquiry_clues", "created_at") ? "created_at" : NULL);
        char sql[1024], id_expr[96], l_expr[128], m_expr[128], k_expr[128], p_expr[128], t_expr[128];
        if (col_exists_locked("inquiry_clues", "id"))
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(id AS TEXT),'')");
        else
            snprintf(id_expr, sizeof(id_expr), "COALESCE(CAST(rowid AS TEXT),'')");
        if (lcol) snprintf(l_expr, sizeof(l_expr), "COALESCE(CAST(%s AS TEXT),'')", lcol);
        else snprintf(l_expr, sizeof(l_expr), "''");
        if (mcol) snprintf(m_expr, sizeof(m_expr), "COALESCE(CAST(%s AS TEXT),'')", mcol);
        else snprintf(m_expr, sizeof(m_expr), "''");
        if (kcol) snprintf(k_expr, sizeof(k_expr), "COALESCE(CAST(%s AS TEXT),'')", kcol);
        else snprintf(k_expr, sizeof(k_expr), "''");
        if (pcol) snprintf(p_expr, sizeof(p_expr), "COALESCE(CAST(%s AS TEXT),'')", pcol);
        else snprintf(p_expr, sizeof(p_expr), "''");
        if (tcol) snprintf(t_expr, sizeof(t_expr), "COALESCE(CAST(%s AS TEXT),'')", tcol);
        else snprintf(t_expr, sizeof(t_expr), "''");
        if (!tcol) {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? ORDER BY rowid DESC LIMIT 16",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr);
        } else {
            snprintf(sql, sizeof(sql),
                     "SELECT %s, %s, %s, %s, %s, %s FROM inquiry_clues WHERE case_id=? "
                     "ORDER BY %s DESC, rowid DESC LIMIT 16",
                     id_expr, l_expr, m_expr, k_expr, p_expr, t_expr, t_expr);
        }
        st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int added = 0;
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 8) {
                const char* id = txt_col(st, 0);
                const char* label = txt_col(st, 1);
                const char* kind = txt_col(st, 3);
                const char* payload = txt_col(st, 4);
                const char* ts = txt_col(st, 5);
                char ref[128], tbuf[160];
                const char* body;
                int ar;
                if (!id[0]) continue;
                body = payload[0] ? payload : label;
                if (!body[0]) continue;
                snprintf(ref, sizeof(ref), "clue:%s", id);
                if (label[0]) snprintf(tbuf, sizeof(tbuf), "%s", label);
                else if (kind[0]) snprintf(tbuf, sizeof(tbuf), "%s", kind);
                else snprintf(tbuf, sizeof(tbuf), "询问线索");
                ar = source_add(srcs, n, max, used, budget, ref, "clue", tbuf, ts, body, text_cap);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
        }
    }

    /* 5) event：仅陈述性事件（关键词命中） */
    if (want[4] && table_exists_locked("case_events") && col_exists_locked("case_events", "case_id")) {
        static const char* const EV_KEYS[] = { "陈述", "口供", "讯问", "询问", "笔录", "证言",
                                               "供述", "辩解", "目击", "举报", "报警", "报案" };
        int added = 0;
        st = NULL;
        if (S.prepare_v2(g_db,
            "SELECT seq, COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') FROM case_events "
            "WHERE case_id=? AND COALESCE(detail,'')<>'' ORDER BY seq DESC LIMIT 60", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && added < 6) {
                const char* kind = txt_col(st, 1);
                const char* detail = txt_col(st, 2);
                const char* at = txt_col(st, 3);
                char raw[2400], ref[96], tbuf[160];
                int ar;
                if (!contains_any(kind, EV_KEYS, (int)(sizeof(EV_KEYS) / sizeof(EV_KEYS[0]))) &&
                    !contains_any(detail, EV_KEYS, (int)(sizeof(EV_KEYS) / sizeof(EV_KEYS[0]))))
                    continue;
                raw[0] = '\0';
                if (kind[0]) { sappend(raw, sizeof(raw), kind); sappend(raw, sizeof(raw), "："); }
                sappend(raw, sizeof(raw), detail);
                snprintf(ref, sizeof(ref), "event:%d", (int)S.column_int64(st, 0));
                snprintf(tbuf, sizeof(tbuf), "%s", kind[0] ? kind : "案件事件");
                ar = source_add(srcs, n, max, used, budget, ref, "event", tbuf, at, raw, text_cap);
                if (ar < 0) break;
                if (ar == 1) added++;
            }
            S.finalize(st);
        }
    }

    DbUnlock();
}

/* ================= 提示词 ================= */
static const char* const SYS_PROMPT =
    "你是「犀照」口供/陈述矛盾矩阵分析助手（仅作办案辅助，须人工复核）。\n"
    "你会收到 sources 数组，每项含 source_id、type（transcript/interview/document/clue/event/statement）、"
    "title、time（可空）、text（该来源的原文，已截断）。\n"
    "任务：从各来源中抽取可核对的事实点（人物、时间、地点、金额、行为、物品、车牌、手机号、数量等），"
    "按主题对齐各来源的说法，判断每个事实点的状态：\n"
    "- consistent：多个来源说法一致；\n"
    "- contradiction：来源之间存在实质矛盾（如时间、金额、人物、地点、行为不同）；\n"
    "- single_source：只有一个来源提及；\n"
    "- unclear：表述模糊或无法判断。\n"
    "\n"
    "输出要求（必须严格遵守）：\n"
    "- 只输出一个严格 JSON 对象，紧凑单行，不要 Markdown 代码块，不要任何分析/思考/英文解释，必须直接以 { 开头。\n"
    "- schema："
    "{\"facts\":[{\"topic\":\"事实点（如：案发时间）\","
    "\"statements\":[{\"source_id\":\"来源id\",\"quote\":\"原文摘录\",\"value\":\"该来源的说法\"}],"
    "\"status\":\"consistent|contradiction|single_source|unclear\","
    "\"severity\":\"high|medium|low\",\"explanation\":\"差异说明\",\"refs\":[\"source_id\"]}],"
    "\"summary\":\"总体判断\"}\n"
    "\n"
    "护栏（违反即无效）：\n"
    "- 只能依据 sources 中的原文，不得编造任何事实、人物、时间、金额、物品或来源。\n"
    "- source_id 必须逐字复制 sources 中出现的 source_id，严禁编造或改写 source_id。\n"
    "- quote 必须是该 source_id 对应 text 中逐字连续出现的原文片段（不超过60字，不要改写、不要省略号、不要拼接两句）。\n"
    "- refs 只能填写本事实点涉及来源的 source_id（逐字复制）；每个事实点至少 1 个。\n"
    "- status=contradiction 时至少列出两个来源的不同说法；只有一个来源提及用 single_source。\n"
    "- 最多 12 个事实点；每事实点 statements 最多 6 条；没有可对齐的事实就如实返回空 facts 数组和 summary。\n"
    "- 不作定罪、量刑、测谎或真伪判断，只客观列出说法差异；summary 不超过 120 字。\n"
    "- 除 source_id、status、severity 与 JSON 字段名外全部用中文。\n";

static const char* const SYS_COMPACT_NOTE =
    "\n【重试紧凑模式】上次输出被截断或未能通过校验：事实点最多 6 个，每条 quote 不超过 35 字，"
    "务必输出完整闭合的单个 JSON 对象，不要输出任何多余字符。\n";

static char* build_user_prompt(const char* case_id, const Source* srcs, int n, int text_bytes, int budget) {
    cJSON* u = cJSON_CreateObject();
    cJSON* arr;
    char* s;
    int i, used = 0;
    if (!u) return NULL;
    cJSON_AddStringToObject(u, "case_id", case_id ? case_id : "");
    arr = cJSON_CreateArray();
    if (!arr) { cJSON_Delete(u); return NULL; }
    cJSON_AddItemToObject(u, "sources", arr);
    for (i = 0; i < n; i++) {
        cJSON* o;
        char tb[SRC_TEXT_CAP];
        int cost;
        if (text_bytes < SRC_TEXT_CAP - 1) clip_utf8(tb, sizeof(tb), srcs[i].text, (size_t)text_bytes);
        else snprintf(tb, sizeof(tb), "%s", srcs[i].text);
        cost = 64 + (int)strlen(srcs[i].source_id) + (int)strlen(srcs[i].title) +
               (int)strlen(srcs[i].time_s) + (int)strlen(tb);
        if (used > 0 && used + cost > budget) break;
        o = cJSON_CreateObject();
        if (!o) continue;
        cJSON_AddStringToObject(o, "source_id", srcs[i].source_id);
        cJSON_AddStringToObject(o, "type", srcs[i].type);
        cJSON_AddStringToObject(o, "title", srcs[i].title);
        if (srcs[i].time_s[0]) cJSON_AddStringToObject(o, "time", srcs[i].time_s);
        cJSON_AddStringToObject(o, "text", tb);
        cJSON_AddItemToArray(arr, o);
        used += cost;
    }
    s = cJSON_PrintUnformatted(u);
    cJSON_Delete(u);
    return s;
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

static void cite_note(int idx, int* cite_used, int* cite_order, int* cite_n) {
    if (idx < 0 || idx >= MAX_SRC) return;
    if (cite_used[idx]) return;
    cite_used[idx] = 1;
    if (*cite_n < MAX_SRC) cite_order[(*cite_n)++] = idx;
}

/* 校验并组装成功响应；返回 NULL 表示模型内容不可用（无有效事实且无 summary，或原始 facts 非空但全部被丢弃） */
static char* build_response(const char* case_id, const Source* srcs, int n, cJSON* model,
                            int max_facts, int* out_raw_facts) {
    cJSON* out = NULL;
    cJSON* contra = NULL;
    cJSON* consist = NULL;
    cJSON* singles = NULL;
    cJSON* cits = NULL;
    cJSON* jfacts = obj_get(model, "facts");
    int raw = (jfacts && cJSON_IsArray(jfacts)) ? cJSON_GetArraySize(jfacts) : 0;
    int accepted = 0, stmt_total = 0, i;
    int cite_used[MAX_SRC];
    int cite_order[MAX_SRC];
    int cite_n = 0;
    char summary[1200];
    char* result = NULL;

    if (out_raw_facts) *out_raw_facts = raw;
    if (max_facts < 1) max_facts = 1;
    if (max_facts > FACT_MAX_LIMIT) max_facts = FACT_MAX_LIMIT;
    memset(cite_used, 0, sizeof(cite_used));
    summary[0] = '\0';
    trim_copy(summary, sizeof(summary), jstr(model, "summary"), 720);

    contra = cJSON_CreateArray();
    consist = cJSON_CreateArray();
    singles = cJSON_CreateArray();
    cits = cJSON_CreateArray();
    out = cJSON_CreateObject();
    if (!contra || !consist || !singles || !cits || !out) goto cleanup;

    for (i = 0; i < raw && accepted < max_facts; i++) {
        cJSON* f = cJSON_GetArrayItem(jfacts, i);
        cJSON* jstmts;
        cJSON* st_arr = NULL;
        cJSON* refs_out = NULL;
        cJSON* fo = NULL;
        char topic[400], status[32], sev[16], expl[900];
        const char* raw_status;
        int sc, k, kept = 0;
        if (!f || !cJSON_IsObject(f)) continue;
        if (!trim_copy(topic, sizeof(topic), jstr(f, "topic"), 240)) continue;
        st_arr = cJSON_CreateArray();
        if (!st_arr) continue;
        jstmts = obj_get(f, "statements");
        sc = (jstmts && cJSON_IsArray(jstmts)) ? cJSON_GetArraySize(jstmts) : 0;
        for (k = 0; k < sc && kept < MAX_STMTS_PER_FACT; k++) {
            cJSON* stj = cJSON_GetArrayItem(jstmts, k);
            char sid[128], quote[700], val[500];
            int idx, d, dup = 0, cur;
            if (!stj || !cJSON_IsObject(stj)) continue;
            if (!trim_copy(sid, sizeof(sid), jstr(stj, "source_id"), 120)) continue;
            idx = find_source(srcs, n, sid);
            if (idx < 0) continue; /* 编造/改写 source_id：丢弃该说法 */
            if (!trim_copy(quote, sizeof(quote), jstr(stj, "quote"), 600)) continue;
            if (!strstr(srcs[idx].text, quote)) continue; /* 原文中找不到 quote：丢弃 */
            if (!trim_copy(val, sizeof(val), jstr(stj, "value"), 360)) snprintf(val, sizeof(val), "%s", quote);
            cur = cJSON_GetArraySize(st_arr);
            for (d = 0; d < cur; d++) {
                cJSON* ex = cJSON_GetArrayItem(st_arr, d);
                if (ex && strcmp(jstr(ex, "source_id"), srcs[idx].source_id) == 0 &&
                    strcmp(jstr(ex, "quote"), quote) == 0) { dup = 1; break; }
            }
            if (dup) continue;
            {
                cJSON* so = cJSON_CreateObject();
                if (!so) continue;
                cJSON_AddStringToObject(so, "source_id", srcs[idx].source_id);
                cJSON_AddStringToObject(so, "quote", quote);
                cJSON_AddStringToObject(so, "value", val);
                cJSON_AddItemToArray(st_arr, so);
                kept++;
            }
        }
        if (kept == 0) { cJSON_Delete(st_arr); continue; }

        raw_status = jstr(f, "status");
        lower_ascii(raw_status, status, (int)sizeof(status));
        if (strcmp(status, "consistent") && strcmp(status, "contradiction") &&
            strcmp(status, "single_source") && strcmp(status, "unclear"))
            snprintf(status, sizeof(status), "unclear");
        if (kept <= 1 && (strcmp(status, "consistent") == 0 || strcmp(status, "contradiction") == 0))
            snprintf(status, sizeof(status), "single_source");
        lower_ascii(jstr(f, "severity"), sev, (int)sizeof(sev));
        if (strcmp(sev, "high") && strcmp(sev, "medium") && strcmp(sev, "low")) {
            if (strcmp(status, "contradiction") == 0) snprintf(sev, sizeof(sev), "medium");
            else snprintf(sev, sizeof(sev), "low");
        }
        if (strcmp(status, "contradiction") != 0) snprintf(sev, sizeof(sev), "low");
        trim_copy(expl, sizeof(expl), jstr(f, "explanation"), 600);

        refs_out = cJSON_CreateArray();
        if (!refs_out) { cJSON_Delete(st_arr); continue; }
        {
            cJSON* jr = obj_get(f, "refs");
            int rc = (jr && cJSON_IsArray(jr)) ? cJSON_GetArraySize(jr) : 0;
            int rn = 0, r;
            for (r = 0; r < rc && rn < MAX_REFS_PER_FACT; r++) {
                cJSON* rv = cJSON_GetArrayItem(jr, r);
                const char* rs = NULL;
                char rb[128];
                int ridx, d, dup = 0;
                if (cJSON_IsString(rv) && rv->valuestring) rs = rv->valuestring;
                else if (cJSON_IsObject(rv)) rs = jstr(rv, "source_id");
                if (!rs || !rs[0]) continue;
                if (!trim_copy(rb, sizeof(rb), rs, 120)) continue;
                ridx = find_source(srcs, n, rb);
                if (ridx < 0) continue; /* 编造 ref：丢弃 */
                for (d = 0; d < rn; d++) {
                    cJSON* ex = cJSON_GetArrayItem(refs_out, d);
                    if (ex && ex->valuestring && strcmp(ex->valuestring, srcs[ridx].source_id) == 0) { dup = 1; break; }
                }
                if (dup) continue;
                {
                    cJSON* rs2 = cJSON_CreateString(srcs[ridx].source_id);
                    if (rs2) { cJSON_AddItemToArray(refs_out, rs2); rn++; }
                }
            }
            if (rn == 0) {
                int d;
                for (d = 0; d < kept && rn < MAX_REFS_PER_FACT; d++) {
                    cJSON* ex = cJSON_GetArrayItem(st_arr, d);
                    const char* sid = jstr(ex, "source_id");
                    int e, dup = 0;
                    if (!sid[0]) continue;
                    for (e = 0; e < rn; e++) {
                        cJSON* rv = cJSON_GetArrayItem(refs_out, e);
                        if (rv && rv->valuestring && strcmp(rv->valuestring, sid) == 0) { dup = 1; break; }
                    }
                    if (dup) continue;
                    {
                        cJSON* rs2 = cJSON_CreateString(sid);
                        if (rs2) { cJSON_AddItemToArray(refs_out, rs2); rn++; }
                    }
                }
            }
        }

        fo = cJSON_CreateObject();
        if (!fo) { cJSON_Delete(st_arr); cJSON_Delete(refs_out); continue; }
        cJSON_AddStringToObject(fo, "topic", topic);
        cJSON_AddItemToObject(fo, "statements", st_arr);
        cJSON_AddStringToObject(fo, "status", status);
        cJSON_AddStringToObject(fo, "severity", sev);
        cJSON_AddStringToObject(fo, "explanation", expl);
        cJSON_AddItemToObject(fo, "refs", refs_out);

        {
            int d, cur = cJSON_GetArraySize(st_arr);
            for (d = 0; d < cur; d++) {
                cJSON* ex = cJSON_GetArrayItem(st_arr, d);
                int idx = find_source(srcs, n, jstr(ex, "source_id"));
                cite_note(idx, cite_used, cite_order, &cite_n);
            }
        }
        stmt_total += kept;
        accepted++;
        {
            cJSON* dup_sub = cJSON_Duplicate(fo, 1);
            if (dup_sub) {
                if (strcmp(status, "contradiction") == 0) cJSON_AddItemToArray(contra, dup_sub);
                else if (strcmp(status, "consistent") == 0) cJSON_AddItemToArray(consist, dup_sub);
                else cJSON_AddItemToArray(singles, dup_sub);
            }
        }
        cJSON_Delete(fo);
    }

    /* 原始 facts 非空但全部被丢弃 -> 视为无效（触发紧凑重试 / LLM_INVALID_JSON） */
    if (raw > 0 && accepted == 0) goto cleanup;
    if (accepted == 0 && !summary[0]) goto cleanup;

    for (i = 0; i < cite_n; i++) {
        int idx = cite_order[i];
        cJSON* c;
        char snip[400];
        if (idx < 0 || idx >= n) continue;
        c = cJSON_CreateObject();
        if (!c) continue;
        cJSON_AddStringToObject(c, "ref_id", srcs[idx].source_id);
        cJSON_AddStringToObject(c, "type", srcs[idx].type);
        cJSON_AddStringToObject(c, "title", srcs[idx].title);
        clip_utf8(snip, sizeof(snip), srcs[idx].text, 300);
        cJSON_AddStringToObject(c, "snippet", snip);
        cJSON_AddItemToArray(cits, c);
    }

    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "tool", "testimony_contradict");
    cJSON_AddStringToObject(out, "case_id", case_id ? case_id : "");
    cJSON_AddNumberToObject(out, "source_count", n);
    cJSON_AddNumberToObject(out, "statement_count", stmt_total);
    cJSON_AddNumberToObject(out, "fact_count", accepted);
    cJSON_AddItemToObject(out, "contradictions", contra); contra = NULL;
    cJSON_AddItemToObject(out, "consistents", consist); consist = NULL;
    cJSON_AddItemToObject(out, "singles", singles); singles = NULL;
    cJSON_AddStringToObject(out, "summary", summary);
    cJSON_AddItemToObject(out, "citations", cits); cits = NULL;
    cJSON_AddNumberToObject(out, "candidate_count", n);
    cJSON_AddBoolToObject(out, "requires_human_review", 1);
    result = cJSON_PrintUnformatted(out);

cleanup:
    if (contra) cJSON_Delete(contra);
    if (consist) cJSON_Delete(consist);
    if (singles) cJSON_Delete(singles);
    if (cits) cJSON_Delete(cits);
    if (out) cJSON_Delete(out);
    return result;
}

/* ================= 入口 ================= */
char* XzContradict(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* jcase = NULL;
    cJSON* jsrc = NULL;
    cJSON* jlim = NULL;
    cJSON* jopt = NULL;
    cJSON* jstmts = NULL;
    char case_in[136] = "";
    char actual_case[136] = "";
    int want[5] = { 1, 1, 1, 1, 1 };
    int limit = 40, max_source_bytes = SRC_DEFAULT_BYTES, max_facts = DEFAULT_FACT_MAX;
    Source* srcs = NULL;
    int src_n = 0, used = 0;
    int i, resolve_rc = 0;
    char merr[512] = "";
    char msg[MSG_CAP];
    char* user_prompt = NULL;
    char* model_out = NULL;
    char* result = NULL;
    int attempt;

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

    /* source_types（可选） */
    jsrc = obj_get(root, "source_types");
    if (jsrc) {
        int cnt, any = 0, all = 0;
        int fw[5] = { 0, 0, 0, 0, 0 };
        if (!cJSON_IsArray(jsrc)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "source_types 必须是字符串数组", err, err_cap);
        }
        cnt = cJSON_GetArraySize(jsrc);
        for (i = 0; i < cnt; i++) {
            cJSON* it = cJSON_GetArrayItem(jsrc, i);
            char tok[32];
            if (!it || !cJSON_IsString(it) || !it->valuestring) {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "source_types 数组元素必须是字符串", err, err_cap);
            }
            lower_ascii(trim_ws(it->valuestring), tok, (int)sizeof(tok));
            any = 1;
            if (strcmp(tok, "all") == 0) all = 1;
            else if (strcmp(tok, "transcript") == 0) fw[0] = 1;
            else if (strcmp(tok, "interview") == 0) fw[1] = 1;
            else if (strcmp(tok, "document") == 0) fw[2] = 1;
            else if (strcmp(tok, "clue") == 0) fw[3] = 1;
            else if (strcmp(tok, "event") == 0) fw[4] = 1;
            else if (strcmp(tok, "statement") == 0 || strcmp(tok, "manual") == 0 || strcmp(tok, "none") == 0) {
                /* 仅手动陈述 / 不读 DB 来源 */
            } else {
                cJSON_Delete(root);
                return err_json("BAD_REQUEST", "source_types 含不支持的来源类型（仅支持 transcript/interview/document/clue/event/statement/manual/none/all）", err, err_cap);
            }
        }
        if (cnt > 0 && any) {
            if (all) { want[0] = want[1] = want[2] = want[3] = want[4] = 1; }
            else { for (i = 0; i < 5; i++) want[i] = fw[i]; }
        }
    }

    /* limit（可选） */
    jlim = obj_get(root, "limit");
    if (jlim) {
        if (!cJSON_IsNumber(jlim)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "limit 必须是数字", err, err_cap);
        }
        limit = (int)jlim->valuedouble;
        if (limit < 1) limit = 1;
        if (limit > MAX_SRC) limit = MAX_SRC;
    }

    /* options（可选） */
    jopt = obj_get(root, "options");
    if (jopt) {
        cJSON* v;
        if (!cJSON_IsObject(jopt)) {
            cJSON_Delete(root);
            return err_json("BAD_REQUEST", "options 必须是对象", err, err_cap);
        }
        v = obj_get(jopt, "max_source_bytes");
        if (v && cJSON_IsNumber(v)) {
            max_source_bytes = (int)v->valuedouble;
            if (max_source_bytes < SRC_MIN_BYTES) max_source_bytes = SRC_MIN_BYTES;
            if (max_source_bytes > SRC_MAX_BYTES) max_source_bytes = SRC_MAX_BYTES;
        }
        v = obj_get(jopt, "max_facts");
        if (v && cJSON_IsNumber(v)) {
            max_facts = (int)v->valuedouble;
            if (max_facts < 1) max_facts = 1;
            if (max_facts > FACT_MAX_LIMIT) max_facts = FACT_MAX_LIMIT;
        }
    }

    srcs = (Source*)calloc((size_t)MAX_SRC, sizeof(Source));
    if (!srcs) {
        cJSON_Delete(root);
        return err_json("DB_UNAVAILABLE", "内存不足，无法构建候选来源池", err, err_cap);
    }

    /* 1) 请求内手动 statements（优先纳入预算） */
    jstmts = obj_get(root, "statements");
    if (jstmts) {
        int sc;
        if (!cJSON_IsArray(jstmts)) {
            free(srcs); cJSON_Delete(root);
            return err_json("BAD_REQUEST", "statements 必须是数组（元素为 {id,speaker,text,time} 对象）", err, err_cap);
        }
        sc = cJSON_GetArraySize(jstmts);
        if (sc > MAX_MANUAL) sc = MAX_MANUAL;
        for (i = 0; i < sc; i++) {
            cJSON* it = cJSON_GetArrayItem(jstmts, i);
            const char* text = NULL;
            const char* id = "";
            const char* spk = "";
            const char* tm = "";
            char chk[32], idbuf[96], tbuf[200];
            if (cJSON_IsObject(it)) {
                text = jstr(it, "text");
                id = jstr(it, "id");
                spk = jstr(it, "speaker");
                tm = jstr(it, "time");
            } else if (cJSON_IsString(it) && it->valuestring) {
                text = it->valuestring;
            } else {
                continue;
            }
            if (!text || !text[0]) continue;
            if (!trim_copy(chk, sizeof(chk), text, 24)) continue;
            {
                int tries = 0;
                if (!trim_copy(idbuf, sizeof(idbuf), id, 80) || find_source(srcs, src_n, idbuf) >= 0) {
                    do {
                        snprintf(idbuf, sizeof(idbuf), "statement:%d", i + 1 + tries * 100);
                        tries++;
                    } while (find_source(srcs, src_n, idbuf) >= 0 && tries < 30);
                }
            }
            if (spk && spk[0]) trim_copy(tbuf, sizeof(tbuf), spk, 150);
            else snprintf(tbuf, sizeof(tbuf), "%s", idbuf);
            if (source_add(srcs, &src_n, limit, &used, TOTAL_SRC_BUDGET, idbuf, "statement",
                           tbuf, tm ? tm : "", text, max_source_bytes) < 0) break;
        }
    }

    /* 2) 只读 DB 来源（仅当需要且有数据库时） */
    if (want[0] || want[1] || want[2] || want[3] || want[4]) {
        if (!g_db) {
            if (src_n == 0) {
                free(srcs); cJSON_Delete(root);
                return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取本案陈述来源", err, err_cap);
            }
        } else {
            resolve_rc = resolve_case(case_in, actual_case, (int)sizeof(actual_case));
            if (resolve_rc == -1) {
                if (src_n == 0) {
                    free(srcs); cJSON_Delete(root);
                    return err_json("DB_UNAVAILABLE", "数据库未就绪：无法读取本案陈述来源", err, err_cap);
                }
            } else if (resolve_rc == -2) {
                free(srcs); cJSON_Delete(root);
                return err_json("DB_ERROR", "读取案件表失败：数据库查询异常", err, err_cap);
            } else if (resolve_rc == 0) {
                if (src_n == 0) {
                    free(srcs); cJSON_Delete(root);
                    snprintf(msg, sizeof(msg), "案件不存在：未在案件库中找到 case_id/案号 %s，且未提供 statements", case_in);
                    return err_json("CASE_NOT_FOUND", msg, err, err_cap);
                }
                snprintf(actual_case, sizeof(actual_case), "%s", case_in);
            } else {
                build_db_sources(actual_case, want, srcs, &src_n, limit, &used,
                                 TOTAL_SRC_BUDGET, max_source_bytes);
            }
        }
    }

    if (src_n <= 0) {
        free(srcs); cJSON_Delete(root);
        return err_json("NO_INPUT", "暂无可比对的口供/陈述候选：本案未找到询问/讯问转写、文书等来源，且未提供 statements", err, err_cap);
    }
    if (!actual_case[0]) snprintf(actual_case, sizeof(actual_case), "%s", case_in);

    /* 3) 模型配置检查：未配置直接透明失败，不降级编造 */
    if (!AiHasDeepSeek()) {
        snprintf(msg, sizeof(msg),
                 "大模型未配置：未配置 DeepSeek API Key（案件 %s），请在设置中配置大模型/DeepSeek 后重试。",
                 actual_case);
        free(srcs); cJSON_Delete(root);
        return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
    }

    model_out = (char*)malloc(MODEL_OUT_CAP);
    if (!model_out) {
        free(srcs); cJSON_Delete(root);
        return err_json("LLM_ERROR", "内存不足", err, err_cap);
    }

    /* 4) 大模型调用：第 1 次 4096 tokens；失败校验时紧凑提示 + 8192 重试 1 次 */
    for (attempt = 1; attempt <= 2; attempt++) {
        const char* sys = SYS_PROMPT;
        char* sys_compact = NULL;
        char* parsed_buf = NULL;
        cJSON* parsed = NULL;
        int rc, raw_facts = 0, prompt_bytes, prompt_budget;
        if (attempt == 2) {
            size_t sl = strlen(SYS_PROMPT) + strlen(SYS_COMPACT_NOTE) + 8;
            sys_compact = (char*)malloc(sl);
            if (sys_compact) {
                snprintf(sys_compact, sl, "%s%s", SYS_PROMPT, SYS_COMPACT_NOTE);
                sys = sys_compact;
            }
            prompt_bytes = 420;
            prompt_budget = 9000;
        } else {
            prompt_bytes = max_source_bytes;
            prompt_budget = 15000;
        }
        user_prompt = build_user_prompt(actual_case, srcs, src_n, prompt_bytes, prompt_budget);
        if (!user_prompt) {
            if (sys_compact) free(sys_compact);
            free(model_out); free(srcs); cJSON_Delete(root);
            return err_json("LLM_ERROR", "构造大模型请求失败（内存不足）", err, err_cap);
        }
        model_out[0] = '\0';
        merr[0] = '\0';
        rc = AiJsonSimpleRoleMax("chat", actual_case, sys, user_prompt,
                                 attempt == 1 ? 4096 : 8192, model_out, MODEL_OUT_CAP, merr, (int)sizeof(merr));
        free(user_prompt);
        user_prompt = NULL;
        if (sys_compact) free(sys_compact);
        if (!rc) {
            if (!AiHasDeepSeek() || strstr(merr, "未配置")) {
                snprintf(msg, sizeof(msg),
                         "大模型未配置：%s（请在设置中配置大模型/DeepSeek 后重试）",
                         merr[0] ? merr : "未配置 DeepSeek API Key");
                free(model_out); free(srcs); cJSON_Delete(root);
                return err_json("LLM_UNAVAILABLE", msg, err, err_cap);
            }
            snprintf(msg, sizeof(msg),
                     "调用大模型失败：%s（请检查网络连接，并在设置中配置大模型/DeepSeek 后重试）",
                     merr[0] ? merr : "未知错误");
            free(model_out); free(srcs); cJSON_Delete(root);
            return err_json("LLM_ERROR", msg, err, err_cap);
        }

        /* 解析模型返回（剥离 ```json / 首尾空白；容错提取首尾花括号） */
        parsed_buf = (char*)malloc(strlen(model_out) + 8);
        parsed = NULL;
        if (parsed_buf) {
            char* cleaned;
            snprintf(parsed_buf, strlen(model_out) + 8, "%s", model_out);
            cleaned = strip_code_fence(parsed_buf);
            if (cleaned[0]) parsed = parse_model_json(cleaned);
        }
        if (!parsed) {
            if (parsed_buf) free(parsed_buf);
            if (attempt == 1) continue; /* 紧凑重试 */
            {
                char snip[220] = "";
                clip_utf8(snip, sizeof(snip), model_out, 180);
                snprintf(msg, sizeof(msg),
                         "大模型返回内容不是合法 JSON 对象，无法解析（可能被截断或格式不符）；"
                         "请确认大模型/DeepSeek 可用后重试。返回摘要：%s",
                         snip[0] ? snip : "（空）");
                free(model_out); free(srcs); cJSON_Delete(root);
                return err_json("LLM_INVALID_JSON", msg, err, err_cap);
            }
        }
        result = build_response(actual_case, srcs, src_n, parsed, max_facts, &raw_facts);
        cJSON_Delete(parsed);
        free(parsed_buf);
        if (result) break;
        if (attempt == 1) continue; /* 事实点全部被校验丢弃或缺少有效内容：紧凑重试 */
        free(model_out); free(srcs); cJSON_Delete(root);
        if (raw_facts > 0) {
            snprintf(msg, sizeof(msg),
                     "大模型返回的 %d 个事实点均未能通过原文/来源校验（source_id 不在候选池或 quote 未在原文中逐字出现），"
                     "已全部丢弃，无法生成矛盾矩阵；请重试或人工核对原始陈述。", raw_facts);
        } else {
            snprintf(msg, sizeof(msg),
                     "大模型返回 JSON 缺少有效内容（facts 为空且无 summary），无法生成矛盾矩阵。");
        }
        return err_json("LLM_INVALID_JSON", msg, err, err_cap);
    }

    free(model_out);
    free(srcs);
    cJSON_Delete(root);
    if (!result)
        return err_json("LLM_ERROR", "陈述矛盾矩阵结果序列化失败（内存不足）", err, err_cap);
    return result;
}
