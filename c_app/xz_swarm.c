/* xz_swarm.c - 犀照「蜂群智能主动全路径案件分析推演/推理破案」核心模块
 *
 * 设计要点：
 *  1) 案件全景快照：从 SQLite 读取案件/人员/关系/证据/保管链/文书/期限/措施/财物/资金/
 *     时间线/现场标注/现场模型/入库文件/监控结构化分析/会议纪要/Agent 任务建议/KG/假设/审计，
 *     生成带真实 ID/时间/来源的结构化快照，并建立引用索引（用于回验 AI 与规则引用）。
 *  2) 8 位专家（时间线/证据链/人物资金/现场空间/监控时空/假设反证/法律程序/突破口行动）：
 *     本地确定性规则引擎始终运行；配置 DeepSeek 且非 fast 模式时，各专家在线程中真实并行调用
 *     大模型补充（固定 JSON 输出，严格校验引用，失败/超时自动降级为本地规则并如实标注）。
 *  3) 协调器：去重聚类、引用校验、冲突/矛盾/缺口汇总、置信度×严重度×可验证性排序、
 *     假设排行榜、突破口排序、下一步行动清单、推理路径/阶段日志与可视化数据。
 *  4) 持久化：swarm_runs/swarm_experts/swarm_findings/swarm_actions/swarm_feedback/
 *     swarm_proactive_state（幂等建表）；异步任务 + 进度 + 取消；审计与案件时间线留痕。
 *  5) 主动触发：后台线程按指纹检测新增证据/入库/标注/监控分析/会议等变化，写入既有
 *     proactive_inbox 建议（去重不刷屏），可配置开关/频率/自动运行。
 *
 * 动作（未命中返回 NULL）：
 *  case.swarm.analyze / status / get / list / update / delete / apply_actions / feedback /
 *  cancel / settings / settings.save / proactive
 *
 * 全部注释为简体中文；双端（Windows / 鸿蒙 PC）同源编译。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include <math.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "harness.h"
#include "hypothesis.h"
#include "xz_swarm.h"
#include "proactive_brain.h"

/* data_cmds.inc 导出的假设引擎输入组装（与 hypothesis.analyze 同结构） */
extern char* XzInnovNarrativeInput(const char* cid);

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static int SwStrcmpI(const char* a, const char* b) {
    if (!a) a = "";
    if (!b) b = "";
    while (*a && *b) {
        int ca = tolower((unsigned char)*a), cb = tolower((unsigned char)*b);
        if (ca != cb) return ca - cb;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

static void SwUtf8Sanitize(char* s);

static char* SwPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (s) SwUtf8Sanitize(s);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"结果序列化失败\"}");
}

static char* SwFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return SwPrint(o);
}

static const char* SwJStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int SwJInt(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return (int)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static int SwJBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0.0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!SwStrcmpI(s, "true") || !strcmp(s, "1") || !SwStrcmpI(s, "yes") || !SwStrcmpI(s, "on")) return 1;
        if (!SwStrcmpI(s, "false") || !strcmp(s, "0") || !SwStrcmpI(s, "no") || !SwStrcmpI(s, "off")) return 0;
    }
    return def;
}

static double SwJNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

/* 取对象字段字符串（缺失/非字符串返回 ""） */
static const char* SwF(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o)) return "";
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    if (v && cJSON_IsNumber(v)) {
        /* 专家线程并发调用 SwF：改为 16 槽位 + 原子取号，避免同槽位互相覆盖 */
        static char nb[16][32];
        static volatile LONG ni = 0;
        LONG idx = (InterlockedIncrement(&ni) - 1) & 15;
        snprintf(nb[idx], sizeof(nb[idx]), "%.6g", v->valuedouble);
        return nb[idx];
    }
    return "";
}

static double SwFn(cJSON* o, const char* k, double def) {
    if (!o || !cJSON_IsObject(o)) return def;
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

static int SwFEmpty(cJSON* o, const char* k) { return SwF(o, k)[0] == 0; }

/* UTF-8 安全截断拷贝（不切断多字节字符） */
static void SwClipUtf8(char* dst, int cap, const char* src, int maxBytes) {
    int n, i;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    n = (int)strlen(src);
    if (maxBytes > 0 && n > maxBytes) n = maxBytes;
    if (n > cap - 1) n = cap - 1;
    while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    for (i = 0; i < n; i++) dst[i] = src[i];
    dst[n] = 0;
    if (maxBytes > 0 && n < (int)strlen(src) && n + 4 < cap) {
        dst[n++] = (char)0xE2; dst[n++] = (char)0x80; dst[n++] = (char)0xA6; dst[n] = 0;
    }
}

static void SwCopy(char* dst, int cap, const char* src) {
    if (!dst || cap <= 0) return;
    SwClipUtf8(dst, cap, src, 0);
}

/* 去除首尾空白，结果写入 out */
static const char* SwTrim(const char* s, char* out, int cap) {
    int n;
    if (!out || cap <= 0) return "";
    out[0] = 0;
    if (!s) return out;
    while (*s && (unsigned char)*s <= 0x20) s++;
    n = (int)strlen(s);
    while (n > 0 && (unsigned char)s[n - 1] <= 0x20) n--;
    if (n > cap - 1) {
        SwClipUtf8(out, cap, s, cap - 1);
    } else {
        memcpy(out, s, n); out[n] = 0;
    }
    return out;
}

/* 统计 UTF-8 字符数 */
static int SwChars(const char* s) {
    int n = 0;
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    while (*p) { if ((*p & 0xC0) != 0x80) n++; p++; }
    return n;
}

/* UTF-8 清洗：非法字节/截断多字节序列替换为 '?'，避免模型请求体出现 invalid unicode code point */
static void SwUtf8Sanitize(char* s) {
    unsigned char* p = (unsigned char*)(s ? s : "");
    while (*p) {
        unsigned char c = *p;
        int len = 0;
        if (c < 0x80) { p++; continue; }
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        else { *p = '?'; p++; continue; }
        {
            int ok = 1;
            for (int i = 1; i < len; i++) {
                if ((p[i] & 0xC0) != 0x80) { ok = 0; break; }
            }
            if (!ok) { *p = '?'; p++; continue; }
            if (len == 3 && c == 0xE0 && p[1] < 0xA0) { *p = '?'; p++; continue; }
            if (len == 4 && c == 0xF0 && p[1] < 0x90) { *p = '?'; p++; continue; }
            p += len;
        }
    }
}

/* ---------- 时间工具 ---------- */

static int SwIsLeap(int y) { return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0); }

/* 解析 "YYYY-MM-DD[ HH:MM[:SS]]"；成功返回 1。hh/mm/ss 可为 NULL */
static int SwParseTs(const char* s, int* Y, int* M, int* D, int* hh, int* mm, int* ss) {
    int y, mo, d, h = 0, mi = 0, se = 0;
    if (!s) return 0;
    while (*s == ' ') s++;
    if (sscanf(s, "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) >= 3 ||
        sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) >= 3) {
        if (y < 1970 || y > 2200 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
        if (Y) *Y = y; if (M) *M = mo; if (D) *D = d;
        if (hh) *hh = h; if (mm) *mm = mi; if (ss) *ss = se;
        return 1;
    }
    return 0;
}

/* 天数（自 1970-01-01，Howard Hinnant 算法） */
static long SwDaysFromCivil(int y, int m, int d) {
    y -= m <= 2;
    int era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (unsigned)(m + (m > 2 ? -3 : 9)) + 2) / 5 + (unsigned)d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (long)era * 146097L + (long)doe - 719468L;
}

static long SwDayOf(const char* ts) {
    int Y, M, D;
    if (!SwParseTs(ts, &Y, &M, &D, NULL, NULL, NULL)) return LONG_MIN;
    return SwDaysFromCivil(Y, M, D);
}

static time_t SwNowEpoch(void) { return time(NULL); }

static long SwTodayDays(void) {
    time_t t = time(NULL);
    struct tm tmv;
    memset(&tmv, 0, sizeof(tmv));
#ifdef _MSC_VER
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    return SwDaysFromCivil(tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday);
}

static int SwTimeCompare(const char* a, const char* b) {
    return strcmp(a ? a : "", b ? b : "");
}

/* 从文本中提取 HH:MM 窗口（支持 "22:13-22:31" / "22:13至22:31" / 单个时刻） */
typedef struct SwTimeWin { int start; int end; char raw[24]; } SwTimeWin;

static int SwScanTimeWins(const char* text, SwTimeWin* out, int cap) {
    int n = 0;
    const char* p = text ? text : "";
    while (*p && n < cap) {
        int h1, m1, h2, m2;
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) && p[2] == ':' &&
            isdigit((unsigned char)p[3]) && isdigit((unsigned char)p[4])) {
            int ok = 1;
            /* 排除秒/更长数字（如 2026-12-22 14:08:45 仍可能匹配，但作为时刻保留；纯日期无冒号） */
            if (p > text && isdigit((unsigned char)p[-1])) ok = 0;
            h1 = (p[0] - '0') * 10 + (p[1] - '0');
            m1 = (p[3] - '0') * 10 + (p[4] - '0');
            if (ok && h1 <= 23 && m1 <= 59) {
                const char* q = p + 5;
                if (isdigit((unsigned char)q[0]) && isdigit((unsigned char)q[1]) && q[2] == ':') {
                    /* 跳过秒数部分（时间戳），但仍把该时刻视为单点窗口 */
                    q += 6;
                }
                while (*q == ' ') q++;
                int sep = 0;
                unsigned char qc = (unsigned char)q[0];
                if (qc == '-' || qc == '~') { sep = 1; q++; }
                else if (qc == 0xEF && (unsigned char)q[1] == 0xBC && (unsigned char)q[2] == 0x9E) { sep = 1; q += 3; } /* ～ */
                else if (qc == 0xE2 && (unsigned char)q[1] == 0x80 && (unsigned char)q[2] == 0x9C) { sep = 1; q += 3; }
                else if (qc == 0xE8 && (unsigned char)q[1] == 0x87 && (unsigned char)q[2] == 0xB3) { sep = 1; q += 3; } /* 至 */
                else if (qc == 0xE5 && (unsigned char)q[1] == 0x88 && (unsigned char)q[2] == 0xB0) { sep = 1; q += 3; } /* 到 */
                while (sep && *q == ' ') q++;
                if (sep && isdigit((unsigned char)q[0]) && isdigit((unsigned char)q[1]) && q[2] == ':' &&
                    isdigit((unsigned char)q[3]) && isdigit((unsigned char)q[4])) {
                    h2 = (q[0] - '0') * 10 + (q[1] - '0');
                    m2 = (q[3] - '0') * 10 + (q[4] - '0');
                    if (h2 <= 23 && m2 <= 59) {
                        out[n].start = h1 * 60 + m1;
                        out[n].end = h2 * 60 + m2;
                        if (out[n].end < out[n].start) out[n].end = out[n].start;
                        snprintf(out[n].raw, sizeof(out[n].raw), "%02d:%02d-%02d:%02d", h1, m1, h2, m2);
                        n++;
                        p = q + 5;
                        continue;
                    }
                }
                out[n].start = h1 * 60 + m1;
                out[n].end = out[n].start;
                snprintf(out[n].raw, sizeof(out[n].raw), "%02d:%02d", h1, m1);
                n++;
            }
            p += 5;
        } else {
            p++;
        }
    }
    return n;
}

/* ---------- 数据库基础 ---------- */

static int SwHasTableLocked(const char* name) {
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

static int SwHasColLocked(const char* table, const char* col) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    char sql[256];
    if (!g_db) return 0;
    snprintf(sql, sizeof(sql), "PRAGMA table_info(\"%s\")", table);
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const unsigned char* v = S.column_text(st, 1);
            if (v && !SwStrcmpI((const char*)v, col)) { found = 1; break; }
        }
        S.finalize(st);
    }
    return found;
}

/* 通用查询：返回对象数组（每列按文本字符串保存）。调用方需已持有 DbLock。 */
static cJSON* SwQLocked(const char* sql, const char* p1, const char* p2, int maxRows) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!arr) return NULL;
    if (!g_db || !sql) return arr;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return arr;
    if (p1 != NULL) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
    if (p2 != NULL) S.bind_text(st, 2, p2, -1, SQLITE_TRANSIENT);
    int cnt = 0;
    while (S.step(st) == SQLITE_ROW && (maxRows <= 0 || cnt < maxRows)) {
        int nc = S.column_count(st), i;
        cJSON* o = cJSON_CreateObject();
        if (!o) continue;
        for (i = 0; i < nc; i++) {
            const char* cn = S.column_name(st, i);
            const unsigned char* v = S.column_text(st, i);
            cJSON_AddStringToObject(o, cn ? cn : "c", v ? (const char*)v : "");
        }
        cJSON_AddItemToArray(arr, o);
        cnt++;
    }
    S.finalize(st);
    return arr;
}

static cJSON* SwQ(const char* sql, const char* p1, const char* p2, int maxRows) {
    cJSON* arr;
    DbLock();
    arr = SwQLocked(sql, p1, p2, maxRows);
    DbUnlock();
    return arr ? arr : cJSON_CreateArray();
}

static cJSON* SwQ1(const char* sql, const char* p1, const char* p2) {
    cJSON* a = SwQ(sql, p1, p2, 1);
    cJSON* o = NULL;
    if (a && cJSON_GetArraySize(a) > 0) o = cJSON_Duplicate(cJSON_GetArrayItem(a, 0), 1);
    if (a) cJSON_Delete(a);
    return o;
}

static char* SwScalarLocked(const char* sql, const char* p1) {
    char* out = NULL;
    sqlite3_stmt* st = NULL;
    if (!g_db || !sql) return _strdup("");
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (p1) S.bind_text(st, 1, p1, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* v = S.column_text(st, 0);
            out = _strdup(v ? (const char*)v : "");
        }
        S.finalize(st);
    }
    return out ? out : _strdup("");
}

static char* SwSettingGet(const char* key, const char* def) {
    char* v;
    DbLock();
    v = SwScalarLocked("SELECT COALESCE(v,'') FROM app_settings WHERE k=?", key);
    DbUnlock();
    if (v && v[0]) return v;
    free(v);
    return _strdup(def ? def : "");
}

static void SwSettingSet(const char* key, const char* val) {
    const char* ps[2];
    ps[0] = key; ps[1] = val ? val : "";
    DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps, 2);
}

/* 案件时间线（按案件哈希链，与 data_cmds.inc DCaseEvent 一致格式） */
static void SwCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail) {
    if (!case_id || !case_id[0]) return;
    char at[32], canon[2048], h[65];
    char* prev;
    NowStr(at, sizeof(at));
    prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", (const char*[]){ case_id }, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind ? kind : "", detail ? detail : "", at);
    Sha256Hex(canon, h);
    {
        const char* ps[7];
        ps[0] = case_id; ps[1] = (actor && actor[0]) ? actor : "admin";
        ps[2] = kind ? kind : ""; ps[3] = detail ? detail : ""; ps[4] = at; ps[5] = prev; ps[6] = h;
        DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    }
    free(prev);
}

/* ================================================================== */
/* 表结构（幂等创建）                                                  */
/* ================================================================== */

static void SwEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS swarm_runs("
          "id TEXT PRIMARY KEY, case_id TEXT, mode TEXT, focus TEXT, trigger_type TEXT, quality TEXT, "
          "status TEXT DEFAULT 'queued', stage TEXT DEFAULT 'queued', progress INTEGER DEFAULT 0, "
          "model TEXT, ai_used INTEGER DEFAULT 0, elapsed_ms INTEGER DEFAULT 0, error TEXT DEFAULT '', "
          "params_json TEXT DEFAULT '{}', snapshot_json TEXT DEFAULT '', snapshot_fp TEXT DEFAULT '', "
          "summary_json TEXT DEFAULT '{}', result_json TEXT DEFAULT '', path_log_json TEXT DEFAULT '', "
          "created_by TEXT, created_at TEXT, started_at TEXT DEFAULT '', finished_at TEXT DEFAULT '', "
          "updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_runs_case ON swarm_runs(case_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_runs_status ON swarm_runs(status)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS swarm_experts("
          "id TEXT PRIMARY KEY, run_id TEXT, case_id TEXT, expert_key TEXT, expert_name TEXT, "
          "status TEXT, ai_used INTEGER DEFAULT 0, model TEXT DEFAULT '', elapsed_ms INTEGER DEFAULT 0, "
          "error TEXT DEFAULT '', input_summary TEXT DEFAULT '{}', output_json TEXT DEFAULT '{}', "
          "seq INTEGER DEFAULT 0, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_experts_run ON swarm_experts(run_id, seq)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS swarm_findings("
          "id TEXT PRIMARY KEY, run_id TEXT, case_id TEXT, source_expert TEXT DEFAULT '', "
          "experts_json TEXT DEFAULT '[]', source TEXT DEFAULT 'local-rule', category TEXT DEFAULT '', "
          "severity TEXT DEFAULT 'medium', confidence REAL DEFAULT 0.5, score REAL DEFAULT 0, "
          "verifiability REAL DEFAULT 1, title TEXT, detail TEXT, evidence_refs_json TEXT DEFAULT '[]', "
          "invalid_refs_json TEXT DEFAULT '[]', source_types_json TEXT DEFAULT '[]', "
          "inferred INTEGER DEFAULT 0, suggestion TEXT DEFAULT '', status TEXT DEFAULT 'active', "
          "user_note TEXT DEFAULT '', edited_title TEXT DEFAULT '', edited_detail TEXT DEFAULT '', "
          "rank INTEGER DEFAULT 0, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_findings_run ON swarm_findings(run_id, rank)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS swarm_actions("
          "id TEXT PRIMARY KEY, run_id TEXT, case_id TEXT, source_expert TEXT DEFAULT '', "
          "action TEXT, reason TEXT DEFAULT '', priority INTEGER DEFAULT 3, score REAL DEFAULT 0, "
          "related_ids_json TEXT DEFAULT '[]', verify_steps_json TEXT DEFAULT '[]', "
          "status TEXT DEFAULT 'pending', selected INTEGER DEFAULT 1, todo_id TEXT DEFAULT '', "
          "user_note TEXT DEFAULT '', created_at TEXT, updated_at TEXT, seq INTEGER DEFAULT 0)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_actions_run ON swarm_actions(run_id, seq)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS swarm_feedback("
          "id TEXT PRIMARY KEY, run_id TEXT, case_id TEXT, target_type TEXT DEFAULT 'finding', "
          "target_id TEXT DEFAULT '', verdict TEXT DEFAULT '', note TEXT DEFAULT '', "
          "actor TEXT DEFAULT '', created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_swarm_feedback_case ON swarm_feedback(case_id, created_at)", NULL, 0);

    DbRun("CREATE TABLE IF NOT EXISTS swarm_proactive_state("
          "case_id TEXT PRIMARY KEY, last_fp TEXT DEFAULT '', last_run_id TEXT DEFAULT '', "
          "notified_fp TEXT DEFAULT '', last_notified_at TEXT DEFAULT '', last_check_at TEXT DEFAULT '', "
          "updated_at TEXT DEFAULT '')", NULL, 0);
}

/* ================================================================== */
/* 案件全景快照与引用索引                                              */
/* ================================================================== */

typedef struct SwSnapshotCtx {
    cJSON* snap;
    cJSON* refs;
    cJSON* alias;
    char fp[65];
} SwSnapshotCtx;

static void SwRefAdd(cJSON* refs, const char* id, const char* kind, const char* title,
                     const char* subtitle, const char* at, const char* status, const char* source) {
    if (!refs || !id || !id[0]) return;
    if (cJSON_GetObjectItemCaseSensitive(refs, id)) return;
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "kind", kind ? kind : "");
    cJSON_AddStringToObject(o, "title", title ? title : "");
    cJSON_AddStringToObject(o, "subtitle", subtitle ? subtitle : "");
    cJSON_AddStringToObject(o, "at", at ? at : "");
    cJSON_AddStringToObject(o, "status", status ? status : "");
    cJSON_AddStringToObject(o, "source", source ? source : "");
    cJSON_AddItemToObject(refs, id, o);
}

static void SwAliasAdd(cJSON* alias, const char* aliasName, const char* id) {
    if (!alias || !aliasName || !aliasName[0] || !id || !id[0]) return;
    if (cJSON_GetObjectItemCaseSensitive(alias, aliasName)) return;
    cJSON_AddStringToObject(alias, aliasName, id);
}

static void SwBuildRefsFromSnapshot(cJSON* snap, cJSON* refs, cJSON* alias) {
    cJSON *arr, *it;
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    if (cs && cJSON_IsObject(cs)) {
        char title[300], sub[300];
        const char* id = SwF(cs, "id");
        snprintf(title, sizeof(title), "%s %s", SwF(cs, "case_no"), SwF(cs, "title"));
        SwClipUtf8(sub, sizeof(sub), SwF(cs, "summary"), 160);
        SwRefAdd(refs, id, "case", title, sub, SwF(cs, "created_at"), SwF(cs, "status"), "cases");
        SwAliasAdd(alias, SwF(cs, "case_no"), id);
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "persons");
    cJSON_ArrayForEach(it, arr) {
        char title[200], sub[200];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s", SwF(it, "name"));
        snprintf(sub, sizeof(sub), "%s %s", SwF(it, "role"), SwF(it, "tags"));
        SwRefAdd(refs, id, "person", title, sub, SwF(it, "created_at"), "", "persons");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "evidence");
    cJSON_ArrayForEach(it, arr) {
        char title[220], sub[240];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s %s", SwF(it, "code"), SwF(it, "type"));
        SwClipUtf8(sub, sizeof(sub), SwF(it, "description"), 160);
        SwRefAdd(refs, id, "evidence", title, sub, SwF(it, "collected_at"), SwF(it, "status"), SwF(it, "source"));
        SwAliasAdd(alias, SwF(it, "code"), id);
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "custody");
    cJSON_ArrayForEach(it, arr) {
        char title[200], sub[160];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s %s→%s", SwF(it, "action"), SwF(it, "from_party"), SwF(it, "to_party"));
        SwClipUtf8(sub, sizeof(sub), SwF(it, "evidence_id"), 120);
        SwRefAdd(refs, id, "custody", title, sub, SwF(it, "at"), "", SwF(it, "from_party"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "evidence_analysis");
    cJSON_ArrayForEach(it, arr) {
        char title[160], sub[200];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s", SwF(it, "kind"));
        SwClipUtf8(sub, sizeof(sub), SwF(it, "result"), 140);
        SwRefAdd(refs, id, "analysis", title, sub, SwF(it, "created_at"), "", SwF(it, "evidence_id"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "documents");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220];
        snprintf(title, sizeof(title), "%s", SwF(it, "title"));
        SwRefAdd(refs, id, "document", title, SwF(it, "type"), SwF(it, "created_at"), SwF(it, "status"), "documents");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "deadlines");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "deadline", SwF(it, "node_type"), SwF(it, "legal_basis"), SwF(it, "due_at"), SwF(it, "status"), "deadlines");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "measures");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "measure", SwF(it, "type"), SwF(it, "legal_basis"), SwF(it, "start_at"), SwF(it, "status"), "measures");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "properties");
    cJSON_ArrayForEach(it, arr) {
        char title[220];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s %s", SwF(it, "code"), SwF(it, "name"));
        SwRefAdd(refs, id, "property", title, SwF(it, "value"), SwF(it, "created_at"), SwF(it, "status"), "properties");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "finance");
    cJSON_ArrayForEach(it, arr) {
        char title[220];
        const char* id = SwF(it, "id");
        snprintf(title, sizeof(title), "%s→%s %s元", SwF(it, "account_from"), SwF(it, "account_to"), SwF(it, "amount"));
        SwRefAdd(refs, id, "finance", title, SwF(it, "source"), SwF(it, "at"), "", "finance_transactions");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "events");
    cJSON_ArrayForEach(it, arr) {
        char id[40], title[220];
        const char* seq = SwF(it, "seq");
        if (!seq[0]) continue;
        snprintf(id, sizeof(id), "event:%s", seq);
        snprintf(title, sizeof(title), "%s %s", SwF(it, "kind"), SwF(it, "detail"));
        SwRefAdd(refs, id, "event", title, SwF(it, "actor"), SwF(it, "at"), "", "case_events");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "annotations");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220];
        snprintf(title, sizeof(title), "%s %s", SwF(it, "kind"), SwF(it, "label"));
        SwRefAdd(refs, id, "annotation", title, SwF(it, "note"), SwF(it, "observed_at"), SwF(it, "status"), SwF(it, "source"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "models");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "scene_model", SwF(it, "name"), SwF(it, "source"), SwF(it, "created_at"), "", "scene_models");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "ingest");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "ingest", SwF(it, "title")[0] ? SwF(it, "title") : SwF(it, "name"),
                 SwF(it, "summary"), SwF(it, "created_at"), SwF(it, "status"), SwF(it, "kind"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "meetings");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "meeting", SwF(it, "title"), SwF(it, "kind"), SwF(it, "created_at"), SwF(it, "status"), "meetings");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "minutes");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char sub[200]; SwClipUtf8(sub, sizeof(sub), SwF(it, "overview"), 140);
        SwRefAdd(refs, id, "minutes", "会议纪要", sub, SwF(it, "created_at"), "", SwF(it, "meeting_id"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "utterances");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[200], sub[160];
        SwClipUtf8(title, sizeof(title), SwF(it, "text"), 120);
        snprintf(sub, sizeof(sub), "speaker=%s", SwF(it, "speaker"));
        SwRefAdd(refs, id, "utterance", title, sub, "", "", SwF(it, "meeting_id"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "kg_nodes");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "kg_node", SwF(it, "label"), SwF(it, "type"), SwF(it, "created_at"), "", SwF(it, "ref_id"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "kg_edges");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220];
        snprintf(title, sizeof(title), "%s→%s %s", SwF(it, "src"), SwF(it, "dst"), SwF(it, "label"));
        SwRefAdd(refs, id, "kg_edge", SwF(it, "label")[0] ? SwF(it, "label") : SwF(it, "type"), title, SwF(it, "created_at"), "", SwF(it, "source"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "kg_facts");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220];
        snprintf(title, sizeof(title), "%s.%s=%s", SwF(it, "subject"), SwF(it, "predicate"), SwF(it, "object"));
        SwRefAdd(refs, id, "kg_fact", title, SwF(it, "source"), SwF(it, "created_at"), SwF(it, "status"), SwF(it, "confidence"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "agent_tasks");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220];
        snprintf(title, sizeof(title), "%s %s", SwF(it, "agent_code"), SwF(it, "status"));
        SwRefAdd(refs, id, "agent_task", title, SwF(it, "created_at"), SwF(it, "created_at"), SwF(it, "status"), "agent_tasks");
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "suggestions");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220]; SwClipUtf8(title, sizeof(title), SwF(it, "content"), 140);
        SwRefAdd(refs, id, "suggestion", title, SwF(it, "type"), SwF(it, "created_at"), "", SwF(it, "confidence"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "todos");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        SwRefAdd(refs, id, "todo", SwF(it, "title"), SwF(it, "agent"), SwF(it, "created_at"), SwF(it, "status"), SwF(it, "priority"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "hypotheses");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220]; SwClipUtf8(title, sizeof(title), SwF(it, "text"), 160);
        SwRefAdd(refs, id, "hypothesis", title, SwF(it, "type"), SwF(it, "created_at"), "", SwF(it, "source"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "audit");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        if (!id[0]) continue;
        SwRefAdd(refs, id, "audit", SwF(it, "action"), SwF(it, "detail"), SwF(it, "at"), "", SwF(it, "resource"));
    }
    arr = cJSON_GetObjectItemCaseSensitive(snap, "portraits");
    cJSON_ArrayForEach(it, arr) {
        const char* id = SwF(it, "id");
        char title[220], sub[240];
        if (!id[0]) continue;
        snprintf(title, sizeof(title), "%s %s", SwF(it, "target_type"), SwF(it, "name"));
        SwClipUtf8(sub, sizeof(sub), SwF(it, "features")[0] ? SwF(it, "features") : SwF(it, "note"), 140);
        SwRefAdd(refs, id, "portrait", title, sub, SwF(it, "updated_at")[0] ? SwF(it, "updated_at") : SwF(it, "created_at"),
                 SwF(it, "ai_generated")[0] && strcmp(SwF(it, "ai_generated"), "0") ? "ai" : "", "portrait_sketches");
    }
    {
        cJSON* surv = cJSON_GetObjectItemCaseSensitive(snap, "surveillance");
        cJSON* items = surv ? cJSON_GetObjectItemCaseSensitive(surv, "items") : NULL;
        cJSON_ArrayForEach(it, items) {
            const char* id = SwF(it, "id");
            if (!id[0]) continue;
            char title[220];
            snprintf(title, sizeof(title), "%s %s", SwF(it, "_table"), SwF(it, "label")[0] ? SwF(it, "label") : SwF(it, "target"));
            SwRefAdd(refs, id, "surveillance", title, SwF(it, "detail"), SwF(it, "at"), SwF(it, "status"), SwF(it, "_table"));
        }
    }
}

/* 收集案件快照（含 fp）；返回 snapshot cJSON*，并输出 JSON 字符串与 refs/alias */
static cJSON* SwBuildSnapshot(const char* case_id, char* fpOut, int fpCap,
                              char** snapStrOut, cJSON** refsOut, cJSON** aliasOut) {
    cJSON* snap = cJSON_CreateObject();
    cJSON* refs, *alias;
    char fpBase[4096];
    char at[32];
    if (!snap) return NULL;
    if (fpOut && fpCap > 0) fpOut[0] = 0;
    if (snapStrOut) *snapStrOut = NULL;
    if (refsOut) *refsOut = NULL;
    if (aliasOut) *aliasOut = NULL;
    NowStr(at, sizeof(at));
    cJSON_AddStringToObject(snap, "generated_at", at);
    cJSON_AddStringToObject(snap, "case_id", case_id ? case_id : "");

    DbLock();
    {
        cJSON* c = SwQ1("SELECT COALESCE(id,'') id,COALESCE(case_no,'') case_no,COALESCE(type,'') type,"
                        "COALESCE(title,'') title,COALESCE(status,'') status,COALESCE(severity,'') severity,"
                        "COALESCE(owner,'') owner,COALESCE(summary,'') summary,COALESCE(occurred_at,'') occurred_at,"
                        "COALESCE(created_at,'') created_at FROM cases WHERE id=? LIMIT 1", case_id, NULL);
        cJSON_AddItemToObject(snap, "case", c ? c : cJSON_CreateObject());
    }
    cJSON_AddItemToObject(snap, "persons", SwQLocked(
        "SELECT p.id id,COALESCE(p.name,'') name,COALESCE(p.gender,'') gender,COALESCE(p.tags,'') tags,"
        "COALESCE(cp.role,'') role,COALESCE(p.created_at,'') created_at "
        "FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 200", case_id, NULL, 200));
    cJSON_AddItemToObject(snap, "evidence", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(code,'') code,COALESCE(type,'') type,COALESCE(status,'') status,"
        "COALESCE(source,'') source,COALESCE(hash,'') hash,COALESCE(description,'') description,"
        "COALESCE(collected_at,'') collected_at FROM evidence WHERE case_id=? ORDER BY rowid LIMIT 400", case_id, NULL, 400));
    cJSON_AddItemToObject(snap, "custody", SwQLocked(
        "SELECT COALESCE(ec.id,'') id,COALESCE(ec.evidence_id,'') evidence_id,COALESCE(ec.action,'') action,"
        "COALESCE(ec.from_party,'') from_party,COALESCE(ec.to_party,'') to_party,COALESCE(ec.at,'') at,"
        "COALESCE(ec.signature,'') signature,COALESCE(ec.prev_hash,'') prev_hash,COALESCE(ec.hash,'') hash "
        "FROM evidence_custody ec JOIN evidence e ON e.id=ec.evidence_id WHERE e.case_id=? ORDER BY ec.rowid LIMIT 800",
        case_id, NULL, 800));
    if (SwHasTableLocked("evidence_analysis")) {
        cJSON_AddItemToObject(snap, "evidence_analysis", SwQLocked(
            "SELECT COALESCE(ea.id,'') id,COALESCE(ea.evidence_id,'') evidence_id,COALESCE(ea.kind,'') kind,"
            "COALESCE(substr(ea.result,1,600),'') result,COALESCE(ea.created_at,'') created_at "
            "FROM evidence_analysis ea JOIN evidence e ON e.id=ea.evidence_id WHERE e.case_id=? ORDER BY ea.rowid LIMIT 200",
            case_id, NULL, 200));
    } else {
        cJSON_AddItemToObject(snap, "evidence_analysis", cJSON_CreateArray());
    }
    cJSON_AddItemToObject(snap, "documents", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(type,'') type,COALESCE(title,'') title,COALESCE(status,'') status,"
        "COALESCE(version,'') version,COALESCE(seal_hash,'') seal_hash,COALESCE(created_at,'') created_at,"
        "COALESCE(substr(content,1,1600),'') content FROM documents WHERE case_id=? ORDER BY rowid LIMIT 200",
        case_id, NULL, 200));
    cJSON_AddItemToObject(snap, "deadlines", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(measure_id,'') measure_id,COALESCE(node_type,'') node_type,"
        "COALESCE(due_at,'') due_at,COALESCE(status,'') status,COALESCE(legal_basis,'') legal_basis "
        "FROM deadlines WHERE case_id=? ORDER BY due_at LIMIT 200", case_id, NULL, 200));
    cJSON_AddItemToObject(snap, "measures", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(person_id,'') person_id,COALESCE(type,'') type,COALESCE(status,'') status,"
        "COALESCE(start_at,'') start_at,COALESCE(legal_basis,'') legal_basis FROM measures WHERE case_id=? LIMIT 100",
        case_id, NULL, 100));
    cJSON_AddItemToObject(snap, "properties", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(code,'') code,COALESCE(name,'') name,COALESCE(category,'') category,"
        "COALESCE(status,'') status,COALESCE(value,'') value,COALESCE(created_at,'') created_at "
        "FROM properties WHERE case_id=? ORDER BY rowid LIMIT 200", case_id, NULL, 200));
    cJSON_AddItemToObject(snap, "finance", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(account_from,'') account_from,COALESCE(account_to,'') account_to,"
        "COALESCE(amount,'') amount,COALESCE(at,'') at,COALESCE(source,'') source "
        "FROM finance_transactions WHERE case_id=? ORDER BY at LIMIT 300", case_id, NULL, 300));
    cJSON_AddItemToObject(snap, "events", SwQLocked(
        "SELECT CAST(seq AS TEXT) seq,COALESCE(actor,'') actor,COALESCE(kind,'') kind,COALESCE(detail,'') detail,"
        "COALESCE(at,'') at FROM case_events WHERE case_id=? ORDER BY seq LIMIT 500", case_id, NULL, 500));
    if (SwHasTableLocked("scene_annotations")) {
        cJSON_AddItemToObject(snap, "annotations", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(evidence_id,'') evidence_id,COALESCE(kind,'') kind,"
            "COALESCE(label,'') label,COALESCE(x,'') x,COALESCE(y,'') y,COALESCE(z,'') z,COALESCE(note,'') note,"
            "COALESCE(observed_at,'') observed_at,COALESCE(media_url,'') media_url,COALESCE(source,'') source,"
            "COALESCE(status,'') status,COALESCE(substr(metadata,1,300),'') metadata,COALESCE(created_at,'') created_at "
            "FROM scene_annotations WHERE case_id=? ORDER BY rowid LIMIT 400", case_id, NULL, 400));
    } else cJSON_AddItemToObject(snap, "annotations", cJSON_CreateArray());
    if (SwHasTableLocked("scene_models")) {
        cJSON_AddItemToObject(snap, "models", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(name,'') name,COALESCE(model_path,'') model_path,"
            "COALESCE(real_length,'') real_length,COALESCE(real_width,'') real_width,COALESCE(real_height,'') real_height,"
            "COALESCE(source,'') source,COALESCE(created_at,'') created_at,COALESCE(updated_at,'') updated_at "
            "FROM scene_models WHERE case_id=? ORDER BY rowid LIMIT 100", case_id, NULL, 100));
    } else cJSON_AddItemToObject(snap, "models", cJSON_CreateArray());
    cJSON_AddItemToObject(snap, "ingest", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(name,'') name,COALESCE(kind,'') kind,COALESCE(title,'') title,"
        "COALESCE(summary,'') summary,COALESCE(linked_module,'') linked_module,COALESCE(linked_id,'') linked_id,"
        "COALESCE(status,'') status,COALESCE(created_at,'') created_at "
        "FROM ingested_files WHERE case_id=? ORDER BY rowid DESC LIMIT 100", case_id, NULL, 100));
    cJSON_AddItemToObject(snap, "meetings", SwQLocked(
        "SELECT COALESCE(id,'') id,COALESCE(title,'') title,COALESCE(kind,'') kind,COALESCE(status,'') status,"
        "COALESCE(created_at,'') created_at FROM meetings WHERE case_id=? ORDER BY rowid LIMIT 60", case_id, NULL, 60));
    cJSON_AddItemToObject(snap, "minutes", SwQLocked(
        "SELECT COALESCE(mi.id,'') id,COALESCE(mi.meeting_id,'') meeting_id,COALESCE(mi.overview,'') overview,"
        "COALESCE(mi.topics,'') topics,COALESCE(mi.decisions,'') decisions,COALESCE(mi.actions,'') actions,"
        "COALESCE(mi.created_at,'') created_at FROM minutes mi JOIN meetings m ON m.id=mi.meeting_id "
        "WHERE m.case_id=? ORDER BY mi.rowid LIMIT 60", case_id, NULL, 60));
    cJSON_AddItemToObject(snap, "utterances", SwQLocked(
        "SELECT COALESCE(u.id,'') id,COALESCE(u.meeting_id,'') meeting_id,CAST(u.speaker AS TEXT) speaker,"
        "COALESCE(substr(u.text,1,1200),'') text,CAST(COALESCE(u.ms,0) AS TEXT) ms "
        "FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? ORDER BY u.rowid LIMIT 300",
        case_id, NULL, 300));
    /* 监控结构化分析（如存在 surveillance_* / video_analysis_* / monitor_* 表则动态读取） */
    {
        cJSON* surv = cJSON_CreateObject();
        cJSON* tables = cJSON_CreateArray();
        cJSON* items = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT name FROM sqlite_master WHERE type='table' AND ("
                               "name LIKE 'surveillance%' OR name LIKE 'surveil_%' OR name LIKE 'video_analysis%' OR name LIKE 'monitor%') "
                               "ORDER BY name LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const unsigned char* tn = S.column_text(st, 0);
                char tname[128];
                if (!tn) continue;
                SwCopy(tname, sizeof(tname), (const char*)tn);
                cJSON_AddItemToArray(tables, cJSON_CreateString(tname));
                {
                    int hasCase = SwHasColLocked(tname, "case_id");
                    char sql[512];
                    sqlite3_stmt* st2 = NULL;
                    if (hasCase) snprintf(sql, sizeof(sql), "SELECT * FROM \"%s\" WHERE case_id=? LIMIT 80", tname);
                    else snprintf(sql, sizeof(sql), "SELECT * FROM \"%s\" LIMIT 80", tname);
                    if (S.prepare_v2(g_db, sql, -1, &st2, NULL) == SQLITE_OK) {
                        if (hasCase) S.bind_text(st2, 1, case_id, -1, SQLITE_TRANSIENT);
                        while (S.step(st2) == SQLITE_ROW) {
                            int nc = S.column_count(st2), i;
                            cJSON* o = cJSON_CreateObject();
                            char rowidbuf[64];
                            cJSON_AddStringToObject(o, "_table", tname);
                            cJSON_AddStringToObject(o, "_row", "");
                            for (i = 0; i < nc; i++) {
                                const char* cn = S.column_name(st2, i);
                                const unsigned char* v = S.column_text(st2, i);
                                cJSON_AddStringToObject(o, cn ? cn : "c", v ? (const char*)v : "");
                            }
                            /* 生成稳定引用 ID：优先字段 id，否则 <table>:<row序号> */
                            if (!SwF(o, "id")[0]) {
                                snprintf(rowidbuf, sizeof(rowidbuf), "%s:r%d", tname, cJSON_GetArraySize(items));
                                cJSON_AddStringToObject(o, "id", rowidbuf);
                            }
                            cJSON_AddItemToArray(items, o);
                        }
                        S.finalize(st2);
                    }
                }
            }
            S.finalize(st);
        }
        cJSON_AddItemToObject(surv, "tables", tables);
        cJSON_AddItemToObject(surv, "items", items);
        cJSON_AddItemToObject(snap, "surveillance", surv);
    }
    if (SwHasTableLocked("kg_nodes")) {
        cJSON_AddItemToObject(snap, "kg_nodes", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(type,'') type,COALESCE(label,'') label,COALESCE(ref_id,'') ref_id,"
            "COALESCE(created_at,'') created_at FROM kg_nodes WHERE case_id=? ORDER BY rowid LIMIT 250", case_id, NULL, 250));
    } else cJSON_AddItemToObject(snap, "kg_nodes", cJSON_CreateArray());
    if (SwHasTableLocked("kg_edges")) {
        cJSON_AddItemToObject(snap, "kg_edges", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(src,'') src,COALESCE(dst,'') dst,COALESCE(type,'') type,"
            "COALESCE(label,'') label,COALESCE(confidence,'') confidence,COALESCE(source,'') source,"
            "COALESCE(created_at,'') created_at FROM kg_edges WHERE case_id=? ORDER BY rowid LIMIT 300", case_id, NULL, 300));
    } else cJSON_AddItemToObject(snap, "kg_edges", cJSON_CreateArray());
    if (SwHasTableLocked("kg_facts")) {
        cJSON_AddItemToObject(snap, "kg_facts", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(subject,'') subject,COALESCE(predicate,'') predicate,"
            "COALESCE(object,'') object,COALESCE(confidence,'') confidence,COALESCE(source,'') source,"
            "COALESCE(status,'') status,COALESCE(created_at,'') created_at FROM kg_facts WHERE case_id=? ORDER BY rowid LIMIT 300",
            case_id, NULL, 300));
    } else cJSON_AddItemToObject(snap, "kg_facts", cJSON_CreateArray());
    if (SwHasTableLocked("agent_tasks")) {
        cJSON_AddItemToObject(snap, "agent_tasks", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(agent_code,'') agent_code,COALESCE(status,'') status,"
            "COALESCE(substr(input,1,300),'') input,COALESCE(substr(output,1,500),'') output,"
            "COALESCE(created_at,'') created_at FROM agent_tasks WHERE case_id=? ORDER BY rowid DESC LIMIT 60",
            case_id, NULL, 60));
    } else cJSON_AddItemToObject(snap, "agent_tasks", cJSON_CreateArray());
    if (SwHasTableLocked("agent_suggestions")) {
        cJSON_AddItemToObject(snap, "suggestions", SwQLocked(
            "SELECT COALESCE(s.id,'') id,COALESCE(s.task_id,'') task_id,COALESCE(s.type,'') type,"
            "COALESCE(substr(s.content,1,400),'') content,COALESCE(s.confidence,'') confidence,COALESCE(s.created_at,'') created_at "
            "FROM agent_suggestions s JOIN agent_tasks t ON t.id=s.task_id WHERE t.case_id=? ORDER BY s.rowid DESC LIMIT 60",
            case_id, NULL, 60));
    } else cJSON_AddItemToObject(snap, "suggestions", cJSON_CreateArray());
    if (SwHasTableLocked("agent_todos")) {
        cJSON_AddItemToObject(snap, "todos", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(agent,'') agent,COALESCE(title,'') title,COALESCE(status,'') status,"
            "COALESCE(priority,'') priority,COALESCE(created_at,'') created_at FROM agent_todos WHERE case_id=? LIMIT 80",
            case_id, NULL, 80));
    } else cJSON_AddItemToObject(snap, "todos", cJSON_CreateArray());
    if (SwHasTableLocked("identity_hypotheses")) {
        cJSON_AddItemToObject(snap, "hypotheses", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(person_id,'') person_id,COALESCE(score,'') score,"
            "COALESCE(substr(details_json,1,500),'') details,COALESCE(created_at,'') created_at "
            "FROM identity_hypotheses WHERE case_id=? ORDER BY rowid DESC LIMIT 30", case_id, NULL, 30));
    } else cJSON_AddItemToObject(snap, "hypotheses", cJSON_CreateArray());
    /* 模拟画像/现场还原图（不含 png_b64；特征 JSON 截断） */
    if (SwHasTableLocked("portrait_sketches")) {
        cJSON_AddItemToObject(snap, "portraits", SwQLocked(
            "SELECT COALESCE(id,'') id,COALESCE(case_id,'') case_id,COALESCE(target_type,'') target_type,"
            "COALESCE(name,'') name,COALESCE(substr(features,1,600),'') features,COALESCE(substr(note,1,300),'') note,"
            "COALESCE(sha256,'') sha256,COALESCE(source,'') source,CAST(COALESCE(ai_generated,0) AS TEXT) ai_generated,"
            "COALESCE(evidence_id,'') evidence_id,COALESCE(created_at,'') created_at,COALESCE(updated_at,'') updated_at "
            "FROM portrait_sketches WHERE case_id=? ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 40",
            case_id, NULL, 40));
    } else cJSON_AddItemToObject(snap, "portraits", cJSON_CreateArray());
    if (SwHasTableLocked("audit_events")) {
        cJSON_AddItemToObject(snap, "audit", SwQLocked(
            "SELECT CAST(seq AS TEXT) id,COALESCE(actor,'') actor,COALESCE(action,'') action,"
            "COALESCE(resource,'') resource,COALESCE(resource_id,'') resource_id,COALESCE(at,'') at,"
            "COALESCE(substr(detail,1,200),'') detail FROM audit_events ORDER BY seq DESC LIMIT 30",
            NULL, NULL, 30));
    } else cJSON_AddItemToObject(snap, "audit", cJSON_CreateArray());

    /* 指纹与统计（用于主动触发去重与快照对比） */
    {
        cJSON* counts = cJSON_CreateObject();
        const char* keys[] = { "persons","evidence","custody","evidence_analysis","documents","deadlines",
                               "measures","properties","finance","events","annotations","models","ingest",
                               "meetings","minutes","utterances","kg_nodes","kg_edges","kg_facts",
                               "agent_tasks","suggestions","todos","hypotheses","portraits","audit" };
        snprintf(fpBase, sizeof(fpBase), "case:%s", case_id ? case_id : "");
        for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
            cJSON* a = cJSON_GetObjectItemCaseSensitive(snap, keys[i]);
            int n = a ? cJSON_GetArraySize(a) : 0;
            cJSON_AddNumberToObject(counts, keys[i], n);
            if (strlen(fpBase) + 128 < sizeof(fpBase))
                snprintf(fpBase + strlen(fpBase), sizeof(fpBase) - strlen(fpBase), "|%s:%d", keys[i], n);
        }
        {
            cJSON* surv = cJSON_GetObjectItemCaseSensitive(snap, "surveillance");
            cJSON* si = surv ? cJSON_GetObjectItemCaseSensitive(surv, "items") : NULL;
            int n = si ? cJSON_GetArraySize(si) : 0;
            cJSON_AddNumberToObject(counts, "surveillance", n);
            if (strlen(fpBase) + 64 < sizeof(fpBase))
                snprintf(fpBase + strlen(fpBase), sizeof(fpBase) - strlen(fpBase), "|surv:%d", n);
        }
        /* 用关键时间戳进一步细化指纹，避免数量不变但内容更新未检出 */
        {
            const char* tsSql[] = {
                "SELECT COALESCE(MAX(collected_at),'') FROM evidence WHERE case_id=?",
                "SELECT COALESCE(MAX(created_at),'') FROM documents WHERE case_id=?",
                "SELECT COALESCE(MAX(created_at),'') FROM ingested_files WHERE case_id=?",
                "SELECT COALESCE(MAX(created_at),'') FROM scene_annotations WHERE case_id=?",
                "SELECT COALESCE(MAX(at),'') FROM case_events WHERE case_id=?",
                "SELECT COALESCE(MAX(created_at),'') FROM meetings WHERE case_id=?",
                "SELECT COALESCE(MAX(due_at),'') FROM deadlines WHERE case_id=?",
                "SELECT COALESCE(MAX(COALESCE(updated_at,created_at)),'') FROM portrait_sketches WHERE case_id=?"
            };
            int hasAnn = SwHasTableLocked("scene_annotations");
            int hasPortrait = SwHasTableLocked("portrait_sketches");
            for (int i = 0; i < 8; i++) {
                if (i == 3 && !hasAnn) continue;
                if (i == 7 && !hasPortrait) continue;
                {
                    char* v = SwScalarLocked(tsSql[i], case_id);
                    if (v && v[0] && strlen(fpBase) + strlen(v) + 4 < sizeof(fpBase)) {
                        strncat(fpBase, "|", sizeof(fpBase) - strlen(fpBase) - 1);
                        strncat(fpBase, v, sizeof(fpBase) - strlen(fpBase) - 1);
                    }
                    free(v);
                }
            }
        }
        cJSON_AddItemToObject(snap, "counts", counts);
        {
            char fpHash[65];
            Sha256Hex(fpBase, fpHash); /* 输出到独立缓冲，避免原地写入清空输入 */
            if (fpOut && fpCap > 0) SwCopy(fpOut, fpCap, fpHash);
            cJSON_AddStringToObject(snap, "fp", fpHash);
        }
    }
    DbUnlock();

    refs = cJSON_CreateObject();
    alias = cJSON_CreateObject();
    SwBuildRefsFromSnapshot(snap, refs, alias);
    if (refsOut) *refsOut = refs; else cJSON_Delete(refs);
    if (aliasOut) *aliasOut = alias; else cJSON_Delete(alias);
    if (snapStrOut) *snapStrOut = cJSON_PrintUnformatted(snap);
    return snap;
}

/* 引用规范化：尝试 refs 精确匹配、别名匹配、冒号前缀尾段匹配；返回 canonical id 或 NULL */
static const char* SwCanonRef(cJSON* refs, cJSON* alias, const char* raw, char* out, int cap) {
    char buf[256];
    const char* cand[4];
    int nc = 0;
    if (!raw || !raw[0] || !refs) return NULL;
    SwTrim(raw, buf, sizeof(buf));
    /* 去掉引号 */
    {
        int n = (int)strlen(buf);
        while (n > 0 && (buf[n - 1] == '"' || buf[n - 1] == '\'' || buf[n - 1] == ',')) buf[--n] = 0;
        if (buf[0] == '"' || buf[0] == '\'') memmove(buf, buf + 1, strlen(buf));
    }
    if (!buf[0]) return NULL;
    cand[nc++] = buf;
    {
        char* colon = strchr(buf, ':');
        if (colon) {
            char tail[200];
            SwTrim(colon + 1, tail, sizeof(tail));
            if (tail[0]) cand[nc++] = tail;
        }
    }
    for (int i = 0; i < nc; i++) {
        cJSON* r = cJSON_GetObjectItemCaseSensitive(refs, cand[i]);
        if (r) {
            SwCopy(out, cap, cand[i]);
            return out;
        }
        if (alias) {
            cJSON* a = cJSON_GetObjectItemCaseSensitive(alias, cand[i]);
            if (a && cJSON_IsString(a) && a->valuestring && cJSON_GetObjectItemCaseSensitive(refs, a->valuestring)) {
                SwCopy(out, cap, a->valuestring);
                return out;
            }
        }
    }
    return NULL;
}

/* ================================================================== */
/* 专家输出构造辅助                                                    */
/* ================================================================== */

typedef struct SwExpertDef {
    const char* key;
    const char* name;
    const char* category;
    const char* role_desc;
} SwExpertDef;

static const SwExpertDef SW_EXPERTS[] = {
    { "timeline",   "时间线推演专家",     "timeline", "梳理案件时间线、发案时间、行动轨迹与不在场可能，识别时间断档与时间矛盾" },
    { "evidence",   "证据链审查专家",     "evidence", "审查证据完整性、同一性、哈希与保管链连续性，识别缺失与断裂" },
    { "people",     "人物与资金专家",     "people",   "分析人员关系、动机、利益与涉案财物/资金异常，识别未关联人员与金额矛盾" },
    { "scene",      "现场空间专家",       "scene",    "基于现场模型与空间标注分析物证位置一致性与空间锚点问题" },
    { "video",      "监控时空专家",       "video",    "将监控视频时间窗与口供/文书/结构化监控结果进行时空碰撞" },
    { "hypothesis", "假设与反证专家",     "contradiction", "生成多个竞争假设，列出支持/反驳证据与反证核查方法，防止确认偏差" },
    { "legal",      "法律程序专家",       "legal",    "审查强制措施、期限节点与文书状态/内容的程序风险" },
    { "breakthrough","突破口与行动专家",  "breakthrough", "综合高价值线索，按优先级给出可执行的下一步侦查行动与验证步骤" }
};
#define SW_EXPERT_N ((int)(sizeof(SW_EXPERTS) / sizeof(SW_EXPERTS[0])))

static cJSON* SwRefsArray(const char* refsCsv) {
    cJSON* a = cJSON_CreateArray();
    if (!refsCsv || !refsCsv[0]) return a;
    {
        const char* p = refsCsv;
        while (*p) {
            const char* bar = strchr(p, '|');
            int len = bar ? (int)(bar - p) : (int)strlen(p);
            char item[200];
            if (len > 0) {
                if (len > (int)sizeof(item) - 1) len = (int)sizeof(item) - 1;
                memcpy(item, p, len); item[len] = 0;
                {
                    char tmp[200];
                    SwTrim(item, tmp, sizeof(tmp));
                    if (tmp[0]) cJSON_AddItemToArray(a, cJSON_CreateString(tmp));
                }
            }
            if (!bar) break;
            p = bar + 1;
        }
    }
    return a;
}

static cJSON* SwStrArray(const char* csv) {
    cJSON* a = cJSON_CreateArray();
    if (!csv || !csv[0]) return a;
    {
        const char* p = csv;
        while (*p) {
            const char* bar = strchr(p, '|');
            int len = bar ? (int)(bar - p) : (int)strlen(p);
            char item[300];
            if (len > 0) { if (len > 299) len = 299; memcpy(item, p, len); item[len] = 0; cJSON_AddItemToArray(a, cJSON_CreateString(item)); }
            if (!bar) break;
            p = bar + 1;
        }
    }
    return a;
}

static void SwAddFinding(cJSON* out, const char* title, const char* detail, const char* refsCsv,
                         const char* sourcesCsv, double conf, const char* sev, const char* cat) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "findings");
    cJSON* f = cJSON_CreateObject();
    if (!arr || !f) { if (f) cJSON_Delete(f); return; }
    cJSON_AddStringToObject(f, "title", title ? title : "");
    cJSON_AddStringToObject(f, "detail", detail ? detail : "");
    cJSON_AddItemToObject(f, "evidence_refs", SwRefsArray(refsCsv));
    cJSON_AddItemToObject(f, "source_types", SwStrArray(sourcesCsv ? sourcesCsv : "local"));
    cJSON_AddNumberToObject(f, "confidence", conf);
    cJSON_AddStringToObject(f, "severity", sev ? sev : "medium");
    cJSON_AddStringToObject(f, "category", cat ? cat : "other");
    cJSON_AddStringToObject(f, "source", "local-rule");
    cJSON_AddItemToArray(arr, f);
}

static void SwAddGap(cJSON* out, const char* title, const char* detail, const char* refsCsv,
                     const char* sev, const char* suggestion) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "gaps");
    cJSON* g = cJSON_CreateObject();
    if (!arr || !g) { if (g) cJSON_Delete(g); return; }
    cJSON_AddStringToObject(g, "title", title ? title : "");
    cJSON_AddStringToObject(g, "detail", detail ? detail : "");
    cJSON_AddItemToObject(g, "refs", SwRefsArray(refsCsv));
    cJSON_AddStringToObject(g, "severity", sev ? sev : "medium");
    cJSON_AddStringToObject(g, "suggestion", suggestion ? suggestion : "");
    cJSON_AddStringToObject(g, "source", "local-rule");
    cJSON_AddItemToArray(arr, g);
}

static void SwAddAction(cJSON* out, const char* action, const char* reason, int priority, const char* relatedCsv) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "next_actions");
    cJSON* a = cJSON_CreateObject();
    if (!arr || !a) { if (a) cJSON_Delete(a); return; }
    if (priority < 1) priority = 1;
    if (priority > 5) priority = 5;
    cJSON_AddStringToObject(a, "action", action ? action : "");
    cJSON_AddStringToObject(a, "reason", reason ? reason : "");
    cJSON_AddNumberToObject(a, "priority", priority);
    cJSON_AddItemToObject(a, "related_ids", SwRefsArray(relatedCsv));
    cJSON_AddStringToObject(a, "source", "local-rule");
    cJSON_AddItemToArray(arr, a);
}

static void SwAddHyp(cJSON* out, const char* text, const char* kind, const char* supportCsv,
                     const char* refuteCsv, const char* verifyCsv, double score) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "hypotheses");
    cJSON* h = cJSON_CreateObject();
    if (!arr || !h) { if (h) cJSON_Delete(h); return; }
    cJSON_AddStringToObject(h, "text", text ? text : "");
    cJSON_AddStringToObject(h, "kind", kind ? kind : "other");
    cJSON_AddItemToObject(h, "support_refs", SwRefsArray(supportCsv));
    cJSON_AddItemToObject(h, "refute_refs", SwRefsArray(refuteCsv));
    cJSON_AddItemToObject(h, "verify", SwStrArray(verifyCsv));
    cJSON_AddNumberToObject(h, "score", score);
    cJSON_AddStringToObject(h, "source", "local-rule");
    cJSON_AddItemToArray(arr, h);
}

static void SwAddQ(cJSON* out, const char* q) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "questions");
    if (arr && q && q[0]) cJSON_AddItemToArray(arr, cJSON_CreateString(q));
}

static void SwThink(cJSON* out, const char* step, const char* detail) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "thinking");
    cJSON* s;
    if (!arr) return;
    s = cJSON_CreateObject();
    if (!s) return;
    cJSON_AddStringToObject(s, "step", step ? step : "");
    cJSON_AddStringToObject(s, "detail", detail ? detail : "");
    cJSON_AddItemToArray(arr, s);
}

static cJSON* SwNewExpertOut(const SwExpertDef* d) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "expert_key", d->key);
    cJSON_AddStringToObject(o, "expert_name", d->name);
    cJSON_AddStringToObject(o, "category", d->category);
    cJSON_AddStringToObject(o, "summary", "");
    cJSON_AddItemToObject(o, "findings", cJSON_CreateArray());
    cJSON_AddItemToObject(o, "hypotheses", cJSON_CreateArray());
    cJSON_AddItemToObject(o, "gaps", cJSON_CreateArray());
    cJSON_AddItemToObject(o, "next_actions", cJSON_CreateArray());
    cJSON_AddItemToObject(o, "questions", cJSON_CreateArray());
    cJSON_AddItemToObject(o, "thinking", cJSON_CreateArray());
    cJSON_AddBoolToObject(o, "ai_used", 0);
    cJSON_AddStringToObject(o, "status", "queued");
    cJSON_AddStringToObject(o, "model", "");
    cJSON_AddNumberToObject(o, "elapsed_ms", 0);
    cJSON_AddStringToObject(o, "error", "");
    cJSON_AddStringToObject(o, "ai_note", "");
    cJSON_AddItemToObject(o, "input_summary", cJSON_CreateObject());
    return o;
}

/* ================================================================== */
/* 本地确定性规则引擎：公共辅助                                        */
/* ================================================================== */

static cJSON* SwArrOf(cJSON* snap, const char* key) {
    cJSON* a = snap ? cJSON_GetObjectItemCaseSensitive(snap, key) : NULL;
    return (a && cJSON_IsArray(a)) ? a : NULL;
}

static int SwArrN(cJSON* snap, const char* key) {
    cJSON* a = SwArrOf(snap, key);
    return a ? cJSON_GetArraySize(a) : 0;
}
/* 局部变量名冲突规避：用 SwArrN 替代宏 */

static int SwContainsI(const char* hay, const char* needle) {
    size_t nl;
    if (!hay || !needle) return 0;
    nl = strlen(needle);
    if (nl == 0) return 1;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < nl && hay[i] && tolower((unsigned char)hay[i]) == tolower((unsigned char)needle[i])) i++;
        if (i == nl) return 1;
    }
    return 0;
}

static int SwContainsAny(const char* hay, const char* const* needles, int n) {
    for (int i = 0; i < n; i++) if (strstr(hay ? hay : "", needles[i]) || SwContainsI(hay ? hay : "", needles[i])) return 1;
    return 0;
}

static void SwCsvAppend(char* buf, int cap, const char* item) {
    int n;
    if (!buf || cap <= 0 || !item || !item[0]) return;
    n = (int)strlen(buf);
    if (n > 0 && n + 1 < cap) { buf[n++] = '|'; buf[n] = 0; }
    if (n + (int)strlen(item) < cap) snprintf(buf + n, cap - n, "%s", item);
}

static int SwSevRank(const char* s) {
    if (!s) return 1;
    if (!SwStrcmpI(s, "critical")) return 4;
    if (!SwStrcmpI(s, "high")) return 3;
    if (!SwStrcmpI(s, "medium")) return 2;
    return 1;
}

static const char* SwSevNorm(const char* s) {
    int r = SwSevRank(s);
    return r == 4 ? "critical" : (r == 3 ? "high" : (r == 2 ? "medium" : "low"));
}

/* 从文本中提取“嫌疑人/证人等 + 2-3 个汉字姓名” */
static int SwIsCjkStart(unsigned char c) { return c >= 0xE4 && c <= 0xE9; }

static int SwStopNameChar(const char* p) {
    static const char* stops[] = { "于","在","到","等","的","和","与","向","称","因","系","曾","已","未","将","被",
                                   "持","驾","乘","从","其","该","男","女","某","涉","有","为","是","正","经","对",
                                   "以","及","并","而","后","前","时","日","月","年","号","元","万","所","可","能",
                                   "不","无","进","出","离","至","供","述","交","代","反","映","电","联","身","户",
                                   "共","同","伙","单","位","公","司","人","员","犯","罪","嫌","疑","被","害","报",
                                   "当","事","被","告","原","告","证","人","群","众","乘","客","司","机","姓","名" };
    for (int i = 0; i < (int)(sizeof(stops) / sizeof(stops[0])); i++) {
        if (!strncmp(p, stops[i], strlen(stops[i]))) return 1;
    }
    return 0;
}

static int SwExtractNames(const char* text, char names[][40], int cap) {
    static const char* kws[] = { "犯罪嫌疑人","嫌疑人","证人","被害人","报案人","当事人","被告人","被害人" };
    int n = 0;
    if (!text) return 0;
    for (int k = 0; k < (int)(sizeof(kws) / sizeof(kws[0])); k++) {
        const char* p = text;
        size_t kl = strlen(kws[k]);
        while ((p = strstr(p, kws[k])) != NULL && n < cap) {
            const char* q = p + kl;
            int cjk = 0;
            char nm[40];
            int pos = 0;
            /* 跳过空白、全角空格（U+3000）与冒号（半角/全角 EF BC 9A） */
            for (;;) {
                if (*q == ' ' || *q == '\t' || *q == ':') { q++; continue; }
                if ((unsigned char)q[0] == 0xE3 && (unsigned char)q[1] == 0x80 && (unsigned char)q[2] == 0xA0) { q += 3; continue; }
                if ((unsigned char)q[0] == 0xEF && (unsigned char)q[1] == 0xBC && (unsigned char)q[2] == 0x9A) { q += 3; continue; }
                break;
            }
            while (SwIsCjkStart((unsigned char)q[0]) && cjk < 3) {
                if (SwStopNameChar(q)) break;
                if (pos + 4 >= (int)sizeof(nm)) break;
                nm[pos++] = q[0]; nm[pos++] = q[1]; nm[pos++] = q[2];
                q += 3; cjk++;
            }
            nm[pos] = 0;
            if (cjk >= 2) {
                int dup = 0;
                for (int i = 0; i < n; i++) if (!strcmp(names[i], nm)) { dup = 1; break; }
                if (!dup && !SwStopNameChar(nm)) SwCopy(names[n++], 40, nm);
            }
            p += kl;
        }
    }
    return n;
}

/* 从文本中提取“...<数字>[万]元”金额（返回个数） */
static int SwExtractYuanAmounts(const char* text, double* vals, int cap) {
    int n = 0;
    const char* p = text;
    static const char YUAN[] = "\xE5\x85\x83"; /* 元 */
    if (!text) return 0;
    while ((p = strstr(p, YUAN)) != NULL && n < cap) {
        const char* q = p;
        const char* end;
        const char* start;
        char num[40];
        int nl;
        double v;
        while (q > text && (q[-1] == ' ' || q[-1] == '\t')) q--;
        end = q;
        start = end;
        while (start > text) {
            char c = start[-1];
            if (isdigit((unsigned char)c) || c == ',' || c == '.') start--;
            else if (c == ' ') break;
            else break;
        }
        if (start < end) {
            nl = (int)(end - start);
            if (nl > 0 && nl < (int)sizeof(num)) {
                int j = 0;
                for (int i = 0; i < nl && j < (int)sizeof(num) - 1; i++) if (start[i] != ',') num[j++] = start[i];
                num[j] = 0;
                v = atof(num);
                if (v > 0) {
                    /* 前置“万” */
                    if (start > text + 3 && !strncmp(start - 3, "\xE4\xB8\x87", 3)) v *= 10000.0;
                    /* 上下文含金额相关关键词（向前 48 字节内） */
                    {
                        const char* ctx = (start - text > 48) ? start - 48 : text;
                        int okctx = 0;
                        if (strstr(ctx, "价值") || strstr(ctx, "金额") || strstr(ctx, "涉案") ||
                            strstr(ctx, "损失") || strstr(ctx, "人民币") || strstr(ctx, "标的") ||
                            strstr(ctx, "合计") || strstr(ctx, "骗取") || strstr(ctx, "盗窃")) okctx = 1;
                        if (okctx) vals[n++] = v;
                    }
                }
            }
        }
        p += 3;
    }
    return n;
}

static double SwParseMoney(const char* s) {
    char buf[64];
    int j = 0;
    if (!s) return 0;
    for (const char* p = s; *p && j < (int)sizeof(buf) - 1; p++) {
        if (isdigit((unsigned char)*p) || *p == '.' || *p == '-') buf[j++] = *p;
        else if (*p == ',' || *p == ' ') continue;
    }
    buf[j] = 0;
    return atof(buf);
}

static int SwHashChecks(const char* h, int* lenOut) {
    int n = 0;
    if (lenOut) *lenOut = 0;
    if (!h) return 0; /* 0=缺失 */
    n = (int)strlen(h);
    if (lenOut) *lenOut = n;
    if (n == 0) return 0;
    for (int i = 0; i < n; i++) if (!isxdigit((unsigned char)h[i])) return 2; /* 非法字符 */
    if (n >= 64) return 3; /* 合规 SHA-256 */
    return 1; /* 非 64 位的弱哈希（如 MD5） */
}

static int SwIsVideoEv(cJSON* e);

/* ================================================================== */
/* 专家①：时间线与不在场/行动轨迹                                      */
/* ================================================================== */

static void SwExpTimeline(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    const char* created = SwF(cs, "created_at");
    const char* occurred = SwF(cs, "occurred_at");
    cJSON* events = SwArrOf(snap, "events");
    char refs[1024];
    char detail[800];
    int evN = events ? cJSON_GetArraySize(events) : 0;
    int anomalies = 0, gaps = 0;
    SwThink(out, "读取时间线", "读取 case_events 业务动作记录与案件发案/登记时间");

    if (!occurred[0]) {
        SwAddGap(out, "案件未登记发案时间", "案件基本信息未填写 occurred_at，无法与监控时间窗、口供时间及期限节点直接对齐；建议补充发案日期/时段。",
                 cid, "medium", "补充登记案件发案时间（精确到日期或时段）");
        SwAddQ(out, "案件实际发案时间或发案时段是什么？");
        gaps++;
    }

    /* 事件时间断档（按 seq 顺序比较相邻有效时间） */
    if (events && evN >= 2) {
        const char* prevAt = NULL;
        char prevRef[48] = "";
        long prevDay = LONG_MIN;
        long maxGap = 0;
        char gapRefA[64] = "", gapRefB[64] = "", gapAtA[32] = "", gapAtB[32] = "";
        int earlyCount = 0;
        char earlyRefs[512] = "";
        long createdDay = SwDayOf(created);
        cJSON* it;
        cJSON_ArrayForEach(it, events) {
            const char* at = SwF(it, "at");
            const char* seq = SwF(it, "seq");
            long day = SwDayOf(at);
            if (day == LONG_MIN) continue;
            if (createdDay != LONG_MIN && day < createdDay && earlyCount < 50) {
                char ref[48];
                snprintf(ref, sizeof(ref), "event:%s", seq);
                SwCsvAppend(earlyRefs, sizeof(earlyRefs), ref);
                earlyCount++;
            }
            if (prevDay != LONG_MIN && day - prevDay > maxGap) {
                maxGap = day - prevDay;
                snprintf(gapRefA, sizeof(gapRefA), "%s", prevRef);
                snprintf(gapAtA, sizeof(gapAtA), "%s", prevAt ? prevAt : "");
                snprintf(gapRefB, sizeof(gapRefB), "event:%s", seq);
                SwCopy(gapAtB, sizeof(gapAtB), at);
            }
            prevDay = day;
            prevAt = at;
            snprintf(prevRef, sizeof(prevRef), "event:%s", seq);
        }
        if (maxGap >= 7) {
            char t1[40], t2[40];
            SwCopy(t1, sizeof(t1), gapAtA[0] ? gapAtA : "未知");
            SwCopy(t2, sizeof(t2), gapAtB[0] ? gapAtB : "未知");
            snprintf(detail, sizeof(detail), "时间线相邻业务动作最长间隔 %ld 天（%s → %s），期间无任何案件动作记录，存在侦查/办理断档。",
                     maxGap, t1, t2);
            SwClipUtf8(t1, sizeof(t1), gapAtA, 16); SwClipUtf8(t2, sizeof(t2), gapAtB, 16);
            snprintf(detail, sizeof(detail), "时间线相邻业务动作最长间隔 %ld 天（%s → %s），期间无任何案件动作记录，存在侦查/办理断档。",
                     maxGap, t1, t2);
            SwAddGap(out, "案件时间线存在较长断档", detail, NULL, "medium",
                     "核查断档期是否遗漏调查取证/告知/审批记录，并补充说明");
            /* 手动补 refs（两个事件） */
            {
                cJSON* gl = cJSON_GetObjectItemCaseSensitive(out, "gaps");
                cJSON* last = gl ? cJSON_GetArrayItem(gl, cJSON_GetArraySize(gl) - 1) : NULL;
                cJSON* ra = last ? cJSON_GetObjectItemCaseSensitive(last, "refs") : NULL;
                if (ra) {
                    if (gapRefA[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(gapRefA));
                    if (gapRefB[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(gapRefB));
                    if (cid[0]) cJSON_AddItemToArray(ra, cJSON_CreateString(cid));
                }
            }
            gaps++;
            anomalies++;
        }
        if (earlyCount > 0) {
            snprintf(detail, sizeof(detail), "%d 条业务动作记录的时间早于案件登记时间（%s），存在时间逻辑倒置，需核对登记时间或补录历史动作。",
                     earlyCount, created[0] ? created : "未知");
            SwAddFinding(out, "部分业务动作时间早于案件登记时间", detail, earlyRefs, "case_events,case", 0.82, "medium", "timeline");
            if (cid[0]) { /* 追加案件引用 */ }
            anomalies++;
        }
    }

    /* 关联人员是否出现在任何记录中 */
    {
        cJSON* persons = SwArrOf(snap, "persons");
        cJSON* p;
        int unmentioned = 0;
        char unRefs[512] = "", unNames[300] = "";
        cJSON* docs = SwArrOf(snap, "documents");
        cJSON* utts = SwArrOf(snap, "utterances");
        cJSON* minutes = SwArrOf(snap, "minutes");
        cJSON* anns = SwArrOf(snap, "annotations");
        cJSON_ArrayForEach(p, persons) {
            const char* nm = SwF(p, "name");
            int found = 0;
            cJSON* x;
            if (!nm[0]) continue;
            cJSON_ArrayForEach(x, events) {
                if (strstr(SwF(x, "detail"), nm) || strstr(SwF(x, "actor"), nm)) { found = 1; break; }
            }
            if (!found) cJSON_ArrayForEach(x, docs) { if (strstr(SwF(x, "content"), nm) || strstr(SwF(x, "title"), nm)) { found = 1; break; } }
            if (!found) cJSON_ArrayForEach(x, utts) { if (strstr(SwF(x, "text"), nm)) { found = 1; break; } }
            if (!found) cJSON_ArrayForEach(x, minutes) { if (strstr(SwF(x, "overview"), nm) || strstr(SwF(x, "actions"), nm)) { found = 1; break; } }
            if (!found) cJSON_ArrayForEach(x, anns) { if (strstr(SwF(x, "note"), nm) || strstr(SwF(x, "label"), nm)) { found = 1; break; } }
            if (!found) {
                unmentioned++;
                if (unmentioned <= 6) { SwCsvAppend(unRefs, sizeof(unRefs), SwF(p, "id")); SwCsvAppend(unNames, sizeof(unNames), nm); }
            }
        }
        if (unmentioned > 0) {
            char nbuf[300];
            SwCopy(nbuf, sizeof(nbuf), unNames);
            for (char* q = nbuf; *q; q++) if (*q == '|') *q = '/';
            snprintf(detail, sizeof(detail), "案件关联人员「%s」未在时间线事件、文书、笔录转写或现场标注中被提及，行动轨迹与角色缺少材料支撑。", nbuf);
            SwAddGap(out, "关联人员未出现在任何案件记录中", detail, unRefs, "medium",
                     "补充该人员询问/讯问笔录、活动轨迹与关联证据，或核对是否误关联");
            gaps++;
        }
    }

    /* 案件已移送/结案后新增或修改文书 */
    {
        const char* cst = SwF(cs, "status");
        cJSON* docs = SwArrOf(snap, "documents");
        cJSON* d;
        int after = 0;
        char arefs[1024] = "";
        if (cst[0] && (SwStrcmpI(cst, "TRANSFERRED") == 0 || SwStrcmpI(cst, "CLOSED") == 0 || SwStrcmpI(cst, "ARCHIVED") == 0) && created[0]) {
            cJSON_ArrayForEach(d, docs) {
                const char* dat = SwF(d, "created_at");
                if (dat[0] && SwTimeCompare(dat, created) > 0) {
                    after++;
                    if (after <= 8) SwCsvAppend(arefs, sizeof(arefs), SwF(d, "id"));
                }
            }
            if (after > 0) {
                snprintf(detail, sizeof(detail), "案件状态为 %s（已移送/结案）后，仍有 %d 份文书新建或更新，需确认是否履行退回补充侦查/补充取证审批程序。", cst, after);
                SwAddGap(out, "移送后新增文书需核对程序", detail, arefs, "medium",
                         "核对移送后新增文书的审批依据，必要时记录补充侦查程序");
                gaps++;
            }
        }
    }

    /* 发案时间与监控/陈述时间窗一致性 */
    {
        const char* occ = occurred;
        if (occ[0]) {
            SwTimeWin ow[2];
            int on = SwScanTimeWins(occ, ow, 2);
            if (on > 0) {
                cJSON* evs = SwArrOf(snap, "evidence");
                cJSON* e;
                cJSON_ArrayForEach(e, evs) {
                    const char* desc = SwF(e, "description");
                    if (!SwIsVideoEv(e)) continue;
                    SwTimeWin ew[2];
                    int en = SwScanTimeWins(desc, ew, 2);
                    for (int i = 0; i < en; i++) {
                        if (ow[0].start < ew[i].start || ow[0].end > ew[i].end) {
                            int dist = ow[0].start < ew[i].start ? ew[i].start - ow[0].end : ow[0].start - ew[i].end;
                            if (dist > 15) {
                                snprintf(detail, sizeof(detail), "案件登记发案时间 %s 与证据 %s 记载监控时间窗 %s 不吻合（相差约 %d 分钟）。",
                                         occ, SwF(e, "code"), ew[i].raw, dist);
                                refs[0] = 0;
                                SwCsvAppend(refs, sizeof(refs), cid);
                                SwCsvAppend(refs, sizeof(refs), SwF(e, "id"));
                                SwAddFinding(out, "发案时间与监控时间窗不吻合", detail, refs, "case,evidence", 0.8, "high", "contradiction");
                                anomalies++;
                            }
                        }
                    }
                }
            }
        }
    }

    {
        char sum[512];
        snprintf(sum, sizeof(sum), "共分析 %d 条时间线事件；发现时间异常/矛盾 %d 项、时间线缺口 %d 项。",
                 evN, anomalies, gaps);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家②：证据链完整性与同一性/保管链审查                              */
/* ================================================================== */

static void SwExpEvidence(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    cJSON* evs = SwArrOf(snap, "evidence");
    cJSON* cust = SwArrOf(snap, "custody");
    cJSON* anas = SwArrOf(snap, "evidence_analysis");
    cJSON* anns = SwArrOf(snap, "annotations");
    int evN = evs ? cJSON_GetArraySize(evs) : 0;
    int unsealed = 0, missingHash = 0, weakHash = 0, noCust = 0, memUnsealed = 0, memNoCust = 0, memHash = 0;
    char unRefs[1024] = "", mhRefs[1024] = "", whRefs[1024] = "", ncRefs[1024] = "", wcRefs[1024] = "";
    char names[300], mhNames[300], ncNames[300];
    char detail[800];
    names[0] = mhNames[0] = ncNames[0] = 0;
    SwThink(out, "读取证据与保管链", "核对证据状态/哈希/保管链连续性/鉴定记录/同一性");

    if (evN == 0) {
        SwAddGap(out, "案件尚无证据记录", "证据表为空，无法开展证据链完整性审查；建议尽快固定现场物证、电子数据与证人证言。", cid, "high", "补充录入证据并封存");
        cJSON_AddStringToObject(out, "summary", "案件无证据记录，未能开展证据链审查。");
        return;
    }

    {
        cJSON* e;
        cJSON_ArrayForEach(e, evs) {
            const char* id = SwF(e, "id");
            const char* code = SwF(e, "code");
            const char* st = SwF(e, "status");
            const char* h = SwF(e, "hash");
            int sealed = SwContainsI(st, "SEALED") || SwContainsI(st, "TRANSFER") || SwContainsI(st, "ARCHIV");
            if (strstr(st, "已封存") || strstr(st, "已移送") || strstr(st, "已归档")) sealed = 1;
            if (!sealed) {
                unsealed++;
                if (memUnsealed < 8) { SwCsvAppend(unRefs, sizeof(unRefs), id); SwCsvAppend(names, sizeof(names), code[0] ? code : id); }
            }
            {
                int hl = 0, hc = SwHashChecks(h, &hl);
                if (hc == 0) {
                    missingHash++;
                    if (memHash < 8) { SwCsvAppend(mhRefs, sizeof(mhRefs), id); SwCsvAppend(mhNames, sizeof(mhNames), code[0] ? code : id); memHash++; }
                } else if (hc == 1 || hc == 2) {
                    weakHash++;
                    if (memHash + weakHash <= 10) SwCsvAppend(whRefs, sizeof(whRefs), id);
                }
            }
            /* 保管链 */
            {
                int cn = 0, placed = 0;
                cJSON* c;
                cJSON_ArrayForEach(c, cust) {
                    if (strcmp(SwF(c, "evidence_id"), id) != 0) continue;
                    cn++;
                }
                if (cn == 0) {
                    noCust++;
                    if (memNoCust < 8) { SwCsvAppend(ncRefs, sizeof(ncRefs), id); SwCsvAppend(ncNames, sizeof(ncNames), code[0] ? code : id); memNoCust++; }
                } else {
                    /* 哈希链连续性 + 签名 + 时间 */
                    char prevHash[80] = "";
                    int idx = 0, breaks = 0, noSig = 0, noAt = 0;
                    char breakRefs[512] = "", sigRefs[512] = "";
                    cJSON_ArrayForEach(c, cust) {
                        if (strcmp(SwF(c, "evidence_id"), id) != 0) continue;
                        idx++;
                        if (idx == 1) {
                            const char* ph = SwF(c, "prev_hash");
                            if (ph[0] && SwStrcmpI(ph, "GENESIS") != 0 && SwStrcmpI(ph, "GENESIS_HASH") != 0) {
                                breaks++;
                                SwCsvAppend(breakRefs, sizeof(breakRefs), SwF(c, "id"));
                            }
                        } else {
                            if (strcmp(SwF(c, "prev_hash"), prevHash) != 0) {
                                breaks++;
                                if (strlen(breakRefs) < 350) SwCsvAppend(breakRefs, sizeof(breakRefs), SwF(c, "id"));
                            }
                        }
                        SwCopy(prevHash, sizeof(prevHash), SwF(c, "hash"));
                        if (!SwF(c, "at")[0]) noAt++;
                        {
                            const char* act = SwF(c, "action");
                            if (!SwContainsI(act, "DISCOVER") && !SwContainsI(act, "REGISTER") && !SwContainsI(act, "CREATE") &&
                                !strstr(act, "发现") && !strstr(act, "登记") && !SwF(c, "signature")[0]) {
                                noSig++;
                                if (strlen(sigRefs) < 350) SwCsvAppend(sigRefs, sizeof(sigRefs), SwF(c, "id"));
                            }
                        }
                    }
                    if (breaks > 0) {
                        char refs2[700] = "";
                        SwCsvAppend(refs2, sizeof(refs2), id);
                        SwCsvAppend(refs2, sizeof(refs2), breakRefs);
                        snprintf(detail, sizeof(detail), "证据 %s（%s）保管链存在 %d 处哈希链接续断裂（prev_hash 与上一条 hash 不一致或首条非 GENESIS），保管链完整性存疑。",
                                 code[0] ? code : id, SwF(e, "type"), breaks);
                        SwAddFinding(out, "证据保管链哈希链接续断裂", detail, refs2, "evidence,custody", 0.94, "critical", "evidence");
                    }
                    if (noSig > 0) {
                        char refs2[700] = "";
                        SwCsvAppend(refs2, sizeof(refs2), id);
                        SwCsvAppend(refs2, sizeof(refs2), sigRefs);
                        snprintf(detail, sizeof(detail), "证据 %s（%s）保管链有 %d 次流转记录缺少签名，无法确认交接责任。",
                                 code[0] ? code : id, SwF(e, "type"), noSig);
                        SwAddFinding(out, "保管链流转记录缺少签名", detail, refs2, "custody", 0.85, "medium", "evidence");
                    }
                    if (noAt > 0) {
                        char refs2[300] = "";
                        SwCsvAppend(refs2, sizeof(refs2), id);
                        snprintf(detail, sizeof(detail), "证据 %s（%s）保管链有 %d 条记录缺少流转时间。", code[0] ? code : id, SwF(e, "type"), noAt);
                        SwAddGap(out, "保管链记录缺少时间", detail, refs2, "low", "补录流转时间并核对交接单据");
                    }
                    (void)placed;
                }
            }
        }
    }

    if (noCust > 0) {
        char nm[300]; SwCopy(nm, sizeof(nm), ncNames);
        for (char* q = nm; *q; q++) if (*q == '|') *q = '/';
        snprintf(detail, sizeof(detail), "%d 项证据完全没有保管链（evidence_custody）记录：%s%s，无法证明提取来源、封存状态与流转经过。",
                 noCust, nm, noCust > 8 ? " 等" : "");
        SwAddFinding(out, "证据缺少保管链记录", detail, ncRefs, "evidence,custody", 0.95, "high", "evidence");
        SwAddAction(out, "逐项补齐缺失保管链的证据流转记录（提取/封存/送检/移交）并校验哈希链",
                    "保管链缺失会直接影响证据合法性与同一性认定", 5, ncRefs);
    }
    if (missingHash > 0) {
        char nm[300]; SwCopy(nm, sizeof(nm), mhNames);
        for (char* q = nm; *q; q++) if (*q == '|') *q = '/';
        snprintf(detail, sizeof(detail), "%d 项证据哈希为空：%s，无法验证证据同一性与未被篡改。", missingHash, nm);
        SwAddFinding(out, "证据缺少哈希值", detail, mhRefs, "evidence", 0.96, "high", "evidence");
        SwAddAction(out, "对缺少哈希的证据重新计算 SHA-256 并登记封存", "哈希是电子证据与物证同一性的基础", 5, mhRefs);
    }
    if (weakHash > 0) {
        snprintf(detail, sizeof(detail), "%d 项证据哈希不是 64 位 SHA-256（疑似 32 位摘要或格式异常），抗碰撞能力不足，建议升级哈希算法并重新登记。", weakHash);
        SwAddFinding(out, "证据哈希长度/格式不符合 SHA-256", detail, whRefs, "evidence", 0.8, "medium", "evidence");
    }
    if (unsealed > 0) {
        char nm[300]; SwCopy(nm, sizeof(nm), names);
        for (char* q = nm; *q; q++) if (*q == '|') *q = '/';
        snprintf(detail, sizeof(detail), "%d 项证据状态仍为未封存/未流转（如 DISCOVERED）：%s%s，建议及时查封固定并完善状态。",
                 unsealed, nm, unsealed > 8 ? " 等" : "");
        SwAddFinding(out, "部分证据未封存/未流转", detail, unRefs, "evidence", 0.88, "medium", "evidence");
    }

    /* 哈希重复（同一性重复/重复入库） */
    {
        char dupRefs[800] = "";
        int dupGroups = 0, dupEv = 0;
        cJSON* e;
        cJSON_ArrayForEach(e, evs) {
            const char* h = SwF(e, "hash");
            int hl = (int)strlen(h);
            if (hl < 16) continue;
            int seenBefore = 0;
            cJSON* p;
            cJSON_ArrayForEach(p, evs) {
                if (p == e) break;
                if (!strcmp(SwF(p, "hash"), h)) { seenBefore = 1; break; }
            }
            if (seenBefore) continue;
            /* 统计同哈希个数 */
            {
                int cnt = 0;
                cJSON* q;
                cJSON_ArrayForEach(q, evs) if (!strcmp(SwF(q, "hash"), h)) cnt++;
                if (cnt > 1) {
                    dupGroups++;
                    dupEv += cnt;
                    cJSON_ArrayForEach(q, evs) if (!strcmp(SwF(q, "hash"), h) && strlen(dupRefs) < 650) SwCsvAppend(dupRefs, sizeof(dupRefs), SwF(q, "id"));
                }
            }
        }
        if (dupGroups > 0) {
            snprintf(detail, sizeof(detail), "发现 %d 组证据哈希完全相同（共 %d 项证据），可能是同一物证重复录入或复制件未单独标识，需核对同一性并合并/说明。",
                     dupGroups, dupEv);
            SwAddFinding(out, "证据哈希重复（同一性存疑）", detail, dupRefs, "evidence", 0.8, "medium", "evidence");
        }
    }

    /* 物证缺少鉴定/检验记录 */
    {
        cJSON* e;
        int need = 0, miss = 0;
        char missRefs[1024] = "", missCodes[300] = "";
        cJSON_ArrayForEach(e, evs) {
            const char* type = SwF(e, "type");
            const char* id = SwF(e, "id");
            int needAna = strstr(type, "物证") || strstr(type, "痕迹") || strstr(type, "生物") ||
                          strstr(type, "枪弹") || strstr(type, "毒品") || strstr(type, "文件检验") || strstr(type, "电子数据");
            if (!needAna) continue;
            need++;
            {
                int has = 0;
                cJSON* a;
                cJSON_ArrayForEach(a, anas) if (!strcmp(SwF(a, "evidence_id"), id)) { has = 1; break; }
                if (!has) {
                    miss++;
                    if (miss <= 8) { SwCsvAppend(missRefs, sizeof(missRefs), id); SwCsvAppend(missCodes, sizeof(missCodes), SwF(e, "code")); }
                }
            }
        }
        if (miss > 0) {
            char nm[300]; SwCopy(nm, sizeof(nm), missCodes);
            for (char* q = nm; *q; q++) if (*q == '|') *q = '/';
            snprintf(detail, sizeof(detail), "%d 项物证类证据未见鉴定/检验记录（evidence_analysis）：%s，缺少同一性认定或性质鉴定意见。", miss, nm);
            SwAddGap(out, "物证缺少鉴定/检验记录", detail, missRefs, "medium", "委托有资质机构鉴定/检验，并将鉴定意见入卷");
            SwAddAction(out, "对未鉴定的物证类证据安排送检并补录鉴定意见", "物证鉴定意见是认定同一性与涉案物品性质的关键证据", 4, missRefs);
        }
    }

    /* 证据未建立任何现场标注/入库关联 */
    {
        cJSON* e;
        int unlinked = 0;
        char ulRefs[600] = "";
        cJSON* ing = SwArrOf(snap, "ingest");
        cJSON_ArrayForEach(e, evs) {
            const char* id = SwF(e, "id");
            const char* type = SwF(e, "type");
            int linked = 0;
            cJSON* a, *g;
            if (strstr(type, "三维重建")) continue;
            cJSON_ArrayForEach(a, anns) if (!strcmp(SwF(a, "evidence_id"), id)) { linked = 1; break; }
            if (!linked) cJSON_ArrayForEach(g, ing) if (!strcmp(SwF(g, "linked_id"), id)) { linked = 1; break; }
            if (!linked) {
                unlinked++;
                if (unlinked <= 8) SwCsvAppend(ulRefs, sizeof(ulRefs), id);
            }
        }
        if (unlinked > 0) {
            snprintf(detail, sizeof(detail), "%d 项证据既未在现场标注中落位，也未与入库文件/文书建立关联，来源链路不完整。", unlinked);
            SwAddGap(out, "证据未与现场或入库记录关联", detail, ulRefs, "low", "补充现场标注或入库关联，形成证据-空间-来源闭环");
        }
    }

    {
        char sum[420];
        snprintf(sum, sizeof(sum), "审查 %d 项证据、%d 条保管链记录：未封存 %d 项、缺哈希 %d 项、弱哈希 %d 项、缺保管链 %d 项。",
                 evN, cust ? cJSON_GetArraySize(cust) : 0, unsealed, missingHash, weakHash, noCust);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家③：人物关系/动机/利益与资金财物异常                             */
/* ================================================================== */

static void SwExpPeople(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    cJSON* persons = SwArrOf(snap, "persons");
    cJSON* docs = SwArrOf(snap, "documents");
    cJSON* props = SwArrOf(snap, "properties");
    cJSON* fins = SwArrOf(snap, "finance");
    cJSON* kgf = SwArrOf(snap, "kg_facts");
    int pn = persons ? cJSON_GetArraySize(persons) : 0;
    int anomalies = 0, gaps = 0;
    char detail[900];
    SwThink(out, "读取人员与财物", "检查人员关联、文书提及人员、涉案金额一致性、财物状态与资金流水");

    if (pn == 0) {
        SwAddFinding(out, "案件未关联任何人员", "case_persons 为空，案件没有嫌疑人、证人、被害人或报案人记录，无法开展关系、动机与不在场分析。",
                     cid, "case", 0.92, "high", "people");
        SwAddGap(out, "案件人员缺失", "未登记任何案件关联人员，人员关系网与询问/讯问对象缺失。", cid, "high", "根据文书/笔录补充登记人员并关联角色");
        gaps++;
    }

    /* 文书提及人员未关联（如“嫌疑人张三/李四”） */
    {
        char missingNames[10][40];
        char missingRefs[10][80];
        int missN = 0;
        cJSON* d;
        cJSON_ArrayForEach(d, docs) {
            const char* content = SwF(d, "content");
            char nm[12][40];
            int nn = SwExtractNames(content, nm, 12);
            for (int i = 0; i < nn && missN < 10; i++) {
                int linked = 0, dup = 0;
                cJSON* p;
                cJSON_ArrayForEach(p, persons) if (!strcmp(SwF(p, "name"), nm[i])) { linked = 1; break; }
                if (linked) continue;
                for (int k = 0; k < missN; k++) if (!strcmp(missingNames[k], nm[i])) { dup = 1; break; }
                if (dup) continue;
                SwCopy(missingNames[missN], 40, nm[i]);
                SwCopy(missingRefs[missN], 80, SwF(d, "id"));
                missN++;
            }
        }
        if (missN > 0) {
            char refs[1024] = "", names[400] = "";
            SwCsvAppend(refs, sizeof(refs), cid);
            for (int i = 0; i < missN; i++) {
                SwCsvAppend(refs, sizeof(refs), missingRefs[i]);
                SwCsvAppend(names, sizeof(names), missingNames[i]);
            }
            {
                char nm2[400]; int nm2p = 0;
                for (const char* q = names; *q && nm2p < (int)sizeof(nm2) - 4; q++) {
                    if (*q == '|') { memcpy(nm2 + nm2p, "、", 3); nm2p += 3; }
                    else nm2[nm2p++] = *q;
                }
                nm2[nm2p] = 0;
                snprintf(detail, sizeof(detail), "文书记载提及人员「%s」，但案件人员库/关联表（persons/case_persons）中未登记，人员身份、角色与关系无法核实。", nm2);
            }
            SwAddFinding(out, "文书提及人员未在案件人员中关联", detail, refs, "document,person", 0.9, "high", "people");
            SwAddAction(out, "核实文书记载的涉案人员身份并补录/关联到案件人员", "人员未入卷会导致关系网、讯问与强制措施对象缺失", 5, refs);
            anomalies++;
        }
    }

    /* 文书金额 vs 涉案财物价值 */
    {
        double docAmounts[24];
        char docAmountRefs[24][80];
        int dn = 0;
        cJSON* d;
        cJSON_ArrayForEach(d, docs) {
            double vals[8];
            int vn = SwExtractYuanAmounts(SwF(d, "content"), vals, 8);
            for (int i = 0; i < vn && dn < 24; i++) {
                int dup = 0;
                for (int k = 0; k < dn; k++) if (fabs(docAmounts[k] - vals[i]) < 0.01 && !strcmp(docAmountRefs[k], SwF(d, "id"))) { dup = 1; break; }
                if (dup) continue;
                docAmounts[dn] = vals[i];
                SwCopy(docAmountRefs[dn], 80, SwF(d, "id"));
                dn++;
            }
        }
        double propTotal = 0;
        int propN = 0;
        char propRefs[800] = "", propNames[300] = "";
        cJSON* p;
        cJSON_ArrayForEach(p, props) {
            double v = SwParseMoney(SwF(p, "value"));
            propN++;
            propTotal += v;
            if (strlen(propRefs) < 600) SwCsvAppend(propRefs, sizeof(propRefs), SwF(p, "id"));
            if (strlen(propNames) < 250) SwCsvAppend(propNames, sizeof(propNames), SwF(p, "name"));
        }
        if (dn > 0) {
            /* 文书之间金额不一致 */
            int hasMulti = 0;
            for (int i = 0; i < dn; i++) for (int k = i + 1; k < dn; k++)
                if (fabs(docAmounts[i] - docAmounts[k]) > 1.0 && strcmp(docAmountRefs[i], docAmountRefs[k]) != 0) hasMulti = 1;
            char amtList[400] = "";
            for (int i = 0; i < dn && i < 6; i++) {
                char b[64]; snprintf(b, sizeof(b), "%.0f元(%s)", docAmounts[i], docAmountRefs[i]);
                if (i) strncat(amtList, "、", sizeof(amtList) - strlen(amtList) - 1);
                strncat(amtList, b, sizeof(amtList) - strlen(amtList) - 1);
            }
            if (hasMulti) {
                char refs[800] = "";
                SwCsvAppend(refs, sizeof(refs), cid);
                for (int i = 0; i < dn && i < 6; i++) SwCsvAppend(refs, sizeof(refs), docAmountRefs[i]);
                snprintf(detail, sizeof(detail), "多份文书对涉案金额记载不一致：%s，需核对以哪份文书及原始票据为准。", amtList);
                SwAddFinding(out, "多份文书涉案金额记载互相矛盾", detail, refs, "document", 0.9, "high", "contradiction");
                anomalies++;
            }
            if (propN > 0 && propTotal > 0) {
                int mismatch = 0;
                for (int i = 0; i < dn; i++) {
                    double diff = fabs(docAmounts[i] - propTotal);
                    if (fabs(docAmounts[i]) > 1.0 && diff > (propTotal > 100 ? propTotal * 0.01 : 1.0)) mismatch = 1;
                }
                if (mismatch) {
                    char refs[1200] = "";
                    SwCsvAppend(refs, sizeof(refs), cid);
                    SwCsvAppend(refs, sizeof(refs), propRefs);
                    for (int i = 0; i < dn && i < 6; i++) SwCsvAppend(refs, sizeof(refs), docAmountRefs[i]);
                    {
                        char pn2[300]; SwCopy(pn2, sizeof(pn2), propNames);
                        for (char* q = pn2; *q; q++) if (*q == '|') *q = '/';
                        snprintf(detail, sizeof(detail), "涉案财物登记价值合计 %.0f 元（%s），但文书记载金额为 %s，金额不一致，存在价值认定/记载错误或赃物范围差异。",
                                 propTotal, pn2, amtList);
                    }
                    SwAddFinding(out, "文书金额与涉案财物登记价值不一致", detail, refs, "document,property", 0.9, "high", "contradiction");
                    SwAddAction(out, "核对涉案财物估价/票据与文书金额，统一认定口径并更正文书", "金额矛盾直接影响定罪量刑与追赃挽损", 5, refs);
                    anomalies++;
                }
            }
        }
    }

    /* 涉案财物状态与估价 */
    {
        cJSON* p;
        int custodyN = 0, noVal = 0, neverAppr = 0;
        char cRefs[800] = "", nvRefs[400] = "";
        cJSON_ArrayForEach(p, props) {
            const char* st = SwF(p, "status");
            double v = SwParseMoney(SwF(p, "value"));
            if (v <= 0) { noVal++; if (strlen(nvRefs) < 350) SwCsvAppend(nvRefs, sizeof(nvRefs), SwF(p, "id")); }
            if (SwContainsI(st, "CUSTODY") || strstr(st, "保管") || SwContainsI(st, "SEIZED") || strstr(st, "扣押")) {
                custodyN++;
                if (strlen(cRefs) < 650) SwCsvAppend(cRefs, sizeof(cRefs), SwF(p, "id"));
            }
            if (!SwContainsI(st, "APPRAISED") && !SwContainsI(st, "DISPOSED") && !SwContainsI(st, "RETURNED") &&
                !SwContainsI(st, "TRANSFERRED") && !strstr(st, "估价") && !strstr(st, "返还") && !strstr(st, "处置") && !strstr(st, "移送")) neverAppr++;
        }
        if (noVal > 0) {
            snprintf(detail, sizeof(detail), "%d 项涉案财物未登记价值或价值为 0，无法计算涉案金额与处置依据。", noVal);
            SwAddGap(out, "涉案财物缺少价值登记", detail, nvRefs, "medium", "补充价格认定/估价依据");
            gaps++;
        }
        if (custodyN > 0 && neverAppr > 0) {
            snprintf(detail, sizeof(detail), "%d 项涉案财物仍处于扣押/保管状态，未见估价、返还、移送或处置记录，需跟进涉案财物处置程序。", custodyN);
            SwAddGap(out, "涉案财物尚未估价/处置", detail, cRefs, "medium", "委托价格认定并登记后续处置/返还情况");
            SwAddAction(out, "对在库涉案财物开展价格认定并完善处置台账", "涉案财物长期未处置存在管理风险与价值认定缺失", 3, cRefs);
            gaps++;
        }
    }

    /* 资金流水 */
    if (fins && cJSON_GetArraySize(fins) > 0) {
        double total = 0, big = 0;
        int fn = cJSON_GetArraySize(fins), bigN = 0, personHit = 0;
        char bigRefs[800] = "", personRefs[800] = "", personNames[200] = "";
        cJSON* f;
        cJSON_ArrayForEach(f, fins) {
            double amt = SwParseMoney(SwF(f, "amount"));
            total += amt;
            if (amt >= 50000) { bigN++; big += amt; if (strlen(bigRefs) < 650) SwCsvAppend(bigRefs, sizeof(bigRefs), SwF(f, "id")); }
            {
                const char* from = SwF(f, "account_from");
                const char* to = SwF(f, "account_to");
                cJSON* p;
                cJSON_ArrayForEach(p, persons) {
                    const char* nm = SwF(p, "name");
                    if (nm[0] && (strstr(from, nm) || strstr(to, nm))) {
                        personHit++;
                        if (strlen(personRefs) < 650) SwCsvAppend(personRefs, sizeof(personRefs), SwF(f, "id"));
                        if (strlen(personNames) < 150) SwCsvAppend(personNames, sizeof(personNames), nm);
                    }
                }
            }
        }
        if (bigN > 0) {
            snprintf(detail, sizeof(detail), "资金流水中发现 %d 笔大额交易（单笔≥5万元，合计 %.0f 元），共 %d 笔交易合计 %.0f 元，建议核查资金来源与去向。", bigN, big, fn, total);
            SwAddFinding(out, "发现大额资金交易需穿透核查", detail, bigRefs, "finance", 0.82, "high", "finance");
            SwAddAction(out, "调取相关账户流水与凭证，穿透核查大额资金来源去向", "资金异常往往对应赃款转移或利益输送", 4, bigRefs);
            anomalies++;
        }
        if (personHit > 0) {
            char nm[200]; SwCopy(nm, sizeof(nm), personNames);
            for (char* q = nm; *q; q++) if (*q == '|') *q = '/';
            snprintf(detail, sizeof(detail), "资金流水中有 %d 笔交易与案件关联人员「%s」相关，需核实交易性质与涉案关联。", personHit, nm);
            SwAddFinding(out, "涉案人员名下/关联账户存在资金往来", detail, personRefs, "finance,person", 0.8, "high", "finance");
            anomalies++;
        }
    } else {
        SwAddGap(out, "未查询到资金交易流水", "finance_transactions 表为空，资金去向与利益关联尚未查证；建议调取相关人员银行/第三方支付流水。",
                 cid, "medium", "调取涉案人员及相关账户资金流水并录入");
        gaps++;
    }

    /* 知识图谱事实冲突：同一主体+关系出现不同客体取值 */
    {
        cJSON* keys = cJSON_CreateObject();
        cJSON* f;
        int conflicts = 0;
        char crefs[800] = "";
        cJSON_ArrayForEach(f, kgf) {
            const char* subj = SwF(f, "subject"), *pred = SwF(f, "predicate"), *obj = SwF(f, "object");
            const char* fid = SwF(f, "id");
            char key[300], val[300];
            cJSON* existing;
            if (!subj[0] || !pred[0]) continue;
            snprintf(key, sizeof(key), "%s|%s", subj, pred);
            snprintf(val, sizeof(val), "%s", obj);
            existing = cJSON_GetObjectItemCaseSensitive(keys, key);
            if (!existing) {
                cJSON_AddStringToObject(keys, key, val);
            } else if (existing->valuestring && strcmp(existing->valuestring, val) != 0) {
                conflicts++;
                if (fid[0] && strlen(crefs) < 650) SwCsvAppend(crefs, sizeof(crefs), fid);
            }
        }
        if (conflicts > 0) {
            snprintf(detail, sizeof(detail), "知识图谱事实中存在 %d 处“同一主体+关系”下客体取值不一致的冲突，需核对原始来源并确认采信事实。", conflicts);
            SwAddFinding(out, "知识图谱事实存在冲突取值", detail, crefs[0] ? crefs : cid, "kg", 0.85, "high", "contradiction");
            SwAddAction(out, "核对知识图谱冲突事实的原始来源并统一口径", "同一事实多种取值会导致认定矛盾", 4, crefs[0] ? crefs : cid);
            anomalies++;
        }
        cJSON_Delete(keys);
    }

    {
        char sum[400];
        snprintf(sum, sizeof(sum), "关联人员 %d 名，涉案财物 %d 项，资金流水 %d 笔；发现人员/金额/资金异常 %d 项、缺口 %d 项。",
                 pn, props ? cJSON_GetArraySize(props) : 0, fins ? cJSON_GetArraySize(fins) : 0, anomalies, gaps);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家④：现场空间重建与物证位置一致性                                 */
/* ================================================================== */

static void SwExpScene(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    cJSON* models = SwArrOf(snap, "models");
    cJSON* anns = SwArrOf(snap, "annotations");
    cJSON* evs = SwArrOf(snap, "evidence");
    int mn = models ? cJSON_GetArraySize(models) : 0;
    int an = anns ? cJSON_GetArraySize(anns) : 0;
    int unplaced = 0, noEv = 0, badEv = 0, camUnplaced = 0, dimMiss = 0;
    char unRefs[1024] = "", noEvRefs[800] = "", badRefs[600] = "", camRefs[600] = "", dimRefs[400] = "";
    char detail[800];
    SwThink(out, "读取现场模型与标注", "核对 3D 模型尺寸标定、标注落位状态、证据引用与空间位置一致性");

    /* 模拟画像/还原图成果纳入现场空间专家研判（只在真实存在时输出） */
    {
        cJSON* pts = SwArrOf(snap, "portraits");
        int pn = pts ? cJSON_GetArraySize(pts) : 0;
        if (pn > 0) {
            int pscene = 0, pother = 0;
            char ptitle[300] = "", pref[800] = "";
            cJSON* p;
            cJSON_ArrayForEach(p, pts) {
                const char* tt = SwF(p, "target_type");
                if (!strcmp(tt, "scene")) pscene++;
                else pother++;
                if (!ptitle[0]) {
                    snprintf(ptitle, sizeof(ptitle), "%s（%s）", SwF(p, "name"), tt);
                    SwCsvAppend(pref, sizeof(pref), SwF(p, "id"));
                }
            }
            snprintf(detail, sizeof(detail), "案件已保存模拟画像/还原图 %d 张（现场还原 %d 张，嫌疑人/车辆/物证等 %d 张），首条：%s。",
                     pn, pscene, pother, ptitle);
            if (pother > 0 && pscene == 0) {
                SwAddGap(out, "已有画像但尚无现场还原图", detail, pref, "low",
                         "在模拟画像室生成现场还原图，或开展言景核验/动态重演/推演沙盘联动");
                SwAddAction(out, "基于现有画像生成现场还原图并开展言景核验/动态重演/推演沙盘联动",
                            "把嫌疑人/车辆/物证画像落到案发瞬间与现场空间验证", 5, pref);
            } else {
                SwAddFinding(out, "已纳入模拟画像/还原图成果", detail, pref, "portrait", 0.8, "info", "scene");
            }
        }
    }

    if (mn == 0) {
        SwAddGap(out, "尚未建立现场三维模型", "scene_models 为空，无法基于三维空间开展物证位置与行动轨迹重建。", cid, "medium", "完成现场三维扫描/建模并标定真实尺寸");
    } else {
        cJSON* m;
        cJSON_ArrayForEach(m, models) {
            double l = SwFn(m, "real_length", 0), w = SwFn(m, "real_width", 0);
            if (l <= 0 || w <= 0) {
                dimMiss++;
                if (dimMiss <= 6) SwCsvAppend(dimRefs, sizeof(dimRefs), SwF(m, "id"));
            }
        }
        if (dimMiss > 0) {
            snprintf(detail, sizeof(detail), "%d 个现场三维模型缺少真实尺寸标定（real_length/real_width 缺失或为 0），空间距离推算不可靠。", dimMiss);
            SwAddGap(out, "现场模型缺少真实尺寸标定", detail, dimRefs, "low", "补充模型比例尺/真实尺寸标定");
        }
    }

    if (an == 0) {
        SwAddGap(out, "现场无空间标注", "scene_annotations 为空，无法核验物证/监控点位在空间中的位置关系。", cid, "medium", "在三维现场中标注关键物证与监控点位");
    } else {
        cJSON* a;
        cJSON_ArrayForEach(a, anns) {
            const char* id = SwF(a, "id");
            const char* kind = SwF(a, "kind");
            const char* st = SwF(a, "status");
            const char* eid = SwF(a, "evidence_id");
            double x = SwFn(a, "x", -1), y = SwFn(a, "y", -1), z = SwFn(a, "z", -1);
            int isUnplaced = (x < 0 || y < 0 || z < 0 || SwContainsI(st, "unplaced") || !st[0] && x < 0);
            if (SwContainsI(st, "unplaced")) isUnplaced = 1;
            if (isUnplaced) {
                unplaced++;
                if (unplaced <= 10) SwCsvAppend(unRefs, sizeof(unRefs), id);
                if (SwContainsI(kind, "camera") || SwContainsI(kind, "video") || strstr(kind, "监控")) {
                    camUnplaced++;
                    if (camUnplaced <= 6) SwCsvAppend(camRefs, sizeof(camRefs), id);
                }
            }
            if (!eid[0]) {
                noEv++;
                if (noEv <= 10) SwCsvAppend(noEvRefs, sizeof(noEvRefs), id);
            } else {
                int found = 0;
                cJSON* e;
                cJSON_ArrayForEach(e, evs) if (!strcmp(SwF(e, "id"), eid)) { found = 1; break; }
                if (!found) {
                    badEv++;
                    if (badEv <= 6) SwCsvAppend(badRefs, sizeof(badRefs), id);
                }
            }
        }
        if (badEv > 0) {
            snprintf(detail, sizeof(detail), "%d 项现场标注引用了不存在的证据 ID，存在悬空引用，需清理或重新关联。", badEv);
            SwAddFinding(out, "现场标注意外引用了不存在的证据", detail, badRefs, "annotation,evidence", 0.9, "high", "scene");
        }
        if (unplaced > 0) {
            snprintf(detail, sizeof(detail), "%d/%d 项现场标注未落位（坐标缺失或状态为 unplaced），空间位置无法用于重建与轨迹分析。", unplaced, an);
            SwAddFinding(out, "现场标注大量未落位", detail, unRefs, "annotation", 0.88, "medium", "scene");
            SwAddGap(out, "现场标注未落位", detail, unRefs, "medium", "在三维场景中人工确认落位坐标并更新标注状态");
            SwAddAction(out, "复核未落位现场标注并在 3D 场景中完成落位确认", "空间位置是现场重建与轨迹推演的基础", 4, unRefs);
        }
        if (camUnplaced > 0) {
            snprintf(detail, sizeof(detail), "%d 个监控/视频点位标注未落位，无法与监控视野、嫌疑人行动轨迹进行空间碰撞。", camUnplaced);
            SwAddFinding(out, "监控点位未落位", detail, camRefs, "annotation,evidence", 0.84, "medium", "video");
            SwAddAction(out, "将监控点位落位到三维现场并标注朝向/视野范围", "用于验证监控时间窗与空间轨迹是否匹配", 4, camRefs);
        }
        if (noEv > 0) {
            snprintf(detail, sizeof(detail), "%d 项现场标注未关联任何证据记录（evidence_id 为空），主要是自动生成标注，需人工核实其对应证据。", noEv);
            SwAddGap(out, "部分现场标注未关联证据", detail, noEvRefs, "low", "人工核对并关联对应证据编号，或删除无效标注");
        }
        /* 同一证据多个已落位标注位置明显不一致 */
        {
            cJSON* a2;
            int conflicts = 0;
            char cref[800] = "";
            cJSON_ArrayForEach(a, anns) {
                const char* eid = SwF(a, "evidence_id");
                double ax = SwFn(a, "x", -1), ay = SwFn(a, "y", -1), az = SwFn(a, "z", -1);
                if (!eid[0] || ax < 0 || ay < 0 || az < 0) continue;
                cJSON_ArrayForEach(a2, anns) {
                    if (a2 == a) continue;
                    if (strcmp(SwF(a2, "evidence_id"), eid) != 0) continue;
                    double bx = SwFn(a2, "x", -1), by = SwFn(a2, "y", -1), bz = SwFn(a2, "z", -1);
                    if (bx < 0 || by < 0 || bz < 0) continue;
                    {
                        double d2 = (ax - bx) * (ax - bx) + (ay - by) * (ay - by) + (az - bz) * (az - bz);
                        if (d2 > 1.0) {
                            conflicts++;
                            if (strlen(cref) < 600) {
                                SwCsvAppend(cref, sizeof(cref), SwF(a, "id"));
                                SwCsvAppend(cref, sizeof(cref), SwF(a2, "id"));
                                SwCsvAppend(cref, sizeof(cref), eid);
                            }
                        }
                    }
                    break; /* 每个证据只报告一次 */
                }
            }
            if (conflicts > 0) {
                snprintf(detail, sizeof(detail), "同一证据存在多个已落位标注且空间位置差异明显（距离>1 单位），存在位置锚点矛盾，约 %d 组。", conflicts);
                SwAddFinding(out, "同一证据的空间标注位置互相矛盾", detail, cref, "annotation,evidence", 0.78, "medium", "contradiction");
            }
        }
    }

    {
        char sum[400];
        snprintf(sum, sizeof(sum), "现场模型 %d 个、空间标注 %d 项，其中未落位 %d 项、未关联证据 %d 项、尺寸缺失模型 %d 个。",
                 mn, an, unplaced, noEv, dimMiss);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家⑤：监控视频时空碰撞                                             */
/* ================================================================== */

static int SwHasTimeCue(const char* text) {
    static const char* cues[] = { "左右","案发","看到","进入","离开","出现","到达","经过","行至","当日","当晚","凌晨","上午","下午","晚上","时许","分许","约" };
    if (!text) return 0;
    for (int i = 0; i < (int)(sizeof(cues) / sizeof(cues[0])); i++) if (strstr(text, cues[i])) return 1;
    return 0;
}

static int SwIsVideoEv(cJSON* e) {
    const char* type = SwF(e, "type");
    const char* desc = SwF(e, "description");
    const char* code = SwF(e, "code");
    if (strstr(type, "监控") || strstr(type, "视频") || strstr(desc, "监控") || strstr(desc, "视频")) return 1;
    if (SwContainsI(type, "video") || SwContainsI(desc, "cctv") || SwContainsI(code, "CAM")) return 1;
    return 0;
}

typedef struct SwWinSrc {
    char kind[16];
    char id[80];
    char text[160];
    int start, end;
    char raw[24];
} SwWinSrc;

static void SwExpVideo(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    const char* occurred = SwF(cs, "occurred_at");
    const char* ctype = SwF(cs, "type");
    cJSON* evs = SwArrOf(snap, "evidence");
    cJSON* anns = SwArrOf(snap, "annotations");
    cJSON* utts = SwArrOf(snap, "utterances");
    cJSON* docs = SwArrOf(snap, "documents");
    cJSON* mins = SwArrOf(snap, "minutes");
    cJSON* surv = cJSON_GetObjectItemCaseSensitive(snap, "surveillance");
    SwWinSrc evW[24], stW[32];
    int en = 0, sn = 0;
    int videoN = 0, conflictPairs = 0, matchPairs = 0;
    char videoRefs[600] = "", conflictRefs[1024] = "", unplacedRefs[600] = "";
    char detail[900];
    SwThink(out, "读取监控证据与陈述", "提取监控时间窗、口供/文书时间窗，做时空碰撞");

    {
        cJSON* e;
        cJSON_ArrayForEach(e, evs) {
            if (!SwIsVideoEv(e)) continue;
            videoN++;
            if (strlen(videoRefs) < 500) SwCsvAppend(videoRefs, sizeof(videoRefs), SwF(e, "id"));
            {
                SwTimeWin w[3];
                int wn = SwScanTimeWins(SwF(e, "description"), w, 3);
                for (int i = 0; i < wn && en < 24; i++) {
                    SwCopy(evW[en].kind, sizeof(evW[en].kind), "evidence");
                    SwCopy(evW[en].id, sizeof(evW[en].id), SwF(e, "id"));
                    SwCopy(evW[en].text, sizeof(evW[en].text), SwF(e, "code"));
                    evW[en].start = w[i].start; evW[en].end = w[i].end;
                    SwCopy(evW[en].raw, sizeof(evW[en].raw), w[i].raw);
                    en++;
                }
            }
            /* 监控证据是否在现勘中落位 */
            {
                int placed = 0;
                cJSON* a;
                cJSON_ArrayForEach(a, anns) {
                    if (strcmp(SwF(a, "evidence_id"), SwF(e, "id")) != 0) continue;
                    if (SwFn(a, "x", -1) >= 0 && SwFn(a, "y", -1) >= 0 && SwFn(a, "z", -1) >= 0 && !SwContainsI(SwF(a, "status"), "unplaced")) { placed = 1; break; }
                }
                if (!placed && strlen(unplacedRefs) < 500) SwCsvAppend(unplacedRefs, sizeof(unplacedRefs), SwF(e, "id"));
            }
        }
    }

    /* 陈述/文书时间窗 */
    {
        cJSON* u;
        cJSON_ArrayForEach(u, utts) {
            SwTimeWin w[2];
            int wn = SwScanTimeWins(SwF(u, "text"), w, 2);
            for (int i = 0; i < wn && sn < 32; i++) {
                SwCopy(stW[sn].kind, sizeof(stW[sn].kind), "utterance");
                SwCopy(stW[sn].id, sizeof(stW[sn].id), SwF(u, "id"));
                SwCopy(stW[sn].text, sizeof(stW[sn].text), "笔录转写");
                stW[sn].start = w[i].start; stW[sn].end = w[i].end;
                SwCopy(stW[sn].raw, sizeof(stW[sn].raw), w[i].raw);
                sn++;
            }
        }
        cJSON* d;
        cJSON_ArrayForEach(d, docs) {
            const char* content = SwF(d, "content");
            SwTimeWin w[2];
            int wn;
            if (!SwHasTimeCue(content)) continue;
            wn = SwScanTimeWins(content, w, 2);
            for (int i = 0; i < wn && sn < 32; i++) {
                SwCopy(stW[sn].kind, sizeof(stW[sn].kind), "document");
                SwCopy(stW[sn].id, sizeof(stW[sn].id), SwF(d, "id"));
                SwCopy(stW[sn].text, sizeof(stW[sn].text), SwF(d, "title"));
                stW[sn].start = w[i].start; stW[sn].end = w[i].end;
                SwCopy(stW[sn].raw, sizeof(stW[sn].raw), w[i].raw);
                sn++;
            }
        }
        cJSON* m;
        cJSON_ArrayForEach(m, mins) {
            SwTimeWin w[2];
            int wn;
            if (!SwHasTimeCue(SwF(m, "actions")) && !SwHasTimeCue(SwF(m, "overview")) && !SwHasTimeCue(SwF(m, "decisions"))) continue;
            wn = SwScanTimeWins(SwF(m, "actions"), w, 2);
            for (int i = 0; i < wn && sn < 32; i++) {
                SwCopy(stW[sn].kind, sizeof(stW[sn].kind), "minutes");
                SwCopy(stW[sn].id, sizeof(stW[sn].id), SwF(m, "id"));
                SwCopy(stW[sn].text, sizeof(stW[sn].text), "会议纪要");
                stW[sn].start = w[i].start; stW[sn].end = w[i].end;
                SwCopy(stW[sn].raw, sizeof(stW[sn].raw), w[i].raw);
                sn++;
            }
        }
    }

    /* 时空碰撞 */
    for (int i = 0; i < en; i++) {
        for (int j = 0; j < sn; j++) {
            int overlap = !(evW[i].end < stW[j].start || stW[j].end < evW[i].start);
            if (overlap) {
                matchPairs++;
            } else {
                int dist = evW[i].start > stW[j].end ? evW[i].start - stW[j].end : stW[j].start - evW[i].end;
                if (dist >= 5) {
                    conflictPairs++;
                    if (strlen(conflictRefs) < 800) {
                        SwCsvAppend(conflictRefs, sizeof(conflictRefs), evW[i].id);
                        SwCsvAppend(conflictRefs, sizeof(conflictRefs), stW[j].id);
                    }
                    if (conflictPairs <= 3) {
                        snprintf(detail, sizeof(detail), "%s监控时间窗 %s 与%s(%s)记载时间 %s 不重叠（相差约 %d 分钟）。",
                                 evW[i].text, evW[i].raw,
                                 !strcmp(stW[j].kind, "utterance") ? "笔录转写" : (!strcmp(stW[j].kind, "document") ? "文书" : "会议纪要"),
                                 stW[j].id, stW[j].raw, dist);
                        {
                            char refs[300] = "";
                            SwCsvAppend(refs, sizeof(refs), evW[i].id);
                            SwCsvAppend(refs, sizeof(refs), stW[j].id);
                            SwAddFinding(out, conflictPairs == 1 ? "监控时间窗与口供/文书时间不匹配" : "监控时间窗与口供/文书时间不匹配（续）",
                                         detail, refs, "evidence,utterance,document", 0.86, "high", "contradiction");
                        }
                    }
                }
            }
        }
    }
    if (conflictPairs > 3) {
        char d2[300];
        snprintf(d2, sizeof(d2), "另有 %d 处监控时间窗与笔录/文书时间冲突未逐条展开，请查看引用证据与记录。", conflictPairs - 3);
        SwAddFinding(out, "监控时间窗与口供/文书存在多处时空冲突（汇总）", d2, conflictRefs, "evidence,utterance,document", 0.85, "high", "contradiction");
    }
    if (conflictPairs > 0) {
        char d3[300];
        snprintf(d3, sizeof(d3), "共发现 %d 处监控时间窗与陈述/文书时间不重叠，需调取原始视频与笔录逐帧核对。", conflictPairs);
        SwAddAction(out, "调取原始监控视频与笔录原件，逐项制作时空碰撞对照表", d3, 5, conflictRefs);
    }
    if (matchPairs > 0 && conflictPairs == 0) {
        char d4[300];
        snprintf(d4, sizeof(d4), "监控时间窗与陈述/文书时间存在 %d 处吻合，可作为时间线印证（仍需核对原始载体）。", matchPairs);
        SwAddFinding(out, "监控时间窗与陈述时间吻合", d4, videoRefs, "evidence,utterance,document", 0.65, "low", "video");
    }

    if (unplacedRefs[0]) {
        snprintf(detail, sizeof(detail), "监控视频证据存在未在现场标注中落位的情况，无法验证监控点位与案发空间、嫌疑人轨迹的关系。");
        SwAddGap(out, "监控点位未落位/未关联现场", detail, unplacedRefs, "medium", "将监控点位落位到三维现场并标注拍摄范围");
    }

    if (videoN == 0) {
        char d5[300];
        snprintf(d5, sizeof(d5), "案件暂无监控视频证据（案件类型 %s），建议调取案发地及周边、嫌疑人来去路线监控。", ctype[0] ? ctype : "未知");
        SwAddGap(out, "案件缺少监控视频证据", d5, cid, "medium", "调取并固定案发时段周边监控视频，记录来源与保管链");
        SwAddAction(out, "调取案发地及周边监控视频并固定来源", "监控是时空轨迹与身份比对的重要证据", 4, cid);
    }
    if (videoN > 0 && !occurred[0]) {
        SwAddGap(out, "发案时间缺失导致监控时间窗无法对齐", "案件未登记 occurred_at，监控时间窗无法直接与发案时间比对，建议补充发案时段。", cid, "medium", "补充登记发案时间");
    }

    /* 笔录转写为空 */
    if ((!utts || cJSON_GetArraySize(utts) == 0) && (!mins || cJSON_GetArraySize(mins) == 0)) {
        SwAddGap(out, "暂无询问/讯问笔录转写", "案件中未导入笔录转写文本（utterances 为空），无法进行口供时间与监控时间碰撞，也无法提取辩解线索。", cid, "low", "导入讯问/询问笔录转写并核对关键时间点");
    }

    /* 结构化监控分析数据（surveil_* 表：分析/事件/关联） */
    if (surv) {
        cJSON* tables = cJSON_GetObjectItemCaseSensitive(surv, "tables");
        cJSON* items = cJSON_GetObjectItemCaseSensitive(surv, "items");
        int tn = tables ? cJSON_GetArraySize(tables) : 0;
        int in = items ? cJSON_GetArraySize(items) : 0;
        int anaN = 0, evN2 = 0, highEv = 0, linkN = 0;
        char anaRefs[600] = "", evRefs[800] = "", linkRefs[500] = "";
        char anaDetail[400] = "", evDetail[500] = "", linkDetail[300] = "";
        int anaHigh = 0;
        cJSON* it;
        if (tn > 0 && in > 0) {
            char refs[800] = "";
            cJSON_ArrayForEach(it, items) {
                const char* tb = SwF(it, "_table");
                if (strlen(refs) > 650) break;
                SwCsvAppend(refs, sizeof(refs), SwF(it, "id"));
                if (!strcmp(tb, "surveil_analyses")) {
                    anaN++;
                    if (strlen(anaRefs) < 500) SwCsvAppend(anaRefs, sizeof(anaRefs), SwF(it, "id"));
                    if (SwContainsI(SwF(it, "risk_level"), "high") || SwContainsI(SwF(it, "risk_level"), "critical") ||
                        strstr(SwF(it, "risk_level"), "高")) anaHigh++;
                    if (anaN == 1) {
                        char sm[180]; SwClipUtf8(sm, sizeof(sm), SwF(it, "summary"), 150);
                        snprintf(anaDetail, sizeof(anaDetail), "监控分析「%s」引擎=%s 时长=%ss 风险=%s 摘要：%s",
                                 SwF(it, "video_name"), SwF(it, "engine"), SwF(it, "duration"),
                                 SwF(it, "risk_level"), sm);
                    }
                } else if (!strcmp(tb, "surveil_events")) {
                    evN2++;
                    if (SwContainsI(SwF(it, "risk_level"), "high") || SwContainsI(SwF(it, "risk_level"), "critical") ||
                        strstr(SwF(it, "risk_level"), "高")) highEv++;
                    if (strlen(evRefs) < 700) SwCsvAppend(evRefs, sizeof(evRefs), SwF(it, "id"));
                    if (evN2 <= 2) {
                        char desc[160]; SwClipUtf8(desc, sizeof(desc), SwF(it, "description"), 130);
                        snprintf(evDetail + strlen(evDetail), sizeof(evDetail) - strlen(evDetail),
                                 "%s事件[%s %s %s %s]", evDetail[0] ? "；" : "",
                                 SwF(it, "occurred_at")[0] ? SwF(it, "occurred_at") : SwF(it, "start_sec"),
                                 SwF(it, "location"), SwF(it, "risk_level"), desc);
                    }
                } else if (!strcmp(tb, "surveil_links")) {
                    linkN++;
                    if (strlen(linkRefs) < 420) SwCsvAppend(linkRefs, sizeof(linkRefs), SwF(it, "id"));
                    if (linkN == 1) {
                        snprintf(linkDetail, sizeof(linkDetail), "监控分析关联：%s %s→%s（%s，置信度 %s）",
                                 SwF(it, "entity_type"), SwF(it, "event_id"), SwF(it, "entity_name"),
                                 SwF(it, "relation"), SwF(it, "confidence"));
                    }
                }
            }
            if (anaN > 0) {
                snprintf(detail, sizeof(detail), "已接入 %d 项监控智能分析（高风险 %d 项）。%s", anaN, anaHigh, anaDetail);
                SwAddFinding(out, "已接入监控智能分析结果", detail, anaRefs, "surveillance,surveil_analyses", 0.85, "medium", "video");
            }
            if (evN2 > 0) {
                snprintf(detail, sizeof(detail), "监控结构化分析识别出 %d 个事件（高风险 %d 个）。%s", evN2, highEv, evDetail);
                SwAddFinding(out, "监控结构化分析识别事件", detail, evRefs, "surveillance,surveil_events", 0.85, "high", "video");
                if (highEv > 0) {
                    SwAddAction(out, "对监控高风险事件逐条人工复核关键帧并固定证据", "监控高风险事件需要与时间线、人员轨迹交叉验证", 4, evRefs);
                }
            }
            if (linkN > 0) {
                snprintf(detail, sizeof(detail), "监控分析已产生 %d 条案件实体关联。%s", linkN, linkDetail);
                SwAddFinding(out, "监控分析与案件实体关联", detail, linkRefs, "surveillance,surveil_links", 0.8, "medium", "video");
            }
            if (anaN == 0 && evN2 == 0 && tn > 0 && in > 0) {
                snprintf(detail, sizeof(detail), "已接入监控结构化分析表（%d 张表，共 %d 条记录），已纳入时空碰撞数据集合。", tn, in);
                SwAddFinding(out, "已接入监控结构化分析结果", detail, refs, "surveillance", 0.75, "low", "video");
            }
        }
    }

    {
        char sum[420];
        snprintf(sum, sizeof(sum), "监控证据 %d 项，提取监控时间窗 %d 个、陈述/文书时间窗 %d 个；时空冲突 %d 处、吻合 %d 处。",
                 videoN, en, sn, conflictPairs, matchPairs);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家⑥：矛盾与反证/假设生成（复用假设引擎）                          */
/* ================================================================== */

static void SwExpHypothesis(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    cJSON* evs = SwArrOf(snap, "evidence");
    cJSON* docs = SwArrOf(snap, "documents");
    cJSON* utts = SwArrOf(snap, "utterances");
    cJSON* events = SwArrOf(snap, "events");
    cJSON* kgf = SwArrOf(snap, "kg_facts");
    cJSON* input = cJSON_CreateObject();
    char* inStr = NULL;
    char* genOut = NULL, *evalOut = NULL, *chalOut = NULL, *err = NULL;
    char detail[500];
    SwThink(out, "组装假设引擎输入", "将案件元数据/证据/文书/笔录/事件/图谱事实送入假设空间引擎");

    cJSON_AddStringToObject(input, "case_id", cid);
    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "title", SwF(cs, "title"));
        cJSON_AddStringToObject(c, "summary", SwF(cs, "summary"));
        cJSON_AddStringToObject(c, "occurred_at", SwF(cs, "occurred_at"));
        cJSON_AddItemToObject(input, "case", c);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, evs) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SwF(it, "id"));
            cJSON_AddStringToObject(o, "code", SwF(it, "code"));
            cJSON_AddStringToObject(o, "type", SwF(it, "type"));
            cJSON_AddStringToObject(o, "status", SwF(it, "status"));
            cJSON_AddStringToObject(o, "description", SwF(it, "description"));
            cJSON_AddStringToObject(o, "collected_at", SwF(it, "collected_at"));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(input, "evidence", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, docs) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SwF(it, "id"));
            cJSON_AddStringToObject(o, "type", SwF(it, "type"));
            cJSON_AddStringToObject(o, "title", SwF(it, "title"));
            cJSON_AddStringToObject(o, "status", SwF(it, "status"));
            cJSON_AddStringToObject(o, "content", SwF(it, "content"));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(input, "documents", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, utts) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SwF(it, "id"));
            cJSON_AddStringToObject(o, "text", SwF(it, "text"));
            cJSON_AddStringToObject(o, "speaker", SwF(it, "speaker"));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(input, "utterances", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, events) {
            char id[40];
            cJSON* o = cJSON_CreateObject();
            snprintf(id, sizeof(id), "event:%s", SwF(it, "seq"));
            cJSON_AddStringToObject(o, "id", id);
            cJSON_AddStringToObject(o, "kind", SwF(it, "kind"));
            cJSON_AddStringToObject(o, "detail", SwF(it, "detail"));
            cJSON_AddStringToObject(o, "at", SwF(it, "at"));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(input, "events", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* it;
        cJSON_ArrayForEach(it, kgf) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SwF(it, "id"));
            cJSON_AddStringToObject(o, "subject", SwF(it, "subject"));
            cJSON_AddStringToObject(o, "predicate", SwF(it, "predicate"));
            cJSON_AddStringToObject(o, "object", SwF(it, "object"));
            cJSON_AddNumberToObject(o, "confidence", SwFn(it, "confidence", 0.5));
            cJSON_AddItemToArray(arr, o);
        }
        cJSON_AddItemToObject(input, "timeline_facts", arr);
    }
    inStr = cJSON_PrintUnformatted(input);
    cJSON_Delete(input);

    genOut = inStr ? HypothesisGenerate(inStr, &err) : NULL;
    if (genOut) {
        cJSON* g = cJSON_Parse(genOut);
        cJSON* hy = g ? cJSON_GetObjectItemCaseSensitive(g, "hypotheses") : NULL;
        if (hy && cJSON_IsArray(hy) && inStr) {
            cJSON* inObj = cJSON_Parse(inStr);
            if (inObj) {
                cJSON_DeleteItemFromObjectCaseSensitive(inObj, "hypotheses");
                cJSON_AddItemToObject(inObj, "hypotheses", cJSON_Duplicate(hy, 1));
                free(inStr);
                inStr = cJSON_PrintUnformatted(inObj);
                cJSON_Delete(inObj);
            }
        }
        if (g) cJSON_Delete(g);
    }
    if (err) { free(err); err = NULL; }
    if (inStr) {
        evalOut = HypothesisEvaluate(inStr, &err);
        if (err) { free(err); err = NULL; }
        chalOut = HypothesisChallengeList(inStr, &err);
        if (err) { free(err); err = NULL; }
    }
    free(genOut);

    if (evalOut) {
        cJSON* ej = cJSON_Parse(evalOut);
        cJSON* hy = ej ? cJSON_GetObjectItemCaseSensitive(ej, "hypotheses") : NULL;
        cJSON* h;
        int hn = 0;
        cJSON_ArrayForEach(h, hy) {
            char supCsv[800] = "", refCsv[800] = "", verCsv[900] = "";
            cJSON* si, *ri, *mc;
            double net = SwJNum(h, "net_score", 0);
            const char* text = SwJStr(h, "text");
            const char* type = SwJStr(h, "type");
            cJSON_ArrayForEach(si, cJSON_GetObjectItemCaseSensitive(h, "support_items")) {
                const char* sid = SwJStr(si, "source_id");
                if (sid[0] && strlen(supCsv) < 600) SwCsvAppend(supCsv, sizeof(supCsv), sid);
            }
            cJSON_ArrayForEach(ri, cJSON_GetObjectItemCaseSensitive(h, "refute_items")) {
                const char* sid = SwJStr(ri, "source_id");
                if (sid[0] && strlen(refCsv) < 600) SwCsvAppend(refCsv, sizeof(refCsv), sid);
            }
            cJSON_ArrayForEach(mc, cJSON_GetObjectItemCaseSensitive(h, "missing_checks")) {
                if (cJSON_IsObject(mc)) {
                    const char* sa = SwJStr(mc, "suggested_action");
                    if (!sa[0]) sa = SwJStr(mc, "check");
                    if (sa[0] && strlen(verCsv) < 800) SwCsvAppend(verCsv, sizeof(verCsv), sa);
                } else if (cJSON_IsString(mc) && mc->valuestring && strlen(verCsv) < 800) {
                    SwCsvAppend(verCsv, sizeof(verCsv), mc->valuestring);
                }
            }
            if (text[0]) SwAddHyp(out, text, type, supCsv, refCsv, verCsv, net);
            hn++;
        }
        if (hn > 0) {
            const char* primary = SwJStr(ej, "primary_hypothesis_id");
            snprintf(detail, sizeof(detail), "假设引擎共生成并评估 %d 个竞争假设，主假设编号 %s（净支持度最高）；本结果仅供侦查参考，须人工核实。", hn, primary[0] ? primary : "-");
            SwAddFinding(out, "竞争假设空间已生成", detail, cid, "hypothesis", 0.7, "low", "hypothesis");
        }
        if (ej) cJSON_Delete(ej);
    } else {
        SwThink(out, "假设引擎失败", "假设评估失败，使用本地通用竞争假设模板");
    }
    if (chalOut) {
        cJSON* cj = cJSON_Parse(chalOut);
        cJSON* hy = cj ? cJSON_GetObjectItemCaseSensitive(cj, "hypotheses") : NULL;
        cJSON* h;
        int added = 0;
        cJSON_ArrayForEach(h, hy) {
            const char* text = SwJStr(h, "text");
            const char* hid = SwJStr(h, "hypothesis_id");
            cJSON* unmet = cJSON_GetObjectItemCaseSensitive(h, "unmet_checks");
            cJSON* u;
            if (!text[0]) continue;
            cJSON_ArrayForEach(u, unmet) {
                const char* ck = cJSON_IsObject(u) ? SwJStr(u, "check") : (cJSON_IsString(u) ? u->valuestring : "");
                const char* sa = cJSON_IsObject(u) ? SwJStr(u, "suggested_action") : "";
                if (added < 6 && ck[0]) {
                    char tt[200], dd[400];
                    char ttext[120]; SwClipUtf8(ttext, sizeof(ttext), text, 90);
                    snprintf(tt, sizeof(tt), "假设「%s」缺少反证核查：%s", ttext, ck);
                    snprintf(dd, sizeof(dd), "针对假设（%s）尚未见「%s」相关核查材料。%s%s", hid[0] ? hid : "-", ck,
                             sa[0] ? "建议：" : "", sa[0] ? sa : "");
                    SwAddGap(out, tt, dd, cid, "medium", sa[0] ? sa : "补充对应反证核查材料，避免确认偏差");
                    added++;
                }
            }
        }
        if (cj) cJSON_Delete(cj);
    }
    free(evalOut); free(chalOut); free(inStr);

    /* 通用竞争假设兜底（若引擎产出不足） */
    {
        cJSON* hyps = cJSON_GetObjectItemCaseSensitive(out, "hypotheses");
        if (!hyps || cJSON_GetArraySize(hyps) < 2) {
            const char* ctype = SwF(cs, "type");
            if (SwContainsI(ctype, "FRAUD") || strstr(SwF(cs, "title"), "诈骗")) {
                SwAddHyp(out, "熟人/内部人员虚构事实骗取财物", "fraud", "", "", "核查资金流向|比对合同与凭证真实性|询问关键经手人", 0.2);
                SwAddHyp(out, "外部人员冒充身份实施诈骗", "fraud", "", "", "调取通讯记录与监控|进行身份辨认", 0.15);
            } else {
                SwAddHyp(out, "外部人员夜间侵入实施盗窃", "theft", "", "", "核查入口痕迹与周边监控|比对足迹/工具痕迹|排查销赃渠道", 0.2);
                SwAddHyp(out, "内部人员或熟悉环境者作案", "theft", "", "", "排查门禁/值班记录|核查内部人员资金异常|进行测谎/讯问", 0.2);
            }
            SwAddHyp(out, "报案人/证人陈述不实或夸大损失", "other", "", "", "核对报案时间与监控|核查财物原始票据与金额|分别询问报案人", 0.1);
        }
    }
    /* 案件类型相关的竞争假设（均标注待核实，列出验证方法，防止确认偏差） */
    {
        const char* ctype = SwF(cs, "type");
        const char* ctitle = SwF(cs, "title");
        if (SwContainsI(ctype, "FRAUD") || strstr(ctitle, "诈骗")) {
            SwAddHyp(out, "熟人/内部人员虚构事实骗取财物", "fraud", "", "", "核查资金流向|比对合同与凭证真实性|询问关键经手人", 0.25);
            SwAddHyp(out, "外部人员冒充身份实施诈骗", "fraud", "", "", "调取通讯记录与监控|进行身份辨认|核查涉案账户开户信息", 0.22);
            SwAddHyp(out, "报案人陈述不实或夸大损失", "other", "", "", "核对转账凭证与账目|分别询问报案人及相关人员", 0.12);
        } else if (SwContainsI(ctype, "THEFT") || strstr(ctitle, "盗窃")) {
            SwAddHyp(out, "内部人员或熟悉仓库环境者作案", "theft", "", "", "排查门禁/值班记录|核查内部人员资金异常|分别询问内部人员", 0.25);
            SwAddHyp(out, "外部人员夜间侵入实施盗窃", "theft", "", "", "核查出入口痕迹与周边监控|比对足迹/工具痕迹|排查销赃渠道", 0.22);
            SwAddHyp(out, "报案人/证人对失窃物品或时间陈述不实", "other", "", "", "核对财物原始票据与入账记录|比对报案时间与监控时间窗|分别询问报案人与证人", 0.12);
        }
    }
    SwAddQ(out, "是否存在尚未纳入评估的竞争假设（如内部人员、报案失实）？");

    {
        cJSON* hyps = cJSON_GetObjectItemCaseSensitive(out, "hypotheses");
        int hn = hyps ? cJSON_GetArraySize(hyps) : 0;
        char sum[300];
        snprintf(sum, sizeof(sum), "生成/评估竞争假设 %d 个，并输出各假设的支持/反驳证据与反证核查缺口。", hn);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家⑦：法律程序/期限/文书风险                                       */
/* ================================================================== */

static void SwExpLegal(cJSON* snap, cJSON* out) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    const char* cst = SwF(cs, "status");
    const char* created = SwF(cs, "created_at");
    cJSON* dls = SwArrOf(snap, "deadlines");
    cJSON* meas = SwArrOf(snap, "measures");
    cJSON* docs = SwArrOf(snap, "documents");
    long today = SwTodayDays();
    int overdue = 0, soon = 0, invalid = 0, noBasis = 0, beforeCase = 0;
    char odRefs[600] = "", soonRefs[600] = "", invRefs[500] = "", basisRefs[500] = "", beforeRefs[400] = "";
    char detail[900];
    SwThink(out, "读取期限与文书", "计算期限届满风险，核对强制措施与关键文书状态");

    {
        cJSON* d;
        cJSON_ArrayForEach(d, dls) {
            const char* id = SwF(d, "id");
            const char* st = SwF(d, "status");
            const char* due = SwF(d, "due_at");
            const char* node = SwF(d, "node_type");
            long dday;
            if (SwContainsI(st, "DONE") || SwContainsI(st, "COMPLET") || SwContainsI(st, "CLOSED") ||
                SwContainsI(st, "CANCEL") || SwContainsI(st, "FINISH") || strstr(st, "完成") || strstr(st, "已办")) continue;
            dday = SwDayOf(due);
            if (dday == LONG_MIN) {
                invalid++;
                if (strlen(invRefs) < 450) SwCsvAppend(invRefs, sizeof(invRefs), id);
                continue;
            }
            {
                long createdDay = SwDayOf(created);
                if (createdDay != LONG_MIN && dday < createdDay) {
                    beforeCase++;
                    if (strlen(beforeRefs) < 350) SwCsvAppend(beforeRefs, sizeof(beforeRefs), id);
                }
            }
            {
                long diff = dday - today;
                if (diff < 0) {
                    overdue++;
                    if (strlen(odRefs) < 550) {
                        SwCsvAppend(odRefs, sizeof(odRefs), id);
                    }
                    if (overdue <= 3) {
                        char r2[300] = "";
                        SwCsvAppend(r2, sizeof(r2), id);
                        snprintf(detail, sizeof(detail), "期限节点「%s」应于 %s 届满，已逾期 %ld 天（当前状态 %s）。",
                                 node[0] ? node : id, due, -diff, st[0] ? st : "未知");
                        SwAddFinding(out, overdue == 1 ? "法定期限已逾期" : "法定期限已逾期（续）", detail, r2, "deadline", 0.95, "critical", "legal");
                    }
                } else if (diff <= 7) {
                    soon++;
                    if (strlen(soonRefs) < 550) {
                        SwCsvAppend(soonRefs, sizeof(soonRefs), id);
                    }
                    if (soon <= 3) {
                        char r2[300] = "";
                        SwCsvAppend(r2, sizeof(r2), id);
                        snprintf(detail, sizeof(detail), "期限节点「%s」将于 %s 届满（剩余 %ld 天，状态 %s），请立即安排续期/办结手续。",
                                 node[0] ? node : id, due, diff, st[0] ? st : "未知");
                        SwAddFinding(out, soon == 1 ? "法定期限即将届满" : "法定期限即将届满（续）", detail, r2, "deadline", 0.9, "high", "legal");
                    }
                }
            }
            if (!SwF(d, "legal_basis")[0]) {
                noBasis++;
                if (strlen(basisRefs) < 450) SwCsvAppend(basisRefs, sizeof(basisRefs), id);
            }
        }
        if (beforeCase > 0) {
            char refs[600] = "";
            SwCsvAppend(refs, sizeof(refs), cid);
            SwCsvAppend(refs, sizeof(refs), beforeRefs);
            snprintf(detail, sizeof(detail), "%d 项期限节点的届满时间早于案件登记时间（%s），时间逻辑异常，需核对期限起算日/数据录入。", beforeCase, created[0] ? created : "未知");
            SwAddFinding(out, "期限届满时间早于案件登记时间", detail, refs, "deadline,case", 0.85, "medium", "contradiction");
        }
        if (overdue > 0) {
            SwAddAction(out, "立即处理已逾期的法定期限节点并履行审批/告知程序", "期限逾期可能导致程序违法或证据排除风险", 5, odRefs);
        }
        if (soon > 0) {
            SwAddAction(out, "对7日内届满的期限节点提前办理续期/结案手续", "避免超期羁押或超期办案", 5, soonRefs);
        }
        if (invalid > 0) {
            snprintf(detail, sizeof(detail), "%d 项未办结期限缺少有效届满时间（due_at 为空或格式非法）。", invalid);
            SwAddGap(out, "期限节点缺少有效时间", detail, invRefs, "medium", "补录或更正期限届满时间");
        }
        if (noBasis > 0) {
            snprintf(detail, sizeof(detail), "%d 项期限节点未填写法律依据（legal_basis），无法核对适用条款。", noBasis);
            SwAddGap(out, "期限节点缺少法律依据", detail, basisRefs, "low", "补充对应诉讼法/程序条款");
        }
    }

    /* 强制措施 */
    {
        int mn = meas ? cJSON_GetArraySize(meas) : 0;
        if (mn == 0 && (SwContainsI(cst, "FILED") || SwContainsI(cst, "INVESTIGATING") || SwContainsI(cst, "TRANSFERRED") ||
                        SwContainsI(cst, "SUPPLEMENT") || SwContainsI(cst, "CLOSED"))) {
            SwAddGap(out, "案件无强制措施记录", "案件已进入立案/侦查/移送阶段，但 measures 表无强制措施记录（如拘传/取保候审/拘留/逮捕），需确认是否未采取或漏录。",
                     cid, "low", "核对是否已采取强制措施并补录 measures 与对应期限");
        }
        {
            cJSON* m;
            char noDlRefs[500] = "", mBasisRefs[500] = "";
            int noDl = 0, mBasis = 0;
            cJSON_ArrayForEach(m, meas) {
                int hasDl = 0;
                cJSON* d;
                if (!SwF(m, "legal_basis")[0]) { mBasis++; if (strlen(mBasisRefs) < 450) SwCsvAppend(mBasisRefs, sizeof(mBasisRefs), SwF(m, "id")); }
                cJSON_ArrayForEach(d, dls) {
                    if (!strcmp(SwF(d, "measure_id"), SwF(m, "id")) || (SwF(d, "node_type")[0] && strstr(SwF(m, "type"), "拘") && strstr(SwF(d, "node_type"), "拘"))) { hasDl = 1; break; }
                }
                if (!hasDl) { noDl++; if (strlen(noDlRefs) < 450) SwCsvAppend(noDlRefs, sizeof(noDlRefs), SwF(m, "id")); }
            }
            if (noDl > 0) {
                snprintf(detail, sizeof(detail), "%d 项强制措施未建立对应期限节点（deadlines.measure_id 关联缺失），存在超期风险。", noDl);
                SwAddGap(out, "强制措施缺少对应期限节点", detail, noDlRefs, "medium", "为每项强制措施建立期限节点并设置预警");
                SwAddAction(out, "为强制措施补建期限节点并核对起止时间", "强制措施期限是程序合法性的红线", 4, noDlRefs);
            }
            if (mBasis > 0) {
                snprintf(detail, sizeof(detail), "%d 项强制措施未填写法律依据。", mBasis);
                SwAddGap(out, "强制措施缺少法律依据", detail, mBasisRefs, "low", "补充适用法律条款");
            }
        }
    }

    /* 文书程序风险 */
    {
        int hasLian = 0, hasQs = 0;
        cJSON* d;
        char draftKeyRefs[800] = "", placeholderRefs[500] = "", sealRefs[500] = "", emptyRefs[400] = "";
        int draftKey = 0, placeholder = 0, sealMiss = 0, emptyDoc = 0;
        cJSON_ArrayForEach(d, docs) {
            const char* type = SwF(d, "type");
            const char* title = SwF(d, "title");
            const char* st = SwF(d, "status");
            const char* content = SwF(d, "content");
            const char* id = SwF(d, "id");
            if (strstr(type, "立案决定书") || strstr(title, "立案决定书")) hasLian = 1;
            if (strstr(type, "起诉意见书") || strstr(title, "起诉意见书")) hasQs = 1;
            if ((strstr(type, "立案决定书") || strstr(title, "立案决定书") || strstr(type, "起诉意见书") || strstr(title, "起诉意见书")) &&
                SwContainsI(st, "DRAFT")) {
                draftKey++;
                if (strlen(draftKeyRefs) < 700) SwCsvAppend(draftKeyRefs, sizeof(draftKeyRefs), id);
            }
            if (strstr(content, "依据案件主数据自动生成") || strstr(content, "请人工核对后签章") || strstr(content, "自动生成纪要草稿")) {
                placeholder++;
                if (strlen(placeholderRefs) < 450) SwCsvAppend(placeholderRefs, sizeof(placeholderRefs), id);
            }
            if (SwContainsI(st, "SEALED") && !SwF(d, "seal_hash")[0]) {
                sealMiss++;
                if (strlen(sealRefs) < 450) SwCsvAppend(sealRefs, sizeof(sealRefs), id);
            }
            if (!content[0]) {
                emptyDoc++;
                if (strlen(emptyRefs) < 350) SwCsvAppend(emptyRefs, sizeof(emptyRefs), id);
            }
        }
        if (SwContainsI(cst, "FILED") || SwContainsI(cst, "INVESTIGATING") || SwContainsI(cst, "TRANSFERRED") ||
            SwContainsI(cst, "SUPPLEMENT") || SwContainsI(cst, "CLOSED") || SwContainsI(cst, "ARCHIVED")) {
            if (!hasLian) {
                SwAddGap(out, "缺少关键文书「立案决定书」", "案件已进入立案/侦查/移送阶段，但未查到立案决定书，程序卷宗不完整。", cid, "high", "补制/补录立案决定书并完成审批签章");
            }
        }
        if (SwContainsI(cst, "TRANSFERRED") || SwContainsI(cst, "CLOSED") || SwContainsI(cst, "ARCHIVED")) {
            if (!hasQs) {
                SwAddGap(out, "缺少关键文书「起诉意见书」", "案件已移送/结案，但未查到起诉意见书，移送审查起诉材料不完整。", cid, "high", "补制起诉意见书并履行签章送达");
            }
        }
        if (draftKey > 0) {
            char refs[900] = "";
            SwCsvAppend(refs, sizeof(refs), cid);
            SwCsvAppend(refs, sizeof(refs), draftKeyRefs);
            snprintf(detail, sizeof(detail), "案件状态为 %s，但 %d 份关键文书（立案决定书/起诉意见书）仍为草稿（DRAFT），未完成审批签章。", cst[0] ? cst : "未知", draftKey);
            SwAddFinding(out, "关键文书仍为草稿状态", detail, refs, "case,document", 0.9, "high", "legal");
            SwAddAction(out, "核对关键文书内容并完成审批/签章流程", "关键文书草稿状态与案件阶段不匹配", 4, refs);
        }
        if (placeholder > 0) {
            snprintf(detail, sizeof(detail), "%d 份文书内容包含“自动生成/请人工核对”等模板占位提示，尚未经承办人实质核对完善。", placeholder);
            SwAddFinding(out, "文书内容为模板占位文本", detail, placeholderRefs, "document", 0.85, "medium", "legal");
        }
        if (sealMiss > 0) {
            snprintf(detail, sizeof(detail), "%d 份已签章文书缺少签章哈希（seal_hash），签章完整性无法校验。", sealMiss);
            SwAddFinding(out, "已签章文书缺少签章哈希", detail, sealRefs, "document", 0.8, "medium", "legal");
        }
        if (emptyDoc > 0) {
            snprintf(detail, sizeof(detail), "%d 份文书内容为空，需补充正文或确认是否误建。", emptyDoc);
            SwAddGap(out, "存在空内容文书", detail, emptyRefs, "low", "补充文书正文或清理误建记录");
        }
    }

    {
        char sum[420];
        snprintf(sum, sizeof(sum), "期限 %d 项（逾期 %d / 7日内届满 %d / 无效 %d），强制措施 %d 项，文书 %d 份；程序风险已列出。",
                 dls ? cJSON_GetArraySize(dls) : 0, overdue, soon, invalid, meas ? cJSON_GetArraySize(meas) : 0,
                 docs ? cJSON_GetArraySize(docs) : 0);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 专家⑧：突破口与下一步侦查行动排序                                   */
/* ================================================================== */

static void SwExpBreakthrough(cJSON* snap, cJSON* out, const char* focus) {
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    cJSON* evs = SwArrOf(snap, "evidence");
    cJSON* cust = SwArrOf(snap, "custody");
    cJSON* docs = SwArrOf(snap, "documents");
    cJSON* persons = SwArrOf(snap, "persons");
    cJSON* anns = SwArrOf(snap, "annotations");
    int actionN = 0;
    SwThink(out, "聚合突破口信号", "快速扫描高杠杆线索并生成优先级行动建议");

    if (persons && cJSON_GetArraySize(persons) == 0) {
        SwAddAction(out, "核实并补录案件关联人员（嫌疑人/证人/被害人/报案人）", "人员库为空导致关系网、讯问与强制措施均无法落地", 5, cid);
        actionN++;
    }
    {
        cJSON* e;
        int noCust = 0, missHash = 0;
        char ncRefs[500] = "", mhRefs[400] = "";
        cJSON_ArrayForEach(e, evs) {
            const char* id = SwF(e, "id");
            int cn = 0;
            cJSON* c;
            cJSON_ArrayForEach(c, cust) if (!strcmp(SwF(c, "evidence_id"), id)) { cn = 1; break; }
            if (!cn) { noCust++; if (strlen(ncRefs) < 400) SwCsvAppend(ncRefs, sizeof(ncRefs), id); }
            if (!SwF(e, "hash")[0]) { missHash++; if (strlen(mhRefs) < 350) SwCsvAppend(mhRefs, sizeof(mhRefs), id); }
        }
        if (noCust > 0) {
            SwAddAction(out, "对缺少保管链的证据逐项补齐提取/封存/流转记录并校验哈希链",
                        "证据保管链缺失直接影响证据能力与同一性", 5, ncRefs);
            actionN++;
        }
        if (missHash > 0) {
            SwAddAction(out, "对缺少哈希的证据重新计算 SHA-256 并登记", "防止证据被质疑篡改或调包", 5, mhRefs);
            actionN++;
        }
    }
    {
        /* 监控/笔录时间窗碰撞提示 */
        SwWinSrc mon[8], st[8];
        int mn = 0, sn = 0;
        cJSON* e, *u, *m;
        cJSON_ArrayForEach(e, evs) {
            if (!SwIsVideoEv(e) || mn >= 8) continue;
            SwTimeWin w[2];
            int wn = SwScanTimeWins(SwF(e, "description"), w, 2);
            for (int i = 0; i < wn && mn < 8; i++) { SwCopy(mon[mn].id, 80, SwF(e, "id")); SwCopy(mon[mn].raw, 24, w[i].raw); mon[mn].start = w[i].start; mon[mn].end = w[i].end; mn++; }
        }
        cJSON_ArrayForEach(u, SwArrOf(snap, "utterances")) {
            if (sn >= 8) break;
            SwTimeWin w[2];
            int wn = SwScanTimeWins(SwF(u, "text"), w, 2);
            for (int i = 0; i < wn && sn < 8; i++) { SwCopy(st[sn].id, 80, SwF(u, "id")); SwCopy(st[sn].raw, 24, w[i].raw); st[sn].start = w[i].start; st[sn].end = w[i].end; sn++; }
        }
        cJSON_ArrayForEach(m, SwArrOf(snap, "minutes")) {
            SwTimeWin w[2];
            int wn;
            if (sn >= 8) break;
            if (!SwHasTimeCue(SwF(m, "actions")) && !SwHasTimeCue(SwF(m, "overview"))) continue;
            wn = SwScanTimeWins(SwF(m, "actions"), w, 2);
            for (int i = 0; i < wn && sn < 8; i++) { SwCopy(st[sn].id, 80, SwF(m, "id")); SwCopy(st[sn].raw, 24, w[i].raw); st[sn].start = w[i].start; st[sn].end = w[i].end; sn++; }
        }
        int conflict = 0;
        char refs[500] = "";
        for (int i = 0; i < mn; i++) for (int j = 0; j < sn; j++) {
            int overlap = !(mon[i].end < st[j].start || st[j].end < mon[i].start);
            if (!overlap) {
                int dist = mon[i].start > st[j].end ? mon[i].start - st[j].end : st[j].start - mon[i].end;
                if (dist >= 5) { conflict++; if (strlen(refs) < 400) { SwCsvAppend(refs, sizeof(refs), mon[i].id); SwCsvAppend(refs, sizeof(refs), st[j].id); } }
            }
        }
        if (conflict > 0) {
            SwAddAction(out, "将监控时间窗与笔录/纪要时间逐项制作时空碰撞对照表，复核矛盾时间点",
                        "监控与陈述时间冲突是核实不在场辩解的关键突破口", 5, refs);
            actionN++;
        }
    }
    {
        /* 金额矛盾快速检测 */
        double docAmt[8]; int dn = 0;
        cJSON* d;
        cJSON_ArrayForEach(d, docs) {
            double v[4]; int vn = SwExtractYuanAmounts(SwF(d, "content"), v, 4);
            for (int i = 0; i < vn && dn < 8; i++) docAmt[dn++] = v[i];
            if (dn >= 8) break;
        }
        double propTotal = 0;
        cJSON* p;
        cJSON_ArrayForEach(p, SwArrOf(snap, "properties")) propTotal += SwParseMoney(SwF(p, "value"));
        if (dn > 0 && propTotal > 0) {
            int mis = 0;
            for (int i = 0; i < dn; i++) if (fabs(docAmt[i] - propTotal) > (propTotal > 100 ? propTotal * 0.01 : 1.0)) mis = 1;
            if (mis) { SwAddAction(out, "核对涉案财物估价与文书记载金额，查清差额来源", "金额矛盾影响定罪数额与追赃挽损", 4, cid); actionN++; }
        }
    }
    if (anns && cJSON_GetArraySize(anns) > 0) {
        int unplaced = 0; char refs[400] = "";
        cJSON* a;
        cJSON_ArrayForEach(a, anns) {
            if (SwFn(a, "x", -1) < 0 && unplaced < 6) { unplaced++; SwCsvAppend(refs, sizeof(refs), SwF(a, "id")); }
        }
        if (unplaced > 0) {
            SwAddAction(out, "复核未落位现场标注并在三维现场中完成落位确认", "空间位置核实有助于重建行动轨迹与物证关联", 3, refs);
            actionN++;
        }
    }
    if (focus && focus[0]) {
        char act[400];
        SwClipUtf8(act, sizeof(act), focus, 180);
        SwAddAction(out, "围绕聚焦问题开展专项核查：", "用户指定聚焦问题", 4, cid);
        {
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "next_actions");
            cJSON* last = arr ? cJSON_GetArrayItem(arr, cJSON_GetArraySize(arr) - 1) : NULL;
            if (last) {
                char full[500];
                snprintf(full, sizeof(full), "围绕聚焦问题「%s」补充核查并固定证据", act);
                cJSON_ReplaceItemInObjectCaseSensitive(last, "action", cJSON_CreateString(full));
            }
        }
        SwAddQ(out, focus);
        actionN++;
    }
    if (actionN == 0) {
        SwAddAction(out, "复核现有证据与文书材料，补充询问关键人员并固定相关证据", "当前材料未见突出缺口，建议常规补强", 2, cid);
        actionN++;
    }
    {
        char sum[240];
        snprintf(sum, sizeof(sum), "基于全景快照生成 %d 条按优先级排序的侦查行动建议。", actionN);
        cJSON_AddStringToObject(out, "summary", sum);
        SwThink(out, "规则完成", sum);
    }
}

/* ================================================================== */
/* 运行作业与取消登记                                                  */
/* ================================================================== */

typedef struct SwRunJob SwRunJob;

typedef struct SwExpertJob {
    SwRunJob* run;
    int index;
    const SwExpertDef* def;
    char row_id[96];
    cJSON* output;
    char status[24];
    char error[400];
    char model[80];
    int ai_used;
    int elapsed_ms;
    char input_summary[2048];
} SwExpertJob;

struct SwRunJob {
    char run_id[96];
    char case_id[160];
    char mode[24];
    char focus[600];
    char trigger[32];
    char user[64];
    char quality[24];
    char model[80];
    char snapshot_fp[65];
    char* snapshot_str;
    cJSON* snapshot;
    cJSON* refs;
    cJSON* alias;
    int ai_allowed;      /* 模型可用且模式允许调用 */
    int deep;
    int ai_configured;
    SwExpertJob experts[SW_EXPERT_N + 1];
    volatile LONG done_count;
    int total_experts;
    int cancelled;
    char error[500];
    ULONGLONG t0;
    cJSON* extra_expert; /* 深度模式协调器 AI 输出（可选） */
};

#define SW_CANCEL_SLOTS 64
typedef struct SwCancelSlot { char run_id[96]; volatile LONG cancel; } SwCancelSlot;
static SwCancelSlot g_sw_cancel[SW_CANCEL_SLOTS];
static CRITICAL_SECTION g_sw_cs;
static INIT_ONCE g_sw_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK SwInitCsOnce(PINIT_ONCE once, PVOID param, PVOID* ctx) {
    (void)once; (void)param; (void)ctx;
    InitializeCriticalSection(&g_sw_cs);
    return TRUE;
}
static void SwCsInit(void) { InitOnceExecuteOnce(&g_sw_once, SwInitCsOnce, NULL, NULL); }

static SwCancelSlot* SwCancelRegister(const char* run_id) {
    SwCancelSlot* slot = NULL;
    SwCsInit();
    EnterCriticalSection(&g_sw_cs);
    for (int i = 0; i < SW_CANCEL_SLOTS; i++) {
        if (!g_sw_cancel[i].run_id[0]) { SwCopy(g_sw_cancel[i].run_id, sizeof(g_sw_cancel[i].run_id), run_id); g_sw_cancel[i].cancel = 0; slot = &g_sw_cancel[i]; break; }
    }
    LeaveCriticalSection(&g_sw_cs);
    return slot;
}
static void SwCancelSet(const char* run_id, int v) {
    SwCsInit();
    EnterCriticalSection(&g_sw_cs);
    for (int i = 0; i < SW_CANCEL_SLOTS; i++) {
        if (g_sw_cancel[i].run_id[0] && !strcmp(g_sw_cancel[i].run_id, run_id)) { g_sw_cancel[i].cancel = v ? 1 : 0; break; }
    }
    LeaveCriticalSection(&g_sw_cs);
}
static int SwCancelGet(const char* run_id) {
    int v = 0;
    SwCsInit();
    EnterCriticalSection(&g_sw_cs);
    for (int i = 0; i < SW_CANCEL_SLOTS; i++) {
        if (g_sw_cancel[i].run_id[0] && !strcmp(g_sw_cancel[i].run_id, run_id)) { v = g_sw_cancel[i].cancel ? 1 : 0; break; }
    }
    LeaveCriticalSection(&g_sw_cs);
    return v;
}
static void SwCancelFree(const char* run_id) {
    SwCsInit();
    EnterCriticalSection(&g_sw_cs);
    for (int i = 0; i < SW_CANCEL_SLOTS; i++) {
        if (g_sw_cancel[i].run_id[0] && !strcmp(g_sw_cancel[i].run_id, run_id)) { g_sw_cancel[i].run_id[0] = 0; g_sw_cancel[i].cancel = 0; break; }
    }
    LeaveCriticalSection(&g_sw_cs);
}

/* ================================================================== */
/* AI 专家调用（真实 DeepSeek，严格 JSON + 引用回验）                 */
/* ================================================================== */

static void SwSetStr(cJSON* o, const char* k, const char* v) {
    cJSON* ex = cJSON_GetObjectItemCaseSensitive(o, k);
    if (ex) cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddStringToObject(o, k, v ? v : "");
}

static void SwSetNum(cJSON* o, const char* k, double v) {
    cJSON* ex = cJSON_GetObjectItemCaseSensitive(o, k);
    if (ex) cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddNumberToObject(o, k, v);
}

static void SwSetBool(cJSON* o, const char* k, int v) {
    cJSON* ex = cJSON_GetObjectItemCaseSensitive(o, k);
    if (ex) cJSON_DeleteItemFromObjectCaseSensitive(o, k);
    cJSON_AddBoolToObject(o, k, v ? 1 : 0);
}

/* 递归裁剪 JSON 字符串与数组长度，控制提示词体积（保持 JSON 合法） */
static void SwTrimJson(cJSON* item, int maxStr, int maxArr, int depth) {
    if (!item) return;
    if (cJSON_IsString(item)) {
        if (item->valuestring && (int)strlen(item->valuestring) > maxStr) {
            char* nb = (char*)malloc((size_t)maxStr + 8);
            if (nb) {
                SwClipUtf8(nb, maxStr + 8, item->valuestring, maxStr);
                cJSON_free(item->valuestring);
                item->valuestring = (char*)cJSON_malloc(strlen(nb) + 1);
                if (item->valuestring) strcpy(item->valuestring, nb);
                free(nb);
            }
        }
    } else if (cJSON_IsArray(item)) {
        int n;
        if (depth > 0 && maxArr > 0) {
            n = cJSON_GetArraySize(item);
            while (n > maxArr) { cJSON_DeleteItemFromArray(item, n - 1); n--; }
        }
        if (depth < 5) {
            cJSON* it;
            cJSON_ArrayForEach(it, item) SwTrimJson(it, maxStr, maxArr, depth + 1);
        }
    } else if (cJSON_IsObject(item)) {
        if (depth < 5) {
            cJSON* it;
            cJSON_ArrayForEach(it, item) SwTrimJson(it, maxStr, maxArr, depth + 1);
        }
    }
}

static int SwKeyMaxArr(const char* k) {
    if (!strcmp(k, "events")) return 40;
    if (!strcmp(k, "annotations")) return 24;
    if (!strcmp(k, "evidence")) return 24;
    if (!strcmp(k, "custody")) return 24;
    if (!strcmp(k, "documents")) return 10;
    if (!strcmp(k, "utterances")) return 16;
    if (!strcmp(k, "minutes")) return 8;
    if (!strcmp(k, "ingest")) return 12;
    if (!strcmp(k, "kg_nodes")) return 12;
    if (!strcmp(k, "kg_edges")) return 16;
    if (!strcmp(k, "kg_facts")) return 16;
    if (!strcmp(k, "agent_tasks")) return 10;
    if (!strcmp(k, "suggestions")) return 10;
    if (!strcmp(k, "todos")) return 12;
    if (!strcmp(k, "audit")) return 6;
    if (!strcmp(k, "finance")) return 16;
    if (!strcmp(k, "surveillance")) return 16;
    if (!strcmp(k, "portraits")) return 12;
    return 16;
}
static int SwKeyMaxStr(const char* k) {
    if (!strcmp(k, "documents")) return 320;
    if (!strcmp(k, "evidence")) return 200;
    if (!strcmp(k, "annotations")) return 160;
    if (!strcmp(k, "events")) return 140;
    if (!strcmp(k, "case")) return 320;
    if (!strcmp(k, "portraits")) return 260;
    return 110;
}

static cJSON* SwBuildPromptData(cJSON* snap, const char* expertKey) {
    static const char* kTimeline[] = { "case","counts","fp","events","evidence","documents","deadlines","measures","utterances","annotations",NULL };
    static const char* kEvidence[] = { "case","counts","fp","evidence","custody","evidence_analysis","annotations","portraits","ingest","documents",NULL };
    static const char* kPeople[] = { "case","counts","fp","persons","documents","properties","finance","kg_edges","kg_nodes","kg_facts","suggestions","todos","hypotheses","portraits",NULL };
    static const char* kScene[] = { "case","counts","fp","models","annotations","portraits","evidence","ingest",NULL };
    static const char* kVideo[] = { "case","counts","fp","evidence","annotations","utterances","documents","minutes","surveillance","ingest",NULL };
    static const char* kHyp[] = { "case","counts","fp","evidence","documents","utterances","events","kg_facts","suggestions",NULL };
    static const char* kLegal[] = { "case","counts","fp","deadlines","measures","documents","evidence","events","audit",NULL };
    static const char* kBreak[] = { "case","counts","fp","evidence","custody","documents","persons","properties","finance","annotations","portraits","deadlines","measures","surveillance","events","ingest",NULL };
    const char* const* keys = kBreak;
    cJSON* d = cJSON_CreateObject();
    if (!d) return NULL;
    if (!strcmp(expertKey, "timeline")) keys = kTimeline;
    else if (!strcmp(expertKey, "evidence")) keys = kEvidence;
    else if (!strcmp(expertKey, "people")) keys = kPeople;
    else if (!strcmp(expertKey, "scene")) keys = kScene;
    else if (!strcmp(expertKey, "video")) keys = kVideo;
    else if (!strcmp(expertKey, "hypothesis")) keys = kHyp;
    else if (!strcmp(expertKey, "legal")) keys = kLegal;
    else if (!strcmp(expertKey, "breakthrough")) keys = kBreak;
    else if (!strcmp(expertKey, "coordinator")) {
        static const char* kAll[] = { "case","counts","fp","evidence","custody","documents","persons","properties","finance","annotations","portraits","deadlines","measures","events","ingest",NULL };
        keys = kAll;
    }
    for (int i = 0; keys[i]; i++) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(snap, keys[i]);
        if (v) {
            cJSON* cp = cJSON_Duplicate(v, 1);
            if (cp) {
                SwTrimJson(cp, SwKeyMaxStr(keys[i]), SwKeyMaxArr(keys[i]), 0);
                cJSON_AddItemToObject(d, keys[i], cp);
            }
        }
    }
    return d;
}

static int SwAiObjLooksValid(cJSON* o) {
    if (!o || !cJSON_IsObject(o)) return 0;
    return cJSON_HasObjectItem(o, "summary") || cJSON_HasObjectItem(o, "findings") ||
           cJSON_HasObjectItem(o, "gaps") || cJSON_HasObjectItem(o, "next_actions") ||
           cJSON_HasObjectItem(o, "hypotheses") || cJSON_HasObjectItem(o, "questions");
}

/* 从可能包含推理文字/代码块的模型输出中提取第一个合法 JSON 对象（按括号配平扫描） */
static cJSON* SwParseAiJsonObj(const char* raw) {
    const char* p;
    if (!raw) return NULL;
    for (p = raw; *p; p++) {
        if (*p != '{') continue;
        {
            int depth = 0, inStr = 0, esc = 0;
            const char* q;
            for (q = p; *q; q++) {
                char c = *q;
                if (inStr) {
                    if (esc) { esc = 0; continue; }
                    if (c == '\\') { esc = 1; continue; }
                    if (c == '"') inStr = 0;
                    continue;
                }
                if (c == '"') { inStr = 1; continue; }
                if (c == '{') depth++;
                else if (c == '}') {
                    depth--;
                    if (depth == 0) {
                        char* buf = (char*)malloc((size_t)(q - p) + 2);
                        cJSON* o = NULL;
                        if (!buf) return NULL;
                        memcpy(buf, p, (size_t)(q - p) + 1);
                        buf[q - p + 1] = 0;
                        o = cJSON_Parse(buf);
                        free(buf);
                        if (SwAiObjLooksValid(o)) return o;
                        if (o) cJSON_Delete(o);
                        break; /* 该 { 起始的对象无效，尝试下一个 { */
                    }
                }
            }
        }
    }
    /* 兜底：首 { 到末 } */
    {
        const char* a = strchr(raw, '{');
        const char* b = strrchr(raw, '}');
        if (a && b && b > a) {
            char* buf = (char*)malloc((size_t)(b - a) + 2);
            cJSON* o = NULL;
            if (!buf) return NULL;
            memcpy(buf, a, (size_t)(b - a) + 1);
            buf[b - a + 1] = 0;
            o = cJSON_Parse(buf);
            free(buf);
            if (SwAiObjLooksValid(o)) return o;
            if (o) cJSON_Delete(o);
        }
    }
    return NULL;
}

static void SwCopyStrArray(cJSON* src, cJSON* dst, int maxItems, int maxStr) {
    cJSON* it;
    if (!src || !dst) return;
    if (cJSON_IsString(src)) {
        if (src->valuestring && src->valuestring[0]) cJSON_AddItemToArray(dst, cJSON_CreateString(src->valuestring));
        return;
    }
    if (!cJSON_IsArray(src)) return;
    cJSON_ArrayForEach(it, src) {
        if (cJSON_GetArraySize(dst) >= maxItems) break;
        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            char tmp[400];
            SwClipUtf8(tmp, sizeof(tmp), it->valuestring, maxStr > 0 ? maxStr : 160);
            cJSON_AddItemToArray(dst, cJSON_CreateString(tmp));
        }
    }
}

static void SwMergeAiIntoOut(const SwExpertDef* def, cJSON* out, cJSON* parsed, const char* raw) {
    cJSON* it;
    if (!parsed || !cJSON_IsObject(parsed)) return;
    {
        const char* s = SwJStr(parsed, "summary");
        if (s[0]) { char tmp[1200]; SwClipUtf8(tmp, sizeof(tmp), s, 1100); SwSetStr(out, "ai_summary", tmp); }
    }
    it = cJSON_GetObjectItemCaseSensitive(parsed, "findings");
    if (it && cJSON_IsArray(it)) {
        cJSON* f;
        cJSON_ArrayForEach(f, it) {
            const char* title = SwJStr(f, "title");
            const char* detail = SwJStr(f, "detail");
            cJSON* nf, *refs, *sts;
            if (!title[0]) continue;
            nf = cJSON_CreateObject();
            if (!nf) continue;
            cJSON_AddStringToObject(nf, "title", title);
            cJSON_AddStringToObject(nf, "detail", detail);
            refs = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(f, "evidence_refs"), refs, 12, 120);
            if (cJSON_GetArraySize(refs) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(f, "refs"), refs, 12, 120);
            if (cJSON_GetArraySize(refs) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(f, "related_ids"), refs, 12, 120);
            cJSON_AddItemToObject(nf, "evidence_refs", refs);
            sts = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(f, "source_types"), sts, 6, 32);
            if (cJSON_GetArraySize(sts) == 0) cJSON_AddItemToArray(sts, cJSON_CreateString("ai"));
            cJSON_AddItemToObject(nf, "source_types", sts);
            {
                double conf = SwJNum(f, "confidence", 0.6);
                if (conf <= 0 || conf > 1) conf = (conf > 1 && conf <= 100) ? conf / 100.0 : (conf <= 0 ? 0.55 : 1.0);
                cJSON_AddNumberToObject(nf, "confidence", conf);
            }
            {
                const char* sev = SwJStr(f, "severity");
                cJSON_AddStringToObject(nf, "severity", SwSevNorm(sev[0] ? sev : "medium"));
            }
            {
                const char* cat = SwJStr(f, "category");
                cJSON_AddStringToObject(nf, "category", cat[0] ? cat : def->category);
            }
            cJSON_AddStringToObject(nf, "source", "ai");
            /* 追加到 out.findings */
            cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "findings");
            if (arr) cJSON_AddItemToArray(arr, nf); else cJSON_Delete(nf);
        }
    }
    it = cJSON_GetObjectItemCaseSensitive(parsed, "gaps");
    if (it && cJSON_IsArray(it)) {
        cJSON* g;
        cJSON_ArrayForEach(g, it) {
            const char* title = SwJStr(g, "title");
            const char* detail = SwJStr(g, "detail");
            const char* sug = SwJStr(g, "suggestion");
            const char* sev = SwJStr(g, "severity");
            cJSON* ng, *refs;
            if (!title[0]) continue;
            ng = cJSON_CreateObject();
            if (!ng) continue;
            cJSON_AddStringToObject(ng, "title", title);
            cJSON_AddStringToObject(ng, "detail", detail);
            refs = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(g, "refs"), refs, 12, 120);
            if (cJSON_GetArraySize(refs) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(g, "evidence_refs"), refs, 12, 120);
            cJSON_AddItemToObject(ng, "refs", refs);
            cJSON_AddStringToObject(ng, "severity", SwSevNorm(sev[0] ? sev : "medium"));
            cJSON_AddStringToObject(ng, "suggestion", sug);
            cJSON_AddStringToObject(ng, "source", "ai");
            {
                cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "gaps");
                if (arr) cJSON_AddItemToArray(arr, ng); else cJSON_Delete(ng);
            }
        }
    }
    it = cJSON_GetObjectItemCaseSensitive(parsed, "hypotheses");
    if (it && cJSON_IsArray(it)) {
        cJSON* h;
        cJSON_ArrayForEach(h, it) {
            const char* text = SwJStr(h, "text");
            cJSON* nh, *sup, *ref, *ver;
            if (!text[0]) continue;
            nh = cJSON_CreateObject();
            if (!nh) continue;
            cJSON_AddStringToObject(nh, "text", text);
            {
                const char* kind = SwJStr(h, "kind");
                if (!kind[0]) kind = SwJStr(h, "type");
                cJSON_AddStringToObject(nh, "kind", kind[0] ? kind : "other");
            }
            sup = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "support_refs"), sup, 12, 120);
            if (cJSON_GetArraySize(sup) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "supports"), sup, 12, 120);
            ref = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "refute_refs"), ref, 12, 120);
            if (cJSON_GetArraySize(ref) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "refutes"), ref, 12, 120);
            ver = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "verify"), ver, 5, 140);
            if (cJSON_GetArraySize(ver) == 0) SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(h, "verify_methods"), ver, 5, 140);
            cJSON_AddItemToObject(nh, "support_refs", sup);
            cJSON_AddItemToObject(nh, "refute_refs", ref);
            cJSON_AddItemToObject(nh, "verify", ver);
            {
                double sc = SwJNum(h, "score", 0);
                if (sc <= 0) sc = 0.2 + 0.06 * cJSON_GetArraySize(sup) - 0.08 * cJSON_GetArraySize(ref);
                if (sc < 0) sc = 0;
                if (sc > 1) sc = 1;
                cJSON_AddNumberToObject(nh, "score", sc);
            }
            cJSON_AddStringToObject(nh, "source", "ai");
            {
                cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "hypotheses");
                if (arr) cJSON_AddItemToArray(arr, nh); else cJSON_Delete(nh);
            }
        }
    }
    it = cJSON_GetObjectItemCaseSensitive(parsed, "next_actions");
    if (it && cJSON_IsArray(it)) {
        cJSON* a;
        cJSON_ArrayForEach(a, it) {
            const char* action = SwJStr(a, "action");
            cJSON* na, *rel;
            if (!action[0]) continue;
            na = cJSON_CreateObject();
            if (!na) continue;
            cJSON_AddStringToObject(na, "action", action);
            cJSON_AddStringToObject(na, "reason", SwJStr(a, "reason"));
            {
                int pr = SwJInt(a, "priority", 3);
                if (pr < 1) pr = 1;
                if (pr > 5) pr = 5;
                cJSON_AddNumberToObject(na, "priority", pr);
            }
            rel = cJSON_CreateArray();
            SwCopyStrArray(cJSON_GetObjectItemCaseSensitive(a, "related_ids"), rel, 12, 120);
            cJSON_AddItemToObject(na, "related_ids", rel);
            cJSON_AddStringToObject(na, "source", "ai");
            {
                cJSON* arr = cJSON_GetObjectItemCaseSensitive(out, "next_actions");
                if (arr) cJSON_AddItemToArray(arr, na); else cJSON_Delete(na);
            }
        }
    }
    it = cJSON_GetObjectItemCaseSensitive(parsed, "questions");
    if (it && cJSON_IsArray(it)) {
        cJSON* q;
        cJSON_ArrayForEach(q, it) {
            if (cJSON_IsString(q) && q->valuestring && q->valuestring[0]) SwAddQ(out, q->valuestring);
        }
    }
    if (raw) {
        char clip[4096];
        SwClipUtf8(clip, sizeof(clip), raw, 3600);
        SwSetStr(out, "ai_raw", clip);
    }
}

static int SwCallExpertAi(SwRunJob* run, SwExpertJob* ej, cJSON* out) {
    cJSON* pdata;
    char* dataJson = NULL;
    char* sys = NULL;
    char* user = NULL;
    char* outBuf = NULL;
    char err[512] = "";
    char digest[1400];
    char model[80] = "";
    int ok = 0;
    ULONGLONG t0;
    char temp[800];
    if (SwCancelGet(run->run_id) || run->cancelled) return 0;
    pdata = SwBuildPromptData(run->snapshot, ej->def->key);
    if (!pdata) return 0;
    dataJson = cJSON_PrintUnformatted(pdata);
    if (dataJson && strlen(dataJson) > 9000) {
        SwTrimJson(pdata, 70, 6, 0);
        free(dataJson);
        dataJson = cJSON_PrintUnformatted(pdata);
        if (dataJson && strlen(dataJson) > 11000) {
            SwTrimJson(pdata, 40, 4, 0);
            free(dataJson);
            dataJson = cJSON_PrintUnformatted(pdata);
        }
    }
    cJSON_Delete(pdata);
    if (!dataJson) return 0;
    SwUtf8Sanitize(dataJson);
    digest[0] = 0; /* 先初始化为空串，后续拼装完成后再清洗 */
    AiModelForRole("summary", model, (int)sizeof(model));
    sys = (char*)malloc(8192);
    outBuf = (char*)malloc(65536);
    if (!sys || !outBuf) { free(sys); free(outBuf); free(dataJson); return 0; }
    snprintf(sys, 8192,
        "你是犀照刑侦研判系统的『%s』专家。%s。"
        "必须严格遵守：1) 只能依据下方案件快照中的真实记录进行分析，严禁编造事实、证据、编号或时间；"
        "2) 所有发现/缺口/行动必须引用快照中真实存在的记录ID或编号（如证据ID、文书ID、event:序号、人员ID等）并放入对应 refs 字段，"
        "无法引用真实ID的内容必须明确写“推断/待核实”并降低 confidence；最多引用你看到的ID，不得编造新ID；"
        "3) 返回值必须是单个 JSON 对象，不要 markdown 代码块、不要解释性前后缀。"
        "JSON 结构：{\"summary\":\"一句话结论\",\"findings\":[{\"title\":\"...\",\"detail\":\"...\",\"evidence_refs\":[\"真实ID\"],\"source_types\":[\"evidence\"],\"confidence\":0.0,\"severity\":\"critical|high|medium|low\",\"category\":\"timeline|evidence|people|finance|scene|video|contradiction|legal|other\"}],"
        "\"hypotheses\":[{\"text\":\"...\",\"kind\":\"theft|fraud|other\",\"support_refs\":[\"真实ID\"],\"refute_refs\":[\"真实ID\"],\"verify\":[\"验证方法\"]}],"
        "\"gaps\":[{\"title\":\"...\",\"detail\":\"...\",\"refs\":[\"真实ID\"],\"severity\":\"high\",\"suggestion\":\"建议\"}],"
        "\"next_actions\":[{\"action\":\"...\",\"reason\":\"...\",\"priority\":3,\"related_ids\":[\"真实ID\"]}],"
        "\"questions\":[\"待核实问题\"]}。"
        "数量上限：findings≤2，gaps≤2，next_actions≤2，hypotheses≤1，questions≤2；每条 detail≤90个汉字；总输出≤700个汉字。",
        ej->def->name, ej->def->role_desc);
    /* 本地规则初检摘要（供 AI 补充/复核，不替代本地证据） */
    {
        cJSON* fl = cJSON_GetObjectItemCaseSensitive(out, "findings");
        cJSON* it;
        int cnt = 0;
        strncat(digest, "本地规则初检发现：", sizeof(digest) - strlen(digest) - 1);
        cJSON_ArrayForEach(it, fl) {
            if (cnt >= 6) break;
            char line[260], rlist[160];
            cJSON* ra = cJSON_GetObjectItemCaseSensitive(it, "evidence_refs");
            cJSON* ri;
            rlist[0] = 0;
            cJSON_ArrayForEach(ri, ra) {
                if (cJSON_IsString(ri) && ri->valuestring) {
                    if (strlen(rlist) + strlen(ri->valuestring) + 3 < sizeof(rlist)) {
                        if (rlist[0]) strncat(rlist, ",", sizeof(rlist) - strlen(rlist) - 1);
                        strncat(rlist, ri->valuestring, sizeof(rlist) - strlen(rlist) - 1);
                    }
                }
            }
            snprintf(line, sizeof(line), "(%s)[%s]; ", SwJStr(it, "title"), rlist);
            if (strlen(digest) + strlen(line) < sizeof(digest) - 2) strncat(digest, line, sizeof(digest) - strlen(digest) - 1);
            cnt++;
        }
        strncat(digest, " 规则摘要：", sizeof(digest) - strlen(digest) - 1);
        if (strlen(digest) + strlen(SwJStr(out, "summary")) < sizeof(digest) - 2)
            strncat(digest, SwJStr(out, "summary"), sizeof(digest) - strlen(digest) - 1);
    }
    SwUtf8Sanitize(digest);
    {
        size_t need = strlen(dataJson) + strlen(digest) + strlen(run->focus) + 512;
        user = (char*)malloc(need);
        if (!user) { free(sys); free(outBuf); free(dataJson); return 0; }
        snprintf(user, need,
                 "用户聚焦问题：%s\n案件快照(JSON)：\n%s\n%s",
                 run->focus[0] ? run->focus : "（未指定，按全路径综合研判）",
                 dataJson, digest);
        SwUtf8Sanitize(user);
    }
    t0 = GetTickCount64();
    ok = AiJsonSimpleMax(sys, user, 3500, outBuf, 65536, err, (int)sizeof(err));
    {
        int elapsed = (int)(GetTickCount64() - t0);
        snprintf(temp, sizeof(temp), "调用 DeepSeek(%s) 耗时 %dms，输入 %d 字符，输出 %d 字符，结果：%s %s",
                 model[0] ? model : "default", elapsed, SwChars(user), SwChars(outBuf),
                 ok ? "成功" : "失败", ok ? "" : err);
        SwThink(out, "AI专家", temp);
        if (!ok) {
            SwCopy(ej->error, sizeof(ej->error), err[0] ? err : "AI 调用失败");
            SwSetStr(out, "error", ej->error);
            SwSetStr(out, "status", "ai-failed-local");
            SwSetStr(out, "ai_note", "AI 调用失败，已回退本地规则结果");
            SwSetStr(out, "model", model);
            SwSetStr(out, "ai_error", ej->error);
            if (outBuf && outBuf[0]) {
                char rawClip[2200];
                SwClipUtf8(rawClip, sizeof(rawClip), outBuf, 1800);
                SwUtf8Sanitize(rawClip);
                SwSetStr(out, "ai_raw", rawClip);
            }
            free(sys); free(outBuf); free(user); free(dataJson);
            return 0;
        }
        {
            cJSON* parsed = SwParseAiJsonObj(outBuf);
            if (!parsed || !cJSON_IsObject(parsed)) {
                char rawClip[2200];
                SwClipUtf8(rawClip, sizeof(rawClip), outBuf, 1800);
                SwUtf8Sanitize(rawClip);
                snprintf(ej->error, sizeof(ej->error), "AI 返回非 JSON（长度 %d，前缀：%.120s）", (int)strlen(outBuf), rawClip);
                SwSetStr(out, "error", ej->error);
                SwSetStr(out, "status", "ai-failed-local");
                SwSetStr(out, "ai_note", "AI 返回非 JSON，已回退本地规则结果");
                SwSetStr(out, "model", model);
                SwSetStr(out, "ai_raw", rawClip);
                if (parsed) cJSON_Delete(parsed);
                SwThink(out, "AI解析失败", "返回内容无法解析为 JSON，保留本地规则结果");
                free(sys); free(outBuf); free(user); free(dataJson);
                return 0;
            }
            SwMergeAiIntoOut(ej->def, out, parsed, outBuf);
            cJSON_Delete(parsed);
            SwSetBool(out, "ai_used", 1);
            SwSetStr(out, "status", "done-ai");
            SwSetStr(out, "model", model);
            SwSetStr(out, "ai_note", "");
            SwSetStr(out, "error", "");
            ej->ai_used = 1;
            SwCopy(ej->model, sizeof(ej->model), model);
            SwCopy(ej->error, sizeof(ej->error), "");
            SwCopy(ej->status, sizeof(ej->status), "done-ai");
            SwSetNum(out, "ai_elapsed_ms", (double)elapsed);
            free(sys); free(outBuf); free(user); free(dataJson);
            return 1;
        }
    }
}

/* ================================================================== */
/* 协调器：合并、引用校验、评分排序、突破口与假设排行                  */
/* ================================================================== */

static int SwArrHasStr(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !s) return 0;
    cJSON_ArrayForEach(it, arr) if (cJSON_IsString(it) && it->valuestring && !strcmp(it->valuestring, s)) return 1;
    return 0;
}

static void SwUnionStrArr(cJSON* dst, cJSON* src) {
    cJSON* it;
    if (!dst || !src) return;
    cJSON_ArrayForEach(it, src) {
        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] && !SwArrHasStr(dst, it->valuestring))
            cJSON_AddItemToArray(dst, cJSON_CreateString(it->valuestring));
    }
}

static void SwValidateRefs(cJSON* in, cJSON* refs, cJSON* alias, cJSON* valid, cJSON* invalid) {
    if (!in || !refs) return;
    if (cJSON_IsString(in)) {
        char canon[128];
        if (in->valuestring && in->valuestring[0]) {
            const char* c = SwCanonRef(refs, alias, in->valuestring, canon, (int)sizeof(canon));
            if (c) { if (!SwArrHasStr(valid, c)) cJSON_AddItemToArray(valid, cJSON_CreateString(c)); }
            else if (!SwArrHasStr(invalid, in->valuestring)) cJSON_AddItemToArray(invalid, cJSON_CreateString(in->valuestring));
        }
        return;
    }
    if (!cJSON_IsArray(in)) return;
    {
        cJSON* it;
        cJSON_ArrayForEach(it, in) {
            if (!cJSON_IsString(it) || !it->valuestring || !it->valuestring[0]) continue;
            {
                char canon[128];
                const char* c = SwCanonRef(refs, alias, it->valuestring, canon, (int)sizeof(canon));
                if (c) { if (!SwArrHasStr(valid, c)) cJSON_AddItemToArray(valid, cJSON_CreateString(c)); }
                else {
                    char bad[200]; SwClipUtf8(bad, sizeof(bad), it->valuestring, 120);
                    if (!SwArrHasStr(invalid, bad)) cJSON_AddItemToArray(invalid, cJSON_CreateString(bad));
                }
            }
        }
    }
}

static void SwCopyStrArrRaw(cJSON* src, cJSON* dst, int maxItems, int maxBytes) {
    cJSON* it;
    if (!src || !dst) return;
    if (cJSON_IsString(src)) {
        if (src->valuestring && src->valuestring[0]) cJSON_AddItemToArray(dst, cJSON_CreateString(src->valuestring));
        return;
    }
    if (!cJSON_IsArray(src)) return;
    cJSON_ArrayForEach(it, src) {
        if (cJSON_GetArraySize(dst) >= maxItems) break;
        if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            char tmp[400];
            SwClipUtf8(tmp, sizeof(tmp), it->valuestring, maxBytes > 0 ? maxBytes : 160);
            cJSON_AddItemToArray(dst, cJSON_CreateString(tmp));
        }
    }
}

static void SwNormText(const char* s, char* out, int cap) {
    int j = 0;
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    if (!out || cap <= 0) return;
    while (*p && j + 5 < cap) {
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ':' || *p == ',' || *p == '.' ||
            *p == '-' || *p == '_' || *p == '(' || *p == ')' || *p == '"' || *p == '\'' || *p == ';' || *p == '/') { p++; continue; }
        if ((*p == 0xEF && p[1] == 0xBC) || (*p == 0xE3 && p[1] == 0x80) ||
            (*p == 0xE2 && p[1] == 0x80 && (p[2] == 0x9C || p[2] == 0x9D))) { p += 3; continue; }
        if (*p >= 0xC0) {
            int len = (*p >= 0xF0) ? 4 : ((*p >= 0xE0) ? 3 : 2);
            for (int k = 0; k < len && p[k] && j + 5 < cap; k++) out[j++] = (char)p[k];
            p += len;
        } else {
            out[j++] = (char)tolower((unsigned char)*p);
            p++;
        }
    }
    out[j] = 0;
}

static int SwTitleMatch(const char* a, const char* b) {
    char na[512], nb[512];
    size_t la, lb;
    SwNormText(a, na, sizeof(na));
    SwNormText(b, nb, sizeof(nb));
    if (!na[0] || !nb[0]) return 0;
    if (!strcmp(na, nb)) return 1;
    la = strlen(na); lb = strlen(nb);
    if (la >= 12 && strstr(na, nb)) return 1;
    if (lb >= 12 && strstr(nb, na)) return 1;
    return 0;
}

static int SwFindMergedByTitle(cJSON* arr, const char* title) {
    cJSON* it;
    int i = 0;
    if (!arr || !title || !title[0]) return -1;
    cJSON_ArrayForEach(it, arr) {
        if (SwTitleMatch(SwJStr(it, "title"), title)) return i;
        i++;
    }
    return -1;
}

static int SwFindMergedByText(cJSON* arr, const char* field, const char* text) {
    cJSON* it;
    int i = 0;
    if (!arr || !text || !text[0]) return -1;
    cJSON_ArrayForEach(it, arr) {
        if (SwTitleMatch(SwJStr(it, field), text)) return i;
        i++;
    }
    return -1;
}

static void SwAccumFinding(cJSON* merged, cJSON* src, const char* expertKey, cJSON* refs, cJSON* alias) {
    const char* title = SwJStr(src, "title");
    const char* detail = SwJStr(src, "detail");
    const char* sev;
    const char* cat;
    const char* ssource;
    cJSON* valid = NULL, *invalid = NULL, *stypes = NULL;
    double conf;
    int inferred;
    int idx;
    if (!title[0]) return;
    sev = SwSevNorm(SwJStr(src, "severity"));
    cat = SwJStr(src, "category");
    if (!cat[0]) cat = "other";
    ssource = SwJStr(src, "source");
    if (!ssource[0]) ssource = "local-rule";
    valid = cJSON_CreateArray();
    invalid = cJSON_CreateArray();
    SwValidateRefs(cJSON_GetObjectItemCaseSensitive(src, "evidence_refs"), refs, alias, valid, invalid);
    stypes = cJSON_CreateArray();
    SwCopyStrArrRaw(cJSON_GetObjectItemCaseSensitive(src, "source_types"), stypes, 8, 32);
    if (cJSON_GetArraySize(stypes) == 0) cJSON_AddItemToArray(stypes, cJSON_CreateString(!strcmp(ssource, "ai") ? "ai" : "local"));
    conf = SwJNum(src, "confidence", 0.6);
    if (conf < 0.05) conf = 0.05;
    if (conf > 1) conf = 1;
    inferred = (!strcmp(ssource, "ai") && cJSON_GetArraySize(valid) == 0) ? 1 : 0;
    idx = SwFindMergedByTitle(merged, title);
    if (idx >= 0) {
        cJSON* ex = cJSON_GetArrayItem(merged, idx);
        double ec = SwJNum(ex, "confidence", 0.6);
        if (conf > ec) SwSetNum(ex, "confidence", conf);
        if (SwSevRank(sev) > SwSevRank(SwJStr(ex, "severity"))) SwSetStr(ex, "severity", sev);
        if (strlen(detail) > strlen(SwJStr(ex, "detail"))) SwSetStr(ex, "detail", detail);
        if (!SwJStr(ex, "suggestion")[0] && SwJStr(src, "suggestion")[0]) SwSetStr(ex, "suggestion", SwJStr(src, "suggestion"));
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "evidence_refs"), valid);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "invalid_refs"), invalid);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "source_types"), stypes);
        {
            cJSON* ea = cJSON_GetObjectItemCaseSensitive(ex, "experts");
            if (ea && expertKey && expertKey[0] && !SwArrHasStr(ea, expertKey)) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
        }
        {
            const char* es = SwJStr(ex, "source");
            if (strcmp(es, ssource) != 0 && strcmp(es, "both") != 0) SwSetStr(ex, "source", "both");
        }
        if (!inferred) SwSetBool(ex, "inferred", 0);
        cJSON_Delete(valid); cJSON_Delete(invalid); cJSON_Delete(stypes);
    } else {
        cJSON* nf = cJSON_CreateObject();
        if (!nf) { cJSON_Delete(valid); cJSON_Delete(invalid); cJSON_Delete(stypes); return; }
        char dtmp[1600];
        SwClipUtf8(dtmp, sizeof(dtmp), detail, 1400);
        if (inferred && !strstr(dtmp, "待核实") && !strstr(dtmp, "推断")) {
            size_t l = strlen(dtmp);
            if (l + 20 < sizeof(dtmp)) strncat(dtmp, "（推断/待核实）", sizeof(dtmp) - l - 1);
        }
        cJSON_AddStringToObject(nf, "title", title);
        cJSON_AddStringToObject(nf, "detail", dtmp);
        cJSON_AddItemToObject(nf, "evidence_refs", valid);
        cJSON_AddItemToObject(nf, "invalid_refs", invalid);
        cJSON_AddItemToObject(nf, "source_types", stypes);
        cJSON_AddNumberToObject(nf, "confidence", conf);
        cJSON_AddStringToObject(nf, "severity", sev);
        cJSON_AddStringToObject(nf, "category", cat);
        cJSON_AddStringToObject(nf, "source", ssource);
        cJSON_AddBoolToObject(nf, "inferred", inferred ? 1 : 0);
        cJSON_AddStringToObject(nf, "suggestion", SwJStr(src, "suggestion"));
        {
            cJSON* ea = cJSON_CreateArray();
            if (expertKey && expertKey[0]) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
            cJSON_AddItemToObject(nf, "experts", ea);
        }
        cJSON_AddItemToArray(merged, nf);
    }
}

static void SwAccumGap(cJSON* merged, cJSON* src, const char* expertKey, cJSON* refs, cJSON* alias) {
    const char* title = SwJStr(src, "title");
    const char* detail = SwJStr(src, "detail");
    const char* sev = SwSevNorm(SwJStr(src, "severity"));
    const char* ssource = SwJStr(src, "source");
    const char* suggestion = SwJStr(src, "suggestion");
    cJSON* valid, *invalid;
    int idx, inferred;
    if (!title[0]) return;
    if (!ssource[0]) ssource = "local-rule";
    valid = cJSON_CreateArray();
    invalid = cJSON_CreateArray();
    SwValidateRefs(cJSON_GetObjectItemCaseSensitive(src, "refs"), refs, alias, valid, invalid);
    inferred = (!strcmp(ssource, "ai") && cJSON_GetArraySize(valid) == 0) ? 1 : 0;
    idx = SwFindMergedByTitle(merged, title);
    if (idx >= 0) {
        cJSON* ex = cJSON_GetArrayItem(merged, idx);
        if (SwSevRank(sev) > SwSevRank(SwJStr(ex, "severity"))) SwSetStr(ex, "severity", sev);
        if (strlen(detail) > strlen(SwJStr(ex, "detail"))) SwSetStr(ex, "detail", detail);
        if (!SwJStr(ex, "suggestion")[0] && suggestion[0]) SwSetStr(ex, "suggestion", suggestion);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "refs"), valid);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "invalid_refs"), invalid);
        {
            cJSON* ea = cJSON_GetObjectItemCaseSensitive(ex, "experts");
            if (ea && expertKey && expertKey[0] && !SwArrHasStr(ea, expertKey)) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
        }
        {
            const char* es = SwJStr(ex, "source");
            if (strcmp(es, ssource) != 0 && strcmp(es, "both") != 0) SwSetStr(ex, "source", "both");
        }
        if (!inferred) SwSetBool(ex, "inferred", 0);
        cJSON_Delete(valid); cJSON_Delete(invalid);
    } else {
        cJSON* ng = cJSON_CreateObject();
        if (!ng) { cJSON_Delete(valid); cJSON_Delete(invalid); return; }
        char dtmp[1400];
        SwClipUtf8(dtmp, sizeof(dtmp), detail, 1200);
        if (inferred && !strstr(dtmp, "待核实") && !strstr(dtmp, "推断")) {
            size_t l = strlen(dtmp);
            if (l + 20 < sizeof(dtmp)) strncat(dtmp, "（推断/待核实）", sizeof(dtmp) - l - 1);
        }
        cJSON_AddStringToObject(ng, "title", title);
        cJSON_AddStringToObject(ng, "detail", dtmp);
        cJSON_AddItemToObject(ng, "refs", valid);
        cJSON_AddItemToObject(ng, "invalid_refs", invalid);
        cJSON_AddStringToObject(ng, "severity", sev);
        cJSON_AddStringToObject(ng, "suggestion", suggestion);
        cJSON_AddStringToObject(ng, "source", ssource);
        cJSON_AddBoolToObject(ng, "inferred", inferred ? 1 : 0);
        cJSON_AddNumberToObject(ng, "confidence", 0.8);
        {
            cJSON* ea = cJSON_CreateArray();
            if (expertKey && expertKey[0]) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
            cJSON_AddItemToObject(ng, "experts", ea);
        }
        cJSON_AddItemToArray(merged, ng);
    }
}

static void SwAccumAction(cJSON* merged, cJSON* src, const char* expertKey, cJSON* refs, cJSON* alias) {
    const char* action = SwJStr(src, "action");
    const char* reason = SwJStr(src, "reason");
    const char* ssource = SwJStr(src, "source");
    int pr = SwJInt(src, "priority", 3);
    cJSON* valid, *invalid;
    int idx;
    if (!action[0]) return;
    if (pr < 1) pr = 1;
    if (pr > 5) pr = 5;
    if (!ssource[0]) ssource = "local-rule";
    valid = cJSON_CreateArray();
    invalid = cJSON_CreateArray();
    SwValidateRefs(cJSON_GetObjectItemCaseSensitive(src, "related_ids"), refs, alias, valid, invalid);
    idx = SwFindMergedByText(merged, "action", action);
    if (idx >= 0) {
        cJSON* ex = cJSON_GetArrayItem(merged, idx);
        if (pr > SwJInt(ex, "priority", 3)) SwSetNum(ex, "priority", pr);
        if (strlen(reason) > strlen(SwJStr(ex, "reason"))) SwSetStr(ex, "reason", reason);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "related_ids"), valid);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "invalid_refs"), invalid);
        {
            cJSON* ea = cJSON_GetObjectItemCaseSensitive(ex, "experts");
            if (ea && expertKey && expertKey[0] && !SwArrHasStr(ea, expertKey)) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
        }
        {
            const char* es = SwJStr(ex, "source");
            if (strcmp(es, ssource) != 0 && strcmp(es, "both") != 0) SwSetStr(ex, "source", "both");
        }
        cJSON_Delete(valid); cJSON_Delete(invalid);
    } else {
        cJSON* na = cJSON_CreateObject();
        if (!na) { cJSON_Delete(valid); cJSON_Delete(invalid); return; }
        cJSON_AddStringToObject(na, "action", action);
        cJSON_AddStringToObject(na, "reason", reason);
        cJSON_AddNumberToObject(na, "priority", pr);
        cJSON_AddItemToObject(na, "related_ids", valid);
        cJSON_AddItemToObject(na, "invalid_refs", invalid);
        cJSON_AddStringToObject(na, "source", ssource);
        cJSON_AddItemToObject(na, "verify_steps", cJSON_CreateArray());
        {
            cJSON* vs = cJSON_GetObjectItemCaseSensitive(src, "verify_steps");
            if (vs && cJSON_IsArray(vs)) SwCopyStrArrRaw(vs, cJSON_GetObjectItemCaseSensitive(na, "verify_steps"), 6, 160);
        }
        {
            cJSON* ea = cJSON_CreateArray();
            if (expertKey && expertKey[0]) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
            cJSON_AddItemToObject(na, "experts", ea);
        }
        cJSON_AddItemToArray(merged, na);
    }
}

static void SwAccumHyp(cJSON* merged, cJSON* src, const char* expertKey, cJSON* refs, cJSON* alias) {
    const char* text = SwJStr(src, "text");
    const char* kind = SwJStr(src, "kind");
    const char* ssource = SwJStr(src, "source");
    cJSON* sup, *ref, *ver;
    double sc;
    int idx;
    if (!text[0]) return;
    if (!kind[0]) kind = "other";
    if (!ssource[0]) ssource = "local-rule";
    sup = cJSON_CreateArray();
    ref = cJSON_CreateArray();
    ver = cJSON_CreateArray();
    {
        cJSON* invDummy = cJSON_CreateArray();
        SwValidateRefs(cJSON_GetObjectItemCaseSensitive(src, "support_refs"), refs, alias, sup, invDummy);
        SwValidateRefs(cJSON_GetObjectItemCaseSensitive(src, "refute_refs"), refs, alias, ref, invDummy);
        cJSON_Delete(invDummy);
    }
    SwCopyStrArrRaw(cJSON_GetObjectItemCaseSensitive(src, "verify"), ver, 6, 180);
    sc = SwJNum(src, "score", 0.25);
    if (sc < 0) sc = 0;
    if (sc > 1) sc = 1;
    idx = SwFindMergedByText(merged, "text", text);
    if (idx >= 0) {
        cJSON* ex = cJSON_GetArrayItem(merged, idx);
        if (sc > SwJNum(ex, "score", 0)) SwSetNum(ex, "score", sc);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "support_refs"), sup);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "refute_refs"), ref);
        SwUnionStrArr(cJSON_GetObjectItemCaseSensitive(ex, "verify"), ver);
        {
            cJSON* ea = cJSON_GetObjectItemCaseSensitive(ex, "experts");
            if (ea && expertKey && expertKey[0] && !SwArrHasStr(ea, expertKey)) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
        }
        cJSON_Delete(sup); cJSON_Delete(ref); cJSON_Delete(ver);
    } else {
        cJSON* nh = cJSON_CreateObject();
        if (!nh) { cJSON_Delete(sup); cJSON_Delete(ref); cJSON_Delete(ver); return; }
        cJSON_AddStringToObject(nh, "text", text);
        cJSON_AddStringToObject(nh, "kind", kind);
        cJSON_AddItemToObject(nh, "support_refs", sup);
        cJSON_AddItemToObject(nh, "refute_refs", ref);
        cJSON_AddItemToObject(nh, "verify", ver);
        cJSON_AddNumberToObject(nh, "score", sc);
        cJSON_AddStringToObject(nh, "source", ssource);
        {
            cJSON* ea = cJSON_CreateArray();
            if (expertKey && expertKey[0]) cJSON_AddItemToArray(ea, cJSON_CreateString(expertKey));
            cJSON_AddItemToObject(nh, "experts", ea);
        }
        cJSON_AddItemToArray(merged, nh);
    }
}

/* ---------- 用户反馈对后续优先级的影响 ---------- */
typedef struct SwFbItem { char verdict[16]; char category[40]; char normTitle[240]; } SwFbItem;

static int SwLoadFeedbackItems(const char* case_id, SwFbItem* items, int cap) {
    int n = 0;
    sqlite3_stmt* st = NULL;
    if (!case_id || !case_id[0]) return 0;
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(f.verdict,''),COALESCE(sf.category,''),COALESCE(NULLIF(sf.edited_title,''),sf.title,'') "
            "FROM swarm_feedback f LEFT JOIN swarm_findings sf ON sf.id=f.target_id "
            "WHERE f.case_id=? ORDER BY f.created_at DESC LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < cap) {
            const char* v = (const char*)S.column_text(st, 0);
            const char* c = (const char*)S.column_text(st, 1);
            const char* t = (const char*)S.column_text(st, 2);
            if (v && (!strcmp(v, "adopt") || !strcmp(v, "reject"))) {
                SwCopy(items[n].verdict, sizeof(items[n].verdict), v);
                SwCopy(items[n].category, sizeof(items[n].category), c ? c : "");
                SwNormText(t ? t : "", items[n].normTitle, (int)sizeof(items[n].normTitle));
                n++;
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}

static double SwFbBias(SwFbItem* fb, int n, const char* category, const char* title) {
    double bias = 0;
    char nt[240];
    SwNormText(title ? title : "", nt, (int)sizeof(nt));
    for (int i = 0; i < n; i++) {
        int isAdopt = !strcmp(fb[i].verdict, "adopt");
        double sign = isAdopt ? 1.0 : -1.0;
        if (category && category[0] && fb[i].category[0] && !strcmp(fb[i].category, category)) {
            bias += isAdopt ? 0.07 : -0.18;
        }
        if (nt[0] && fb[i].normTitle[0] && (!strcmp(nt, fb[i].normTitle) || strstr(nt, fb[i].normTitle) || strstr(fb[i].normTitle, nt))) {
            bias += isAdopt ? 0.12 : -0.28;
        }
        (void)sign;
    }
    if (bias > 0.3) bias = 0.3;
    if (bias < -0.5) bias = -0.5;
    return bias;
}

/* ---------- 数组排序（稳定插入排序，返回新数组） ---------- */
static cJSON* SwSortArrNum(cJSON* arr, const char* key, int desc) {
    int n, i, j;
    cJSON** items;
    cJSON* out;
    if (!arr) return cJSON_CreateArray();
    n = cJSON_GetArraySize(arr);
    if (n <= 1) return arr;
    items = (cJSON**)malloc(sizeof(cJSON*) * (size_t)n);
    if (!items) return arr;
    for (i = 0; i < n; i++) items[i] = cJSON_GetArrayItem(arr, i);
    for (i = 1; i < n; i++) {
        cJSON* keyItem = items[i];
        double kv = SwFn(keyItem, key, 0);
        j = i - 1;
        while (j >= 0) {
            double jv = SwFn(items[j], key, 0);
            int move = desc ? (jv < kv) : (jv > kv);
            if (!move) break;
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = keyItem;
    }
    out = cJSON_CreateArray();
    for (i = 0; i < n; i++) cJSON_AddItemToArray(out, cJSON_Duplicate(items[i], 1));
    free(items);
    cJSON_Delete(arr);
    return out;
}

static cJSON* SwSortArrText(cJSON* arr, const char* key, int desc) {
    int n, i, j;
    cJSON** items;
    cJSON* out;
    if (!arr) return cJSON_CreateArray();
    n = cJSON_GetArraySize(arr);
    if (n <= 1) return arr;
    items = (cJSON**)malloc(sizeof(cJSON*) * (size_t)n);
    if (!items) return arr;
    for (i = 0; i < n; i++) items[i] = cJSON_GetArrayItem(arr, i);
    for (i = 1; i < n; i++) {
        cJSON* keyItem = items[i];
        const char* kv = SwF(keyItem, key);
        j = i - 1;
        while (j >= 0) {
            int cmp = strcmp(SwF(items[j], key), kv);
            int move = desc ? (cmp < 0) : (cmp > 0);
            if (!move) break;
            items[j + 1] = items[j];
            j--;
        }
        items[j + 1] = keyItem;
    }
    out = cJSON_CreateArray();
    for (i = 0; i < n; i++) cJSON_AddItemToArray(out, cJSON_Duplicate(items[i], 1));
    free(items);
    cJSON_Delete(arr);
    return out;
}

/* 生成验证步骤（按类别） */
static cJSON* SwVerifyStepsForCat(const char* cat) {
    cJSON* a = cJSON_CreateArray();
    if (!cat) cat = "";
    if (!strcmp(cat, "timeline") || !strcmp(cat, "video") || !strcmp(cat, "contradiction")) {
        cJSON_AddItemToArray(a, cJSON_CreateString("调取原始监控/业务记录核对关键时间点"));
        cJSON_AddItemToArray(a, cJSON_CreateString("制作时间对照表并固定书证"));
        cJSON_AddItemToArray(a, cJSON_CreateString("询问相关人员并制作笔录"));
    } else if (!strcmp(cat, "evidence")) {
        cJSON_AddItemToArray(a, cJSON_CreateString("核对证据原件、哈希与保管链交接记录"));
        cJSON_AddItemToArray(a, cJSON_CreateString("补齐缺失环节并全程留痕"));
        cJSON_AddItemToArray(a, cJSON_CreateString("对物证安排鉴定/检验并出具意见"));
    } else if (!strcmp(cat, "people") || !strcmp(cat, "finance")) {
        cJSON_AddItemToArray(a, cJSON_CreateString("核查资金流水、票据与涉案财物价凭证"));
        cJSON_AddItemToArray(a, cJSON_CreateString("询问相关人员并固定书证"));
        cJSON_AddItemToArray(a, cJSON_CreateString("比对文书金额与估价依据并统一口径"));
    } else if (!strcmp(cat, "scene")) {
        cJSON_AddItemToArray(a, cJSON_CreateString("复核三维模型尺寸标定与标注落位"));
        cJSON_AddItemToArray(a, cJSON_CreateString("补充现场照片/勘验笔录并关联证据"));
    } else if (!strcmp(cat, "legal")) {
        cJSON_AddItemToArray(a, cJSON_CreateString("核对期限节点、审批与法律依据"));
        cJSON_AddItemToArray(a, cJSON_CreateString("补齐关键文书并完成签章"));
    } else {
        cJSON_AddItemToArray(a, cJSON_CreateString("核实相关证据与记录原件"));
        cJSON_AddItemToArray(a, cJSON_CreateString("形成核查记录/笔录并留痕"));
    }
    return a;
}

static int SwArrIntersect(cJSON* a, cJSON* b) {
    cJSON* x;
    if (!a || !b) return 0;
    cJSON_ArrayForEach(x, a) if (cJSON_IsString(x) && x->valuestring && SwArrHasStr(b, x->valuestring)) return 1;
    return 0;
}

static cJSON* SwBuildTimelineViz(cJSON* snap) {
    cJSON* out = cJSON_CreateArray();
    cJSON* events = SwArrOf(snap, "events");
    cJSON* it;
    cJSON_ArrayForEach(it, events) {
        char ref[48], label[260];
        cJSON* o = cJSON_CreateObject();
        snprintf(ref, sizeof(ref), "event:%s", SwF(it, "seq"));
        snprintf(label, sizeof(label), "%s %s", SwF(it, "kind"), SwF(it, "detail"));
        cJSON_AddStringToObject(o, "at", SwF(it, "at"));
        cJSON_AddStringToObject(o, "label", label);
        cJSON_AddStringToObject(o, "kind", SwF(it, "kind"));
        cJSON_AddStringToObject(o, "actor", SwF(it, "actor"));
        cJSON_AddStringToObject(o, "ref", ref);
        cJSON_AddStringToObject(o, "source", "case_events");
        cJSON_AddItemToArray(out, o);
    }
    /* 补充证据提取/文书创建等时间点（仅少量） */
    {
        cJSON* evs = SwArrOf(snap, "evidence");
        cJSON_ArrayForEach(it, evs) {
            if (!SwF(it, "collected_at")[0]) continue;
            {
                char label[220];
                cJSON* o = cJSON_CreateObject();
                snprintf(label, sizeof(label), "证据提取 %s %s", SwF(it, "code"), SwF(it, "type"));
                cJSON_AddStringToObject(o, "at", SwF(it, "collected_at"));
                cJSON_AddStringToObject(o, "label", label);
                cJSON_AddStringToObject(o, "kind", "evidence_collected");
                cJSON_AddStringToObject(o, "ref", SwF(it, "id"));
                cJSON_AddStringToObject(o, "source", "evidence");
                cJSON_AddItemToArray(out, o);
            }
        }
    }
    out = SwSortArrText(out, "at", 0);
    if (cJSON_GetArraySize(out) > 260) {
        while (cJSON_GetArraySize(out) > 260) cJSON_DeleteItemFromArray(out, cJSON_GetArraySize(out) - 1);
    }
    return out;
}

static cJSON* SwBuildRelationViz(cJSON* snap, cJSON* refs) {
    cJSON* rv = cJSON_CreateObject();
    cJSON* nodes = cJSON_CreateArray();
    cJSON* edges = cJSON_CreateArray();
    cJSON* seen = cJSON_CreateObject();
    cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
    const char* cid = SwF(cs, "id");
    (void)refs;
    cJSON_AddItemToObject(rv, "nodes", nodes);
    cJSON_AddItemToObject(rv, "edges", edges);
    if (!cid[0]) { cJSON_Delete(seen); return rv; }
    {
        cJSON* n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "id", cid);
        cJSON_AddStringToObject(n, "label", SwF(cs, "title")[0] ? SwF(cs, "title") : cid);
        cJSON_AddStringToObject(n, "kind", "case");
        cJSON_AddItemToArray(nodes, n);
        cJSON_AddStringToObject(seen, cid, "case");
    }
    {
        cJSON* arr = SwArrOf(snap, "persons");
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* id = SwF(it, "id");
            if (!id[0] || cJSON_GetObjectItemCaseSensitive(seen, id) || cJSON_GetArraySize(nodes) >= 90) continue;
            {
                cJSON* n = cJSON_CreateObject();
                cJSON_AddStringToObject(n, "id", id);
                cJSON_AddStringToObject(n, "label", SwF(it, "name"));
                cJSON_AddStringToObject(n, "kind", "person");
                cJSON_AddStringToObject(n, "subtitle", SwF(it, "role"));
                cJSON_AddItemToArray(nodes, n);
                cJSON_AddStringToObject(seen, id, "person");
                {
                    cJSON* e = cJSON_CreateObject();
                    cJSON_AddStringToObject(e, "src", cid);
                    cJSON_AddStringToObject(e, "dst", id);
                    cJSON_AddStringToObject(e, "label", SwF(it, "role")[0] ? SwF(it, "role") : "关联人员");
                    cJSON_AddStringToObject(e, "type", "case_person");
                    cJSON_AddItemToArray(edges, e);
                }
            }
        }
    }
    {
        cJSON* arr = SwArrOf(snap, "evidence");
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* id = SwF(it, "id");
            if (!id[0] || cJSON_GetObjectItemCaseSensitive(seen, id) || cJSON_GetArraySize(nodes) >= 90) continue;
            {
                cJSON* n = cJSON_CreateObject();
                char label[220];
                snprintf(label, sizeof(label), "%s %s", SwF(it, "code"), SwF(it, "type"));
                cJSON_AddStringToObject(n, "id", id);
                cJSON_AddStringToObject(n, "label", label);
                cJSON_AddStringToObject(n, "kind", "evidence");
                cJSON_AddStringToObject(n, "subtitle", SwF(it, "status"));
                cJSON_AddItemToArray(nodes, n);
                cJSON_AddStringToObject(seen, id, "evidence");
                {
                    cJSON* e = cJSON_CreateObject();
                    cJSON_AddStringToObject(e, "src", cid);
                    cJSON_AddStringToObject(e, "dst", id);
                    cJSON_AddStringToObject(e, "label", "包含证据");
                    cJSON_AddStringToObject(e, "type", "contains");
                    cJSON_AddItemToArray(edges, e);
                }
            }
        }
    }
    {
        cJSON* arr = SwArrOf(snap, "documents");
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* id = SwF(it, "id");
            if (!id[0] || cJSON_GetObjectItemCaseSensitive(seen, id) || cJSON_GetArraySize(nodes) >= 90) continue;
            {
                cJSON* n = cJSON_CreateObject();
                cJSON_AddStringToObject(n, "id", id);
                cJSON_AddStringToObject(n, "label", SwF(it, "title"));
                cJSON_AddStringToObject(n, "kind", "document");
                cJSON_AddStringToObject(n, "subtitle", SwF(it, "status"));
                cJSON_AddItemToArray(nodes, n);
                cJSON_AddStringToObject(seen, id, "document");
                {
                    cJSON* e = cJSON_CreateObject();
                    cJSON_AddStringToObject(e, "src", cid);
                    cJSON_AddStringToObject(e, "dst", id);
                    cJSON_AddStringToObject(e, "label", "文书");
                    cJSON_AddStringToObject(e, "type", "contains");
                    cJSON_AddItemToArray(edges, e);
                }
            }
        }
    }
    {
        cJSON* arr = SwArrOf(snap, "properties");
        cJSON* it;
        cJSON_ArrayForEach(it, arr) {
            const char* id = SwF(it, "id");
            if (!id[0] || cJSON_GetObjectItemCaseSensitive(seen, id) || cJSON_GetArraySize(nodes) >= 90) continue;
            {
                cJSON* n = cJSON_CreateObject();
                char label[220];
                snprintf(label, sizeof(label), "%s %s", SwF(it, "code"), SwF(it, "name"));
                cJSON_AddStringToObject(n, "id", id);
                cJSON_AddStringToObject(n, "label", label);
                cJSON_AddStringToObject(n, "kind", "property");
                cJSON_AddStringToObject(n, "subtitle", SwF(it, "value"));
                cJSON_AddItemToArray(nodes, n);
                cJSON_AddStringToObject(seen, id, "property");
                {
                    cJSON* e = cJSON_CreateObject();
                    cJSON_AddStringToObject(e, "src", cid);
                    cJSON_AddStringToObject(e, "dst", id);
                    cJSON_AddStringToObject(e, "label", "涉案财物");
                    cJSON_AddStringToObject(e, "type", "contains");
                    cJSON_AddItemToArray(edges, e);
                }
            }
        }
    }
    /* KG 关系边映射 */
    {
        cJSON* edgesKg = SwArrOf(snap, "kg_edges");
        cJSON* nodesKg = SwArrOf(snap, "kg_nodes");
        cJSON* e;
        int added = 0;
        cJSON_ArrayForEach(e, edgesKg) {
            const char* src = SwF(e, "src"), *dst = SwF(e, "dst");
            const char* sl = src, *dl = dst;
            cJSON* kn;
            if (added >= 80 || cJSON_GetArraySize(edges) >= 180) break;
            cJSON_ArrayForEach(kn, nodesKg) {
                if (!strcmp(SwF(kn, "id"), src)) { if (SwF(kn, "ref_id")[0]) sl = SwF(kn, "label"); sl = SwF(kn, "label"); }
                if (!strcmp(SwF(kn, "id"), dst)) dl = SwF(kn, "label");
            }
            if (!sl[0] || !dl[0]) continue;
            {
                cJSON* ne = cJSON_CreateObject();
                cJSON_AddStringToObject(ne, "src", sl);
                cJSON_AddStringToObject(ne, "dst", dl);
                cJSON_AddStringToObject(ne, "label", SwF(e, "label")[0] ? SwF(e, "label") : SwF(e, "type"));
                cJSON_AddStringToObject(ne, "type", "kg");
                cJSON_AddItemToArray(edges, ne);
                added++;
            }
        }
    }
    cJSON_Delete(seen);
    return rv;
}

static int SwCountInvalidInArr(cJSON* arr) {
    int n = 0;
    cJSON* it;
    cJSON_ArrayForEach(it, arr) {
        cJSON* inv = cJSON_GetObjectItemCaseSensitive(it, "invalid_refs");
        if (inv && cJSON_IsArray(inv)) n += cJSON_GetArraySize(inv);
    }
    return n;
}

/* 协调器汇聚构建最终结果（不写库） */
static cJSON* SwCoordinatorBuild(SwRunJob* run) {
    cJSON* mergedF = cJSON_CreateArray();
    cJSON* mergedG = cJSON_CreateArray();
    cJSON* mergedA = cJSON_CreateArray();
    cJSON* mergedH = cJSON_CreateArray();
    cJSON* questions = cJSON_CreateArray();
    cJSON* result = cJSON_CreateObject();
    cJSON* findings, *gaps, *actions, *hyps, *contradictions, *breakthroughs;
    SwFbItem fbs[128];
    int fbn;
    int aiCount = 0, failedCount = 0, totalExperts = 0;
    char now[32];
    NowStr(now, sizeof(now));
    if (!mergedF || !mergedG || !mergedA || !mergedH || !questions || !result) {
        return NULL;
    }
    for (int i = 0; i < run->total_experts; i++) {
        cJSON* out = run->experts[i].output;
        cJSON* it;
        const char* key = run->experts[i].def ? run->experts[i].def->key : "";
        if (!out) continue;
        totalExperts++;
        if (SwJBool(out, "ai_used", 0)) aiCount++;
        else if (strstr(SwJStr(out, "status"), "failed")) failedCount++;
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "findings")) SwAccumFinding(mergedF, it, key, run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "gaps")) SwAccumGap(mergedG, it, key, run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "next_actions")) SwAccumAction(mergedA, it, key, run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "hypotheses")) SwAccumHyp(mergedH, it, key, run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "questions")) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] && !SwArrHasStr(questions, it->valuestring))
                cJSON_AddItemToArray(questions, cJSON_CreateString(it->valuestring));
        }
    }
    if (run->extra_expert) {
        cJSON* out = run->extra_expert;
        cJSON* it;
        totalExperts++;
        if (SwJBool(out, "ai_used", 0)) aiCount++;
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "findings")) SwAccumFinding(mergedF, it, "coordinator", run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "gaps")) SwAccumGap(mergedG, it, "coordinator", run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "next_actions")) SwAccumAction(mergedA, it, "coordinator", run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "hypotheses")) SwAccumHyp(mergedH, it, "coordinator", run->refs, run->alias);
        cJSON_ArrayForEach(it, cJSON_GetObjectItemCaseSensitive(out, "questions")) {
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0] && !SwArrHasStr(questions, it->valuestring))
                cJSON_AddItemToArray(questions, cJSON_CreateString(it->valuestring));
        }
    }

    /* 评分：置信度 × 严重度 × 可验证性 + 反馈偏置 */
    fbn = SwLoadFeedbackItems(run->case_id, fbs, 128);
    {
        cJSON* it;
        cJSON_ArrayForEach(it, mergedF) {
            const char* sev = SwSevNorm(SwJStr(it, "severity"));
            double sevW = SwSevRank(sev) == 4 ? 1.5 : (SwSevRank(sev) == 3 ? 1.3 : (SwSevRank(sev) == 2 ? 1.0 : 0.75));
            int validN = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "evidence_refs"));
            int inferred = SwJBool(it, "inferred", 0);
            double verif = validN > 0 ? 1.0 : 0.55;
            double conf = SwJNum(it, "confidence", 0.6);
            double bias = SwFbBias(fbs, fbn, SwJStr(it, "category"), SwJStr(it, "title"));
            double score;
            if (conf < 0.05) conf = 0.05;
            if (conf > 1) conf = 1;
            score = conf * sevW * verif + bias;
            if (inferred) score *= 0.8;
            if (score < 0.05) score = 0.05;
            SwSetStr(it, "severity", sev);
            SwSetNum(it, "confidence", conf);
            SwSetNum(it, "verifiability", verif);
            SwSetNum(it, "feedback_bias", bias);
            SwSetNum(it, "score", score);
            /* 若发现无任何有效引用且来源本地（理论上不应发生），也标注待核实 */
            if (validN == 0 && !inferred) {
                SwSetBool(it, "inferred", 1);
                {
                    char dt[1600];
                    SwClipUtf8(dt, sizeof(dt), SwJStr(it, "detail"), 1200);
                    if (!strstr(dt, "待核实") && strlen(dt) + 20 < sizeof(dt)) strncat(dt, "（推断/待核实）", sizeof(dt) - strlen(dt) - 1);
                    SwSetStr(it, "detail", dt);
                }
            }
        }
        cJSON_ArrayForEach(it, mergedG) {
            const char* sev = SwSevNorm(SwJStr(it, "severity"));
            double sevW = SwSevRank(sev) == 4 ? 1.5 : (SwSevRank(sev) == 3 ? 1.3 : (SwSevRank(sev) == 2 ? 1.0 : 0.75));
            int validN = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "refs"));
            int inferred = SwJBool(it, "inferred", 0);
            double verif = validN > 0 ? 1.0 : 0.55;
            double bias = SwFbBias(fbs, fbn, "gap", SwJStr(it, "title"));
            double score = 0.85 * sevW * verif + bias;
            if (inferred) score *= 0.8;
            if (score < 0.05) score = 0.05;
            SwSetStr(it, "severity", sev);
            SwSetNum(it, "verifiability", verif);
            SwSetNum(it, "feedback_bias", bias);
            SwSetNum(it, "confidence", 0.85);
            SwSetNum(it, "score", score);
        }
        cJSON_ArrayForEach(it, mergedA) {
            double score = (double)SwJInt(it, "priority", 3);
            if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "related_ids")) > 0) score += 0.1;
            SwSetNum(it, "score", score);
        }
        cJSON_ArrayForEach(it, mergedH) {
            int ns = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "support_refs"));
            int nr = cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "refute_refs"));
            double sup = 0.15 + 0.12 * ns;
            double ref = 0.1 * nr;
            double sc = SwJNum(it, "score", 0.25);
            if (sup > 0.95) sup = 0.95;
            if (ref > 0.9) ref = 0.9;
            if (sc < sup - 0.5 * ref) sc = sup - 0.5 * ref;
            if (sc < 0) sc = 0;
            if (sc > 1) sc = 1;
            SwSetNum(it, "support_score", sup);
            SwSetNum(it, "refute_score", ref);
            SwSetNum(it, "score", sc);
            if (!SwJStr(it, "verify")[0]) {}
            if (cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(it, "verify")) == 0) {
                cJSON* v = SwVerifyStepsForCat("other");
                cJSON_ReplaceItemInObjectCaseSensitive(it, "verify", v);
            }
        }
    }

    /* 排序 */
    mergedF = SwSortArrNum(mergedF, "score", 1);
    mergedG = SwSortArrNum(mergedG, "score", 1);
    mergedA = SwSortArrNum(mergedA, "score", 1);
    mergedH = SwSortArrNum(mergedH, "score", 1);

    /* 分配 ID / 排名 */
    findings = cJSON_CreateArray();
    contradictions = cJSON_CreateArray();
    gaps = cJSON_CreateArray();
    actions = cJSON_CreateArray();
    hyps = cJSON_CreateArray();
    breakthroughs = cJSON_CreateArray();
    {
        cJSON* it;
        int rank = 0;
        cJSON_ArrayForEach(it, mergedF) {
            char id[96];
            NewId("swf", id, sizeof(id));
            SwSetStr(it, "id", id);
            SwSetNum(it, "rank", ++rank);
            SwSetStr(it, "status", "active");
            SwSetStr(it, "user_note", "");
            SwSetStr(it, "edited_title", "");
            SwSetStr(it, "edited_detail", "");
            cJSON_AddItemToArray(findings, cJSON_Duplicate(it, 1));
            if (!strcmp(SwJStr(it, "category"), "contradiction")) cJSON_AddItemToArray(contradictions, cJSON_Duplicate(it, 1));
        }
        rank = 0;
        cJSON_ArrayForEach(it, mergedG) {
            char id[96];
            NewId("swg", id, sizeof(id));
            SwSetStr(it, "id", id);
            SwSetNum(it, "rank", ++rank);
            SwSetStr(it, "status", "active");
            SwSetStr(it, "category", "gap");
            SwSetStr(it, "user_note", "");
            SwSetStr(it, "edited_title", "");
            SwSetStr(it, "edited_detail", "");
            {
                cJSON* refsCopy = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(it, "refs"), 1);
                cJSON_AddItemToObject(it, "evidence_refs", refsCopy ? refsCopy : cJSON_CreateArray());
            }
            cJSON_AddItemToArray(gaps, cJSON_Duplicate(it, 1));
        }
        rank = 0;
        cJSON_ArrayForEach(it, mergedA) {
            char id[96];
            int pr = SwJInt(it, "priority", 3);
            NewId("swa", id, sizeof(id));
            SwSetStr(it, "id", id);
            SwSetNum(it, "rank", ++rank);
            SwSetNum(it, "seq", rank);
            SwSetStr(it, "status", "pending");
            SwSetBool(it, "selected", pr >= 3 ? 1 : 0);
            SwSetStr(it, "todo_id", "");
            SwSetStr(it, "user_note", "");
            {
                cJSON* vs = cJSON_GetObjectItemCaseSensitive(it, "verify_steps");
                if (!vs || !cJSON_IsArray(vs) || cJSON_GetArraySize(vs) == 0) {
                    cJSON* nv = cJSON_CreateArray();
                    cJSON_AddItemToArray(nv, cJSON_CreateString("核对相关证据与记录原件"));
                    cJSON_AddItemToArray(nv, cJSON_CreateString("形成核查记录/笔录并留痕"));
                    cJSON_AddItemToArray(nv, cJSON_CreateString("根据核查结果更新研判"));
                    if (vs) cJSON_ReplaceItemInObjectCaseSensitive(it, "verify_steps", nv);
                    else cJSON_AddItemToObject(it, "verify_steps", nv);
                }
            }
            cJSON_AddItemToArray(actions, cJSON_Duplicate(it, 1));
        }
        rank = 0;
        cJSON_ArrayForEach(it, mergedH) {
            char id[96];
            NewId("swh", id, sizeof(id));
            SwSetStr(it, "id", id);
            SwSetNum(it, "rank", ++rank);
            SwSetStr(it, "status", "tentative");
            cJSON_AddItemToArray(hyps, cJSON_Duplicate(it, 1));
        }
    }

    /* 突破口：基于排序后的发现 + 关联行动 */
    {
        int made = 0;
        cJSON* f;
        cJSON_ArrayForEach(f, findings) {
            const char* sev = SwJStr(f, "severity");
            cJSON* na;
            char title[300], basis[1200], actionText[500];
            cJSON* refsCopy;
            if (made >= 6) break;
            if (made >= 3 && SwSevRank(sev) < 2) continue;
            if (SwJStr(f, "category") && !strcmp(SwJStr(f, "category"), "gap")) continue;
            SwClipUtf8(title, sizeof(title), SwJStr(f, "title"), 160);
            SwClipUtf8(basis, sizeof(basis), SwJStr(f, "detail"), 700);
            actionText[0] = 0;
            {
                cJSON* a;
                cJSON_ArrayForEach(a, actions) {
                    if (SwArrIntersect(cJSON_GetObjectItemCaseSensitive(a, "related_ids"), cJSON_GetObjectItemCaseSensitive(f, "evidence_refs"))) {
                        SwClipUtf8(actionText, sizeof(actionText), SwJStr(a, "action"), 300);
                        break;
                    }
                }
            }
            if (!actionText[0]) snprintf(actionText, sizeof(actionText), "围绕「%s」开展核查并固定相关证据", title);
            /* 超过长度时安全截断 */
            {
                char tmp[400];
                SwClipUtf8(tmp, sizeof(tmp), actionText, 280);
                SwCopy(actionText, sizeof(actionText), tmp);
            }
            na = cJSON_CreateObject();
            if (!na) continue;
            cJSON_AddStringToObject(na, "id", "");
            {
                char bid[32];
                snprintf(bid, sizeof(bid), "swb_%d", made + 1);
                SwSetStr(na, "id", bid);
            }
            cJSON_AddNumberToObject(na, "rank", ++made);
            cJSON_AddStringToObject(na, "title", title);
            cJSON_AddStringToObject(na, "basis", basis);
            refsCopy = cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(f, "evidence_refs"), 1);
            cJSON_AddItemToObject(na, "refs", refsCopy ? refsCopy : cJSON_CreateArray());
            cJSON_AddItemToObject(na, "verify_steps", SwVerifyStepsForCat(SwJStr(f, "category")));
            {
                cJSON* rids = cJSON_CreateArray();
                cJSON_AddItemToArray(rids, cJSON_CreateString(SwJStr(f, "id")));
                cJSON_AddItemToObject(na, "related_finding_ids", rids);
            }
            cJSON_AddStringToObject(na, "action", actionText);
            cJSON_AddNumberToObject(na, "score", SwJNum(f, "score", 0));
            cJSON_AddStringToObject(na, "severity", sev);
            cJSON_AddItemToArray(breakthroughs, na);
        }
        /* 若发现仅剩低风险或为空，仍从 gaps 中取高优先缺口作为突破口 */
        if (made == 0) {
            cJSON* g;
            cJSON_ArrayForEach(g, gaps) {
                char title[300], basis[1000], actionText[400];
                cJSON* na;
                if (made >= 4) break;
                SwClipUtf8(title, sizeof(title), SwJStr(g, "title"), 150);
                SwClipUtf8(basis, sizeof(basis), SwJStr(g, "detail"), 600);
                SwClipUtf8(actionText, sizeof(actionText), SwJStr(g, "suggestion")[0] ? SwJStr(g, "suggestion") : "按缺口补齐材料并核实", 260);
                na = cJSON_CreateObject();
                if (!na) continue;
                {
                    char bid[32]; snprintf(bid, sizeof(bid), "swb_%d", made + 1);
                    cJSON_AddStringToObject(na, "id", bid);
                }
                cJSON_AddNumberToObject(na, "rank", ++made);
                cJSON_AddStringToObject(na, "title", title);
                cJSON_AddStringToObject(na, "basis", basis);
                cJSON_AddItemToObject(na, "refs", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(g, "refs"), 1));
                cJSON_AddItemToObject(na, "verify_steps", SwVerifyStepsForCat("gap"));
                {
                    cJSON* rids = cJSON_CreateArray();
                    cJSON_AddItemToArray(rids, cJSON_CreateString(SwJStr(g, "id")));
                    cJSON_AddItemToObject(na, "related_finding_ids", rids);
                }
                cJSON_AddStringToObject(na, "action", actionText);
                cJSON_AddNumberToObject(na, "score", SwJNum(g, "score", 0));
                cJSON_AddStringToObject(na, "severity", SwJStr(g, "severity"));
                cJSON_AddItemToArray(breakthroughs, na);
            }
        }
    }

    /* 汇总摘要 */
    {
        cJSON* summary = cJSON_CreateObject();
        cJSON* counts = cJSON_CreateObject();
        cJSON* top = cJSON_CreateArray();
        cJSON* dis = cJSON_CreateArray();
        int nf = cJSON_GetArraySize(findings);
        int nc = cJSON_GetArraySize(contradictions);
        int ng = cJSON_GetArraySize(gaps);
        int na = cJSON_GetArraySize(actions);
        int nh = cJSON_GetArraySize(hyps);
        int nb = cJSON_GetArraySize(breakthroughs);
        int nCritical = 0, nHigh = 0, nMedium = 0, nLow = 0;
        char risk[32] = "低风险";
        char overview[2600], aiNote[400];
        const char* ctitle = SwF(cJSON_GetObjectItemCaseSensitive(run->snapshot, "case"), "title");
        const char* cstatus = SwF(cJSON_GetObjectItemCaseSensitive(run->snapshot, "case"), "status");
        const char* cno = SwF(cJSON_GetObjectItemCaseSensitive(run->snapshot, "case"), "case_no");
        int invalidCount = SwCountInvalidInArr(findings) + SwCountInvalidInArr(gaps) + SwCountInvalidInArr(actions) + SwCountInvalidInArr(hyps);
        {
            cJSON* f;
            cJSON_ArrayForEach(f, findings) {
                int r = SwSevRank(SwJStr(f, "severity"));
                if (r == 4) nCritical++; else if (r == 3) nHigh++; else if (r == 2) nMedium++; else nLow++;
            }
            cJSON_ArrayForEach(f, gaps) {
                int r = SwSevRank(SwJStr(f, "severity"));
                if (r == 4) nCritical++; else if (r == 3) nHigh++; else if (r == 2) nMedium++; else nLow++;
            }
        }
        if (nCritical > 0) SwCopy(risk, sizeof(risk), "高风险");
        else if (nHigh > 0) SwCopy(risk, sizeof(risk), "较高风险");
        else if (nMedium > 0) SwCopy(risk, sizeof(risk), "中等风险");
        else SwCopy(risk, sizeof(risk), "低风险/材料待补充");

        if (aiCount > 0) {
            snprintf(aiNote, sizeof(aiNote), "AI 参与 %d/%d 位专家（模型 %s）；其余为本地确定性规则%s。",
                     aiCount, totalExperts, run->model[0] ? run->model : "default",
                     failedCount > 0 ? "（含 AI 调用失败已降级）" : "");
        } else if (!run->ai_configured) {
            SwCopy(aiNote, sizeof(aiNote), "AI未参与：未配置 DeepSeek API Key，全部结果来自本地确定性规则引擎（如实标注，非模型生成）。");
        } else if (!run->ai_allowed) {
            SwCopy(aiNote, sizeof(aiNote), "AI未参与：当前为快速/本地模式，仅运行本地确定性规则引擎。");
        } else {
            SwCopy(aiNote, sizeof(aiNote), "AI未参与：模型调用失败或返回非法格式，已回退本地确定性规则引擎（如实标注）。");
        }

        snprintf(overview, sizeof(overview),
            "本次蜂群研判（%s 模式）对案件「%s」（%s，状态 %s）完成全路径分析：本地规则 %d 位专家%s。"
            "共汇聚发现 %d 条（严重 %d / 高 %d / 中 %d / 低 %d），矛盾 %d 条，缺口 %d 项，假设 %d 个，建议行动 %d 项，突破口 %d 个；无效引用已过滤 %d 处。%s%s",
            run->mode, ctitle[0] ? ctitle : run->case_id, cno[0] ? cno : "-", cstatus[0] ? cstatus : "-",
            run->total_experts, aiCount > 0 ? " + AI 专家补充" : "",
            nf, nCritical, nHigh, nMedium, nLow, nc, ng, nh, na, nb, invalidCount,
            run->focus[0] ? "聚焦问题：" : "", run->focus[0] ? run->focus : "");
        {
            cJSON* f;
            int k = 0;
            cJSON_ArrayForEach(f, findings) {
                cJSON* tf = cJSON_CreateObject();
                if (k >= 5) break;
                cJSON_AddStringToObject(tf, "id", SwJStr(f, "id"));
                cJSON_AddStringToObject(tf, "title", SwJStr(f, "title"));
                cJSON_AddStringToObject(tf, "severity", SwJStr(f, "severity"));
                cJSON_AddNumberToObject(tf, "score", SwJNum(f, "score", 0));
                cJSON_AddItemToArray(top, tf);
                k++;
            }
        }
        cJSON_AddStringToObject(summary, "headline", nf > 0 ? SwJStr(cJSON_GetArrayItem(findings, 0), "title") :
                                (ng > 0 ? SwJStr(cJSON_GetArrayItem(gaps, 0), "title") : "未发现突出风险，建议补充材料后复跑"));
        cJSON_AddStringToObject(summary, "overview", overview);
        cJSON_AddStringToObject(summary, "risk_level", risk);
        cJSON_AddStringToObject(summary, "ai_note", aiNote);
        cJSON_AddBoolToObject(summary, "ai_used", aiCount > 0 ? 1 : 0);
        cJSON_AddNumberToObject(summary, "ai_experts", aiCount);
        cJSON_AddNumberToObject(summary, "experts_total", totalExperts);
        cJSON_AddStringToObject(summary, "focus", run->focus);
        cJSON_AddStringToObject(summary, "mode", run->mode);
        cJSON_AddNumberToObject(counts, "findings", nf);
        cJSON_AddNumberToObject(counts, "contradictions", nc);
        cJSON_AddNumberToObject(counts, "gaps", ng);
        cJSON_AddNumberToObject(counts, "hypotheses", nh);
        cJSON_AddNumberToObject(counts, "actions", na);
        cJSON_AddNumberToObject(counts, "breakthroughs", nb);
        cJSON_AddNumberToObject(counts, "critical", nCritical);
        cJSON_AddNumberToObject(counts, "high", nHigh);
        cJSON_AddNumberToObject(counts, "medium", nMedium);
        cJSON_AddNumberToObject(counts, "low", nLow);
        cJSON_AddNumberToObject(counts, "invalid_refs_filtered", invalidCount);
        cJSON_AddItemToObject(summary, "counts", counts);
        cJSON_AddItemToObject(summary, "top_findings", top);
        cJSON_AddItemToArray(dis, cJSON_CreateString("本结果由本地确定性规则引擎与大模型辅助生成，仅供侦查分析参考，不构成事实认定"));
        cJSON_AddItemToArray(dis, cJSON_CreateString("所有发现须由办案人员核实；引用编号已按案件快照回验，无效引用已剔除或标注"));
        cJSON_AddItemToArray(dis, cJSON_CreateString("无真实引用且来源为大模型的发现已标注为“推断/待核实”并降低置信度"));
        cJSON_AddItemToObject(summary, "disclaimers", dis);

        /* 结果主体 */
        cJSON_AddBoolToObject(result, "ok", 1);
        cJSON_AddStringToObject(result, "run_id", run->run_id);
        cJSON_AddStringToObject(result, "case_id", run->case_id);
        cJSON_AddStringToObject(result, "mode", run->mode);
        cJSON_AddStringToObject(result, "focus", run->focus);
        cJSON_AddStringToObject(result, "trigger", run->trigger);
        cJSON_AddStringToObject(result, "quality", run->quality);
        cJSON_AddStringToObject(result, "model", run->model);
        cJSON_AddBoolToObject(result, "ai_used", aiCount > 0 ? 1 : 0);
        cJSON_AddStringToObject(result, "ai_note", aiNote);
        cJSON_AddStringToObject(result, "generated_at", now);
        cJSON_AddStringToObject(result, "created_by", run->user);
        cJSON_AddItemToObject(result, "summary", summary);
        cJSON_AddItemToObject(result, "findings", findings);
        cJSON_AddItemToObject(result, "contradictions", contradictions);
        cJSON_AddItemToObject(result, "gaps", gaps);
        cJSON_AddItemToObject(result, "hypotheses", hyps);
        cJSON_AddItemToObject(result, "breakthroughs", breakthroughs);
        cJSON_AddItemToObject(result, "next_actions", actions);
        cJSON_AddItemToObject(result, "questions", questions);
    }

    /* 推理路径（阶段日志） */
    {
        cJSON* path = cJSON_CreateArray();
        cJSON* st;
        char detail[600];
        cJSON* sc = cJSON_GetObjectItemCaseSensitive(run->snapshot, "counts");
        cJSON* st1 = cJSON_CreateObject();
        cJSON_AddStringToObject(st1, "stage", "collect");
        cJSON_AddStringToObject(st1, "title", "采集案件全景快照");
        cJSON_AddStringToObject(st1, "status", "done");
        snprintf(detail, sizeof(detail), "构建结构化案件快照（fp=%s），含证据/文书/期限/标注/入库/会议/关系等真实记录",
                 run->snapshot_fp[0] ? run->snapshot_fp : "-");
        cJSON_AddStringToObject(st1, "detail", detail);
        if (sc) cJSON_AddItemToObject(st1, "snapshot_counts", cJSON_Duplicate(sc, 1));
        cJSON_AddItemToArray(path, st1);
        {
            cJSON* st2 = cJSON_CreateObject();
            cJSON* exps = cJSON_CreateArray();
            for (int i = 0; i < run->total_experts; i++) {
                cJSON* eo = run->experts[i].output;
                cJSON* e = cJSON_CreateObject();
                if (!eo) continue;
                cJSON_AddStringToObject(e, "expert_key", SwJStr(eo, "expert_key"));
                cJSON_AddStringToObject(e, "expert_name", SwJStr(eo, "expert_name"));
                cJSON_AddStringToObject(e, "status", SwJStr(eo, "status"));
                cJSON_AddBoolToObject(e, "ai_used", SwJBool(eo, "ai_used", 0) ? 1 : 0);
                cJSON_AddStringToObject(e, "model", SwJStr(eo, "model"));
                cJSON_AddNumberToObject(e, "elapsed_ms", SwJNum(eo, "elapsed_ms", 0));
                cJSON_AddStringToObject(e, "error", SwJStr(eo, "error"));
                cJSON_AddStringToObject(e, "ai_note", SwJStr(eo, "ai_note"));
                cJSON_AddItemToArray(exps, e);
            }
            cJSON_AddStringToObject(st2, "stage", "experts");
            cJSON_AddStringToObject(st2, "title", "蜂群专家并行推理（本地规则 + 可选 AI）");
            cJSON_AddStringToObject(st2, "status", "done");
            snprintf(detail, sizeof(detail), "8 位专家在线程中并行运行；AI 成功 %d 位，失败降级 %d 位", aiCount, failedCount);
            cJSON_AddStringToObject(st2, "detail", detail);
            cJSON_AddItemToObject(st2, "experts", exps);
            cJSON_AddItemToArray(path, st2);
        }
        {
            cJSON* st3 = cJSON_CreateObject();
            cJSON_AddStringToObject(st3, "stage", "merge");
            cJSON_AddStringToObject(st3, "title", "协调器汇聚：去重聚类 / 引用回验 / 排序");
            cJSON_AddStringToObject(st3, "status", "done");
            snprintf(detail, sizeof(detail), "合并多专家结果，校验引用并过滤无效引用；按置信度×严重度×可验证性与用户反馈偏置排序");
            cJSON_AddStringToObject(st3, "detail", detail);
            cJSON_AddItemToArray(path, st3);
        }
        {
            cJSON* st4 = cJSON_CreateObject();
            cJSON_AddStringToObject(st4, "stage", "persist");
            cJSON_AddStringToObject(st4, "title", "持久化与留痕");
            cJSON_AddStringToObject(st4, "status", "done");
            cJSON_AddStringToObject(st4, "detail", "写入 swarm_runs / swarm_experts / swarm_findings / swarm_actions，并记录审计与案件时间线");
            cJSON_AddItemToArray(path, st4);
        }
        st = path;
        cJSON_AddItemToObject(result, "path_log", st);
    }

    /* 专家输出数组（含完整思考步骤/输入摘要） */
    {
        cJSON* expertsArr = cJSON_CreateArray();
        for (int i = 0; i < run->total_experts; i++) {
            cJSON* eo = run->experts[i].output;
            if (!eo) {
                cJSON* e = cJSON_CreateObject();
                cJSON_AddStringToObject(e, "expert_key", run->experts[i].def ? run->experts[i].def->key : "");
                cJSON_AddStringToObject(e, "expert_name", run->experts[i].def ? run->experts[i].def->name : "");
                cJSON_AddStringToObject(e, "status", "failed");
                cJSON_AddStringToObject(e, "error", "专家未产出结果");
                cJSON_AddItemToArray(expertsArr, e);
                continue;
            }
            cJSON_AddItemToArray(expertsArr, cJSON_Duplicate(eo, 1));
        }
        if (run->extra_expert) cJSON_AddItemToArray(expertsArr, cJSON_Duplicate(run->extra_expert, 1));
        cJSON_AddItemToObject(result, "experts", expertsArr);
    }
    /* 可视化与引用索引 */
    {
        cJSON* fi = cJSON_GetObjectItemCaseSensitive(run->refs, "x");
        (void)fi;
        cJSON_AddItemToObject(result, "ref_index", cJSON_Duplicate(run->refs, 1));
        cJSON_AddItemToObject(result, "timeline_viz", SwBuildTimelineViz(run->snapshot));
        cJSON_AddItemToObject(result, "relation_viz", SwBuildRelationViz(run->snapshot, run->refs));
        {
            cJSON* sm = cJSON_CreateObject();
            cJSON_AddStringToObject(sm, "fp", run->snapshot_fp);
            {
                cJSON* sc = cJSON_GetObjectItemCaseSensitive(run->snapshot, "counts");
                cJSON_AddItemToObject(sm, "counts", sc ? cJSON_Duplicate(sc, 1) : cJSON_CreateObject());
            }
            cJSON_AddItemToObject(result, "snapshot_meta", sm);
        }
    }
    cJSON_Delete(mergedF); cJSON_Delete(mergedG); cJSON_Delete(mergedA); cJSON_Delete(mergedH);
    return result;
}

/* ================================================================== */
/* 专家线程、持久化与异步任务                                          */
/* ================================================================== */

static void SwSaveExpertRow(SwExpertJob* ej) {
    char* outJson;
    char* insJson;
    char now[32], aib[8], elb[32], seqb[16];
    cJSON* ins;
    if (!ej || !ej->run || !ej->output) return;
    outJson = cJSON_PrintUnformatted(ej->output);
    ins = cJSON_GetObjectItemCaseSensitive(ej->output, "input_summary");
    insJson = ins ? cJSON_PrintUnformatted(ins) : _strdup("{}");
    NowStr(now, sizeof(now));
    snprintf(aib, sizeof(aib), "%d", ej->ai_used ? 1 : 0);
    snprintf(elb, sizeof(elb), "%d", ej->elapsed_ms);
    snprintf(seqb, sizeof(seqb), "%d", ej->index);
    {
        const char* ps[15];
        ps[0] = ej->row_id;
        ps[1] = ej->run->run_id;
        ps[2] = ej->run->case_id;
        ps[3] = ej->def ? ej->def->key : "";
        ps[4] = ej->def ? ej->def->name : "";
        ps[5] = ej->status;
        ps[6] = aib;
        ps[7] = ej->model;
        ps[8] = elb;
        ps[9] = ej->error;
        ps[10] = insJson ? insJson : "{}";
        ps[11] = outJson ? outJson : "{}";
        ps[12] = seqb;
        ps[13] = now;
        ps[14] = now;
        DbRun("INSERT OR REPLACE INTO swarm_experts(id,run_id,case_id,expert_key,expert_name,status,ai_used,model,"
              "elapsed_ms,error,input_summary,output_json,seq,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
    }
    free(outJson);
    free(insJson);
}

static void SwInsertExpertPlaceholder(SwRunJob* run, SwExpertJob* ej) {
    char now[32], aib[4] = "0", elb[4] = "0", seqb[16];
    NowStr(now, sizeof(now));
    snprintf(seqb, sizeof(seqb), "%d", ej->index);
    {
        const char* ps[15];
        ps[0] = ej->row_id; ps[1] = run->run_id; ps[2] = run->case_id;
        ps[3] = ej->def ? ej->def->key : ""; ps[4] = ej->def ? ej->def->name : "";
        ps[5] = "running"; ps[6] = aib; ps[7] = ""; ps[8] = elb; ps[9] = "";
        ps[10] = "{}"; ps[11] = "{}"; ps[12] = seqb; ps[13] = now; ps[14] = now;
        DbRun("INSERT OR REPLACE INTO swarm_experts(id,run_id,case_id,expert_key,expert_name,status,ai_used,model,"
              "elapsed_ms,error,input_summary,output_json,seq,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
    }
}

static DWORD WINAPI SwExpertThreadProc(LPVOID p) {
    SwExpertJob* ej = (SwExpertJob*)p;
    SwRunJob* run = ej->run;
    ULONGLONG t0 = GetTickCount64();
    cJSON* out = SwNewExpertOut(ej->def);
    cJSON* ins;
    int elapsed;
    const char* key;
    if (!out) {
        SwCopy(ej->status, sizeof(ej->status), "failed");
        SwCopy(ej->error, sizeof(ej->error), "内存不足");
        ej->output = SwNewExpertOut(ej->def);
        InterlockedIncrement(&run->done_count);
        return 0;
    }
    key = ej->def->key;
    ins = cJSON_GetObjectItemCaseSensitive(out, "input_summary");
    if (ins) {
        cJSON* counts = cJSON_GetObjectItemCaseSensitive(run->snapshot, "counts");
        cJSON_AddItemToObject(ins, "counts", counts ? cJSON_Duplicate(counts, 1) : cJSON_CreateObject());
        cJSON_AddStringToObject(ins, "mode", run->mode);
        cJSON_AddStringToObject(ins, "quality", run->quality);
        cJSON_AddStringToObject(ins, "focus", run->focus);
        cJSON_AddStringToObject(ins, "snapshot_fp", run->snapshot_fp);
        cJSON_AddStringToObject(ins, "expert_key", key);
        cJSON_AddStringToObject(ins, "ai_allowed", run->ai_allowed ? "true" : "false");
    }
    if (!strcmp(key, "timeline")) SwExpTimeline(run->snapshot, out);
    else if (!strcmp(key, "evidence")) SwExpEvidence(run->snapshot, out);
    else if (!strcmp(key, "people")) SwExpPeople(run->snapshot, out);
    else if (!strcmp(key, "scene")) SwExpScene(run->snapshot, out);
    else if (!strcmp(key, "video")) SwExpVideo(run->snapshot, out);
    else if (!strcmp(key, "hypothesis")) SwExpHypothesis(run->snapshot, out);
    else if (!strcmp(key, "legal")) SwExpLegal(run->snapshot, out);
    else if (!strcmp(key, "breakthrough")) SwExpBreakthrough(run->snapshot, out, run->focus);

    if (ins) {
        cJSON_AddNumberToObject(ins, "local_findings", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "findings")));
        cJSON_AddNumberToObject(ins, "local_gaps", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "gaps")));
        cJSON_AddNumberToObject(ins, "local_actions", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "next_actions")));
        cJSON_AddNumberToObject(ins, "local_hypotheses", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "hypotheses")));
    }

    if (run->ai_allowed && !run->cancelled && !SwCancelGet(run->run_id)) {
        SwCallExpertAi(run, ej, out);
        if (!ej->status[0]) {
            SwCopy(ej->status, sizeof(ej->status), SwJStr(out, "status")[0] ? SwJStr(out, "status") : "ai-failed-local");
            SwCopy(ej->error, sizeof(ej->error), SwJStr(out, "error"));
            SwCopy(ej->model, sizeof(ej->model), SwJStr(out, "model"));
            ej->ai_used = SwJBool(out, "ai_used", 0) ? 1 : 0;
        }
    } else {
        const char* note;
        if (!run->ai_configured) note = "未配置 DeepSeek API Key，AI未参与，结果为本地确定性规则引擎输出";
        else if (!run->ai_allowed) note = "当前为快速/本地模式，仅运行本地确定性规则引擎，AI未参与";
        else note = "任务已取消或未进入 AI 阶段，仅本地规则结果";
        SwCopy(ej->status, sizeof(ej->status), "done-local");
        ej->ai_used = 0;
        ej->error[0] = 0;
        SwSetStr(out, "status", "done-local");
        SwSetStr(out, "ai_note", note);
        SwSetStr(out, "error", "");
        SwSetStr(out, "model", "");
        SwSetBool(out, "ai_used", 0);
    }

    elapsed = (int)(GetTickCount64() - t0);
    ej->elapsed_ms = elapsed;
    SwSetNum(out, "elapsed_ms", elapsed);
    SwSetStr(out, "status", ej->status);
    SwSetStr(out, "error", ej->error);
    SwSetStr(out, "model", ej->model);
    SwSetBool(out, "ai_used", ej->ai_used ? 1 : 0);
    if (ins) {
        cJSON_AddNumberToObject(ins, "total_findings", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "findings")));
        cJSON_AddNumberToObject(ins, "final_ai_used", ej->ai_used ? 1 : 0);
        cJSON_AddStringToObject(ins, "status", ej->status);
    }
    {
        cJSON* tc = cJSON_GetObjectItemCaseSensitive(out, "thinking");
        if (ins && tc) cJSON_AddNumberToObject(ins, "thinking_steps", cJSON_GetArraySize(tc));
    }
    ej->output = out;
    SwSaveExpertRow(ej);
    InterlockedIncrement(&run->done_count);
    return 0;
}

/* 深度模式：协调器 AI 交叉复核（额外一轮，失败则静默跳过并保持本地结果） */
static cJSON* SwRunCoordinatorAi(SwRunJob* run) {
    SwExpertDef cdef;
    SwExpertJob ej;
    cJSON* out = NULL;
    cJSON* pdata = NULL;
    char* dataJson = NULL;
    char* sys = NULL;
    char* user = NULL;
    char* outBuf = NULL;
    char err[512] = "";
    char digest[2600];
    char model[80] = "";
    int ok = 0;
    ULONGLONG t0;
    memset(&ej, 0, sizeof(ej));
    cdef.key = "coordinator";
    cdef.name = "协调器复核专家";
    cdef.category = "other";
    cdef.role_desc = "从全案视角交叉复核各专家结论，识别可能的遗漏突破口、矛盾与验证方法，不重复已有发现";
    if (!run->ai_allowed || run->cancelled || SwCancelGet(run->run_id)) return NULL;
    ej.run = run;
    ej.index = SW_EXPERT_N;
    ej.def = &cdef;
    NewId("swe", ej.row_id, sizeof(ej.row_id));
    out = SwNewExpertOut(&cdef);
    if (!out) return NULL;
    {
        cJSON* ins = cJSON_GetObjectItemCaseSensitive(out, "input_summary");
        cJSON* counts = cJSON_GetObjectItemCaseSensitive(run->snapshot, "counts");
        if (ins) {
            cJSON_AddItemToObject(ins, "counts", counts ? cJSON_Duplicate(counts, 1) : cJSON_CreateObject());
            cJSON_AddStringToObject(ins, "mode", run->mode);
            cJSON_AddStringToObject(ins, "focus", run->focus);
            cJSON_AddStringToObject(ins, "snapshot_fp", run->snapshot_fp);
            cJSON_AddStringToObject(ins, "expert_key", "coordinator");
        }
    }
    /* 汇总各专家主要发现作为交叉复核输入 */
    digest[0] = 0;
    strncat(digest, "各专家主要发现：", sizeof(digest) - strlen(digest) - 1);
    for (int i = 0; i < run->total_experts; i++) {
        cJSON* eo = run->experts[i].output;
        cJSON* fl;
        cJSON* it;
        int c = 0;
        if (!eo) continue;
        fl = cJSON_GetObjectItemCaseSensitive(eo, "findings");
        cJSON_ArrayForEach(it, fl) {
            char line[360], rl[140];
            cJSON* ra = cJSON_GetObjectItemCaseSensitive(it, "evidence_refs");
            cJSON* ri;
            rl[0] = 0;
            cJSON_ArrayForEach(ri, ra) {
                if (cJSON_IsString(ri) && ri->valuestring && strlen(rl) + strlen(ri->valuestring) + 3 < sizeof(rl)) {
                    if (rl[0]) strncat(rl, ",", sizeof(rl) - strlen(rl) - 1);
                    strncat(rl, ri->valuestring, sizeof(rl) - strlen(rl) - 1);
                }
            }
            snprintf(line, sizeof(line), "[%s]%s(%s); ", SwJStr(it, "severity"), SwJStr(it, "title"), rl);
            if (strlen(digest) + strlen(line) < sizeof(digest) - 2) strncat(digest, line, sizeof(digest) - strlen(digest) - 1);
            if (++c >= 2) break;
        }
    }
    pdata = SwBuildPromptData(run->snapshot, "coordinator");
    if (!pdata) { cJSON_Delete(out); return NULL; }
    dataJson = cJSON_PrintUnformatted(pdata);
    if (dataJson && strlen(dataJson) > 9000) {
        SwTrimJson(pdata, 70, 6, 0);
        free(dataJson);
        dataJson = cJSON_PrintUnformatted(pdata);
        if (dataJson && strlen(dataJson) > 11000) {
            SwTrimJson(pdata, 40, 4, 0);
            free(dataJson);
            dataJson = cJSON_PrintUnformatted(pdata);
        }
    }
    cJSON_Delete(pdata);
    if (!dataJson) { cJSON_Delete(out); return NULL; }
    SwUtf8Sanitize(dataJson);
    AiModelForRole("summary", model, (int)sizeof(model));
    sys = (char*)malloc(8192);
    outBuf = (char*)malloc(65536);
    if (!sys || !outBuf) { free(sys); free(outBuf); free(dataJson); cJSON_Delete(out); return NULL; }
    snprintf(sys, 8192,
        "你是犀照刑侦研判系统的『协调器复核专家』。%s。"
        "只能依据案件快照与各专家摘要，严禁编造事实、证据或编号；所有引用必须是快照中真实存在的ID（如证据ID、文书ID、event:序号、人员ID），"
        "无真实引用的内容必须写“推断/待核实”并降低 confidence。只输出单个 JSON 对象（不要 markdown）："
        "{\"summary\":\"交叉复核结论\",\"findings\":[{\"title\":\"...\",\"detail\":\"...\",\"evidence_refs\":[\"真实ID\"],\"source_types\":[\"evidence\"],\"confidence\":0.0,\"severity\":\"critical|high|medium|low\",\"category\":\"contradiction|evidence|timeline|other\"}],"
        "\"hypotheses\":[{\"text\":\"...\",\"support_refs\":[\"真实ID\"],\"refute_refs\":[\"真实ID\"],\"verify\":[\"方法\"]}],"
        "\"gaps\":[{\"title\":\"...\",\"detail\":\"...\",\"refs\":[\"真实ID\"],\"severity\":\"medium\",\"suggestion\":\"建议\"}],"
        "\"next_actions\":[{\"action\":\"...\",\"reason\":\"...\",\"priority\":3,\"related_ids\":[\"真实ID\"]}],\"questions\":[\"问题\"]}。"
        "findings≤2，gaps≤1，next_actions≤2，hypotheses≤1，detail≤80字，总输出≤600字。", cdef.role_desc);
    {
        size_t need = strlen(dataJson) + strlen(digest) + strlen(run->focus) + 512;
        user = (char*)malloc(need);
        if (!user) { free(sys); free(outBuf); free(dataJson); cJSON_Delete(out); return NULL; }
        snprintf(user, need, "用户聚焦问题：%s\n%s\n案件快照(JSON)：\n%s",
                 run->focus[0] ? run->focus : "（无）", digest, dataJson);
        SwUtf8Sanitize(user);
    }
    t0 = GetTickCount64();
    ok = AiJsonSimpleMax(sys, user, 3500, outBuf, 65536, err, (int)sizeof(err));
    {
        int elapsed = (int)(GetTickCount64() - t0);
        char step[400];
        snprintf(step, sizeof(step), "协调器 AI 复核 %s，耗时 %dms，输出 %d 字符%s%s",
                 ok ? "成功" : "失败", elapsed, SwChars(outBuf), ok ? "" : "：", ok ? "" : err);
        SwThink(out, "协调器复核", step);
        if (!ok) {
            free(sys); free(outBuf); free(user); free(dataJson); cJSON_Delete(out);
            return NULL;
        }
        {
            cJSON* parsed = SwParseAiJsonObj(outBuf);
            if (!parsed || !cJSON_IsObject(parsed)) {
                if (parsed) cJSON_Delete(parsed);
                free(sys); free(outBuf); free(user); free(dataJson); cJSON_Delete(out);
                return NULL;
            }
            SwMergeAiIntoOut(&cdef, out, parsed, outBuf);
            cJSON_Delete(parsed);
        }
        SwSetBool(out, "ai_used", 1);
        SwSetStr(out, "status", "done-ai");
        SwSetStr(out, "model", model);
        ej.ai_used = 1;
        SwCopy(ej.model, sizeof(ej.model), model);
        SwCopy(ej.status, sizeof(ej.status), "done-ai");
        ej.elapsed_ms = elapsed;
        SwSetNum(out, "elapsed_ms", elapsed);
        ej.output = out;
        {
            cJSON* ins = cJSON_GetObjectItemCaseSensitive(out, "input_summary");
            if (ins) {
                cJSON_AddStringToObject(ins, "status", "done-ai");
                cJSON_AddNumberToObject(ins, "total_findings", cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(out, "findings")));
                cJSON_AddNumberToObject(ins, "final_ai_used", 1);
            }
        }
        SwSaveExpertRow(&ej);
    }
    free(sys); free(outBuf); free(user); free(dataJson);
    return out;
}

/* 将最终结果写入 swarm_findings / swarm_actions（含矛盾与缺口），并更新 run */
static int SwInsertFindingRow(SwRunJob* run, cJSON* f, int isGap, int rank, const char* now) {
    char id[128], confb[32], scoreb[32], verifb[32], infb[8], rankb[16];
    char* expertsJson = NULL, *refsJson = NULL, *invJson = NULL, *stJson = NULL;
    const char* refsField = isGap ? "refs" : "evidence_refs";
    const char* sourceExpert = "";
    cJSON* arr;
    int ok;
    SwCopy(id, sizeof(id), SwJStr(f, "id"));
    if (!id[0]) { NewId(isGap ? "swg" : "swf", id, sizeof(id)); }
    arr = cJSON_GetObjectItemCaseSensitive(f, "experts");
    if (arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
        cJSON* e0 = cJSON_GetArrayItem(arr, 0);
        if (cJSON_IsString(e0) && e0->valuestring) sourceExpert = e0->valuestring;
        expertsJson = cJSON_PrintUnformatted(arr);
    } else expertsJson = _strdup("[]");
    arr = cJSON_GetObjectItemCaseSensitive(f, refsField);
    refsJson = arr ? cJSON_PrintUnformatted(arr) : _strdup("[]");
    arr = cJSON_GetObjectItemCaseSensitive(f, "invalid_refs");
    invJson = arr ? cJSON_PrintUnformatted(arr) : _strdup("[]");
    arr = cJSON_GetObjectItemCaseSensitive(f, "source_types");
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) == 0) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToArray(arr, cJSON_CreateString(isGap ? "gap" : "local"));
        stJson = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
    } else stJson = cJSON_PrintUnformatted(arr);
    snprintf(confb, sizeof(confb), "%.4f", SwJNum(f, "confidence", isGap ? 0.85 : 0.6));
    snprintf(scoreb, sizeof(scoreb), "%.4f", SwJNum(f, "score", 0));
    snprintf(verifb, sizeof(verifb), "%.3f", SwJNum(f, "verifiability", 1));
    snprintf(infb, sizeof(infb), "%d", SwJBool(f, "inferred", 0) ? 1 : 0);
    snprintf(rankb, sizeof(rankb), "%d", rank);
    {
        const char* ps[25];
        ps[0] = id; ps[1] = run->run_id; ps[2] = run->case_id; ps[3] = sourceExpert;
        ps[4] = expertsJson ? expertsJson : "[]";
        ps[5] = SwJStr(f, "source")[0] ? SwJStr(f, "source") : "local-rule";
        ps[6] = isGap ? "gap" : (SwJStr(f, "category")[0] ? SwJStr(f, "category") : "other");
        ps[7] = SwSevNorm(SwJStr(f, "severity"));
        ps[8] = confb; ps[9] = scoreb; ps[10] = verifb;
        ps[11] = SwJStr(f, "title");
        ps[12] = SwJStr(f, "detail");
        ps[13] = refsJson ? refsJson : "[]";
        ps[14] = invJson ? invJson : "[]";
        ps[15] = stJson ? stJson : "[]";
        ps[16] = infb;
        ps[17] = SwJStr(f, "suggestion");
        ps[18] = "active"; ps[19] = ""; ps[20] = ""; ps[21] = "";
        ps[22] = rankb; ps[23] = now; ps[24] = now;
        ok = DbRun("INSERT OR REPLACE INTO swarm_findings(id,run_id,case_id,source_expert,experts_json,source,category,"
                   "severity,confidence,score,verifiability,title,detail,evidence_refs_json,invalid_refs_json,"
                   "source_types_json,inferred,suggestion,status,user_note,edited_title,edited_detail,rank,created_at,updated_at) "
                   "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 25);
    }
    free(expertsJson); free(refsJson); free(invJson); free(stJson);
    return ok;
}

static int SwInsertActionRow(SwRunJob* run, cJSON* a, int seq, const char* now) {
    char id[128], prb[16], scoreb[32], selb[8], seqb[16];
    char* relJson = NULL, *vsJson = NULL;
    const char* sourceExpert = "";
    cJSON* arr;
    SwCopy(id, sizeof(id), SwJStr(a, "id"));
    if (!id[0]) NewId("swa", id, sizeof(id));
    arr = cJSON_GetObjectItemCaseSensitive(a, "experts");
    if (arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
        cJSON* e0 = cJSON_GetArrayItem(arr, 0);
        if (cJSON_IsString(e0) && e0->valuestring) sourceExpert = e0->valuestring;
    }
    arr = cJSON_GetObjectItemCaseSensitive(a, "related_ids");
    relJson = arr ? cJSON_PrintUnformatted(arr) : _strdup("[]");
    arr = cJSON_GetObjectItemCaseSensitive(a, "verify_steps");
    vsJson = arr ? cJSON_PrintUnformatted(arr) : _strdup("[]");
    snprintf(prb, sizeof(prb), "%d", SwJInt(a, "priority", 3));
    snprintf(scoreb, sizeof(scoreb), "%.4f", SwJNum(a, "score", SwJInt(a, "priority", 3)));
    snprintf(selb, sizeof(selb), "%d", SwJBool(a, "selected", 1) ? 1 : 0);
    snprintf(seqb, sizeof(seqb), "%d", seq);
    {
        const char* ps[17];
        ps[0] = id; ps[1] = run->run_id; ps[2] = run->case_id; ps[3] = sourceExpert;
        ps[4] = SwJStr(a, "action");
        ps[5] = SwJStr(a, "reason");
        ps[6] = prb; ps[7] = scoreb; ps[8] = relJson ? relJson : "[]"; ps[9] = vsJson ? vsJson : "[]";
        ps[10] = "pending"; ps[11] = selb; ps[12] = ""; ps[13] = "";
        ps[14] = now; ps[15] = now; ps[16] = seqb;
        DbRun("INSERT OR REPLACE INTO swarm_actions(id,run_id,case_id,source_expert,action,reason,priority,score,"
              "related_ids_json,verify_steps_json,status,selected,todo_id,user_note,created_at,updated_at,seq) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17);
    }
    free(relJson); free(vsJson);
    return 1;
}

static void SwUpsertProactiveState(const char* case_id, const char* fp, const char* run_id, const char* notifiedFp, const char* now) {
    const char* ps[7];
    ps[0] = case_id; ps[1] = fp ? fp : ""; ps[2] = run_id ? run_id : "";
    ps[3] = notifiedFp ? notifiedFp : ""; ps[4] = now; ps[5] = now; ps[6] = now;
    DbRun("INSERT INTO swarm_proactive_state(case_id,last_fp,last_run_id,notified_fp,last_notified_at,last_check_at,updated_at) "
          "VALUES(?,?,?,?,?,?,?) ON CONFLICT(case_id) DO UPDATE SET last_fp=excluded.last_fp,last_run_id=excluded.last_run_id,"
          "notified_fp=excluded.notified_fp,last_notified_at=CASE WHEN excluded.notified_fp<>'' THEN excluded.last_notified_at ELSE swarm_proactive_state.last_notified_at END,"
          "last_check_at=excluded.last_check_at,updated_at=excluded.updated_at", ps, 7);
}

static int SwPersistResult(SwRunJob* run, cJSON* result, int elapsed) {
    char now[32];
    cJSON* findings = cJSON_GetObjectItemCaseSensitive(result, "findings");
    cJSON* gaps = cJSON_GetObjectItemCaseSensitive(result, "gaps");
    cJSON* actions = cJSON_GetObjectItemCaseSensitive(result, "next_actions");
    cJSON* summary = cJSON_GetObjectItemCaseSensitive(result, "summary");
    cJSON* path = cJSON_GetObjectItemCaseSensitive(result, "path_log");
    char* resultJson = NULL, *summaryJson = NULL, *pathJson = NULL;
    int rank = 0, aseq = 0, aiUsed = 0;
    NowStr(now, sizeof(now));
    SwSetNum(result, "elapsed_ms", (double)elapsed);
    SwSetStr(result, "finished_at", now);
    if (findings) {
        cJSON* f;
        cJSON_ArrayForEach(f, findings) {
            SwInsertFindingRow(run, f, 0, ++rank, now);
        }
    }
    if (gaps) {
        cJSON* g;
        rank = 0;
        cJSON_ArrayForEach(g, gaps) {
            SwInsertFindingRow(run, g, 1, ++rank, now);
        }
    }
    if (actions) {
        cJSON* a;
        cJSON_ArrayForEach(a, actions) {
            SwInsertActionRow(run, a, ++aseq, now);
        }
    }
    resultJson = cJSON_PrintUnformatted(result);
    summaryJson = summary ? cJSON_PrintUnformatted(summary) : _strdup("{}");
    pathJson = path ? cJSON_PrintUnformatted(path) : _strdup("[]");
    aiUsed = SwJBool(result, "ai_used", 0) ? 1 : 0;
    {
        char aib[8], elb[32];
        const char* ps[13];
        snprintf(aib, sizeof(aib), "%d", aiUsed);
        snprintf(elb, sizeof(elb), "%d", elapsed);
        ps[0] = "done"; ps[1] = "done"; ps[2] = "100"; ps[3] = run->model; ps[4] = aib; ps[5] = elb; ps[6] = "";
        ps[7] = summaryJson ? summaryJson : "{}";
        ps[8] = resultJson ? resultJson : "{}";
        ps[9] = pathJson ? pathJson : "[]";
        ps[10] = now; ps[11] = now; ps[12] = run->run_id;
        DbRun("UPDATE swarm_runs SET status=?,stage=?,progress=?,model=?,ai_used=?,elapsed_ms=?,error=?,"
              "summary_json=?,result_json=?,path_log_json=?,finished_at=?,updated_at=? WHERE id=?", ps, 13);
    }
    free(resultJson);
    free(summaryJson);
    free(pathJson);
    return 1;
}

static void SwUpdateRunSimple(const char* run_id, const char* status, const char* stage, int progress, const char* error, int finished) {
    char now[32], pb[16];
    NowStr(now, sizeof(now));
    snprintf(pb, sizeof(pb), "%d", progress);
    if (finished) {
        const char* ps[7];
        ps[0] = status; ps[1] = stage; ps[2] = pb; ps[3] = error ? error : "";
        ps[4] = now; ps[5] = now; ps[6] = run_id;
        DbRun("UPDATE swarm_runs SET status=?,stage=?,progress=?,error=?,finished_at=?,updated_at=? WHERE id=?", ps, 7);
    } else {
        const char* ps[5];
        ps[0] = status; ps[1] = stage; ps[2] = pb; ps[3] = now; ps[4] = run_id;
        DbRun("UPDATE swarm_runs SET status=?,stage=?,progress=?,updated_at=? WHERE id=?", ps, 5);
    }
}

static void SwFreeRun(SwRunJob* run) {
    if (!run) return;
    SwCancelFree(run->run_id);
    if (run->snapshot_str) free(run->snapshot_str);
    if (run->snapshot) cJSON_Delete(run->snapshot);
    if (run->refs) cJSON_Delete(run->refs);
    if (run->alias) cJSON_Delete(run->alias);
    for (int i = 0; i < SW_EXPERT_N + 1; i++) {
        if (run->experts[i].output) { cJSON_Delete(run->experts[i].output); run->experts[i].output = NULL; }
    }
    if (run->extra_expert) { cJSON_Delete(run->extra_expert); run->extra_expert = NULL; }
    free(run);
}

static DWORD WINAPI SwRunThreadProc(LPVOID p) {
    SwRunJob* run = (SwRunJob*)p;
    char fp[65] = "";
    char* snapStr = NULL;
    cJSON* refs = NULL, *alias = NULL;
    cJSON* snap = NULL;
    cJSON* result = NULL;
    int elapsed;
    char now[32];
    HANDLE hs[SW_EXPERT_N];
    int hi = 0;
    int lastProg = -1;
    int cancelled = 0;
    int failed = 0;
    char failmsg[400] = "";

    run->t0 = GetTickCount64();
    NowStr(now, sizeof(now));
    SwUpdateRunSimple(run->run_id, "running", "collect", 5, "", 0);
    snap = SwBuildSnapshot(run->case_id, fp, (int)sizeof(fp), &snapStr, &refs, &alias);
    if (!snap || !snapStr || !refs || !alias) {
        SwCopy(failmsg, sizeof(failmsg), "构建案件全景快照失败");
        failed = 1;
        goto done;
    }
    run->snapshot = snap;
    run->snapshot_str = snapStr;
    run->refs = refs;
    run->alias = alias;
    SwCopy(run->snapshot_fp, sizeof(run->snapshot_fp), fp);
    {
        cJSON* cs = cJSON_GetObjectItemCaseSensitive(snap, "case");
        if (!cs || !SwF(cs, "id")[0]) {
            SwCopy(failmsg, sizeof(failmsg), "案件不存在或无权访问");
            failed = 1;
            goto done;
        }
    }
    {
        const char* ps[5];
        ps[0] = snapStr; ps[1] = fp; ps[2] = run->model; ps[3] = now; ps[4] = run->run_id;
        DbRun("UPDATE swarm_runs SET snapshot_json=?,snapshot_fp=?,model=?,updated_at=?,stage='experts',progress=10 WHERE id=?", ps, 5);
    }
    /* 初始化专家占位记录并并发启动 */
    for (int i = 0; i < SW_EXPERT_N; i++) {
        SwExpertJob* ej = &run->experts[i];
        ej->run = run;
        ej->index = i;
        ej->def = &SW_EXPERTS[i];
        ej->output = NULL;
        ej->status[0] = 0; ej->error[0] = 0; ej->model[0] = 0; ej->ai_used = 0; ej->elapsed_ms = 0;
        NewId("swe", ej->row_id, sizeof(ej->row_id));
        SwInsertExpertPlaceholder(run, ej);
    }
    run->total_experts = SW_EXPERT_N;
    for (int i = 0; i < SW_EXPERT_N; i++) {
        hs[i] = CreateThread(NULL, 0, SwExpertThreadProc, &run->experts[i], 0, NULL);
        if (hs[i]) hi++;
    }
    if (hi == 0) {
        SwCopy(failmsg, sizeof(failmsg), "无法创建专家线程");
        failed = 1;
        goto done;
    }
    /* 等待所有专家线程完成（期间可取消） */
    for (;;) {
        int done = (int)InterlockedCompareExchange(&run->done_count, 0, 0);
        if (done >= hi) break;
        if (!cancelled && SwCancelGet(run->run_id)) {
            cancelled = 1;
            run->cancelled = 1;
            SwUpdateRunSimple(run->run_id, "cancelled", "cancelled", 10 + done * 78 / (hi > 0 ? hi : 1), "用户取消", 1);
        }
        {
            int prog = 10 + done * 78 / (hi > 0 ? hi : 1);
            if (prog != lastProg) {
                lastProg = prog;
                if (!cancelled) SwUpdateRunSimple(run->run_id, "running", "experts", prog, "", 0);
            }
        }
        Sleep(80);
    }
    for (int i = 0; i < SW_EXPERT_N; i++) {
        if (hs[i]) { WaitForSingleObject(hs[i], 120000); CloseHandle(hs[i]); hs[i] = NULL; }
    }
    if (cancelled || SwCancelGet(run->run_id)) {
        cancelled = 1;
        run->cancelled = 1;
        SwUpdateRunSimple(run->run_id, "cancelled", "cancelled", 10, "用户取消", 1);
        Audit(run->user, "SWARM_RUN", "case", run->case_id, "status=cancelled");
        goto done;
    }
    /* 深度模式：协调器 AI 交叉复核（可选加分项） */
    if (run->deep && run->ai_allowed) {
        SwUpdateRunSimple(run->run_id, "running", "cross-review", 89, "", 0);
        run->extra_expert = SwRunCoordinatorAi(run);
    }
    /* 协调器汇聚 */
    SwUpdateRunSimple(run->run_id, "running", "merge", 92, "", 0);
    result = SwCoordinatorBuild(run);
    if (!result) {
        SwCopy(failmsg, sizeof(failmsg), "协调器汇聚失败（内存不足或结果构建异常）");
        failed = 1;
        goto done;
    }
    elapsed = (int)(GetTickCount64() - run->t0);
    NowStr(now, sizeof(now));
    if (!SwPersistResult(run, result, elapsed)) {
        SwCopy(failmsg, sizeof(failmsg), "结果持久化失败");
        failed = 1;
        goto done;
    }
    {
        cJSON* summary = cJSON_GetObjectItemCaseSensitive(result, "summary");
        cJSON* counts = summary ? cJSON_GetObjectItemCaseSensitive(summary, "counts") : NULL;
        char detail[400];
        snprintf(detail, sizeof(detail), "run=%s mode=%s ai=%d findings=%d contradictions=%d gaps=%d actions=%d elapsed=%dms",
                 run->run_id, run->mode, SwJBool(result, "ai_used", 0) ? 1 : 0,
                 counts ? SwJInt(counts, "findings", 0) : 0, counts ? SwJInt(counts, "contradictions", 0) : 0,
                 counts ? SwJInt(counts, "gaps", 0) : 0, counts ? SwJInt(counts, "actions", 0) : 0, elapsed);
        Audit(run->user, "SWARM_RUN", "case", run->case_id, detail);
        SwCaseEvent(run->case_id, run->user, "蜂群研判", detail);
        SwUpsertProactiveState(run->case_id, run->snapshot_fp, run->run_id, run->snapshot_fp, now);
    }

done:
    if (failed) {
        SwUpdateRunSimple(run->run_id, "failed", "failed", 100, failmsg[0] ? failmsg : "研判失败", 1);
        {
            char det[400];
            snprintf(det, sizeof(det), "run=%s status=failed error=%s", run->run_id, failmsg);
            Audit(run->user, "SWARM_RUN", "case", run->case_id, det);
            SwCaseEvent(run->case_id, run->user, "蜂群研判失败", failmsg);
        }
    }
    if (result) cJSON_Delete(result);
    SwFreeRun(run);
    return 0;
}

/* 启动一次异步研判：返回 1 成功（run_id 输出），0 失败（err 输出） */
static int SwStartRun(const char* case_id, const char* mode, const char* focus, const char* trigger,
                      const char* quality, const char* user, const char* paramsJson,
                      char* runIdOut, int rcap, char* errOut, int ecap) {
    char run_id[96], now[32], model[80];
    char modeNorm[24];
    int aiConfigured = AiHasDeepSeek();
    int aiAllowed;
    int deep;
    SwRunJob* run;
    HANDLE h;
    if (runIdOut && rcap > 0) runIdOut[0] = 0;
    if (errOut && ecap > 0) errOut[0] = 0;
    if (!g_db) { if (errOut) snprintf(errOut, ecap, "数据库未就绪"); return 0; }
    if (!case_id || !case_id[0]) { if (errOut) snprintf(errOut, ecap, "缺少 case_id"); return 0; }
    SwCsInit();
    if (!mode || !mode[0]) mode = "standard";
    if (!SwStrcmpI(mode, "quick") || !SwStrcmpI(mode, "fast")) SwCopy(modeNorm, sizeof(modeNorm), "fast");
    else if (!SwStrcmpI(mode, "deep")) SwCopy(modeNorm, sizeof(modeNorm), "deep");
    else if (!SwStrcmpI(mode, "local")) SwCopy(modeNorm, sizeof(modeNorm), "local");
    else SwCopy(modeNorm, sizeof(modeNorm), "standard");
    aiAllowed = aiConfigured && strcmp(modeNorm, "fast") != 0 && strcmp(modeNorm, "local") != 0;
    deep = !strcmp(modeNorm, "deep");
    if (paramsJson && strstr(paramsJson, "\"no_ai\":true")) aiAllowed = 0;
    AiModelForRole("summary", model, (int)sizeof(model));
    NewId("swr", run_id, sizeof(run_id));
    NowStr(now, sizeof(now));
    {
        const char* ps[15];
        char aib[4] = "0";
        ps[0] = run_id; ps[1] = case_id; ps[2] = modeNorm; ps[3] = focus ? focus : "";
        ps[4] = trigger ? trigger : "manual"; ps[5] = quality ? quality : modeNorm;
        ps[6] = "queued"; ps[7] = "queued"; ps[8] = "0"; ps[9] = model; ps[10] = aib;
        ps[11] = paramsJson ? paramsJson : "{}"; ps[12] = (user && user[0]) ? user : "admin";
        ps[13] = now; ps[14] = now;
        if (!DbRun("INSERT INTO swarm_runs(id,case_id,mode,focus,trigger_type,quality,status,stage,progress,model,ai_used,"
                   "params_json,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15)) {
            if (errOut) snprintf(errOut, ecap, "创建研判任务失败");
            return 0;
        }
    }
    run = (SwRunJob*)calloc(1, sizeof(SwRunJob));
    if (!run) {
        SwUpdateRunSimple(run_id, "failed", "failed", 0, "内存不足", 1);
        if (errOut) snprintf(errOut, ecap, "内存不足");
        return 0;
    }
    SwCopy(run->run_id, sizeof(run->run_id), run_id);
    SwCopy(run->case_id, sizeof(run->case_id), case_id);
    SwCopy(run->mode, sizeof(run->mode), modeNorm);
    SwCopy(run->quality, sizeof(run->quality), quality && quality[0] ? quality : modeNorm);
    SwCopy(run->focus, sizeof(run->focus), focus ? focus : "");
    SwCopy(run->trigger, sizeof(run->trigger), trigger && trigger[0] ? trigger : "manual");
    SwCopy(run->user, sizeof(run->user), (user && user[0]) ? user : "admin");
    SwCopy(run->model, sizeof(run->model), model);
    run->ai_configured = aiConfigured;
    run->ai_allowed = aiAllowed;
    run->deep = deep;
    run->total_experts = SW_EXPERT_N;
    SwCancelRegister(run_id);
    h = CreateThread(NULL, 0, SwRunThreadProc, run, 0, NULL);
    if (!h) {
        SwUpdateRunSimple(run_id, "failed", "failed", 0, "无法创建研判线程", 1);
        SwCancelFree(run_id);
        free(run);
        if (errOut) snprintf(errOut, ecap, "无法创建研判线程");
        return 0;
    }
    CloseHandle(h);
    if (runIdOut && rcap > 0) SwCopy(runIdOut, rcap, run_id);
    return 1;
}

/* ================================================================== */
/* 动作实现：查询 / 编辑 / 反馈 / 转待办 / 删除 / 设置                 */
/* ================================================================== */

static cJSON* SwParseArrStr(const char* s) {
    cJSON* o = s ? cJSON_Parse(s) : NULL;
    if (o && cJSON_IsArray(o)) return o;
    if (o) cJSON_Delete(o);
    return cJSON_CreateArray();
}

static cJSON* SwParseObjStr(const char* s) {
    cJSON* o = s ? cJSON_Parse(s) : NULL;
    if (o && cJSON_IsObject(o)) return o;
    if (o) cJSON_Delete(o);
    return cJSON_CreateObject();
}

static char* SwResolveCaseId(const char* in) {
    char* cid;
    if (!in || !in[0]) return NULL;
    cid = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", (const char*[]){ in, in }, 2);
    if (cid && cid[0]) return cid;
    free(cid);
    return NULL;
}

/* 构建 get 响应用的 finding/gap 对象 */
static cJSON* SwRowToFinding(sqlite3_stmt* st, int isGap) {
    cJSON* o = cJSON_CreateObject();
    const char* id = (const char*)S.column_text(st, 0);
    const char* runId = (const char*)S.column_text(st, 1);
    const char* caseId = (const char*)S.column_text(st, 2);
    const char* srcExp = (const char*)S.column_text(st, 3);
    const char* expertsJson = (const char*)S.column_text(st, 4);
    const char* source = (const char*)S.column_text(st, 5);
    const char* category = (const char*)S.column_text(st, 6);
    const char* severity = (const char*)S.column_text(st, 7);
    const char* title = (const char*)S.column_text(st, 11);
    const char* detail = (const char*)S.column_text(st, 12);
    const char* refsJson = (const char*)S.column_text(st, 13);
    const char* invJson = (const char*)S.column_text(st, 14);
    const char* stypesJson = (const char*)S.column_text(st, 15);
    const char* suggestion = (const char*)S.column_text(st, 17);
    const char* status = (const char*)S.column_text(st, 18);
    const char* userNote = (const char*)S.column_text(st, 19);
    const char* edTitle = (const char*)S.column_text(st, 20);
    const char* edDetail = (const char*)S.column_text(st, 21);
    cJSON* refs;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", id ? id : "");
    cJSON_AddStringToObject(o, "run_id", runId ? runId : "");
    cJSON_AddStringToObject(o, "case_id", caseId ? caseId : "");
    cJSON_AddStringToObject(o, "source_expert", srcExp ? srcExp : "");
    {
        cJSON* ea = SwParseArrStr(expertsJson);
        cJSON_AddItemToObject(o, "experts", ea);
    }
    cJSON_AddStringToObject(o, "source", source ? source : "");
    cJSON_AddStringToObject(o, "category", category ? category : (isGap ? "gap" : "other"));
    cJSON_AddStringToObject(o, "severity", severity ? severity : "medium");
    {
        const char* cf = (const char*)S.column_text(st, 8);
        const char* sc = (const char*)S.column_text(st, 9);
        const char* vf = (const char*)S.column_text(st, 10);
        cJSON_AddNumberToObject(o, "confidence", cf ? atof(cf) : 0);
        cJSON_AddNumberToObject(o, "score", sc ? atof(sc) : 0);
        cJSON_AddNumberToObject(o, "verifiability", vf ? atof(vf) : 1);
    }
    cJSON_AddStringToObject(o, "original_title", title ? title : "");
    cJSON_AddStringToObject(o, "title", (edTitle && edTitle[0]) ? edTitle : (title ? title : ""));
    cJSON_AddStringToObject(o, "detail", (edDetail && edDetail[0]) ? edDetail : (detail ? detail : ""));
    cJSON_AddStringToObject(o, "edited_title", edTitle ? edTitle : "");
    cJSON_AddStringToObject(o, "edited_detail", edDetail ? edDetail : "");
    refs = SwParseArrStr(refsJson);
    cJSON_AddItemToObject(o, "evidence_refs", cJSON_Duplicate(refs, 1));
    if (isGap) cJSON_AddItemToObject(o, "refs", refs); else cJSON_Delete(refs);
    cJSON_AddItemToObject(o, "invalid_refs", SwParseArrStr(invJson));
    cJSON_AddItemToObject(o, "source_types", SwParseArrStr(stypesJson));
    cJSON_AddBoolToObject(o, "inferred", S.column_int(st, 16) ? 1 : 0);
    cJSON_AddStringToObject(o, "suggestion", suggestion ? suggestion : "");
    cJSON_AddStringToObject(o, "status", status ? status : "active");
    cJSON_AddStringToObject(o, "user_note", userNote ? userNote : "");
    cJSON_AddNumberToObject(o, "rank", S.column_int(st, 22));
    cJSON_AddStringToObject(o, "created_at", S.column_text(st, 23) ? (const char*)S.column_text(st, 23) : "");
    cJSON_AddStringToObject(o, "updated_at", S.column_text(st, 24) ? (const char*)S.column_text(st, 24) : "");
    return o;
}

static cJSON* SwRowToAction(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", S.column_text(st, 0) ? (const char*)S.column_text(st, 0) : "");
    cJSON_AddStringToObject(o, "source_expert", S.column_text(st, 1) ? (const char*)S.column_text(st, 1) : "");
    cJSON_AddStringToObject(o, "action", S.column_text(st, 2) ? (const char*)S.column_text(st, 2) : "");
    cJSON_AddStringToObject(o, "reason", S.column_text(st, 3) ? (const char*)S.column_text(st, 3) : "");
    cJSON_AddNumberToObject(o, "priority", S.column_int(st, 4));
    cJSON_AddNumberToObject(o, "score", atof(S.column_text(st, 5) ? (const char*)S.column_text(st, 5) : "0"));
    cJSON_AddItemToObject(o, "related_ids", SwParseArrStr((const char*)S.column_text(st, 6)));
    cJSON_AddItemToObject(o, "verify_steps", SwParseArrStr((const char*)S.column_text(st, 7)));
    cJSON_AddStringToObject(o, "status", S.column_text(st, 8) ? (const char*)S.column_text(st, 8) : "pending");
    cJSON_AddBoolToObject(o, "selected", S.column_int(st, 9) ? 1 : 0);
    cJSON_AddStringToObject(o, "todo_id", S.column_text(st, 10) ? (const char*)S.column_text(st, 10) : "");
    cJSON_AddStringToObject(o, "user_note", S.column_text(st, 11) ? (const char*)S.column_text(st, 11) : "");
    cJSON_AddNumberToObject(o, "seq", S.column_int(st, 12));
    cJSON_AddStringToObject(o, "created_at", S.column_text(st, 13) ? (const char*)S.column_text(st, 13) : "");
    cJSON_AddStringToObject(o, "updated_at", S.column_text(st, 14) ? (const char*)S.column_text(st, 14) : "");
    return o;
}

/* 查询 run 基础信息对象（malloc JSON，失败 NULL） */
static cJSON* SwGetRunRow(const char* run_id, int* found) {
    cJSON* row = NULL;
    sqlite3_stmt* st = NULL;
    if (found) *found = 0;
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(mode,''),COALESCE(focus,''),COALESCE(trigger_type,''),"
            "COALESCE(quality,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(model,''),"
            "COALESCE(ai_used,0),COALESCE(elapsed_ms,0),COALESCE(error,''),COALESCE(params_json,'{}'),"
            "COALESCE(snapshot_fp,''),COALESCE(summary_json,'{}'),COALESCE(result_json,''),COALESCE(path_log_json,'[]'),"
            "COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(started_at,''),COALESCE(finished_at,''),"
            "COALESCE(updated_at,'') FROM swarm_runs WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            row = cJSON_CreateObject();
            if (row) {
                cJSON_AddStringToObject(row, "id", (const char*)S.column_text(st, 0));
                cJSON_AddStringToObject(row, "case_id", (const char*)S.column_text(st, 1));
                cJSON_AddStringToObject(row, "mode", (const char*)S.column_text(st, 2));
                cJSON_AddStringToObject(row, "focus", (const char*)S.column_text(st, 3));
                cJSON_AddStringToObject(row, "trigger", (const char*)S.column_text(st, 4));
                cJSON_AddStringToObject(row, "quality", (const char*)S.column_text(st, 5));
                cJSON_AddStringToObject(row, "status", (const char*)S.column_text(st, 6));
                cJSON_AddStringToObject(row, "stage", (const char*)S.column_text(st, 7));
                cJSON_AddNumberToObject(row, "progress", S.column_int(st, 8));
                cJSON_AddStringToObject(row, "model", (const char*)S.column_text(st, 9));
                cJSON_AddBoolToObject(row, "ai_used", S.column_int(st, 10) ? 1 : 0);
                cJSON_AddNumberToObject(row, "elapsed_ms", S.column_int(st, 11));
                cJSON_AddStringToObject(row, "error", (const char*)S.column_text(st, 12));
                cJSON_AddItemToObject(row, "params", SwParseObjStr((const char*)S.column_text(st, 13)));
                cJSON_AddStringToObject(row, "snapshot_fp", (const char*)S.column_text(st, 14));
                cJSON_AddItemToObject(row, "summary", SwParseObjStr((const char*)S.column_text(st, 15)));
                cJSON_AddStringToObject(row, "result_json", (const char*)S.column_text(st, 16));
                cJSON_AddStringToObject(row, "path_log_json", (const char*)S.column_text(st, 17));
                cJSON_AddStringToObject(row, "created_by", (const char*)S.column_text(st, 18));
                cJSON_AddStringToObject(row, "created_at", (const char*)S.column_text(st, 19));
                cJSON_AddStringToObject(row, "started_at", (const char*)S.column_text(st, 20));
                cJSON_AddStringToObject(row, "finished_at", (const char*)S.column_text(st, 21));
                cJSON_AddStringToObject(row, "updated_at", (const char*)S.column_text(st, 22));
                if (found) *found = 1;
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    return row;
}

static cJSON* SwLoadExpertsForRun(const char* run_id) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!g_db || !arr) return arr;
    DbLock();
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(expert_key,''),COALESCE(expert_name,''),COALESCE(status,''),COALESCE(ai_used,0),"
            "COALESCE(model,''),COALESCE(elapsed_ms,0),COALESCE(error,''),COALESCE(output_json,'{}'),"
            "COALESCE(input_summary,'{}'),COALESCE(seq,0) FROM swarm_experts WHERE run_id=? ORDER BY seq, rowid",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* out = cJSON_Parse((const char*)S.column_text(st, 7));
            if (!out || !cJSON_IsObject(out)) { if (out) cJSON_Delete(out); out = cJSON_CreateObject(); }
            SwSetStr(out, "expert_key", (const char*)S.column_text(st, 0));
            SwSetStr(out, "expert_name", (const char*)S.column_text(st, 1));
            SwSetStr(out, "status", (const char*)S.column_text(st, 2));
            SwSetBool(out, "ai_used", S.column_int(st, 3) ? 1 : 0);
            SwSetStr(out, "model", (const char*)S.column_text(st, 4));
            SwSetNum(out, "elapsed_ms", (double)S.column_int(st, 5));
            SwSetStr(out, "error", (const char*)S.column_text(st, 6));
            cJSON_DeleteItemFromObjectCaseSensitive(out, "ai_raw"); /* 原始模型输出保留在 DB，不随列表/详情回传以控制体积 */
            if (!cJSON_GetObjectItemCaseSensitive(out, "input_summary")) {
                cJSON* ins = cJSON_Parse((const char*)S.column_text(st, 8));
                if (ins && cJSON_IsObject(ins)) cJSON_AddItemToObject(out, "input_summary", ins);
                else { if (ins) cJSON_Delete(ins); cJSON_AddItemToObject(out, "input_summary", cJSON_CreateObject()); }
            }
            cJSON_AddItemToArray(arr, out);
        }
        S.finalize(st);
    }
    DbUnlock();
    return arr;
}

static void SwWantAdd(cJSON* wanted, const char* id) {
    if (!id || !id[0] || !wanted) return;
    if (!cJSON_GetObjectItemCaseSensitive(wanted, id)) cJSON_AddBoolToObject(wanted, id, 1);
}
static void SwWantFromArr(cJSON* wanted, cJSON* arr, const char* field) {
    cJSON* it;
    if (!wanted || !arr || !field) return;
    cJSON_ArrayForEach(it, arr) {
        cJSON* a = cJSON_GetObjectItemCaseSensitive(it, field);
        cJSON* s;
        if (a && cJSON_IsArray(a)) cJSON_ArrayForEach(s, a) if (cJSON_IsString(s) && s->valuestring) SwWantAdd(wanted, s->valuestring);
    }
}
static void SwWantFromField(cJSON* wanted, cJSON* arr) {
    cJSON* it;
    if (!wanted || !arr) return;
    cJSON_ArrayForEach(it, arr) {
        cJSON* s = cJSON_GetObjectItemCaseSensitive(it, "ref");
        if (s && cJSON_IsString(s) && s->valuestring) SwWantAdd(wanted, s->valuestring);
    }
}

/* 查询 run 对应 findings/gaps/actions/feedback 并与 result_json 组装完整视图 */
static char* SwSwarmGetJson(const char* run_id) {
    int found = 0;
    cJSON* row = SwGetRunRow(run_id, &found);
    cJSON* resp = NULL;
    cJSON* result = NULL;
    cJSON* findings = NULL, *gaps = NULL, *contradictions = NULL, *actions = NULL, *feedback = NULL;
    sqlite3_stmt* st = NULL;
    if (!found || !row) {
        if (row) cJSON_Delete(row);
        return SwFail("研判记录不存在");
    }
    result = SwParseObjStr(SwJStr(row, "result_json"));
    findings = cJSON_CreateArray();
    gaps = cJSON_CreateArray();
    contradictions = cJSON_CreateArray();
    actions = cJSON_CreateArray();
    feedback = cJSON_CreateArray();
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,COALESCE(run_id,''),COALESCE(case_id,''),COALESCE(source_expert,''),COALESCE(experts_json,'[]'),"
            "COALESCE(source,''),COALESCE(category,''),COALESCE(severity,'medium'),COALESCE(confidence,0),COALESCE(score,0),"
            "COALESCE(verifiability,1),COALESCE(title,''),COALESCE(detail,''),COALESCE(evidence_refs_json,'[]'),"
            "COALESCE(invalid_refs_json,'[]'),COALESCE(source_types_json,'[]'),COALESCE(inferred,0),COALESCE(suggestion,''),"
            "COALESCE(status,'active'),COALESCE(user_note,''),COALESCE(edited_title,''),COALESCE(edited_detail,''),"
            "COALESCE(rank,0),COALESCE(created_at,''),COALESCE(updated_at,'') "
            "FROM swarm_findings WHERE run_id=? ORDER BY rank, rowid", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            int isGap = !strcmp(S.column_text(st, 6) ? (const char*)S.column_text(st, 6) : "", "gap");
            cJSON* f = SwRowToFinding(st, isGap);
            if (!f) continue;
            if (isGap) cJSON_AddItemToArray(gaps, f);
            else {
                if (!strcmp(SwJStr(f, "category"), "contradiction")) cJSON_AddItemToArray(contradictions, cJSON_Duplicate(f, 1));
                cJSON_AddItemToArray(findings, f);
            }
        }
        S.finalize(st);
    }
    st = NULL;
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,COALESCE(source_expert,''),COALESCE(action,''),COALESCE(reason,''),COALESCE(priority,3),"
            "COALESCE(score,0),COALESCE(related_ids_json,'[]'),COALESCE(verify_steps_json,'[]'),COALESCE(status,'pending'),"
            "COALESCE(selected,1),COALESCE(todo_id,''),COALESCE(user_note,''),COALESCE(seq,0),COALESCE(created_at,''),"
            "COALESCE(updated_at,'') FROM swarm_actions WHERE run_id=? ORDER BY seq, rowid", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* a = SwRowToAction(st);
            if (a) cJSON_AddItemToArray(actions, a);
        }
        S.finalize(st);
    }
    st = NULL;
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(target_type,''),COALESCE(target_id,''),COALESCE(verdict,''),"
            "COALESCE(note,''),COALESCE(actor,''),COALESCE(created_at,'') FROM swarm_feedback "
            "WHERE run_id=? ORDER BY created_at, rowid", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, run_id ? run_id : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* fb = cJSON_CreateObject();
            cJSON_AddStringToObject(fb, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(fb, "target_type", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(fb, "target_id", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(fb, "verdict", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(fb, "note", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(fb, "actor", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(fb, "created_at", (const char*)S.column_text(st, 6));
            cJSON_AddItemToArray(feedback, fb);
        }
        S.finalize(st);
    }
    DbUnlock();

    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "run_id", run_id);
    {
        cJSON* run = cJSON_Duplicate(row, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(run, "result_json");
        cJSON_DeleteItemFromObjectCaseSensitive(run, "path_log_json");
        cJSON_AddNumberToObject(run, "counts_total", cJSON_GetArraySize(findings) + cJSON_GetArraySize(gaps));
        cJSON_AddItemToObject(resp, "run", run);
    }
    cJSON_AddStringToObject(resp, "case_id", SwJStr(row, "case_id"));
    cJSON_AddStringToObject(resp, "status", SwJStr(row, "status"));
    cJSON_AddStringToObject(resp, "stage", SwJStr(row, "stage"));
    cJSON_AddNumberToObject(resp, "progress", SwJInt(row, "progress", 0));
    cJSON_AddStringToObject(resp, "error", SwJStr(row, "error"));
    cJSON_AddStringToObject(resp, "mode", SwJStr(row, "mode"));
    cJSON_AddStringToObject(resp, "focus", SwJStr(row, "focus"));
    cJSON_AddStringToObject(resp, "trigger", SwJStr(row, "trigger"));
    cJSON_AddStringToObject(resp, "model", SwJStr(row, "model"));
    cJSON_AddBoolToObject(resp, "ai_used", SwJBool(row, "ai_used", 0));
    cJSON_AddStringToObject(resp, "ai_note", SwJStr(result, "ai_note"));
    cJSON_AddNumberToObject(resp, "elapsed_ms", SwJInt(row, "elapsed_ms", 0));
    cJSON_AddStringToObject(resp, "created_by", SwJStr(row, "created_by"));
    cJSON_AddStringToObject(resp, "created_at", SwJStr(row, "created_at"));
    cJSON_AddStringToObject(resp, "started_at", SwJStr(row, "started_at"));
    cJSON_AddStringToObject(resp, "finished_at", SwJStr(row, "finished_at"));
    cJSON_AddStringToObject(resp, "generated_at", SwJStr(result, "generated_at"));
    /* 摘要优先取 result，否则取 summary_json */
    {
        cJSON* sm = cJSON_GetObjectItemCaseSensitive(result, "summary");
        if (sm && cJSON_IsObject(sm)) cJSON_AddItemToObject(resp, "summary", cJSON_Duplicate(sm, 1));
        else {
            cJSON* rowSum = cJSON_GetObjectItemCaseSensitive(row, "summary");
            cJSON_AddItemToObject(resp, "summary", rowSum ? cJSON_Duplicate(rowSum, 1) : cJSON_CreateObject());
        }
    }
    cJSON_AddItemToObject(resp, "findings", findings);
    cJSON_AddItemToObject(resp, "contradictions", contradictions);
    cJSON_AddItemToObject(resp, "gaps", gaps);
    cJSON_AddItemToObject(resp, "next_actions", actions);
    cJSON_AddItemToObject(resp, "feedback", feedback);
    {
        const char* keys[] = { "hypotheses","breakthroughs","questions","ref_index","timeline_viz","relation_viz","snapshot_meta" };
        for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(result, keys[i]);
            if (v) cJSON_AddItemToObject(resp, keys[i], cJSON_Duplicate(v, 1));
            else if (!strcmp(keys[i], "hypotheses") || !strcmp(keys[i], "breakthroughs") || !strcmp(keys[i], "questions") || !strcmp(keys[i], "timeline_viz"))
                cJSON_AddItemToObject(resp, keys[i], cJSON_CreateArray());
            else cJSON_AddItemToObject(resp, keys[i], cJSON_CreateObject());
        }
    }
    {
        cJSON* pl = cJSON_GetObjectItemCaseSensitive(result, "path_log");
        cJSON* plRow = cJSON_Parse(SwJStr(row, "path_log_json"));
        if (pl && cJSON_IsArray(pl)) cJSON_AddItemToObject(resp, "path_log", cJSON_Duplicate(pl, 1));
        else if (plRow && cJSON_IsArray(plRow)) cJSON_AddItemToObject(resp, "path_log", cJSON_Duplicate(plRow, 1));
        else cJSON_AddItemToObject(resp, "path_log", cJSON_CreateArray());
        if (plRow) cJSON_Delete(plRow);
    }
    {
        cJSON* dis = cJSON_GetObjectItemCaseSensitive(result, "disclaimers");
        cJSON* sm = cJSON_GetObjectItemCaseSensitive(resp, "summary");
        cJSON* d2 = (dis && cJSON_IsArray(dis)) ? dis : (sm ? cJSON_GetObjectItemCaseSensitive(sm, "disclaimers") : NULL);
        cJSON_AddItemToObject(resp, "disclaimers", d2 ? cJSON_Duplicate(d2, 1) : cJSON_CreateArray());
    }
    cJSON_AddItemToObject(resp, "experts", SwLoadExpertsForRun(run_id));
    /* 仅回传被引用到的 ref_index 条目（控制响应体积，鸿蒙宿主桥对超大返回敏感） */
    {
        cJSON* wanted = cJSON_CreateObject();
        cJSON* fullRefs = cJSON_GetObjectItemCaseSensitive(resp, "ref_index");
        SwWantFromArr(wanted, findings, "evidence_refs");
        SwWantFromArr(wanted, contradictions, "evidence_refs");
        SwWantFromArr(wanted, gaps, "evidence_refs");
        SwWantFromArr(wanted, gaps, "refs");
        SwWantFromArr(wanted, actions, "related_ids");
        SwWantFromArr(wanted, cJSON_GetObjectItemCaseSensitive(resp, "hypotheses"), "support_refs");
        SwWantFromArr(wanted, cJSON_GetObjectItemCaseSensitive(resp, "hypotheses"), "refute_refs");
        SwWantFromArr(wanted, cJSON_GetObjectItemCaseSensitive(resp, "breakthroughs"), "refs");
        SwWantFromField(wanted, cJSON_GetObjectItemCaseSensitive(resp, "timeline_viz"));
        if (fullRefs && cJSON_IsObject(fullRefs) && wanted) {
            cJSON* filt = cJSON_CreateObject();
            cJSON* w;
            cJSON_ArrayForEach(w, wanted) {
                if (w->string) {
                    cJSON* item = cJSON_GetObjectItemCaseSensitive(fullRefs, w->string);
                    if (item) cJSON_AddItemToObject(filt, w->string, cJSON_Duplicate(item, 1));
                }
            }
            cJSON_ReplaceItemInObjectCaseSensitive(resp, "ref_index", filt);
        }
        if (wanted) cJSON_Delete(wanted);
    }
    cJSON_Delete(result);
    cJSON_Delete(row);
    return SwPrint(resp);
}

static char* SwSwarmListJson(const char* case_id, int limit) {
    cJSON* resp = cJSON_CreateObject();
    cJSON* runs = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char lim[32];
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;
    snprintf(lim, sizeof(lim), "%d", limit);
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(case_id,''),COALESCE(mode,''),COALESCE(focus,''),COALESCE(trigger_type,''),"
            "COALESCE(quality,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(model,''),"
            "COALESCE(ai_used,0),COALESCE(elapsed_ms,0),COALESCE(error,''),COALESCE(summary_json,'{}'),"
            "COALESCE(created_by,''),COALESCE(created_at,''),COALESCE(finished_at,''),COALESCE(snapshot_fp,'') "
            "FROM swarm_runs WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, lim, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON* sum = SwParseObjStr((const char*)S.column_text(st, 13));
            cJSON* counts = cJSON_GetObjectItemCaseSensitive(sum, "counts");
            cJSON* top = cJSON_GetObjectItemCaseSensitive(sum, "top_findings");
            cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0));
            cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 1));
            cJSON_AddStringToObject(o, "mode", (const char*)S.column_text(st, 2));
            cJSON_AddStringToObject(o, "focus", (const char*)S.column_text(st, 3));
            cJSON_AddStringToObject(o, "trigger", (const char*)S.column_text(st, 4));
            cJSON_AddStringToObject(o, "quality", (const char*)S.column_text(st, 5));
            cJSON_AddStringToObject(o, "status", (const char*)S.column_text(st, 6));
            cJSON_AddStringToObject(o, "stage", (const char*)S.column_text(st, 7));
            cJSON_AddNumberToObject(o, "progress", S.column_int(st, 8));
            cJSON_AddStringToObject(o, "model", (const char*)S.column_text(st, 9));
            cJSON_AddBoolToObject(o, "ai_used", S.column_int(st, 10) ? 1 : 0);
            cJSON_AddNumberToObject(o, "elapsed_ms", S.column_int(st, 11));
            cJSON_AddStringToObject(o, "error", (const char*)S.column_text(st, 12));
            cJSON_AddStringToObject(o, "headline", SwJStr(sum, "headline"));
            cJSON_AddStringToObject(o, "overview", SwJStr(sum, "overview"));
            cJSON_AddStringToObject(o, "risk_level", SwJStr(sum, "risk_level"));
            cJSON_AddStringToObject(o, "ai_note", SwJStr(sum, "ai_note"));
            cJSON_AddItemToObject(o, "counts", counts ? cJSON_Duplicate(counts, 1) : cJSON_CreateObject());
            cJSON_AddItemToObject(o, "top_findings", top ? cJSON_Duplicate(top, 1) : cJSON_CreateArray());
            cJSON_AddStringToObject(o, "created_by", (const char*)S.column_text(st, 14));
            cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 15));
            cJSON_AddStringToObject(o, "finished_at", (const char*)S.column_text(st, 16));
            cJSON_AddStringToObject(o, "snapshot_fp", (const char*)S.column_text(st, 17));
            cJSON_Delete(sum);
            cJSON_AddItemToArray(runs, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", case_id ? case_id : "");
    cJSON_AddItemToObject(resp, "runs", runs);
    cJSON_AddNumberToObject(resp, "count", cJSON_GetArraySize(runs));
    return SwPrint(resp);
}

static char* SwSwarmStatusJson(const char* run_id) {
    int found = 0;
    cJSON* row = SwGetRunRow(run_id, &found);
    cJSON* resp;
    if (!found || !row) { if (row) cJSON_Delete(row); return SwFail("研判任务不存在"); }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "run_id", SwJStr(row, "id"));
    cJSON_AddStringToObject(resp, "case_id", SwJStr(row, "case_id"));
    cJSON_AddStringToObject(resp, "status", SwJStr(row, "status"));
    cJSON_AddStringToObject(resp, "stage", SwJStr(row, "stage"));
    cJSON_AddNumberToObject(resp, "progress", SwJInt(row, "progress", 0));
    cJSON_AddStringToObject(resp, "error", SwJStr(row, "error"));
    cJSON_AddNumberToObject(resp, "elapsed_ms", SwJInt(row, "elapsed_ms", 0));
    cJSON_AddStringToObject(resp, "mode", SwJStr(row, "mode"));
    cJSON_AddStringToObject(resp, "focus", SwJStr(row, "focus"));
    cJSON_AddBoolToObject(resp, "ai_used", SwJBool(row, "ai_used", 0));
    {
        cJSON* exps = SwLoadExpertsForRun(run_id);
        cJSON* outE = cJSON_CreateArray();
        cJSON* e;
        cJSON_ArrayForEach(e, exps) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "expert_key", SwJStr(e, "expert_key"));
            cJSON_AddStringToObject(o, "expert_name", SwJStr(e, "expert_name"));
            cJSON_AddStringToObject(o, "status", SwJStr(e, "status"));
            cJSON_AddBoolToObject(o, "ai_used", SwJBool(e, "ai_used", 0));
            cJSON_AddStringToObject(o, "model", SwJStr(e, "model"));
            cJSON_AddNumberToObject(o, "elapsed_ms", SwJNum(e, "elapsed_ms", 0));
            cJSON_AddStringToObject(o, "error", SwJStr(e, "error"));
            cJSON_AddStringToObject(o, "ai_note", SwJStr(e, "ai_note"));
            cJSON_AddItemToArray(outE, o);
        }
        cJSON_Delete(exps);
        cJSON_AddItemToObject(resp, "experts", outE);
    }
    cJSON_Delete(row);
    return SwPrint(resp);
}

/* ---------- update ---------- */
static char* SwSwarmUpdateJson(cJSON* args) {
    const char* run_id = SwJStr(args, "run_id");
    const char* kind = SwJStr(args, "target_type");
    const char* id = SwJStr(args, "id");
    char now[32];
    if (!run_id[0]) run_id = SwJStr(args, "id_run");
    if (!kind[0]) kind = SwJStr(args, "kind");
    if (!kind[0]) kind = "finding";
    if (!id[0]) { id = SwJStr(args, "finding_id"); if (!id[0]) id = SwJStr(args, "action_id"); }
    if (!run_id[0]) return SwFail("缺少 run_id");
    if (!id[0]) return SwFail("缺少记录 id");
    NowStr(now, sizeof(now));
    if (!strcmp(kind, "finding")) {
        int exists = DbInt("SELECT COUNT(*) FROM swarm_findings WHERE id=? AND run_id=?", (const char*[]){ id, run_id }, 2);
        if (!exists) return SwFail("研判发现不存在");
        if (cJSON_HasObjectItem(args, "status")) {
            const char* st = SwJStr(args, "status");
            char norm[24];
            if (!strcmp(st, "adopt") || !strcmp(st, "adopted") || !strcmp(st, "confirmed")) SwCopy(norm, sizeof(norm), "confirmed");
            else if (!strcmp(st, "reject") || !strcmp(st, "rejected")) SwCopy(norm, sizeof(norm), "rejected");
            else if (!strcmp(st, "active") || !strcmp(st, "pending") || !strcmp(st, "open")) SwCopy(norm, sizeof(norm), "active");
            else return SwFail("status 仅支持 active/confirmed/rejected");
            DbRun("UPDATE swarm_findings SET status=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ norm, now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "title")) {
            DbRun("UPDATE swarm_findings SET edited_title=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "title"), now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "detail")) {
            DbRun("UPDATE swarm_findings SET edited_detail=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "detail"), now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "suggestion")) {
            DbRun("UPDATE swarm_findings SET suggestion=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "suggestion"), now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "note")) {
            DbRun("UPDATE swarm_findings SET user_note=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "note"), now, id, run_id }, 4);
        }
        Audit(SwJStr(args, "actor")[0] ? SwJStr(args, "actor") : "api", "SWARM_UPDATE", "swarm_finding", id, run_id);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "kind", "finding");
            cJSON_AddStringToObject(o, "id", id);
            cJSON_AddStringToObject(o, "run_id", run_id);
            cJSON_AddStringToObject(o, "message", "发现已更新");
            return SwPrint(o);
        }
    }
    if (!strcmp(kind, "action")) {
        int exists = DbInt("SELECT COUNT(*) FROM swarm_actions WHERE id=? AND run_id=?", (const char*[]){ id, run_id }, 2);
        if (!exists) return SwFail("行动项不存在");
        if (cJSON_HasObjectItem(args, "status")) {
            const char* st = SwJStr(args, "status");
            if (strcmp(st, "pending") && strcmp(st, "doing") && strcmp(st, "done") && strcmp(st, "blocked") &&
                strcmp(st, "selected") && strcmp(st, "skipped") && strcmp(st, "converted"))
                return SwFail("action status 仅支持 pending/doing/done/blocked/selected/skipped/converted");
            DbRun("UPDATE swarm_actions SET status=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ st, now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "selected")) {
            int sel = SwJBool(args, "selected", 1) ? 1 : 0;
            DbRun("UPDATE swarm_actions SET selected=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ sel ? "1" : "0", now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "action")) {
            DbRun("UPDATE swarm_actions SET action=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "action"), now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "reason")) {
            DbRun("UPDATE swarm_actions SET reason=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "reason"), now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "priority")) {
            int pr = SwJInt(args, "priority", 3);
            char pb[8];
            if (pr < 1) pr = 1;
            if (pr > 5) pr = 5;
            snprintf(pb, sizeof(pb), "%d", pr);
            DbRun("UPDATE swarm_actions SET priority=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ pb, now, id, run_id }, 4);
        }
        if (cJSON_HasObjectItem(args, "note")) {
            DbRun("UPDATE swarm_actions SET user_note=?, updated_at=? WHERE id=? AND run_id=?", (const char*[]){ SwJStr(args, "note"), now, id, run_id }, 4);
        }
        Audit(SwJStr(args, "actor")[0] ? SwJStr(args, "actor") : "api", "SWARM_UPDATE", "swarm_action", id, run_id);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "kind", "action");
            cJSON_AddStringToObject(o, "id", id);
            cJSON_AddStringToObject(o, "run_id", run_id);
            cJSON_AddStringToObject(o, "message", "行动项已更新");
            return SwPrint(o);
        }
    }
    return SwFail("target_type 仅支持 finding/action");
}

/* ---------- delete ---------- */
static char* SwSwarmDeleteJson(const char* run_id, const char* actor) {
    char* caseId;
    if (!run_id || !run_id[0]) return SwFail("缺少 run_id");
    caseId = DbScalar2("SELECT COALESCE(case_id,'') FROM swarm_runs WHERE id=?", run_id, NULL);
    if (!caseId || !caseId[0]) { free(caseId); return SwFail("研判记录不存在"); }
    DbRun("DELETE FROM swarm_feedback WHERE run_id=?", (const char*[]){ run_id }, 1);
    DbRun("DELETE FROM swarm_actions WHERE run_id=?", (const char*[]){ run_id }, 1);
    DbRun("DELETE FROM swarm_findings WHERE run_id=?", (const char*[]){ run_id }, 1);
    DbRun("DELETE FROM swarm_experts WHERE run_id=?", (const char*[]){ run_id }, 1);
    {
        int ch = 0;
        if (!DbRunEx("DELETE FROM swarm_runs WHERE id=?", (const char*[]){ run_id }, 1, &ch) || ch <= 0) {
            free(caseId);
            return SwFail("删除研判记录失败");
        }
    }
    Audit(actor && actor[0] ? actor : "api", "SWARM_DELETE", "swarm_run", run_id, caseId);
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "deleted", "1");
        cJSON_AddStringToObject(o, "run_id", run_id);
        cJSON_AddStringToObject(o, "case_id", caseId);
        free(caseId);
        return SwPrint(o);
    }
}

/* ---------- apply_actions ---------- */
static char* SwSwarmApplyActionsJson(cJSON* args, const char* actor) {
    const char* run_id = SwJStr(args, "run_id");
    if (!run_id[0]) return SwFail("缺少 run_id");
    {
        int exists = DbInt("SELECT COUNT(*) FROM swarm_runs WHERE id=?", (const char*[]){ run_id }, 1);
        if (!exists) return SwFail("研判记录不存在");
    }
    HarnessEnsureTables();
    {
        cJSON* resp = cJSON_CreateObject();
        cJSON* created = cJSON_CreateArray();
        cJSON* skipped = cJSON_CreateArray();
        char now[32];
        char caseId[160] = "";
        int updated = 0;
        cJSON* items = cJSON_GetObjectItemCaseSensitive(args, "items");
        cJSON* ids = cJSON_GetObjectItemCaseSensitive(args, "ids");
        int updateExisting = SwJBool(args, "update_existing", 0);
        /* 取案件 id 与候选行动 */
        {
            char* cid = DbScalar2("SELECT COALESCE(case_id,'') FROM swarm_runs WHERE id=?", run_id, NULL);
            if (cid) { SwCopy(caseId, sizeof(caseId), cid); free(cid); }
        }
        NowStr(now, sizeof(now));
        /* 收集待处理 action id 列表 */
        cJSON* want = cJSON_CreateArray();
        cJSON* ov = cJSON_CreateObject(); /* id -> {action,reason,priority} 覆盖 */
        if (items && cJSON_IsArray(items)) {
            cJSON* it;
            cJSON_ArrayForEach(it, items) {
                const char* aid = SwJStr(it, "id");
                if (!aid[0]) aid = SwJStr(it, "action_id");
                if (!aid[0]) continue;
                cJSON_AddItemToArray(want, cJSON_CreateString(aid));
                {
                    cJSON* o = cJSON_CreateObject();
                    if (cJSON_HasObjectItem(it, "action")) cJSON_AddStringToObject(o, "action", SwJStr(it, "action"));
                    if (cJSON_HasObjectItem(it, "reason")) cJSON_AddStringToObject(o, "reason", SwJStr(it, "reason"));
                    if (cJSON_HasObjectItem(it, "priority")) cJSON_AddNumberToObject(o, "priority", SwJInt(it, "priority", 3));
                    cJSON_AddItemToObject(ov, aid, o);
                }
            }
        } else if (ids && cJSON_IsArray(ids)) {
            cJSON* it;
            cJSON_ArrayForEach(it, ids) {
                if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) cJSON_AddItemToArray(want, cJSON_CreateString(it->valuestring));
            }
        } else {
            sqlite3_stmt* st = NULL;
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id FROM swarm_actions WHERE run_id=? AND selected=1 AND COALESCE(todo_id,'')='' AND status NOT IN ('skipped','converted') ORDER BY seq, rowid", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, run_id, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    const char* aid = (const char*)S.column_text(st, 0);
                    if (aid && aid[0]) cJSON_AddItemToArray(want, cJSON_CreateString(aid));
                }
                S.finalize(st);
            }
            DbUnlock();
        }
        {
            cJSON* wid;
            cJSON_ArrayForEach(wid, want) {
                const char* aid = cJSON_IsString(wid) ? wid->valuestring : "";
                char actionTitle[520] = "", reason[520] = "", meta[1024];
                char priorityB[16] = "3";
                char todoId[96];
                int pr = 3;
                sqlite3_stmt* st = NULL;
                int found = 0;
                char oldTodo[128] = "";
                if (!aid[0]) continue;
                DbLock();
                if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(action,''),COALESCE(reason,''),COALESCE(priority,3),COALESCE(todo_id,''),COALESCE(related_ids_json,'[]'),COALESCE(verify_steps_json,'[]') FROM swarm_actions WHERE id=? AND run_id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
                    S.bind_text(st, 2, run_id, -1, SQLITE_TRANSIENT);
                    if (S.step(st) == SQLITE_ROW) {
                        SwCopy(actionTitle, sizeof(actionTitle), (const char*)S.column_text(st, 0));
                        SwCopy(reason, sizeof(reason), (const char*)S.column_text(st, 1));
                        pr = S.column_int(st, 2);
                        SwCopy(oldTodo, sizeof(oldTodo), (const char*)S.column_text(st, 3));
                        /* meta_json 组装 */
                        {
                            cJSON* m = cJSON_CreateObject();
                            cJSON* rel = SwParseArrStr((const char*)S.column_text(st, 4));
                            cJSON* vs = SwParseArrStr((const char*)S.column_text(st, 5));
                            cJSON_AddStringToObject(m, "source", "swarm");
                            cJSON_AddStringToObject(m, "swarm_run_id", run_id);
                            cJSON_AddStringToObject(m, "swarm_action_id", aid);
                            cJSON_AddStringToObject(m, "reason", reason);
                            cJSON_AddItemToObject(m, "related_ids", rel);
                            cJSON_AddItemToObject(m, "verify_steps", vs);
                            {
                                char* ms = cJSON_PrintUnformatted(m);
                                if (ms) { SwCopy(meta, sizeof(meta), ms); free(ms); }
                            }
                            cJSON_Delete(m);
                        }
                        found = 1;
                    }
                    S.finalize(st);
                }
                DbUnlock();
                if (!found) {
                    cJSON_AddItemToObject(skipped, aid, cJSON_CreateString("行动项不存在"));
                    continue;
                }
                /* 应用覆盖编辑 */
                {
                    cJSON* o = cJSON_GetObjectItemCaseSensitive(ov, aid);
                    if (o) {
                        if (cJSON_HasObjectItem(o, "action")) { SwCopy(actionTitle, sizeof(actionTitle), SwJStr(o, "action")); }
                        if (cJSON_HasObjectItem(o, "reason")) { SwCopy(reason, sizeof(reason), SwJStr(o, "reason")); }
                        if (cJSON_HasObjectItem(o, "priority")) pr = SwJInt(o, "priority", pr);
                    }
                }
                if (pr < 1) pr = 1;
                if (pr > 5) pr = 5;
                if (!actionTitle[0]) actionTitle[0] = 0;
                if (!actionTitle[0]) { cJSON_AddItemToObject(skipped, aid, cJSON_CreateString("行动内容为空")); continue; }
                if (oldTodo[0] && !updateExisting) {
                    cJSON* so = cJSON_CreateObject();
                    cJSON_AddStringToObject(so, "action_id", aid);
                    cJSON_AddStringToObject(so, "todo_id", oldTodo);
                    cJSON_AddStringToObject(so, "reason", "已转为待办，跳过");
                    cJSON_AddItemToArray(skipped, so);
                    continue;
                }
                if (oldTodo[0] && updateExisting) {
                    NewId("todo", todoId, sizeof(todoId));
                    /* 复用原 todo_id 避免重复建待办 */
                    SwCopy(todoId, sizeof(todoId), oldTodo);
                } else {
                    NewId("todo", todoId, sizeof(todoId));
                }
                snprintf(priorityB, sizeof(priorityB), "%d", pr);
                {
                    /* 重新生成 meta（覆盖后 reason 可能变化） */
                    cJSON* m = cJSON_CreateObject();
                    char* ms;
                    cJSON_AddStringToObject(m, "source", "swarm");
                    cJSON_AddStringToObject(m, "swarm_run_id", run_id);
                    cJSON_AddStringToObject(m, "swarm_action_id", aid);
                    cJSON_AddStringToObject(m, "reason", reason);
                    cJSON_AddStringToObject(m, "priority", priorityB);
                    ms = cJSON_PrintUnformatted(m);
                    if (ms) { SwCopy(meta, sizeof(meta), ms); free(ms); }
                    cJSON_Delete(m);
                }
                {
                    int ok;
                    if (oldTodo[0] && updateExisting) {
                        ok = DbRun("UPDATE agent_todos SET title=?,status='pending',priority=?,meta_json=?,updated_at=? WHERE id=?",
                                   (const char*[]){ actionTitle, priorityB, meta, now, todoId }, 5);
                    } else {
                        ok = DbRun("INSERT OR REPLACE INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) "
                                   "VALUES(?,?,?,?,?,?,?,?,?,?)",
                                   (const char*[]){ todoId, caseId, run_id, "swarm", actionTitle, "pending", priorityB, now, now, meta }, 10);
                    }
                    if (!ok) { cJSON_AddItemToObject(skipped, aid, cJSON_CreateString("写入待办失败")); continue; }
                }
                DbRun("UPDATE swarm_actions SET action=?,reason=?,priority=?,status='converted',todo_id=?,updated_at=? WHERE id=? AND run_id=?",
                      (const char*[]){ actionTitle, reason, priorityB, todoId, now, aid, run_id }, 7);
                {
                    cJSON* co = cJSON_CreateObject();
                    cJSON_AddStringToObject(co, "action_id", aid);
                    cJSON_AddStringToObject(co, "todo_id", todoId);
                    cJSON_AddStringToObject(co, "title", actionTitle);
                    cJSON_AddNumberToObject(co, "priority", pr);
                    cJSON_AddItemToArray(created, co);
                    updated++;
                }
            }
        }
        cJSON_Delete(want);
        cJSON_Delete(ov);
        if (updated > 0) {
            char det[300];
            snprintf(det, sizeof(det), "run=%s 转为待办 %d 项", run_id, updated);
            Audit(actor && actor[0] ? actor : "api", "SWARM_APPLY_ACTIONS", "swarm_run", run_id, det);
            SwCaseEvent(caseId, actor && actor[0] ? actor : "admin", "蜂群行动转待办", det);
        }
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "run_id", run_id);
        cJSON_AddItemToObject(resp, "created", created);
        cJSON_AddItemToObject(resp, "skipped", skipped);
        cJSON_AddNumberToObject(resp, "count", updated);
        return SwPrint(resp);
    }
}

/* ---------- feedback ---------- */
static char* SwSwarmFeedbackJson(cJSON* args, const char* actor) {
    const char* run_id = SwJStr(args, "run_id");
    const char* target_type = SwJStr(args, "target_type");
    const char* target_id = SwJStr(args, "target_id");
    const char* verdictRaw = SwJStr(args, "verdict");
    const char* note = SwJStr(args, "note");
    char verdict[24], normVerdict[24], fbid[96], now[32], caseId[160] = "";
    char runIdBuf[96] = "";
    if (!target_type[0]) target_type = "finding";
    if (!target_id[0]) { target_id = SwJStr(args, "finding_id"); if (!target_id[0]) target_id = SwJStr(args, "action_id"); }
    if (!verdictRaw[0]) verdictRaw = "note";
    if (!strcmp(verdictRaw, "adopt") || !strcmp(verdictRaw, "accepted") || !strcmp(verdictRaw, "采纳")) SwCopy(verdict, sizeof(verdict), "adopt");
    else if (!strcmp(verdictRaw, "reject") || !strcmp(verdictRaw, "rejected") || !strcmp(verdictRaw, "驳回")) SwCopy(verdict, sizeof(verdict), "reject");
    else if (!strcmp(verdictRaw, "note") || !strcmp(verdictRaw, "备注")) SwCopy(verdict, sizeof(verdict), "note");
    else return SwFail("verdict 仅支持 adopt/reject/note");
    SwCopy(normVerdict, sizeof(normVerdict), verdict);
    if (!run_id[0]) {
        /* 允许仅给 target_id 时从 finding 反查 run（使用局部缓冲，避免静态缓冲并发覆盖） */
        if (!strcmp(target_type, "finding") && target_id[0]) {
            char* rid = DbScalar2("SELECT COALESCE(run_id,'') FROM swarm_findings WHERE id=?", target_id, NULL);
            if (rid && rid[0]) {
                SwCopy(runIdBuf, sizeof(runIdBuf), rid);
                run_id = runIdBuf;
            }
            free(rid);
        }
    }
    if (!run_id[0]) return SwFail("缺少 run_id");
    {
        char* cid = DbScalar2("SELECT COALESCE(case_id,'') FROM swarm_runs WHERE id=?", run_id, NULL);
        if (cid) { SwCopy(caseId, sizeof(caseId), cid); free(cid); }
    }
    if (!caseId[0]) return SwFail("研判记录不存在");
    if (!strcmp(target_type, "finding")) {
        if (!target_id[0]) return SwFail("缺少 finding_id");
        if (!DbInt("SELECT COUNT(*) FROM swarm_findings WHERE id=? AND run_id=?", (const char*[]){ target_id, run_id }, 2)) return SwFail("发现不存在");
    } else if (!strcmp(target_type, "action")) {
        if (!target_id[0]) return SwFail("缺少 action_id");
        if (!DbInt("SELECT COUNT(*) FROM swarm_actions WHERE id=? AND run_id=?", (const char*[]){ target_id, run_id }, 2)) return SwFail("行动项不存在");
    } else if (!strcmp(target_type, "run")) {
        target_id = run_id;
    } else return SwFail("target_type 仅支持 finding/action/run");
    NewId("swfb", fbid, sizeof(fbid));
    NowStr(now, sizeof(now));
    DbRun("INSERT INTO swarm_feedback(id,run_id,case_id,target_type,target_id,verdict,note,actor,created_at) VALUES(?,?,?,?,?,?,?,?,?)",
          (const char*[]){ fbid, run_id, caseId, target_type, target_id, verdict, note, actor && actor[0] ? actor : "api", now }, 9);
    if (!strcmp(target_type, "finding")) {
        char oldNote[1200] = "", newNote[1600];
        char* on = DbScalar("SELECT COALESCE(user_note,'') FROM swarm_findings WHERE id=?", (const char*[]){ target_id }, 1);
        if (on) { SwCopy(oldNote, sizeof(oldNote), on); free(on); }
        snprintf(newNote, sizeof(newNote), "%s%s%s%s", oldNote, oldNote[0] ? "；" : "",
                 !strcmp(verdict, "adopt") ? "[采纳]" : (!strcmp(verdict, "reject") ? "[驳回]" : "[备注]"), note[0] ? note : "");
        if (!strcmp(verdict, "adopt")) {
            DbRun("UPDATE swarm_findings SET status='confirmed',user_note=?,updated_at=? WHERE id=? AND run_id=?", (const char*[]){ newNote, now, target_id, run_id }, 4);
        } else if (!strcmp(verdict, "reject")) {
            DbRun("UPDATE swarm_findings SET status='rejected',user_note=?,updated_at=? WHERE id=? AND run_id=?", (const char*[]){ newNote, now, target_id, run_id }, 4);
        } else {
            DbRun("UPDATE swarm_findings SET user_note=?,updated_at=? WHERE id=? AND run_id=?", (const char*[]){ newNote, now, target_id, run_id }, 4);
        }
    } else if (!strcmp(target_type, "action")) {
        if (note[0]) DbRun("UPDATE swarm_actions SET user_note=?,updated_at=? WHERE id=? AND run_id=?", (const char*[]){ note, now, target_id, run_id }, 4);
    }
    Audit(actor && actor[0] ? actor : "api", "SWARM_FEEDBACK", "swarm_run", run_id,
          target_type[0] ? target_type : "finding");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON* fb = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "id", fbid);
        cJSON_AddStringToObject(o, "run_id", run_id);
        cJSON_AddStringToObject(fb, "id", fbid);
        cJSON_AddStringToObject(fb, "target_type", target_type);
        cJSON_AddStringToObject(fb, "target_id", target_id);
        cJSON_AddStringToObject(fb, "verdict", normVerdict);
        cJSON_AddStringToObject(fb, "note", note);
        cJSON_AddStringToObject(fb, "actor", actor ? actor : "");
        cJSON_AddStringToObject(fb, "created_at", now);
        cJSON_AddItemToObject(o, "feedback", fb);
        cJSON_AddStringToObject(o, "message", "反馈已保存，将影响后续研判优先级");
        return SwPrint(o);
    }
}

/* ---------- cancel / settings ---------- */
static char* SwSwarmCancelJson(const char* run_id) {
    char now[32];
    int exists;
    if (!run_id || !run_id[0]) return SwFail("缺少 run_id");
    exists = DbInt("SELECT COUNT(*) FROM swarm_runs WHERE id=?", (const char*[]){ run_id }, 1);
    if (!exists) return SwFail("研判任务不存在");
    SwCancelSet(run_id, 1);
    NowStr(now, sizeof(now));
    DbRun("UPDATE swarm_runs SET status='cancelled',stage='cancelled',error='用户取消',finished_at=?,updated_at=? WHERE id=? AND status IN ('queued','running')",
          (const char*[]){ now, now, run_id }, 3);
    Audit("api", "SWARM_CANCEL", "swarm_run", run_id, "");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "run_id", run_id);
        cJSON_AddStringToObject(o, "status", "cancelled");
        cJSON_AddStringToObject(o, "message", "已请求取消研判任务");
        return SwPrint(o);
    }
}

static char* SwSwarmSettingsJson(void) {
    cJSON* o = cJSON_CreateObject();
    char* en = SwSettingGet("swarm.auto_enabled", "1");
    char* iv = SwSettingGet("swarm.auto_interval", "300");
    char* ar = SwSettingGet("swarm.auto_run", "0");
    char* nf = SwSettingGet("swarm.notify", "1");
    char model[80] = "";
    AiModelForRole("summary", model, (int)sizeof(model));
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddBoolToObject(o, "enabled", atoi(en) != 0 ? 1 : 0);
    cJSON_AddNumberToObject(o, "interval_sec", atoi(iv) > 0 ? atoi(iv) : 120);
    cJSON_AddBoolToObject(o, "auto_run", atoi(ar) != 0 ? 1 : 0);
    cJSON_AddBoolToObject(o, "notify", atoi(nf) != 0 ? 1 : 0);
    cJSON_AddBoolToObject(o, "ai_available", AiHasDeepSeek() ? 1 : 0);
    cJSON_AddStringToObject(o, "model", model);
    cJSON_AddStringToObject(o, "note", "主动触发：案件新增证据/入库/监控分析/关键标注等后，指纹变化会写入主动建议（去重、不刷屏）；auto_run 开启时自动发起标准研判");
    free(en); free(iv); free(ar); free(nf);
    return SwPrint(o);
}

static char* SwSwarmSettingsSaveJson(cJSON* args) {
    if (cJSON_HasObjectItem(args, "enabled") || cJSON_HasObjectItem(args, "auto_enabled")) {
        int v = SwJBool(args, cJSON_HasObjectItem(args, "enabled") ? "enabled" : "auto_enabled", 1);
        SwSettingSet("swarm.auto_enabled", v ? "1" : "0");
    }
    if (cJSON_HasObjectItem(args, "notify")) {
        int v = SwJBool(args, "notify", 1);
        SwSettingSet("swarm.notify", v ? "1" : "0");
    }
    if (cJSON_HasObjectItem(args, "auto_run")) {
        int v = SwJBool(args, "auto_run", 0);
        SwSettingSet("swarm.auto_run", v ? "1" : "0");
    }
    if (cJSON_HasObjectItem(args, "interval_sec") || cJSON_HasObjectItem(args, "interval")) {
        int iv = SwJInt(args, cJSON_HasObjectItem(args, "interval_sec") ? "interval_sec" : "interval", 120);
        char b[16];
        if (iv < 30) iv = 30;
        if (iv > 3600) iv = 3600;
        snprintf(b, sizeof(b), "%d", iv);
        SwSettingSet("swarm.auto_interval", b);
    }
    Audit(SwJStr(args, "actor")[0] ? SwJStr(args, "actor") : "api", "SWARM_SETTINGS", "swarm", "", "settings saved");
    return SwSwarmSettingsJson();
}

/* ================================================================== */
/* 主动触发：案件变更指纹 → 主动建议（写 proactive_inbox，复用既有推送） */
/* ================================================================== */

static int SwCaseFingerprint(const char* case_id, char* fpOut, int fcap, int* meaningful, char* summaryOut, int scap) {
    char base[2048];
    char now[32];
    int evN, docN, ingN, annN, evtN, meetN, uttN, minN, anaN, dlN, mdlN;
    char maxEv[40] = "", maxDoc[40] = "", maxIng[40] = "", maxAnn[40] = "", maxEvt[40] = "", maxMeet[40] = "", maxAna[40] = "";
    char maxSurv[40] = "";
    int hasAnn, hasAna, hasMdl, hasSurvAn, survN = 0;
    long total;
    if (fpOut && fcap > 0) fpOut[0] = 0;
    if (meaningful) *meaningful = 0;
    if (summaryOut && scap > 0) summaryOut[0] = 0;
    if (!case_id || !case_id[0]) return 0;
    DbLock();
    evN = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ case_id }, 1);
    docN = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){ case_id }, 1);
    ingN = DbInt("SELECT COUNT(*) FROM ingested_files WHERE case_id=?", (const char*[]){ case_id }, 1);
    hasAnn = SwHasTableLocked("scene_annotations");
    annN = hasAnn ? DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", (const char*[]){ case_id }, 1) : 0;
    evtN = DbInt("SELECT COUNT(*) FROM case_events WHERE case_id=?", (const char*[]){ case_id }, 1);
    meetN = DbInt("SELECT COUNT(*) FROM meetings WHERE case_id=?", (const char*[]){ case_id }, 1);
    uttN = DbInt("SELECT COUNT(*) FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=?", (const char*[]){ case_id }, 1);
    minN = DbInt("SELECT COUNT(*) FROM minutes mi JOIN meetings m ON m.id=mi.meeting_id WHERE m.case_id=?", (const char*[]){ case_id }, 1);
    hasAna = SwHasTableLocked("evidence_analysis");
    anaN = hasAna ? DbInt("SELECT COUNT(*) FROM evidence_analysis ea JOIN evidence e ON e.id=ea.evidence_id WHERE e.case_id=?", (const char*[]){ case_id }, 1) : 0;
    dlN = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=?", (const char*[]){ case_id }, 1);
    hasMdl = SwHasTableLocked("scene_models");
    mdlN = hasMdl ? DbInt("SELECT COUNT(*) FROM scene_models WHERE case_id=?", (const char*[]){ case_id }, 1) : 0;
    {
        char* v = DbScalar("SELECT COALESCE(MAX(collected_at),'') FROM evidence WHERE case_id=?", (const char*[]){ case_id }, 1);
        if (v) { SwCopy(maxEv, sizeof(maxEv), v); free(v); }
        v = DbScalar("SELECT COALESCE(MAX(created_at),'') FROM documents WHERE case_id=?", (const char*[]){ case_id }, 1);
        if (v) { SwCopy(maxDoc, sizeof(maxDoc), v); free(v); }
        v = DbScalar("SELECT COALESCE(MAX(created_at),'') FROM ingested_files WHERE case_id=?", (const char*[]){ case_id }, 1);
        if (v) { SwCopy(maxIng, sizeof(maxIng), v); free(v); }
        if (hasAnn) {
            v = DbScalar("SELECT COALESCE(MAX(created_at),'') FROM scene_annotations WHERE case_id=?", (const char*[]){ case_id }, 1);
            if (v) { SwCopy(maxAnn, sizeof(maxAnn), v); free(v); }
        }
        v = DbScalar("SELECT COALESCE(MAX(at),'') FROM case_events WHERE case_id=?", (const char*[]){ case_id }, 1);
        if (v) { SwCopy(maxEvt, sizeof(maxEvt), v); free(v); }
        v = DbScalar("SELECT COALESCE(MAX(created_at),'') FROM meetings WHERE case_id=?", (const char*[]){ case_id }, 1);
        if (v) { SwCopy(maxMeet, sizeof(maxMeet), v); free(v); }
        if (hasAna) {
            v = DbScalar("SELECT COALESCE(MAX(ea.created_at),'') FROM evidence_analysis ea JOIN evidence e ON e.id=ea.evidence_id WHERE e.case_id=?", (const char*[]){ case_id }, 1);
            if (v) { SwCopy(maxAna, sizeof(maxAna), v); free(v); }
        }
        hasSurvAn = SwHasTableLocked("surveil_analyses");
        if (hasSurvAn) {
            v = DbScalar("SELECT COALESCE(MAX(updated_at),'') FROM surveil_analyses WHERE case_id=?", (const char*[]){ case_id }, 1);
            if (v) { SwCopy(maxSurv, sizeof(maxSurv), v); free(v); }
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT name FROM sqlite_master WHERE type='table' AND (name LIKE 'surveillance%' OR name LIKE 'surveil_%' OR name LIKE 'video_analysis%' OR name LIKE 'monitor%') LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const unsigned char* tn = S.column_text(st, 0);
                if (tn && SwHasColLocked((const char*)tn, "case_id")) {
                    char sql[256];
                    snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM \"%s\" WHERE case_id=?", (const char*)tn);
                    survN += DbInt(sql, (const char*[]){ case_id }, 1);
                }
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    NowStr(now, sizeof(now));
    snprintf(base, sizeof(base), "c=%s|ev=%d:%s|doc=%d:%s|ing=%d:%s|ann=%d:%s|evt=%d:%s|meet=%d:%s|utt=%d|min=%d|ana=%d:%s|dl=%d|mdl=%d|surv=%d:%s",
             case_id, evN, maxEv, docN, maxDoc, ingN, maxIng, annN, maxAnn, evtN, maxEvt, meetN, maxMeet, uttN, minN, anaN, maxAna, dlN, mdlN, survN, maxSurv);
    {
        char hash[65];
        Sha256Hex(base, hash);
        if (fpOut && fcap > 0) SwCopy(fpOut, fcap, hash);
    }
    total = (long)evN + docN + ingN + annN + evtN + meetN;
    if (meaningful) *meaningful = total > 0 ? 1 : 0;
    if (summaryOut && scap > 0) {
        snprintf(summaryOut, scap, "证据%d项、文书%d份、入库%d条、现场标注%d条、时间线%d条、会议%d场、监控分析%d条",
                 evN, docN, ingN, annN, evtN, meetN, survN);
    }
    return 1;
}

typedef struct SwProactiveTrack { char case_id[160]; char fp[65]; char last_run_fp[65]; char notified_fp[65]; char last_notified_at[40]; } SwProactiveTrack;

/* 主动扫描：为指纹变化且未通知的案件写入 proactive_inbox 建议（或按配置自动发起研判） */
static char* SwProactiveScanJson(int force, const char* onlyCaseIn) {
    cJSON* resp = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    char* en = SwSettingGet("swarm.auto_enabled", "1");
    char* ar = SwSettingGet("swarm.auto_run", "0");
    char* nf = SwSettingGet("swarm.notify", "1");
    char* ivs = SwSettingGet("swarm.auto_interval", "120");
    int enabled = atoi(en) != 0;
    int autoRun = atoi(ar) != 0;
    int notify = atoi(nf) != 0;
    int interval = atoi(ivs);
    if (interval < 30) interval = 30;
    if (interval > 3600) interval = 3600;
    int count = 0;
    free(en); free(ar); free(nf); free(ivs);
    if (!force && !enabled) {
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddBoolToObject(resp, "enabled", 0);
        cJSON_AddItemToObject(resp, "suggestions", items);
        cJSON_AddNumberToObject(resp, "count", 0);
        return SwPrint(resp);
    }
    SwEnsureTables();
    {
        cJSON* cases = NULL;
        cJSON* ci;
        if (onlyCaseIn && onlyCaseIn[0]) {
            char* cid = SwResolveCaseId(onlyCaseIn);
            cases = cJSON_CreateArray();
            if (cid) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", cid);
                cJSON* row = SwQ1("SELECT COALESCE(title,'') title,COALESCE(case_no,'') case_no FROM cases WHERE id=?", cid, NULL);
                cJSON_AddStringToObject(o, "title", row ? SwF(row, "title") : "");
                cJSON_AddStringToObject(o, "case_no", row ? SwF(row, "case_no") : "");
                if (row) cJSON_Delete(row);
                cJSON_AddItemToArray(cases, o);
                free(cid);
            }
        } else {
            cases = SwQ("SELECT COALESCE(id,'') id,COALESCE(title,'') title,COALESCE(case_no,'') case_no FROM cases ORDER BY created_at DESC, rowid DESC LIMIT 50", NULL, NULL, 50);
        }
        cJSON_ArrayForEach(ci, cases) {
            const char* cid = SwF(ci, "id");
            const char* ctitle = SwF(ci, "title");
            char fp[65], sumText[400];
            int meaningful = 0;
            char now[32];
            char lastRunFp[65] = "", notifiedFp[65] = "", lastNotified[40] = "";
            if (!cid[0]) continue;
            NowStr(now, sizeof(now));
            if (!SwCaseFingerprint(cid, fp, sizeof(fp), &meaningful, sumText, sizeof(sumText))) continue;
            if (!meaningful) continue;
            /* 读取状态 */
            {
                int hadState = 0;
                cJSON* state = SwQ1("SELECT COALESCE(last_fp,'') last_fp,COALESCE(last_run_id,'') last_run_id,COALESCE(notified_fp,'') notified_fp,COALESCE(last_notified_at,'') last_notified_at FROM swarm_proactive_state WHERE case_id=?", cid, NULL);
                if (state) {
                    hadState = 1;
                    SwCopy(notifiedFp, sizeof(notifiedFp), SwF(state, "notified_fp"));
                    SwCopy(lastNotified, sizeof(lastNotified), SwF(state, "last_notified_at"));
                    cJSON_Delete(state);
                }
                /* 首次扫描仅记录基线指纹：不把既有存量当作“新变化”向用户推送建议 */
                if (!hadState && !force) {
                    DbRun("INSERT INTO swarm_proactive_state(case_id,last_fp,last_run_id,notified_fp,last_notified_at,last_check_at,updated_at) VALUES(?,?,?,?,?,?,?) "
                          "ON CONFLICT(case_id) DO UPDATE SET notified_fp=excluded.notified_fp,last_check_at=excluded.last_check_at,updated_at=excluded.updated_at",
                          (const char*[]){ cid, "", "", fp, "", now, now }, 7);
                    continue;
                }
            }
            {
                char* lrf = DbScalar("SELECT COALESCE(snapshot_fp,'') FROM swarm_runs WHERE case_id=? AND status='done' ORDER BY created_at DESC, rowid DESC LIMIT 1", (const char*[]){ cid }, 1);
                if (lrf) { SwCopy(lastRunFp, sizeof(lastRunFp), lrf); free(lrf); }
            }
            if (!strcmp(fp, lastRunFp) || !strcmp(fp, notifiedFp)) {
                /* 暂无变化：仅更新检查时间，不清空已记录的 last_fp/last_run_id */
                DbRun("UPDATE swarm_proactive_state SET last_check_at=?, updated_at=? WHERE case_id=?",
                      (const char*[]){ now, now, cid }, 3);
                continue;
            }
            if (!force && lastNotified[0]) {
                /* 冷却期判断（按天粒度粗略：同日内仅在 force 时提示） */
                char d1[11], d2[11];
                SwCopy(d1, sizeof(d1), now); d1[10] = 0;
                SwCopy(d2, sizeof(d2), lastNotified); d2[10] = 0;
                if (!strcmp(d1, d2)) continue;
            }
            if (autoRun) {
                char runId[96], err[200] = "";
                if (SwStartRun(cid, "standard", "", "auto", "standard", "system", NULL, runId, sizeof(runId), err, sizeof(err))) {
                    char msg[400];
                    const char* ps[7];
                    snprintf(msg, sizeof(msg), "案件「%s」材料发生变化（%s），已自动发起蜂群研判（run=%s）。", ctitle[0] ? ctitle : cid, sumText, runId);
                    ps[0] = cid; ps[1] = ""; ps[2] = runId; ps[3] = fp; ps[4] = now; ps[5] = now; ps[6] = now;
                    DbRun("INSERT INTO swarm_proactive_state(case_id,last_fp,last_run_id,notified_fp,last_notified_at,last_check_at,updated_at) VALUES(?,?,?,?,?,?,?) "
                          "ON CONFLICT(case_id) DO UPDATE SET last_run_id=excluded.last_run_id,notified_fp=excluded.notified_fp,last_notified_at=excluded.last_notified_at,last_check_at=excluded.last_check_at,updated_at=excluded.updated_at", ps, 7);
                    {
                        cJSON* it = cJSON_CreateObject();
                        cJSON_AddStringToObject(it, "type", "auto_run");
                        cJSON_AddStringToObject(it, "case_id", cid);
                        cJSON_AddStringToObject(it, "run_id", runId);
                        cJSON_AddStringToObject(it, "message", msg);
                        cJSON_AddItemToArray(items, it);
                    }
                    Audit("system", "SWARM_PROACTIVE_AUTORUN", "case", cid, msg);
                    count++;
                }
                continue;
            }
            if (!notify) continue;
            {
                char id[80], title[300], message[700], action[300], hash[65], seed[700];
                const char* psv[12];
                NewId("pmsg", id, sizeof(id));
                snprintf(title, sizeof(title), "主动研判建议：%s", ctitle[0] ? ctitle : cid);
                snprintf(message, sizeof(message), "案件「%s」（%s）材料发生变化：%s，与最近一次研判快照不同，建议发起蜂群研判获取最新矛盾/缺口与侦查建议。",
                         ctitle[0] ? ctitle : cid, SwF(ci, "case_no"), sumText);
                snprintf(action, sizeof(action), "{\"type\":\"open_swarm\",\"case_id\":\"%s\",\"label\":\"打开蜂群研判\"}", cid);
                snprintf(seed, sizeof(seed), "swarm|%s|%s", cid, fp);
                Sha256Hex(seed, hash);
                /* 已有未处理建议（同案）则复用，不重复写 */
                {
                    int pending = DbInt("SELECT COUNT(*) FROM proactive_inbox WHERE kind='swarm' AND status='new' AND action LIKE ?", (const char*[]){ action }, 1);
                    if (pending > 0) {
                        const char* psu[2] = { fp, cid };
                        DbRun("UPDATE swarm_proactive_state SET notified_fp=?, updated_at=? WHERE case_id=?", (const char*[]){ fp, now, cid }, 3);
                        (void)psu;
                        continue;
                    }
                }
                psv[0] = id; psv[1] = now; psv[2] = "swarm_auto"; psv[3] = title; psv[4] = message;
                psv[5] = "swarm"; psv[6] = "2"; psv[7] = "0.8"; psv[8] = action; psv[9] = fp;
                psv[10] = hash; psv[11] = "new";
                DbLock();
                ProactiveEnsureTables();
                DbRun("INSERT INTO proactive_inbox(id,ts,trigger,title,message,kind,priority,confidence,action,reason,hash,status) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?)", psv, 12);
                DbUnlock();
                {
                    const char* ps[5];
                    ps[0] = fp; ps[1] = now; ps[2] = now; ps[3] = cid; ps[4] = now;
                    DbRun("INSERT INTO swarm_proactive_state(case_id,last_fp,last_run_id,notified_fp,last_notified_at,last_check_at,updated_at) VALUES(?,?,?,?,?,?,?) "
                          "ON CONFLICT(case_id) DO UPDATE SET notified_fp=excluded.notified_fp,last_notified_at=excluded.last_notified_at,last_check_at=excluded.last_check_at,updated_at=excluded.updated_at",
                          (const char*[]){ cid, "", "", fp, now, now, now }, 7);
                    (void)ps;
                }
                Audit("system", "SWARM_PROACTIVE_SUGGEST", "case", cid, message);
                {
                    cJSON* it = cJSON_CreateObject();
                    cJSON_AddStringToObject(it, "type", "suggestion");
                    cJSON_AddStringToObject(it, "id", id);
                    cJSON_AddStringToObject(it, "case_id", cid);
                    cJSON_AddStringToObject(it, "title", title);
                    cJSON_AddStringToObject(it, "message", message);
                    cJSON_AddStringToObject(it, "fp", fp);
                    cJSON_AddItemToArray(items, it);
                }
                count++;
            }
        }
        if (cases) cJSON_Delete(cases);
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "suggestions", items);
    cJSON_AddNumberToObject(resp, "count", count);
    return SwPrint(resp);
}

/* ================================================================== */
/* 后台主动巡检线程与分发入口                                          */
/* ================================================================== */

static volatile LONG g_sw_bg_started = 0;
static DWORD WINAPI SwBgThreadProc(LPVOID p) {
    (void)p;
    Sleep(12000);
    for (;;) {
        char* en = SwSettingGet("swarm.auto_enabled", "1");
        char* iv = SwSettingGet("swarm.auto_interval", "120");
        int enabled = atoi(en) != 0;
        int interval = atoi(iv);
        free(en); free(iv);
        if (interval < 30) interval = 30;
        if (interval > 3600) interval = 3600;
        if (enabled) {
            char* r = SwProactiveScanJson(0, NULL);
            if (r) free(r);
        }
        Sleep((DWORD)interval * 1000);
    }
    return 0;
}

void XzSwarmEnsureInit(void) {
    if (!g_db) return;
    SwCsInit();
    if (InterlockedCompareExchange(&g_sw_bg_started, 1, 0) == 0) {
        HANDLE h;
        SwEnsureTables();
        h = CreateThread(NULL, 0, SwBgThreadProc, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
}

char* XzSwarmAction(const char* name, cJSON* args, const char* user) {
    if (!name || strncmp(name, "case.swarm.", 11) != 0) return NULL;
    if (!args) args = NULL;
    XzSwarmEnsureInit();
    SwEnsureTables();
    if (!strcmp(name, "case.swarm.analyze") || !strcmp(name, "case.swarm.start")) {
        const char* cin = SwJStr(args, "case_id");
        char* cid;
        const char* mode;
        const char* quality;
        char focus[600] = "";
        char focusArg[520] = "";
        char runId[96] = "";
        char err[300] = "";
        char params[1500] = "{}";
        if (!cin[0]) cin = SwJStr(args, "id");
        if (!cin[0]) return SwFail("缺少 case_id");
        cid = SwResolveCaseId(cin);
        if (!cid || !cid[0]) { free(cid); return SwFail("案件不存在"); }
        mode = SwJStr(args, "mode");
        quality = SwJStr(args, "quality");
        if (!mode[0]) mode = quality[0] ? quality : "standard";
        {
            const char* f = SwJStr(args, "focus");
            if (!f[0]) f = SwJStr(args, "focus_question");
            if (!f[0]) f = SwJStr(args, "question");
            if (f[0]) { SwClipUtf8(focusArg, sizeof(focusArg), f, 300); SwCopy(focus, sizeof(focus), focusArg); }
        }
        {
            const char* hyp = SwJStr(args, "hypothesis");
            if (hyp[0]) {
                char hc[300]; SwClipUtf8(hc, sizeof(hc), hyp, 220);
                if (strlen(focus) + strlen(hc) + 32 < sizeof(focus)) {
                    if (focus[0]) strncat(focus, "；", sizeof(focus) - strlen(focus) - 1);
                    strncat(focus, "待验证假设：", sizeof(focus) - strlen(focus) - 1);
                    strncat(focus, hc, sizeof(focus) - strlen(focus) - 1);
                }
            }
        }
        {
            cJSON* p = cJSON_CreateObject();
            int forceLocal = 0;
            cJSON_AddStringToObject(p, "mode", mode);
            cJSON_AddStringToObject(p, "quality", quality[0] ? quality : mode);
            cJSON_AddStringToObject(p, "focus", focus);
            {
                cJSON* fs = cJSON_GetObjectItemCaseSensitive(args, "force_steps");
                if (fs) {
                    cJSON_AddItemToObject(p, "force_steps", cJSON_Duplicate(fs, 1));
                    if (cJSON_IsArray(fs)) {
                        cJSON* it;
                        cJSON_ArrayForEach(it, fs) {
                            if (cJSON_IsString(it) && it->valuestring && (!strcmp(it->valuestring, "local") || !strcmp(it->valuestring, "no_ai"))) forceLocal = 1;
                        }
                    }
                }
            }
            {
                cJSON* h2 = cJSON_GetObjectItemCaseSensitive(args, "hypothesis");
                if (h2) cJSON_AddItemToObject(p, "hypothesis", cJSON_Duplicate(h2, 1));
            }
            if (cJSON_HasObjectItem(args, "no_ai")) {
                int na = SwJBool(args, "no_ai", 0);
                cJSON_AddBoolToObject(p, "no_ai", na ? 1 : 0);
                if (na) forceLocal = 1;
            }
            if (forceLocal) cJSON_AddBoolToObject(p, "no_ai", 1);
            {
                char* ps = cJSON_PrintUnformatted(p);
                if (ps) { SwCopy(params, sizeof(params), ps); free(ps); }
            }
            cJSON_Delete(p);
        }
        {
            const char* trigger = SwJStr(args, "trigger");
            if (!trigger[0] && cJSON_HasObjectItem(args, "trigger")) trigger = "";
            if (!SwStartRun(cid, mode, focus, trigger[0] ? trigger : "manual", quality, user, params, runId, sizeof(runId), err, sizeof(err))) {
                free(cid);
                return SwFail(err[0] ? err : "创建研判任务失败");
            }
        }
        Audit(user && user[0] ? user : "admin", "SWARM_ANALYZE", "case", cid, runId);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "run_id", runId);
            cJSON_AddStringToObject(o, "job_id", runId);
            cJSON_AddStringToObject(o, "case_id", cid);
            cJSON_AddStringToObject(o, "status", "queued");
            cJSON_AddStringToObject(o, "mode", mode);
            cJSON_AddStringToObject(o, "focus", focus);
            cJSON_AddStringToObject(o, "message", "蜂群研判任务已创建，后台并行执行中，请轮询 case.swarm.status");
            free(cid);
            return SwPrint(o);
        }
    }
    if (!strcmp(name, "case.swarm.status")) {
        const char* rid = SwJStr(args, "run_id");
        if (!rid[0]) rid = SwJStr(args, "id");
        if (!rid[0]) rid = SwJStr(args, "job_id");
        if (!rid[0]) return SwFail("缺少 run_id");
        return SwSwarmStatusJson(rid);
    }
    if (!strcmp(name, "case.swarm.get")) {
        const char* rid = SwJStr(args, "run_id");
        if (!rid[0]) rid = SwJStr(args, "id");
        if (!rid[0]) rid = SwJStr(args, "job_id");
        if (!rid[0]) return SwFail("缺少 run_id");
        return SwSwarmGetJson(rid);
    }
    if (!strcmp(name, "case.swarm.list")) {
        const char* cin = SwJStr(args, "case_id");
        char* cid;
        int limit = SwJInt(args, "limit", 20);
        if (!cin[0]) cin = SwJStr(args, "id");
        if (!cin[0]) return SwFail("缺少 case_id");
        cid = SwResolveCaseId(cin);
        if (!cid || !cid[0]) { free(cid); return SwFail("案件不存在"); }
        {
            char* r = SwSwarmListJson(cid, limit);
            free(cid);
            return r;
        }
    }
    if (!strcmp(name, "case.swarm.update")) return SwSwarmUpdateJson(args);
    if (!strcmp(name, "case.swarm.delete")) {
        const char* rid = SwJStr(args, "run_id");
        if (!rid[0]) rid = SwJStr(args, "id");
        return SwSwarmDeleteJson(rid, user);
    }
    if (!strcmp(name, "case.swarm.apply_actions")) return SwSwarmApplyActionsJson(args, user);
    if (!strcmp(name, "case.swarm.feedback")) return SwSwarmFeedbackJson(args, user);
    if (!strcmp(name, "case.swarm.cancel")) {
        const char* rid = SwJStr(args, "run_id");
        if (!rid[0]) rid = SwJStr(args, "id");
        if (!rid[0]) rid = SwJStr(args, "job_id");
        return SwSwarmCancelJson(rid);
    }
    if (!strcmp(name, "case.swarm.settings")) return SwSwarmSettingsJson();
    if (!strcmp(name, "case.swarm.settings.save")) return SwSwarmSettingsSaveJson(args);
    if (!strcmp(name, "case.swarm.proactive")) {
        const char* cin = SwJStr(args, "case_id");
        if (!cin[0]) cin = SwJStr(args, "id");
        return SwProactiveScanJson(1, cin[0] ? cin : NULL);
    }
    return NULL;
}

