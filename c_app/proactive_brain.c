/* proactive_brain.c - 犀照智能主动研判大脑（真实态势 + LLM 决策 + 服务端闸门）
 *
 * 设计：
 *   - 输入：桌面端在场上报（摄像头本地面部检测/空闲秒数/页面/是否会议或语音中）、
 *     闻简设备在线与当前活动、警用无人机/机器狗遥测、案件/证据/期限/提案/KG冲突/
 *     审讯质控/纪要/采集/现场标注/最近事件/最近对话/最近主动行为记录。
 *   - 决策：LLM（DeepSeek）输出 actions（silent 时为空）：
 *     notify_user / push_wenjian / run_agent / device_command（仅只读类动作）。
 *   - 闸门：无新态势不调用 LLM（指纹去重）、无桌面/闻简在场不评估、安静时段/忙碌时
 *     非紧急免打扰、消息哈希 12h 去重、冷却时间、每小时上限、动作白名单。
 *   - 兜底：LLM 不可用/失败时使用精简确定性规则（仅超期/2h内期限、待确认提案、新入库）。
 *   - 产出：proactive_inbox（桌面端轮询展示）、device_pushes（经 PresencePushSendJson）、
 *     Agent DAG（RunOrchestrationDag）、设备指令队列（DeviceOpsHandle）、proactive_log。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "proactive_brain.h"
#include "db.h"
#include "ai.h"
#include "cJSON.h"
#include "presence.h"
#include "device_ops.h"
#include "agent_api.h"
#include "agents.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>

/* ---------------- 基础工具 ---------------- */
static void PbCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    if (!s) s = "";
    strncpy(d, s, (size_t)cap - 1);
    d[cap - 1] = 0;
}
/* 按 UTF-8 边界裁剪，避免截断多字节字符 */
static void PbClipUtf8(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n >= cap) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(d, s, (size_t)n);
    d[n] = 0;
}
static void PbClean(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    if (!in) in = "";
    while (*in && j < cap - 1) {
        unsigned char c = (unsigned char)*in++;
        if (c == '\r') continue;
        if (c == '\n') { out[j++] = ' '; continue; }
        if (c < 0x20 && c != '\t') continue;
        out[j++] = (char)c;
    }
    out[j] = 0;
}
static const char* PbJStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int PbJInt(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsNumber(v)) return v->valueint;
    if (v && cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}
static double PbJNum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsNumber(v)) return v->valuedouble;
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}
static const char* PbTxt(sqlite3_stmt* st, int i) {
    const unsigned char* v = S.column_text(st, i);
    return v ? (const char*)v : "";
}

typedef struct { char* b; int cap; int len; } PbSB;
static void PbSbInit(PbSB* s, char* buf, int cap) { s->b = buf; s->cap = cap; s->len = 0; if (buf && cap > 0) buf[0] = 0; }
static void PbSbAdd(PbSB* s, const char* fmt, ...) {
    int n, old, end, k, need;
    unsigned char c;
    va_list ap;
    if (!s->b || s->len >= s->cap - 1) return;
    old = s->len;
    va_start(ap, fmt);
    n = vsnprintf(s->b + old, (size_t)(s->cap - old), fmt, ap);
    va_end(ap);
    if (n < 0) { s->b[old] = 0; return; }
    if (old + n >= s->cap) {
        /* 截断：C99 vsnprintf 已在缓冲区末尾写 0；回退不完整的 UTF-8 尾字符 */
        end = s->cap - 1;
        k = end - 1;
        while (k > old && ((unsigned char)s->b[k] & 0xC0) == 0x80) k--;
        c = (unsigned char)s->b[k];
        need = 1;
        if ((c & 0xE0) == 0xC0) need = 2;
        else if ((c & 0xF0) == 0xE0) need = 3;
        else if ((c & 0xF8) == 0xF0) need = 4;
        if (k + need > end) { s->b[k] = 0; s->len = k; }
        else { s->b[end] = 0; s->len = end; }
        return;
    }
    s->len = old + n;
}

static int PbHour(void) {
    time_t t = time(NULL);
    struct tm* lt = localtime(&t);
    return lt ? lt->tm_hour : 12;
}
static int PbQuietHour(void) { int h = PbHour(); return (h >= 23 || h < 7) ? 1 : 0; }

/* ---------------- 表 ---------------- */
void ProactiveEnsureTables(void) {
    DbRun("CREATE TABLE IF NOT EXISTS desktop_presence(id TEXT PRIMARY KEY, ts TEXT, person_present INTEGER DEFAULT -1, "
          "face_count INTEGER DEFAULT 0, camera_ok INTEGER DEFAULT 0, ambient REAL DEFAULT 0, motion REAL DEFAULT 0, "
          "idle_sec INTEGER DEFAULT 0, visible INTEGER DEFAULT 1, page TEXT DEFAULT '', module TEXT DEFAULT '', "
          "voice_active INTEGER DEFAULT 0, speaking INTEGER DEFAULT 0, busy INTEGER DEFAULT 0, extra TEXT DEFAULT '{}')", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS proactive_inbox(seq INTEGER PRIMARY KEY AUTOINCREMENT, id TEXT, ts TEXT, trigger TEXT, "
          "title TEXT, message TEXT, kind TEXT, priority INTEGER, confidence REAL, action TEXT, reason TEXT, "
          "hash TEXT, status TEXT DEFAULT 'new', ack_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS proactive_log(id INTEGER PRIMARY KEY AUTOINCREMENT, ts TEXT, trigger TEXT, "
          "fingerprint TEXT, action TEXT, target TEXT, title TEXT, message TEXT, priority INTEGER, confidence REAL, "
          "reason TEXT, hash TEXT)", NULL, 0);
    /* 旧库补列（已存在则忽略） */
    DbRun("ALTER TABLE proactive_inbox ADD COLUMN hash TEXT DEFAULT ''", NULL, 0);
    DbRun("ALTER TABLE proactive_log ADD COLUMN target TEXT DEFAULT ''", NULL, 0);
}

/* ---------------- 收件箱 / 在场上报 ---------------- */
char* ProactiveInboxPollJson(long long since_seq) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    long long maxSeq = since_seq;
    DbLock();
    ProactiveEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT seq,id,COALESCE(ts,''),COALESCE(title,''),COALESCE(message,''),COALESCE(kind,''),"
                               "COALESCE(priority,2),COALESCE(confidence,0),COALESCE(reason,''),COALESCE(trigger,'') "
                               "FROM proactive_inbox WHERE seq>? ORDER BY seq LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
            S.bind_int64(st, 1, since_seq);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                long long sq = (long long)S.column_int64(st, 0);
                if (sq > maxSeq) maxSeq = sq;
                cJSON_AddNumberToObject(o, "seq", (double)sq);
                cJSON_AddStringToObject(o, "id", PbTxt(st, 1));
                cJSON_AddStringToObject(o, "ts", PbTxt(st, 2));
                cJSON_AddStringToObject(o, "title", PbTxt(st, 3));
                cJSON_AddStringToObject(o, "message", PbTxt(st, 4));
                cJSON_AddStringToObject(o, "kind", PbTxt(st, 5));
                cJSON_AddNumberToObject(o, "priority", S.column_int(st, 6));
                cJSON_AddNumberToObject(o, "confidence", atof(PbTxt(st, 7)));
                cJSON_AddStringToObject(o, "reason", PbTxt(st, 8));
                cJSON_AddStringToObject(o, "trigger", PbTxt(st, 9));
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddItemToObject(root, "items", arr);
    cJSON_AddNumberToObject(root, "max_seq", (double)maxSeq);
    {
        char* out = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return out ? out : _strdup("{\"ok\":false}");
    }
}

char* ProactiveInboxAckJson(cJSON* args) {
    char id[80] = "";
    int seq = PbJInt(args, "seq", 0);
    char now[32];
    ProactiveEnsureTables();
    NowStr(now, sizeof(now));
    PbClean(PbJStr(args, "id"), id, (int)sizeof(id));
    if (id[0]) {
        const char* ps[2] = { now, id };
        DbRun("UPDATE proactive_inbox SET status='shown', ack_at=? WHERE id=?", ps, 2);
    } else if (seq > 0) {
        char ss[24];
        _snprintf(ss, sizeof(ss), "%d", seq);
        const char* ps[2] = { now, ss };
        DbRun("UPDATE proactive_inbox SET status='shown', ack_at=? WHERE seq=?", ps, 2);
    }
    return _strdup("{\"ok\":true}");
}

char* ProactiveStoreReportJson(cJSON* args) {
    char ts[32], page[80], module[80], extra[1500];
    int prev_present = -1, prev_idle = 0, had = 0;
    int person = PbJInt(args, "person_present", -1);
    int face_count = PbJInt(args, "face_count", 0);
    int camera_ok = PbJInt(args, "camera_ok", 0);
    double ambient = PbJNum(args, "ambient", 0);
    double motion = PbJNum(args, "motion", 0);
    int idle_sec = PbJInt(args, "idle_sec", 0);
    int visible = PbJInt(args, "visible", 1);
    int voice_active = PbJInt(args, "voice_active", 0);
    int speaking = PbJInt(args, "speaking", 0);
    int busy = PbJInt(args, "busy", 0);
    cJSON* ex = args ? cJSON_GetObjectItemCaseSensitive(args, "extra") : NULL;
    if (!args) return _strdup("{\"ok\":false}");
    NowStr(ts, sizeof(ts));
    PbClean(PbJStr(args, "page"), page, (int)sizeof(page));
    PbClean(PbJStr(args, "module"), module, (int)sizeof(module));
    extra[0] = 0;
    if (ex) {
        char* js = cJSON_PrintUnformatted(ex);
        if (js) { PbClipUtf8(extra, (int)sizeof(extra), js); free(js); }
    }
    if (person < -1) person = -1;
    if (person > 1) person = 1;
    if (idle_sec < 0) idle_sec = 0;

    DbLock();
    ProactiveEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT person_present, idle_sec FROM desktop_presence WHERE id='desktop' LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                prev_present = S.column_int(st, 0);
                prev_idle = S.column_int(st, 1);
                had = 1;
            }
            S.finalize(st);
        }
    }
    {
        const char* ps[15];
        char a[24], b[24], c[24], d[24];
        _snprintf(a, sizeof(a), "%d", person);
        _snprintf(b, sizeof(b), "%d", face_count);
        _snprintf(c, sizeof(c), "%.3f", ambient);
        _snprintf(d, sizeof(d), "%.3f", motion);
        char e[24], f[24], g[24], h[24], i2[24], j2[24];
        _snprintf(e, sizeof(e), "%d", camera_ok);
        _snprintf(f, sizeof(f), "%d", idle_sec);
        _snprintf(g, sizeof(g), "%d", visible);
        _snprintf(h, sizeof(h), "%d", voice_active);
        _snprintf(i2, sizeof(i2), "%d", speaking);
        _snprintf(j2, sizeof(j2), "%d", busy);
        ps[0] = ts; ps[1] = a; ps[2] = b; ps[3] = e; ps[4] = c; ps[5] = d; ps[6] = f;
        ps[7] = g; ps[8] = page; ps[9] = module; ps[10] = h; ps[11] = i2; ps[12] = j2; ps[13] = extra;
        DbRun("INSERT INTO desktop_presence(id,ts,person_present,face_count,camera_ok,ambient,motion,idle_sec,visible,"
              "page,module,voice_active,speaking,busy,extra) VALUES('desktop',?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
              "ON CONFLICT(id) DO UPDATE SET ts=excluded.ts,person_present=excluded.person_present,face_count=excluded.face_count,"
              "camera_ok=excluded.camera_ok,ambient=excluded.ambient,motion=excluded.motion,idle_sec=excluded.idle_sec,"
              "visible=excluded.visible,page=excluded.page,module=excluded.module,voice_active=excluded.voice_active,"
              "speaking=excluded.speaking,busy=excluded.busy,extra=excluded.extra", ps, 14);
    }
    DbUnlock();

    /* 在座状态变化即时唤醒大脑：有人回来 / 离开 */
    if (had) {
        int prevHere = (prev_present == 1) || (prev_present < 0 && prev_idle < 90);
        int nowHere = (person == 1) || (person < 0 && camera_ok == 0 && idle_sec < 90);
        if (!prevHere && nowHere) ProactiveBrainKick("user_present");
        else if (prevHere && !nowHere) ProactiveBrainKick("user_away");
    }
    return _strdup("{\"ok\":true}");
}

/* ---------------- 主动动作记录与闸门 ---------------- */
static void PbLog(const char* trigger, const char* fp, const char* action, const char* target,
                  const char* title, const char* message, int priority, double conf, const char* reason, const char* hash) {
    char ts[32];
    NowStr(ts, sizeof(ts));
    DbLock();
    ProactiveEnsureTables();
    {
        const char* ps[12];
        char pr[16], cf[24];
        _snprintf(pr, sizeof(pr), "%d", priority);
        _snprintf(cf, sizeof(cf), "%.2f", conf);
        ps[0] = ts; ps[1] = trigger ? trigger : ""; ps[2] = fp ? fp : ""; ps[3] = action ? action : "";
        ps[4] = target ? target : ""; ps[5] = title ? title : ""; ps[6] = message ? message : "";
        ps[7] = pr; ps[8] = cf; ps[9] = reason ? reason : ""; ps[10] = hash ? hash : "";
        DbRun("INSERT INTO proactive_log(ts,trigger,fingerprint,action,target,title,message,priority,confidence,reason,hash) "
              "VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
    }
    DbUnlock();
}
static int PbCountWhere(const char* where, const char* a, const char* b) {
    char sql[512];
    int n;
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM proactive_log WHERE %s", where);
    sql[sizeof(sql) - 1] = 0;
    DbLock();
    if (a && b) n = DbInt(sql, (const char*[]){ a, b }, 2);
    else if (a) n = DbInt(sql, (const char*[]){ a }, 1);
    else n = DbInt(sql, NULL, 0);
    DbUnlock();
    return n;
}
static int PbActionSince(const char* action, int minutes) {
    char where[256];
    _snprintf(where, sizeof(where), "action='%s' AND ts >= datetime('now','localtime','-%d minutes')", action, minutes);
    where[sizeof(where) - 1] = 0;
    return PbCountWhere(where, NULL, NULL);
}
static int PbTotalActionsSince(int minutes) {
    char where[256];
    _snprintf(where, sizeof(where), "action IN ('notify_user','push_wenjian','run_agent','device_command') AND ts >= datetime('now','localtime','-%d minutes')", minutes);
    where[sizeof(where) - 1] = 0;
    return PbCountWhere(where, NULL, NULL);
}
static int PbHashSeen(const char* hash, int hours) {
    char where[256];
    if (!hash || !hash[0]) return 0;
    _snprintf(where, sizeof(where), "hash=? AND ts >= datetime('now','localtime','-%d hours')", hours);
    where[sizeof(where) - 1] = 0;
    return PbCountWhere(where, hash, NULL) > 0;
}
static int PbTitleSeen(const char* title, int hours) {
    char where[256];
    if (!title || !title[0]) return 0;
    _snprintf(where, sizeof(where), "title=? AND action IN ('notify_user','push_wenjian') AND ts >= datetime('now','localtime','-%d hours')", hours);
    where[sizeof(where) - 1] = 0;
    return PbCountWhere(where, title, NULL) > 0;
}
static int PbTargetSince(const char* action, const char* target, int minutes) {
    char where[256];
    if (!target || !target[0]) return 0;
    _snprintf(where, sizeof(where), "action=? AND target=? AND ts >= datetime('now','localtime','-%d minutes')", minutes);
    where[sizeof(where) - 1] = 0;
    return PbCountWhere(where, action, target) > 0;
}

typedef struct {
    int present;        /* 桌面端有人且有近期上报 */
    int fresh;          /* 桌面端 10 分钟内有上报 */
    int idle_sec;
    int busy;           /* 会议/扫描/语音播报/3D 手势等 */
    int quiet;
    int wenjian_online;
    char wenjian_id[160];
} PbCtx;

static void PbLoadCtx(PbCtx* c) {
    memset(c, 0, sizeof(*c));
    c->quiet = PbQuietHour();
    c->present = 0; c->fresh = 0; c->idle_sec = 99999;
    DbLock();
    ProactiveEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT person_present, camera_ok, idle_sec, busy, voice_active, speaking, "
                               "(strftime('%s','now','localtime')-strftime('%s',ts)) FROM desktop_presence WHERE id='desktop' LIMIT 1",
                         -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                int pp = S.column_int(st, 0), cok = S.column_int(st, 1), idle = S.column_int(st, 2), busy = S.column_int(st, 3);
                int va = S.column_int(st, 4), sp = S.column_int(st, 5), age = S.column_int(st, 6);
                c->fresh = age <= 600 ? 1 : 0;
                c->idle_sec = idle;
                c->busy = (busy || (va && sp) || idle > 600) ? 1 : 0;
                if (pp == 1) c->present = 1;
                else if (pp < 0 && cok == 0 && idle < 90) c->present = 1;
                else c->present = 0;
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT device_id, (strftime('%s','now','localtime')-strftime('%s',COALESCE(last_seen_at,''))) "
                               "FROM device_presence ORDER BY datetime(COALESCE(last_seen_at,'')) DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                int age = S.column_int(st, 1);
                if (age <= 90) {
                    c->wenjian_online = 1;
                    PbClipUtf8(c->wenjian_id, (int)sizeof(c->wenjian_id), PbTxt(st, 0));
                }
            }
            S.finalize(st);
        }
    }
    DbUnlock();
}

static int PbAgentCodeValid(const char* code) {
    static const char* wl[] = {
        "intake", "filing", "intelligence", "portrait", "scene", "reconstruction", "video", "cyber",
        "interrogation", "evidence", "finance", "property", "deadline", "document", "dossier",
        "supervision", "command", "training"
    };
    int i;
    if (!code || !code[0]) return 0;
    for (i = 0; i < (int)(sizeof(wl) / sizeof(wl[0])); i++)
        if (_stricmp(code, wl[i]) == 0) return 1;
    return 0;
}
static int PbDevActionReadonly(const char* a) {
    return a && (!strcmp(a, "camera_photo") || !strcmp(a, "camera_video_start") ||
                 !strcmp(a, "camera_video_stop") || !strcmp(a, "hover") ||
                 !strcmp(a, "stop") || !strcmp(a, "stand") || !strcmp(a, "lie"));
}

/* run_agent 后台线程体 */
typedef struct { char case_id[160]; char codes_csv[256]; char reason[260]; } PbRunJob;
static DWORD WINAPI PbRunAgentProc(LPVOID p) {
    PbRunJob* j = (PbRunJob*)p;
    if (j) {
        char codes[8][32];
        const char* ptrs[8];
        int n = 0;
        char tmp[256];
        int pos = 0, tlen = (int)strlen(j->codes_csv);
        PbCopy(tmp, (int)sizeof(tmp), j->codes_csv);
        tlen = (int)strlen(tmp);
        while (pos < tlen && n < 8) {
            char tok[32];
            int tl = 0;
            while (pos < tlen && tmp[pos] == ' ') pos++;
            while (pos < tlen && tmp[pos] != ',' && tl < (int)sizeof(tok) - 1) tok[tl++] = tmp[pos++];
            tok[tl] = 0;
            if (pos < tlen && tmp[pos] == ',') pos++;
            if (!tok[0] || !PbAgentCodeValid(tok)) continue;
            PbCopy(codes[n], (int)sizeof(codes[n]), tok);
            ptrs[n] = codes[n];
            n++;
        }
        if (n > 0) {
            char key[512], hourb[32];
            time_t t = time(NULL);
            struct tm tmv;
            struct tm* lt = localtime(&t);
            int ok = 0;
            char* rj;
            if (lt) tmv = *lt; else memset(&tmv, 0, sizeof(tmv));
            strftime(hourb, sizeof(hourb), "%Y%m%d%H", &tmv);
            _snprintf(key, sizeof(key), "brain|%s|%s|%s", j->case_id, j->codes_csv, hourb);
            key[sizeof(key) - 1] = 0;
            rj = RunOrchestrationDag(j->case_id, ptrs, n, j->reason[0] ? j->reason : "主动研判触发", 120000,
                                     "proactive_brain", key, &ok);
            if (rj) free(rj);
        }
        free(j);
    }
    return 0;
}

/* 执行一个动作（含全部服务端硬闸门）；返回 1 已执行 / 0 被丢弃 */
static int PbTryExecute(const char* trigger, const char* fp, cJSON* a) {
    const char* type = PbJStr(a, "type");
    int pr = PbJInt(a, "priority", 2);
    double conf = PbJNum(a, "confidence", 0.6);
    char title[160], msg[900], reason[300], kind[24], hash[65], seed[1400], target[260];
    PbCtx c;
    if (pr < 1) pr = 1;
    if (pr > 5) pr = 5;
    if (conf < 0 || conf > 1) conf = 0.6;
    PbClean(PbJStr(a, "title"), title, (int)sizeof(title));
    PbClean(PbJStr(a, "message"), msg, (int)sizeof(msg));
    PbClean(PbJStr(a, "reason"), reason, (int)sizeof(reason));
    PbClean(PbJStr(a, "kind"), kind, (int)sizeof(kind));
    if (!msg[0]) return 0;
    PbLoadCtx(&c);

    if (!strcmp(type, "notify_user")) {
        if (!c.fresh) return 0; /* 桌面端无在场上报则不发桌面消息 */
        if (conf < 0.45 && pr < 5) return 0;
        if (c.quiet && pr < 5) return 0;
        if (c.busy && pr < 5) return 0;
        if (PbTotalActionsSince(60) >= (pr >= 5 ? 3 : 2)) return 0;
        if (PbTotalActionsSince(1440) >= 8 && pr < 5) return 0;
        {
            int coolMin = pr >= 5 ? 5 : 30;
            if (PbActionSince("notify_user", coolMin) > 0) return 0;
        }
        if (!title[0]) PbCopy(title, (int)sizeof(title), "犀照提醒");
        _snprintf(seed, sizeof(seed), "notify|%s|%s", title, msg);
        seed[sizeof(seed) - 1] = 0;
        Sha256Hex(seed, hash);
        if (PbHashSeen(hash, 12)) return 0;
        if (pr < 5 && PbTitleSeen(title, 24)) return 0;
        {
            char idb[64], ts[32];
            NowStr(ts, sizeof(ts));
            NewId("pmsg", idb, (int)sizeof(idb));
            {
                const char* psv[12];
                char prs[8], cfs[16];
                _snprintf(prs, sizeof(prs), "%d", pr);
                _snprintf(cfs, sizeof(cfs), "%.3f", conf);
                prs[sizeof(prs) - 1] = 0;
                cfs[sizeof(cfs) - 1] = 0;
                psv[0] = idb; psv[1] = ts; psv[2] = trigger ? trigger : ""; psv[3] = title; psv[4] = msg;
                psv[5] = kind[0] ? kind : "hint"; psv[6] = prs; psv[7] = cfs; psv[8] = reason;
                psv[9] = hash; psv[10] = "notify_user"; psv[11] = ts;
                DbLock();
                ProactiveEnsureTables();
                DbRun("INSERT INTO proactive_inbox(id,ts,trigger,title,message,kind,priority,confidence,reason,hash,action,status) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?, 'new')", psv, 11);
                DbUnlock();
            }
            {
                char line[1200];
                _snprintf(line, sizeof(line), "【主动研判·%s】\n%s", title, msg);
                line[sizeof(line) - 1] = 0;
                AiChatLog("assistant", line, "proactive");
            }
            PbLog(trigger, fp, "notify_user", "", title, msg, pr, conf, reason, hash);
            return 1;
        }
    }
    if (!strcmp(type, "push_wenjian")) {
        char dev[160];
        PbClean(PbJStr(a, "device_id"), dev, (int)sizeof(dev));
        if (!c.wenjian_online) return 0;
        if (!dev[0] || strcmp(dev, c.wenjian_id) != 0) PbCopy(dev, (int)sizeof(dev), c.wenjian_id);
        if (c.fresh && c.present && pr < 4) return 0; /* 人在电脑前就没必要推手机 */
        if (c.quiet && pr < 5) return 0;
        if (conf < 0.5 && pr < 5) return 0;
        if (PbTotalActionsSince(60) >= (pr >= 5 ? 3 : 2)) return 0;
        if (PbTotalActionsSince(1440) >= 8 && pr < 5) return 0;
        {
            int coolMin = pr >= 5 ? 5 : 60;
            if (PbActionSince("push_wenjian", coolMin) > 0) return 0;
        }
        if (!title[0]) PbCopy(title, (int)sizeof(title), "犀照提示");
        _snprintf(seed, sizeof(seed), "push|%s|%s", title, msg);
        seed[sizeof(seed) - 1] = 0;
        Sha256Hex(seed, hash);
        if (PbHashSeen(hash, 12)) return 0;
        {
            cJSON* req = cJSON_CreateObject();
            char* res;
            int http = 0;
            cJSON_AddStringToObject(req, "device_id", dev);
            cJSON_AddStringToObject(req, "title", title);
            cJSON_AddStringToObject(req, "body", msg);
            cJSON_AddStringToObject(req, "kind", kind[0] ? kind : "hint");
            cJSON_AddNumberToObject(req, "priority", pr);
            res = PresencePushSendJson(req, &http);
            cJSON_Delete(req);
            if (http != 200 || !res) { if (res) free(res); return 0; }
            free(res);
            PbLog(trigger, fp, "push_wenjian", dev, title, msg, pr, conf, reason, hash);
            return 1;
        }
    }
    if (!strcmp(type, "run_agent")) {
        char cid[160], codes_csv[256] = "", tmp[256];
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(a, "agent_codes");
        int i, n;
        PbClean(PbJStr(a, "case_id"), cid, (int)sizeof(cid));
        if (!cid[0] || !arr || !cJSON_IsArray(arr)) return 0;
        n = cJSON_GetArraySize(arr);
        for (i = 0; i < n && i < 6; i++) {
            cJSON* it = cJSON_GetArrayItem(arr, i);
            const char* code = (it && cJSON_IsString(it)) ? it->valuestring : "";
            if (!PbAgentCodeValid(code)) continue;
            if (codes_csv[0]) strncat(codes_csv, ",", sizeof(codes_csv) - strlen(codes_csv) - 1);
            strncat(codes_csv, code, sizeof(codes_csv) - strlen(codes_csv) - 1);
        }
        if (!codes_csv[0]) return 0;
        {
            int exists = DbInt("SELECT COUNT(*) FROM cases WHERE id=? OR case_no=?", (const char*[]){ cid, cid }, 2);
            if (exists <= 0) return 0;
        }
        _snprintf(target, sizeof(target), "%s|%s", cid, codes_csv);
        target[sizeof(target) - 1] = 0;
        if (pr < 3 || conf < 0.6) return 0; /* 自动调度 Agent 须有明确必要性与高置信度 */
        if (PbTargetSince("run_agent", target, 60)) return 0;
        if (PbTotalActionsSince(60) >= 2) return 0;
        if (PbTotalActionsSince(1440) >= 8 && pr < 5) return 0;
        {
            PbRunJob* j = (PbRunJob*)calloc(1, sizeof(PbRunJob));
            if (!j) return 0;
            PbCopy(j->case_id, (int)sizeof(j->case_id), cid);
            PbCopy(j->codes_csv, (int)sizeof(j->codes_csv), codes_csv);
            PbCopy(j->reason, (int)sizeof(j->reason), reason[0] ? reason : "主动研判建议运行");
            {
                HANDLE th = CreateThread(NULL, 0, PbRunAgentProc, j, 0, NULL);
                if (!th) { free(j); return 0; }
                CloseHandle(th);
            }
        }
        _snprintf(tmp, sizeof(tmp), "case=%s codes=%s", cid, codes_csv);
        PbLog(trigger, fp, "run_agent", target, "主动调度 Agent", tmp, pr, conf, reason, "");
        return 1;
    }
    if (!strcmp(type, "device_command")) {
        char dev[128], action[48], dev_id[160] = "";
        const char* act_in = PbJStr(a, "action");
        cJSON* pv = cJSON_GetObjectItemCaseSensitive(a, "params");
        PbClean(PbJStr(a, "device"), dev, (int)sizeof(dev));
        PbClean(act_in, action, (int)sizeof(action));
        if (!dev[0] || !PbDevActionReadonly(action)) return 0;
        if (pr < 3 || conf < 0.6) return 0;
        if (c.busy && pr < 4) return 0;
        if (PbTotalActionsSince(60) >= 6) return 0;
        DbLock();
        ProactiveEnsureTables();
        {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT id FROM devices WHERE (id=? OR name=? OR type=?) AND "
                                   "(strftime('%s','now','localtime') - strftime('%s',COALESCE(updated_at,''))) <= 15 "
                                   "ORDER BY updated_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, dev, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, dev, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 3, dev, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) PbClipUtf8(dev_id, (int)sizeof(dev_id), PbTxt(st, 0));
                S.finalize(st);
            }
        }
        DbUnlock();
        if (!dev_id[0]) return 0;
        _snprintf(target, sizeof(target), "%s|%s", dev_id, action);
        target[sizeof(target) - 1] = 0;
        if (PbTargetSince("device_command", target, 10)) return 0;
        {
            cJSON* req = cJSON_CreateObject();
            char* res;
            cJSON_AddStringToObject(req, "device_id", dev_id);
            cJSON_AddStringToObject(req, "action", action);
            if (pv && cJSON_IsObject(pv)) cJSON_AddItemToObject(req, "params", cJSON_Duplicate(pv, 1));
            res = cJSON_PrintUnformatted(req);
            cJSON_Delete(req);
            if (!res) return 0;
            {
                char* out = DeviceOpsHandle("command", res);
                int ok = 0;
                if (out) {
                    if (strstr(out, "\"ok\":true") || strstr(out, "\"ok\": true")) ok = 1;
                    free(out);
                }
                free(res);
                if (!ok) return 0;
            }
        }
        _snprintf(msg, sizeof(msg), "已向设备 %s 主动下发 %s", dev_id, action);
        PbLog(trigger, fp, "device_command", target, "主动设备动作", msg, pr, conf, reason, "");
        return 1;
    }
    return 0; /* silent / 未知动作 */
}

/* ---------------- 态势快照 ---------------- */
/* 实质态势指纹：只纳入“真正发生变化才值得研判”的事实（案件/证据/期限临界分桶/提案/冲突/
 * 质控/入库/会议/标注/模型/生成运行/设备在线布尔等），刻意排除 now=时间、上报距今、
 * idle_sec、remain_min、近 1 小时主动行为数等易变字段 —— 否则指纹每秒都变，
 * “无变化不调用大模型”的闸门会失效，导致定时反复生成报告。 */
static void PbMatAddTable(PbSB* m, const char* tag, const char* table, const char* where) {
    char sql[256];
    int n;
    char* last = NULL;
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM \"%s\"%s%s", table,
              (where && where[0]) ? " WHERE " : "", where ? where : "");
    sql[sizeof(sql) - 1] = 0;
    n = DbInt(sql, NULL, 0);
    _snprintf(sql, sizeof(sql), "SELECT COALESCE(id,'') FROM \"%s\"%s%s ORDER BY rowid DESC LIMIT 1", table,
              (where && where[0]) ? " WHERE " : "", where ? where : "");
    sql[sizeof(sql) - 1] = 0;
    last = DbScalar(sql, NULL, 0);
    PbSbAdd(m, "%s:%d|%s;", tag, n, last ? last : "");
    free(last);
}
static void PbMaterialFp(char* out, int cap) {
    char mbuf[8192];
    PbSB m;
    if (!out || cap < 65) return;
    out[0] = 0;
    PbSbInit(&m, mbuf, (int)sizeof(mbuf));
    DbLock();
    ProactiveEnsureTables();
    /* 桌面用户：是否在座 / 忙碌 / 可见 / 语音播报（不含空闲秒数与时间戳） */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(person_present,-1), COALESCE(camera_ok,0), COALESCE(busy,0), COALESCE(visible,1), "
                               "COALESCE(voice_active,0), COALESCE(speaking,0) FROM desktop_presence WHERE id='desktop' LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                int pp = S.column_int(st, 0), cok = S.column_int(st, 1), busy = S.column_int(st, 2), vis = S.column_int(st, 3);
                int va = S.column_int(st, 4), sp = S.column_int(st, 5);
                int here = (pp == 1) ? 1 : ((pp < 0 && cok == 0) ? -1 : 0);
                PbSbAdd(&m, "desk:%d|%d|%d|%d;", here, busy, vis, (va && sp) ? 1 : 0);
            }
            S.finalize(st);
        }
    }
    /* 闻简在线数 / 警用设备在线布尔（不纳入电量/坐标/时间漂移） */
    PbSbAdd(&m, "wj:%d;", DbInt("SELECT COUNT(*) FROM device_presence WHERE (strftime('%s','now','localtime')-strftime('%s',COALESCE(last_seen_at,''))) <= 90", NULL, 0));
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COUNT(*), COALESCE(GROUP_CONCAT(id||':'||COALESCE(status,''),','),'') FROM devices "
                               "WHERE (strftime('%s','now','localtime')-strftime('%s',COALESCE(updated_at,''))) <= 15", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) PbSbAdd(&m, "dev:%d|%s;", S.column_int(st, 0), PbTxt(st, 1));
            S.finalize(st);
        }
    }
    /* 案件骨架：类型 + 证据/缺哈希/未结期限/待确认提案/时间线最大 seq */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(type,'') FROM cases ORDER BY datetime(COALESCE(updated_at,created_at,'')) DESC LIMIT 3", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                char cid[160], ctyp[64];
                PbClipUtf8(cid, (int)sizeof(cid), PbTxt(st, 0));
                PbClipUtf8(ctyp, (int)sizeof(ctyp), PbTxt(st, 1));
                PbSbAdd(&m, "case:%s:%s/%d/%d/%d/%d/%d;", cid, ctyp,
                        DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ cid }, 1),
                        DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", (const char*[]){ cid }, 1),
                        DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE'", (const char*[]){ cid }, 1),
                        DbInt("SELECT COUNT(*) FROM agent_proposals WHERE case_id=? AND status='pending'", (const char*[]){ cid }, 1),
                        DbInt("SELECT COALESCE(MAX(seq),0) FROM case_events WHERE case_id=?", (const char*[]){ cid }, 1));
            }
            S.finalize(st);
        }
    }
    /* 期限：仅临界分桶（已超期 / 4h / 12h / 24h / 72h），剩余分钟数变化不改变指纹 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id, CASE WHEN due_at < datetime('now','localtime') THEN 'OVER' "
                "WHEN due_at < datetime('now','localtime','+4 hours') THEN '4H' "
                "WHEN due_at < datetime('now','localtime','+12 hours') THEN '12H' "
                "WHEN due_at < datetime('now','localtime','+24 hours') THEN '24H' ELSE '72H' END "
                "FROM deadlines WHERE COALESCE(status,'')<>'DONE' AND due_at <= datetime('now','localtime','+72 hours') "
                "ORDER BY id LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) PbSbAdd(&m, "dl:%s=%s;", PbTxt(st, 0), PbTxt(st, 1));
            S.finalize(st);
        }
    }
    /* 各表计数与最近一条记录 ID（记录新增/变化；不取时间戳） */
    PbMatAddTable(&m, "ev", "evidence", NULL);
    PbMatAddTable(&m, "doc", "documents", NULL);
    PbMatAddTable(&m, "ing", "ingested_files", NULL);
    PbMatAddTable(&m, "meet", "meetings", NULL);
    PbMatAddTable(&m, "ann", "scene_annotations", NULL);
    PbMatAddTable(&m, "model", "scene_models", NULL);
    PbMatAddTable(&m, "pt", "portrait_sketches", NULL);
    PbMatAddTable(&m, "cap", "mobile_captures", NULL);
    PbMatAddTable(&m, "prop", "agent_proposals", "status='pending'");
    PbMatAddTable(&m, "kgc", "kg_conflicts", "COALESCE(status,'')='pending'");
    PbSbAdd(&m, "qc:%d;", DbInt("SELECT COUNT(*) FROM interrogation_qc_alerts WHERE severity='critical'", NULL, 0));
    {
        char* lr = DbScalar("SELECT COALESCE(run_id,'')||':'||COALESCE(status,'') FROM agent_runs ORDER BY rowid DESC LIMIT 1", NULL, 0);
        int rn = DbInt("SELECT COUNT(*) FROM agent_runs", NULL, 0);
        PbSbAdd(&m, "run:%d|%s;", rn, lr ? lr : "");
        free(lr);
    }
    DbUnlock();
    Sha256Hex(mbuf, out);
}

static char* PbBuildSnapshot(const char* trigger, char* fp_out, int fc) {
    char* buf = (char*)malloc(20000);
    PbSB sb;
    char now[32];
    int hour = PbHour();
    if (!buf) return NULL;
    PbSbInit(&sb, buf, 20000);
    NowStr(now, sizeof(now));
    PbSbAdd(&sb, "[时间] now=%s hour=%d 安静时段=%s\n", now, hour, PbQuietHour() ? "是(23:00-07:00)" : "否");
    PbSbAdd(&sb, "[触发] %s\n", trigger ? trigger : "heartbeat");
    DbLock();
    ProactiveEnsureTables();
    /* 桌面用户在场 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT person_present, face_count, camera_ok, ambient, motion, idle_sec, visible, page, module, "
                               "voice_active, speaking, busy, (strftime('%s','now','localtime')-strftime('%s',ts)) "
                               "FROM desktop_presence WHERE id='desktop' LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            if (S.step(st) == SQLITE_ROW) {
                PbSbAdd(&sb, "\n[桌面用户] 上报距今=%ds person_present=%d(1=摄像头看到人,0=无人,-1=未知) face_count=%d camera_ok=%d "
                             "ambient=%.2f motion=%.2f idle_sec=%d visible=%d page=%s module=%s voice_active=%d speaking=%d busy=%d\n",
                        S.column_int(st, 12), S.column_int(st, 0), S.column_int(st, 1), S.column_int(st, 2),
                        atof(PbTxt(st, 3)), atof(PbTxt(st, 4)), S.column_int(st, 5), S.column_int(st, 6),
                        PbTxt(st, 7), PbTxt(st, 8), S.column_int(st, 9), S.column_int(st, 10), S.column_int(st, 11));
            }
            S.finalize(st);
        }
    }
    /* 闻简设备 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT device_id, COALESCE(device_name,''), COALESCE(app,''), COALESCE(page,''), COALESCE(activity,''), "
                               "COALESCE(case_title,''), (strftime('%s','now','localtime')-strftime('%s',COALESCE(last_seen_at,''))) "
                               "FROM device_presence ORDER BY datetime(COALESCE(last_seen_at,'')) DESC LIMIT 3", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                int age = S.column_int(st, 6);
                if (!any) { PbSbAdd(&sb, "\n[闻简设备列表]\n"); any = 1; }
                PbSbAdd(&sb, "  - device_id=%s name=%s online=%d(age=%ds) app=%s page=%s activity=%s case_title=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), age <= 90 ? 1 : 0, age, PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4), PbTxt(st, 5));
            }
            S.finalize(st);
            if (!any) PbSbAdd(&sb, "\n[闻简设备列表] 暂无\n");
        }
    }
    /* 警用设备遥测 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(type,''), COALESCE(name,''), COALESCE(status,''), COALESCE(battery,0), "
                               "COALESCE(link,''), COALESCE(camera,''), "
                               "CASE WHEN (strftime('%s','now','localtime')-strftime('%s',COALESCE(updated_at,''))) <= 15 THEN 1 ELSE 0 END "
                               "FROM devices ORDER BY updated_at DESC LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "\n[警用设备(无人机/机器狗)]\n"); any = 1; }
                PbSbAdd(&sb, "  - id=%s type=%s name=%s status=%s battery=%.0f online=%d link=%s camera=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), atof(PbTxt(st, 4)), S.column_int(st, 7),
                        PbTxt(st, 5), PbTxt(st, 6));
            }
            S.finalize(st);
        }
    }
    /* 最近案件概览 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_no,''), COALESCE(title,''), COALESCE(status,''), COALESCE(type,'') "
                               "FROM cases ORDER BY datetime(COALESCE(updated_at,created_at,'')) DESC LIMIT 3", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                char cid[160];
                int evc, dlc, pnc;
                PbClipUtf8(cid, (int)sizeof(cid), PbTxt(st, 0));
                if (!any) { PbSbAdd(&sb, "\n[最近案件]\n"); any = 1; }
                st = st; /* keep */
                evc = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){ cid }, 1);
                dlc = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND COALESCE(status,'')<>'DONE'", (const char*[]){ cid }, 1);
                pnc = DbInt("SELECT COUNT(*) FROM agent_proposals WHERE case_id=? AND status='pending'", (const char*[]){ cid }, 1);
                PbSbAdd(&sb, "  - case_id=%s case_no=%s title=%s status=%s type=%s 证据=%d 未结期限=%d 待确认提案=%d\n",
                        cid, PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4), evc, dlc, pnc);
            }
            S.finalize(st);
        }
    }
    /* 期限 */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT d.id, COALESCE(d.case_id,''), COALESCE(c.title,''), COALESCE(d.node_type,''), COALESCE(d.due_at,''), "
                               "CAST((strftime('%s',d.due_at)-strftime('%s','now','localtime'))/60 AS INTEGER) "
                               "FROM deadlines d LEFT JOIN cases c ON c.id=d.case_id "
                               "WHERE COALESCE(d.status,'')<>'DONE' AND d.due_at <= datetime('now','localtime','+72 hours') "
                               "ORDER BY d.due_at LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                int mins = S.column_int(st, 5);
                if (!any) { PbSbAdd(&sb, "\n[期限预警(<=72h)]\n"); any = 1; }
                PbSbAdd(&sb, "  - deadline_id=%s case_id=%s case_title=%s node_type=%s due_at=%s remain_min=%d%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4), mins, mins < 0 ? "(已超期)" : "");
            }
            S.finalize(st);
        }
    }
    /* 证据/提案/KG/质控/事件/入库/会议/采集/标注/运行/对话/最近主动 */
    {
        int ev_total = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        int ev_nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE COALESCE(hash,'')=''", NULL, 0);
        int ev_recent = DbInt("SELECT COUNT(*) FROM evidence WHERE datetime(COALESCE(collected_at,'')) >= datetime('now','localtime','-24 hours')", NULL, 0);
        PbSbAdd(&sb, "\n[证据] 总数=%d 缺哈希=%d 近24h新增=%d\n", ev_total, ev_nohash, ev_recent);
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_id,''), COALESCE(tool,''), COALESCE(args,''), COALESCE(created_at,'') "
                               "FROM agent_proposals WHERE status='pending' ORDER BY created_at DESC LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[待确认提案 pending]\n"); any = 1; }
                PbSbAdd(&sb, "  - proposal_id=%s case_id=%s tool=%s args=%s created_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4));
            }
            S.finalize(st);
        }
    }
    {
        int kg = DbInt("SELECT COUNT(*) FROM kg_conflicts WHERE status='pending'", NULL, 0);
        int qc = DbInt("SELECT COUNT(*) FROM interrogation_qc_alerts WHERE severity='critical' AND COALESCE(status,'open') NOT IN ('resolved','closed','dismissed')", NULL, 0);
        PbSbAdd(&sb, "[KG冲突 pending]=%d [审讯质控 critical 未处理]=%d\n", kg, qc);
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''), COALESCE(kind,''), COALESCE(detail,''), COALESCE(at,'') "
                               "FROM case_events ORDER BY seq DESC LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[最近案件事件]\n"); any = 1; }
                PbSbAdd(&sb, "  - at=%s case_id=%s kind=%s detail=%s\n", PbTxt(st, 3), PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2));
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_id,''), COALESCE(name,''), COALESCE(kind,''), COALESCE(created_at,'') "
                               "FROM ingested_files ORDER BY created_at DESC LIMIT 3", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[最近文件入库]\n"); any = 1; }
                PbSbAdd(&sb, "  - file_id=%s case_id=%s name=%s kind=%s created_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4));
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_id,''), COALESCE(title,''), COALESCE(status,''), COALESCE(created_at,'') "
                               "FROM meetings ORDER BY created_at DESC LIMIT 2", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[最近会议/审讯]\n"); any = 1; }
                PbSbAdd(&sb, "  - meeting_id=%s case_id=%s title=%s status=%s created_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4));
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_id,''), COALESCE(kind,''), COALESCE(label,''), COALESCE(created_at,'') "
                               "FROM scene_annotations ORDER BY created_at DESC LIMIT 2", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[最近现场标注]\n"); any = 1; }
                PbSbAdd(&sb, "  - annotation_id=%s case_id=%s kind=%s label=%s created_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4));
            }
            S.finalize(st);
        }
    }
    /* 模拟画像/现场还原图成果（不含 png_b64；表不存在时 prepare 失败静默跳过） */
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id, COALESCE(case_id,''), COALESCE(target_type,''), COALESCE(name,''), "
                               "COALESCE(substr(note,1,120),''), COALESCE(updated_at,created_at,'') "
                               "FROM portrait_sketches ORDER BY COALESCE(updated_at,created_at,'') DESC, rowid DESC LIMIT 4",
                         -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[模拟画像成果]\n"); any = 1; }
                PbSbAdd(&sb, "  - portrait_id=%s case_id=%s target_type=%s name=%s note=%s updated_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4), PbTxt(st, 5));
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT run_id, COALESCE(case_id,''), COALESCE(trigger,''), COALESCE(status,''), "
                               "COALESCE(agent_codes,''), COALESCE(created_at,'') FROM agent_runs ORDER BY created_at DESC LIMIT 2",
                         -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                if (!any) { PbSbAdd(&sb, "[最近Agent编排运行]\n"); any = 1; }
                PbSbAdd(&sb, "  - run_id=%s case_id=%s trigger=%s status=%s codes=%s created_at=%s\n",
                        PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), PbTxt(st, 3), PbTxt(st, 4), PbTxt(st, 5));
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT role, COALESCE(content,''), COALESCE(channel,''), COALESCE(created_at,'') "
                               "FROM chat_messages WHERE COALESCE(case_id,'')='' ORDER BY rowid DESC LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                char line[260];
                PbClipUtf8(line, (int)sizeof(line), PbTxt(st, 1));
                if (!any) { PbSbAdd(&sb, "[最近对话]\n"); any = 1; }
                PbSbAdd(&sb, "  - %s(%s) %s: %s\n", PbTxt(st, 0), PbTxt(st, 2), PbTxt(st, 3), line);
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT ts, action, COALESCE(title,''), COALESCE(message,'') FROM proactive_log ORDER BY id DESC LIMIT 5",
                         -1, &st, NULL) == SQLITE_OK) {
            int any = 0;
            while (S.step(st) == SQLITE_ROW) {
                char line[220];
                PbClipUtf8(line, (int)sizeof(line), PbTxt(st, 3));
                if (!any) { PbSbAdd(&sb, "[最近主动行为(避免重复)]\n"); any = 1; }
                PbSbAdd(&sb, "  - ts=%s action=%s title=%s msg=%s\n", PbTxt(st, 0), PbTxt(st, 1), PbTxt(st, 2), line);
            }
            S.finalize(st);
        }
    }
    PbSbAdd(&sb, "[近1小时主动行为数]=%d\n", PbTotalActionsSince(60));
    DbUnlock();
    if (fp_out && fc >= 65) PbMaterialFp(fp_out, fc);
    return buf;
}

/* ---------------- 系统提示词 ---------------- */
static const char* PB_SYSTEM =
    "你是「犀照·刑侦全流程 AI 办案中枢」的主动研判大脑。你不回答用户提问，而是持续观察全局态势，自主判断此刻最值得做的一件事，或者保持安静。\n"
    "核心原则：\n"
    "1. 宁缺毋滥，绝大多数时刻应返回 actions=[]（沉默）。只在确实有信息增量、对办案/期限/证据/现场/文书/设备/人员协同有真实帮助时行动；绝不重复用户已知信息，绝不刷屏，同一件事不反复提醒。\n"
    "2. 综合研判：案件进展（证据缺口/期限/待确认提案/KG冲突/审讯质控/文书/会议纪要/现场标注/入库文件/模拟画像成果与现场还原图）、警用无人机与机器狗遥测、闻简设备在线与当前页面活动、桌面用户是否在座（摄像头人脸检测 person_present、空闲秒数 idle_sec、当前页面/模块、是否在语音/会议/三维扫描 busy）、当前时间与安静时段、最近主动行为记录。\n"
    "3. 聪明地决定方式：\n"
    "   - 用户在座且空闲、不忙：可 notify_user（给桌面用户一句简短、具体、可执行的中文提醒，说明事项与建议，不超过 2 句，带真实案件名/事项）；\n"
    "   - 用户不在座（idle_sec 很大或 person_present=0）或正在外勤（闻简设备在线）：优先 push_wenjian 把有用信息推到闻简手机（severity 高时尤其如此）；人在电脑前时不要重复推手机；\n"
    "   - 用户正在会议/审讯录音/扫描/语音播报（busy=1 或 voice_active=1 且 speaking=1）：除非期限<=2h、已超期、审讯质控 critical 等紧急情况（priority=5），否则沉默；\n"
    "   - 安静时段 23:00-07:00：除 priority=5 外不要 notify_user；\n"
    "   - 用户刚回到座位（触发=user_present）：若无重要事项就安静；若有可给一句极简近况（如最紧要的期限/待确认提案/新进展）；\n"
    "   - 确实需要警务分析时可用 run_agent（case_id 必须来自快照，agent_codes 只能从下方清单选，通常 1-3 个）；\n"
    "   - 设备主动动作非常克制：仅允许只读/观察类动作（camera_photo / camera_video_start / camera_video_stop / hover / stop / stand / lie），且设备必须 online=1 且确有现场需要；不确定就不要下指令。\n"
    "4. 事实约束：只能引用态势快照中真实出现的 case_id / evidence / deadline_id / proposal_id / device_id / meeting_id 等 ID 与名称、状态、数量；不得编造任何数据、时间、人名、地点或结果。\n"
    "5. 动作类型（一次最多 1 个；无动作返回空数组）：\n"
    "   - {\"type\":\"notify_user\",\"title\":\"短标题\",\"message\":\"给用户的话\",\"kind\":\"info|hint|action\",\"priority\":1-5,\"confidence\":0.0-1.0,\"reason\":\"为什么现在说\"}\n"
    "   - {\"type\":\"push_wenjian\",\"device_id\":\"快照中的在线闻简 device_id\",\"title\":\"短标题\",\"message\":\"推送到手机的话\",\"kind\":\"info|hint|action\",\"priority\":1-5,\"confidence\":0.0-1.0,\"reason\":\"...\"}\n"
    "   - {\"type\":\"run_agent\",\"case_id\":\"快照中真实 case_id\",\"agent_codes\":[\"intake\"],\"reason\":\"...\",\"priority\":1-5,\"confidence\":0.0-1.0}\n"
    "   - {\"type\":\"device_command\",\"device\":\"快照中在线设备 id 或名称\",\"action\":\"camera_photo|hover|...\",\"params\":{},\"reason\":\"...\",\"priority\":1-5,\"confidence\":0.0-1.0}\n"
    "6. 服务端还会做硬性闸门（无新增态势不调用你、安静时段/忙碌/冷却/去重/每小时上限/消息 12 小时去重等），违反规则的动作会被丢弃；请据此给出真正值得、且只值得做一次的动作。\n"
    "7. 聪明判断，绝不像定时播报机器：\n"
    "   1) 先对比快照里的新事实（最近案件事件/入库/标注/会议/期限桶/待确认提案/KG冲突/审讯质控/证据）与“[最近主动行为(避免重复)]”，只有出现【新的、尚未提醒过的】实质变化（新证据、新入库、新标注、新纪要、新提案、新冲突、期限跨入 72h/24h/12h/4h/已超期桶、新的 critical 质控）时才考虑行动；\n"
    "   2) 触发=heartbeat（定时自检）时默认沉默（actions=[]），除非发现此前从未提醒过的紧急风险（超期、2 小时内到期、critical 质控、审计链异常等）；\n"
    "   3) 最近主动行为里出现过同一事项/同一案件同类提醒时，必须沉默，不得换个说法重复报告；同一件事 24 小时内最多提醒一次；\n"
    "   4) 仅有时间推移、例行状态或微小数量波动时不要提醒；\n"
    "   5) run_agent 只在你判断确实需要新的专业分析且用户尚未提出时使用（一次最多 1-3 个 Agent，同一案件同一组 Agent 1 小时内不重复）；其余分析请在消息里建议用户自行发起，不要擅自调度。\n"
    "8. 只输出一个严格 JSON 对象，禁止 Markdown 代码块与额外文字：{\"actions\":[...],\"reasoning\":\"一句总判断\"}。\n";

static const char* PB_AGENT_LIST =
    "intake=接处警, filing=受立案, intelligence=情报, portrait=画像, scene=勘查, reconstruction=重建, video=视频, "
    "cyber=电子数据, interrogation=审讯, evidence=证据, finance=资金, property=财物, deadline=期限, document=文书, "
    "dossier=组卷, supervision=监督, command=指挥, training=培训";

static cJSON* PbParseFirstObj(const char* s) {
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
        int depth = 0, inStr = 0, esc = 0;
        const char* end = NULL;
        if (*p != '{') continue;
        for (const char* q = p; *q; q++) {
            char c = *q;
            if (inStr) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') inStr = 0;
            } else {
                if (c == '"') inStr = 1;
                else if (c == '{') depth++;
                else if (c == '}') { depth--; if (depth == 0) { end = q; break; } }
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

/* ---------------- 确定性兜底规则（LLM 不可用/失败时） ---------------- */
static int PbFallback(const char* trigger, const char* fp) {
    PbCtx c;
    PbLoadCtx(&c);
    if (!c.fresh && !c.wenjian_online) return 0;
    /* 1) 超期 / 2 小时内到期：紧急 */
    {
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE COALESCE(status,'')<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        int urgent = DbInt("SELECT COUNT(*) FROM deadlines WHERE COALESCE(status,'')<>'DONE' AND due_at >= datetime('now','localtime') AND due_at <= datetime('now','localtime','+2 hours')", NULL, 0);
        if (overdue > 0 || urgent > 0) {
            char did[80] = "", cid[160] = "", ct[160] = "", node[80] = "", due[40] = "";
            int mins = 0;
            DbLock();
            {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT d.id, COALESCE(d.case_id,''), COALESCE(c.title,''), COALESCE(d.node_type,''), "
                                       "COALESCE(d.due_at,''), CAST((strftime('%s',d.due_at)-strftime('%s','now','localtime'))/60 AS INTEGER) "
                                       "FROM deadlines d LEFT JOIN cases c ON c.id=d.case_id WHERE COALESCE(d.status,'')<>'DONE' AND "
                                       "d.due_at <= datetime('now','localtime','+2 hours') ORDER BY d.due_at LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    if (S.step(st) == SQLITE_ROW) {
                        PbClipUtf8(did, (int)sizeof(did), PbTxt(st, 0));
                        PbClipUtf8(cid, (int)sizeof(cid), PbTxt(st, 1));
                        PbClipUtf8(ct, (int)sizeof(ct), PbTxt(st, 2));
                        PbClipUtf8(node, (int)sizeof(node), PbTxt(st, 3));
                        PbClipUtf8(due, (int)sizeof(due), PbTxt(st, 4));
                        mins = S.column_int(st, 5);
                    }
                    S.finalize(st);
                }
            }
            DbUnlock();
            {
                cJSON* a = cJSON_CreateObject();
                char title[80], msg[600];
                _snprintf(title, sizeof(title), "期限告急%s", overdue > 0 ? "（已超期）" : "（2 小时内到期）");
                _snprintf(msg, sizeof(msg), "%s 的「%s」期限 %s（截止 %s），建议立即办理并核对材料。",
                          ct[0] ? ct : "当前案件", node[0] ? node : "法定", mins < 0 ? "已超期" : "即将到期", due);
                msg[sizeof(msg) - 1] = 0;
                cJSON_AddStringToObject(a, "type", "notify_user");
                cJSON_AddStringToObject(a, "title", title);
                cJSON_AddStringToObject(a, "message", msg);
                cJSON_AddStringToObject(a, "kind", "action");
                cJSON_AddNumberToObject(a, "priority", 5);
                cJSON_AddNumberToObject(a, "confidence", 0.95);
                cJSON_AddStringToObject(a, "reason", "确定性规则：期限超期/2h内");
                if (PbTryExecute(trigger, fp, a)) { cJSON_Delete(a); return 1; }
                cJSON_Delete(a);
                if (c.wenjian_online) {
                    cJSON* p = cJSON_CreateObject();
                    cJSON_AddStringToObject(p, "type", "push_wenjian");
                    cJSON_AddStringToObject(p, "device_id", c.wenjian_id);
                    cJSON_AddStringToObject(p, "title", title);
                    cJSON_AddStringToObject(p, "message", msg);
                    cJSON_AddStringToObject(p, "kind", "action");
                    cJSON_AddNumberToObject(p, "priority", 5);
                    cJSON_AddNumberToObject(p, "confidence", 0.95);
                    cJSON_AddStringToObject(p, "reason", "确定性规则：期限超期/2h内，推送到闻简");
                    if (PbTryExecute(trigger, fp, p)) { cJSON_Delete(p); return 1; }
                    cJSON_Delete(p);
                }
            }
        }
    }
    /* 2) 待确认提案 */
    {
        int pend = DbInt("SELECT COUNT(*) FROM agent_proposals WHERE status='pending'", NULL, 0);
        if (pend > 0 && c.fresh && c.present && !c.busy) {
            char tool[80] = "", pid[80] = "";
            DbLock();
            {
                sqlite3_stmt* st = NULL;
                if (S.prepare_v2(g_db, "SELECT id, COALESCE(tool,'') FROM agent_proposals WHERE status='pending' ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                    if (S.step(st) == SQLITE_ROW) { PbClipUtf8(pid, (int)sizeof(pid), PbTxt(st, 0)); PbClipUtf8(tool, (int)sizeof(tool), PbTxt(st, 1)); }
                    S.finalize(st);
                }
            }
            DbUnlock();
            {
                cJSON* a = cJSON_CreateObject();
                char msg[400];
                _snprintf(msg, sizeof(msg), "有 %d 项待确认提案（最近：%s），请到「Agent 编排」确认或拒绝后再继续写入。", pend, tool[0] ? tool : "写操作");
                msg[sizeof(msg) - 1] = 0;
                cJSON_AddStringToObject(a, "type", "notify_user");
                cJSON_AddStringToObject(a, "title", "待确认提案");
                cJSON_AddStringToObject(a, "message", msg);
                cJSON_AddStringToObject(a, "kind", "action");
                cJSON_AddNumberToObject(a, "priority", 3);
                cJSON_AddNumberToObject(a, "confidence", 0.9);
                cJSON_AddStringToObject(a, "reason", "确定性规则：待确认提案提醒");
                if (PbTryExecute(trigger, fp, a)) { cJSON_Delete(a); return 1; }
                cJSON_Delete(a);
            }
        }
    }
    /* 3) 近 1 小时新入库/新采集 → 一句近况（仅有人在场且不忙时，且冷却/去重生效） */
    {
        int ing = DbInt("SELECT COUNT(*) FROM ingested_files WHERE datetime(COALESCE(created_at,'')) >= datetime('now','localtime','-1 hours')", NULL, 0);
        int cap = DbInt("SELECT COUNT(*) FROM mobile_captures WHERE datetime(COALESCE(created_at,'')) >= datetime('now','localtime','-1 hours')", NULL, 0);
        if ((ing + cap) > 0 && c.fresh && c.present && !c.busy) {
            cJSON* a = cJSON_CreateObject();
            char msg[300];
            _snprintf(msg, sizeof(msg), "近 1 小时新增文件入库 %d 个、现场移动采集 %d 条，如需分析可在对应模块查看或直接告诉我。", ing, cap);
            msg[sizeof(msg) - 1] = 0;
            cJSON_AddStringToObject(a, "type", "notify_user");
            cJSON_AddStringToObject(a, "title", "新增材料");
            cJSON_AddStringToObject(a, "message", msg);
            cJSON_AddStringToObject(a, "kind", "hint");
            cJSON_AddNumberToObject(a, "priority", 2);
            cJSON_AddNumberToObject(a, "confidence", 0.8);
            cJSON_AddStringToObject(a, "reason", "确定性规则：新入库/采集提醒");
            if (PbTryExecute(trigger, fp, a)) { cJSON_Delete(a); return 1; }
            cJSON_Delete(a);
        }
    }
    /* 4) 已保存模拟画像但缺少后续联动（无现场还原图、无推演沙盘记录、无动态还原脚本生成记录）→ 主动下一步建议 */
    if (c.fresh && c.present && !c.busy) {
        int hasSbx = DbInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name='sandbox_runs'", NULL, 0);
        char sqlp[1200];
        char pcid[160] = "", ptitle[200] = "", pid[80] = "", pname[200] = "", ptype[48] = "";
        int pn = 0;
        _snprintf(sqlp, sizeof(sqlp),
                  "SELECT p.case_id, COUNT(*), COALESCE((SELECT c.title FROM cases c WHERE c.id=p.case_id),''), "
                  "COALESCE((SELECT p2.id FROM portrait_sketches p2 WHERE p2.case_id=p.case_id ORDER BY COALESCE(p2.updated_at,p2.created_at,'') DESC, p2.rowid DESC LIMIT 1),''), "
                  "COALESCE((SELECT p3.name FROM portrait_sketches p3 WHERE p3.case_id=p.case_id ORDER BY COALESCE(p3.updated_at,p3.created_at,'') DESC, p3.rowid DESC LIMIT 1),''), "
                  "COALESCE((SELECT p4.target_type FROM portrait_sketches p4 WHERE p4.case_id=p.case_id ORDER BY COALESCE(p4.updated_at,p4.created_at,'') DESC, p4.rowid DESC LIMIT 1),'') "
                  "FROM portrait_sketches p WHERE COALESCE(p.case_id,'')<>'' "
                  "AND (SELECT COUNT(*) FROM portrait_sketches px WHERE px.case_id=p.case_id AND COALESCE(px.target_type,'')='scene')=0 "
                  "%s "
                  "AND NOT EXISTS (SELECT 1 FROM audit_events ae WHERE ae.action='SCENE_REENACT_AI' AND ae.resource='case' AND ae.resource_id=p.case_id) "
                  "GROUP BY p.case_id ORDER BY MAX(COALESCE(p.updated_at,p.created_at,'')) DESC LIMIT 1",
                  hasSbx ? "AND NOT EXISTS (SELECT 1 FROM sandbox_runs sr WHERE sr.case_id=p.case_id)" : "");
        sqlp[sizeof(sqlp) - 1] = 0;
        DbLock();
        {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, sqlp, -1, &st, NULL) == SQLITE_OK) {
                if (S.step(st) == SQLITE_ROW) {
                    PbClipUtf8(pcid, (int)sizeof(pcid), PbTxt(st, 0));
                    pn = S.column_int(st, 1);
                    PbClipUtf8(ptitle, (int)sizeof(ptitle), PbTxt(st, 2));
                    PbClipUtf8(pid, (int)sizeof(pid), PbTxt(st, 3));
                    PbClipUtf8(pname, (int)sizeof(pname), PbTxt(st, 4));
                    PbClipUtf8(ptype, (int)sizeof(ptype), PbTxt(st, 5));
                }
                S.finalize(st);
            }
        }
        DbUnlock();
        if (pcid[0] && pn > 0) {
            cJSON* a = cJSON_CreateObject();
            char msg[700], title[80];
            _snprintf(title, sizeof(title), "画像可联动下一步");
            _snprintf(msg, sizeof(msg),
                      "「%s」已有 %d 张模拟画像（最近：%s·%s，画像 %s），尚未开展现场还原/言景核验/动态重演/推演沙盘；可在模拟画像室一键生成现场还原图，或用画像开展言景核验、动态还原与推演沙盘研判。",
                      ptitle[0] ? ptitle : pcid, pn, ptype[0] ? ptype : "suspect", pname[0] ? pname : "未命名", pid[0] ? pid : "—");
            msg[sizeof(msg) - 1] = 0;
            title[sizeof(title) - 1] = 0;
            cJSON_AddStringToObject(a, "type", "notify_user");
            cJSON_AddStringToObject(a, "title", title);
            cJSON_AddStringToObject(a, "message", msg);
            cJSON_AddStringToObject(a, "kind", "hint");
            cJSON_AddNumberToObject(a, "priority", 2);
            cJSON_AddNumberToObject(a, "confidence", 0.85);
            cJSON_AddStringToObject(a, "reason", "确定性规则：已有模拟画像但缺少现场还原/言景核验/动态还原/推演沙盘联动");
            if (PbTryExecute(trigger, fp, a)) { cJSON_Delete(a); return 1; }
            cJSON_Delete(a);
        }
    }
    return 0;
}

/* ---------------- 单次评估 ---------------- */
static int PbGetSetting(const char* k, char* out, int cap) {
    char* v;
    DbLock();
    v = DbScalar("SELECT COALESCE(v,'') FROM app_settings WHERE k=?", (const char*[]){ k }, 1);
    DbUnlock();
    if (v) { PbCopy(out, cap, v); free(v); return 1; }
    out[0] = 0;
    return 0;
}
static void PbSetSetting(const char* k, const char* v) {
    const char* ps[2] = { k, v ? v : "" };
    DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps, 2);
}

static void PbTick(const char* trigger) {
    PbCtx c;
    char fp[65] = "";
    char* snap;
    char lastFp[80] = "", lastAt[40] = "";
    int lastAge = 999999;
    char trg[32];
    PbCopy(trg, (int)sizeof(trg), trigger ? trigger : "heartbeat");
    PbLoadCtx(&c);
    /* 无任何在场设备（桌面 10 分钟无上报且无在线闻简）则不做任何评估，避免无人时刷 token */
    if (!c.fresh && !c.wenjian_online) return;
    snap = PbBuildSnapshot(trg, fp, (int)sizeof(fp));
    if (!snap) return;
    PbGetSetting("proactive_brain_fp", lastFp, (int)sizeof(lastFp));
    PbGetSetting("proactive_brain_at", lastAt, (int)sizeof(lastAt));
    if (lastAt[0]) {
        lastAge = DbInt("SELECT CAST((strftime('%s','now','localtime')-strftime('%s',?)) AS INTEGER)", (const char*[]){ lastAt }, 1);
    }
    if (lastFp[0] && !strcmp(lastFp, fp)) {
        /* 指纹无变化：心跳直接跳过；事件/在场触发在 5 分钟内也跳过（user_present/away 允许 60s 后重评） */
        if (!strcmp(trg, "heartbeat")) { free(snap); return; }
        if (!strcmp(trg, "user_present") || !strcmp(trg, "user_away")) {
            if (lastAge >= 0 && lastAge < 60) { free(snap); return; }
        } else if (lastAge >= 0 && lastAge < 300) { free(snap); return; }
    }
    if (lastAge >= 0 && lastAge < 15) { free(snap); return; } /* 防抖：LLM 调用至少间隔 15s */

    /* 首次评估（无历史指纹）：不调用大模型生成开场播报，仅用确定性规则处理真正紧急项 */
    if (!lastFp[0]) {
        PbFallback(trg, fp);
        PbSetSetting("proactive_brain_fp", fp);
        {
            char ts0[32];
            NowStr(ts0, sizeof(ts0));
            PbSetSetting("proactive_brain_at", ts0);
        }
        free(snap);
        return;
    }

    {
        int done = 0;
        int llmOk = 0;
        if (AiHasDeepSeek()) {
            char* user = (char*)malloc(strlen(snap) + 4096);
            char* out = (char*)malloc(65536);
            if (user && out) {
                _snprintf(user, strlen(snap) + 4096,
                    "%s\n[Agent代码清单(run_agent)]\n%s\n[设备动作白名单(device_command)]\ncamera_photo, camera_video_start, "
                    "camera_video_stop, hover, stop, stand, lie\n"
                    "[提醒] 没有真正值得做的事请返回 {\"actions\":[],\"reasoning\":\"...\"}。\n",
                    snap, PB_AGENT_LIST);
                user[strlen(snap) + 4095] = 0;
                {
                    char err[400] = "";
                    if (AiJsonSimpleRole("summary", "", PB_SYSTEM, user, out, 65536, err, sizeof(err))) {
                        cJSON* root = PbParseFirstObj(out);
                        if (root) {
                            cJSON* acts = cJSON_GetObjectItemCaseSensitive(root, "actions");
                            if (acts && cJSON_IsArray(acts)) {
                                cJSON* it = NULL;
                                llmOk = 1;
                                cJSON_ArrayForEach(it, acts) {
                                    if (!cJSON_IsObject(it)) continue;
                                    if (PbTryExecute(trg, fp, it)) { done = 1; break; }
                                }
                            } else if (acts == NULL) {
                                /* 允许模型只返回 reasoning 表示沉默 */
                                llmOk = 1;
                            }
                            cJSON_Delete(root);
                        }
                    }
                }
            }
            if (user) free(user);
            if (out) free(out);
        }
        /* 只有 LLM 未配置/调用失败/输出非法时才走确定性兜底；LLM 合法沉默则尊重其判断 */
        if (!done && !llmOk) PbFallback(trg, fp);
    }
    PbSetSetting("proactive_brain_fp", fp);
    {
        char ts[32];
        NowStr(ts, sizeof(ts));
        PbSetSetting("proactive_brain_at", ts);
    }
    free(snap);
}

/* ---------------- 线程 ---------------- */
static volatile int g_brain_run = 0;
static volatile int g_brain_kick = 0;
static char g_kick_trigger[32] = "";
static CRITICAL_SECTION g_brain_lock;
static int g_brain_lock_ok = 0;
static HANDLE g_brain_thread = NULL;

static void PbSetKick(const char* trigger) {
    if (g_brain_lock_ok) EnterCriticalSection(&g_brain_lock);
    g_brain_kick = 1;
    PbCopy(g_kick_trigger, (int)sizeof(g_kick_trigger), trigger && trigger[0] ? trigger : "event");
    if (g_brain_lock_ok) LeaveCriticalSection(&g_brain_lock);
}
void ProactiveBrainKick(const char* trigger) {
    if (!g_brain_run) return;
    PbSetKick(trigger);
}

static DWORD WINAPI PbBrainThreadProc(LPVOID p) {
    ULONGLONG lastTick = GetTickCount64();
    int interval = 0;
    (void)p;
    {
        char ev[32] = "";
        DWORD n = GetEnvironmentVariableA("XIZHAO_BRAIN_INTERVAL_MS", ev, sizeof(ev));
        interval = (n > 0 && ev[0]) ? atoi(ev) : 300000;
        if (interval < 15000) interval = 15000;
    }
    /* 启动后先等 5 秒，避免占用启动带宽 */
    for (int i = 0; i < 10 && g_brain_run; i++) Sleep(500);
    while (g_brain_run) {
        int kick = 0;
        char trg[32] = "";
        ULONGLONG now = GetTickCount64();
        if (g_brain_kick) {
            if (g_brain_lock_ok) EnterCriticalSection(&g_brain_lock);
            kick = g_brain_kick;
            g_brain_kick = 0;
            if (kick) PbCopy(trg, (int)sizeof(trg), g_kick_trigger);
            if (g_brain_lock_ok) LeaveCriticalSection(&g_brain_lock);
        }
        if (kick || now - lastTick >= (ULONGLONG)interval) {
            lastTick = now;
            PbTick(kick ? (trg[0] ? trg : "event") : "heartbeat");
        }
        Sleep(300);
    }
    return 0;
}

void ProactiveBrainStart(void) {
    char ev[16] = "";
    DWORD n;
    if (g_brain_run) return;
    n = GetEnvironmentVariableA("XIZHAO_PROACTIVE_DISABLE", ev, sizeof(ev));
    if (n > 0 && ev[0] && strcmp(ev, "0") != 0) return;
    DbLock();
    ProactiveEnsureTables();
    DbUnlock();
    if (!g_brain_lock_ok) { InitializeCriticalSection(&g_brain_lock); g_brain_lock_ok = 1; }
    g_brain_run = 1;
    g_brain_kick = 0;
    g_brain_thread = CreateThread(NULL, 0, PbBrainThreadProc, NULL, 0, NULL);
    if (!g_brain_thread) { g_brain_run = 0; return; }
    CloseHandle(g_brain_thread);
    g_brain_thread = NULL;
}
void ProactiveBrainStop(void) {
    g_brain_run = 0;
    g_brain_kick = 0;
}
