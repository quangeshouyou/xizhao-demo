/* 实景世界：程序化/混合场景生成（Blender-lite）、持久化与 Blender 脚本导出
 * 动作（由 data_cmds.inc 的 XzWorldAction 调用，未命中返回 NULL）：
 *   scene.world.generate        融合照片/AI/案件数据生成本地确定性 3D 实景世界 JSON
 *   scene.world.list            案件世界列表
 *   scene.world.get             读取单个世界
 *   scene.world.save            保存/覆盖世界（upsert）
 *   scene.world.delete          删除世界
 *   scene.world.asset_get       读取上传的照片/视频帧资产（base64）
 *   scene.world.asset_list      案件资产清单
 *   scene.world.blender_script  将场景导出为可离线运行的 Blender Python (bpy) 脚本
 * 说明：本模块不依赖 Blender；Blender 脚本仅用于离线再加工。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"

#define W_MAX_PHOTOS 12
#define W_MAX_VIDEO_FRAMES 4
#define W_MAX_IMG_B64 8000000     /* 单张 base64 上限（约 6MB 原图） */
#define W_MAX_TOTAL_B64 48000000  /* 单次生成图片总量上限 */
#define W_MAX_ANCHORS 50
#define W_MAX_STRUCTS 160
#define W_MAX_ACTORS 30

#define W_ARR_SZ(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ---------------- 基础工具 ---------------- */

static const char* Txt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static double ColD(sqlite3_stmt* st, int i) { return atof(Txt(st, i)); }
static int FiniteD(double v) { return (v == v) && v > -1e300 && v < 1e300; }
static double ClampD(double v, double lo, double hi) {
    if (!FiniteD(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static double Clamp01(double v) { return ClampD(v, 0.0, 1.0); }
static double R4(double v) {
    v = ClampD(v, -1000.0, 1000.0);
    return floor(v * 10000.0 + 0.5) / 10000.0;
}
static void CopyS(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}
/* 按字节上限截断 UTF-8，不切断多字节字符 */
static void ClipUtf8(char* dst, size_t cap, const char* src, size_t maxBytes) {
    size_t slen, n;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    slen = strlen(src);
    n = slen < maxBytes ? slen : maxBytes;
    if (n >= cap) n = cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
}
static void SquashText(char* dst, size_t cap, const char* src, size_t maxBytes) {
    char tmp[1200];
    size_t i, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    ClipUtf8(tmp, sizeof(tmp), src, maxBytes < sizeof(tmp) - 4 ? maxBytes : sizeof(tmp) - 4);
    for (i = 0; tmp[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '\r' || c == '\n' || c == '\t') dst[j++] = ' ';
        else if (c < 0x20) continue;
        else dst[j++] = (char)c;
    }
    dst[j] = 0;
}
static int StrContainsCI(const char* hay, const char* needle) {
    size_t nl;
    const char* p;
    if (!hay || !needle || !needle[0]) return 0;
    nl = strlen(needle);
    for (p = hay; *p; p++) {
        size_t i = 0;
        while (i < nl && p[i]) {
            unsigned char a = (unsigned char)p[i], b = (unsigned char)needle[i];
            if (a < 128) a = (unsigned char)tolower(a);
            if (b < 128) b = (unsigned char)tolower(b);
            if (a != b) break;
            i++;
        }
        if (i == nl) return 1;
    }
    return 0;
}
static int HasAny(const char* text, const char* const* kws, int n) {
    int i;
    if (!text || !text[0]) return 0;
    for (i = 0; i < n; i++) if (StrContainsCI(text, kws[i])) return 1;
    return 0;
}

static cJSON* JItem(cJSON* o, const char* k) {
    if (!o || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}
static const char* JStrP(cJSON* o, const char* k) {
    cJSON* it = JItem(o, k);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}
static const char* JStrAny(cJSON* o, const char* k1, const char* k2, const char* k3) {
    const char* v = JStrP(o, k1);
    if (v && v[0]) return v;
    if (k2) { v = JStrP(o, k2); if (v && v[0]) return v; }
    if (k3) { v = JStrP(o, k3); if (v && v[0]) return v; }
    return "";
}
static double JNum(cJSON* o, const char* k, double def) {
    cJSON* it = JItem(o, k);
    if (!it) return def;
    if (cJSON_IsNumber(it)) { double v = cJSON_GetNumberValue(it); return FiniteD(v) ? v : def; }
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        char* e = NULL; double v = strtod(it->valuestring, &e);
        if (e != it->valuestring && FiniteD(v)) return v;
    }
    return def;
}
static int JBool(cJSON* o, const char* k, int def) {
    cJSON* it = JItem(o, k);
    if (!it) return def;
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsNumber(it)) return cJSON_GetNumberValue(it) != 0.0 ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring) {
        const char* s = it->valuestring;
        if (!_stricmp(s, "false") || !strcmp(s, "0") || !_stricmp(s, "no") || !_stricmp(s, "off")) return 0;
        if (!_stricmp(s, "true") || !strcmp(s, "1") || !_stricmp(s, "yes") || !_stricmp(s, "on")) return 1;
    }
    return def;
}

static char* PrintRoot(cJSON* root) {
    char* js;
    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    return js;
}
static char* FailJson(const char* msg) {
    cJSON* r = cJSON_CreateObject();
    if (!r) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "message", msg ? msg : "操作失败");
    return PrintRoot(r);
}

/* 备注列表（写入 scene.notes） */
typedef struct NoteList {
    char items[10][256];
    int n;
} NoteList;
static void NoteAdd(NoteList* nl, const char* s) {
    if (!nl || !s || !s[0] || nl->n >= W_ARR_SZ(nl->items)) return;
    ClipUtf8(nl->items[nl->n], sizeof(nl->items[0]), s, 220);
    if (nl->items[nl->n][0]) nl->n++;
}

/* 确定性伪随机（xorshift32，按案件 id 播种） */
typedef struct Rng { unsigned int s; } Rng;
static void RngInit(Rng* r, const char* seed) {
    unsigned int h = 2166136261u;
    const char* p;
    r->s = 1;
    if (!seed) seed = "xizhao";
    for (p = seed; *p; p++) { h ^= (unsigned char)*p; h *= 16777619u; }
    if (h == 0) h = 0x9E3779B9u;
    r->s = h;
}
static unsigned int RngNext(Rng* r) {
    unsigned int x = r ? r->s : 1u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    if (!x) x = 0x6d2b79f5u;
    if (r) r->s = x;
    return x;
}
static double RngF(Rng* r, double lo, double hi) {
    double t = (double)(RngNext(r) & 0xFFFFFFu) / 16777216.0;
    return lo + (hi - lo) * t;
}
static int RngI(Rng* r, int lo, int hi) {
    int span = hi - lo + 1;
    if (span <= 1) return lo;
    return lo + (int)(RngNext(r) % (unsigned int)span);
}

/* base64 清洗与校验（支持 dataURL 前缀） */
static int IsB64Char(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
           c == '+' || c == '/' || c == '=' || c == '-' || c == '_';
}
static char* B64Clean(const char* raw, char* mimeOut, int mimeCap, const char* mimeIn) {
    const char* s = raw;
    const char* p;
    size_t len, j = 0;
    char* out;
    if (mimeOut && mimeCap) {
        CopyS(mimeOut, (size_t)mimeCap, (mimeIn && mimeIn[0]) ? mimeIn : "image/jpeg");
    }
    if (!raw) return NULL;
    if (strncmp(s, "data:", 5) == 0) {
        const char* comma = strchr(s + 5, ',');
        const char* semi = strstr(s + 5, ";base64");
        if (comma) {
            if (mimeOut && mimeCap && semi && semi > s + 5 && semi < comma) {
                size_t ml = (size_t)(semi - (s + 5));
                if (ml > (size_t)mimeCap - 1) ml = (size_t)mimeCap - 1;
                memcpy(mimeOut, s + 5, ml);
                mimeOut[ml] = 0;
            }
            s = comma + 1;
        }
    }
    while (*s && (unsigned char)*s <= 32) s++;
    len = strlen(s);
    while (len > 0 && (unsigned char)s[len - 1] <= 32) len--;
    if (len < 16 || len > (size_t)W_MAX_IMG_B64 + 64) return NULL;
    if (mimeOut && mimeCap && !StrContainsCI(mimeOut, "image/") && !StrContainsCI(mimeOut, "video/")) {
        CopyS(mimeOut, (size_t)mimeCap, "image/jpeg");
    }
    out = (char*)malloc(len + 1);
    if (!out) return NULL;
    for (p = s; p < s + len; p++) {
        unsigned char c = (unsigned char)*p;
        if (c <= 32) continue;
        if (!IsB64Char(c)) { free(out); return NULL; }
        out[j++] = (char)c;
    }
    out[j] = 0;
    if (j < 16) { free(out); return NULL; }
    return out;
}

/* ---------------- 数据库 ---------------- */

static void WorldEnsureTables(void) {
    DbRun("CREATE TABLE IF NOT EXISTS scene_worlds(id TEXT PRIMARY KEY, case_id TEXT, title TEXT, "
          "scene_json TEXT, source TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_world_assets(id TEXT PRIMARY KEY, case_id TEXT, mime TEXT, "
          "data_b64 TEXT, name TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_worlds_case ON scene_worlds(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_events("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, "
          "detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
}

/* 调用方已持有 DbLock：执行参数化写语句，返回受影响行数 */
static int RunLocked(const char* sql, const char** params, int n, int* changes) {
    sqlite3_stmt* st = NULL;
    int i, rc, ch;
    if (changes) *changes = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    for (i = 0; i < n; i++) S.bind_text(st, i + 1, params[i] ? params[i] : "", -1, SQLITE_TRANSIENT);
    rc = S.step(st);
    ch = S.changes ? S.changes(g_db) : 0;
    S.finalize(st);
    if (changes) *changes = ch;
    return (rc == SQLITE_DONE || rc == SQLITE_ROW) ? 1 : 0;
}

/* 调用方已持有 DbLock：写案件时间线哈希链（与 xz_innov_anchor.c 相同算法） */
static int WriteCaseEventLocked(const char* case_id, const char* actor, const char* kind, const char* detail) {
    char* prev = NULL;
    char at[32], canon[2048], hash[65];
    const char* pps[1];
    const char* ces[7];
    int ch = 0;
    if (!g_db || !case_id || !case_id[0]) return 0;
    NowStr(at, sizeof(at));
    pps[0] = case_id;
    prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    if (!prev) prev = _strdup("GENESIS");
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS", case_id, kind ? kind : "", detail ? detail : "", at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, hash);
    ces[0] = case_id; ces[1] = (actor && actor[0]) ? actor : "闻简"; ces[2] = kind ? kind : "";
    ces[3] = detail ? detail : ""; ces[4] = at; ces[5] = prev ? prev : "GENESIS"; ces[6] = hash;
    {
        int ok = RunLocked("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ces, 7, &ch);
        free(prev);
        return ok;
    }
}

static char* ResolveCaseId(const char* case_in) {
    char* r;
    const char* ps[1];
    if (!case_in || !case_in[0]) return NULL;
    ps[0] = case_in;
    r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", ps, 1);
    if (r && r[0]) return r;
    free(r);
    r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", ps, 1);
    if (r && r[0]) return r;
    free(r);
    return NULL;
}

/* ---------------- 案件上下文 ---------------- */

#define W_CTX_LEN 160
typedef struct CaseCtx {
    char case_id[W_CTX_LEN];
    char case_no[120];
    char title[300];
    char status[64];
    char summary[1600];
    char occurred[48];
    char ev_text[2200];
    int ev_count;
    char ann_text[1400];
    int ann_count;
    char model_id[160];
    char model_name[200];
    double dim_x, dim_y, dim_z;
} CaseCtx;

static void LoadCaseCtx(CaseCtx* c) {
    sqlite3_stmt* st = NULL;
    const char* ps[1];
    char keep_cid[W_CTX_LEN];
    if (!c) return;
    CopyS(keep_cid, sizeof(keep_cid), c->case_id);
    memset(c, 0, sizeof(*c));
    CopyS(c->case_id, sizeof(c->case_id), keep_cid);
    ps[0] = c->case_id;
    DbLock();
    if (g_db) {
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(case_no,''),COALESCE(title,''),COALESCE(status,''),COALESCE(summary,''),COALESCE(occurred_at,'') "
                "FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                SquashText(c->case_no, sizeof(c->case_no), Txt(st, 0), 80);
                SquashText(c->title, sizeof(c->title), Txt(st, 1), 200);
                CopyS(c->status, sizeof(c->status), Txt(st, 2));
                SquashText(c->summary, sizeof(c->summary), Txt(st, 3), 900);
                CopyS(c->occurred, sizeof(c->occurred), Txt(st, 4));
            }
            S.finalize(st); st = NULL;
        }
        /* 证据概览（只读真实记录，不编造结论） */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(code,''),COALESCE(type,''),COALESCE(description,'') FROM evidence "
                "WHERE case_id=? ORDER BY collected_at DESC LIMIT 14", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[220];
                SquashText(item, sizeof(item), Txt(st, 2), 90);
                if (c->ev_count < 14) {
                    size_t cur = strlen(c->ev_text);
                    _snprintf(c->ev_text + cur, sizeof(c->ev_text) - cur, "%s%s %s: %s",
                              c->ev_count ? "; " : "", Txt(st, 0), Txt(st, 1), item);
                    c->ev_text[sizeof(c->ev_text) - 1] = 0;
                    c->ev_count++;
                }
            }
            S.finalize(st); st = NULL;
        }
        /* 已落位标注概览 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(kind,''),COALESCE(label,''),COALESCE(x,-1),COALESCE(z,-1),COALESCE(status,'') "
                "FROM scene_annotations WHERE case_id=? ORDER BY created_at LIMIT 40", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                double x = ColD(st, 2), z = ColD(st, 3);
                const char* status = Txt(st, 4);
                if (x < 0 || z < 0 || _stricmp(status, "unplaced") == 0) continue;
                if (c->ann_count < 20) {
                    size_t cur = strlen(c->ann_text);
                    _snprintf(c->ann_text + cur, sizeof(c->ann_text) - cur, "%s%s:%s@(%.2f,%.2f)",
                              c->ann_count ? "; " : "", Txt(st, 0), Txt(st, 1), x, z);
                    c->ann_text[sizeof(c->ann_text) - 1] = 0;
                    c->ann_count++;
                }
            }
            S.finalize(st); st = NULL;
        }
    }
    DbUnlock();
}

/* 查询最新现场模型；model_id_in 非空则优先使用传入值 */
static int LoadSceneModel(CaseCtx* c, const char* model_id_in) {
    sqlite3_stmt* st = NULL;
    const char* ps[1];
    int found = 0;
    if (!c) return 0;
    ps[0] = c->case_id;
    DbLock();
    if (g_db) {
        if (model_id_in && model_id_in[0]) {
            if (S.prepare_v2(g_db,
                    "SELECT id,COALESCE(name,''),COALESCE(real_length,0),COALESCE(real_width,0),COALESCE(real_height,0) "
                    "FROM scene_models WHERE id=? AND case_id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, model_id_in, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, ps[0], -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    CopyS(c->model_id, sizeof(c->model_id), Txt(st, 0));
                    SquashText(c->model_name, sizeof(c->model_name), Txt(st, 1), 120);
                    c->dim_x = ColD(st, 2); c->dim_y = ColD(st, 4); c->dim_z = ColD(st, 3);
                    found = 1;
                }
                S.finalize(st); st = NULL;
            }
            if (!found) {
                /* 传入的模型可能属于别的案件或来自列表：仍按 id 采用 */
                CopyS(c->model_id, sizeof(c->model_id), model_id_in);
                found = 1;
            }
        } else if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(name,''),COALESCE(real_length,0),COALESCE(real_width,0),COALESCE(real_height,0) "
                "FROM scene_models WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                CopyS(c->model_id, sizeof(c->model_id), Txt(st, 0));
                SquashText(c->model_name, sizeof(c->model_name), Txt(st, 1), 120);
                c->dim_x = ColD(st, 2); c->dim_y = ColD(st, 4); c->dim_z = ColD(st, 3);
                found = 1;
            }
            S.finalize(st); st = NULL;
        }
    }
    DbUnlock();
    return found;
}

/* 读取已落位标注为 anchors 渲染枚举对象数组（调用方不持锁） */
static cJSON* LoadWorldAnchors(const char* case_id) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    const char* ps[1];
    if (!arr) return NULL;
    ps[0] = case_id;
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(x,-1),COALESCE(y,-1),COALESCE(z,-1),"
            "COALESCE(note,''),COALESCE(evidence_id,''),COALESCE(status,''),COALESCE(metadata,'') "
            "FROM scene_annotations WHERE case_id=? ORDER BY created_at", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ps[0], -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            double x = ColD(st, 3), y = ColD(st, 4), z = ColD(st, 5);
            const char* kind = Txt(st, 1);
            const char* label = Txt(st, 2);
            const char* status = Txt(st, 8);
            const char* meta = Txt(st, 9);
            const char* ak;
            char id[96], lbl[128], note[220], eid[96];
            cJSON* o;
            if (cJSON_GetArraySize(arr) >= W_MAX_ANCHORS) continue;
            if (x < 0.0 || y < 0.0 || z < 0.0) continue;
            if (status[0] && _stricmp(status, "unplaced") == 0) continue;
            if (strcmp(label, "动态还原") == 0) continue;
            if (meta[0] && strstr(meta, "\"script\"")) continue;
            if (kind[0] && _stricmp(kind, "reconstruction") == 0) continue;
            /* kind 映射为渲染器合法枚举 */
            if (_stricmp(kind, "blood") == 0 || strstr(label, "血")) ak = "blood";
            else if (_stricmp(kind, "footprint") == 0 || strstr(label, "足迹") || strstr(label, "脚印")) ak = "footprint";
            else if (_stricmp(kind, "camera") == 0 || strstr(label, "监控") || strstr(label, "摄像")) ak = "camera";
            else if (_stricmp(kind, "trace") == 0 || strstr(label, "痕迹")) ak = "trace";
            else if (_stricmp(kind, "evidence") == 0 || _stricmp(kind, "tool") == 0 || _stricmp(kind, "weapon") == 0 ||
                     _stricmp(kind, "photo") == 0 || _stricmp(kind, "document") == 0) ak = "evidence";
            else ak = "other";
            ClipUtf8(id, sizeof(id), Txt(st, 0), 64);
            ClipUtf8(lbl, sizeof(lbl), label[0] ? label : kind, 90);
            ClipUtf8(note, sizeof(note), Txt(st, 6), 150);
            ClipUtf8(eid, sizeof(eid), Txt(st, 7), 64);
            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", id[0] ? id : "ann");
            cJSON_AddStringToObject(o, "label", lbl);
            cJSON_AddStringToObject(o, "kind", ak);
            cJSON_AddNumberToObject(o, "x", R4(Clamp01(x)));
            cJSON_AddNumberToObject(o, "y", R4(Clamp01(y)));
            cJSON_AddNumberToObject(o, "z", R4(Clamp01(z)));
            cJSON_AddStringToObject(o, "note", note);
            cJSON_AddStringToObject(o, "evidence_id", eid);
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st); st = NULL;
    }
    DbUnlock();
    return arr;
}

/* ---------------- AI 辅助（不持数据库锁） ---------------- */

typedef struct AiHint {
    int ok;
    char title[200];
    char summary[900];
    char scene_type[32];
    char time_of_day[16];
    char weather[16];
    char prompt[300];
    cJSON* colors;      /* 字符串数组或 RGB 数组，独立拷贝 */
    cJSON* structures;
    cJSON* actors;
    NoteList notes;
    char vision_text[1800];
    char raw_clip[1200];
} AiHint;

static void AiHintFree(AiHint* h) {
    if (!h) return;
    if (h->colors) cJSON_Delete(h->colors);
    if (h->structures) cJSON_Delete(h->structures);
    if (h->actors) cJSON_Delete(h->actors);
    memset(h, 0, sizeof(*h));
}

static cJSON* CopyStrArray(cJSON* src, int maxItems, int maxBytes) {
    cJSON* out = cJSON_CreateArray();
    int i, n;
    if (!out) return NULL;
    if (!src || !cJSON_IsArray(src)) return out;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n && i < maxItems; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
            char b[160];
            ClipUtf8(b, sizeof(b), it->valuestring, (size_t)maxBytes);
            if (b[0]) cJSON_AddItemToArray(out, cJSON_CreateString(b));
        }
    }
    return out;
}

static void AiHintParse(const char* raw, AiHint* h) {
    cJSON* root = NULL;
    const char* s = raw;
    const char* p;
    const char* end;
    char* buf;
    size_t n;
    if (!raw || !raw[0] || !h) return;
    p = strchr(raw, '{');
    if (!p) return;
    end = strrchr(p, '}');
    if (!end || end <= p) return;
    n = (size_t)(end - p + 1);
    buf = (char*)malloc(n + 1);
    if (!buf) return;
    memcpy(buf, p, n);
    buf[n] = 0;
    root = cJSON_Parse(buf);
    free(buf);
    if (!root || !cJSON_IsObject(root)) { if (root) cJSON_Delete(root); return; }

    ClipUtf8(h->title, sizeof(h->title), JStrAny(root, "title", "name", NULL), 120);
    SquashText(h->summary, sizeof(h->summary), JStrAny(root, "summary", "desc", "description"), 450);
    ClipUtf8(h->scene_type, sizeof(h->scene_type), JStrAny(root, "scene_type", "type", "scene"), 24);
    ClipUtf8(h->time_of_day, sizeof(h->time_of_day), JStrAny(root, "time_of_day", "time", NULL), 12);
    ClipUtf8(h->weather, sizeof(h->weather), JStrAny(root, "weather", NULL, NULL), 12);
    ClipUtf8(h->prompt, sizeof(h->prompt), JStrAny(root, "prompt", "scene_prompt", NULL), 240);
    h->colors = CopyStrArray(JItem(root, "colors") ? JItem(root, "colors") : JItem(root, "palette"), 10, 40);
    if (JItem(root, "colors") && cJSON_IsArray(JItem(root, "colors"))) {
        /* 也允许 [[r,g,b],...] 数组形式：转为 "#rrggbb" 字符串 */
        cJSON* cs = JItem(root, "colors");
        int i, cn = cJSON_GetArraySize(cs);
        if (h->colors) cJSON_Delete(h->colors);
        h->colors = cJSON_CreateArray();
        for (i = 0; i < cn && i < 10 && h->colors; i++) {
            cJSON* it = cJSON_GetArrayItem(cs, i);
            if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                char b[40];
                ClipUtf8(b, sizeof(b), it->valuestring, 32);
                cJSON_AddItemToArray(h->colors, cJSON_CreateString(b));
            } else if (it && cJSON_IsArray(it) && cJSON_GetArraySize(it) >= 3) {
                double r = cJSON_GetNumberValue(cJSON_GetArrayItem(it, 0));
                double g = cJSON_GetNumberValue(cJSON_GetArrayItem(it, 1));
                double b = cJSON_GetNumberValue(cJSON_GetArrayItem(it, 2));
                char hx[16];
                if (r > 1.0 || g > 1.0 || b > 1.0) { r /= 255.0; g /= 255.0; b /= 255.0; }
                r = Clamp01(r); g = Clamp01(g); b = Clamp01(b);
                _snprintf(hx, sizeof(hx), "#%02x%02x%02x", (int)(r * 255 + 0.5), (int)(g * 255 + 0.5), (int)(b * 255 + 0.5));
                cJSON_AddItemToArray(h->colors, cJSON_CreateString(hx));
            }
        }
    }
    h->structures = CopyStrArray(JItem(root, "structures") ? JItem(root, "structures") : JItem(root, "objects"), 12, 60);
    h->actors = CopyStrArray(JItem(root, "actors"), 10, 60);
    {
        cJSON* ns = JItem(root, "notes");
        int i, nn = ns && cJSON_IsArray(ns) ? cJSON_GetArraySize(ns) : 0;
        for (i = 0; i < nn && i < 3; i++) {
            cJSON* it = cJSON_GetArrayItem(ns, i);
            if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) NoteAdd(&h->notes, it->valuestring);
        }
    }
    SquashText(h->raw_clip, sizeof(h->raw_clip), raw, 600);
    h->ok = 1;
    cJSON_Delete(root);
}

/* 解析 "#rrggbb" / "rrggbb" / "rgb(r,g,b)" → 0..1 */
static int ParseColorStr(const char* s, double out[3]) {
    unsigned int r = 0, g = 0, b = 0;
    if (!s || !out) return 0;
    while (*s == ' ' || *s == '\t') s++;
    if (*s == '#') s++;
    if (strlen(s) < 6) return 0;
    if (sscanf(s, "%2x%2x%2x", &r, &g, &b) == 3) {
        out[0] = (double)(r & 0xFF) / 255.0;
        out[1] = (double)(g & 0xFF) / 255.0;
        out[2] = (double)(b & 0xFF) / 255.0;
        return 1;
    }
    return 0;
}

/* 场景类型/时间/天气关键词识别 */
enum { W_TYPE_WAREHOUSE = 0, W_TYPE_STREET = 1, W_TYPE_HARBOR = 2, W_TYPE_AIRPORT = 3 };
enum { W_TOD_NIGHT = 0, W_TOD_DAWN = 1, W_TOD_DAY = 2, W_TOD_DUSK = 3 };
enum { W_WX_CLEAR = 0, W_WX_RAIN = 1, W_WX_SNOW = 2, W_WX_FOG = 3 };

static int DetectSceneType(const char* text, const char* ai_type) {
    static const char* k_harbor[] = { "港口", "码头", "港区", "海港", "渔港", "货轮", "吊机", "龙门吊", "渡口", "泊位", "harbor", "dock", "pier", "wharf", "cargo ship" };
    static const char* k_airport[] = { "机场", "跑道", "航站楼", "停机坪", "飞机", "航班", "登机口", "滑行道", "机库", "airport", "runway", "terminal", "taxiway", "airplane", "aircraft" };
    static const char* k_warehouse[] = { "仓库", "室内", "房间", "卧室", "客厅", "厂房", "车间", "库房", "办公室", "会议室", "走廊", "地下室", "阁楼", "库内", "店内", "店内现场", "门店", "车库", "warehouse", "indoor", "room", "factory", "workshop", "garage", "storage" };
    static const char* k_street[] = { "街区", "街道", "马路", "城市", "路口", "商业街", "广场", "小区", "商圈", "步行街", "十字路口", "巷", "胡同", "street", "city", "road", "town", "block", "plaza" };
    static const char* k_harbor_a[] = { "harbor", "port", "dock", "wharf", "pier", "shipyard", "marina" };
    static const char* k_airport_a[] = { "airport", "runway", "terminal", "airfield", "airplane" };
    static const char* k_warehouse_a[] = { "warehouse", "indoor", "room", "factory", "workshop", "garage", "storage", "interior" };
    static const char* k_street_a[] = { "street", "city", "town", "road", "block", "plaza", "downtown", "urban" };
    if (HasAny(text, k_harbor, W_ARR_SZ(k_harbor)) || HasAny(ai_type, k_harbor_a, W_ARR_SZ(k_harbor_a))) return W_TYPE_HARBOR;
    if (HasAny(text, k_airport, W_ARR_SZ(k_airport)) || HasAny(ai_type, k_airport_a, W_ARR_SZ(k_airport_a))) return W_TYPE_AIRPORT;
    if (HasAny(text, k_warehouse, W_ARR_SZ(k_warehouse)) || HasAny(ai_type, k_warehouse_a, W_ARR_SZ(k_warehouse_a))) return W_TYPE_WAREHOUSE;
    if (HasAny(text, k_street, W_ARR_SZ(k_street)) || HasAny(ai_type, k_street_a, W_ARR_SZ(k_street_a))) return W_TYPE_STREET;
    return W_TYPE_STREET; /* 未知类型默认综合街区/现场 */
}

static int DetectTimeOfDay(const char* prompt, const char* all_text, int scene_type) {
    static const char* k_night[] = { "夜晚", "夜景", "深夜", "晚上", "凌晨", "午夜", "月光", "夜色", "night", "midnight", "nighttime", "after dark" };
    static const char* k_dawn[] = { "清晨", "黎明", "拂晓", "日出", "晨光", "早上", "dawn", "sunrise", "early morning" };
    static const char* k_day[] = { "白天", "正午", "中午", "上午", "下午", "阳光", "晴空", "艳阳", "晴朗", "day", "daytime", "sunny", "sunny day", "afternoon", "noon" };
    static const char* k_dusk[] = { "黄昏", "傍晚", "夕阳", "晚霞", "日落", "暮色", "dusk", "sunset", "evening", "twilight" };
    static const char* k_night_soft[] = { "夜", "监控" };
    static const char* k_clear_day[] = { "晴", "clear" };
    if (HasAny(prompt, k_night, W_ARR_SZ(k_night))) return W_TOD_NIGHT;
    if (HasAny(prompt, k_dusk, W_ARR_SZ(k_dusk))) return W_TOD_DUSK;
    if (HasAny(prompt, k_dawn, W_ARR_SZ(k_dawn))) return W_TOD_DAWN;
    if (HasAny(prompt, k_day, W_ARR_SZ(k_day))) return W_TOD_DAY;
    if (HasAny(prompt, k_night_soft, W_ARR_SZ(k_night_soft))) return W_TOD_NIGHT;
    if (HasAny(prompt, k_clear_day, W_ARR_SZ(k_clear_day))) return W_TOD_DAY;
    if (HasAny(all_text, k_night, W_ARR_SZ(k_night))) return W_TOD_NIGHT;
    if (HasAny(all_text, k_dusk, W_ARR_SZ(k_dusk))) return W_TOD_DUSK;
    if (HasAny(all_text, k_dawn, W_ARR_SZ(k_dawn))) return W_TOD_DAWN;
    if (HasAny(all_text, k_day, W_ARR_SZ(k_day))) return W_TOD_DAY;
    return (scene_type == W_TYPE_WAREHOUSE) ? W_TOD_NIGHT : W_TOD_DUSK;
}

static int DetectWeather(const char* prompt, const char* all_text) {
    static const char* k_rain[] = { "暴雨", "大雨", "下雨", "雨天", "雨夜", "细雨", "降雨", "rain", "rainy", "storm", "drizzle" };
    static const char* k_snow[] = { "暴雪", "大雪", "下雪", "雪天", "雪夜", "积雪", "snow", "snowy", "blizzard" };
    static const char* k_fog[] = { "大雾", "浓雾", "薄雾", "雾气", "雾天", "雾霾", "fog", "foggy", "mist", "haze" };
    static const char* k_clear[] = { "晴朗", "艳阳", "晴天", "万里无云", "clear", "sunny", "cloudless" };
    if (HasAny(prompt, k_rain, W_ARR_SZ(k_rain))) return W_WX_RAIN;
    if (HasAny(prompt, k_snow, W_ARR_SZ(k_snow))) return W_WX_SNOW;
    if (HasAny(prompt, k_fog, W_ARR_SZ(k_fog))) return W_WX_FOG;
    if (HasAny(prompt, k_clear, W_ARR_SZ(k_clear))) return W_WX_CLEAR;
    if (HasAny(all_text, k_rain, W_ARR_SZ(k_rain))) return W_WX_RAIN;
    if (HasAny(all_text, k_snow, W_ARR_SZ(k_snow))) return W_WX_SNOW;
    if (HasAny(all_text, k_fog, W_ARR_SZ(k_fog))) return W_WX_FOG;
    return W_WX_CLEAR;
}

/* ---------------- 场景构建工具 ---------------- */

typedef struct BuildCtx {
    Rng rng;
    int scene_type;
    int tod;
    int weather;
    const char* case_id;
    cJSON* structures;
    cJSON* actors;
    cJSON* events;
    cJSON* media;
    int st_count;
    int ac_count;
    double pal[8][3];
    int pal_n;
    cJSON* hint_structs;
    cJSON* hint_actors;
    NoteList* notes;
} BuildCtx;

static cJSON* Arr2(double a, double b) {
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return NULL;
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(R4(a)));
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(R4(b)));
    return arr;
}
static cJSON* Arr3(double a, double b, double c) {
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return NULL;
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(R4(a)));
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(R4(b)));
    cJSON_AddItemToArray(arr, cJSON_CreateNumber(R4(c)));
    return arr;
}

static cJSON* AddStruct(BuildCtx* c, const char* kind, double px, double py, double pz,
                        double sx, double sy, double sz, double r, double g, double b,
                        const char* tex, double opacity, const char* label, const char* light) {
    cJSON* o;
    char id[24], hex[16];
    if (!c || !c->structures || c->st_count >= W_MAX_STRUCTS) return NULL;
    o = cJSON_CreateObject();
    if (!o) return NULL;
    c->st_count++;
    _snprintf(id, sizeof(id), "s%d", c->st_count);
    px = Clamp01(px); py = Clamp01(py); pz = Clamp01(pz);
    sx = ClampD(sx, 0.002, 1.0); sy = ClampD(sy, 0.001, 1.0); sz = ClampD(sz, 0.002, 1.0);
    r = Clamp01(r); g = Clamp01(g); b = Clamp01(b);
    _snprintf(hex, sizeof(hex), "#%02x%02x%02x", (int)(r * 255 + 0.5), (int)(g * 255 + 0.5), (int)(b * 255 + 0.5));
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "kind", (kind && kind[0]) ? kind : "other");
    cJSON_AddItemToObject(o, "pos", Arr3(px, py, pz));
    cJSON_AddItemToObject(o, "rot", Arr3(0, 0, 0));
    cJSON_AddItemToObject(o, "size", Arr3(sx, sy, sz));
    cJSON_AddItemToObject(o, "color", Arr3(r, g, b));
    cJSON_AddStringToObject(o, "color_hex", hex);
    cJSON_AddStringToObject(o, "texture", (tex && tex[0]) ? tex : "none");
    cJSON_AddNumberToObject(o, "opacity", Clamp01(opacity));
    cJSON_AddStringToObject(o, "label", label ? label : "");
    cJSON_AddStringToObject(o, "light", light ? light : "");
    cJSON_AddItemToArray(c->structures, o);
    return o;
}

static cJSON* AddActor(BuildCtx* c, const char* kind, const char* name,
                       double px, double pz, const double* pathxz, int npts,
                       double speed, int loop, double scale, double r, double g, double b,
                       const char* anim, double altitude, const char* label) {
    cJSON* o;
    cJSON* path;
    char id[24], hex[16];
    int i;
    if (!c || !c->actors || c->ac_count >= W_MAX_ACTORS) return NULL;
    o = cJSON_CreateObject();
    if (!o) return NULL;
    c->ac_count++;
    _snprintf(id, sizeof(id), "a%d", c->ac_count);
    r = Clamp01(r); g = Clamp01(g); b = Clamp01(b);
    _snprintf(hex, sizeof(hex), "#%02x%02x%02x", (int)(r * 255 + 0.5), (int)(g * 255 + 0.5), (int)(b * 255 + 0.5));
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "kind", (kind && kind[0]) ? kind : "human");
    cJSON_AddStringToObject(o, "name", name ? name : "");
    cJSON_AddItemToObject(o, "pos", Arr3(Clamp01(px), 0.0, Clamp01(pz)));
    path = cJSON_CreateArray();
    if (npts > 0 && pathxz) {
        for (i = 0; i < npts; i++) {
            cJSON* pt = Arr2(Clamp01(pathxz[i * 2]), Clamp01(pathxz[i * 2 + 1]));
            if (pt) cJSON_AddItemToArray(path, pt);
        }
    }
    if (!path || cJSON_GetArraySize(path) == 0) {
        cJSON* pt = Arr2(Clamp01(px), Clamp01(pz));
        if (pt) cJSON_AddItemToArray(path, pt);
    }
    cJSON_AddItemToObject(o, "path", path);
    cJSON_AddNumberToObject(o, "speed", ClampD(speed, 0.002, 1.0));
    cJSON_AddBoolToObject(o, "loop", loop ? 1 : 0);
    cJSON_AddNumberToObject(o, "scale", ClampD(scale, 0.2, 3.0));
    cJSON_AddItemToObject(o, "color", Arr3(r, g, b));
    cJSON_AddStringToObject(o, "color_hex", hex);
    cJSON_AddStringToObject(o, "anim", (anim && anim[0]) ? anim : "walk");
    cJSON_AddNumberToObject(o, "altitude", ClampD(altitude, 0.0, 1.0));
    cJSON_AddStringToObject(o, "label", label ? label : (name ? name : ""));
    cJSON_AddItemToArray(c->actors, o);
    return o;
}

static int PalPick(BuildCtx* c, int idx, double def[3]) {
    if (c && c->pal_n > 0 && def) {
        int k = ((idx % c->pal_n) + c->pal_n) % c->pal_n;
        def[0] = c->pal[k][0]; def[1] = c->pal[k][1]; def[2] = c->pal[k][2];
        return 1;
    }
    return 0;
}

/* 从 AI 的 structures/actors 建议中筛查关键词，补充少量场景物体 */
static void ApplyHintExtras(BuildCtx* c) {
    static const char* kinds[] = { "shelf", "container", "crate", "table", "desk", "bed", "sign", "door", "window", "stairs", "building" };
    static const char* kw[][3] = {
        { "货架", "shelf", "rack" }, { "集装箱", "container", "货柜" }, { "箱", "crate", "box" },
        { "桌子", "table", "桌" }, { "办公桌", "desk", "前台" }, { "床", "bed", "床位" },
        { "招牌", "sign", "标志" }, { "门", "door", "入口" }, { "窗", "window", "窗口" },
        { "楼梯", "stairs", "阶梯" }, { "建筑", "building", "楼" }
    };
    static const char* a_bird[] = { "鸟", "海鸥", "鸽", "bird", "gull" };
    static const char* a_animal[] = { "狗", "犬", "猫", "animal", "dog", "cat" };
    static const char* a_plant[] = { "树", "plant", "绿植", "盆栽" };
    static const char* a_bike[] = { "自行车", "单车", "bicycle", "bike" };
    int i, n, placed = 0;
    if (!c || !c->hint_structs || !cJSON_IsArray(c->hint_structs)) return;
    n = cJSON_GetArraySize(c->hint_structs);
    for (i = 0; i < n && placed < 8 && c->st_count < W_MAX_STRUCTS - 2; i++) {
        cJSON* it = cJSON_GetArrayItem(c->hint_structs, i);
        const char* s;
        int k;
        if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
        s = it->valuestring;
        for (k = 0; k < W_ARR_SZ(kw); k++) {
            if (HasAny(s, kw[k], 3)) {
                const char* kd = kinds[k % W_ARR_SZ(kinds)];
                double col[3] = { 0.55, 0.5, 0.44 };
                double px = RngF(&c->rng, 0.18, 0.82), pz = RngF(&c->rng, 0.18, 0.82);
                double sx = 0.07, sy = 0.06, sz = 0.05;
                PalPick(c, i + 1, col);
                if (c->scene_type == W_TYPE_WAREHOUSE) {
                    /* 室内：贴边摆放，避免堵住中央通道 */
                    px = (placed % 2) ? 0.86 : 0.14;
                    pz = 0.30 + (placed / 2) * 0.12;
                    if (strcmp(kd, "table") == 0 || strcmp(kd, "desk") == 0) { sx = 0.12; sy = 0.05; sz = 0.06; px = 0.50; pz = 0.62; }
                } else {
                    px = 0.15 + (placed % 5) * 0.16;
                    pz = (placed % 2) ? 0.80 : 0.20;
                }
                if (c->scene_type == W_TYPE_WAREHOUSE && !strcmp(kd, "container")) { sx = 0.12; sy = 0.09; sz = 0.08; }
                if (!strcmp(kd, "crate")) { sx = 0.05; sy = 0.05; sz = 0.05; }
                if (!strcmp(kd, "sign") && c->scene_type != W_TYPE_WAREHOUSE) { sy = 0.03; sz = 0.01; sx = 0.09; }
                AddStruct(c, kd, px, sy / 2.0, pz, sx, sy, sz, col[0], col[1], col[2],
                          !strcmp(kd, "container") ? "metal" : (!strcmp(kd, "shelf") ? "metal" : "wood"),
                          1.0, s, "");
                placed++;
                break;
            }
        }
    }
    /* AI actors 建议：识别常见类目补充 0~3 个 actor */
    if (c->hint_actors && cJSON_IsArray(c->hint_actors) && c->ac_count < W_MAX_ACTORS - 1) {
        int an = cJSON_GetArraySize(c->hint_actors), added = 0;
        for (i = 0; i < an && added < 3 && c->ac_count < W_MAX_ACTORS - 1; i++) {
            cJSON* it = cJSON_GetArrayItem(c->hint_actors, i);
            const char* s;
            if (!it || !cJSON_IsString(it) || !it->valuestring) continue;
            s = it->valuestring;
            if (HasAny(s, a_bird, W_ARR_SZ(a_bird))) {
                double p[] = { 0.2, 0.35, 0.6, 0.35, 0.6, 0.65, 0.2, 0.65 };
                AddActor(c, "bird", "飞鸟", 0.3, 0.4, p, 4, 0.08, 1, 0.8, 0.9, 0.9, 0.95, "fly", 0.45, s);
                added++;
            } else if (HasAny(s, a_animal, W_ARR_SZ(a_animal))) {
                double p[] = { 0.25, 0.72, 0.45, 0.80, 0.25, 0.86 };
                AddActor(c, "animal", "动物", 0.25, 0.72, p, 3, 0.05, 1, 0.7, 0.55, 0.42, 0.28, "walk", 0.0, s);
                added++;
            } else if (HasAny(s, a_plant, W_ARR_SZ(a_plant))) {
                double p[] = { 0.3, 0.3 };
                AddActor(c, "plant", "绿植", 0.3, 0.3, p, 1, 0.01, 1, 0.8, 0.2, 0.55, 0.25, "sway", 0.0, s);
                added++;
            } else if (HasAny(s, a_bike, W_ARR_SZ(a_bike))) {
                double p[] = { 0.05, 0.37, 0.95, 0.37 };
                AddActor(c, "car", "自行车", 0.05, 0.37, p, 2, 0.06, 1, 0.45, 0.75, 0.45, 0.2, "drive", 0.0, s);
                added++;
            }
        }
    }
}

/* ---------------- 场景构建器：仓库/室内 ---------------- */

static void BuildWarehouse(BuildCtx* c, const char* prompt) {
    static const char* k_east[] = { "东门", "东侧门", "东出口" };
    static const char* k_west[] = { "西门", "西侧门", "西出口" };
    static const char* k_south[] = { "南门", "南侧门" };
    static const char* k_north[] = { "北门", "北侧门" };
    static const char* k_roll[] = { "卷帘", "卷闸" };
    double cc[3] = { 0.86, 0.48, 0.16 };
    double p1[] = { 0.20, 0.46, 0.80, 0.46 };
    double p2[] = { 0.80, 0.52, 0.20, 0.52 };
    double p3[] = { 0.30, 0.87, 0.74, 0.87 };
    double p4[] = { 0.92, 0.62, 0.92, 0.84, 0.66, 0.84 };
    double p5[] = { 0.10, 0.62, 0.10, 0.84, 0.40, 0.88 };
    double p6[] = { 0.66, 0.87, 0.40, 0.91 };
    double pf[] = { 0.26, 0.30, 0.72, 0.30 };
    double pcart[] = { 0.76, 0.70, 0.76, 0.88 };
    double pcar[] = { 0.16, 0.905, 0.80, 0.905 };
    double pdog[] = { 0.30, 0.76, 0.44, 0.84, 0.30, 0.84 };
    const char* door_label = "主门";
    int i;
    static const double cx[10] = { 0.82, 0.84, 0.80, 0.26, 0.31, 0.285, 0.62, 0.66, 0.76, 0.78 };
    static const double cz[10] = { 0.17, 0.22, 0.20, 0.80, 0.82, 0.81, 0.86, 0.82, 0.90, 0.86 };
    static const double cy[10] = { 0.025, 0.025, 0.075, 0.025, 0.025, 0.075, 0.025, 0.025, 0.025, 0.025 };
    static const double pal_c1[3][3] = { { 0.16, 0.38, 0.66 }, { 0.72, 0.22, 0.20 }, { 0.16, 0.52, 0.50 } };

    if (HasAny(prompt, k_east, W_ARR_SZ(k_east))) door_label = "东门";
    else if (HasAny(prompt, k_west, W_ARR_SZ(k_west))) door_label = "西门";
    else if (HasAny(prompt, k_south, W_ARR_SZ(k_south))) door_label = "南门";
    else if (HasAny(prompt, k_north, W_ARR_SZ(k_north))) door_label = "北门";
    if (HasAny(prompt, k_roll, W_ARR_SZ(k_roll))) door_label = "卷帘门";

    /* 地面 / 天花板梁 / 墙体 */
    AddStruct(c, "floor", 0.5, 0.01, 0.5, 0.94, 0.02, 0.94, 0.26, 0.27, 0.29, "concrete", 1.0, "仓库地面", "");
    for (i = 0; i < 5; i++) {
        AddStruct(c, "other", 0.5, 0.312, 0.14 + i * 0.18, 0.90, 0.02, 0.028, 0.30, 0.32, 0.36, "metal", 1.0, "天花板梁", "");
    }
    AddStruct(c, "wall", 0.5, 0.15, 0.05, 0.90, 0.30, 0.02, 0.50, 0.51, 0.53, "concrete", 1.0, "后墙", "");
    AddStruct(c, "wall", 0.05, 0.15, 0.50, 0.02, 0.30, 0.90, 0.50, 0.51, 0.53, "concrete", 1.0, "左墙", "");
    AddStruct(c, "wall", 0.95, 0.15, 0.50, 0.02, 0.30, 0.90, 0.50, 0.51, 0.53, "concrete", 1.0, "右墙", "");
    AddStruct(c, "wall", 0.235, 0.15, 0.95, 0.37, 0.30, 0.02, 0.50, 0.51, 0.53, "concrete", 1.0, "前墙", "");
    AddStruct(c, "wall", 0.765, 0.15, 0.95, 0.37, 0.30, 0.02, 0.50, 0.51, 0.53, "concrete", 1.0, "前墙", "");
    AddStruct(c, "door", 0.5, 0.12, 0.955, 0.16, 0.24, 0.02, 0.42, 0.46, 0.52, "metal", 1.0, door_label, "warm");
    AddStruct(c, "sign", 0.5, 0.262, 0.936, 0.10, 0.03, 0.01, 0.85, 0.18, 0.15, "none", 1.0, "安全出口", "red");

    /* 窗 */
    AddStruct(c, "window", 0.17, 0.20, 0.062, 0.11, 0.08, 0.012, 0.55, 0.72, 0.85, "glass", 0.75, "窗", "cool");
    AddStruct(c, "window", 0.83, 0.20, 0.062, 0.11, 0.08, 0.012, 0.55, 0.72, 0.85, "glass", 0.75, "窗", "cool");
    AddStruct(c, "window", 0.938, 0.20, 0.50, 0.012, 0.08, 0.14, 0.55, 0.72, 0.85, "glass", 0.75, "侧窗", "cool");

    /* 货架 8 */
    for (i = 0; i < 4; i++) {
        double z = 0.22 + i * 0.17;
        AddStruct(c, "shelf", 0.095, 0.075, z, 0.07, 0.15, 0.14, 0.46, 0.40, 0.33, "metal", 1.0, "货架", "");
        AddStruct(c, "shelf", 0.905, 0.075, z, 0.07, 0.15, 0.14, 0.46, 0.40, 0.33, "metal", 1.0, "货架", "");
    }

    /* 集装箱 5 */
    AddStruct(c, "container", 0.32, 0.05, 0.17, 0.14, 0.10, 0.09, pal_c1[0][0], pal_c1[0][1], pal_c1[0][2], "metal", 1.0, "集装箱A", "");
    AddStruct(c, "container", 0.50, 0.05, 0.17, 0.14, 0.10, 0.09, pal_c1[1][0], pal_c1[1][1], pal_c1[1][2], "metal", 1.0, "集装箱B", "");
    AddStruct(c, "container", 0.68, 0.05, 0.17, 0.14, 0.10, 0.09, cc[0], cc[1], cc[2], "metal", 1.0, "集装箱C", "");
    AddStruct(c, "container", 0.50, 0.15, 0.17, 0.14, 0.10, 0.09, pal_c1[2][0], pal_c1[2][1], pal_c1[2][2], "metal", 1.0, "集装箱D", "");
    AddStruct(c, "container", 0.34, 0.05, 0.33, 0.13, 0.09, 0.08, pal_c1[2][0], pal_c1[2][1], pal_c1[2][2], "metal", 1.0, "集装箱E", "");

    /* 箱子 10 */
    for (i = 0; i < 10; i++) {
        double shade = (i % 2) ? 0.60 : 0.52;
        AddStruct(c, "crate", cx[i], cy[i], cz[i], 0.048, 0.05, 0.048, shade, shade * 0.74, 0.44, "wood", 1.0, "木箱", "");
    }
    /* 托盘 4 */
    AddStruct(c, "crate", 0.40, 0.008, 0.40, 0.08, 0.015, 0.06, 0.56, 0.44, 0.30, "wood", 1.0, "托盘", "");
    AddStruct(c, "crate", 0.60, 0.008, 0.40, 0.08, 0.015, 0.06, 0.56, 0.44, 0.30, "wood", 1.0, "托盘", "");
    AddStruct(c, "crate", 0.45, 0.008, 0.88, 0.08, 0.015, 0.06, 0.56, 0.44, 0.30, "wood", 1.0, "托盘", "");
    AddStruct(c, "crate", 0.16, 0.008, 0.72, 0.08, 0.015, 0.06, 0.56, 0.44, 0.30, "wood", 1.0, "托盘", "");

    /* 桌子 3 */
    AddStruct(c, "table", 0.45, 0.025, 0.58, 0.16, 0.05, 0.08, 0.50, 0.36, 0.22, "wood", 1.0, "勘查桌", "");
    AddStruct(c, "table", 0.68, 0.025, 0.60, 0.14, 0.05, 0.07, 0.46, 0.34, 0.22, "wood", 1.0, "工作台", "");
    AddStruct(c, "desk", 0.50, 0.025, 0.72, 0.12, 0.05, 0.06, 0.42, 0.32, 0.22, "wood", 1.0, "登记台", "");

    /* 吊灯 5 */
    {
        static const double lx[5] = { 0.25, 0.50, 0.75, 0.35, 0.68 };
        static const double lz[5] = { 0.28, 0.28, 0.28, 0.66, 0.66 };
        for (i = 0; i < 5; i++) {
            AddStruct(c, "other", lx[i], 0.30, lz[i], 0.05, 0.012, 0.05, 1.0, 0.86, 0.56, "none", 1.0, "吊灯", "warm");
        }
    }
    /* 储物柜 2 */
    AddStruct(c, "other", 0.11, 0.065, 0.90, 0.06, 0.13, 0.04, 0.34, 0.38, 0.44, "metal", 1.0, "储物柜", "");
    AddStruct(c, "other", 0.89, 0.065, 0.90, 0.06, 0.13, 0.04, 0.34, 0.38, 0.44, "metal", 1.0, "储物柜", "");

    /* 动态角色 */
    AddActor(c, "human", "巡逻人员", 0.20, 0.46, p1, 2, 0.050, 1, 1.0, 0.16, 0.24, 0.42, "walk", 0.0, "巡逻人员");
    AddActor(c, "human", "现场勘查员", 0.80, 0.52, p2, 2, 0.045, 1, 1.0, 0.78, 0.42, 0.15, "walk", 0.0, "现场勘查员");
    AddActor(c, "human", "搬运工", 0.30, 0.87, p3, 2, 0.055, 1, 1.0, 0.28, 0.42, 0.34, "walk", 0.0, "搬运工");
    AddActor(c, "human", "值班员", 0.92, 0.62, p4, 3, 0.040, 1, 1.0, 0.34, 0.34, 0.40, "walk", 1, "值班员");
    AddActor(c, "human", "清点员", 0.10, 0.62, p5, 3, 0.042, 1, 1.0, 0.62, 0.50, 0.24, "walk", 0, "清点员");
    AddActor(c, "human", "保安", 0.66, 0.87, p6, 2, 0.048, 1, 1.0, 0.20, 0.30, 0.34, "walk", 0, "保安");
    AddActor(c, "truck", "叉车", 0.26, 0.30, pf, 2, 0.030, 1, 0.55, 0.90, 0.72, 0.16, "drive", 0.0, "叉车");
    AddActor(c, "truck", "电动搬运车", 0.76, 0.70, pcart, 2, 0.040, 1, 0.45, 0.42, 0.50, 0.56, "drive", 0.0, "电动搬运车");
    AddActor(c, "car", "现场勘查车", 0.16, 0.905, pcar, 2, 0.030, 1, 0.55, 0.14, 0.20, 0.32, "drive", 0.0, "勘查车");
    AddActor(c, "animal", "警犬", 0.30, 0.76, pdog, 3, 0.060, 1, 0.70, 0.40, 0.30, 0.22, "walk", 0.0, "警犬");
}

/* ---------------- 场景构建器：城市街区 ---------------- */

static void BuildStreet(BuildCtx* c) {
    static const char* shopN[4] = { "便利店", "咖啡馆", "药房", "超市" };
    static const char* shopS[2] = { "餐馆", "书店" };
    static const double sxcol[4][3] = { { 0.90, 0.28, 0.22 }, { 0.92, 0.62, 0.20 }, { 0.20, 0.62, 0.52 }, { 0.22, 0.42, 0.78 } };
    static const double scols[8][3] = {
        { 0.16, 0.22, 0.38 }, { 0.55, 0.20, 0.20 }, { 0.30, 0.34, 0.30 }, { 0.82, 0.80, 0.74 },
        { 0.22, 0.36, 0.50 }, { 0.60, 0.46, 0.18 }, { 0.36, 0.24, 0.42 }, { 0.20, 0.42, 0.36 }
    };
    int i, j, h;

    /* 地面/道路/标线 */
    AddStruct(c, "road", 0.5, 0.005, 0.5, 1.0, 0.01, 0.30, 0.20, 0.21, 0.23, "road", 1.0, "城市道路", "");
    AddStruct(c, "sidewalk", 0.5, 0.01, 0.25, 1.0, 0.02, 0.18, 0.56, 0.57, 0.59, "concrete", 1.0, "北侧人行道", "");
    AddStruct(c, "sidewalk", 0.5, 0.01, 0.75, 1.0, 0.02, 0.18, 0.56, 0.57, 0.59, "concrete", 1.0, "南侧人行道", "");
    AddStruct(c, "other", 0.5, 0.015, 0.345, 1.0, 0.03, 0.012, 0.72, 0.72, 0.70, "concrete", 1.0, "路缘石", "");
    AddStruct(c, "other", 0.5, 0.015, 0.655, 1.0, 0.03, 0.012, 0.72, 0.72, 0.70, "concrete", 1.0, "路缘石", "");
    for (i = 0; i < 10; i++) {
        double x = 0.06 + i * 0.095;
        AddStruct(c, "other", x, 0.012, 0.5, 0.045, 0.008, 0.008, 0.95, 0.82, 0.25, "none", 1.0, "车道分界线", "");
    }
    AddStruct(c, "other", 0.5, 0.011, 0.41, 1.0, 0.006, 0.004, 0.90, 0.90, 0.90, "none", 1.0, "车道边线", "");
    AddStruct(c, "other", 0.5, 0.011, 0.59, 1.0, 0.006, 0.004, 0.90, 0.90, 0.90, "none", 1.0, "车道边线", "");
    for (i = 0; i < 6; i++) {
        AddStruct(c, "other", 0.79, 0.012, 0.375 + i * 0.05, 0.045, 0.008, 0.02, 0.92, 0.92, 0.92, "none", 1.0, "斑马线", "");
    }

    /* 建筑 + 窗 */
    {
        static const double bw[8] = { 0.20, 0.22, 0.20, 0.22, 0.20, 0.24, 0.18, 0.22 };
        static const double bh[8] = { 0.34, 0.48, 0.38, 0.42, 0.30, 0.44, 0.36, 0.40 };
        static const double bx[8] = { 0.13, 0.37, 0.61, 0.86, 0.14, 0.39, 0.64, 0.87 };
        static const char* bt[8] = { "brick", "concrete", "glass", "brick", "brick", "concrete", "glass", "concrete" };
        static const double bcol[4][3] = { { 0.46, 0.40, 0.35 }, { 0.52, 0.52, 0.54 }, { 0.34, 0.40, 0.50 }, { 0.58, 0.48, 0.38 } };
        for (i = 0; i < 8; i++) {
            int north = i < 4;
            double bz = north ? 0.085 : 0.915;
            double facez = north ? 0.144 : 0.856;
            double w = bw[i], hgt = bh[i];
            double bc[3];
            bc[0] = bcol[i % 4][0]; bc[1] = bcol[i % 4][1]; bc[2] = bcol[i % 4][2];
            PalPick(c, i, bc);
            AddStruct(c, "building", bx[i], 0.02 + hgt / 2.0, bz, w, hgt, 0.11, bc[0], bc[1], bc[2], bt[i], 1.0,
                      north ? "商住楼" : "综合楼", "");
            for (j = 0; j < 6; j++) {
                double wx = bx[i] + ((j % 3) - 1) * (w * 0.28);
                double wy = 0.095 + (j / 3) * (hgt * 0.34);
                int lit = ((i * 7 + j * 3 + 1) % 5) != 0;
                double wr = lit ? 1.0 : 0.18, wg = lit ? 0.82 : 0.24, wb = lit ? 0.50 : 0.36;
                if (c->tod == W_TOD_DAY && lit) { wr = 0.55; wg = 0.72; wb = 0.88; }
                AddStruct(c, "window", wx, wy, facez, 0.032, 0.042, 0.006, wr, wg, wb, "glass", 0.9, "窗", lit ? "warm" : "cool");
            }
        }
    }

    /* 路灯 6 组 */
    {
        static const double lx[6] = { 0.10, 0.42, 0.72, 0.26, 0.58, 0.90 };
        static const double lz[6] = { 0.325, 0.325, 0.325, 0.675, 0.675, 0.675 };
        for (i = 0; i < 6; i++) {
            AddStruct(c, "other", lx[i], 0.11, lz[i], 0.012, 0.22, 0.012, 0.20, 0.22, 0.25, "metal", 1.0, "路灯杆", "");
            AddStruct(c, "other", lx[i], 0.226, lz[i], 0.035, 0.015, 0.035, 1.0, 0.86, 0.55, "none", 1.0, "路灯", "warm");
        }
    }
    /* 红绿灯 2 组 */
    AddStruct(c, "other", 0.70, 0.10, 0.335, 0.012, 0.20, 0.012, 0.20, 0.22, 0.25, "metal", 1.0, "红绿灯杆", "");
    AddStruct(c, "other", 0.70, 0.215, 0.335, 0.028, 0.05, 0.02, 0.90, 0.20, 0.15, "none", 1.0, "红绿灯", "red");
    AddStruct(c, "other", 0.90, 0.10, 0.665, 0.012, 0.20, 0.012, 0.20, 0.22, 0.25, "metal", 1.0, "红绿灯杆", "");
    AddStruct(c, "other", 0.90, 0.215, 0.665, 0.028, 0.05, 0.02, 0.20, 0.75, 0.42, "none", 1.0, "红绿灯", "warm");

    /* 店铺招牌 6 */
    for (i = 0; i < 4; i++) {
        AddStruct(c, "sign", 0.13 + i * 0.245, 0.105, 0.146, 0.13, 0.032, 0.01,
                  sxcol[i][0], sxcol[i][1], sxcol[i][2], "none", 1.0, shopN[i], i == 0 ? "warm" : (i == 1 ? "red" : "blue"));
    }
    AddStruct(c, "sign", 0.14, 0.105, 0.854, 0.13, 0.032, 0.01, 0.92, 0.45, 0.20, "none", 1.0, shopS[0], "warm");
    AddStruct(c, "sign", 0.64, 0.105, 0.854, 0.12, 0.032, 0.01, 0.30, 0.50, 0.80, "none", 1.0, shopS[1], "cool");

    /* 空调外机 4 */
    AddStruct(c, "other", 0.06, 0.16, 0.146, 0.025, 0.018, 0.012, 0.62, 0.64, 0.66, "metal", 1.0, "空调外机", "");
    AddStruct(c, "other", 0.52, 0.16, 0.146, 0.025, 0.018, 0.012, 0.62, 0.64, 0.66, "metal", 1.0, "空调外机", "");
    AddStruct(c, "other", 0.72, 0.18, 0.854, 0.025, 0.018, 0.012, 0.62, 0.64, 0.66, "metal", 1.0, "空调外机", "");
    AddStruct(c, "other", 0.82, 0.18, 0.854, 0.025, 0.018, 0.012, 0.62, 0.64, 0.66, "metal", 1.0, "空调外机", "");

    /* 公交候车亭 4 */
    AddStruct(c, "other", 0.46, 0.088, 0.80, 0.18, 0.012, 0.05, 0.30, 0.32, 0.36, "metal", 1.0, "候车亭顶棚", "");
    AddStruct(c, "other", 0.38, 0.04, 0.80, 0.012, 0.08, 0.012, 0.24, 0.26, 0.30, "metal", 1.0, "候车亭立柱", "");
    AddStruct(c, "other", 0.54, 0.04, 0.80, 0.012, 0.08, 0.012, 0.24, 0.26, 0.30, "metal", 1.0, "候车亭立柱", "");
    AddStruct(c, "other", 0.46, 0.03, 0.815, 0.12, 0.02, 0.025, 0.48, 0.36, 0.24, "wood", 1.0, "候车长椅", "");

    /* 垃圾桶 3 */
    AddStruct(c, "other", 0.16, 0.02, 0.668, 0.02, 0.04, 0.02, 0.20, 0.44, 0.30, "metal", 1.0, "垃圾桶", "");
    AddStruct(c, "other", 0.64, 0.02, 0.332, 0.02, 0.04, 0.02, 0.20, 0.44, 0.30, "metal", 1.0, "垃圾桶", "");
    AddStruct(c, "other", 0.95, 0.02, 0.332, 0.02, 0.04, 0.02, 0.20, 0.44, 0.30, "metal", 1.0, "垃圾桶", "");

    /* 云 3 */
    AddStruct(c, "other", 0.22, 0.72, 0.30, 0.28, 0.035, 0.12, 0.85, 0.88, 0.92, "none", 0.55, "云", "");
    AddStruct(c, "other", 0.62, 0.78, 0.55, 0.32, 0.04, 0.13, 0.85, 0.88, 0.92, "none", 0.50, "云", "");
    AddStruct(c, "other", 0.82, 0.70, 0.22, 0.24, 0.03, 0.10, 0.85, 0.88, 0.92, "none", 0.50, "云", "");

    /* 行人 8 */
    for (h = 0; h < 8; h++) {
        double p[6];
        double z = (h % 2 == 0) ? (0.22 + (h % 3) * 0.035) : (0.72 + (h % 3) * 0.035);
        double x0 = (h % 2 == 0) ? 0.05 : 0.95;
        double x1 = (h % 2 == 0) ? 0.95 : 0.05;
        p[0] = x0; p[1] = z; p[2] = (x0 + x1) / 2.0; p[3] = z; p[4] = x1; p[5] = z;
        AddActor(c, "human", h == 0 ? "巡逻人员" : (h == 1 ? "上班族" : "行人"), x0, z, p, 3, 0.045 + (h % 4) * 0.01, 1, 1.0,
                 scols[h][0], scols[h][1], scols[h][2], "walk", 0.0, h == 0 ? "巡逻人员" : "行人");
    }
    /* 车辆 5 */
    {
        double c1[] = { 0.03, 0.44, 0.97, 0.44 };
        double c2[] = { 0.97, 0.575, 0.03, 0.575 };
        double c3[] = { 0.03, 0.44, 0.97, 0.44 };
        double c4[] = { 0.97, 0.575, 0.03, 0.575 };
        double c5[] = { 0.03, 0.44, 0.97, 0.44 };
        double b1[] = { 0.05, 0.365, 0.95, 0.365 };
        double b2[] = { 0.95, 0.635, 0.05, 0.635 };
        AddActor(c, "car", "轿车", 0.03, 0.44, c1, 2, 0.16, 1, 1.0, 0.78, 0.22, 0.20, "drive", 0.0, "轿车");
        AddActor(c, "car", "出租车", 0.97, 0.575, c2, 2, 0.18, 1, 1.0, 0.92, 0.78, 0.20, "drive", 0.0, "出租车");
        AddActor(c, "car", "SUV", 0.03, 0.44, c3, 2, 0.13, 1, 1.05, 0.82, 0.84, 0.86, "drive", 0.0, "SUV");
        AddActor(c, "car", "公交车", 0.97, 0.575, c4, 2, 0.10, 1, 1.5, 0.16, 0.42, 0.72, "drive", 0.0, "公交车");
        AddActor(c, "truck", "厢式货车", 0.03, 0.44, c5, 2, 0.12, 1, 1.15, 0.85, 0.84, 0.82, "drive", 0.0, "厢式货车");
        AddActor(c, "car", "自行车", 0.05, 0.365, b1, 2, 0.07, 1, 0.45, 0.25, 0.62, 0.32, "drive", 0.0, "自行车");
        AddActor(c, "car", "外卖单车", 0.95, 0.635, b2, 2, 0.065, 1, 0.45, 0.72, 0.42, 0.18, "drive", 0.0, "外卖单车");
    }
    /* 鸟群 4 */
    for (h = 0; h < 4; h++) {
        double bx = 0.30 + h * 0.13, bz = 0.45 + (h % 2) * 0.12;
        double bp[8];
        bp[0] = bx - 0.10; bp[1] = bz - 0.08; bp[2] = bx + 0.10; bp[3] = bz - 0.08;
        bp[4] = bx + 0.10; bp[5] = bz + 0.08; bp[6] = bx - 0.10; bp[7] = bz + 0.08;
        AddActor(c, "bird", "飞鸟", bx - 0.10, bz - 0.08, bp, 4, 0.07 + h * 0.01, 1, 0.8, 0.20, 0.20, 0.24, "fly", 0.40 + h * 0.04, "鸟群");
    }
    /* 行道树 5 + 动物 2 */
    {
        static const double tx[5] = { 0.22, 0.50, 0.66, 0.34, 0.78 };
        static const double tz[5] = { 0.30, 0.30, 0.30, 0.79, 0.79 };
        double d1[] = { 0.20, 0.68, 0.62, 0.80, 0.30, 0.80 };
        double d2[] = { 0.70, 0.28, 0.90, 0.20, 0.75, 0.22 };
        for (h = 0; h < 5; h++) {
            double tp[2];
            tp[0] = tx[h]; tp[1] = tz[h];
            AddActor(c, "tree", "行道树", tx[h], tz[h], tp, 1, 0.01, 1, 0.9 + (h % 3) * 0.12, 0.16, 0.42, 0.22, "sway", 0.0, "行道树");
        }
        AddActor(c, "animal", "流浪狗", 0.20, 0.68, d1, 3, 0.05, 1, 0.7, 0.55, 0.42, 0.30, "walk", 0.0, "狗");
        AddActor(c, "animal", "猫", 0.70, 0.28, d2, 3, 0.04, 1, 0.55, 0.35, 0.33, 0.36, "walk", 0.0, "猫");
    }
}

/* ---------------- 场景构建器：港口/码头 ---------------- */

static void BuildHarbor(BuildCtx* c) {
    int i;
    static const double ccol[6][3] = {
        { 0.72, 0.22, 0.20 }, { 0.16, 0.38, 0.66 }, { 0.16, 0.52, 0.50 },
        { 0.86, 0.48, 0.16 }, { 0.35, 0.52, 0.24 }, { 0.62, 0.58, 0.50 }
    };
    static const double r1x[7] = { 0.14, 0.27, 0.40, 0.53, 0.66, 0.79, 0.90 };
    static const double r2x[6] = { 0.20, 0.33, 0.46, 0.59, 0.72, 0.84 };
    static const double stx[3] = { 0.27, 0.53, 0.79 };
    static const double crx[3] = { 0.22, 0.52, 0.80 };
    static const double lx[4] = { 0.10, 0.36, 0.64, 0.90 };

    /* 码头平台 / 护边 / 水面 / 通道 */
    AddStruct(c, "dock", 0.5, 0.01, 0.18, 1.0, 0.02, 0.36, 0.42, 0.43, 0.45, "concrete", 1.0, "码头平台", "");
    AddStruct(c, "other", 0.5, 0.025, 0.362, 1.0, 0.05, 0.016, 0.24, 0.25, 0.27, "concrete", 1.0, "码头护边", "");
    AddStruct(c, "water", 0.5, 0.004, 0.685, 1.0, 0.008, 0.63, 0.05, 0.16, 0.26, "water", 0.93, "港区水面", "");
    AddStruct(c, "road", 0.48, 0.024, 0.30, 0.90, 0.008, 0.06, 0.20, 0.21, 0.23, "road", 1.0, "码头通道", "");
    for (i = 0; i < 4; i++) {
        AddStruct(c, "other", 0.15 + i * 0.22, 0.030, 0.30, 0.045, 0.006, 0.006, 0.90, 0.85, 0.55, "none", 1.0, "通道标线", "");
    }

    /* 港区仓库 2 + 门窗 */
    AddStruct(c, "building", 0.12, 0.075, 0.075, 0.20, 0.11, 0.07, 0.50, 0.52, 0.55, "metal", 1.0, "港区仓库A", "");
    AddStruct(c, "building", 0.74, 0.085, 0.075, 0.26, 0.13, 0.07, 0.46, 0.44, 0.40, "brick", 1.0, "港区仓库B", "");
    AddStruct(c, "door", 0.12, 0.055, 0.113, 0.07, 0.07, 0.008, 0.32, 0.36, 0.42, "metal", 1.0, "仓库大门", "warm");
    AddStruct(c, "door", 0.74, 0.06, 0.113, 0.09, 0.08, 0.008, 0.32, 0.36, 0.42, "metal", 1.0, "仓库大门", "warm");
    for (i = 0; i < 3; i++) {
        AddStruct(c, "window", 0.05 + i * 0.07, 0.095, 0.113, 0.03, 0.026, 0.006, 0.95, 0.82, 0.52, "glass", 0.85, "窗", "warm");
    }
    for (i = 0; i < 3; i++) {
        AddStruct(c, "window", 0.66 + i * 0.08, 0.105, 0.113, 0.032, 0.028, 0.006, 0.95, 0.82, 0.52, "glass", 0.85, "窗", "warm");
    }
    AddStruct(c, "sign", 0.74, 0.118, 0.115, 0.12, 0.024, 0.008, 0.16, 0.42, 0.70, "none", 1.0, "港区仓库B", "blue");
    AddStruct(c, "sign", 0.12, 0.118, 0.115, 0.10, 0.024, 0.008, 0.84, 0.62, 0.18, "none", 1.0, "港区仓库A", "warm");

    /* 集装箱 16（含叠放） */
    for (i = 0; i < 7; i++) {
        AddStruct(c, "container", r1x[i], 0.055, 0.165, 0.11, 0.07, 0.05,
                  ccol[i % 6][0], ccol[i % 6][1], ccol[i % 6][2], "metal", 1.0, "集装箱", "");
    }
    for (i = 0; i < 6; i++) {
        AddStruct(c, "container", r2x[i], 0.055, 0.24, 0.11, 0.07, 0.05,
                  ccol[(i + 2) % 6][0], ccol[(i + 2) % 6][1], ccol[(i + 2) % 6][2], "metal", 1.0, "集装箱", "");
    }
    for (i = 0; i < 3; i++) {
        AddStruct(c, "container", stx[i], 0.125, 0.165, 0.11, 0.07, 0.05,
                  ccol[(i + 4) % 6][0], ccol[(i + 4) % 6][1], ccol[(i + 4) % 6][2], "metal", 1.0, "集装箱(叠放)", "");
    }

    /* 龙门吊 3 台 */
    for (i = 0; i < 3; i++) {
        double cx = crx[i];
        AddStruct(c, "other", cx - 0.05, 0.15, 0.33, 0.014, 0.26, 0.014, 0.95, 0.72, 0.12, "metal", 1.0, "龙门吊支腿", "");
        AddStruct(c, "other", cx + 0.05, 0.15, 0.33, 0.014, 0.26, 0.014, 0.95, 0.72, 0.12, "metal", 1.0, "龙门吊支腿", "");
        AddStruct(c, "other", cx, 0.288, 0.33, 0.14, 0.016, 0.02, 0.95, 0.72, 0.12, "metal", 1.0, "龙门吊横梁", "");
        AddStruct(c, "other", cx, 0.300, 0.43, 0.02, 0.014, 0.24, 0.95, 0.72, 0.12, "metal", 1.0, "龙门吊吊臂", "");
        AddStruct(c, "other", cx, 0.24, 0.51, 0.004, 0.10, 0.004, 0.20, 0.22, 0.25, "metal", 1.0, "吊索", "");
        AddStruct(c, "other", cx, 0.185, 0.51, 0.024, 0.018, 0.024, 1.0, 0.55, 0.15, "metal", 1.0, "吊具", "warm");
    }

    /* 系缆桩 7 / 路灯 4 组 / 边角货箱 4 */
    for (i = 0; i < 7; i++) {
        AddStruct(c, "other", 0.07 + i * 0.143, 0.035, 0.345, 0.014, 0.03, 0.014, 0.15, 0.15, 0.17, "metal", 1.0, "系缆桩", "");
    }
    for (i = 0; i < 4; i++) {
        AddStruct(c, "other", lx[i], 0.12, 0.325, 0.012, 0.20, 0.012, 0.20, 0.22, 0.25, "metal", 1.0, "码头灯杆", "");
        AddStruct(c, "other", lx[i], 0.226, 0.325, 0.035, 0.014, 0.035, 1.0, 0.86, 0.55, "none", 1.0, "码头路灯", "warm");
    }
    AddStruct(c, "crate", 0.03, 0.036, 0.31, 0.032, 0.032, 0.032, 0.58, 0.44, 0.28, "wood", 1.0, "货箱", "");
    AddStruct(c, "crate", 0.03, 0.036, 0.28, 0.032, 0.032, 0.032, 0.54, 0.42, 0.28, "wood", 1.0, "货箱", "");
    AddStruct(c, "crate", 0.97, 0.036, 0.31, 0.032, 0.032, 0.032, 0.58, 0.44, 0.28, "wood", 1.0, "货箱", "");
    AddStruct(c, "crate", 0.97, 0.036, 0.28, 0.032, 0.032, 0.032, 0.54, 0.42, 0.28, "wood", 1.0, "货箱", "");

    /* 动态角色：船舶 / 海鸥 / 工人 / 叉车 / 车辆 */
    {
        double ship1[] = { 0.12, 0.72, 0.88, 0.72 };
        double ship2[] = { 0.86, 0.88, 0.14, 0.88 };
        double ship3[] = { 0.55, 0.61, 0.62, 0.61 };
        double boat[] = { 0.15, 0.95, 0.85, 0.95 };
        double h1[] = { 0.08, 0.305, 0.92, 0.305 };
        double h2[] = { 0.92, 0.288, 0.08, 0.288 };
        double h3[] = { 0.16, 0.318, 0.84, 0.318 };
        double h4[] = { 0.84, 0.298, 0.16, 0.298 };
        double h5[] = { 0.20, 0.312, 0.70, 0.312 };
        double h6[] = { 0.70, 0.278, 0.20, 0.278 };
        double f1[] = { 0.14, 0.285, 0.86, 0.285 };
        double f2[] = { 0.86, 0.320, 0.14, 0.320 };
        double car[] = { 0.92, 0.300, 0.08, 0.300 };
        double t1[] = { 0.10, 0.292, 0.90, 0.292 };
        double t2[] = { 0.90, 0.314, 0.10, 0.314 };
        double pl1[] = { 0.24, 0.125 };
        double pl2[] = { 0.84, 0.125 };
        double wcol[6][3] = {
            { 0.95, 0.55, 0.12 }, { 0.92, 0.78, 0.20 }, { 0.62, 0.64, 0.68 },
            { 0.20, 0.36, 0.58 }, { 0.86, 0.36, 0.18 }, { 0.30, 0.48, 0.40 }
        };
        AddActor(c, "ship", "集装箱货轮", 0.12, 0.72, ship1, 2, 0.022, 1, 1.6, 0.50, 0.18, 0.16, "sail", 0.0, "集装箱货轮");
        AddActor(c, "ship", "散货船", 0.86, 0.88, ship2, 2, 0.018, 1, 1.4, 0.20, 0.28, 0.36, "sail", 0.0, "散货船");
        AddActor(c, "ship", "停泊货轮", 0.55, 0.61, ship3, 2, 0.004, 1, 1.3, 0.30, 0.34, 0.40, "idle", 0.0, "停泊货轮");
        AddActor(c, "boat", "快艇", 0.15, 0.95, boat, 2, 0.070, 1, 0.8, 0.85, 0.86, 0.88, "sail", 0.0, "港区快艇");
        for (i = 0; i < 6; i++) {
            double bx = 0.25 + i * 0.10, bz = 0.58 + (i % 3) * 0.07;
            double bp[8];
            bp[0] = bx - 0.09; bp[1] = bz - 0.05; bp[2] = bx + 0.09; bp[3] = bz - 0.05;
            bp[4] = bx + 0.09; bp[5] = bz + 0.05; bp[6] = bx - 0.09; bp[7] = bz + 0.05;
            AddActor(c, "bird", "海鸥", bx - 0.09, bz - 0.05, bp, 4, 0.075 + (i % 3) * 0.012, 1, 0.8,
                     0.92, 0.93, 0.96, "fly", 0.32 + (i % 4) * 0.05, "海鸥");
        }
        AddActor(c, "human", "码头工人", 0.08, 0.305, h1, 2, 0.050, 1, 1.0, wcol[0][0], wcol[0][1], wcol[0][2], "walk", 0.0, "码头工人");
        AddActor(c, "human", "巡逻人员", 0.92, 0.288, h2, 2, 0.048, 1, 1.0, wcol[3][0], wcol[3][1], wcol[3][2], "walk", 0.0, "巡逻人员");
        AddActor(c, "human", "吊机指挥", 0.16, 0.318, h3, 2, 0.045, 1, 1.0, wcol[1][0], wcol[1][1], wcol[1][2], "walk", 0.0, "吊机指挥");
        AddActor(c, "human", "码头工人", 0.84, 0.298, h4, 2, 0.052, 1, 1.0, wcol[4][0], wcol[4][1], wcol[4][2], "walk", 0.0, "码头工人");
        AddActor(c, "human", "调度员", 0.20, 0.312, h5, 2, 0.042, 1, 1.0, wcol[2][0], wcol[2][1], wcol[2][2], "walk", 0.0, "调度员");
        AddActor(c, "human", "理货员", 0.70, 0.278, h6, 2, 0.046, 1, 1.0, wcol[5][0], wcol[5][1], wcol[5][2], "walk", 0.0, "理货员");
        AddActor(c, "truck", "叉车", 0.14, 0.285, f1, 2, 0.030, 1, 0.55, 0.90, 0.72, 0.16, "drive", 0.0, "叉车");
        AddActor(c, "truck", "叉车", 0.86, 0.320, f2, 2, 0.028, 1, 0.50, 0.92, 0.52, 0.14, "drive", 0.0, "叉车");
        AddActor(c, "car", "港区巡逻车", 0.92, 0.300, car, 2, 0.055, 1, 0.85, 0.14, 0.26, 0.48, "drive", 0.0, "港区巡逻车");
        AddActor(c, "truck", "集装箱卡车", 0.10, 0.292, t1, 2, 0.040, 1, 1.15, 0.82, 0.82, 0.84, "drive", 0.0, "集装箱卡车");
        AddActor(c, "truck", "集装箱卡车", 0.90, 0.314, t2, 2, 0.036, 1, 1.10, 0.72, 0.30, 0.24, "drive", 0.0, "集装箱卡车");
        AddActor(c, "plant", "棕榈", 0.24, 0.125, pl1, 1, 0.01, 1, 0.7, 0.18, 0.44, 0.26, "sway", 0.0, "棕榈");
        AddActor(c, "plant", "棕榈", 0.84, 0.125, pl2, 1, 0.01, 1, 0.7, 0.18, 0.44, 0.26, "sway", 0.0, "棕榈");
    }
}

/* ---------------- 场景构建器：机场 ---------------- */

static void BuildAirport(BuildCtx* c) {
    int i;
    /* 地面/滑行道/跑道 */
    AddStruct(c, "floor", 0.5, 0.01, 0.235, 1.0, 0.02, 0.25, 0.40, 0.42, 0.45, "concrete", 1.0, "停机坪", "");
    AddStruct(c, "floor", 0.5, 0.01, 0.90, 1.0, 0.02, 0.20, 0.12, 0.22, 0.14, "grass", 1.0, "草地区", "");
    AddStruct(c, "road", 0.5, 0.006, 0.41, 0.98, 0.012, 0.09, 0.24, 0.25, 0.27, "road", 1.0, "滑行道", "");
    AddStruct(c, "runway", 0.5, 0.006, 0.62, 0.97, 0.012, 0.30, 0.16, 0.17, 0.19, "road", 1.0, "跑道 09/27", "");

    /* 跑道中线 12 / 跑道端线 8 / 滑行道中线 6 / 服务车道线 5 */
    for (i = 0; i < 12; i++) {
        AddStruct(c, "other", 0.08 + i * 0.076, 0.013, 0.62, 0.035, 0.006, 0.008, 0.92, 0.92, 0.92, "none", 1.0, "跑道中线", "");
    }
    for (i = 0; i < 4; i++) {
        AddStruct(c, "other", 0.045, 0.013, 0.53 + i * 0.06, 0.05, 0.006, 0.015, 0.92, 0.92, 0.92, "none", 1.0, "跑道端线", "");
        AddStruct(c, "other", 0.955, 0.013, 0.53 + i * 0.06, 0.05, 0.006, 0.015, 0.92, 0.92, 0.92, "none", 1.0, "跑道端线", "");
    }
    for (i = 0; i < 6; i++) {
        AddStruct(c, "other", 0.12 + i * 0.15, 0.013, 0.41, 0.05, 0.006, 0.008, 0.92, 0.82, 0.25, "none", 1.0, "滑行道中线", "");
    }
    for (i = 0; i < 5; i++) {
        AddStruct(c, "other", 0.12 + i * 0.18, 0.022, 0.30, 0.06, 0.006, 0.008, 0.90, 0.90, 0.90, "none", 1.0, "服务车道线", "");
    }

    /* 航站楼 / 雨棚 / 窗 / 招牌 / 入口 */
    AddStruct(c, "building", 0.50, 0.12, 0.07, 0.62, 0.20, 0.09, 0.62, 0.66, 0.72, "glass", 1.0, "航站楼 T1", "");
    AddStruct(c, "other", 0.50, 0.212, 0.125, 0.64, 0.014, 0.03, 0.36, 0.40, 0.46, "metal", 1.0, "航站楼雨棚", "");
    {
        static const double wx[8] = { 0.22, 0.28, 0.34, 0.40, 0.60, 0.66, 0.72, 0.78 };
        for (i = 0; i < 8; i++) {
            AddStruct(c, "window", wx[i], 0.115, 0.116, 0.045, 0.06, 0.006, 0.55, 0.75, 0.90, "glass", 0.85, "航站楼玻璃窗", "cool");
        }
    }
    AddStruct(c, "sign", 0.50, 0.178, 0.117, 0.16, 0.03, 0.008, 0.14, 0.40, 0.78, "none", 1.0, "航站楼 T1", "blue");
    AddStruct(c, "door", 0.50, 0.075, 0.117, 0.10, 0.11, 0.008, 0.30, 0.36, 0.44, "metal", 1.0, "出发大厅入口", "warm");

    /* 机库 / 塔台 / 廊桥 / 储油罐 / 风向袋 */
    AddStruct(c, "building", 0.10, 0.095, 0.07, 0.17, 0.15, 0.10, 0.50, 0.53, 0.58, "metal", 1.0, "机库", "");
    AddStruct(c, "door", 0.10, 0.065, 0.122, 0.10, 0.09, 0.008, 0.22, 0.25, 0.30, "metal", 1.0, "机库大门", "warm");
    AddStruct(c, "sign", 0.10, 0.145, 0.122, 0.08, 0.024, 0.008, 0.85, 0.62, 0.16, "none", 1.0, "机库", "warm");
    AddStruct(c, "other", 0.90, 0.13, 0.09, 0.026, 0.22, 0.026, 0.62, 0.64, 0.68, "concrete", 1.0, "塔台塔身", "");
    AddStruct(c, "other", 0.90, 0.258, 0.09, 0.06, 0.046, 0.06, 0.35, 0.62, 0.85, "glass", 0.85, "塔台控制室", "blue");
    AddStruct(c, "other", 0.90, 0.30, 0.09, 0.005, 0.045, 0.005, 0.80, 0.20, 0.20, "metal", 1.0, "塔台天线", "red");
    AddStruct(c, "other", 0.34, 0.085, 0.145, 0.025, 0.016, 0.06, 0.55, 0.58, 0.62, "metal", 1.0, "登机廊桥", "");
    AddStruct(c, "other", 0.66, 0.085, 0.145, 0.025, 0.016, 0.06, 0.55, 0.58, 0.62, "metal", 1.0, "登机廊桥", "");
    AddStruct(c, "container", 0.94, 0.05, 0.16, 0.035, 0.06, 0.035, 0.82, 0.80, 0.74, "metal", 1.0, "储油罐", "");
    AddStruct(c, "container", 0.94, 0.05, 0.21, 0.035, 0.06, 0.035, 0.82, 0.80, 0.74, "metal", 1.0, "储油罐", "");
    AddStruct(c, "container", 0.90, 0.05, 0.185, 0.035, 0.06, 0.035, 0.82, 0.80, 0.74, "metal", 1.0, "储油罐", "");
    AddStruct(c, "other", 0.05, 0.06, 0.30, 0.008, 0.08, 0.008, 0.86, 0.86, 0.84, "metal", 1.0, "风向袋杆", "");
    AddStruct(c, "other", 0.075, 0.092, 0.30, 0.045, 0.015, 0.015, 0.90, 0.35, 0.15, "none", 1.0, "风向袋", "warm");

    /* 跑道边灯 16 / 滑行道灯 6 */
    for (i = 0; i < 8; i++) {
        double x = 0.08 + i * 0.12;
        AddStruct(c, "other", x, 0.015, 0.475, 0.008, 0.012, 0.008, 1.0, 0.85, 0.50, "none", 1.0, "跑道边灯", "warm");
        AddStruct(c, "other", x, 0.015, 0.765, 0.008, 0.012, 0.008, 1.0, 0.85, 0.50, "none", 1.0, "跑道边灯", "warm");
    }
    for (i = 0; i < 6; i++) {
        AddStruct(c, "other", 0.12 + i * 0.15, 0.015, 0.366, 0.008, 0.012, 0.008, 0.25, 0.50, 0.95, "none", 1.0, "滑行道灯", "blue");
    }

    /* 动态角色：飞机 / 车辆 / 人员 / 飞鸟 / 树 */
    {
        double pl1[] = { 0.08, 0.62, 0.92, 0.62 };
        double pl2[] = { 0.15, 0.55, 0.85, 0.55, 0.85, 0.72, 0.15, 0.72 };
        double pl3[] = { 0.08, 0.41, 0.90, 0.41 };
        double v1[] = { 0.05, 0.30, 0.95, 0.30 };
        double v2[] = { 0.95, 0.33, 0.05, 0.33 };
        double v3[] = { 0.05, 0.27, 0.95, 0.27 };
        double v4[] = { 0.95, 0.25, 0.05, 0.25 };
        double t1[] = { 0.06, 0.92 };
        double t2[] = { 0.94, 0.92 };
        double hcol[7][3] = {
            { 0.18, 0.24, 0.40 }, { 0.55, 0.22, 0.22 }, { 0.30, 0.34, 0.30 }, { 0.80, 0.78, 0.72 },
            { 0.95, 0.55, 0.12 }, { 0.92, 0.78, 0.20 }, { 0.30, 0.48, 0.62 }
        };
        AddActor(c, "plane", "客机", 0.08, 0.62, pl1, 2, 0.12, 1, 1.2, 0.88, 0.90, 0.94, "drive", 0.0, "客机 CA1234");
        AddActor(c, "plane", "起飞机", 0.15, 0.55, pl2, 4, 0.08, 1, 1.0, 0.86, 0.88, 0.92, "fly", 0.42, "起飞机");
        AddActor(c, "plane", "滑行客机", 0.08, 0.41, pl3, 2, 0.05, 1, 0.9, 0.80, 0.84, 0.90, "drive", 0.0, "滑行客机");
        AddActor(c, "truck", "行李牵引车", 0.05, 0.30, v1, 2, 0.050, 1, 0.7, 0.85, 0.80, 0.35, "drive", 0.0, "行李牵引车");
        AddActor(c, "truck", "加油车", 0.95, 0.33, v2, 2, 0.045, 1, 0.8, 0.78, 0.25, 0.20, "drive", 0.0, "加油车");
        AddActor(c, "car", "摆渡车", 0.05, 0.27, v3, 2, 0.070, 1, 1.1, 0.20, 0.45, 0.72, "drive", 0.0, "摆渡车");
        AddActor(c, "truck", "航空食品车", 0.95, 0.25, v4, 2, 0.040, 1, 0.75, 0.88, 0.88, 0.86, "drive", 0.0, "航空食品车");
        for (i = 0; i < 7; i++) {
            double z = 0.14 + (i % 4) * 0.022 + (i >= 4 ? 0.06 : 0.0);
            double x0 = (i % 2) ? 0.90 : 0.06;
            double x1 = (i % 2) ? 0.06 : 0.90;
            double hp[6];
            hp[0] = x0; hp[1] = z; hp[2] = 0.48; hp[3] = z; hp[4] = x1; hp[5] = z;
            AddActor(c, "human", i >= 4 ? "地勤人员" : "旅客", x0, z, hp, 3, 0.045 + (i % 3) * 0.008, 1, 1.0,
                     hcol[i][0], hcol[i][1], hcol[i][2], "walk", 0.0, i >= 4 ? (i == 4 ? "地勤人员" : "机组人员") : "旅客");
        }
        for (i = 0; i < 4; i++) {
            double bx = 0.25 + i * 0.15, bz = 0.80 + (i % 2) * 0.06;
            double bp[8];
            bp[0] = bx - 0.08; bp[1] = bz - 0.04; bp[2] = bx + 0.08; bp[3] = bz - 0.04;
            bp[4] = bx + 0.08; bp[5] = bz + 0.04; bp[6] = bx - 0.08; bp[7] = bz + 0.04;
            AddActor(c, "bird", "飞鸟", bx - 0.08, bz - 0.04, bp, 4, 0.07 + i * 0.01, 1, 0.8, 0.20, 0.20, 0.24, "fly", 0.34 + i * 0.04, "飞鸟");
        }
        AddActor(c, "tree", "树", 0.06, 0.92, t1, 1, 0.01, 1, 0.9, 0.16, 0.42, 0.22, "sway", 0.0, "树");
        AddActor(c, "tree", "树", 0.94, 0.92, t2, 1, 0.01, 1, 0.9, 0.16, 0.42, 0.22, "sway", 0.0, "树");
    }
}

/* ---------------- 环境 / 照片媒体 / 事件 ---------------- */

static void SetEnv(BuildCtx* c, cJSON* env) {
    double wind = 0.32, fog = 0.20, exposure = 1.0;
    double st[3] = { 0.02, 0.03, 0.08 }, sb[3] = { 0.06, 0.08, 0.14 };
    double sd[3] = { 0.30, 0.80, -0.50 }, sc[3] = { 0.62, 0.72, 0.95 };
    double si = 0.35;
    const char* tod_s = "night";
    const char* wx_s = "clear";
    if (c->tod == W_TOD_DAWN) {
        tod_s = "dawn"; st[0] = 0.20; st[1] = 0.26; st[2] = 0.46; sb[0] = 0.96; sb[1] = 0.62; sb[2] = 0.42;
        sd[0] = -0.60; sd[1] = 0.25; sd[2] = 0.70; sc[0] = 1.0; sc[1] = 0.72; sc[2] = 0.48; si = 0.75;
        wind = 0.25; fog = 0.28; exposure = 1.0;
    } else if (c->tod == W_TOD_DAY) {
        tod_s = "day"; st[0] = 0.25; st[1] = 0.50; st[2] = 0.90; sb[0] = 0.72; sb[1] = 0.86; sb[2] = 0.98;
        sd[0] = 0.40; sd[1] = 0.85; sd[2] = 0.30; sc[0] = 1.0; sc[1] = 0.95; sc[2] = 0.85; si = 1.15;
        wind = 0.35; fog = 0.08; exposure = 1.0;
    } else if (c->tod == W_TOD_DUSK) {
        tod_s = "dusk"; st[0] = 0.16; st[1] = 0.14; st[2] = 0.36; sb[0] = 0.92; sb[1] = 0.46; sb[2] = 0.30;
        sd[0] = 0.65; sd[1] = 0.18; sd[2] = 0.60; sc[0] = 1.0; sc[1] = 0.55; sc[2] = 0.32; si = 0.65;
        wind = 0.30; fog = 0.26; exposure = 1.05;
    } else {
        wind = 0.28; fog = 0.18; exposure = 1.15;
    }
    if (c->weather == W_WX_RAIN) {
        wx_s = "rain";
        st[0] *= 0.60; st[1] *= 0.62; st[2] *= 0.70; sb[0] *= 0.60; sb[1] *= 0.62; sb[2] *= 0.70;
        si *= 0.55; if (fog < 0.45) fog = 0.45; if (wind < 0.55) wind = 0.55; exposure *= 1.08;
    } else if (c->weather == W_WX_SNOW) {
        wx_s = "snow";
        st[0] = st[0] * 0.55 + 0.40; st[1] = st[1] * 0.55 + 0.42; st[2] = st[2] * 0.55 + 0.46;
        sb[0] = sb[0] * 0.55 + 0.42; sb[1] = sb[1] * 0.55 + 0.44; sb[2] = sb[2] * 0.55 + 0.47;
        si *= 0.65; if (fog < 0.42) fog = 0.42; if (wind < 0.25) wind = 0.25; exposure = 0.95;
    } else if (c->weather == W_WX_FOG) {
        wx_s = "fog";
        st[0] = st[0] * 0.5 + 0.30; st[1] = st[1] * 0.5 + 0.32; st[2] = st[2] * 0.5 + 0.35;
        sb[0] = sb[0] * 0.5 + 0.40; sb[1] = sb[1] * 0.5 + 0.42; sb[2] = sb[2] * 0.5 + 0.44;
        si *= 0.50; if (fog < 0.62) fog = 0.62; exposure = 1.02;
    }
    if (!env) return;
    cJSON_AddStringToObject(env, "time_of_day", tod_s);
    cJSON_AddStringToObject(env, "weather", wx_s);
    cJSON_AddNumberToObject(env, "wind", R4(ClampD(wind, 0.0, 1.0)));
    cJSON_AddNumberToObject(env, "fog", R4(ClampD(fog, 0.0, 1.0)));
    cJSON_AddNumberToObject(env, "exposure", R4(ClampD(exposure, 0.4, 2.0)));
    cJSON_AddItemToObject(env, "sky_top", Arr3(Clamp01(st[0]), Clamp01(st[1]), Clamp01(st[2])));
    cJSON_AddItemToObject(env, "sky_bottom", Arr3(Clamp01(sb[0]), Clamp01(sb[1]), Clamp01(sb[2])));
    cJSON_AddItemToObject(env, "sun_dir", Arr3(ClampD(sd[0], -1, 1), ClampD(sd[1], -1, 1), ClampD(sd[2], -1, 1)));
    cJSON_AddItemToObject(env, "sun_color", Arr3(Clamp01(sc[0]), Clamp01(sc[1]), Clamp01(sc[2])));
    cJSON_AddNumberToObject(env, "sun_intensity", R4(ClampD(si, 0.0, 2.5)));
}

static void SetVec3Field(cJSON* obj, const char* key, double a, double b, double c) {
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddItemToObject(obj, key, Arr3(a, b, c));
}
static void SetVec2Field(cJSON* obj, const char* key, double a, double b) {
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddItemToObject(obj, key, Arr2(a, b));
}

static void PlaceMedia(BuildCtx* c) {
    int n, i;
    if (!c || !c->media) return;
    n = cJSON_GetArraySize(c->media);
    for (i = 0; i < n; i++) {
        cJSON* m = cJSON_GetArrayItem(c->media, i);
        const char* type;
        int is_video;
        double w, h, px = 0.5, py = 0.25, pz = 0.5, fx = 0.0, fy = 0.0, fz = 1.0;
        if (!m) continue;
        type = JStrP(m, "type");
        is_video = strcmp(type, "video") == 0;
        w = is_video ? 0.16 : 0.12;
        h = is_video ? 0.09 : 0.09;
        if (c->scene_type == W_TYPE_WAREHOUSE) {
            if (i >= 10) {
                pz = 0.928; fz = -1.0;
                px = 0.30 + (i - 10) * 0.15;
                py = 0.20;
            } else {
                int col = i % 5, row = i / 5;
                pz = 0.066; fz = 1.0;
                px = 0.24 + col * 0.13;
                py = row ? 0.135 : 0.235;
            }
        } else if (c->scene_type == W_TYPE_STREET) {
            int side = i % 2, idx = i / 2;
            px = 0.12 + idx * 0.15;
            py = 0.27;
            pz = side ? 0.853 : 0.147;
            fz = side ? -1.0 : 1.0;
        } else if (c->scene_type == W_TYPE_HARBOR) {
            px = 0.14 + (i % 6) * 0.14;
            py = 0.20 - (i / 6) * 0.075;
            pz = 0.352;
            fz = 1.0;
        } else {
            px = 0.22 + (i % 6) * 0.105;
            py = 0.16 - (i / 6) * 0.08;
            pz = 0.136;
            fz = 1.0;
        }
        SetVec3Field(m, "pos", Clamp01(px), Clamp01(py), Clamp01(pz));
        SetVec2Field(m, "size", w, h);
        SetVec3Field(m, "rot", 0.0, 0.0, 0.0);
        SetVec3Field(m, "facing", fx, fy, fz);
    }
}

/* 真实房间相册墙：把实拍照片/视频帧排布在房间背侧（z<0，朝外），不遮挡 3DGS 主体 */
static void PlaceMediaGallery(BuildCtx* c) {
    int n, i, cols, rows, idx;
    if (!c || !c->media) return;
    n = cJSON_GetArraySize(c->media);
    if (n <= 0) return;
    cols = n <= 4 ? n : 4;
    rows = (n + cols - 1) / cols;
    for (i = 0; i < n; i++) {
        cJSON* m = cJSON_GetArrayItem(c->media, i);
        int r, col;
        double w = 0.18, h = 0.135, x, y;
        if (!m) continue;
        idx = i;
        r = idx / cols;
        col = idx % cols;
        x = 0.5 + (col - (cols - 1) / 2.0) * 0.205;
        y = 0.5 + (rows - 1) / 2.0 * 0.155 - r * 0.155;
        if (y < 0.12) y = 0.12;
        if (y > 0.86) y = 0.86;
        SetVec3Field(m, "pos", x, y, -0.12);
        SetVec2Field(m, "size", w, h);
        SetVec3Field(m, "rot", 0.0, 0.0, 0.0);
        SetVec3Field(m, "facing", 0.0, 0.0, -1.0);
    }
}

static cJSON* BuildEvents(cJSON* anchors, int scene_type, int allow_synth) {
    cJSON* ev = cJSON_CreateArray();
    int n = anchors ? cJSON_GetArraySize(anchors) : 0;
    int i, added = 0;
    if (!ev) return NULL;
    for (i = 0; i < n && added < 16; i++) {
        cJSON* a = cJSON_GetArrayItem(anchors, i);
        const char* ak;
        const char* et = "trace";
        cJSON* e;
        if (!a) continue;
        ak = JStrP(a, "kind");
        if (!strcmp(ak, "blood")) et = "blood";
        else if (!strcmp(ak, "footprint")) et = "trace";
        else if (!strcmp(ak, "camera")) et = "movement";
        else if (!strcmp(ak, "evidence")) et = "drop";
        e = cJSON_CreateObject();
        if (!e) continue;
        cJSON_AddNumberToObject(e, "t", R4(0.6 + i * 0.8));
        cJSON_AddStringToObject(e, "type", et);
        cJSON_AddItemToObject(e, "pos", Arr3(JNum(a, "x", 0.5), JNum(a, "y", 0.5), JNum(a, "z", 0.5)));
        cJSON_AddStringToObject(e, "label", JStrP(a, "label"));
        cJSON_AddStringToObject(e, "evidence_id", JStrP(a, "evidence_id"));
        cJSON_AddItemToArray(ev, e);
        added++;
    }
    if (allow_synth && added < 3) {
        const char* lbl1 = "巡逻人员经过";
        const char* lbl2 = "现场动态轨迹";
        const char* et2 = "movement";
        double pos1[3] = { 0.5, 0.05, 0.5 }, pos2[3] = { 0.3, 0.08, 0.7 }, pos3[3] = { 0.7, 0.05, 0.3 };
        double t0 = 0.5 + added * 0.8;
        cJSON* e;
        if (scene_type == W_TYPE_WAREHOUSE) { lbl1 = "主通道巡查"; lbl2 = "货物移动"; pos1[0] = 0.5; pos1[2] = 0.46; }
        else if (scene_type == W_TYPE_STREET) { lbl1 = "路口车辆交会"; lbl2 = "行人穿行"; et2 = "collision"; pos1[0] = 0.79; pos1[2] = 0.5; }
        else if (scene_type == W_TYPE_HARBOR) { lbl1 = "码头巡逻"; lbl2 = "吊装作业"; pos1[0] = 0.52; pos1[2] = 0.30; }
        else { lbl1 = "飞机滑行"; lbl2 = "地勤车辆通行"; pos1[0] = 0.5; pos1[2] = 0.62; }
        e = cJSON_CreateObject();
        if (e) {
            cJSON_AddNumberToObject(e, "t", R4(t0));
            cJSON_AddStringToObject(e, "type", "movement");
            cJSON_AddItemToObject(e, "pos", Arr3(pos1[0], pos1[1], pos1[2]));
            cJSON_AddStringToObject(e, "label", lbl1);
            cJSON_AddStringToObject(e, "evidence_id", "");
            cJSON_AddItemToArray(ev, e);
            added++;
        }
        if (added < 3) {
            e = cJSON_CreateObject();
            if (e) {
                cJSON_AddNumberToObject(e, "t", R4(t0 + 0.8));
                cJSON_AddStringToObject(e, "type", et2);
                cJSON_AddItemToObject(e, "pos", Arr3(pos2[0], pos2[1], pos2[2]));
                cJSON_AddStringToObject(e, "label", lbl2);
                cJSON_AddStringToObject(e, "evidence_id", "");
                cJSON_AddItemToArray(ev, e);
                added++;
            }
        }
        if (added < 3) {
            e = cJSON_CreateObject();
            if (e) {
                cJSON_AddNumberToObject(e, "t", R4(t0 + 1.6));
                cJSON_AddStringToObject(e, "type", "trace");
                cJSON_AddItemToObject(e, "pos", Arr3(pos3[0], pos3[1], pos3[2]));
                cJSON_AddStringToObject(e, "label", "痕迹发现");
                cJSON_AddStringToObject(e, "evidence_id", "");
                cJSON_AddItemToArray(ev, e);
                added++;
            }
        }
    }
    return ev;
}

/* ---------------- 场景组装 ---------------- */

typedef struct SceneParams {
    char id[80];
    char case_id[160];
    char title[320];
    char summary[1200];
    char prompt[400];
    char model_id[160];
    int scene_type;
    int tod;
    int weather;
    int ai_used;
    const char* source_mode;
    cJSON* anchors;
    cJSON* media;
    cJSON* splats;
    cJSON* hint_colors;
    cJSON* hint_structs;
    cJSON* hint_actors;
    NoteList notes;
} SceneParams;

static void AppendStr(char* buf, size_t cap, const char* s) {
    size_t cur;
    if (!buf || !cap || !s || !s[0]) return;
    cur = strlen(buf);
    if (cur + 1 >= cap) return;
    _snprintf(buf + cur, cap - cur, "%s", s);
    buf[cap - 1] = 0;
}

static cJSON* BuildLocalScene(SceneParams* sp) {
    cJSON* root = cJSON_CreateObject();
    cJSON* env = NULL;
    cJSON* events = NULL;
    cJSON* notes = NULL;
    cJSON* source = NULL;
    cJSON* bounds = NULL;
    BuildCtx c;
    double pal[8][3];
    int pal_n = 0, i;
    int is_real = (sp->source_mode && !strcmp(sp->source_mode, "realroom"));
    char summary_buf[1200];
    const char* type_cn = "街区";
    if (!root) return NULL;
    memset(&c, 0, sizeof(c));
    memset(pal, 0, sizeof(pal));
    RngInit(&c.rng, sp->id);
    c.scene_type = sp->scene_type;
    c.tod = sp->tod;
    c.weather = sp->weather;
    c.hint_structs = is_real ? NULL : sp->hint_structs;
    c.hint_actors = is_real ? NULL : sp->hint_actors;
    c.notes = &sp->notes;
    if (sp->hint_colors && cJSON_IsArray(sp->hint_colors)) {
        int n = cJSON_GetArraySize(sp->hint_colors);
        for (i = 0; i < n && pal_n < 8; i++) {
            cJSON* it = cJSON_GetArrayItem(sp->hint_colors, i);
            if (it && cJSON_IsString(it) && it->valuestring && ParseColorStr(it->valuestring, pal[pal_n])) pal_n++;
        }
    }
    if (pal_n > 0) {
        for (i = 0; i < pal_n; i++) { c.pal[i][0] = pal[i][0]; c.pal[i][1] = pal[i][1]; c.pal[i][2] = pal[i][2]; }
        c.pal_n = pal_n;
    }
    c.structures = cJSON_CreateArray();
    c.actors = cJSON_CreateArray();
    c.media = sp->media ? sp->media : cJSON_CreateArray();
    if (!c.structures || !c.actors) {
        if (c.structures) cJSON_Delete(c.structures);
        if (c.actors) cJSON_Delete(c.actors);
        cJSON_Delete(root);
        return NULL;
    }
    if (is_real) {
        /* 真实房间融合：3DGS 扫描即真实几何与外观，不生成任何程序化建筑、货物或动态角色 */
        type_cn = "真实房间融合";
        c.st_count = 0;
        c.ac_count = 0;
    } else if (sp->scene_type == W_TYPE_WAREHOUSE) { BuildWarehouse(&c, sp->prompt); type_cn = "仓库/室内"; }
    else if (sp->scene_type == W_TYPE_HARBOR) { BuildHarbor(&c); type_cn = "港口/码头"; }
    else if (sp->scene_type == W_TYPE_AIRPORT) { BuildAirport(&c); type_cn = "机场"; }
    else { BuildStreet(&c); type_cn = "城市街区"; }
    if (!is_real) ApplyHintExtras(&c);
    if (is_real) PlaceMediaGallery(&c);
    else PlaceMedia(&c);
    events = BuildEvents(sp->anchors, sp->scene_type, !is_real);

    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "id", sp->id);
    cJSON_AddStringToObject(root, "case_id", sp->case_id);
    cJSON_AddStringToObject(root, "title", sp->title);
    source = cJSON_CreateObject();
    cJSON_AddStringToObject(source, "mode", sp->source_mode ? sp->source_mode : "procedural");
    cJSON_AddStringToObject(source, "model_id", sp->model_id);
    cJSON_AddStringToObject(source, "prompt", sp->prompt);
    cJSON_AddItemToObject(root, "source", source);
    bounds = cJSON_CreateObject();
    cJSON_AddNumberToObject(bounds, "x", 1.0);
    cJSON_AddNumberToObject(bounds, "y", 1.0);
    cJSON_AddNumberToObject(bounds, "z", 1.0);
    cJSON_AddItemToObject(root, "bounds", bounds);
    cJSON_AddBoolToObject(root, "indoor", is_real ? 1 : 0);
    env = cJSON_CreateObject();
    if (is_real) {
        /* 室内中性柔光：避免蓝天草地等室外元素破坏真实房间观感 */
        cJSON_AddStringToObject(env, "time_of_day", "day");
        cJSON_AddStringToObject(env, "weather", "clear");
        cJSON_AddNumberToObject(env, "wind", 0.04);
        cJSON_AddNumberToObject(env, "fog", 0.03);
        cJSON_AddNumberToObject(env, "exposure", 1.08);
        cJSON_AddItemToObject(env, "sky_top", Arr3(0.07, 0.08, 0.11));
        cJSON_AddItemToObject(env, "sky_bottom", Arr3(0.16, 0.17, 0.20));
        cJSON_AddItemToObject(env, "sun_dir", Arr3(0.45, 0.82, 0.35));
        cJSON_AddItemToObject(env, "sun_color", Arr3(1.0, 0.96, 0.90));
        cJSON_AddNumberToObject(env, "sun_intensity", 1.05);
    } else {
        SetEnv(&c, env);
    }
    cJSON_AddItemToObject(root, "environment", env);
    if (sp->splats) cJSON_AddItemToObject(root, "splats", sp->splats);
    else cJSON_AddItemToObject(root, "splats", cJSON_CreateArray());
    cJSON_AddItemToObject(root, "media", c.media);
    cJSON_AddItemToObject(root, "structures", c.structures);
    cJSON_AddItemToObject(root, "actors", c.actors);
    cJSON_AddItemToObject(root, "events", events ? events : cJSON_CreateArray());
    cJSON_AddItemToObject(root, "anchors", sp->anchors ? sp->anchors : cJSON_CreateArray());

    if (sp->summary && sp->summary[0]) {
        CopyS(summary_buf, sizeof(summary_buf), sp->summary);
    } else {
        char env_cn[32];
        _snprintf(env_cn, sizeof(env_cn), "%s/%s",
                  sp->tod == W_TOD_NIGHT ? "夜晚" : (sp->tod == W_TOD_DAWN ? "清晨" : (sp->tod == W_TOD_DAY ? "白天" : "黄昏")),
                  sp->weather == W_WX_RAIN ? "雨" : (sp->weather == W_WX_SNOW ? "雪" : (sp->weather == W_WX_FOG ? "雾" : "晴")));
        env_cn[sizeof(env_cn) - 1] = 0;
        if (is_real) {
            _snprintf(summary_buf, sizeof(summary_buf),
                      "%s：真实房间融合（清理后的 3DGS 现场模型为真实几何，融合 %d 项实拍照片/视频资料，不生成程序化建筑与角色）。",
                      sp->title, cJSON_GetArraySize(c.media));
        } else {
            _snprintf(summary_buf, sizeof(summary_buf),
                      "%s：%s实景世界（%s，%s），包含 %d 个场景结构、%d 个动态对象%s。",
                      sp->title, sp->scene_type == W_TYPE_WAREHOUSE ? "室内" : (sp->scene_type == W_TYPE_STREET ? "街区" : type_cn),
                      type_cn, env_cn, c.st_count, c.ac_count,
                      sp->model_id[0] ? "，并融合本案 3DGS 现场模型" : "");
        }
        summary_buf[sizeof(summary_buf) - 1] = 0;
    }
    cJSON_AddStringToObject(root, "summary", summary_buf);
    notes = cJSON_CreateArray();
    for (i = 0; i < sp->notes.n; i++) cJSON_AddItemToArray(notes, cJSON_CreateString(sp->notes.items[i]));
    cJSON_AddItemToObject(root, "notes", notes);
    return root;
}

/* ---------------- 图片/资产辅助 ---------------- */

typedef struct InImg {
    char* b64;
    char mime[48];
    char name[128];
    char label[80];
    char kind[8];       /* photo / video */
    char asset_id[80];
    int has_name;
    int ref_asset;
} InImg;

static int LoadAssetRow(const char* id, char* mime, int mcap, char* name, int ncap, char** data_out) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (data_out) *data_out = NULL;
    if (!id || !id[0]) return 0;
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(mime,''),COALESCE(name,''),COALESCE(data_b64,'') FROM scene_world_assets WHERE id=? LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            if (mime && mcap) CopyS(mime, mcap, Txt(st, 0));
            if (name && ncap) CopyS(name, ncap, Txt(st, 1));
            if (data_out) *data_out = _strdup(Txt(st, 2));
            found = 1;
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}

static int SaveAssetRow(const char* case_id, const char* mime, const char* name, const char* b64, char* id_out, int idcap) {
    char id[80], at[32];
    int ch = 0, ok;
    const char* ps[6];
    if (!case_id || !case_id[0] || !b64 || !b64[0]) return 0;
    NewId("wa", id, sizeof(id));
    NowStr(at, sizeof(at));
    ps[0] = id; ps[1] = case_id; ps[2] = mime ? mime : "image/jpeg"; ps[3] = b64; ps[4] = name ? name : ""; ps[5] = at;
    DbLock();
    ok = RunLocked("INSERT INTO scene_world_assets(id,case_id,mime,data_b64,name,created_at) VALUES(?,?,?,?,?,?)", ps, 6, &ch);
    DbUnlock();
    if (ok && ch >= 1) {
        if (id_out && idcap) CopyS(id_out, (size_t)idcap, id);
        return 1;
    }
    return 0;
}

/* 解析 photos/video_frames 数组为 InImg（dataURL 前缀清洗、大小限制） */
static void AddImgsFromArray(cJSON* arr, int maxN, const char* kind, const char* name_prefix,
                             const char* case_id, InImg* imgs, int* nimg, int max_total,
                             int* total_b64, int* skipped_big, int* skipped_total, int* skipped_bad,
                             int save_assets) {
    int n, i, added = 0;
    if (!arr || !cJSON_IsArray(arr)) return;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* raw = NULL;
        const char* mime_in = "";
        const char* name_in = "";
        const char* asset_id = "";
        char* b64 = NULL;
        char mime[48];
        char nm[128];
        size_t rawlen;
        if (added >= maxN) { break; }
        if (it && cJSON_IsString(it)) raw = it->valuestring;
        else if (it && cJSON_IsObject(it)) {
            raw = JStrAny(it, "data", "base64", "b64");
            mime_in = JStrAny(it, "mime", "mime_type", NULL);
            name_in = JStrAny(it, "name", "filename", NULL);
            asset_id = JStrAny(it, "asset_id", "assetId", NULL);
        }
        if (!raw || !raw[0]) { if (!asset_id[0]) { (*skipped_bad)++; continue; } }
        mime[0] = 0; nm[0] = 0;
        if (asset_id[0]) {
            /* 复用已保存资产 */
            char* data = NULL;
            if (!LoadAssetRow(asset_id, mime, sizeof(mime), nm, sizeof(nm), &data) || !data || !data[0]) {
                free(data); (*skipped_bad)++; continue;
            }
            if (strlen(data) > (size_t)W_MAX_IMG_B64 + 64 || *total_b64 + (int)strlen(data) > max_total) {
                free(data); (*skipped_total)++; continue;
            }
            *total_b64 += (int)strlen(data);
            imgs[*nimg].b64 = data;
            CopyS(imgs[*nimg].mime, sizeof(imgs[*nimg].mime), mime[0] ? mime : "image/jpeg");
            CopyS(imgs[*nimg].name, sizeof(imgs[*nimg].name), nm[0] ? nm : name_prefix);
            imgs[*nimg].has_name = nm[0] ? 1 : 0;
            imgs[*nimg].ref_asset = 1;
            CopyS(imgs[*nimg].asset_id, sizeof(imgs[*nimg].asset_id), asset_id);
            CopyS(imgs[*nimg].kind, sizeof(imgs[*nimg].kind), kind);
            imgs[*nimg].label[0] = 0;
            (*nimg)++; added++;
            continue;
        }
        rawlen = strlen(raw);
        if (rawlen > (size_t)W_MAX_IMG_B64 + 512) { (*skipped_big)++; continue; }
        b64 = B64Clean(raw, mime, sizeof(mime), mime_in);
        if (!b64) { (*skipped_bad)++; continue; }
        if ((int)strlen(b64) > W_MAX_IMG_B64) { free(b64); (*skipped_big)++; continue; }
        if (*total_b64 + (int)strlen(b64) > max_total) { free(b64); (*skipped_total)++; continue; }
        *total_b64 += (int)strlen(b64);
        {
            char auto_name[128];
            if (name_in && name_in[0]) { ClipUtf8(nm, sizeof(nm), name_in, 80); CopyS(imgs[*nimg].name, sizeof(imgs[*nimg].name), nm); imgs[*nimg].has_name = 1; }
            else {
                _snprintf(auto_name, sizeof(auto_name), "%s%d", name_prefix, added + 1);
                auto_name[sizeof(auto_name) - 1] = 0;
                CopyS(imgs[*nimg].name, sizeof(imgs[*nimg].name), auto_name);
                imgs[*nimg].has_name = 0;
            }
        }
        CopyS(imgs[*nimg].mime, sizeof(imgs[*nimg].mime), mime[0] ? mime : "image/jpeg");
        CopyS(imgs[*nimg].kind, sizeof(imgs[*nimg].kind), kind);
        imgs[*nimg].asset_id[0] = 0;
        imgs[*nimg].ref_asset = 0;
        imgs[*nimg].label[0] = 0;
        if (save_assets && case_id && case_id[0]) {
            if (!SaveAssetRow(case_id, imgs[*nimg].mime, imgs[*nimg].name, b64, imgs[*nimg].asset_id, sizeof(imgs[*nimg].asset_id))) {
                free(b64); (*skipped_bad)++; continue;
            }
        }
        imgs[*nimg].b64 = b64;
        (*nimg)++; added++;
    }
}

/* ---------------- 照片重建房间（离线 SfM 产物）挂载 ---------------- */
/* 从数据目录 room_recon/final_room_model.json 读取照片重建的 6 个带贴图平面，
 * 把贴图写入 scene_world_assets（asset:roomtex_*），并把 photoRoom 字段挂到场景 JSON。
 * 该房间已按 3DGS 扫描坐标系对齐，前端用同一 raw->world 映射叠加渲染。 */
static unsigned char* RoomReadAllW(const wchar_t* path, int* outLen) {
    FILE* fp = _wfopen(path, L"rb");
    unsigned char* buf;
    long sz;
    size_t rd;
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    sz = ftell(fp);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(fp); return NULL; }
    fseek(fp, 0, SEEK_SET);
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    rd = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = 0;
    if (outLen) *outLen = (int)rd;
    return buf;
}
static char* RoomB64Nowrap(const unsigned char* d, int n) {
    static const char* tb = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((n + 2) / 3) * 4;
    char* out = (char*)malloc((size_t)olen + 1);
    int i = 0, o = 0;
    if (!out) return NULL;
    while (i < n) {
        int a = d[i++], b = 0, c = 0, hasb = 0, hasc = 0, t;
        if (i < n) { b = d[i++]; hasb = 1; }
        if (i < n) { c = d[i++]; hasc = 1; }
        t = (a << 16) | (b << 8) | c;
        out[o++] = tb[(t >> 18) & 63];
        out[o++] = tb[(t >> 12) & 63];
        out[o++] = hasb ? tb[(t >> 6) & 63] : '=';
        out[o++] = hasc ? tb[t & 63] : '=';
    }
    out[o] = 0;
    return out;
}
static int RoomReconPathW(const char* fname, wchar_t* out, int cap) {
    wchar_t wf[256];
    int i;
    if (!g_dataDir[0] || !fname || !fname[0]) return 0;
    for (i = 0; fname[i] && i < 250; i++) wf[i] = (wchar_t)(unsigned char)fname[i];
    wf[i] = 0;
    _snwprintf(out, (size_t)cap, L"%s\\room_recon\\%s", g_dataDir, wf);
    out[cap - 1] = 0;
    return 1;
}
static void AttachPhotoRoomToScene(cJSON* root, const char* caseid) {
    wchar_t fp[1024];
    int len = 0;
    unsigned char* raw;
    char* txt;
    cJSON* j;
    cJSON* planes;
    cJSON* pr;
    cJSON* parr;
    int n, i, added = 0;
    char at[32];
    if (!root || !caseid || !caseid[0]) return;
    if (!RoomReconPathW("final_room_model.json", fp, 1024)) return;
    raw = RoomReadAllW(fp, &len);
    if (!raw || len <= 0) { free(raw); return; }
    txt = (char*)malloc((size_t)len + 1);
    if (!txt) { free(raw); return; }
    memcpy(txt, raw, (size_t)len);
    txt[len] = 0;
    free(raw);
    j = cJSON_Parse(txt);
    free(txt);
    if (!j) return;
    planes = cJSON_GetObjectItemCaseSensitive(j, "planes");
    if (!planes || !cJSON_IsArray(planes)) { cJSON_Delete(j); return; }
    pr = cJSON_CreateObject();
    parr = cJSON_CreateArray();
    if (!pr || !parr) { if (pr) cJSON_Delete(pr); if (parr) cJSON_Delete(parr); cJSON_Delete(j); return; }
    NowStr(at, sizeof(at));
    n = cJSON_GetArraySize(planes);
    for (i = 0; i < n; i++) {
        cJSON* p = cJSON_GetArrayItem(planes, i);
        const char* pid;
        const char* tex;
        cJSON* qc;
        char aid[96], tsrc[160];
        wchar_t tpath[1024];
        cJSON* op;
        if (!p || !cJSON_IsObject(p)) continue;
        pid = JStrP(p, "id");
        tex = JStrP(p, "tex");
        qc = cJSON_GetObjectItemCaseSensitive(p, "quad_corners_3dgs");
        if (!qc) qc = cJSON_GetObjectItemCaseSensitive(p, "quad_corners");
        if (!pid[0] || !tex[0] || !qc || !cJSON_IsArray(qc)) continue;
        _snprintf(aid, sizeof(aid), "roomtex_%s", pid);
        aid[sizeof(aid) - 1] = 0;
        if (RoomReconPathW(tex, tpath, 1024)) {
            int tlen = 0;
            unsigned char* png = RoomReadAllW(tpath, &tlen);
            if (png && tlen > 0) {
                char* b64 = RoomB64Nowrap(png, tlen);
                free(png);
                if (b64) {
                    const char* ps[6];
                    int ch = 0;
                    ps[0] = aid; ps[1] = caseid; ps[2] = "image/png"; ps[3] = b64; ps[4] = tex; ps[5] = at;
                    DbLock();
                    RunLocked("INSERT OR REPLACE INTO scene_world_assets(id,case_id,mime,data_b64,name,created_at) VALUES(?,?,?,?,?,?)", ps, 6, &ch);
                    DbUnlock();
                    free(b64);
                }
            }
        }
        op = cJSON_CreateObject();
        if (!op) continue;
        cJSON_AddStringToObject(op, "id", pid);
        cJSON_AddStringToObject(op, "label", !strcmp(pid, "floor") ? "地面" : (!strcmp(pid, "ceiling") ? "天花板" : "墙面"));
        _snprintf(tsrc, sizeof(tsrc), "asset:%s", aid);
        tsrc[sizeof(tsrc) - 1] = 0;
        cJSON_AddStringToObject(op, "tex", tsrc);
        cJSON_AddItemToObject(op, "quad_corners_3dgs", cJSON_Duplicate(qc, 1));
        {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(p, "quad_corners_canonical");
            if (v) cJSON_AddItemToObject(op, "quad_corners_canonical", cJSON_Duplicate(v, 1));
            v = cJSON_GetObjectItemCaseSensitive(p, "size_m");
            if (v) cJSON_AddItemToObject(op, "size_m", cJSON_Duplicate(v, 1));
            v = cJSON_GetObjectItemCaseSensitive(p, "width_m");
            if (v) cJSON_AddItemToObject(op, "width_m", cJSON_Duplicate(v, 1));
            v = cJSON_GetObjectItemCaseSensitive(p, "height_m");
            if (v) cJSON_AddItemToObject(op, "height_m", cJSON_Duplicate(v, 1));
        }
        cJSON_AddItemToArray(parr, op);
        added++;
    }
    if (added > 0) {
        cJSON_AddStringToObject(pr, "schema", "room_recon.final_room_model.v1");
        cJSON_AddBoolToObject(pr, "enabled", 1);
        cJSON_AddItemToObject(pr, "planes", parr);
        {
            cJSON* room = cJSON_GetObjectItemCaseSensitive(j, "room");
            if (room && cJSON_IsObject(room)) {
                static const char* keys[] = { "dimensions_3dgs_m", "dimensions_m", "center_3dgs_m", "bbox_3dgs_min", "bbox_3dgs_max", "floor_area_m2" };
                int k;
                cJSON* oroom = cJSON_CreateObject();
                for (k = 0; k < (int)(sizeof(keys) / sizeof(keys[0])); k++) {
                    cJSON* v = cJSON_GetObjectItemCaseSensitive(room, keys[k]);
                    if (v) cJSON_AddItemToObject(oroom, keys[k], cJSON_Duplicate(v, 1));
                }
                cJSON_AddItemToObject(pr, "room", oroom);
            }
        }
        cJSON_DeleteItemFromObjectCaseSensitive(root, "photoRoom");
        cJSON_AddItemToObject(root, "photoRoom", pr);
    } else {
        cJSON_Delete(pr);
    }
    cJSON_Delete(j);
}

/* ---------------- scene.world.generate ---------------- */

static char* HandleGenerate(cJSON* args, const char* user) {
    static const char* ai_sys =
        "你是刑侦现场三维场景设计师。根据案件信息、用户描述与照片理解，只输出一个紧凑 JSON（不要 markdown、不要解释），字段："
        "title(场景标题,中文,<=20字), summary(场景概述,中文,<=80字), scene_type(warehouse|street|harbor|airport), "
        "time_of_day(night|dawn|day|dusk), weather(clear|rain|snow|fog), prompt(一句话场景描述,中文,<=40字), "
        "colors(3-6个#rrggbb主色), structures(最多8个关键物体名), actors(最多6个动态角色名), notes(<=2条)。"
        "必须基于已给事实，不得编造证据结论或案件结论；信息不足时 scene_type 填 street。";
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    const char* title_in = JStrAny(args, "title", NULL, NULL);
    const char* prompt_a = JStrAny(args, "prompt", NULL, NULL);
    const char* desc_in = JStrAny(args, "description", NULL, NULL);
    const char* model_in = JStrAny(args, "model_id", "modelId", NULL);
    const char* mode_in = JStrAny(args, "mode", "gen_mode", NULL);
    int use_ai = JBool(args, "use_ai", 1);
    char* caseid = NULL;
    CaseCtx cc;
    char prompt_buf[1500];
    char idbuf[80];
    char title_buf[320];
    char prompt_out[400];
    char summary_in[1000];
    char all_text[6000];
    char primary_text[3200];
    char model_id[160];
    char source_mode[16];
    char asset_note[256];
    char ev_detail[512];
    char at[32];
    char* scene_json = NULL;
    int ai_text_ok = 0, ai_used = 0, photos_analyzed = 0;
    int scene_type, tod, weather;
    int color_fusion = 0;
    int total_b64 = 0, skipped_big = 0, skipped_total = 0, skipped_bad = 0;
    InImg imgs[W_MAX_PHOTOS + W_MAX_VIDEO_FRAMES];
    int nimg = 0, i;
    NoteList notes;
    AiHint hint;
    SceneParams sp;
    cJSON* anchors = NULL;
    cJSON* media = NULL;
    cJSON* splats = NULL;
    cJSON* scene = NULL;
    cJSON* resp = NULL;
    int have_model = 0;
    int real_mode = 0;

    memset(&cc, 0, sizeof(cc));
    memset(imgs, 0, sizeof(imgs));
    memset(&notes, 0, sizeof(notes));
    memset(&hint, 0, sizeof(hint));
    memset(&sp, 0, sizeof(sp));
    asset_note[0] = 0;
    ev_detail[0] = 0;
    summary_in[0] = 0;
    model_id[0] = 0;
    source_mode[0] = 0;

    if (!case_in || !case_in[0]) return FailJson("缺少 case_id");
    if (!g_db) return FailJson("数据库未就绪");
    caseid = ResolveCaseId(case_in);
    if (!caseid || !caseid[0]) { free(caseid); return FailJson("案件不存在"); }
    CopyS(cc.case_id, sizeof(cc.case_id), caseid);
    LoadCaseCtx(&cc);

    /* 组合用户自然语言描述 */
    prompt_buf[0] = 0;
    if (prompt_a && prompt_a[0]) ClipUtf8(prompt_buf, sizeof(prompt_buf), prompt_a, 600);
    if (desc_in && desc_in[0]) {
        char dclip[600];
        ClipUtf8(dclip, sizeof(dclip), desc_in, 500);
        if (dclip[0] && strcmp(dclip, prompt_buf) != 0) {
            if (prompt_buf[0]) AppendStr(prompt_buf, sizeof(prompt_buf), " ");
            AppendStr(prompt_buf, sizeof(prompt_buf), dclip);
        }
    }

    /* 收集照片与视频帧（保存到 scene_world_assets） */
    {
        cJSON* parr = JItem(args, "photos") ? JItem(args, "photos") : JItem(args, "images");
        cJSON* varr = JItem(args, "video_frames") ? JItem(args, "video_frames") : JItem(args, "frames");
        int pn_in, vn_in;
        AddImgsFromArray(parr, W_MAX_PHOTOS, "photo", "现场照片",
                         caseid, imgs, &nimg, W_MAX_TOTAL_B64, &total_b64, &skipped_big, &skipped_total, &skipped_bad, 1);
        AddImgsFromArray(varr, W_MAX_VIDEO_FRAMES, "video", "视频帧",
                         caseid, imgs, &nimg, W_MAX_TOTAL_B64, &total_b64, &skipped_big, &skipped_total, &skipped_bad, 1);
        pn_in = (parr && cJSON_IsArray(parr)) ? cJSON_GetArraySize(parr) : 0;
        vn_in = (varr && cJSON_IsArray(varr)) ? cJSON_GetArraySize(varr) : 0;
        if (pn_in > W_MAX_PHOTOS) NoteAdd(&notes, "照片数量超过 12 张上限，已截断保留前 12 张");
        if (vn_in > W_MAX_VIDEO_FRAMES) NoteAdd(&notes, "视频帧数量超过 4 帧上限，已截断保留前 4 帧");
    }
    if (skipped_big > 0 || skipped_total > 0) {
        _snprintf(asset_note, sizeof(asset_note), "%d 张图片超过单张 6MB 或总量上限，已跳过", skipped_big + skipped_total);
        asset_note[sizeof(asset_note) - 1] = 0;
        NoteAdd(&notes, asset_note);
    }
    if (skipped_bad > 0) {
        _snprintf(asset_note, sizeof(asset_note), "%d 张图片数据无效或保存失败，已跳过", skipped_bad);
        asset_note[sizeof(asset_note) - 1] = 0;
        NoteAdd(&notes, asset_note);
    }

    /* ---------- AI 阶段（不持数据库锁） ---------- */
    if (use_ai && AiHasDeepSeek()) {
        char vision_join[1800];
        char vbuf[2048];
        char verr[256];
        int vn = 0;
        vision_join[0] = 0;
        for (i = 0; i < nimg && i < 6; i++) {
            vbuf[0] = 0; verr[0] = 0;
            if (VisionAnalyze(imgs[i].b64, imgs[i].mime, "scene", vbuf, sizeof(vbuf), verr, sizeof(verr))) {
                char sq[700];
                photos_analyzed++;
                SquashText(sq, sizeof(sq), vbuf, 420);
                if (sq[0]) {
                    if (strlen(vision_join) + strlen(sq) + 8 < sizeof(vision_join)) {
                        if (vn > 0) AppendStr(vision_join, sizeof(vision_join), "; ");
                        AppendStr(vision_join, sizeof(vision_join), sq);
                        vn++;
                    }
                    /* 照片证据板标签：优先用户文件名，否则取照片理解前 20 字 */
                    if (!imgs[i].has_name) ClipUtf8(imgs[i].label, sizeof(imgs[i].label), sq, 48);
                }
            }
        }
        CopyS(hint.vision_text, sizeof(hint.vision_text), vision_join);
        if (photos_analyzed > 0) {
            char vn_note[128];
            _snprintf(vn_note, sizeof(vn_note), "%d 张照片/视频帧已完成视觉理解", photos_analyzed);
            vn_note[sizeof(vn_note) - 1] = 0;
            NoteAdd(&notes, vn_note);
        }
        {
            char* user_prompt = (char*)malloc(4800);
            char* ai_out = (char*)malloc(8192);
            char ai_err[512];
            if (user_prompt && ai_out) {
                char tmp[1600];
                user_prompt[0] = 0;
                AppendStr(user_prompt, 4800, "案件标题：");
                AppendStr(user_prompt, 4800, cc.title[0] ? cc.title : "（未命名案件）");
                if (cc.summary[0]) {
                    AppendStr(user_prompt, 4800, "\n案件摘要：");
                    ClipUtf8(tmp, sizeof(tmp), cc.summary, 420);
                    AppendStr(user_prompt, 4800, tmp);
                }
                if (cc.ev_text[0]) {
                    AppendStr(user_prompt, 4800, "\n证据概览：");
                    ClipUtf8(tmp, sizeof(tmp), cc.ev_text, 520);
                    AppendStr(user_prompt, 4800, tmp);
                }
                if (cc.ann_text[0]) {
                    AppendStr(user_prompt, 4800, "\n已落位标注：");
                    ClipUtf8(tmp, sizeof(tmp), cc.ann_text, 420);
                    AppendStr(user_prompt, 4800, tmp);
                }
                if (prompt_buf[0]) {
                    AppendStr(user_prompt, 4800, "\n用户场景描述：");
                    AppendStr(user_prompt, 4800, prompt_buf);
                }
                if (vision_join[0]) {
                    AppendStr(user_prompt, 4800, "\n照片理解：");
                    ClipUtf8(tmp, sizeof(tmp), vision_join, 1500);
                    AppendStr(user_prompt, 4800, tmp);
                }
                if (!prompt_buf[0] && !vision_join[0]) AppendStr(user_prompt, 4800, "\n用户场景描述：（未填写，请依据案件信息推断现场类型）");
                ai_out[0] = 0; ai_err[0] = 0;
                if (AiJsonSimpleRole("extract", caseid, ai_sys, user_prompt, ai_out, 8192, ai_err, sizeof(ai_err))) {
                    AiHintParse(ai_out, &hint);
                    if (hint.ok) ai_text_ok = 1;
                }
            }
            free(user_prompt);
            free(ai_out);
        }
        ai_used = (photos_analyzed > 0 || ai_text_ok) ? 1 : 0;
        if (!ai_used) NoteAdd(&notes, "AI 辅助暂不可用（调用/解析失败），已使用本地程序化生成");
    } else if (!use_ai) {
        NoteAdd(&notes, "已按参数关闭 AI 辅助，使用本地程序化生成");
    } else {
        NoteAdd(&notes, "未配置 DeepSeek，已使用本地程序化生成");
    }

    /* ---------- 场景类型 / 时间 / 天气识别 ---------- */
    primary_text[0] = 0;
    AppendStr(primary_text, sizeof(primary_text), prompt_buf);
    if (hint.vision_text[0]) { AppendStr(primary_text, sizeof(primary_text), " "); AppendStr(primary_text, sizeof(primary_text), hint.vision_text); }
    if (hint.title[0]) { AppendStr(primary_text, sizeof(primary_text), " "); AppendStr(primary_text, sizeof(primary_text), hint.title); }
    if (hint.summary[0]) { AppendStr(primary_text, sizeof(primary_text), " "); AppendStr(primary_text, sizeof(primary_text), hint.summary); }
    if (hint.scene_type[0]) { AppendStr(primary_text, sizeof(primary_text), " "); AppendStr(primary_text, sizeof(primary_text), hint.scene_type); }
    if (hint.prompt[0]) { AppendStr(primary_text, sizeof(primary_text), " "); AppendStr(primary_text, sizeof(primary_text), hint.prompt); }
    all_text[0] = 0;
    AppendStr(all_text, sizeof(all_text), primary_text);
    AppendStr(all_text, sizeof(all_text), " ");
    AppendStr(all_text, sizeof(all_text), cc.title);
    AppendStr(all_text, sizeof(all_text), " ");
    AppendStr(all_text, sizeof(all_text), cc.summary);
    AppendStr(all_text, sizeof(all_text), " ");
    AppendStr(all_text, sizeof(all_text), cc.ev_text);
    AppendStr(all_text, sizeof(all_text), " ");
    AppendStr(all_text, sizeof(all_text), cc.ann_text);
    if (hint.time_of_day[0]) { AppendStr(all_text, sizeof(all_text), " "); AppendStr(all_text, sizeof(all_text), hint.time_of_day); }
    if (hint.weather[0]) { AppendStr(all_text, sizeof(all_text), " "); AppendStr(all_text, sizeof(all_text), hint.weather); }

    {
        static const char* k_st_primary[] = { "街区", "街道", "马路", "城市", "street", "city", "road" };
        static const char* k_st_harbor[] = { "港口", "码头", "港区", "海港", "货轮", "吊机", "harbor", "dock", "wharf" };
        static const char* k_st_airport[] = { "机场", "跑道", "航站楼", "飞机", "停机坪", "airport", "runway" };
        static const char* k_st_house[] = { "仓库", "室内", "房间", "卧室", "客厅", "厂房", "车间", "库房", "办公室", "warehouse", "indoor", "room" };
        scene_type = DetectSceneType(primary_text, hint.scene_type);
        if (scene_type == W_TYPE_STREET && !HasAny(primary_text, k_st_primary, W_ARR_SZ(k_st_primary))) {
            /* 主描述未明确时参考案件标题/摘要/证据 */
            char sec[2600];
            sec[0] = 0;
            AppendStr(sec, sizeof(sec), cc.title);
            AppendStr(sec, sizeof(sec), " ");
            AppendStr(sec, sizeof(sec), cc.summary);
            AppendStr(sec, sizeof(sec), " ");
            AppendStr(sec, sizeof(sec), cc.ev_text);
            AppendStr(sec, sizeof(sec), " ");
            AppendStr(sec, sizeof(sec), cc.ann_text);
            if (HasAny(sec, k_st_harbor, W_ARR_SZ(k_st_harbor))) scene_type = W_TYPE_HARBOR;
            else if (HasAny(sec, k_st_airport, W_ARR_SZ(k_st_airport))) scene_type = W_TYPE_AIRPORT;
            else if (HasAny(sec, k_st_house, W_ARR_SZ(k_st_house))) scene_type = W_TYPE_WAREHOUSE;
        }
    }
    tod = DetectTimeOfDay(prompt_buf, all_text, scene_type);
    weather = DetectWeather(prompt_buf, all_text);

    /* 标题/摘要/提示词 */
    if (title_in && title_in[0]) ClipUtf8(title_buf, sizeof(title_buf), title_in, 180);
    else if (hint.title[0]) ClipUtf8(title_buf, sizeof(title_buf), hint.title, 180);
    else {
        if (cc.title[0]) _snprintf(title_buf, sizeof(title_buf), "%s · 实景世界", cc.title);
        else _snprintf(title_buf, sizeof(title_buf), "案件现场实景世界");
        title_buf[sizeof(title_buf) - 1] = 0;
    }
    prompt_out[0] = 0;
    if (prompt_a && prompt_a[0]) ClipUtf8(prompt_out, sizeof(prompt_out), prompt_a, 300);
    else if (desc_in && desc_in[0]) ClipUtf8(prompt_out, sizeof(prompt_out), desc_in, 300);
    else if (hint.prompt[0]) ClipUtf8(prompt_out, sizeof(prompt_out), hint.prompt, 300);
    if (hint.summary[0]) ClipUtf8(summary_in, sizeof(summary_in), hint.summary, 800);
    if (hint.colors && cJSON_GetArraySize(hint.colors) > 0) color_fusion = 1;
    if (hint.ok) {
        for (i = 0; i < hint.notes.n; i++) NoteAdd(&notes, hint.notes.items[i]);
    }

    /* 模型 / splats */
    have_model = LoadSceneModel(&cc, model_in);
    {
        /* 真实房间融合判定：有 3DGS 模型时，室内/房间/实拍语境默认走真实融合，不再叠加程序化假场景 */
        static const char* k_room_words[] = { "房间", "卧室", "客厅", "室内", "真实", "实拍", "还原", "3dgs", "扫描", "room", "bedroom", "indoor" };
        int force_real = 0, force_proc = 0;
        if (mode_in && mode_in[0]) {
            if (!_stricmp(mode_in, "real") || !_stricmp(mode_in, "room") || !_stricmp(mode_in, "realroom") || !strcmp(mode_in, "真实"))
                force_real = 1;
            else if (!_stricmp(mode_in, "procedural") || !_stricmp(mode_in, "scene") || !_stricmp(mode_in, "world"))
                force_proc = 1;
        }
        if (have_model && cc.model_id[0]) {
            if (force_real) real_mode = 1;
            else if (!force_proc && (scene_type == W_TYPE_WAREHOUSE ||
                     HasAny(prompt_buf, k_room_words, W_ARR_SZ(k_room_words)) ||
                     HasAny(hint.vision_text, k_room_words, W_ARR_SZ(k_room_words)))) real_mode = 1;
        }
    }
    if (have_model && cc.model_id[0]) {
        cJSON* sp0;
        cJSON* clean;
        CopyS(model_id, sizeof(model_id), cc.model_id);
        splats = cJSON_CreateArray();
        sp0 = cJSON_CreateObject();
        cJSON_AddStringToObject(sp0, "id", "splat_main");
        cJSON_AddStringToObject(sp0, "model_id", model_id);
        cJSON_AddNumberToObject(sp0, "opacity", real_mode ? 0.94 : 0.82);
        clean = cJSON_CreateObject();
        cJSON_AddBoolToObject(clean, "enabled", 1);
        cJSON_AddNumberToObject(clean, "min_opacity", real_mode ? 0.0 : 0.12);
        cJSON_AddNumberToObject(clean, "max_splat_size", real_mode ? 0.12 : 0.05);
        cJSON_AddNumberToObject(clean, "outlier_k", real_mode ? 2.2 : 2.5);
        cJSON_AddNumberToObject(clean, "max_points", real_mode ? 450000 : 350000);
        cJSON_AddItemToObject(sp0, "clean", clean);
        cJSON_AddItemToArray(splats, sp0);
        NoteAdd(&notes, "已融合本案最新 3DGS 现场模型（splat_main）");
    } else {
        splats = cJSON_CreateArray();
        NoteAdd(&notes, "本案暂无 3DGS 现场模型，splats 为空，场景由程序化结构构成");
    }
    if (real_mode) {
        CopyS(source_mode, sizeof(source_mode), "realroom");
        if (!(title_in && title_in[0]) && !hint.title[0] && cc.title[0]) {
            _snprintf(title_buf, sizeof(title_buf), "%s · 真实房间", cc.title);
            title_buf[sizeof(title_buf) - 1] = 0;
        }
        _snprintf(summary_in, sizeof(summary_in),
                  "真实房间融合：以本案 3DGS 现场扫描经去絮状清理后的高斯点云作为真实几何与表面外观，融合 %d 项实拍照片/视频资料%s；不添加程序化建筑、货物或动态角色。",
                  nimg, ai_used ? "，并结合 AI 视觉理解与案件标注" : "，并结合案件标注");
        summary_in[sizeof(summary_in) - 1] = 0;
    } else if (model_id[0]) CopyS(source_mode, sizeof(source_mode), "hybrid");
    else CopyS(source_mode, sizeof(source_mode), ai_used ? "ai" : "procedural");

    /* 锚点（已落位标注）与事件 */
    anchors = LoadWorldAnchors(caseid);
    if (!anchors) anchors = cJSON_CreateArray();
    if (cJSON_GetArraySize(anchors) > 0) {
        char an_note[128];
        _snprintf(an_note, sizeof(an_note), "已映射 %d 条案件现场标注为空间锚点", cJSON_GetArraySize(anchors));
        an_note[sizeof(an_note) - 1] = 0;
        NoteAdd(&notes, an_note);
    }

    /* 媒体证据板（上传照片/视频帧 → asset:<id>） */
    media = cJSON_CreateArray();
    {
        int mi = 0;
        for (i = 0; i < nimg; i++) {
            cJSON* m;
            char mid[16], src[128], lbl[128];
            if (!imgs[i].asset_id[0]) continue;
            mi++;
            _snprintf(mid, sizeof(mid), "m%d", mi);
            mid[sizeof(mid) - 1] = 0;
            _snprintf(src, sizeof(src), "asset:%s", imgs[i].asset_id);
            src[sizeof(src) - 1] = 0;
            if (imgs[i].label[0] && !imgs[i].has_name) CopyS(lbl, sizeof(lbl), imgs[i].label);
            else CopyS(lbl, sizeof(lbl), imgs[i].name);
            m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "id", mid);
            cJSON_AddStringToObject(m, "type", imgs[i].kind);
            cJSON_AddStringToObject(m, "src", src);
            cJSON_AddStringToObject(m, "label", lbl);
            cJSON_AddItemToObject(m, "pos", Arr3(0.5, 0.25, 0.2));
            cJSON_AddItemToObject(m, "size", Arr2(0.12, 0.09));
            cJSON_AddItemToObject(m, "rot", Arr3(0, 0, 0));
            cJSON_AddItemToObject(m, "facing", Arr3(0, 0, 1));
            cJSON_AddBoolToObject(m, "loop", 1);
            cJSON_AddBoolToObject(m, "muted", 1);
            cJSON_AddStringToObject(m, "note", imgs[i].has_name ? "" : imgs[i].label);
            cJSON_AddItemToArray(media, m);
        }
    }
    if (cJSON_GetArraySize(media) == 0) NoteAdd(&notes, real_mode ? "本次未上传实拍照片/视频，场景仅展示 3DGS 现场模型与案件锚点" : "未上传照片/视频帧，媒体证据板为空，可通过照片上传融合实拍画面");

    if (real_mode) {
        NoteAdd(&notes, "真实房间融合模式：3DGS 现场模型作为真实几何与外观骨架（已去絮状清理），实拍照片/视频作为资料墙，不生成程序化建筑/货物/动态角色");
        NoteAdd(&notes, "本场景为模拟/演示数据，不代表经鉴定的案件结论");
    } else {
        NoteAdd(&notes, "本场景为模拟/演示数据，由本地 Blender-lite 生成器构建，AI 辅助生成，不代表经鉴定的案件结论");
    }
    if (color_fusion) NoteAdd(&notes, "已融合 AI 提取的配色建议");

    /* ---------- 本地确定性场景构建 ---------- */
    NewId("world", idbuf, sizeof(idbuf));
    CopyS(sp.id, sizeof(sp.id), idbuf);
    CopyS(sp.case_id, sizeof(sp.case_id), caseid);
    CopyS(sp.title, sizeof(sp.title), title_buf);
    CopyS(sp.summary, sizeof(sp.summary), summary_in);
    CopyS(sp.prompt, sizeof(sp.prompt), prompt_out);
    CopyS(sp.model_id, sizeof(sp.model_id), model_id);
    sp.scene_type = scene_type;
    sp.tod = tod;
    sp.weather = weather;
    sp.ai_used = ai_used;
    sp.source_mode = source_mode;
    sp.anchors = anchors;
    sp.media = media;
    sp.splats = splats;
    sp.hint_colors = hint.colors;
    sp.hint_structs = hint.structures;
    sp.hint_actors = hint.actors;
    sp.notes = notes;
    scene = BuildLocalScene(&sp);
    if (scene && real_mode) AttachPhotoRoomToScene(scene, caseid);
    if (!scene) {
        /* BuildLocalScene 失败时尚未接管 anchors/media/splats，这里显式释放避免泄漏 */
        if (anchors) cJSON_Delete(anchors);
        if (media) cJSON_Delete(media);
        if (splats) cJSON_Delete(splats);
        AiHintFree(&hint);
        for (i = 0; i < nimg; i++) free(imgs[i].b64);
        free(caseid);
        return FailJson("场景构建失败（内存不足）");
    }
    scene_json = cJSON_PrintUnformatted(scene);
    if (!scene_json) {
        cJSON_Delete(scene);
        AiHintFree(&hint);
        for (i = 0; i < nimg; i++) free(imgs[i].b64);
        free(caseid);
        return FailJson("场景序列化失败");
    }

    /* ---------- 持久化（短锁） ---------- */
    NowStr(at, sizeof(at));
    {
        int ch = 0, ok;
        const char* ps[7];
        ps[0] = idbuf; ps[1] = caseid; ps[2] = title_buf; ps[3] = scene_json; ps[4] = source_mode; ps[5] = at; ps[6] = at;
        DbLock();
        ok = RunLocked("INSERT INTO scene_worlds(id,case_id,title,scene_json,source,created_at,updated_at) VALUES(?,?,?,?,?,?,?)", ps, 7, &ch);
        if (ok && ch >= 1) {
            _snprintf(ev_detail, sizeof(ev_detail), "生成实景世界「%s」：%s模式，类型=%d，AI=%d，照片理解=%d",
                      title_buf, source_mode, scene_type, ai_used, photos_analyzed);
            ev_detail[sizeof(ev_detail) - 1] = 0;
            WriteCaseEventLocked(caseid, (user && user[0]) ? user : "闻简", "实景世界", ev_detail);
        }
        DbUnlock();
        if (!ok || ch < 1) {
            cJSON_Delete(scene);
            free(scene_json);
            AiHintFree(&hint);
            for (i = 0; i < nimg; i++) free(imgs[i].b64);
            free(caseid);
            return FailJson("保存实景世界失败：数据库写入异常");
        }
    }
    {
        char detail[512];
        _snprintf(detail, sizeof(detail), "%s | %s | AI=%d | 照片=%d", title_buf, source_mode, ai_used, photos_analyzed);
        detail[sizeof(detail) - 1] = 0;
        Audit((user && user[0]) ? user : "admin", "SCENE_WORLD_GENERATE", "case", caseid, detail);
    }

    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(scene); free(scene_json); AiHintFree(&hint);
        for (i = 0; i < nimg; i++) free(imgs[i].b64);
        free(caseid);
        return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "id", idbuf);
    cJSON_AddStringToObject(resp, "title", title_buf);
    cJSON_AddItemToObject(resp, "scene", scene);
    cJSON_AddStringToObject(resp, "summary", JStrP(scene, "summary"));
    cJSON_AddNumberToObject(resp, "ai_used", ai_used);
    cJSON_AddNumberToObject(resp, "photos_analyzed", photos_analyzed);
    cJSON_AddStringToObject(resp, "mode", source_mode);
    {
        char msg[256];
        _snprintf(msg, sizeof(msg), "已生成实景世界「%s」：%s，%s%s",
                  title_buf,
                  strcmp(source_mode, "realroom") == 0 ? "真实房间融合模式（3DGS 为几何骨架，不生成程序化假场景）" :
                  (strcmp(source_mode, "hybrid") == 0 ? "3DGS 混合模式" : (strcmp(source_mode, "ai") == 0 ? "AI 辅助模式" : "本地程序化模式")),
                  ai_used ? "AI 已参与" : "AI 未参与（本地生成）",
                  cJSON_GetArraySize(media) > 0 ? "，已融合上传照片/视频帧" : "");
        msg[sizeof(msg) - 1] = 0;
        cJSON_AddStringToObject(resp, "message", msg);
    }
    /* 释放 */
    free(scene_json);
    AiHintFree(&hint);
    for (i = 0; i < nimg; i++) free(imgs[i].b64);
    free(caseid);
    return PrintRoot(resp);
}

/* ---------------- 列表 / 读取 / 保存 / 删除 ---------------- */

static int ArrCount(cJSON* o, const char* k) {
    cJSON* a = JItem(o, k);
    if (!a || !cJSON_IsArray(a)) return 0;
    return cJSON_GetArraySize(a);
}

static char* HandleList(cJSON* args) {
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    char* cid = NULL;
    cJSON* resp = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!resp || !items) {
        if (resp) cJSON_Delete(resp);
        if (items) cJSON_Delete(items);
        return FailJson("内存不足");
    }
    if (case_in && case_in[0]) {
        cid = ResolveCaseId(case_in);
        if (!cid) cid = _strdup(case_in);
    }
    DbLock();
    if (g_db) {
        const char* sql;
        int rc;
        if (cid) {
            sql = "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(source,''),COALESCE(created_at,''),"
                  "COALESCE(updated_at,''),COALESCE(scene_json,'') FROM scene_worlds WHERE case_id=? "
                  "ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 20";
            rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
            if (rc == SQLITE_OK) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        } else {
            sql = "SELECT id,COALESCE(case_id,''),COALESCE(title,''),COALESCE(source,''),COALESCE(created_at,''),"
                  "COALESCE(updated_at,''),COALESCE(scene_json,'') FROM scene_worlds "
                  "ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 20";
            rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        }
        if (rc == SQLITE_OK && st) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON* sc;
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", Txt(st, 0));
                cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
                cJSON_AddStringToObject(o, "title", Txt(st, 2));
                cJSON_AddStringToObject(o, "source", Txt(st, 3));
                cJSON_AddStringToObject(o, "created_at", Txt(st, 4));
                cJSON_AddStringToObject(o, "updated_at", Txt(st, 5));
                sc = cJSON_Parse(Txt(st, 6));
                if (sc && cJSON_IsObject(sc)) {
                    cJSON_AddNumberToObject(o, "structures", ArrCount(sc, "structures"));
                    cJSON_AddNumberToObject(o, "actors", ArrCount(sc, "actors"));
                    cJSON_AddNumberToObject(o, "media", ArrCount(sc, "media"));
                    cJSON_AddNumberToObject(o, "anchors", ArrCount(sc, "anchors"));
                    cJSON_AddStringToObject(o, "summary", JStrP(sc, "summary"));
                    cJSON_Delete(sc);
                } else {
                    if (sc) cJSON_Delete(sc);
                    cJSON_AddNumberToObject(o, "structures", 0);
                    cJSON_AddNumberToObject(o, "actors", 0);
                    cJSON_AddNumberToObject(o, "media", 0);
                    cJSON_AddNumberToObject(o, "anchors", 0);
                    cJSON_AddStringToObject(o, "summary", "");
                }
                cJSON_AddItemToArray(items, o);
            }
            S.finalize(st); st = NULL;
        }
    }
    DbUnlock();
    free(cid);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "items", items);
    return PrintRoot(resp);
}

static char* HandleGet(cJSON* args) {
    const char* id = JStrAny(args, "id", "world_id", NULL);
    cJSON* resp;
    sqlite3_stmt* st = NULL;
    int found = 0;
    char title[320] = "", case_id[160] = "", source[32] = "", created[40] = "", updated[40] = "";
    char* scene_json = NULL;
    cJSON* scene = NULL;
    if (!id || !id[0]) return FailJson("缺少 id");
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(title,''),COALESCE(case_id,''),COALESCE(source,''),COALESCE(created_at,''),"
            "COALESCE(updated_at,''),COALESCE(scene_json,'') FROM scene_worlds WHERE id=? LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            CopyS(title, sizeof(title), Txt(st, 0));
            CopyS(case_id, sizeof(case_id), Txt(st, 1));
            CopyS(source, sizeof(source), Txt(st, 2));
            CopyS(created, sizeof(created), Txt(st, 3));
            CopyS(updated, sizeof(updated), Txt(st, 4));
            scene_json = _strdup(Txt(st, 5));
        }
        S.finalize(st); st = NULL;
    }
    DbUnlock();
    if (!found) { free(scene_json); return FailJson("实景世界不存在"); }
    scene = scene_json && scene_json[0] ? cJSON_Parse(scene_json) : NULL;
    free(scene_json);
    if (!scene || !cJSON_IsObject(scene)) {
        if (scene) cJSON_Delete(scene);
        return FailJson("场景数据损坏，无法解析");
    }
    if (scene && !cJSON_GetObjectItemCaseSensitive(scene, "photoRoom") && case_id[0]) {
        /* 照片3DGS 真实训练世界（photo3d.engine=photo3dgs 或 splats 指向 model_photo3dgs_*）不应自动附加旧房间 legacy photoRoom */
        int p3Trained = 0;
        cJSON* p3o = cJSON_GetObjectItemCaseSensitive(scene, "photo3d");
        if (p3o && cJSON_IsObject(p3o)) {
            cJSON* eng = cJSON_GetObjectItemCaseSensitive(p3o, "engine");
            if (eng && cJSON_IsString(eng) && eng->valuestring && strstr(eng->valuestring, "photo3dgs")) p3Trained = 1;
        }
        if (!p3Trained) {
            cJSON* spl = cJSON_GetObjectItemCaseSensitive(scene, "splats");
            if (spl && cJSON_IsArray(spl)) {
                int si, sn = cJSON_GetArraySize(spl);
                for (si = 0; si < sn; si++) {
                    cJSON* se = cJSON_GetArrayItem(spl, si);
                    cJSON* mid = se ? cJSON_GetObjectItemCaseSensitive(se, "model_id") : NULL;
                    if (mid && cJSON_IsString(mid) && mid->valuestring && strstr(mid->valuestring, "photo3dgs")) { p3Trained = 1; break; }
                }
            }
        }
        if (!p3Trained) AttachPhotoRoomToScene(scene, case_id);
    }
    resp = cJSON_CreateObject();
    if (!resp) { cJSON_Delete(scene); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "id", id);
    cJSON_AddStringToObject(resp, "title", title);
    cJSON_AddStringToObject(resp, "case_id", case_id);
    cJSON_AddStringToObject(resp, "source", source);
    cJSON_AddItemToObject(resp, "scene", scene);
    cJSON_AddStringToObject(resp, "created_at", created);
    cJSON_AddStringToObject(resp, "updated_at", updated);
    return PrintRoot(resp);
}

static char* HandleSave(cJSON* args, const char* user) {
    const char* id_in = JStrAny(args, "id", "world_id", NULL);
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    const char* title_in = JStrAny(args, "title", NULL, NULL);
    cJSON* scene_arg = JItem(args, "scene");
    cJSON* scene = NULL;
    char final_id[80] = "";
    char caseid[160] = "";
    char title[320] = "";
    char source[32] = "procedural";
    char at[32];
    char* scene_json = NULL;
    int exists = 0;
    sqlite3_stmt* st = NULL;
    int ok = 0, ch = 0;
    char* case_resolved = NULL;
    char detail[512];

    if (!scene_arg) return FailJson("缺少 scene");
    if (cJSON_IsString(scene_arg) && scene_arg->valuestring && scene_arg->valuestring[0]) scene = cJSON_Parse(scene_arg->valuestring);
    else if (cJSON_IsObject(scene_arg)) scene = cJSON_Duplicate(scene_arg, 1);
    if (!scene || !cJSON_IsObject(scene)) {
        if (scene) cJSON_Delete(scene);
        return FailJson("scene 格式无效（需为对象或 JSON 字符串）");
    }
    /* 查询已存在记录 */
    if (id_in && id_in[0]) {
        DbLock();
        if (g_db && S.prepare_v2(g_db,
                "SELECT COALESCE(case_id,''),COALESCE(title,''),COALESCE(source,'') FROM scene_worlds WHERE id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id_in, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                exists = 1;
                CopyS(caseid, sizeof(caseid), Txt(st, 0));
                CopyS(title, sizeof(title), Txt(st, 1));
                CopyS(source, sizeof(source), Txt(st, 2));
            }
            S.finalize(st); st = NULL;
        }
        DbUnlock();
    }
    if (case_in && case_in[0]) {
        case_resolved = ResolveCaseId(case_in);
        if (!case_resolved || !case_resolved[0]) {
            free(case_resolved);
            cJSON_Delete(scene);
            return FailJson("案件不存在");
        }
        CopyS(caseid, sizeof(caseid), case_resolved);
        free(case_resolved); case_resolved = NULL;
    }
    if (!caseid[0]) { cJSON_Delete(scene); return FailJson("缺少 case_id"); }
    if (title_in && title_in[0]) CopyS(title, sizeof(title), title_in);
    else if (!title[0]) {
        if (JStrP(scene, "title")[0]) ClipUtf8(title, sizeof(title), JStrP(scene, "title"), 180);
        else CopyS(title, sizeof(title), "未命名实景世界");
    }
    {
        cJSON* src = JItem(scene, "source");
        const char* mode = src ? JStrP(src, "mode") : "";
        if (!exists && mode[0] && strcmp(mode, "procedural") == 0) CopyS(source, sizeof(source), "procedural");
        else if (!exists && mode[0]) CopyS(source, sizeof(source), mode);
        if (source[0] == 0) CopyS(source, sizeof(source), "procedural");
    }
    if (exists) CopyS(final_id, sizeof(final_id), id_in);
    else NewId("world", final_id, sizeof(final_id));
    /* 同步场景根字段 */
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "id");
    cJSON_AddStringToObject(scene, "id", final_id);
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "case_id");
    cJSON_AddStringToObject(scene, "case_id", caseid);
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "title");
    cJSON_AddStringToObject(scene, "title", title);
    scene_json = cJSON_PrintUnformatted(scene);
    if (!scene_json) { cJSON_Delete(scene); return FailJson("场景序列化失败"); }
    NowStr(at, sizeof(at));
    DbLock();
    if (exists) {
        const char* ps[5];
        ps[0] = title; ps[1] = scene_json; ps[2] = source; ps[3] = at; ps[4] = final_id;
        ok = RunLocked("UPDATE scene_worlds SET title=?,scene_json=?,source=?,updated_at=? WHERE id=?", ps, 5, &ch);
    } else {
        const char* ps[7];
        ps[0] = final_id; ps[1] = caseid; ps[2] = title; ps[3] = scene_json; ps[4] = source; ps[5] = at; ps[6] = at;
        ok = RunLocked("INSERT INTO scene_worlds(id,case_id,title,scene_json,source,created_at,updated_at) VALUES(?,?,?,?,?,?,?)", ps, 7, &ch);
    }
    DbUnlock();
    free(scene_json);
    cJSON_Delete(scene);
    if (!ok || ch < 1) return FailJson("保存实景世界失败：数据库写入异常");
    _snprintf(detail, sizeof(detail), "%s | %s | %s", title, source, exists ? "更新" : "新建");
    detail[sizeof(detail) - 1] = 0;
    Audit((user && user[0]) ? user : "admin", "SCENE_WORLD_SAVE", "case", caseid, detail);
    {
        cJSON* resp = cJSON_CreateObject();
        if (!resp) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", final_id);
        cJSON_AddStringToObject(resp, "message", exists ? "实景世界已更新" : "实景世界已保存");
        return PrintRoot(resp);
    }
}

static char* HandleDelete(cJSON* args, const char* user) {
    const char* id = JStrAny(args, "id", "world_id", NULL);
    char caseid[160] = "", title[320] = "";
    char detail[512];
    int ch = 0, ok;
    const char* ps[1];
    if (!id || !id[0]) return FailJson("缺少 id");
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        if (g_db && S.prepare_v2(g_db,
                "SELECT COALESCE(case_id,''),COALESCE(title,'') FROM scene_worlds WHERE id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                CopyS(caseid, sizeof(caseid), Txt(st, 0));
                CopyS(title, sizeof(title), Txt(st, 1));
            }
            S.finalize(st);
        }
    }
    ps[0] = id;
    ok = RunLocked("DELETE FROM scene_worlds WHERE id=?", ps, 1, &ch);
    DbUnlock();
    if (!ok || ch < 1) return FailJson("实景世界不存在或删除失败");
    _snprintf(detail, sizeof(detail), "删除实景世界「%s」(%s)", title, id);
    detail[sizeof(detail) - 1] = 0;
    Audit((user && user[0]) ? user : "admin", "SCENE_WORLD_DELETE", "case", caseid[0] ? caseid : id, detail);
    {
        cJSON* resp = cJSON_CreateObject();
        if (!resp) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddStringToObject(resp, "id", id);
        cJSON_AddStringToObject(resp, "message", "实景世界已删除");
        return PrintRoot(resp);
    }
}

/* ---------------- 资产读取 ---------------- */

static char* HandleAssetGet(cJSON* args) {
    const char* id = JStrAny(args, "id", "asset_id", NULL);
    sqlite3_stmt* st = NULL;
    int found = 0;
    char mime[64] = "", name[160] = "";
    char* data = NULL;
    cJSON* resp;
    if (!id || !id[0]) return FailJson("缺少 id");
    DbLock();
    if (g_db && S.prepare_v2(g_db,
            "SELECT COALESCE(mime,''),COALESCE(name,''),COALESCE(data_b64,'') FROM scene_world_assets WHERE id=? LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            CopyS(mime, sizeof(mime), Txt(st, 0));
            CopyS(name, sizeof(name), Txt(st, 1));
            data = _strdup(Txt(st, 2));
        }
        S.finalize(st);
    }
    DbUnlock();
    if (!found || !data) { free(data); return FailJson("资产不存在"); }
    resp = cJSON_CreateObject();
    if (!resp) { free(data); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "id", id);
    cJSON_AddStringToObject(resp, "mime", mime[0] ? mime : "image/jpeg");
    cJSON_AddStringToObject(resp, "name", name);
    cJSON_AddStringToObject(resp, "data", data);
    free(data);
    return PrintRoot(resp);
}

static char* HandleAssetList(cJSON* args) {
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    char* cid = NULL;
    cJSON* resp = cJSON_CreateObject();
    cJSON* items = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!resp || !items) {
        if (resp) cJSON_Delete(resp);
        if (items) cJSON_Delete(items);
        return FailJson("内存不足");
    }
    if (case_in && case_in[0]) {
        cid = ResolveCaseId(case_in);
        if (!cid) cid = _strdup(case_in);
    }
    DbLock();
    if (g_db) {
        const char* sql;
        int rc;
        if (cid) {
            sql = "SELECT id,COALESCE(mime,''),COALESCE(name,''),COALESCE(created_at,'') FROM scene_world_assets WHERE case_id=? ORDER BY created_at DESC LIMIT 100";
            rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
            if (rc == SQLITE_OK) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        } else {
            sql = "SELECT id,COALESCE(mime,''),COALESCE(name,''),COALESCE(created_at,'') FROM scene_world_assets ORDER BY created_at DESC LIMIT 100";
            rc = S.prepare_v2(g_db, sql, -1, &st, NULL);
        }
        if (rc == SQLITE_OK && st) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", Txt(st, 0));
                cJSON_AddStringToObject(o, "mime", Txt(st, 1));
                cJSON_AddStringToObject(o, "name", Txt(st, 2));
                cJSON_AddStringToObject(o, "created_at", Txt(st, 3));
                cJSON_AddItemToArray(items, o);
            }
            S.finalize(st); st = NULL;
        }
    }
    DbUnlock();
    free(cid);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "items", items);
    return PrintRoot(resp);
}

/* ---------------- Blender 脚本导出 ---------------- */

typedef struct SBuf { char* p; size_t n, cap; } SBuf;
static void SbInit(SBuf* b) { b->p = NULL; b->n = 0; b->cap = 0; }
static void SbFree(SBuf* b) { free(b->p); b->p = NULL; b->n = 0; b->cap = 0; }
static int SbReserve(SBuf* b, size_t extra) {
    size_t need = b->n + extra + 1, nc;
    char* np;
    if (need <= b->cap) return 1;
    nc = b->cap ? b->cap * 2 : 4096;
    while (nc < need) nc *= 2;
    np = (char*)realloc(b->p, nc);
    if (!np) return 0;
    b->p = np; b->cap = nc;
    return 1;
}
static void SbAdd(SBuf* b, const char* s) {
    size_t l;
    if (!s) return;
    l = strlen(s);
    if (!SbReserve(b, l)) return;
    memcpy(b->p + b->n, s, l);
    b->n += l;
    b->p[b->n] = 0;
}
static void SbAddF(SBuf* b, const char* fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    tmp[sizeof(tmp) - 1] = 0;
    SbAdd(b, tmp);
}
static void SbPyStr(SBuf* b, const char* s) {
    const char* p;
    SbAdd(b, "\"");
    if (s) {
        for (p = s; *p; p++) {
            unsigned char ch = (unsigned char)*p;
            if (ch == '\\') SbAdd(b, "\\\\");
            else if (ch == '"') SbAdd(b, "\\\"");
            else if (ch == '\n') SbAdd(b, "\\n");
            else if (ch == '\r') SbAdd(b, "\\r");
            else if (ch == '\t') SbAdd(b, "\\t");
            else if (ch < 0x20) SbAddF(b, "\\x%02x", (unsigned)ch);
            else { char one[2]; one[0] = (char)ch; one[1] = 0; SbAdd(b, one); }
        }
    }
    SbAdd(b, "\"");
}
static double NumAt(cJSON* arr, int idx, double def) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return def;
    it = cJSON_GetArrayItem(arr, idx);
    if (it && cJSON_IsNumber(it)) { double v = cJSON_GetNumberValue(it); return FiniteD(v) ? v : def; }
    return def;
}
static void CommentSafe(char* dst, size_t cap, const char* src) {
    size_t i, j = 0;
    char tmp[200];
    if (!dst || !cap) return;
    dst[0] = 0;
    if (!src) return;
    ClipUtf8(tmp, sizeof(tmp), src, 90);
    for (i = 0; tmp[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '\r' || c == '\n' || c == '\t') dst[j++] = ' ';
        else if (c < 0x20) continue;
        else dst[j++] = (char)c;
    }
    dst[j] = 0;
}

static char* BuildBlenderScript(cJSON* scene) {
    SBuf b;
    cJSON* arr;
    cJSON* env;
    int i, n;
    char csafe[160];
    char objname[96];
    SbInit(&b);
    SbAdd(&b,
        "# -*- coding: utf-8 -*-\n"
        "# 犀照 · 实景世界 Blender 离线脚本（自动生成）\n"
        "# 说明：这是一段可独立运行的 Blender Python (bpy) 导出脚本，仅用于离线再加工/渲染；\n"
        "#       本应用（犀照）运行时并不依赖 Blender。运行环境需要 Blender 3.x / 4.x：\n"
        "#         blender --background --python world_export.py\n"
        "#       坐标系：归一化世界 0~1 映射为 SCALE 米，(x,z) 水平，y 为高度。\n");
    CommentSafe(csafe, sizeof(csafe), JStrP(scene, "title"));
    SbAddF(&b, "# 场景：%s | id=%s | case=%s\n", csafe, JStrP(scene, "id"), JStrP(scene, "case_id"));
    SbAdd(&b,
        "import bpy\n"
        "import math\n\n"
        "SCALE = 20.0\n\n"
        "def clear_scene():\n"
        "    bpy.ops.wm.read_factory_settings(use_empty=True)\n\n"
        "def make_material(name, color, opacity=1.0):\n"
        "    mat = bpy.data.materials.new(name)\n"
        "    mat.use_nodes = True\n"
        "    bsdf = mat.node_tree.nodes.get('Principled BSDF') if mat.node_tree else None\n"
        "    if bsdf:\n"
        "        bsdf.inputs['Base Color'].default_value = (color[0], color[1], color[2], 1.0)\n"
        "        bsdf.inputs['Alpha'].default_value = opacity\n"
        "        if opacity < 1.0:\n"
        "            try:\n"
        "                mat.blend_method = 'BLEND'\n"
        "            except Exception:\n"
        "                pass\n"
        "    mat.diffuse_color = (color[0], color[1], color[2], opacity)\n"
        "    return mat\n\n"
        "def add_box(name, pos, size, color, opacity=1.0):\n"
        "    bpy.ops.mesh.primitive_cube_add(size=1.0, location=((pos[0]-0.5)*SCALE, (pos[2]-0.5)*SCALE, pos[1]*SCALE))\n"
        "    obj = bpy.context.active_object\n"
        "    obj.name = name\n"
        "    obj.scale = (max(size[0]*SCALE, 0.01), max(size[2]*SCALE, 0.01), max(size[1]*SCALE, 0.01))\n"
        "    obj.data.materials.append(make_material(name + '_mat', color, opacity))\n"
        "    return obj\n\n"
        "def add_actor_mesh(name, kind, scale):\n"
        "    s = max(0.4, 1.0 * scale)\n"
        "    if kind in ('human', 'animal'):\n"
        "        bpy.ops.mesh.primitive_cylinder_add(radius=0.28*s, depth=1.7*s, location=(0, 0, 0))\n"
        "    elif kind in ('tree', 'plant'):\n"
        "        bpy.ops.mesh.primitive_cone_add(radius1=1.2*s, depth=3.2*s, location=(0, 0, 0))\n"
        "    elif kind == 'bird':\n"
        "        bpy.ops.mesh.primitive_cone_add(radius1=0.5*s, depth=1.2*s, location=(0, 0, 0))\n"
        "        bpy.context.active_object.rotation_euler = (math.radians(90), 0, 0)\n"
        "    elif kind in ('plane', 'ship', 'boat'):\n"
        "        bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0, 0, 0))\n"
        "        bpy.context.active_object.scale = (2.6*s, 0.9*s, 0.45*s)\n"
        "    else:\n"
        "        bpy.ops.mesh.primitive_cube_add(size=1.0, location=(0, 0, 0))\n"
        "        bpy.context.active_object.scale = (1.8*s, 0.9*s, 0.7*s)\n"
        "    obj = bpy.context.active_object\n"
        "    obj.name = name\n"
        "    return obj\n\n"
        "def animate_path(obj, path, speed, altitude, kind, loop=True):\n"
        "    base_z = altitude * SCALE\n"
        "    if kind in ('human', 'animal'):\n"
        "        base_z += 0.85\n"
        "    elif kind in ('tree', 'plant'):\n"
        "        base_z += 1.6\n"
        "    if not path:\n"
        "        return\n"
        "    if len(path) == 1:\n"
        "        obj.location = ((path[0][0]-0.5)*SCALE, (path[0][1]-0.5)*SCALE, base_z)\n"
        "        return\n"
        "    frames_per_seg = max(8, int(12 / max(speed, 0.02)))\n"
        "    frame = 1\n"
        "    for p in path:\n"
        "        obj.location = ((p[0]-0.5)*SCALE, (p[1]-0.5)*SCALE, base_z)\n"
        "        obj.keyframe_insert(data_path='location', frame=frame)\n"
        "        frame += frames_per_seg\n"
        "    if loop:\n"
        "        p = path[0]\n"
        "        obj.location = ((p[0]-0.5)*SCALE, (p[1]-0.5)*SCALE, base_z)\n"
        "        obj.keyframe_insert(data_path='location', frame=frame)\n\n"
        "def build():\n"
        "    clear_scene()\n"
        "    scene = bpy.context.scene\n"
        "    scene.render.fps = 24\n\n");

    /* 结构 */
    arr = JItem(scene, "structures");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    SbAdd(&b, "    # ---- 场景结构 structures ----\n");
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        const char* id;
        const char* kind;
        cJSON* pos;
        cJSON* size;
        cJSON* col;
        double px, py, pz, sx, sy, sz, r, g, bl, op;
        if (!o || !cJSON_IsObject(o)) continue;
        id = JStrP(o, "id");
        kind = JStrP(o, "kind");
        pos = JItem(o, "pos"); size = JItem(o, "size"); col = JItem(o, "color");
        px = NumAt(pos, 0, 0.5); py = NumAt(pos, 1, 0.05); pz = NumAt(pos, 2, 0.5);
        sx = NumAt(size, 0, 0.05); sy = NumAt(size, 1, 0.05); sz = NumAt(size, 2, 0.05);
        r = NumAt(col, 0, 0.5); g = NumAt(col, 1, 0.5); bl = NumAt(col, 2, 0.5);
        op = JNum(o, "opacity", 1.0);
        _snprintf(objname, sizeof(objname), "%s_%s", id[0] ? id : "s", kind[0] ? kind : "other");
        objname[sizeof(objname) - 1] = 0;
        CommentSafe(csafe, sizeof(csafe), JStrP(o, "label"));
        SbAdd(&b, "    add_box(");
        SbPyStr(&b, objname);
        SbAddF(&b, ", (%.4f, %.4f, %.4f), (%.4f, %.4f, %.4f), (%.3f, %.3f, %.3f), %.2f)  # %s\n",
               px, py, pz, sx, sy, sz, r, g, bl, op, csafe);
    }

    /* 角色与关键帧路径 */
    arr = JItem(scene, "actors");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    SbAdd(&b, "\n    # ---- 动态角色 actors ----\n");
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        const char* id;
        const char* kind;
        const char* anim;
        cJSON* col;
        cJSON* path;
        double scale, speed, alt, r, g, bl;
        int loop, npts, j;
        if (!o || !cJSON_IsObject(o)) continue;
        id = JStrP(o, "id");
        kind = JStrP(o, "kind");
        anim = JStrP(o, "anim");
        col = JItem(o, "color");
        path = JItem(o, "path");
        scale = JNum(o, "scale", 1.0);
        speed = JNum(o, "speed", 0.05);
        alt = JNum(o, "altitude", 0.0);
        loop = JBool(o, "loop", 1);
        r = NumAt(col, 0, 0.5); g = NumAt(col, 1, 0.5); bl = NumAt(col, 2, 0.5);
        _snprintf(objname, sizeof(objname), "%s_%s", id[0] ? id : "a", kind[0] ? kind : "human");
        objname[sizeof(objname) - 1] = 0;
        CommentSafe(csafe, sizeof(csafe), JStrP(o, "label")[0] ? JStrP(o, "label") : JStrP(o, "name"));
        SbAddF(&b, "    a%d = add_actor_mesh(", i + 1);
        SbPyStr(&b, objname);
        SbAdd(&b, ", ");
        SbPyStr(&b, kind[0] ? kind : "human");
        SbAddF(&b, ", %.3f)\n", scale);
        SbAddF(&b, "    a%d.data.materials.append(make_material(", i + 1);
        {
            char matname[128];
            _snprintf(matname, sizeof(matname), "%s_mat", objname);
            matname[sizeof(matname) - 1] = 0;
            SbPyStr(&b, matname);
        }
        SbAddF(&b, ", (%.3f, %.3f, %.3f), 1.0))  # %s anim=%s\n", r, g, bl, csafe, anim);
        SbAddF(&b, "    animate_path(a%d, [", i + 1);
        npts = path && cJSON_IsArray(path) ? cJSON_GetArraySize(path) : 0;
        for (j = 0; j < npts; j++) {
            cJSON* pt = cJSON_GetArrayItem(path, j);
            SbAddF(&b, "%s(%.4f, %.4f)", j ? ", " : "", NumAt(pt, 0, 0.5), NumAt(pt, 1, 0.5));
        }
        SbAddF(&b, "], %.4f, %.4f, ", speed, alt);
        SbPyStr(&b, kind[0] ? kind : "human");
        SbAddF(&b, ", %s)\n", loop ? "True" : "False");
    }

    /* 环境光照 / 世界 / 相机 */
    env = JItem(scene, "environment");
    {
        cJSON* sky_bot = env ? JItem(env, "sky_bottom") : NULL;
        cJSON* sun_c = env ? JItem(env, "sun_color") : NULL;
        cJSON* sun_d = env ? JItem(env, "sun_dir") : NULL;
        double sr = NumAt(sky_bot, 0, 0.10), sg = NumAt(sky_bot, 1, 0.12), sb = NumAt(sky_bot, 2, 0.18);
        double cr = NumAt(sun_c, 0, 1.0), cg = NumAt(sun_c, 1, 0.9), cb = NumAt(sun_c, 2, 0.8);
        double dx = NumAt(sun_d, 0, 0.3), dy = NumAt(sun_d, 1, 0.8), dz = NumAt(sun_d, 2, -0.5);
        double si = JNum(env, "sun_intensity", 1.0);
        double elev = 0.0, azim = 0.0;
        double dl = sqrt(dx * dx + dy * dy + dz * dz);
        if (dl > 1e-6) { dx /= dl; dy /= dl; dz /= dl; }
        if (dy > 1.0) dy = 1.0; if (dy < -1.0) dy = -1.0;
        elev = asin(dy);
        azim = atan2(dx, -dz);
        SbAddF(&b,
            "\n    # ---- 环境光照 / 世界 / 相机 ----\n"
            "    world = bpy.data.worlds.new('XZWorld')\n"
            "    scene.world = world\n"
            "    world.use_nodes = True\n"
            "    bg = world.node_tree.nodes.get('Background')\n"
            "    if bg:\n"
            "        bg.inputs['Color'].default_value = (%.3f, %.3f, %.3f, 1.0)\n"
            "        bg.inputs['Strength'].default_value = %.2f\n"
            "    sun_data = bpy.data.lights.new('XZSun', 'SUN')\n"
            "    sun_data.energy = %.2f\n"
            "    sun_data.color = (%.3f, %.3f, %.3f)\n"
            "    sun = bpy.data.objects.new('XZSun', sun_data)\n"
            "    scene.collection.objects.link(sun)\n"
            "    sun.rotation_euler = (%.4f, 0.0, %.4f)\n"
            "    cam_data = bpy.data.cameras.new('XZCamera')\n"
            "    cam = bpy.data.objects.new('XZCamera', cam_data)\n"
            "    scene.collection.objects.link(cam)\n"
            "    cam.location = (0.0, -18.0, 9.0)\n"
            "    cam.rotation_euler = (math.radians(62.0), 0.0, 0.0)\n"
            "    scene.camera = cam\n",
            sr, sg, sb, 0.4 + si * 0.25, si * 3.0, cr, cg, cb, 1.5708 - elev, azim);
    }

    /* 锚点/事件/媒体/3DGS 备注 */
    arr = JItem(scene, "anchors");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    SbAdd(&b, "\n    # ---- 空间锚点 anchors ----\n");
    for (i = 0; i < n && i < 50; i++) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        if (!o) continue;
        CommentSafe(csafe, sizeof(csafe), JStrP(o, "label"));
        SbAddF(&b, "    # anchor %s kind=%s pos=(%.3f, %.3f, %.3f) %s\n",
               JStrP(o, "id"), JStrP(o, "kind"), JNum(o, "x", 0.5), JNum(o, "y", 0.5), JNum(o, "z", 0.5), csafe);
    }
    arr = JItem(scene, "events");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    SbAdd(&b, "    # ---- 现场事件 events ----\n");
    for (i = 0; i < n && i < 30; i++) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        if (!o) continue;
        CommentSafe(csafe, sizeof(csafe), JStrP(o, "label"));
        SbAddF(&b, "    # event t=%.2f type=%s %s\n", JNum(o, "t", 0.0), JStrP(o, "type"), csafe);
    }
    arr = JItem(scene, "media");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    SbAdd(&b, "    # ---- 照片/视频证据板 media（源为 asset:<id>，可在 Blender 中手动贴图）----\n");
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_GetArrayItem(arr, i);
        if (!o) continue;
        CommentSafe(csafe, sizeof(csafe), JStrP(o, "label"));
        SbAddF(&b, "    # media %s type=%s src=%s %s\n", JStrP(o, "id"), JStrP(o, "type"), JStrP(o, "src"), csafe);
    }
    arr = JItem(scene, "splats");
    n = arr && cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
    if (n > 0) {
        for (i = 0; i < n; i++) {
            cJSON* o = cJSON_GetArrayItem(arr, i);
            if (o) SbAddF(&b, "    # 3DGS splat 模型：%s（可在 Blender 中替换为对应点云/高斯模型）\n", JStrP(o, "model_id"));
        }
    }
    SbAdd(&b, "\nif __name__ == '__main__':\n    build()\n");
    return b.p;
}

static char* HandleBlenderScript(cJSON* args) {
    cJSON* scene_arg = JItem(args, "scene");
    cJSON* scene = NULL;
    const char* id = JStrAny(args, "id", "world_id", NULL);
    char* script = NULL;
    cJSON* resp;
    if (scene_arg && cJSON_IsString(scene_arg) && scene_arg->valuestring && scene_arg->valuestring[0]) {
        scene = cJSON_Parse(scene_arg->valuestring);
    } else if (scene_arg && cJSON_IsObject(scene_arg)) {
        scene = cJSON_Duplicate(scene_arg, 1);
    } else if (id && id[0]) {
        char* sj = NULL;
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(scene_json,'') FROM scene_worlds WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) sj = _strdup(Txt(st, 0));
            S.finalize(st);
        }
        DbUnlock();
        if (sj && sj[0]) scene = cJSON_Parse(sj);
        free(sj);
    }
    if (!scene || !cJSON_IsObject(scene)) {
        if (scene) cJSON_Delete(scene);
        return FailJson((id && id[0]) ? "实景世界不存在或场景数据损坏" : "缺少 id 或 scene");
    }
    script = BuildBlenderScript(scene);
    cJSON_Delete(scene);
    if (!script) return FailJson("脚本生成失败（内存不足）");
    resp = cJSON_CreateObject();
    if (!resp) { free(script); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "script", script);
    cJSON_AddStringToObject(resp, "message", "已生成 Blender 离线脚本（需在 Blender 中运行；犀照运行时不依赖 Blender）");
    free(script);
    return PrintRoot(resp);
}

/* ---------------- 动作分发 ---------------- */

char* XzWorldAction(const char* name, cJSON* args, const char* user) {
    if (!name || !name[0]) return NULL;
    if (strncmp(name, "scene.world.", 12) != 0) return NULL;
    WorldEnsureTables();
    if (!strcmp(name, "scene.world.generate")) return HandleGenerate(args, user);
    if (!strcmp(name, "scene.world.list")) return HandleList(args);
    if (!strcmp(name, "scene.world.get")) return HandleGet(args);
    if (!strcmp(name, "scene.world.save")) return HandleSave(args, user);
    if (!strcmp(name, "scene.world.delete")) return HandleDelete(args, user);
    if (!strcmp(name, "scene.world.asset_get")) return HandleAssetGet(args);
    if (!strcmp(name, "scene.world.asset_list")) return HandleAssetList(args);
    if (!strcmp(name, "scene.world.blender_script")) return HandleBlenderScript(args);
    return NULL;
}





