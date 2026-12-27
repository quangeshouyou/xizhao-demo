/* presence.c - 闻简态势接收 + LLM 语义推理驱动的智能主动推送引擎（真实实现）
 *
 * 设计要点：
 *   - 设备心跳写入 device_presence；按活动/页面/案件/证据变化或间隔>60s 去抖触发后台评估。
 *   - PushEngineEvaluate 在短锁内采集真实态势快照（带真实 ID），释放锁后调用 LLM
 *     （ai.c AiJsonSimple），严格 JSON + 白名单校验（refs 必须真实存在于 DB、
 *     commandId 必须在 intent.c 能力目录内且参数通过 schema 校验）。
 *   - LLM 不可用/失败/JSON 非法时才使用确定性离线规则 fallback（mode='fallback'），
 *     低置信/失败绝不包装成推送。
 *   - 治理：dedupe_key 6 小时去重；普通推送 60s/1 条、30 分钟/6 条节流（priority>=4 可突破）；
 *     设备处于会议/扫描/采集活动且 priority<4 时延后 120s 投递。
 *   - 全部推送写审计 PRESENCE_PUSH + event_stream，并写 push_engine_log。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "presence.h"
#include "wenjian_activity.h"
#include "db.h"
#include "ai.h"
#include "intent.h"
#include "kg.h"
#include "captures.h"
#include "qc_rules.h"
#include "agents.h"
#include "agent_api.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

/* ---- 基础小工具 ---------------------------------------------------------- */

static void PrCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static void PrClipUtf8(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(d, s, (size_t)n);
    d[n] = 0;
}

/* 清理字段：去首尾空白/控制字符；flat=1 时把换行/制表替换为空格；UTF-8 安全截断 */
static void PrCleanField(const char* in, char* out, int cap, int flat) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    size_t len = strlen(in);
    size_t i = 0, j = 0;
    while (i < len) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            if (j == 0) { i++; continue; } /* 跳过前导空白 */
            char rep = flat ? ' ' : c;
            if (flat && c == '\r') { i++; continue; }
            if (flat && rep == ' ' && j > 0 && out[j - 1] == ' ') { i++; continue; }
            if (j + 1 < (size_t)cap) out[j++] = rep;
            i++;
            continue;
        }
        if (c < 0x20) { i++; continue; }
        if (j + 1 >= (size_t)cap) break;
        out[j++] = (char)c;
        i++;
    }
    /* 去尾部空白 */
    while (j > 0 && (out[j - 1] == ' ' || out[j - 1] == '\t' || out[j - 1] == '\r' || out[j - 1] == '\n')) j--;
    out[j] = 0;
    /* UTF-8 安全收尾 */
    {
        int k = (int)j - 1;
        while (k > 0 && ((unsigned char)out[k] & 0xC0) == 0x80) k--;
        if (k >= 0) {
            unsigned char c = (unsigned char)out[k];
            int need = 1;
            if ((c & 0xE0) == 0xC0) need = 2;
            else if ((c & 0xF0) == 0xE0) need = 3;
            else if ((c & 0xF8) == 0xF0) need = 4;
            if (k + need > (int)j) out[k] = 0;
        }
    }
}

static void PrTimeAdd(int deltaSec, char* out, int cap) {
    time_t t = time(NULL) + (time_t)deltaSec;
    struct tm tmv;
    if (!out || cap <= 0) return;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}

static void PrNormTime(const char* in, char* out, int cap) {
    int n = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    for (int i = 0; in[i] && i < 19 && n < cap - 1; i++) {
        char c = in[i];
        if (c == 'T') c = ' ';
        if (c == '.') break;
        out[n++] = c;
    }
    out[n] = 0;
}

/* a <= b 按 'YYYY-MM-DD HH:MM:SS' 语义比较 */
static int PrTimeLe(const char* a, const char* b) {
    char x[32], y[32];
    PrNormTime(a, x, sizeof(x));
    PrNormTime(b, y, sizeof(y));
    if (!x[0] || !y[0]) return 0;
    return strcmp(x, y) <= 0;
}

static const char* PrTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static const char* PrJStr(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int PrJInt(cJSON* o, const char* k, int def, int* present) {
    if (present) *present = 0;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (present) *present = 1;
    if (cJSON_IsNumber(v)) return (int)(v->valuedouble >= 0 ? v->valuedouble + 0.5 : v->valuedouble - 0.5);
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static double PrJNumD(cJSON* o, const char* k, double def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

/* 动态字符串缓冲（UTF-8 安全截断） */
typedef struct { char* p; int len; int cap; } SB;

static void SbInit(SB* b, char* buf, int cap) {
    b->p = buf;
    b->len = 0;
    b->cap = cap;
    if (buf && cap > 0) buf[0] = 0;
}

static void SbAdd(SB* b, const char* fmt, ...) {
    int n, old, end, k, need;
    unsigned char c;
    va_list ap;
    if (!b || !b->p || b->cap <= 0 || b->len >= b->cap - 1) return;
    old = b->len;
    va_start(ap, fmt);
    n = vsnprintf(b->p + old, (size_t)(b->cap - old), fmt, ap);
    va_end(ap);
    if (n < 0) { b->p[old] = 0; return; }
    if (old + n >= b->cap) {
        /* 截断：C99 vsnprintf 已写入结尾 NUL；回退不完整的 UTF-8 尾字符，避免拼接/发送非法 UTF-8 */
        end = b->cap - 1;
        k = end - 1;
        while (k > old && ((unsigned char)b->p[k] & 0xC0) == 0x80) k--;
        c = (unsigned char)b->p[k];
        need = 1;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (k + need > end) { b->p[k] = 0; b->len = k; }
        else { b->p[end] = 0; b->len = end; }
        return;
    }
    b->len = old + n;
}

static char* PrErrJson(const char* code, const char* msg, int* http) {
    cJSON* o = cJSON_CreateObject();
    char* out;
    if (http) *http = 400;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    out = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return out ? out : _strdup("{\"ok\":false,\"message\":\"请求失败\"}");
}

static int PrKindValid(const char* k) {
    return k && (!strcmp(k, "info") || !strcmp(k, "hint") || !strcmp(k, "action") ||
                 !strcmp(k, "file") || !strcmp(k, "record"));
}

/* ---- 建表 ---------------------------------------------------------------- */

static volatile LONG g_pr_ddl_done = 0;

void PresenceEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS device_presence("
          "device_id TEXT PRIMARY KEY, device_name TEXT, app TEXT, page TEXT, activity TEXT, "
          "case_id TEXT, case_title TEXT, meeting_id TEXT, evidence_ref TEXT, detail_json TEXT, "
          "session_id TEXT, online INTEGER, last_seen_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS device_pushes("
          "id TEXT PRIMARY KEY, device_id TEXT, case_id TEXT, kind TEXT, title TEXT, body TEXT, "
          "ref_json TEXT, suggested_commands_json TEXT, priority INTEGER DEFAULT 2, mode TEXT, "
          "reasoning TEXT, dedupe_key TEXT, status TEXT, deliver_after TEXT, created_at TEXT, "
          "delivered_at TEXT, read_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_device_pushes_dev ON device_pushes(device_id, status)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_device_pushes_dedupe ON device_pushes(dedupe_key)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_device_pushes_created ON device_pushes(created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS device_push_state("
          "device_id TEXT PRIMARY KEY, last_push_at TEXT, fingerprint TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS push_engine_state("
          "device_id TEXT PRIMARY KEY, last_fp TEXT DEFAULT '', last_eval_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS push_engine_log("
          "id TEXT PRIMARY KEY, device_id TEXT, mode TEXT, should_push INTEGER, "
          "confidence REAL, reason TEXT, created_at TEXT)", NULL, 0);
    if (InterlockedCompareExchange(&g_pr_ddl_done, 1, 0) == 0) {
        KgEnsureTables();
        CaptureEnsureTables();
        QcEnsureTables();
        AgentEnsureTables();
    }
}

/* ---- 态势快照结构 -------------------------------------------------------- */

typedef struct {
    char device_id[160], device_name[128], app[64], page[64], activity[64];
    char case_id[160], case_title[256], meeting_id[128], evidence_ref[256];
    char detail[2048], session_id[128], last_seen_at[40], updated_at[40];
    int online;
} DevSnap;

typedef struct {
    int has_case;
    char case_id[160], case_title[256], case_no[128], status[64], type[64], severity[32];

    int ev_total, ev_unsealed, ev_nohash, ev_recent24h;
    char ev_nohash_id[4][128]; int n_ev_nohash;
    char ev_unsealed_id[3][128]; int n_ev_unsealed;

    struct { char id[128], node_type[128], due_at[40]; int overdue; } dl[8];
    int n_dl;
    int dl_overdue_total, dl72_total;

    struct { char id[128], subject[128], predicate[128], old_o[128], new_o[128]; } kg[5];
    int n_kg, kg_pending;

    int qc_critical;
    char qc_id[128], qc_meeting[128], qc_rule[64], qc_title[160];

    struct { char id[128], tool[64], args[200]; } prop[5];
    int n_prop, prop_pending;

    struct { char id[128], type[48], content[200]; } sug[5];
    int n_sug;

    int cap_total, cap_recent;
    int cap_cnt[4];
    char cap_missing[256];
    char cap_last_id[128], cap_last_title[128], cap_last_type[64];

    int model_total;
    char model_id[128], model_name[128], model_at[40];

    int doc_total, doc_review, doc_sealed;
    char doc_id[128], doc_title[160], doc_status[40];

    int meet_total, minute_total;
    char meet_id[128], meet_title[160], meet_status[40], meet_minute[300];

    /* 全局态势 */
    struct { char id[128], case_no[64], title[160], status[48]; } rc[5];
    int n_rc;
    int g_dl_overdue, g_dl_72h, g_dl_urgent;
    char g_dl_id[128], g_dl_case[128], g_dl_node[128], g_dl_due[40];
    int g_dl_has;
    int g_prop_pending;
    char g_prop_id[128], g_prop_case[128], g_prop_tool[64];
    int g_kg_pending;
    char g_kg_id[128], g_kg_case[128];
    int g_qc_critical;
    char g_qc_id[128], g_qc_case[128], g_qc_meeting[128], g_qc_rule[64], g_qc_title[160];
    int online_devices;
} Snap;

static int PrFillSnap(const char* device_id, DevSnap* d, Snap* s,
                      const char* tnow, const char* t30s) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    char t24h[32], t72h[32];
    PrTimeAdd(-24 * 3600, t24h, sizeof(t24h));
    PrTimeAdd(72 * 3600, t72h, sizeof(t72h));
    memset(d, 0, sizeof(*d));
    memset(s, 0, sizeof(*s));

    if (S.prepare_v2(g_db,
            "SELECT device_id,COALESCE(device_name,''),COALESCE(app,''),COALESCE(page,''),COALESCE(activity,''),"
            "COALESCE(case_id,''),COALESCE(case_title,''),COALESCE(meeting_id,''),COALESCE(evidence_ref,''),"
            "COALESCE(detail_json,''),COALESCE(session_id,''),"
            "CASE WHEN datetime(COALESCE(last_seen_at,'')) >= datetime(?) THEN 1 ELSE 0 END,"
            "COALESCE(last_seen_at,''),COALESCE(updated_at,'') "
            "FROM device_presence WHERE device_id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, t30s, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, device_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            PrClipUtf8(d->device_id, sizeof(d->device_id), PrTxt(st, 0));
            PrClipUtf8(d->device_name, sizeof(d->device_name), PrTxt(st, 1));
            PrClipUtf8(d->app, sizeof(d->app), PrTxt(st, 2));
            PrClipUtf8(d->page, sizeof(d->page), PrTxt(st, 3));
            PrClipUtf8(d->activity, sizeof(d->activity), PrTxt(st, 4));
            PrClipUtf8(d->case_id, sizeof(d->case_id), PrTxt(st, 5));
            PrClipUtf8(d->case_title, sizeof(d->case_title), PrTxt(st, 6));
            PrClipUtf8(d->meeting_id, sizeof(d->meeting_id), PrTxt(st, 7));
            PrClipUtf8(d->evidence_ref, sizeof(d->evidence_ref), PrTxt(st, 8));
            PrClipUtf8(d->detail, sizeof(d->detail), PrTxt(st, 9));
            PrClipUtf8(d->session_id, sizeof(d->session_id), PrTxt(st, 10));
            d->online = S.column_int(st, 11);
            PrClipUtf8(d->last_seen_at, sizeof(d->last_seen_at), PrTxt(st, 12));
            PrClipUtf8(d->updated_at, sizeof(d->updated_at), PrTxt(st, 13));
        }
        S.finalize(st);
    }
    if (!found) return 0;

    /* 解析案件真实 ID */
    {
        char cid[160] = "";
        if (d->case_id[0]) {
            char* c = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ d->case_id }, 1);
            if (!c || !c[0]) {
                free(c);
                c = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                             (const char*[]){ d->case_id }, 1);
            }
            if (c && c[0]) PrClipUtf8(cid, sizeof(cid), c);
            free(c);
        }
        if (cid[0]) {
            s->has_case = 1;
            PrCopy(s->case_id, sizeof(s->case_id), cid);
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,''),COALESCE(type,''),COALESCE(severity,'') "
                    "FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    PrClipUtf8(s->case_no, sizeof(s->case_no), PrTxt(st, 0));
                    PrClipUtf8(s->case_title, sizeof(s->case_title), PrTxt(st, 1));
                    PrClipUtf8(s->status, sizeof(s->status), PrTxt(st, 2));
                    PrClipUtf8(s->type, sizeof(s->type), PrTxt(st, 3));
                    PrClipUtf8(s->severity, sizeof(s->severity), PrTxt(st, 4));
                }
                S.finalize(st);
            }
            if (!s->case_title[0]) PrCopy(s->case_title, sizeof(s->case_title), d->case_title);
            else PrCopy(d->case_title, sizeof(d->case_title), s->case_title);
            PrCopy(d->case_id, sizeof(d->case_id), cid);
        } else if (d->case_id[0]) {
            /* 案件记录不存在：不作为真实案件注入快照 */
            d->case_id[0] = 0;
        }
    }

    if (s->has_case) {
        const char* cid = s->case_id;
        s->ev_total = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ cid }, 1);
        s->ev_nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''",
                             (const char*[]){ cid }, 1);
        s->ev_unsealed = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(status,'') NOT IN "
                               "('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')",
                               (const char*[]){ cid }, 1);
        s->ev_recent24h = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND datetime(COALESCE(collected_at,'')) >= datetime(?)",
                                (const char*[]){ cid, t24h }, 2);

        if (S.prepare_v2(g_db, "SELECT id FROM evidence WHERE case_id=? AND COALESCE(hash,'')='' ORDER BY id LIMIT 4",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (s->n_ev_nohash < 4 && S.step(st) == SQLITE_ROW)
                PrClipUtf8(s->ev_nohash_id[s->n_ev_nohash++], 128, PrTxt(st, 0));
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id FROM evidence WHERE case_id=? AND COALESCE(status,'') NOT IN "
                               "('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED') ORDER BY id LIMIT 3",
                         -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (s->n_ev_unsealed < 3 && S.step(st) == SQLITE_ROW)
                PrClipUtf8(s->ev_unsealed_id[s->n_ev_unsealed++], 128, PrTxt(st, 0));
            S.finalize(st);
        }

        s->dl_overdue_total = DbInt(
            "SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE' "
            "AND datetime(COALESCE(due_at,'')) < datetime(?)", (const char*[]){ cid, tnow }, 2);
        s->dl72_total = DbInt(
            "SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE' "
            "AND datetime(COALESCE(due_at,'')) <= datetime(?)", (const char*[]){ cid, t72h }, 2);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(node_type,''),COALESCE(due_at,''),"
                "CASE WHEN datetime(COALESCE(due_at,'')) < datetime(?) THEN 1 ELSE 0 END "
                "FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE' "
                "AND datetime(COALESCE(due_at,'')) <= datetime(?) ORDER BY due_at LIMIT 8",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, tnow, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, t72h, -1, SQLITE_TRANSIENT);
            while (s->n_dl < 8 && S.step(st) == SQLITE_ROW) {
                int k = s->n_dl++;
                PrClipUtf8(s->dl[k].id, sizeof(s->dl[k].id), PrTxt(st, 0));
                PrClipUtf8(s->dl[k].node_type, sizeof(s->dl[k].node_type), PrTxt(st, 1));
                PrClipUtf8(s->dl[k].due_at, sizeof(s->dl[k].due_at), PrTxt(st, 2));
                s->dl[k].overdue = S.column_int(st, 3);
            }
            S.finalize(st);
        }

        s->kg_pending = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE case_id=? AND status='pending'",
                              (const char*[]){ cid }, 1);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(subject,''),COALESCE(predicate,''),COALESCE(old_object,''),COALESCE(new_object,'') "
                "FROM kg_conflicts WHERE case_id=? AND status='pending' ORDER BY created_at DESC LIMIT 5",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (s->n_kg < 5 && S.step(st) == SQLITE_ROW) {
                int k = s->n_kg++;
                PrClipUtf8(s->kg[k].id, sizeof(s->kg[k].id), PrTxt(st, 0));
                PrClipUtf8(s->kg[k].subject, sizeof(s->kg[k].subject), PrTxt(st, 1));
                PrClipUtf8(s->kg[k].predicate, sizeof(s->kg[k].predicate), PrTxt(st, 2));
                PrClipUtf8(s->kg[k].old_o, sizeof(s->kg[k].old_o), PrTxt(st, 3));
                PrClipUtf8(s->kg[k].new_o, sizeof(s->kg[k].new_o), PrTxt(st, 4));
            }
            S.finalize(st);
        }

        s->qc_critical = DbInt(
            "SELECT COUNT(*) FROM interrogation_qc_alerts WHERE case_id=? AND severity='critical' "
            "AND COALESCE(status,'open') NOT IN ('resolved','closed','dismissed')",
            (const char*[]){ cid }, 1);
        if (s->qc_critical > 0 && S.prepare_v2(g_db,
                "SELECT id,COALESCE(meeting_id,''),COALESCE(rule_id,''),COALESCE(title,'') "
                "FROM interrogation_qc_alerts WHERE case_id=? AND severity='critical' "
                "AND COALESCE(status,'open') NOT IN ('resolved','closed','dismissed') "
                "ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->qc_id, sizeof(s->qc_id), PrTxt(st, 0));
                PrClipUtf8(s->qc_meeting, sizeof(s->qc_meeting), PrTxt(st, 1));
                PrClipUtf8(s->qc_rule, sizeof(s->qc_rule), PrTxt(st, 2));
                PrClipUtf8(s->qc_title, sizeof(s->qc_title), PrTxt(st, 3));
            }
            S.finalize(st);
        }

        s->prop_pending = DbInt("SELECT COUNT(*) FROM agent_proposals WHERE case_id=? AND status='pending'",
                                (const char*[]){ cid }, 1);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(tool,''),COALESCE(args,'{}') FROM agent_proposals "
                "WHERE case_id=? AND status='pending' ORDER BY created_at DESC LIMIT 5",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (s->n_prop < 5 && S.step(st) == SQLITE_ROW) {
                int k = s->n_prop++;
                PrClipUtf8(s->prop[k].id, sizeof(s->prop[k].id), PrTxt(st, 0));
                PrClipUtf8(s->prop[k].tool, sizeof(s->prop[k].tool), PrTxt(st, 1));
                PrClipUtf8(s->prop[k].args, sizeof(s->prop[k].args), PrTxt(st, 2));
            }
            S.finalize(st);
        }

        if (S.prepare_v2(g_db,
                "SELECT s.id,COALESCE(s.type,''),COALESCE(s.content,'') FROM agent_suggestions s "
                "JOIN agent_tasks t ON t.id=s.task_id WHERE t.case_id=? ORDER BY s.rowid DESC LIMIT 5",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (s->n_sug < 5 && S.step(st) == SQLITE_ROW) {
                int k = s->n_sug++;
                PrClipUtf8(s->sug[k].id, sizeof(s->sug[k].id), PrTxt(st, 0));
                PrClipUtf8(s->sug[k].type, sizeof(s->sug[k].type), PrTxt(st, 1));
                PrClipUtf8(s->sug[k].content, sizeof(s->sug[k].content), PrTxt(st, 2));
            }
            S.finalize(st);
        }

        {
            static const char* pats[4] = { "%方位%", "%概貌%", "%中心%", "%细目%" };
            static const char* names[4] = { "方位照", "概貌照", "中心照", "细目照" };
            s->cap_total = DbInt("SELECT COUNT(*) FROM mobile_captures WHERE case_id=?",
                                 (const char*[]){ cid }, 1);
            s->cap_recent = DbInt("SELECT COUNT(*) FROM mobile_captures WHERE case_id=? "
                                  "AND datetime(COALESCE(created_at,'')) >= datetime(?)",
                                  (const char*[]){ cid, t24h }, 2);
            s->cap_missing[0] = 0;
            for (int i = 0; i < 4; i++) {
                s->cap_cnt[i] = DbInt("SELECT COUNT(*) FROM mobile_captures WHERE case_id=? AND capture_type LIKE ?",
                                      (const char*[]){ cid, pats[i] }, 2);
                if (s->cap_cnt[i] == 0) {
                    int cur = (int)strlen(s->cap_missing);
                    _snprintf(s->cap_missing + cur, sizeof(s->cap_missing) - (size_t)cur, "%s%s",
                              cur ? "," : "", names[i]);
                    s->cap_missing[sizeof(s->cap_missing) - 1] = 0;
                }
            }
            if (S.prepare_v2(g_db,
                    "SELECT id,COALESCE(title,''),COALESCE(capture_type,'') FROM mobile_captures "
                    "WHERE case_id=? ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 1",
                    -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    PrClipUtf8(s->cap_last_id, sizeof(s->cap_last_id), PrTxt(st, 0));
                    PrClipUtf8(s->cap_last_title, sizeof(s->cap_last_title), PrTxt(st, 1));
                    PrClipUtf8(s->cap_last_type, sizeof(s->cap_last_type), PrTxt(st, 2));
                }
                S.finalize(st);
            }
        }

        s->model_total = DbInt("SELECT COUNT(*) FROM scene_models WHERE case_id=?", (const char*[]){ cid }, 1);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(updated_at,created_at,'') FROM scene_models "
                "WHERE case_id=? ORDER BY datetime(COALESCE(updated_at,created_at,'')) DESC, rowid DESC LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->model_id, sizeof(s->model_id), PrTxt(st, 0));
                PrClipUtf8(s->model_name, sizeof(s->model_name), PrTxt(st, 1));
                PrClipUtf8(s->model_at, sizeof(s->model_at), PrTxt(st, 2));
            }
            S.finalize(st);
        }

        s->doc_total = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){ cid }, 1);
        s->doc_review = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('DRAFT','REVIEW')",
                              (const char*[]){ cid }, 1);
        s->doc_sealed = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')",
                              (const char*[]){ cid }, 1);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(status,'') FROM documents WHERE case_id=? "
                "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->doc_id, sizeof(s->doc_id), PrTxt(st, 0));
                PrClipUtf8(s->doc_title, sizeof(s->doc_title), PrTxt(st, 1));
                PrClipUtf8(s->doc_status, sizeof(s->doc_status), PrTxt(st, 2));
            }
            S.finalize(st);
        }

        s->meet_total = DbInt("SELECT COUNT(*) FROM meetings WHERE case_id=?", (const char*[]){ cid }, 1);
        s->minute_total = DbInt("SELECT COUNT(*) FROM minutes m JOIN meetings mm ON mm.id=m.meeting_id WHERE mm.case_id=?",
                                (const char*[]){ cid }, 1);
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(title,''),COALESCE(status,'') FROM meetings WHERE case_id=? "
                "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->meet_id, sizeof(s->meet_id), PrTxt(st, 0));
                PrClipUtf8(s->meet_title, sizeof(s->meet_title), PrTxt(st, 1));
                PrClipUtf8(s->meet_status, sizeof(s->meet_status), PrTxt(st, 2));
            }
            S.finalize(st);
        }
        if (s->meet_id[0] && S.prepare_v2(g_db,
                "SELECT COALESCE(overview,'') FROM minutes WHERE meeting_id=? ORDER BY datetime(COALESCE(created_at,'')) DESC LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, s->meet_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) PrClipUtf8(s->meet_minute, sizeof(s->meet_minute), PrTxt(st, 0));
            S.finalize(st);
        }
    } else {
        /* 全局态势 */
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,'') FROM cases "
                "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            while (s->n_rc < 5 && S.step(st) == SQLITE_ROW) {
                int k = s->n_rc++;
                PrClipUtf8(s->rc[k].id, sizeof(s->rc[k].id), PrTxt(st, 0));
                PrClipUtf8(s->rc[k].case_no, sizeof(s->rc[k].case_no), PrTxt(st, 1));
                PrClipUtf8(s->rc[k].title, sizeof(s->rc[k].title), PrTxt(st, 2));
                PrClipUtf8(s->rc[k].status, sizeof(s->rc[k].status), PrTxt(st, 3));
            }
            S.finalize(st);
        }
        s->g_dl_overdue = DbInt(
            "SELECT COUNT(*) FROM deadlines WHERE COALESCE(status,'')<>'DONE' "
            "AND datetime(COALESCE(due_at,'')) < datetime(?)", (const char*[]){ tnow }, 1);
        s->g_dl_72h = DbInt(
            "SELECT COUNT(*) FROM deadlines WHERE COALESCE(status,'')<>'DONE' "
            "AND datetime(COALESCE(due_at,'')) <= datetime(?)", (const char*[]){ t72h }, 1);
        {
            char t2h[32];
            PrTimeAdd(2 * 3600, t2h, sizeof(t2h));
            s->g_dl_urgent = DbInt(
                "SELECT COUNT(*) FROM deadlines WHERE COALESCE(status,'')<>'DONE' "
                "AND datetime(COALESCE(due_at,'')) < datetime(?)", (const char*[]){ t2h }, 1);
        }
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(node_type,''),COALESCE(due_at,'') FROM deadlines "
                "WHERE COALESCE(status,'')<>'DONE' AND datetime(COALESCE(due_at,'')) <= datetime(?) "
                "ORDER BY due_at LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, t72h, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                s->g_dl_has = 1;
                PrClipUtf8(s->g_dl_id, sizeof(s->g_dl_id), PrTxt(st, 0));
                PrClipUtf8(s->g_dl_case, sizeof(s->g_dl_case), PrTxt(st, 1));
                PrClipUtf8(s->g_dl_node, sizeof(s->g_dl_node), PrTxt(st, 2));
                PrClipUtf8(s->g_dl_due, sizeof(s->g_dl_due), PrTxt(st, 3));
            }
            S.finalize(st);
        }
        s->g_prop_pending = DbInt("SELECT COUNT(*) FROM agent_proposals WHERE status='pending'", NULL, 0);
        if (s->g_prop_pending > 0 && S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(tool,'') FROM agent_proposals WHERE status='pending' "
                "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->g_prop_id, sizeof(s->g_prop_id), PrTxt(st, 0));
                PrClipUtf8(s->g_prop_case, sizeof(s->g_prop_case), PrTxt(st, 1));
                PrClipUtf8(s->g_prop_tool, sizeof(s->g_prop_tool), PrTxt(st, 2));
            }
            S.finalize(st);
        }
        s->g_kg_pending = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE status='pending'", NULL, 0);
        if (s->g_kg_pending > 0 && S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,'') FROM kg_conflicts WHERE status='pending' "
                "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->g_kg_id, sizeof(s->g_kg_id), PrTxt(st, 0));
                PrClipUtf8(s->g_kg_case, sizeof(s->g_kg_case), PrTxt(st, 1));
            }
            S.finalize(st);
        }
        s->g_qc_critical = DbInt(
            "SELECT COUNT(*) FROM interrogation_qc_alerts WHERE severity='critical' "
            "AND COALESCE(status,'open') NOT IN ('resolved','closed','dismissed')", NULL, 0);
        if (s->g_qc_critical > 0 && S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(meeting_id,''),COALESCE(rule_id,''),COALESCE(title,'') "
                "FROM interrogation_qc_alerts WHERE severity='critical' "
                "AND COALESCE(status,'open') NOT IN ('resolved','closed','dismissed') "
                "ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                PrClipUtf8(s->g_qc_id, sizeof(s->g_qc_id), PrTxt(st, 0));
                PrClipUtf8(s->g_qc_case, sizeof(s->g_qc_case), PrTxt(st, 1));
                PrClipUtf8(s->g_qc_meeting, sizeof(s->g_qc_meeting), PrTxt(st, 2));
                PrClipUtf8(s->g_qc_rule, sizeof(s->g_qc_rule), PrTxt(st, 3));
                PrClipUtf8(s->g_qc_title, sizeof(s->g_qc_title), PrTxt(st, 4));
            }
            S.finalize(st);
        }
        s->online_devices = DbInt(
            "SELECT COUNT(*) FROM device_presence WHERE datetime(COALESCE(last_seen_at,'')) >= datetime(?)",
            (const char*[]){ t30s }, 1);
    }
    return 1;
}

/* ---- 态势快照文本（真实数据 + 真实 ID，长度受控） ------------------------- */

/* 闻简端实质态势指纹：只含真正代表态势变化的事实字段（不含 last_seen_at 等时间漂移），
 * 变化时才调用 LLM 研判；无变化直接跳过，避免定时重复推送。 */
static char PrDlBucket(const char* due_at, char* out, int cap) {
    char t4[32], t12[32], t24[32];
    PrTimeAdd(4 * 60, t4, sizeof(t4));
    PrTimeAdd(12 * 60, t12, sizeof(t12));
    PrTimeAdd(24 * 60, t24, sizeof(t24));
    if (!due_at || !due_at[0]) { _snprintf(out, (size_t)cap, "NA"); return out[0]; }
    if (strcmp(due_at, t4) < 0) _snprintf(out, (size_t)cap, "4H");
    else if (strcmp(due_at, t12) < 0) _snprintf(out, (size_t)cap, "12H");
    else if (strcmp(due_at, t24) < 0) _snprintf(out, (size_t)cap, "24H");
    else _snprintf(out, (size_t)cap, "72H");
    return out[0];
}
static void PrMaterialFp(const DevSnap* d, const Snap* s, char out[65]) {
    char buf[8192];
    int n = 0;
    if (!out) return;
    out[0] = 0;
    if (!d || !s) return;
    buf[0] = 0;
#define PR_FPADD(...) do { if (n >= 0 && n < (int)sizeof(buf) - 1) { int r_ = _snprintf(buf + n, sizeof(buf) - (size_t)n, __VA_ARGS__); if (r_ > 0) { n += r_; if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1; } } } while (0)
    PR_FPADD("dev:%s|%s|%s|%s|%s|%s|%s;", d->device_id, d->app, d->page, d->activity, d->case_id, d->meeting_id, d->evidence_ref);
    if (d->detail[0]) { char dt[220]; PrClipUtf8(dt, sizeof(dt), d->detail); PR_FPADD("dt:%s;", dt); }
    if (s->has_case) {
        PR_FPADD("c:%s|%s|%s|%s;", s->case_id, s->status, s->type, s->severity);
        PR_FPADD("ev:%d|%d|%d;", s->ev_total, s->ev_unsealed, s->ev_nohash);
        for (int i = 0; i < s->n_ev_nohash; i++) PR_FPADD("nh:%s,", s->ev_nohash_id[i]);
        for (int i = 0; i < s->n_ev_unsealed; i++) PR_FPADD("un:%s,", s->ev_unsealed_id[i]);
        PR_FPADD("dl:%d|%d|", s->dl72_total, s->dl_overdue_total);
        for (int i = 0; i < s->n_dl; i++) {
            char bk[8];
            if (s->dl[i].overdue) _snprintf(bk, sizeof(bk), "OVER");
            else PrDlBucket(s->dl[i].due_at, bk, (int)sizeof(bk));
            PR_FPADD("%s:%s,", s->dl[i].id, bk);
        }
        PR_FPADD("kg:%d|", s->kg_pending);
        for (int i = 0; i < s->n_kg; i++) PR_FPADD("%s,", s->kg[i].id);
        PR_FPADD("qc:%d:%s;", s->qc_critical, s->qc_id);
        PR_FPADD("pr:%d|", s->prop_pending);
        for (int i = 0; i < s->n_prop; i++) PR_FPADD("%s:%s,", s->prop[i].id, s->prop[i].tool);
        PR_FPADD("sg:%d|", s->n_sug);
        for (int i = 0; i < s->n_sug; i++) PR_FPADD("%s,", s->sug[i].id);
        PR_FPADD("cp:%d|%d,%d,%d,%d|%s|%s;", s->cap_total, s->cap_cnt[0], s->cap_cnt[1], s->cap_cnt[2], s->cap_cnt[3], s->cap_missing, s->cap_last_id);
        PR_FPADD("md:%d|%s;", s->model_total, s->model_id);
        PR_FPADD("dc:%d|%d|%d|%s:%s;", s->doc_total, s->doc_review, s->doc_sealed, s->doc_id, s->doc_status);
        PR_FPADD("mt:%d|%d|%s:%s;", s->meet_total, s->minute_total, s->meet_id, s->meet_status);
    } else {
        PR_FPADD("gl:%d|%d|%d|%s;", s->g_dl_overdue, s->g_dl_72h, s->g_dl_urgent, s->g_dl_id);
        PR_FPADD("gp:%d:%s;", s->g_prop_pending, s->g_prop_id);
        PR_FPADD("gk:%d:%s;", s->g_kg_pending, s->g_kg_id);
        PR_FPADD("gq:%d:%s;", s->g_qc_critical, s->g_qc_id);
        PR_FPADD("rc:%d|", s->n_rc);
        for (int i = 0; i < s->n_rc; i++) PR_FPADD("%s:%s,", s->rc[i].id, s->rc[i].status);
        PR_FPADD("on:%d;", s->online_devices);
    }
#undef PR_FPADD
    buf[sizeof(buf) - 1] = 0;
    Sha256Hex(buf, out);
}

static char* PrBuildSnapshotText(const DevSnap* d, const Snap* s) {
    int cap = 10000;
    char* buf = (char*)malloc((size_t)cap);
    SB b;
    if (!buf) return NULL;
    SbInit(&b, buf, cap);
    SbAdd(&b, "[当前闻简设备]\ndevice_id=%s device_name=%s online=%d\napp=%s page=%s activity=%s\nsession_id=%s last_seen_at=%s\n",
          d->device_id, d->device_name, d->online, d->app, d->page, d->activity, d->session_id, d->last_seen_at);
    if (d->case_title[0]) SbAdd(&b, "presence_case_id=%s presence_case_title=%s\n", d->case_id, d->case_title);
    if (d->meeting_id[0]) SbAdd(&b, "meeting_id=%s\n", d->meeting_id);
    if (d->evidence_ref[0]) SbAdd(&b, "evidence_ref=%s\n", d->evidence_ref);
    if (d->detail[0]) {
        char dt[320];
        PrClipUtf8(dt, sizeof(dt), d->detail);
        SbAdd(&b, "detail=%s\n", dt);
    }
    /* 追加该设备最近若干条闻简步骤摘要（内部自行加锁，不调用 LLM） */
    {
        char wjbuf[1800];
        WenjianRecentStepsText(d->device_id, d->case_id, wjbuf, (int)sizeof(wjbuf), 5);
        if (wjbuf[0]) SbAdd(&b, "%s", wjbuf);
    }
    if (s->has_case) {
        SbAdd(&b, "\n[当前案件] id=%s case_no=%s title=%s status=%s type=%s severity=%s\n",
              s->case_id, s->case_no, s->case_title, s->status, s->type, s->severity);
        SbAdd(&b, "[证据] 总数=%d 未封存=%d 缺哈希=%d 近24h新增=%d\n",
              s->ev_total, s->ev_unsealed, s->ev_nohash, s->ev_recent24h);
        if (s->n_ev_nohash > 0) {
            SbAdd(&b, "  缺哈希证据IDs: ");
            for (int i = 0; i < s->n_ev_nohash; i++) SbAdd(&b, "%s%s", i ? ", " : "", s->ev_nohash_id[i]);
            SbAdd(&b, "\n");
        }
        if (s->n_ev_unsealed > 0) {
            SbAdd(&b, "  未封存证据IDs: ");
            for (int i = 0; i < s->n_ev_unsealed; i++) SbAdd(&b, "%s%s", i ? ", " : "", s->ev_unsealed_id[i]);
            SbAdd(&b, "\n");
        }
        SbAdd(&b, "[未结期限<=72h] 总数=%d 已超期=%d\n", s->dl72_total, s->dl_overdue_total);
        for (int i = 0; i < s->n_dl; i++)
            SbAdd(&b, "  - deadline id=%s node_type=%s due_at=%s overdue=%d\n",
                  s->dl[i].id, s->dl[i].node_type, s->dl[i].due_at, s->dl[i].overdue);
        SbAdd(&b, "[KG冲突 pending] 数量=%d\n", s->kg_pending);
        for (int i = 0; i < s->n_kg; i++)
            SbAdd(&b, "  - kg_conflict id=%s subject=%s predicate=%s old=%s new=%s\n",
                  s->kg[i].id, s->kg[i].subject, s->kg[i].predicate, s->kg[i].old_o, s->kg[i].new_o);
        SbAdd(&b, "[审讯质控 critical 未处理] 数量=%d", s->qc_critical);
        if (s->qc_id[0])
            SbAdd(&b, " 最近: alert id=%s meeting_id=%s rule_id=%s title=%s", s->qc_id, s->qc_meeting, s->qc_rule, s->qc_title);
        SbAdd(&b, "\n");
        SbAdd(&b, "[待确认提案 pending] 数量=%d\n", s->prop_pending);
        for (int i = 0; i < s->n_prop; i++)
            SbAdd(&b, "  - proposal id=%s tool=%s args=%s\n", s->prop[i].id, s->prop[i].tool, s->prop[i].args);
        if (s->n_sug > 0) {
            SbAdd(&b, "[最近建议]\n");
            for (int i = 0; i < s->n_sug; i++)
                SbAdd(&b, "  - suggestion id=%s type=%s content=%s\n", s->sug[i].id, s->sug[i].type, s->sug[i].content);
        }
        SbAdd(&b, "[移动采集] 总数=%d 近24h=%d", s->cap_total, s->cap_recent);
        if (s->cap_last_id[0])
            SbAdd(&b, " 最近: capture id=%s title=%s type=%s", s->cap_last_id, s->cap_last_title, s->cap_last_type);
        SbAdd(&b, "\n  检查表: 方位照=%d 概貌照=%d 中心照=%d 细目照=%d 缺项=%s\n",
              s->cap_cnt[0], s->cap_cnt[1], s->cap_cnt[2], s->cap_cnt[3],
              s->cap_missing[0] ? s->cap_missing : "无");
        SbAdd(&b, "[现场模型] 数量=%d", s->model_total);
        if (s->model_id[0]) SbAdd(&b, " 最近: scene_model id=%s name=%s updated_at=%s", s->model_id, s->model_name, s->model_at);
        SbAdd(&b, "\n[文书] 总数=%d 草稿或审核中=%d 已签章=%d", s->doc_total, s->doc_review, s->doc_sealed);
        if (s->doc_id[0]) SbAdd(&b, " 最近: document id=%s title=%s status=%s", s->doc_id, s->doc_title, s->doc_status);
        SbAdd(&b, "\n[会议纪要] 会议数=%d 纪要数=%d", s->meet_total, s->minute_total);
        if (s->meet_id[0]) SbAdd(&b, " 最近: meeting id=%s title=%s status=%s", s->meet_id, s->meet_title, s->meet_status);
        if (s->meet_minute[0]) SbAdd(&b, " 纪要摘要=%s", s->meet_minute);
        SbAdd(&b, "\n");
    } else {
        SbAdd(&b, "\n[全局态势]\n");
        if (s->n_rc > 0) {
            SbAdd(&b, "近期案件:\n");
            for (int i = 0; i < s->n_rc; i++)
                SbAdd(&b, "  - case id=%s case_no=%s title=%s status=%s\n",
                      s->rc[i].id, s->rc[i].case_no, s->rc[i].title, s->rc[i].status);
        }
        SbAdd(&b, "[全局期限预警] 超期=%d 72h内=%d 2h内=%d", s->g_dl_overdue, s->g_dl_72h, s->g_dl_urgent);
        if (s->g_dl_has) SbAdd(&b, " 最近: deadline id=%s case_id=%s node_type=%s due_at=%s",
                               s->g_dl_id, s->g_dl_case, s->g_dl_node, s->g_dl_due);
        SbAdd(&b, "\n[待确认提案] 总数=%d", s->g_prop_pending);
        if (s->g_prop_id[0]) SbAdd(&b, " 最近: proposal id=%s case_id=%s tool=%s", s->g_prop_id, s->g_prop_case, s->g_prop_tool);
        SbAdd(&b, "\n[KG冲突 pending] 总数=%d", s->g_kg_pending);
        if (s->g_kg_id[0]) SbAdd(&b, " 最近: kg_conflict id=%s case_id=%s", s->g_kg_id, s->g_kg_case);
        SbAdd(&b, "\n[审讯质控 critical 未处理] 总数=%d", s->g_qc_critical);
        if (s->g_qc_id[0]) SbAdd(&b, " 最近: qc_alert id=%s case_id=%s meeting_id=%s rule_id=%s title=%s",
                                 s->g_qc_id, s->g_qc_case, s->g_qc_meeting, s->g_qc_rule, s->g_qc_title);
        SbAdd(&b, "\n[在线设备] 数量=%d\n", s->online_devices);
    }
    return buf;
}
/* ---- 候选推送结构 / LLM 解析 / Fallback ---------------------------------- */

typedef struct {
    char mode[16];
    int should_push;
    double confidence;
    char title[200];
    char body[1500];
    char kind[24];
    char reasoning[600];
    int priority;
    cJSON* refs;
    cJSON* cmds;
} PushCand;

static void PrCandFree(PushCand* c) {
    if (!c) return;
    if (c->refs) { cJSON_Delete(c->refs); c->refs = NULL; }
    if (c->cmds) { cJSON_Delete(c->cmds); c->cmds = NULL; }
}

static void PrAddRef(cJSON* arr, const char* type, const char* id, const char* label) {
    cJSON* o;
    char lb[120];
    if (!arr || !type || !type[0] || !id || !id[0]) return;
    o = cJSON_CreateObject();
    if (!o) return;
    PrCleanField(label, lb, sizeof(lb), 1);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "label", lb[0] ? lb : type);
    cJSON_AddItemToArray(arr, o);
}

static void PrFbWrap(PushCand* c, const char* core, const char* llmReason) {
    char rsn[120];
    PrCleanField(llmReason, rsn, sizeof(rsn), 1);
    if (!rsn[0]) PrCopy(rsn, sizeof(rsn), "LLM 不可用");
    _snprintf(c->body, sizeof(c->body),
              "【离线规则提示】%s（离线规则模式：LLM 未配置或调用失败：%s；以上为确定性规则生成）",
              core, rsn);
    c->body[sizeof(c->body) - 1] = 0;
}

static int PrBuildFallback(const DevSnap* d, const Snap* s, const char* llmReason, PushCand* c) {
    char core[1024];
    SB cb;
    (void)d;
    PrCopy(c->mode, sizeof(c->mode), "fallback");
    c->refs = cJSON_CreateArray();
    c->cmds = cJSON_CreateArray();
    if (!c->refs || !c->cmds) { PrCandFree(c); return 0; }
    PrCopy(c->kind, sizeof(c->kind), "hint");
    SbInit(&cb, core, sizeof(core));

    if (s->has_case) {
        const char* ct = s->case_title[0] ? s->case_title : s->case_id;
        /* 1. 超期期限（最紧急） */
        if (s->dl_overdue_total > 0 && s->n_dl > 0) {
            int idx = 0;
            for (int i = 0; i < s->n_dl; i++) if (s->dl[i].overdue) { idx = i; break; }
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 项未结期限已超期：%s（deadline id=%s，到期 %s）。请立即处置或依法办理延期。",
                  ct, s->case_id, s->dl_overdue_total, s->dl[idx].node_type, s->dl[idx].id, s->dl[idx].due_at);
            PrCopy(c->title, sizeof(c->title), "期限已超期");
            c->priority = 5;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：超期期限 %s", llmReason, s->dl[idx].id);
            PrAddRef(c->refs, "deadline", s->dl[idx].id, s->dl[idx].node_type);
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.8;
            return 1;
        }
        /* 2. 2 小时内到期 */
        {
            char t2h[32];
            int idx = -1;
            PrTimeAdd(2 * 3600, t2h, sizeof(t2h));
            for (int i = 0; i < s->n_dl; i++)
                if (!s->dl[i].overdue && PrTimeLe(s->dl[i].due_at, t2h)) { idx = i; break; }
            if (idx >= 0) {
                SbInit(&cb, core, sizeof(core));
                SbAdd(&cb, "案件《%s》（id=%s）期限节点 %s（deadline id=%s）将在 2 小时内到期（%s），请及时办理。",
                      ct, s->case_id, s->dl[idx].node_type, s->dl[idx].id, s->dl[idx].due_at);
                PrCopy(c->title, sizeof(c->title), "期限将在2小时内到期");
                c->priority = 4;
                PrFbWrap(c, core, llmReason);
                _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：2小时内到期期限 %s", llmReason, s->dl[idx].id);
                PrAddRef(c->refs, "deadline", s->dl[idx].id, s->dl[idx].node_type);
                PrAddRef(c->refs, "case", s->case_id, ct);
                c->should_push = 1; c->confidence = 0.8;
                return 1;
            }
        }
        /* 3. critical 质控告警 */
        if (s->qc_critical > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 条未处理的 critical 审讯质控告警（最近 alert id=%s，rule_id=%s，%s），请复核。",
                  ct, s->case_id, s->qc_critical, s->qc_id, s->qc_rule, s->qc_title);
            PrCopy(c->title, sizeof(c->title), "审讯质控严重告警待处理");
            c->priority = 4;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：critical 质控告警 %s", llmReason, s->qc_id);
            if (s->qc_meeting[0]) PrAddRef(c->refs, "meeting", s->qc_meeting, "相关审讯会议");
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.8;
            return 1;
        }
        /* 4. KG 冲突 */
        if (s->kg_pending > 0 && s->n_kg > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 条待处理知识图谱冲突：kg_conflict id=%s，%s.%s：%s → %s，请确认保留哪条事实。",
                  ct, s->case_id, s->kg_pending, s->kg[0].id, s->kg[0].subject, s->kg[0].predicate,
                  s->kg[0].old_o, s->kg[0].new_o);
            PrCopy(c->title, sizeof(c->title), "知识图谱存在待处理冲突");
            c->priority = 3;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：KG冲突 %s", llmReason, s->kg[0].id);
            PrAddRef(c->refs, "kg_conflict", s->kg[0].id, s->kg[0].subject);
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.75;
            return 1;
        }
        /* 5. 证据缺哈希 */
        if (s->ev_nohash > 0 && s->n_ev_nohash > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 项证据缺少哈希（如 evidence id=%s），请补录/复核以保证证据完整性。",
                  ct, s->case_id, s->ev_nohash, s->ev_nohash_id[0]);
            PrCopy(c->title, sizeof(c->title), "证据缺少哈希");
            c->priority = 3;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：证据缺哈希 %s", llmReason, s->ev_nohash_id[0]);
            PrAddRef(c->refs, "evidence", s->ev_nohash_id[0], "缺少哈希的证据");
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.75;
            return 1;
        }
        /* 6. 待确认提案 */
        if (s->prop_pending > 0 && s->n_prop > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 条待确认写操作提案（proposal id=%s，tool=%s，args=%s），请确认或拒绝。",
                  ct, s->case_id, s->prop_pending, s->prop[0].id, s->prop[0].tool, s->prop[0].args);
            PrCopy(c->title, sizeof(c->title), "有待确认的写操作提案");
            c->priority = 2;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：待确认提案 %s", llmReason, s->prop[0].id);
            PrAddRef(c->refs, "proposal", s->prop[0].id, s->prop[0].tool);
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.7;
            return 1;
        }
        /* 7. 证据未封存 */
        if (s->ev_unsealed > 0 && s->n_ev_unsealed > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）有 %d 项证据尚未封存（如 evidence id=%s），建议检查状态并办理封存。",
                  ct, s->case_id, s->ev_unsealed, s->ev_unsealed_id[0]);
            PrCopy(c->title, sizeof(c->title), "证据尚未封存");
            c->priority = 2;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：证据未封存 %s", llmReason, s->ev_unsealed_id[0]);
            PrAddRef(c->refs, "evidence", s->ev_unsealed_id[0], "未封存的证据");
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.7;
            return 1;
        }
        /* 8. 现场采集检查表缺项 */
        if (s->cap_total > 0 && s->cap_missing[0]) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "案件《%s》（id=%s）已采集 %d 项，现场照相检查表缺少：%s，建议补充采集。",
                  ct, s->case_id, s->cap_total, s->cap_missing);
            PrCopy(c->title, sizeof(c->title), "现场采集检查表缺项");
            c->priority = 2;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：采集检查表缺项 %s", llmReason, s->cap_missing);
            if (s->cap_last_id[0]) PrAddRef(c->refs, "capture", s->cap_last_id, s->cap_last_title[0] ? s->cap_last_title : s->cap_last_type);
            PrAddRef(c->refs, "case", s->case_id, ct);
            c->should_push = 1; c->confidence = 0.65;
            return 1;
        }
    } else {
        /* 全局态势规则 */
        if (s->g_dl_overdue > 0 && s->g_dl_has) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 项未结期限已超期，最近：%s（deadline id=%s，case_id=%s，到期 %s）。请尽快处置。",
                  s->g_dl_overdue, s->g_dl_node, s->g_dl_id, s->g_dl_case, s->g_dl_due);
            PrCopy(c->title, sizeof(c->title), "全局期限超期预警");
            c->priority = 5;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局超期期限", llmReason);
            PrAddRef(c->refs, "deadline", s->g_dl_id, s->g_dl_node);
            if (s->g_dl_case[0]) PrAddRef(c->refs, "case", s->g_dl_case, "关联案件");
            c->should_push = 1; c->confidence = 0.8;
            return 1;
        }
        if (s->g_dl_urgent > 0 && s->g_dl_has) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 项期限将在 2 小时内到期，最近：%s（deadline id=%s，case_id=%s，到期 %s）。",
                  s->g_dl_urgent, s->g_dl_node, s->g_dl_id, s->g_dl_case, s->g_dl_due);
            PrCopy(c->title, sizeof(c->title), "全局期限2小时内到期");
            c->priority = 4;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局2小时内到期期限", llmReason);
            PrAddRef(c->refs, "deadline", s->g_dl_id, s->g_dl_node);
            if (s->g_dl_case[0]) PrAddRef(c->refs, "case", s->g_dl_case, "关联案件");
            c->should_push = 1; c->confidence = 0.8;
            return 1;
        }
        if (s->g_qc_critical > 0) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 条未处理的 critical 审讯质控告警（最近 alert id=%s，rule_id=%s，%s）。",
                  s->g_qc_critical, s->g_qc_id, s->g_qc_rule, s->g_qc_title);
            PrCopy(c->title, sizeof(c->title), "全局审讯质控严重告警");
            c->priority = 4;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局 critical 质控告警", llmReason);
            if (s->g_qc_meeting[0]) PrAddRef(c->refs, "meeting", s->g_qc_meeting, "相关审讯会议");
            if (s->g_qc_case[0]) PrAddRef(c->refs, "case", s->g_qc_case, "关联案件");
            c->should_push = 1; c->confidence = 0.8;
            return 1;
        }
        if (s->g_kg_pending > 0 && s->g_kg_id[0]) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 条待处理知识图谱冲突（最近 kg_conflict id=%s，case_id=%s）。",
                  s->g_kg_pending, s->g_kg_id, s->g_kg_case);
            PrCopy(c->title, sizeof(c->title), "知识图谱存在待处理冲突");
            c->priority = 3;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局KG冲突", llmReason);
            PrAddRef(c->refs, "kg_conflict", s->g_kg_id, "知识图谱冲突");
            if (s->g_kg_case[0]) PrAddRef(c->refs, "case", s->g_kg_case, "关联案件");
            c->should_push = 1; c->confidence = 0.7;
            return 1;
        }
        if (s->g_prop_pending > 0 && s->g_prop_id[0]) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 条待确认写操作提案（最近 proposal id=%s，case_id=%s，tool=%s）。",
                  s->g_prop_pending, s->g_prop_id, s->g_prop_case, s->g_prop_tool);
            PrCopy(c->title, sizeof(c->title), "有待确认的写操作提案");
            c->priority = 2;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局待确认提案", llmReason);
            PrAddRef(c->refs, "proposal", s->g_prop_id, s->g_prop_tool);
            if (s->g_prop_case[0]) PrAddRef(c->refs, "case", s->g_prop_case, "关联案件");
            c->should_push = 1; c->confidence = 0.65;
            return 1;
        }
        if (s->g_dl_72h > 0 && s->g_dl_has) {
            SbInit(&cb, core, sizeof(core));
            SbAdd(&cb, "全局有 %d 项期限将在 72 小时内到期，最近：%s（deadline id=%s，case_id=%s，到期 %s）。",
                  s->g_dl_72h, s->g_dl_node, s->g_dl_id, s->g_dl_case, s->g_dl_due);
            PrCopy(c->title, sizeof(c->title), "临近期限提醒");
            c->priority = 2;
            PrFbWrap(c, core, llmReason);
            _snprintf(c->reasoning, sizeof(c->reasoning), "离线规则模式：%s；规则命中：全局72小时内到期期限", llmReason);
            PrAddRef(c->refs, "deadline", s->g_dl_id, s->g_dl_node);
            if (s->g_dl_case[0]) PrAddRef(c->refs, "case", s->g_dl_case, "关联案件");
            c->should_push = 1; c->confidence = 0.65;
            return 1;
        }
    }
    PrCandFree(c);
    return 0;
}

static const char* PR_LLM_SYSTEM =
    "你是“犀照”的主动研判助手，根据全局态势快照与闻简端用户当前操作，判断此刻是否需要给闻简端一条安静、不打扰、真正有用的提示。\n"
    "规则：\n"
    "1. 只能引用快照中真实出现的数据与 ID，禁止编造任何案件/证据/期限/文书/会议/标注/采集/提案/KG冲突等 ID；快照中没有的信息不要猜测。\n"
    "2. refs 中每一项的 type 必须是 case/evidence/deadline/document/meeting/annotation/capture/proposal/kg_conflict 之一，id 必须直接来自快照。\n"
    "3. suggested_commands 的 commandId 必须来自给定能力目录白名单，params 必须符合对应参数类型；不确定就不要给命令。\n"
    "4. 用户正在会议录音/暂停/三维扫描/协同扫描/采集时，除非紧急（期限<=2h/超期/critical 质控告警），否则不要打扰。\n"
    "5. 若无需提示，返回 should_push=false。宁可少推，不要刷屏；不要重复用户已知信息。\n"
    "6. 必须只输出一个严格 JSON 对象（UTF-8，禁止 Markdown 代码块，禁止额外文字），字段：\n"
    "{\"should_push\":true|false,\"title\":\"...\",\"body\":\"...\",\"kind\":\"info|hint|action|file|record\","
    "\"refs\":[{\"type\":\"...\",\"id\":\"...\",\"label\":\"...\"}],\"suggested_commands\":[{\"commandId\":\"...\",\"params\":{}}],"
    "\"priority\":1-5,\"interruption_cost\":1-5,\"confidence\":0.0-1.0,\"reasoning\":\"...\"}\n";

static cJSON* PrParseFirstObj(const char* s) {
    if (!s) return NULL;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    {
        cJSON* direct = cJSON_Parse(s);
        if (direct) {
            if (cJSON_IsObject(direct)) return direct;
            cJSON_Delete(direct);
        }
    }
    for (const char* p = s; *p; p++) {
        if (*p != '{') continue;
        int depth = 0, inStr = 0, esc = 0;
        const char* end = NULL;
        for (const char* q = p; *q; q++) {
            char c = *q;
            if (inStr) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') inStr = 0;
            } else {
                if (c == '"') inStr = 1;
                else if (c == '{') depth++;
                else if (c == '}') {
                    depth--;
                    if (depth == 0) { end = q; break; }
                }
            }
        }
        if (!end) return NULL;
        {
            size_t len = (size_t)(end - p + 1);
            char* sub = (char*)malloc(len + 1);
            cJSON* obj;
            if (!sub) return NULL;
            memcpy(sub, p, len);
            sub[len] = 0;
            obj = cJSON_Parse(sub);
            free(sub);
            if (obj && cJSON_IsObject(obj)) return obj;
            if (obj) cJSON_Delete(obj);
        }
    }
    return NULL;
}

/* 返回 1=合法推送候选；0=合法响应但决定不推送；-1=LLM 输出非法/失败（可走 fallback） */
static int PrParseLlmOutput(const char* raw, PushCand* c, double* confOut, char* reason, int rcap) {
    cJSON* root = PrParseFirstObj(raw);
    int ret = -1;
    if (confOut) *confOut = 0;
    if (!root) {
        if (reason && rcap > 0) _snprintf(reason, (size_t)rcap, "LLM 输出非合法 JSON");
        return -1;
    }
    {
        cJSON* sp = cJSON_GetObjectItemCaseSensitive(root, "should_push");
        int should = 0;
        double conf;
        if (sp && cJSON_IsTrue(sp)) should = 1;
        else if (sp && cJSON_IsNumber(sp) && sp->valuedouble != 0) should = 1;
        conf = PrJNumD(root, "confidence", 0.0);
        if (!(conf >= 0)) conf = 0;
        if (conf > 1) conf = 1;
        if (confOut) *confOut = conf;
        if (!should) {
            if (reason && rcap > 0) _snprintf(reason, (size_t)rcap, "should_push=false");
            ret = 0;
            goto done;
        }
        if (conf < 0.55) {
            if (reason && rcap > 0) _snprintf(reason, (size_t)rcap, "confidence_low(%.3f<0.55)", conf);
            ret = 0;
            goto done;
        }
        {
            char title[200] = "", body[1500] = "", kind[24] = "hint", rsn[600] = "";
            int priority;
            cJSON* refsOut = cJSON_CreateArray();
            cJSON* cmdsOut = cJSON_CreateArray();
            cJSON* rj;
            cJSON* cj;
            PrCleanField(PrJStr(root, "title"), title, sizeof(title), 1);
            PrCleanField(PrJStr(root, "body"), body, sizeof(body), 0);
            PrCleanField(PrJStr(root, "kind"), kind, sizeof(kind), 1);
            if (!PrKindValid(kind)) PrCopy(kind, sizeof(kind), "hint");
            if (!title[0] || !body[0]) {
                if (refsOut) cJSON_Delete(refsOut);
                if (cmdsOut) cJSON_Delete(cmdsOut);
                if (reason && rcap > 0) _snprintf(reason, (size_t)rcap, "LLM 输出缺少 title/body");
                ret = -1;
                goto done;
            }
            priority = PrJInt(root, "priority", 2, NULL);
            if (priority < 1) priority = 1;
            if (priority > 5) priority = 5;
            PrCleanField(PrJStr(root, "reasoning"), rsn, sizeof(rsn), 0);

            rj = cJSON_GetObjectItemCaseSensitive(root, "refs");
            if (rj && cJSON_IsArray(rj) && refsOut) {
                int n = 0;
                for (cJSON* it = rj->child; it && n < 8; it = it->next) {
                    char tt[48], ii[160], ll[120];
                    if (!cJSON_IsObject(it)) continue;
                    PrCleanField(PrJStr(it, "type"), tt, sizeof(tt), 1);
                    PrCleanField(PrJStr(it, "id"), ii, sizeof(ii), 1);
                    PrCleanField(PrJStr(it, "label"), ll, sizeof(ll), 1);
                    if (!tt[0] || !ii[0]) continue;
                    PrAddRef(refsOut, tt, ii, ll[0] ? ll : tt);
                    n++;
                }
            }
            cj = cJSON_GetObjectItemCaseSensitive(root, "suggested_commands");
            if (cj && cJSON_IsArray(cj) && cmdsOut) {
                int n = 0;
                for (cJSON* it = cj->child; it && n < 5; it = it->next) {
                    char cid[96];
                    cJSON* params;
                    cJSON* clean = NULL;
                    if (!cJSON_IsObject(it)) continue;
                    PrCleanField(PrJStr(it, "commandId"), cid, sizeof(cid), 1);
                    if (!cid[0] || !IntentCatalogHas(cid)) continue;
                    params = cJSON_GetObjectItemCaseSensitive(it, "params");
                    if (!IntentCatalogValidateParams(cid, params, &clean)) {
                        if (clean) cJSON_Delete(clean);
                        continue;
                    }
                    {
                        cJSON* co = cJSON_CreateObject();
                        if (!co) { if (clean) cJSON_Delete(clean); continue; }
                        cJSON_AddStringToObject(co, "commandId", cid);
                        cJSON_AddItemToObject(co, "params", clean ? clean : cJSON_CreateObject());
                        cJSON_AddItemToArray(cmdsOut, co);
                        n++;
                    }
                }
            }
            if (!refsOut) refsOut = cJSON_CreateArray();
            if (!cmdsOut) cmdsOut = cJSON_CreateArray();
            PrCopy(c->mode, sizeof(c->mode), "llm");
            c->should_push = 1;
            c->confidence = conf;
            c->priority = priority;
            PrCopy(c->title, sizeof(c->title), title);
            PrCopy(c->body, sizeof(c->body), body);
            PrCopy(c->kind, sizeof(c->kind), kind);
            PrCopy(c->reasoning, sizeof(c->reasoning), rsn);
            c->refs = refsOut;
            c->cmds = cmdsOut;
            if (reason && rcap > 0) reason[0] = 0;
            ret = 1;
        }
    }
done:
    cJSON_Delete(root);
    return ret;
}

/* ---- 引用白名单校验 / 去重 / 节流 / 日志 --------------------------------- */

static int PrRefExists(const char* type, const char* id) {
    char sql[128];
    const char* table = NULL;
    char* v;
    if (!type || !type[0] || !id || !id[0] || strlen(id) > 200) return 0;
    if (!strcmp(type, "case")) table = "cases";
    else if (!strcmp(type, "evidence")) {
        v = DbScalar("SELECT 1 FROM evidence WHERE id=? LIMIT 1", (const char*[]){ id }, 1);
        if (v && v[0] == '1') { free(v); return 1; }
        free(v);
        table = "evidence_items";
    }
    else if (!strcmp(type, "deadline")) table = "deadlines";
    else if (!strcmp(type, "document")) table = "documents";
    else if (!strcmp(type, "meeting")) table = "meetings";
    else if (!strcmp(type, "annotation")) table = "scene_annotations";
    else if (!strcmp(type, "capture")) table = "mobile_captures";
    else if (!strcmp(type, "proposal")) table = "agent_proposals";
    else if (!strcmp(type, "kg_conflict")) table = "kg_conflicts";
    else if (!strcmp(type, "kg_fact")) table = "kg_facts";
    else if (!strcmp(type, "suggestion")) table = "agent_suggestions";
    else if (!strcmp(type, "scene_model")) table = "scene_models";
    else if (!strcmp(type, "scan_session")) table = "scan_sessions";
    else if (!strcmp(type, "qc_alert")) table = "interrogation_qc_alerts";
    else return 0;
    _snprintf(sql, sizeof(sql), "SELECT 1 FROM %s WHERE id=? LIMIT 1", table);
    sql[sizeof(sql) - 1] = 0;
    v = DbScalar(sql, (const char*[]){ id }, 1);
    {
        int ok = (v && v[0] == '1');
        free(v);
        return ok;
    }
}

static void PrNormTitle(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    for (int i = 0; in[i] && j < cap - 4; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c < 0x80) {
            if (c == '.' || c == ',' || c == ';' || c == ':' || c == '!' || c == '?' ||
                c == '(' || c == ')' || c == '[' || c == ']' || c == '"' || c == '\'' ||
                c == '-' || c == '_' || c == '|' || c == '/') continue;
            if (c >= 'A' && c <= 'Z') c += 32;
        }
        out[j++] = (char)c;
    }
    out[j] = 0;
}

static void PrDedupeKey(const char* device, const char* case_id, const char* kind,
                        const char* title, cJSON* refs, char out[65]) {
    char normTitle[200];
    char parts[8][220];
    int np = 0;
    char canon[2048];
    int len = 0;
    PrNormTitle(title, normTitle, sizeof(normTitle));
    if (refs && cJSON_IsArray(refs)) {
        for (cJSON* it = refs->child; it && np < 8; it = it->next) {
            const char* t = PrJStr(it, "type");
            const char* id = PrJStr(it, "id");
            if (!t[0] || !id[0]) continue;
            _snprintf(parts[np], sizeof(parts[np]), "%s:%s", t, id);
            parts[np][sizeof(parts[np]) - 1] = 0;
            np++;
        }
    }
    for (int i = 0; i < np; i++)
        for (int k = i + 1; k < np; k++)
            if (strcmp(parts[i], parts[k]) > 0) {
                char tmp[220];
                memcpy(tmp, parts[i], sizeof(tmp));
                memcpy(parts[i], parts[k], sizeof(tmp));
                memcpy(parts[k], tmp, sizeof(tmp));
            }
    canon[0] = 0;
    len = _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|", device ? device : "", case_id ? case_id : "",
                    kind ? kind : "", normTitle);
    if (len < 0) len = 0;
    for (int i = 0; i < np && len < (int)sizeof(canon) - 8; i++) {
        int n = _snprintf(canon + len, sizeof(canon) - (size_t)len, "%s%s", i ? "," : "", parts[i]);
        if (n < 0 || len + n >= (int)sizeof(canon)) break;
        len += n;
    }
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, out);
}

static int PrActivityBusy(const char* activity) {
    if (!activity) return 0;
    return !strcmp(activity, "meeting_recording") || !strcmp(activity, "meeting_paused") ||
           !strcmp(activity, "scanning_3d") || !strcmp(activity, "cooperate_scan") ||
           !strcmp(activity, "capturing");
}

static void PrLogLocked(const char* dev, const char* mode, int should, double conf,
                        const char* reason, const char* now) {
    char id[64], cf[32], sbuf[8], rb[320];
    const char* ps[7];
    if (!g_db) return;
    NewId("plog", id, sizeof(id));
    _snprintf(cf, sizeof(cf), "%.3f", conf);
    _snprintf(sbuf, sizeof(sbuf), "%d", should);
    PrCleanField(reason, rb, sizeof(rb), 1);
    ps[0] = id; ps[1] = dev ? dev : ""; ps[2] = mode ? mode : "";
    ps[3] = sbuf; ps[4] = cf; ps[5] = rb; ps[6] = now ? now : "";
    DbRun("INSERT INTO push_engine_log(id,device_id,mode,should_push,confidence,reason,created_at) "
          "VALUES(?,?,?,?,?,?,?)", ps, 7);
}

/* ---- 主评估流程（后台线程执行；不持锁调用 LLM） --------------------------- */

void PushEngineEvaluate(const char* device_id) {
    DevSnap* d;
    Snap* s;
    PushCand c;
    char dev[160];
    char tnow[32], t30s[32];
    char llmReason[256] = "";
    char logReason[300] = "";
    int noPushLog = 0;
    double llmConf = 0;
    int useLlm = 0;
    int found;

    if (!device_id || !device_id[0] || !g_db) return;
    PrCleanField(device_id, dev, sizeof(dev), 1);
    if (!dev[0]) return;
    d = (DevSnap*)calloc(1, sizeof(DevSnap));
    s = (Snap*)calloc(1, sizeof(Snap));
    if (!d || !s) { free(d); free(s); return; }
    memset(&c, 0, sizeof(c));
    NowStr(tnow, sizeof(tnow));
    PrTimeAdd(-30, t30s, sizeof(t30s));

    DbLock();
    PresenceEnsureTables();
    found = PrFillSnap(dev, d, s, tnow, t30s);
    DbUnlock();
    if (!found) { free(d); free(s); return; }

    /* 实质态势未变化：不调用大模型、不生成推送（避免定时重复打扰） */
    {
        char mfp[65];
        int skip = 0;
        PrMaterialFp(d, s, mfp);
        DbLock();
        PresenceEnsureTables();
        {
            char* prev = DbScalar("SELECT COALESCE(last_fp,'') FROM push_engine_state WHERE device_id=?", (const char*[]){ dev }, 1);
            if (prev && prev[0] && !strcmp(prev, mfp)) skip = 1;
            free(prev);
        }
        if (!skip && mfp[0]) {
            char tev[32];
            NowStr(tev, sizeof(tev));
            DbRun("INSERT INTO push_engine_state(device_id,last_fp,last_eval_at) VALUES(?,?,?) "
                  "ON CONFLICT(device_id) DO UPDATE SET last_fp=excluded.last_fp,last_eval_at=excluded.last_eval_at",
                  (const char*[]){ dev, mfp, tev }, 3);
        }
        DbUnlock();
        if (skip) { free(d); free(s); return; }
    }

    {
        char envv[16] = "";
        DWORD n = GetEnvironmentVariableA("XIZHAO_PUSH_NO_LLM", envv, sizeof(envv));
        if (n > 0 && envv[0] && strcmp(envv, "0") != 0) {
            PrCopy(llmReason, sizeof(llmReason), "LLM 未配置（XIZHAO_PUSH_NO_LLM 测试开关）");
        } else if (!AiHasDeepSeek()) {
            PrCopy(llmReason, sizeof(llmReason), "LLM 未配置（未设置 DeepSeek API Key）");
        } else {
            useLlm = 1;
        }
    }

    if (useLlm) {
        char* snapTxt = PrBuildSnapshotText(d, s);
        char* ids = IntentCatalogIdsCsv();
        char* out = (char*)malloc(65536);
        int ok = 0;
        if (snapTxt && out) {
            size_t ulen = strlen(snapTxt) + (ids ? strlen(ids) : 0) + 2048;
            char* user = (char*)malloc(ulen);
            if (user) {
                _snprintf(user, ulen,
                    "【全局态势快照】\n%s\n\n【可用 commandId 白名单】（只能从中选择；params 需符合能力目录定义）\n%s\n\n"
                    "【输出要求】只输出严格 JSON 对象；refs 只能引用快照中真实出现的 ID；无需提示时 should_push=false。\n",
                    snapTxt, ids ? ids : "");
                user[ulen - 1] = 0;
                {
                    char err[512] = "";
                    ok = AiJsonSimpleRole("summary", "", PR_LLM_SYSTEM, user, out, 65536, err, sizeof(err));
                    if (!ok) _snprintf(llmReason, sizeof(llmReason), "LLM 调用失败：%s", err[0] ? err : "未知错误");
                }
                free(user);
            } else {
                PrCopy(llmReason, sizeof(llmReason), "内存不足");
            }
        } else {
            PrCopy(llmReason, sizeof(llmReason), "快照构建失败");
        }
        free(snapTxt);
        free(ids);
        if (ok && out) {
            char reason[200] = "";
            int pr = PrParseLlmOutput(out, &c, &llmConf, reason, sizeof(reason));
            if (pr == 1) {
                /* 合法 LLM 推送候选 */
            } else if (pr == 0) {
                noPushLog = 1;
                PrCopy(logReason, sizeof(logReason), reason);
            } else {
                PrCopy(llmReason, sizeof(llmReason), reason[0] ? reason : "LLM 输出非法");
            }
        }
        if (out) free(out);
    }

    if (!c.should_push && !noPushLog) {
        /* 离线规则 fallback：仅在 LLM 不可用/失败/输出非法时使用 */
        if (!PrBuildFallback(d, s, llmReason, &c)) {
            char now2[32];
            NowStr(now2, sizeof(now2));
            _snprintf(logReason, sizeof(logReason), "fallback_no_candidate;%s", llmReason);
            logReason[sizeof(logReason) - 1] = 0;
            DbLock();
            PresenceEnsureTables();
            PrLogLocked(dev, "fallback", 0, 0.0, logReason, now2);
            DbUnlock();
            free(d);
            free(s);
            return;
        }
    }

    if (noPushLog && !c.should_push) {
        char now2[32];
        NowStr(now2, sizeof(now2));
        DbLock();
        PresenceEnsureTables();
        PrLogLocked(dev, "llm", 0, llmConf, logReason, now2);
        DbUnlock();
        free(d);
        free(s);
        return;
    }

    if (c.should_push) {
        char now[32], t60[32], t30m[32], t6h[32], deliver[32] = "";
        char dkey[65] = "";
        char caseForPush[160];
        char pushId[64] = "";
        int inserted = 0;
        NowStr(now, sizeof(now));
        PrTimeAdd(-60, t60, sizeof(t60));
        PrTimeAdd(-1800, t30m, sizeof(t30m));
        PrTimeAdd(-21600, t6h, sizeof(t6h));
        PrCopy(caseForPush, sizeof(caseForPush), s->has_case ? s->case_id : "");

        DbLock();
        PresenceEnsureTables();
        /* 过滤非法 refs（LLM 与 fallback 都校验：type 白名单且 id 在 DB 可查） */
        {
            cJSON* valid = cJSON_CreateArray();
            if (valid && c.refs && cJSON_IsArray(c.refs)) {
                for (cJSON* it = c.refs->child; it; it = it->next) {
                    const char* t = PrJStr(it, "type");
                    const char* id = PrJStr(it, "id");
                    if (t[0] && id[0] && PrRefExists(t, id)) {
                        const char* lb = PrJStr(it, "label");
                        PrAddRef(valid, t, id, lb[0] ? lb : t);
                    }
                }
            }
            if (c.refs) cJSON_Delete(c.refs);
            c.refs = valid ? valid : cJSON_CreateArray();
        }
        if (!strcmp(c.mode, "llm") && cJSON_GetArraySize(c.refs) == 0 && c.confidence < 0.5) {
            PrLogLocked(dev, "llm", 0, c.confidence, "no_valid_refs_low_conf", now);
            goto commit_done;
        }
        if (!cJSON_IsArray(c.refs)) c.refs = cJSON_CreateArray();
        if (!c.cmds || !cJSON_IsArray(c.cmds)) {
            if (c.cmds) cJSON_Delete(c.cmds);
            c.cmds = cJSON_CreateArray();
        }
        PrDedupeKey(dev, caseForPush, c.kind, c.title, c.refs, dkey);
        {
            int dup = DbInt("SELECT COUNT(*) FROM device_pushes WHERE dedupe_key=? "
                            "AND datetime(COALESCE(created_at,'')) >= datetime(?)",
                            (const char*[]){ dkey, t6h }, 2);
            if (dup > 0) {
                PrLogLocked(dev, c.mode, 0, c.confidence, "dedupe_6h", now);
                goto commit_done;
            }
        }
        if (c.priority < 4) {
            int n60 = DbInt("SELECT COUNT(*) FROM device_pushes WHERE device_id=? AND mode IN ('llm','fallback') "
                            "AND datetime(COALESCE(created_at,'')) >= datetime(?)",
                            (const char*[]){ dev, t60 }, 2);
            if (n60 > 0) {
                PrLogLocked(dev, c.mode, 0, c.confidence, "throttle_60s", now);
                goto commit_done;
            }
            {
                int n30 = DbInt("SELECT COUNT(*) FROM device_pushes WHERE device_id=? AND mode IN ('llm','fallback') "
                                "AND datetime(COALESCE(created_at,'')) >= datetime(?)",
                                (const char*[]){ dev, t30m }, 2);
                if (n30 >= 6) {
                    PrLogLocked(dev, c.mode, 0, c.confidence, "throttle_30min", now);
                    goto commit_done;
                }
            }
        }
        if (PrActivityBusy(d->activity) && c.priority < 4) PrTimeAdd(120, deliver, sizeof(deliver));
        else PrCopy(deliver, sizeof(deliver), now);
        {
            char* refJson = c.refs ? cJSON_PrintUnformatted(c.refs) : _strdup("[]");
            char* cmdJson = (c.cmds && cJSON_GetArraySize(c.cmds) > 0)
                            ? cJSON_PrintUnformatted(c.cmds) : _strdup("[]");
            char prioStr[8];
            const char* ps[17];
            _snprintf(prioStr, sizeof(prioStr), "%d", c.priority);
            NewId("push", pushId, sizeof(pushId));
            ps[0] = pushId; ps[1] = dev; ps[2] = caseForPush; ps[3] = c.kind; ps[4] = c.title;
            ps[5] = c.body; ps[6] = refJson ? refJson : "[]"; ps[7] = cmdJson ? cmdJson : "[]";
            ps[8] = prioStr; ps[9] = c.mode; ps[10] = c.reasoning; ps[11] = dkey;
            ps[12] = "pending"; ps[13] = deliver; ps[14] = now; ps[15] = ""; ps[16] = "";
            if (DbRun("INSERT INTO device_pushes(id,device_id,case_id,kind,title,body,ref_json,"
                      "suggested_commands_json,priority,mode,reasoning,dedupe_key,status,deliver_after,"
                      "created_at,delivered_at,read_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17)) {
                DbRun("INSERT INTO device_push_state(device_id,last_push_at,fingerprint) VALUES(?,?,?) "
                      "ON CONFLICT(device_id) DO UPDATE SET last_push_at=excluded.last_push_at, "
                      "fingerprint=excluded.fingerprint", (const char*[]){ dev, now, dkey }, 3);
                inserted = 1;
            }
            if (refJson) free(refJson);
            if (cmdJson) free(cmdJson);
        }
        if (inserted) {
            char lr[400];
            _snprintf(lr, sizeof(lr), "pushed p%d %s;%s", c.priority, c.kind, c.reasoning);
            lr[sizeof(lr) - 1] = 0;
            PrLogLocked(dev, c.mode, 1, c.confidence, lr, now);
        } else {
            PrLogLocked(dev, c.mode, 0, c.confidence, "insert_failed", now);
        }
    commit_done:
        DbUnlock();
        if (inserted) {
            char detail[512];
            _snprintf(detail, sizeof(detail),
                      "device=%s|mode=%s|kind=%s|priority=%d|deliver_after=%s|dedupe=%s",
                      dev, c.mode, c.kind, c.priority, deliver, dkey);
            detail[sizeof(detail) - 1] = 0;
            Audit("push_engine", "PRESENCE_PUSH", "device_push", pushId, detail);
            {
                cJSON* ev = cJSON_CreateObject();
                if (ev) {
                    cJSON_AddStringToObject(ev, "id", pushId);
                    cJSON_AddStringToObject(ev, "device_id", dev);
                    cJSON_AddStringToObject(ev, "case_id", caseForPush);
                    cJSON_AddStringToObject(ev, "kind", c.kind);
                    cJSON_AddNumberToObject(ev, "priority", c.priority);
                    cJSON_AddStringToObject(ev, "mode", c.mode);
                    cJSON_AddStringToObject(ev, "deliver_after", deliver);
                    cJSON_AddStringToObject(ev, "dedupe_key", dkey);
                    {
                        char* evj = cJSON_PrintUnformatted(ev);
                        if (evj) { AgentApiPushEvent("PRESENCE_PUSH", evj); free(evj); }
                    }
                    cJSON_Delete(ev);
                }
            }
        }
    }
    PrCandFree(&c);
    free(d);
    free(s);
}

/* ---- 后台线程：触发队列 + 离线扫描 + 每 5 分钟低频重估 -------------------- */

static CRITICAL_SECTION g_pr_qcs;
static INIT_ONCE g_pr_qonce = INIT_ONCE_STATIC_INIT;
static char g_pr_queue[32][160];
static int g_pr_qn = 0;
static HANDLE g_pr_thread = NULL;
static volatile LONG g_pr_stop = 0;
static volatile LONG g_pr_running = 0;

static BOOL CALLBACK PrInitQOnce(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_pr_qcs);
    return TRUE;
}

static void PrQueueInit(void) {
    InitOnceExecuteOnce(&g_pr_qonce, PrInitQOnce, NULL, NULL);
}

void PresenceEnqueueEvaluate(const char* device_id) {
    char dev[160];
    if (!device_id || !device_id[0]) return;
    PrCleanField(device_id, dev, sizeof(dev), 1);
    if (!dev[0]) return;
    PrQueueInit();
    EnterCriticalSection(&g_pr_qcs);
    for (int i = 0; i < g_pr_qn; i++) {
        if (!strcmp(g_pr_queue[i], dev)) { LeaveCriticalSection(&g_pr_qcs); return; }
    }
    if (g_pr_qn < 32) {
        PrCopy(g_pr_queue[g_pr_qn++], 160, dev);
    } else {
        /* 队列满：覆盖最后一个（最新触发优先） */
        PrCopy(g_pr_queue[31], 160, dev);
    }
    LeaveCriticalSection(&g_pr_qcs);
}

static int PrQueuePop(char* out, int cap) {
    int has = 0;
    PrQueueInit();
    EnterCriticalSection(&g_pr_qcs);
    if (g_pr_qn > 0) {
        PrCopy(out, cap, g_pr_queue[0]);
        for (int i = 1; i < g_pr_qn; i++) PrCopy(g_pr_queue[i - 1], 160, g_pr_queue[i]);
        g_pr_qn--;
        has = 1;
    }
    LeaveCriticalSection(&g_pr_qcs);
    return has;
}

static void PrOfflineSweep(void) {
    char cutoff[32];
    if (!g_db) return;
    PrTimeAdd(-30, cutoff, sizeof(cutoff));
    DbLock();
    PresenceEnsureTables();
    DbRun("UPDATE device_presence SET online=0 WHERE COALESCE(online,1)<>0 AND "
          "(COALESCE(last_seen_at,'')='' OR datetime(COALESCE(last_seen_at,'')) < datetime(?))",
          (const char*[]){ cutoff }, 1);
    DbUnlock();
}

static void PrEnqueueOnlineReeval(void) {
    char cutoff[32];
    char ids[16][160];
    int n = 0;
    if (!g_db) return;
    PrTimeAdd(-30, cutoff, sizeof(cutoff));
    DbLock();
    PresenceEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT device_id FROM device_presence WHERE COALESCE(case_id,'')<>'' "
                "AND datetime(COALESCE(last_seen_at,'')) >= datetime(?) "
                "ORDER BY datetime(COALESCE(last_seen_at,'')) DESC LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cutoff, -1, SQLITE_TRANSIENT);
            while (n < 16 && S.step(st) == SQLITE_ROW) PrCopy(ids[n++], 160, PrTxt(st, 0));
            S.finalize(st);
        }
    }
    DbUnlock();
    for (int i = 0; i < n; i++) PresenceEnqueueEvaluate(ids[i]);
}

static DWORD WINAPI PresenceWorkerProc(LPVOID param) {
    ULONGLONG lastOffline = 0, lastLow = 0;
    int first = 1;
    (void)param;
    while (!g_pr_stop) {
        char id[160] = "";
        int has = PrQueuePop(id, sizeof(id));
        if (has) PushEngineEvaluate(id);
        {
            ULONGLONG now = GetTickCount64();
            if (first || now - lastOffline >= 60000) {
                lastOffline = now;
                PrOfflineSweep();
            }
            if (first || now - lastLow >= 300000) {
                lastLow = now;
                PrEnqueueOnlineReeval();
            }
        }
        first = 0;
        if (!g_pr_stop) Sleep(has ? 30 : 120);
    }
    return 0;
}

int PresenceStart(void) {
    PrQueueInit();
    if (g_pr_running) return 1;
    InterlockedExchange(&g_pr_stop, 0);
    g_pr_thread = CreateThread(NULL, 0, PresenceWorkerProc, NULL, 0, NULL);
    if (!g_pr_thread) return 0;
    InterlockedExchange(&g_pr_running, 1);
    return 1;
}

void PresenceStop(void) {
    InterlockedExchange(&g_pr_stop, 1);
    if (g_pr_thread) {
        if (WaitForSingleObject(g_pr_thread, 8000) == WAIT_OBJECT_0) {
            CloseHandle(g_pr_thread);
            g_pr_thread = NULL;
        }
    }
    InterlockedExchange(&g_pr_running, 0);
}

/* ---- POST /presence/update ----------------------------------------------- */

char* PresenceUpdateJson(cJSON* req, int* http_status) {
    char device_id[160], device_name[128], app[80], page[80], activity[80];
    char case_in[160], case_title_in[256], meeting_id[128], evidence_ref[256], session_id[128];
    char detail[4096] = "";
    char now[32];
    int need_eval = 0;
    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req))
        return PrErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象", http_status);

    PrCleanField(PrJStr(req, "device_id"), device_id, sizeof(device_id), 1);
    if (!device_id[0]) return PrErrJson("E_BAD_REQUEST", "缺少 device_id", http_status);
    PrCleanField(PrJStr(req, "device_name"), device_name, sizeof(device_name), 1);
    PrCleanField(PrJStr(req, "app"), app, sizeof(app), 1);
    PrCleanField(PrJStr(req, "page"), page, sizeof(page), 1);
    PrCleanField(PrJStr(req, "activity"), activity, sizeof(activity), 1);
    PrCleanField(PrJStr(req, "case_id"), case_in, sizeof(case_in), 1);
    PrCleanField(PrJStr(req, "case_title"), case_title_in, sizeof(case_title_in), 1);
    PrCleanField(PrJStr(req, "meeting_id"), meeting_id, sizeof(meeting_id), 1);
    PrCleanField(PrJStr(req, "evidence_ref"), evidence_ref, sizeof(evidence_ref), 1);
    PrCleanField(PrJStr(req, "session_id"), session_id, sizeof(session_id), 1);
    {
        cJSON* dj = cJSON_GetObjectItemCaseSensitive(req, "detail");
        if (dj && (cJSON_IsObject(dj) || cJSON_IsArray(dj))) {
            char* js = cJSON_PrintUnformatted(dj);
            if (js) { PrClipUtf8(detail, sizeof(detail), js); free(js); }
        } else if (dj && cJSON_IsString(dj) && dj->valuestring) {
            PrClipUtf8(detail, sizeof(detail), dj->valuestring);
        }
    }
    NowStr(now, sizeof(now));

    DbLock();
    PresenceEnsureTables();
    {
        char case_id[160] = "", case_title[256] = "";
        if (case_in[0]) {
            char* cid = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_in }, 1);
            if (!cid || !cid[0]) {
                free(cid);
                cid = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                               (const char*[]){ case_in }, 1);
            }
            if (cid && cid[0]) {
                char* t;
                PrCopy(case_id, sizeof(case_id), cid);
                t = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=?", (const char*[]){ cid }, 1);
                PrCopy(case_title, sizeof(case_title), case_title_in[0] ? case_title_in : (t ? t : ""));
                free(t);
            } else {
                PrCopy(case_id, sizeof(case_id), case_in);
                PrCopy(case_title, sizeof(case_title), case_title_in);
            }
            free(cid);
        }
        {
            sqlite3_stmt* st = NULL;
            int isNew = 1, changed = 0, gap60 = 0;
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(page,''),COALESCE(activity,''),COALESCE(case_id,''),"
                    "COALESCE(evidence_ref,''),COALESCE(last_seen_at,'') "
                    "FROM device_presence WHERE device_id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, device_id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    isNew = 0;
                    if (strcmp(PrTxt(st, 0), page) != 0) changed = 1;
                    if (strcmp(PrTxt(st, 1), activity) != 0) changed = 1;
                    if (strcmp(PrTxt(st, 2), case_id) != 0) changed = 1;
                    if (strcmp(PrTxt(st, 3), evidence_ref) != 0) changed = 1;
                    {
                        char oldseen[40], cutoff[32];
                        PrNormTime(PrTxt(st, 4), oldseen, sizeof(oldseen));
                        PrTimeAdd(-60, cutoff, sizeof(cutoff));
                        if (oldseen[0] && strcmp(oldseen, cutoff) < 0) gap60 = 1;
                    }
                }
                S.finalize(st);
            }
            {
                const char* ps[14];
                ps[0] = device_id; ps[1] = device_name; ps[2] = app; ps[3] = page; ps[4] = activity;
                ps[5] = case_id; ps[6] = case_title; ps[7] = meeting_id; ps[8] = evidence_ref;
                ps[9] = detail; ps[10] = session_id; ps[11] = "1"; ps[12] = now; ps[13] = now;
                DbRun("INSERT INTO device_presence(device_id,device_name,app,page,activity,case_id,case_title,"
                      "meeting_id,evidence_ref,detail_json,session_id,online,last_seen_at,updated_at) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(device_id) DO UPDATE SET "
                      "device_name=excluded.device_name,app=excluded.app,page=excluded.page,activity=excluded.activity,"
                      "case_id=excluded.case_id,case_title=excluded.case_title,meeting_id=excluded.meeting_id,"
                      "evidence_ref=excluded.evidence_ref,detail_json=excluded.detail_json,"
                      "session_id=excluded.session_id,online=1,last_seen_at=excluded.last_seen_at,"
                      "updated_at=excluded.updated_at", ps, 14);
            }
            need_eval = (isNew || changed || gap60);
        }
    }
    DbUnlock();
    if (need_eval) PresenceEnqueueEvaluate(device_id);
    {
        cJSON* o = cJSON_CreateObject();
        char* out;
        if (!o) return PrErrJson("E_INTERNAL", "内存不足", http_status);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "server_time", now);
        out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out ? out : PrErrJson("E_INTERNAL", "序列化失败", http_status);
    }
}

/* ---- GET /devices/presence 与动作 presence.list --------------------------- */

char* PresenceDevicesJson(void) {
    char now[32], cutoff[32];
    cJSON* root;
    cJSON* arr;
    sqlite3_stmt* st = NULL;
    NowStr(now, sizeof(now));
    PrTimeAdd(-30, cutoff, sizeof(cutoff));
    root = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return NULL; }
    DbLock();
    PresenceEnsureTables();
    DbRun("UPDATE device_presence SET online=0 WHERE COALESCE(online,1)<>0 AND "
          "(COALESCE(last_seen_at,'')='' OR datetime(COALESCE(last_seen_at,'')) < datetime(?))",
          (const char*[]){ cutoff }, 1);
    if (S.prepare_v2(g_db,
            "SELECT device_id,COALESCE(device_name,''),COALESCE(app,''),COALESCE(page,''),COALESCE(activity,''),"
            "COALESCE(case_id,''),COALESCE(NULLIF(case_title,''),"
            "(SELECT COALESCE(title,'') FROM cases WHERE cases.id=device_presence.case_id),''),"
            "COALESCE(meeting_id,''),COALESCE(evidence_ref,''),COALESCE(detail_json,''),COALESCE(session_id,''),"
            "CASE WHEN datetime(COALESCE(last_seen_at,'')) >= datetime(?) THEN 1 ELSE 0 END,"
            "COALESCE(last_seen_at,''),COALESCE(updated_at,'') "
            "FROM device_presence ORDER BY datetime(COALESCE(last_seen_at,'')) DESC, rowid DESC LIMIT 200",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cutoff, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* rawDetail;
            if (!o) continue;
            cJSON_AddStringToObject(o, "device_id", PrTxt(st, 0));
            cJSON_AddStringToObject(o, "device_name", PrTxt(st, 1));
            cJSON_AddStringToObject(o, "app", PrTxt(st, 2));
            cJSON_AddStringToObject(o, "page", PrTxt(st, 3));
            cJSON_AddStringToObject(o, "activity", PrTxt(st, 4));
            cJSON_AddStringToObject(o, "case_id", PrTxt(st, 5));
            cJSON_AddStringToObject(o, "case_title", PrTxt(st, 6));
            cJSON_AddStringToObject(o, "meeting_id", PrTxt(st, 7));
            cJSON_AddStringToObject(o, "evidence_ref", PrTxt(st, 8));
            rawDetail = PrTxt(st, 9);
            if (rawDetail[0]) {
                cJSON* dp = cJSON_Parse(rawDetail);
                if (dp) cJSON_AddItemToObject(o, "detail", dp);
                else cJSON_AddStringToObject(o, "detail", rawDetail);
            } else {
                cJSON_AddItemToObject(o, "detail", cJSON_CreateObject());
            }
            cJSON_AddStringToObject(o, "session_id", PrTxt(st, 10));
            cJSON_AddBoolToObject(o, "online", S.column_int(st, 11) ? 1 : 0);
            cJSON_AddStringToObject(o, "last_seen_at", PrTxt(st, 12));
            cJSON_AddStringToObject(o, "updated_at", PrTxt(st, 13));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "server_time", now);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "devices", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out;
    }
}

/* ---- 推送 JSON 行构造 ------------------------------------------------------ */

#define PR_PUSH_COLS "id,device_id,COALESCE(case_id,''),COALESCE(kind,'hint'),COALESCE(title,'')," \
    "COALESCE(body,''),COALESCE(ref_json,''),COALESCE(suggested_commands_json,'')," \
    "COALESCE(priority,2),COALESCE(mode,''),COALESCE(reasoning,''),COALESCE(status,'pending')," \
    "COALESCE(deliver_after,''),COALESCE(created_at,''),COALESCE(delivered_at,'')," \
    "COALESCE(read_at,''),COALESCE(dedupe_key,'')"

static cJSON* PrPushRowJson(sqlite3_stmt* st, const char* overrideStatus, const char* overrideDelivered) {
    cJSON* o = cJSON_CreateObject();
    const char* status;
    const char* delivered;
    const char* rawRef;
    const char* rawCmds;
    if (!o) return NULL;
    status = overrideStatus ? overrideStatus : PrTxt(st, 11);
    delivered = overrideDelivered ? overrideDelivered : PrTxt(st, 14);
    rawRef = PrTxt(st, 6);
    rawCmds = PrTxt(st, 7);
    cJSON_AddStringToObject(o, "id", PrTxt(st, 0));
    cJSON_AddStringToObject(o, "device_id", PrTxt(st, 1));
    cJSON_AddStringToObject(o, "case_id", PrTxt(st, 2));
    cJSON_AddStringToObject(o, "kind", PrTxt(st, 3));
    cJSON_AddStringToObject(o, "title", PrTxt(st, 4));
    cJSON_AddStringToObject(o, "body", PrTxt(st, 5));

    {
        cJSON* parsed = rawRef[0] ? cJSON_Parse(rawRef) : NULL;
        if (parsed && cJSON_IsArray(parsed)) {
            cJSON* first = cJSON_GetArrayItem(parsed, 0);
            if (first) cJSON_AddItemToObject(o, "ref", cJSON_Duplicate(first, 1));
            else cJSON_AddNullToObject(o, "ref");
            cJSON_AddItemToObject(o, "refs", parsed);
            parsed = NULL;
        } else if (parsed && cJSON_IsObject(parsed)) {
            cJSON* arr = cJSON_CreateArray();
            cJSON_AddItemToObject(o, "ref", cJSON_Duplicate(parsed, 1));
            if (arr) {
                cJSON_AddItemToArray(arr, parsed);
                parsed = NULL;
                cJSON_AddItemToObject(o, "refs", arr);
            } else {
                cJSON_Delete(parsed);
                parsed = NULL;
                cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
            }
        } else if (parsed && (cJSON_IsString(parsed) || cJSON_IsNumber(parsed) || cJSON_IsBool(parsed))) {
            cJSON_AddItemToObject(o, "ref", parsed);
            parsed = NULL;
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        } else {
            if (parsed) cJSON_Delete(parsed);
            if (rawRef[0]) cJSON_AddStringToObject(o, "ref", rawRef);
            else cJSON_AddNullToObject(o, "ref");
            cJSON_AddItemToObject(o, "refs", cJSON_CreateArray());
        }
    }
    {
        cJSON* cmds = rawCmds[0] ? cJSON_Parse(rawCmds) : NULL;
        if (cmds && cJSON_IsArray(cmds)) cJSON_AddItemToObject(o, "suggested_commands", cmds);
        else {
            if (cmds) cJSON_Delete(cmds);
            cJSON_AddItemToObject(o, "suggested_commands", cJSON_CreateArray());
        }
    }
    cJSON_AddNumberToObject(o, "priority", S.column_int(st, 8));
    cJSON_AddStringToObject(o, "mode", PrTxt(st, 9));
    if (PrTxt(st, 10)[0]) cJSON_AddStringToObject(o, "reasoning", PrTxt(st, 10));
    cJSON_AddStringToObject(o, "status", status);
    cJSON_AddStringToObject(o, "deliver_after", PrTxt(st, 12));
    cJSON_AddStringToObject(o, "created_at", PrTxt(st, 13));
    cJSON_AddStringToObject(o, "delivered_at", delivered);
    cJSON_AddStringToObject(o, "read_at", PrTxt(st, 15));
    cJSON_AddStringToObject(o, "dedupe_key", PrTxt(st, 16));
    return o;
}

/* ---- GET /presence/push?device_id=&since= -------------------------------- */

char* PresencePullJson(const char* device_id, const char* since, int* http_status) {
    char dev[160], now[32], sinceCopy[128];
    cJSON* root;
    cJSON* arr;
    sqlite3_stmt* st = NULL;
    char cacheIds[20][80];
    int ncache = 0;

    if (http_status) *http_status = 200;
    PrCleanField(device_id, dev, sizeof(dev), 1);
    if (!dev[0]) return PrErrJson("E_BAD_REQUEST", "缺少 device_id", http_status);
    NowStr(now, sizeof(now));
    PrCleanField(since, sinceCopy, sizeof(sinceCopy), 1);

    root = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return NULL; }

    DbLock();
    PresenceEnsureTables();
    {
        char sql[1024];
        long long sinceRowid = 0;
        int sinceIsId = 0;
        if (sinceCopy[0]) {
            sqlite3_stmt* s2 = NULL;
            if (S.prepare_v2(g_db, "SELECT rowid FROM device_pushes WHERE id=? AND device_id=? LIMIT 1",
                             -1, &s2, NULL) == SQLITE_OK) {
                S.bind_text(s2, 1, sinceCopy, -1, SQLITE_TRANSIENT);
                S.bind_text(s2, 2, dev, -1, SQLITE_TRANSIENT);
                if (S.step(s2) == SQLITE_ROW) {
                    sinceRowid = S.column_int64(s2, 0);
                    sinceIsId = 1;
                }
                S.finalize(s2);
            }
        }
        {
            const char* base =
                "SELECT " PR_PUSH_COLS " FROM device_pushes WHERE device_id=? "
                "AND status IN ('pending','delivered') "
                "AND (COALESCE(deliver_after,'')='' OR datetime(deliver_after)<=datetime(?))";
            if (sinceIsId) {
                /* 增量拉取：先按 rowid 升序取最早的 20 条再倒序展示，避免突发超过 20 条时较旧推送被永久跳过 */
                const char* sqlSince =
                    "SELECT * FROM ("
                    "SELECT id,device_id,COALESCE(case_id,'') AS case_id,COALESCE(kind,'hint') AS kind,"
                    "COALESCE(title,'') AS title,COALESCE(body,'') AS body,COALESCE(ref_json,'') AS ref_json,"
                    "COALESCE(suggested_commands_json,'') AS suggested_commands_json,COALESCE(priority,2) AS priority,"
                    "COALESCE(mode,'') AS mode,COALESCE(reasoning,'') AS reasoning,COALESCE(status,'pending') AS status,"
                    "COALESCE(deliver_after,'') AS deliver_after,COALESCE(created_at,'') AS created_at,"
                    "COALESCE(delivered_at,'') AS delivered_at,COALESCE(read_at,'') AS read_at,"
                    "COALESCE(dedupe_key,'') AS dedupe_key,rowid AS _rid "
                    "FROM device_pushes WHERE device_id=? AND status IN ('pending','delivered') "
                    "AND (COALESCE(deliver_after,'')='' OR datetime(deliver_after)<=datetime(?)) AND rowid>? "
                    "ORDER BY rowid ASC LIMIT 20"
                    ") ORDER BY datetime(created_at) DESC, priority DESC, _rid DESC";
                _snprintf(sql, sizeof(sql), "%s", sqlSince);
            } else if (sinceCopy[0])
                _snprintf(sql, sizeof(sql), "%s AND datetime(COALESCE(created_at,'')) > datetime(?) ORDER BY datetime(COALESCE(created_at,'')) DESC, priority DESC, rowid DESC LIMIT 20", base);
            else
                _snprintf(sql, sizeof(sql), "%s ORDER BY datetime(COALESCE(created_at,'')) DESC, priority DESC, rowid DESC LIMIT 20", base);
            sql[sizeof(sql) - 1] = 0;
        }
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, dev, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, now, -1, SQLITE_TRANSIENT);
            if (sinceIsId) S.bind_int64(st, 3, sinceRowid);
            else if (sinceCopy[0]) S.bind_text(st, 3, sinceCopy, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                int isPend = !strcmp(PrTxt(st, 11), "pending");
                cJSON* o = PrPushRowJson(st, isPend ? "delivered" : NULL, isPend ? now : NULL);
                if (!o) continue;
                cJSON_AddItemToArray(arr, o);
                if (isPend && ncache < 20) PrCopy(cacheIds[ncache++], 80, PrTxt(st, 0));
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < ncache; i++) {
        DbRun("UPDATE device_pushes SET status='delivered', delivered_at=? "
              "WHERE id=? AND device_id=? AND status='pending'",
              (const char*[]){ now, cacheIds[i], dev }, 3);
    }
    DbUnlock();

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "server_time", now);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "pushes", arr);
    cJSON_AddItemToObject(root, "items", cJSON_Duplicate(arr, 1));
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out;
    }
}

/* ---- POST /presence/push/ack ---------------------------------------------- */

char* PresenceAckJson(cJSON* req, int require_device, int* http_status) {
    char dev[160] = "", action[24] = "", now[32];
    cJSON* ids;
    int n, updated = 0;

    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req))
        return PrErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象", http_status);
    PrCleanField(PrJStr(req, "device_id"), dev, sizeof(dev), 1);
    if (require_device && !dev[0]) return PrErrJson("E_BAD_REQUEST", "缺少 device_id", http_status);
    PrCleanField(PrJStr(req, "action"), action, sizeof(action), 1);
    if (!action[0]) PrCopy(action, sizeof(action), "read");
    if (!strcmp(action, "dismiss")) PrCopy(action, sizeof(action), "dismissed");
    if (strcmp(action, "read") && strcmp(action, "dismissed"))
        return PrErrJson("E_BAD_REQUEST", "action 仅支持 read 或 dismissed", http_status);
    ids = cJSON_GetObjectItemCaseSensitive(req, "ids");
    if (!ids || !cJSON_IsArray(ids)) return PrErrJson("E_BAD_REQUEST", "缺少 ids 数组", http_status);
    n = cJSON_GetArraySize(ids);
    if (n <= 0) return PrErrJson("E_BAD_REQUEST", "ids 不能为空", http_status);
    if (n > 500) n = 500;

    NowStr(now, sizeof(now));
    DbLock();
    PresenceEnsureTables();
    for (int i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(ids, i);
        char id[160];
        int ch = 0;
        if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
        PrCleanField(it->valuestring, id, sizeof(id), 1);
        if (!id[0]) continue;
        if (!strcmp(action, "read")) {
            if (dev[0])
                DbRunEx("UPDATE device_pushes SET status='read', read_at=? WHERE id=? AND device_id=?",
                        (const char*[]){ now, id, dev }, 3, &ch);
            else
                DbRunEx("UPDATE device_pushes SET status='read', read_at=? WHERE id=?",
                        (const char*[]){ now, id }, 2, &ch);
        } else {
            if (dev[0])
                DbRunEx("UPDATE device_pushes SET status='dismissed' WHERE id=? AND device_id=?",
                        (const char*[]){ id, dev }, 2, &ch);
            else
                DbRunEx("UPDATE device_pushes SET status='dismissed' WHERE id=?",
                        (const char*[]){ id }, 1, &ch);
        }
        updated += ch;
    }
    DbUnlock();
    if (updated > 0) Audit("push_engine", "PRESENCE_PUSH_ACK", "device_push", dev, action);
    {
        cJSON* o = cJSON_CreateObject();
        char msg[64], *out;
        if (!o) return PrErrJson("E_INTERNAL", "内存不足", http_status);
        _snprintf(msg, sizeof(msg), "已更新 %d 条", updated);
        msg[sizeof(msg) - 1] = 0;
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "updated", updated);
        cJSON_AddStringToObject(o, "message", msg);
        out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out ? out : PrErrJson("E_INTERNAL", "序列化失败", http_status);
    }
}

/* ---- GET /presence/pushes 与动作 push.list ------------------------------- */

char* PresencePushesJson(const char* device_id, const char* case_id,
                         const char* status, const char* kind,
                         int limit, int* http_status) {
    char dev[160], cid[160], stt[32], knd[32], now[32];
    cJSON* root;
    cJSON* arr;
    sqlite3_stmt* st = NULL;
    if (http_status) *http_status = 200;
    PrCleanField(device_id, dev, sizeof(dev), 1);
    PrCleanField(case_id, cid, sizeof(cid), 1);
    PrCleanField(status, stt, sizeof(stt), 1);
    PrCleanField(kind, knd, sizeof(knd), 1);
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;
    NowStr(now, sizeof(now));
    root = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return NULL; }
    DbLock();
    PresenceEnsureTables();
    if (S.prepare_v2(g_db,
            "SELECT " PR_PUSH_COLS " FROM device_pushes WHERE (?='' OR device_id=?) "
            "AND (?='' OR case_id=?) AND (?='' OR status=?) AND (?='' OR kind=?) "
            "ORDER BY datetime(COALESCE(created_at,'')) DESC, rowid DESC LIMIT ?",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, dev, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, dev, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 4, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 5, stt, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 6, stt, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 7, knd, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 8, knd, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 9, (long long)limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = PrPushRowJson(st, NULL, NULL);
            if (o) cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "server_time", now);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "pushes", arr);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out;
    }
}

/* ---- POST /push/send 与动作 push.send ------------------------------------- */

char* PresencePushSendJson(cJSON* req, int* http_status) {
    char device_id[160], title[200], body[1600], kind[24], case_id[160];
    char refJson[2048] = "";
    int priority = 2, present = 0;
    char now[32], id[64], dkey[80], prioStr[8], detail[512];
    int ok = 0;

    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req))
        return PrErrJson("E_BAD_REQUEST", "请求体必须是 JSON 对象", http_status);
    PrCleanField(PrJStr(req, "device_id"), device_id, sizeof(device_id), 1);
    if (!device_id[0]) return PrErrJson("E_BAD_REQUEST", "缺少 device_id", http_status);
    PrCleanField(PrJStr(req, "title"), title, sizeof(title), 1);
    if (!title[0]) return PrErrJson("E_BAD_REQUEST", "缺少 title", http_status);
    PrCleanField(PrJStr(req, "body"), body, sizeof(body), 0);
    PrCleanField(PrJStr(req, "kind"), kind, sizeof(kind), 1);
    if (!kind[0]) PrCopy(kind, sizeof(kind), "hint");
    if (!PrKindValid(kind))
        return PrErrJson("E_BAD_REQUEST", "kind 非法（仅支持 info/hint/action/file/record）", http_status);
    priority = PrJInt(req, "priority", 2, &present);
    if (present && (priority < 1 || priority > 5))
        return PrErrJson("E_BAD_REQUEST", "priority 必须为 1-5", http_status);
    if (priority < 1 || priority > 5) priority = 2;
    PrCleanField(PrJStr(req, "case_id"), case_id, sizeof(case_id), 1);
    {
        cJSON* rj = cJSON_GetObjectItemCaseSensitive(req, "ref");
        if (rj && (cJSON_IsObject(rj) || cJSON_IsArray(rj) || cJSON_IsString(rj) ||
                   cJSON_IsNumber(rj) || cJSON_IsBool(rj))) {
            char* js = cJSON_PrintUnformatted(rj);
            if (js) { PrClipUtf8(refJson, sizeof(refJson), js); free(js); }
        }
    }
    NowStr(now, sizeof(now));
    NewId("push", id, sizeof(id));
    {
        char rnd[16], seed[2400], h[65];
        RandomHex(6, rnd, sizeof(rnd));
        _snprintf(seed, sizeof(seed), "manual|%s|%s|%s|%s|%s", device_id, title, body, now, rnd);
        seed[sizeof(seed) - 1] = 0;
        Sha256Hex(seed, h);
        _snprintf(dkey, sizeof(dkey), "manual:%s", h);
        dkey[sizeof(dkey) - 1] = 0;
    }
    _snprintf(prioStr, sizeof(prioStr), "%d", priority);
    DbLock();
    PresenceEnsureTables();
    {
        const char* ps[17];
        ps[0] = id; ps[1] = device_id; ps[2] = case_id; ps[3] = kind; ps[4] = title;
        ps[5] = body; ps[6] = refJson; ps[7] = "[]"; ps[8] = prioStr;
        ps[9] = "manual"; ps[10] = "手动推送"; ps[11] = dkey;
        ps[12] = "pending"; ps[13] = now; ps[14] = now; ps[15] = ""; ps[16] = "";
        ok = DbRun("INSERT INTO device_pushes(id,device_id,case_id,kind,title,body,ref_json,"
                   "suggested_commands_json,priority,mode,reasoning,dedupe_key,status,deliver_after,"
                   "created_at,delivered_at,read_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17);
    }
    DbUnlock();
    if (!ok) return PrErrJson("E_INTERNAL", "推送写入失败", http_status);
    _snprintf(detail, sizeof(detail), "device=%s|kind=%s|priority=%d|dedupe=%s", device_id, kind, priority, dkey);
    detail[sizeof(detail) - 1] = 0;
    Audit("push_engine", "PUSH_SENT", "device_push", id, detail);
    {
        cJSON* ev = cJSON_CreateObject();
        if (ev) {
            cJSON_AddStringToObject(ev, "id", id);
            cJSON_AddStringToObject(ev, "device_id", device_id);
            cJSON_AddStringToObject(ev, "case_id", case_id);
            cJSON_AddStringToObject(ev, "kind", kind);
            cJSON_AddNumberToObject(ev, "priority", priority);
            cJSON_AddStringToObject(ev, "mode", "manual");
            cJSON_AddStringToObject(ev, "deliver_after", now);
            cJSON_AddStringToObject(ev, "dedupe_key", dkey);
            {
                char* evj = cJSON_PrintUnformatted(ev);
                if (evj) { AgentApiPushEvent("PRESENCE_PUSH", evj); free(evj); }
            }
            cJSON_Delete(ev);
        }
    }
    {
        cJSON* o = cJSON_CreateObject();
        char* out;
        if (!o) return PrErrJson("E_INTERNAL", "内存不足", http_status);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "id", id);
        cJSON_AddStringToObject(o, "message", "已加入推送队列");
        out = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return out ? out : PrErrJson("E_INTERNAL", "序列化失败", http_status);
    }
}
