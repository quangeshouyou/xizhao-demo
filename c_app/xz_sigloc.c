/* xz_sigloc.c - 犀照「应急无线信号定位 / 星闪·蓝牙·Wi-Fi·GNSS 多机交叉定位」
 * 详契约见 xz_sigloc.h。确定性求解释放坐标，大模型只做残差/异常诊断与参数修整建议。 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "xz_sigloc.h"

#define SL_MAX_SIG   84
#define SL_MAX_SCANS 24
#define SL_MAX_OBS   48
#define SL_MAX_BARRIERS 64
#define SL_PI 3.14159265358979323846
#define SL_EARTH_M_PER_DEG_LAT 110540.0
#define SL_EARTH_M_PER_DEG_LNG 111320.0

typedef struct {
    char kind[12];      /* wifi | ble | nearlink */
    char id[84];        /* bssid / address */
    char name[84];
    double rssi;
} SlSig;

typedef struct {
    char id[64];
    char case_id[128];
    char device_id[128];
    char device_name[96];
    double sx, sy;
    int has_station;
    char floor[32];
    double lat, lng, gnss_acc;
    int has_gnss;
    SlSig sig[SL_MAX_SIG];
    int nsig;
    char target_kind[12];
    char target_id[96];
    char role[16];
    char note[200];
    char created_at[32];
    char ts[32];
    double alt;
    int has_alt;
    double target_alt;
    int has_target_alt;
    char life_json[2048];
    int auto_fp;
} SlScan;

typedef struct {
    int obs_index;
    char scan_id[64];
    char device_id[96];
    double x, y, rssi, dist, w;
    double sd;
    int samples;
    double rssi_std;
    int source;
    int excluded;
    double wall_loss_db;
} SlObs;

typedef struct {
    char id[64];
    double x1, y1, x2, y2, loss;
    char note[120];
} SlBarrier;

typedef struct {
    double x, y, residual;
    int valid;
    char note[64];
} SlCand;

typedef struct {
    int valid;
    double x, y, radius, weight, confidence;
    char method[80];
} SlEst;

typedef struct {
    char kind[12], bssid[84], name[84];
    double x, y, tx, pn;
} SlAnchor;

typedef struct {
    char id[64];
    double x, y;
    char floor[32];
    SlSig sig[SL_MAX_SIG];
    int nsig;
} SlFp;

/* ================= 基础工具 ================= */
static void sl_err(char* err, int ecap, const char* msg) {
    if (err && ecap > 0) snprintf(err, (size_t)ecap, "%s", msg ? msg : "");
}

static char* sl_fail(const char* code, const char* msg, char* err, int ecap) {
    cJSON* o = cJSON_CreateObject();
    char buf[400];
    if (err && ecap > 0) sl_err(err, ecap, msg);
    if (ecap > 0) sl_err(buf, (int)sizeof(buf), msg);
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(o, "message", msg ? msg : "处理失败");
    {
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        return js ? js : _strdup("{\"ok\":false}");
    }
}

static void sl_trim_copy(char* out, int cap, const char* in) {
    int n;
    if (cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    n = (int)strlen(in);
    if (n > cap - 1) n = cap - 1;
    memcpy(out, in, (size_t)n);
    out[n] = 0;
}

static const char* sl_jstr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static double sl_jnum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsNumber(v)) return v->valuedouble;
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}

static int sl_jbool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (v && cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (v && cJSON_IsString(v) && v->valuestring) {
        if (!_stricmp(v->valuestring, "true") || !_stricmp(v->valuestring, "1") || !_stricmp(v->valuestring, "yes")) return 1;
        if (!_stricmp(v->valuestring, "false") || !_stricmp(v->valuestring, "0") || !_stricmp(v->valuestring, "no")) return 0;
    }
    return def;
}

static void sl_norm_kind(const char* in, char* out, int cap) {
    char t[24];
    sl_trim_copy(t, (int)sizeof(t), in ? in : "");
    if (!_stricmp(t, "wifi") || !_stricmp(t, "wi-fi") || !_stricmp(t, "wlan")) sl_trim_copy(out, cap, "wifi");
    else if (!_stricmp(t, "ble") || !_stricmp(t, "bluetooth") || !_stricmp(t, "bt")) sl_trim_copy(out, cap, "ble");
    else if (!_stricmp(t, "nearlink") || !_stricmp(t, "星闪") || !_stricmp(t, "sparklink") || !_stricmp(t, "nl")) sl_trim_copy(out, cap, "nearlink");
    else sl_trim_copy(out, cap, t);
}

static int sl_kind_valid(const char* k) {
    return !strcmp(k, "wifi") || !strcmp(k, "ble") || !strcmp(k, "nearlink");
}

static int sl_sig_find(const SlScan* s, const char* kind, const char* id) {
    int i;
    for (i = 0; i < s->nsig; i++) {
        if (!_stricmp(s->sig[i].kind, kind) && !_stricmp(s->sig[i].id, id)) return i;
    }
    return -1;
}

static void sl_sig_add(SlScan* s, const char* kind, const char* id, const char* name, double rssi) {
    int idx;
    if (!s || s->nsig >= SL_MAX_SIG) return;
    if (!kind || !kind[0] || !id || !id[0]) return;
    if (rssi < -140.0 || rssi > 40.0) return;
    idx = sl_sig_find(s, kind, id);
    if (idx >= 0) {
        if (rssi > s->sig[idx].rssi) s->sig[idx].rssi = rssi;
        if (name && name[0] && !s->sig[idx].name[0]) sl_trim_copy(s->sig[idx].name, (int)sizeof(s->sig[idx].name), name);
        return;
    }
    memset(&s->sig[s->nsig], 0, sizeof(s->sig[0]));
    sl_trim_copy(s->sig[s->nsig].kind, (int)sizeof(s->sig[s->nsig].kind), kind);
    sl_trim_copy(s->sig[s->nsig].id, (int)sizeof(s->sig[s->nsig].id), id);
    sl_trim_copy(s->sig[s->nsig].name, (int)sizeof(s->sig[s->nsig].name), name ? name : "");
    s->sig[s->nsig].rssi = rssi;
    s->nsig++;
}

static void sl_parse_sig_array(SlScan* s, cJSON* arr, const char* kind) {
    cJSON* it;
    if (!s || !arr || !cJSON_IsArray(arr)) return;
    cJSON_ArrayForEach(it, arr) {
        const char* id = "";
        const char* name = "";
        const char* k = kind;
        double rssi;
        char kbuf[12];
        if (!cJSON_IsObject(it)) continue;
        if (!strcmp(kind, "auto")) {
            sl_norm_kind(sl_jstr(it, "kind"), kbuf, (int)sizeof(kbuf));
            k = kbuf;
        }
        if (!strcmp(k, "wifi")) {
            id = sl_jstr(it, "bssid");
            if (!id[0]) id = sl_jstr(it, "address");
            if (!id[0]) id = sl_jstr(it, "id");
            name = sl_jstr(it, "ssid");
            if (!name[0]) name = sl_jstr(it, "name");
            if (!name[0]) name = sl_jstr(it, "deviceName");
        } else {
            id = sl_jstr(it, "address");
            if (!id[0]) id = sl_jstr(it, "bssid");
            if (!id[0]) id = sl_jstr(it, "deviceId");
            if (!id[0]) id = sl_jstr(it, "id");
            name = sl_jstr(it, "name");
            if (!name[0]) name = sl_jstr(it, "deviceName");
            if (!name[0]) name = sl_jstr(it, "ssid");
        }
        if (!sl_kind_valid(k)) continue;
        rssi = sl_jnum(it, "rssi", -999.0);
        sl_sig_add(s, k, id, name, rssi);
    }
}

/* ================= 采集解析 ================= */
static void sl_parse_scan_obj(cJSON* o, SlScan* s) {
    cJSON* st;
    cJSON* gn;
    cJSON* tg;
    memset(s, 0, sizeof(*s));
    if (!o || !cJSON_IsObject(o)) return;
    sl_trim_copy(s->id, (int)sizeof(s->id), sl_jstr(o, "id"));
    sl_trim_copy(s->case_id, (int)sizeof(s->case_id), sl_jstr(o, "case_id"));
    sl_trim_copy(s->device_id, (int)sizeof(s->device_id), sl_jstr(o, "device_id"));
    if (!s->device_id[0]) sl_trim_copy(s->device_id, (int)sizeof(s->device_id), sl_jstr(o, "deviceId"));
    sl_trim_copy(s->device_name, (int)sizeof(s->device_name), sl_jstr(o, "device_name"));
    if (!s->device_name[0]) sl_trim_copy(s->device_name, (int)sizeof(s->device_name), sl_jstr(o, "deviceName"));
    sl_trim_copy(s->role, (int)sizeof(s->role), sl_jstr(o, "role"));
    if (!s->role[0]) sl_trim_copy(s->role, (int)sizeof(s->role), "rescue");
    sl_trim_copy(s->note, (int)sizeof(s->note), sl_jstr(o, "note"));
    sl_trim_copy(s->floor, (int)sizeof(s->floor), sl_jstr(o, "floor"));
    sl_trim_copy(s->ts, (int)sizeof(s->ts), sl_jstr(o, "ts"));
    if (cJSON_GetObjectItemCaseSensitive(o, "alt") || cJSON_GetObjectItemCaseSensitive(o, "altitude")) {
        s->alt = sl_jnum(o, "alt", sl_jnum(o, "altitude", 0.0));
        s->has_alt = 1;
    }
    if (cJSON_GetObjectItemCaseSensitive(o, "target_alt") || cJSON_GetObjectItemCaseSensitive(o, "target_altitude")) {
        s->target_alt = sl_jnum(o, "target_alt", sl_jnum(o, "target_altitude", 0.0));
        s->has_target_alt = 1;
    }
    {
        cJSON* lf = cJSON_GetObjectItemCaseSensitive(o, "life");
        if (lf && cJSON_IsArray(lf)) {
            cJSON* lout = cJSON_CreateArray();
            cJSON* li;
            int lc = 0;
            cJSON_ArrayForEach(li, lf) {
                if (!cJSON_IsObject(li) || lc >= 8) continue;
                if (!cJSON_GetObjectItemCaseSensitive(li, "x") || !cJSON_GetObjectItemCaseSensitive(li, "y")) continue;
                {
                    cJSON* lo = cJSON_CreateObject();
                    cJSON_AddNumberToObject(lo, "x", sl_jnum(li, "x", 0.0));
                    cJSON_AddNumberToObject(lo, "y", sl_jnum(li, "y", 0.0));
                    cJSON_AddNumberToObject(lo, "strength", sl_jnum(li, "strength", 0.6));
                    cJSON_AddNumberToObject(lo, "accuracy", sl_jnum(li, "accuracy", 5.0));
                    cJSON_AddStringToObject(lo, "source", sl_jstr(li, "source"));
                    cJSON_AddItemToArray(lout, lo);
                    lc++;
                }
            }
            if (lc > 0) {
                char* ljs = cJSON_PrintUnformatted(lout);
                if (ljs) { sl_trim_copy(s->life_json, (int)sizeof(s->life_json), ljs); free(ljs); }
            }
            cJSON_Delete(lout);
        }
    }
    st = cJSON_GetObjectItemCaseSensitive(o, "station");
    if (st && cJSON_IsObject(st)) {
        s->sx = sl_jnum(st, "x", 0.0);
        s->sy = sl_jnum(st, "y", 0.0);
        sl_trim_copy(s->floor, (int)sizeof(s->floor), sl_jstr(st, "floor"));
        s->has_station = 1;
    } else if (cJSON_GetObjectItemCaseSensitive(o, "station_x") || cJSON_GetObjectItemCaseSensitive(o, "station_y")) {
        s->sx = sl_jnum(o, "station_x", 0.0);
        s->sy = sl_jnum(o, "station_y", 0.0);
        s->has_station = 1;
    } else if (cJSON_GetObjectItemCaseSensitive(o, "x") && cJSON_GetObjectItemCaseSensitive(o, "y") && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(o, "x"))) {
        s->sx = sl_jnum(o, "x", 0.0);
        s->sy = sl_jnum(o, "y", 0.0);
        s->has_station = 1;
    }
    gn = cJSON_GetObjectItemCaseSensitive(o, "gnss");
    if (gn && cJSON_IsObject(gn)) {
        s->lat = sl_jnum(gn, "lat", 0.0);
        if (s->lat == 0.0) s->lat = sl_jnum(gn, "latitude", 0.0);
        s->lng = sl_jnum(gn, "lng", 0.0);
        if (s->lng == 0.0) s->lng = sl_jnum(gn, "longitude", 0.0);
        s->gnss_acc = sl_jnum(gn, "accuracy", 20.0);
        s->has_gnss = (s->lat != 0.0 || s->lng != 0.0);
    } else if (cJSON_GetObjectItemCaseSensitive(o, "lat") || cJSON_GetObjectItemCaseSensitive(o, "lng")) {
        s->lat = sl_jnum(o, "lat", sl_jnum(o, "latitude", 0.0));
        s->lng = sl_jnum(o, "lng", sl_jnum(o, "longitude", 0.0));
        s->gnss_acc = sl_jnum(o, "accuracy", sl_jnum(o, "gnss_acc", 20.0));
        s->has_gnss = (s->lat != 0.0 || s->lng != 0.0);
    }
    if (!s->has_gnss && sl_jnum(o, "gnss_acc", 0.0) > 0 && sl_jnum(o, "lat", 0.0) != 0.0) {
        s->lat = sl_jnum(o, "lat", 0.0); s->lng = sl_jnum(o, "lng", 0.0);
        s->gnss_acc = sl_jnum(o, "gnss_acc", 20.0); s->has_gnss = 1;
    }
    tg = cJSON_GetObjectItemCaseSensitive(o, "target");
    if (tg && cJSON_IsObject(tg)) {
        sl_norm_kind(sl_jstr(tg, "kind"), s->target_kind, (int)sizeof(s->target_kind));
        sl_trim_copy(s->target_id, (int)sizeof(s->target_id), sl_jstr(tg, "id"));
        if (!s->target_id[0]) sl_trim_copy(s->target_id, (int)sizeof(s->target_id), sl_jstr(tg, "bssid"));
        if (!s->target_id[0]) sl_trim_copy(s->target_id, (int)sizeof(s->target_id), sl_jstr(tg, "address"));
    } else {
        sl_norm_kind(sl_jstr(o, "target_kind"), s->target_kind, (int)sizeof(s->target_kind));
        sl_trim_copy(s->target_id, (int)sizeof(s->target_id), sl_jstr(o, "target_id"));
    }
    sl_parse_sig_array(s, cJSON_GetObjectItemCaseSensitive(o, "wifi"), "wifi");
    sl_parse_sig_array(s, cJSON_GetObjectItemCaseSensitive(o, "ble"), "ble");
    sl_parse_sig_array(s, cJSON_GetObjectItemCaseSensitive(o, "nearlink"), "nearlink");
    sl_parse_sig_array(s, cJSON_GetObjectItemCaseSensitive(o, "signals"), "auto");
    s->auto_fp = sl_jbool(o, "auto_fp", 0) || sl_jbool(o, "as_fingerprint", 0) || !_stricmp(s->role, "survey");
}

static char* sl_sigs_json(const SlScan* s, const char* kind) {
    cJSON* a = cJSON_CreateArray();
    char* js;
    int i;
    for (i = 0; i < s->nsig; i++) {
        cJSON* o;
        if (_stricmp(s->sig[i].kind, kind)) continue;
        o = cJSON_CreateObject();
        if (!strcmp(kind, "wifi")) {
            cJSON_AddStringToObject(o, "bssid", s->sig[i].id);
            cJSON_AddStringToObject(o, "ssid", s->sig[i].name);
        } else {
            cJSON_AddStringToObject(o, "address", s->sig[i].id);
            cJSON_AddStringToObject(o, "name", s->sig[i].name);
        }
        cJSON_AddNumberToObject(o, "rssi", s->sig[i].rssi);
        cJSON_AddItemToArray(a, o);
    }
    js = cJSON_PrintUnformatted(a);
    cJSON_Delete(a);
    return js ? js : _strdup("[]");
}

/* ================= DB ================= */
static int sl_exec_locked(const char* sql) {
    sqlite3_stmt* st = NULL;
    int rc;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    rc = S.step(st);
    S.finalize(st);
    return rc == SQLITE_DONE || rc == SQLITE_ROW;
}

static void sl_ensure_tables(void) {
    DbLock();
    sl_exec_locked("CREATE TABLE IF NOT EXISTS sigloc_scans(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', device_id TEXT DEFAULT '', device_name TEXT DEFAULT '', station_x TEXT DEFAULT '', station_y TEXT DEFAULT '', station_floor TEXT DEFAULT '', lat TEXT DEFAULT '', lng TEXT DEFAULT '', gnss_acc TEXT DEFAULT '', wifi TEXT DEFAULT '[]', ble TEXT DEFAULT '[]', nearlink TEXT DEFAULT '[]', target_kind TEXT DEFAULT '', target_id TEXT DEFAULT '', role TEXT DEFAULT 'rescue', note TEXT DEFAULT '', created_at TEXT DEFAULT '', ts TEXT DEFAULT '', alt TEXT DEFAULT '', target_alt TEXT DEFAULT '', life TEXT DEFAULT '[]')");
    sl_exec_locked("CREATE TABLE IF NOT EXISTS sigloc_anchors(case_id TEXT DEFAULT '', kind TEXT DEFAULT '', bssid TEXT DEFAULT '', name TEXT DEFAULT '', x TEXT DEFAULT '0', y TEXT DEFAULT '0', floor TEXT DEFAULT '', tx_power TEXT DEFAULT '-59', path_n TEXT DEFAULT '2.2', updated_at TEXT DEFAULT '', PRIMARY KEY(case_id, kind, bssid))");
    sl_exec_locked("CREATE TABLE IF NOT EXISTS sigloc_fingerprints(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', x TEXT DEFAULT '0', y TEXT DEFAULT '0', floor TEXT DEFAULT '', signals TEXT DEFAULT '[]', note TEXT DEFAULT '', created_at TEXT DEFAULT '')");
    sl_exec_locked("CREATE TABLE IF NOT EXISTS sigloc_estimates(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', target_kind TEXT DEFAULT '', target_id TEXT DEFAULT '', x TEXT DEFAULT '0', y TEXT DEFAULT '0', floor TEXT DEFAULT '', radius TEXT DEFAULT '', confidence TEXT DEFAULT '', method TEXT DEFAULT '', scans TEXT DEFAULT '', detail TEXT DEFAULT '', created_at TEXT DEFAULT '', ts TEXT DEFAULT '', vx TEXT DEFAULT '0', vy TEXT DEFAULT '0', speed TEXT DEFAULT '0', course TEXT DEFAULT '0')");
    sl_exec_locked("CREATE TABLE IF NOT EXISTS sigloc_barriers(case_id TEXT DEFAULT '', id TEXT DEFAULT '', x1 TEXT DEFAULT '0', y1 TEXT DEFAULT '0', x2 TEXT DEFAULT '0', y2 TEXT DEFAULT '0', loss_db TEXT DEFAULT '6', note TEXT DEFAULT '', updated_at TEXT DEFAULT '', PRIMARY KEY(case_id, id))");
    sl_exec_locked("ALTER TABLE sigloc_scans ADD COLUMN ts TEXT DEFAULT ''");
    sl_exec_locked("ALTER TABLE sigloc_scans ADD COLUMN alt TEXT DEFAULT ''");
    sl_exec_locked("ALTER TABLE sigloc_scans ADD COLUMN target_alt TEXT DEFAULT ''");
    sl_exec_locked("ALTER TABLE sigloc_scans ADD COLUMN life TEXT DEFAULT '[]'");
    sl_exec_locked("ALTER TABLE sigloc_estimates ADD COLUMN ts TEXT DEFAULT ''");
    sl_exec_locked("ALTER TABLE sigloc_estimates ADD COLUMN vx TEXT DEFAULT '0'");
    sl_exec_locked("ALTER TABLE sigloc_estimates ADD COLUMN vy TEXT DEFAULT '0'");
    sl_exec_locked("ALTER TABLE sigloc_estimates ADD COLUMN speed TEXT DEFAULT '0'");
    sl_exec_locked("ALTER TABLE sigloc_estimates ADD COLUMN course TEXT DEFAULT '0'");
    DbUnlock();
}

static void sl_bind(sqlite3_stmt* st, int idx, const char* v) {
    S.bind_text(st, idx, v ? v : "", -1, SQLITE_TRANSIENT);
}

static const char* sl_col(sqlite3_stmt* st, int idx) {
    const unsigned char* p = S.column_text(st, idx);
    return p ? (const char*)p : "";
}

static double sl_col_num(sqlite3_stmt* st, int idx, int* has) {
    const char* p = sl_col(st, idx);
    if (has) *has = (p && p[0]) ? 1 : 0;
    if (!p || !p[0]) return 0.0;
    return atof(p);
}

static void sl_row_to_scan(sqlite3_stmt* st, SlScan* s) {
    cJSON* arr;
    memset(s, 0, sizeof(*s));
    sl_trim_copy(s->id, (int)sizeof(s->id), sl_col(st, 0));
    sl_trim_copy(s->case_id, (int)sizeof(s->case_id), sl_col(st, 1));
    sl_trim_copy(s->device_id, (int)sizeof(s->device_id), sl_col(st, 2));
    sl_trim_copy(s->device_name, (int)sizeof(s->device_name), sl_col(st, 3));
    s->sx = sl_col_num(st, 4, &s->has_station);
    s->sy = sl_col_num(st, 5, NULL);
    if (!s->has_station) s->sx = 0.0;
    sl_trim_copy(s->floor, (int)sizeof(s->floor), sl_col(st, 6));
    s->lat = sl_col_num(st, 7, &s->has_gnss);
    s->lng = sl_col_num(st, 8, NULL);
    if (!s->has_gnss) s->lng = 0.0;
    s->gnss_acc = sl_col_num(st, 9, NULL);
    if (s->gnss_acc <= 0) s->gnss_acc = 20.0;
    arr = cJSON_Parse(sl_col(st, 10));
    if (arr) { sl_parse_sig_array(s, arr, "wifi"); cJSON_Delete(arr); }
    arr = cJSON_Parse(sl_col(st, 11));
    if (arr) { sl_parse_sig_array(s, arr, "ble"); cJSON_Delete(arr); }
    arr = cJSON_Parse(sl_col(st, 12));
    if (arr) { sl_parse_sig_array(s, arr, "nearlink"); cJSON_Delete(arr); }
    sl_trim_copy(s->target_kind, (int)sizeof(s->target_kind), sl_col(st, 13));
    sl_trim_copy(s->target_id, (int)sizeof(s->target_id), sl_col(st, 14));
    sl_trim_copy(s->role, (int)sizeof(s->role), sl_col(st, 15));
    sl_trim_copy(s->created_at, (int)sizeof(s->created_at), sl_col(st, 16));
    sl_trim_copy(s->ts, (int)sizeof(s->ts), sl_col(st, 17));
    s->alt = sl_col_num(st, 18, &s->has_alt);
    if (!s->has_alt) s->alt = 0.0;
    s->target_alt = sl_col_num(st, 19, &s->has_target_alt);
    if (!s->has_target_alt) s->target_alt = 0.0;
    sl_trim_copy(s->life_json, (int)sizeof(s->life_json), sl_col(st, 20));
}

/* 读一条 scan（调用方不锁；内部加锁） */
static int sl_load_scan(const char* scan_id, SlScan* s) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (!scan_id || !scan_id[0] || !g_db) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,created_at,ts,alt,target_alt,life FROM sigloc_scans WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        sl_bind(st, 1, scan_id);
        if (S.step(st) == SQLITE_ROW) { sl_row_to_scan(st, s); ok = 1; }
        S.finalize(st);
    }
    DbUnlock();
    return ok;
}

static int sl_load_anchors(const char* case_id, SlAnchor* out, int cap) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!g_db) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT kind,bssid,name,x,y,tx_power,path_n FROM sigloc_anchors WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        sl_bind(st, 1, case_id ? case_id : "");
        while (S.step(st) == SQLITE_ROW && n < cap) {
            SlAnchor* a = &out[n];
            memset(a, 0, sizeof(*a));
            sl_trim_copy(a->kind, (int)sizeof(a->kind), sl_col(st, 0));
            sl_trim_copy(a->bssid, (int)sizeof(a->bssid), sl_col(st, 1));
            sl_trim_copy(a->name, (int)sizeof(a->name), sl_col(st, 2));
            a->x = atof(sl_col(st, 3));
            a->y = atof(sl_col(st, 4));
            a->tx = atof(sl_col(st, 5)); if (a->tx > 0 || a->tx < -120) a->tx = -59.0;
            a->pn = atof(sl_col(st, 6)); if (a->pn < 1.2) a->pn = 2.2;
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}

static int sl_load_fingerprints(const char* case_id, SlFp* out, int cap) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!g_db) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,x,y,floor,signals FROM sigloc_fingerprints WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
        sl_bind(st, 1, case_id ? case_id : "");
        while (S.step(st) == SQLITE_ROW && n < cap) {
            SlFp* f = &out[n];
            SlScan tmp;
            cJSON* arr;
            memset(f, 0, sizeof(*f));
            sl_trim_copy(f->id, (int)sizeof(f->id), sl_col(st, 0));
            f->x = atof(sl_col(st, 1));
            f->y = atof(sl_col(st, 2));
            sl_trim_copy(f->floor, (int)sizeof(f->floor), sl_col(st, 3));
            arr = cJSON_Parse(sl_col(st, 4));
            if (arr) {
                memset(&tmp, 0, sizeof(tmp));
                sl_parse_sig_array(&tmp, arr, "auto");
                f->nsig = tmp.nsig;
                memcpy(f->sig, tmp.sig, sizeof(f->sig));
                cJSON_Delete(arr);
            }
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}

/* 自动指纹建库：把带台站坐标的采集保存为该位置的无线指纹（同位置 0.5m 内覆盖更新） */
static int sl_save_fp_auto(const char* case_id, double x, double y, const char* floor, const SlScan* s, const char* note) {
    cJSON* sigs;
    char* sjs;
    char id[64], now[32], xb[40], yb[40];
    sqlite3_stmt* st = NULL;
    int ok = 0, i;
    if (!case_id || !case_id[0] || !s || s->nsig <= 0) return 0;
    sigs = cJSON_CreateArray();
    for (i = 0; i < s->nsig; i++) {
        cJSON* so = cJSON_CreateObject();
        cJSON_AddStringToObject(so, "kind", s->sig[i].kind);
        cJSON_AddStringToObject(so, "bssid", s->sig[i].id);
        cJSON_AddStringToObject(so, "name", s->sig[i].name);
        cJSON_AddNumberToObject(so, "rssi", s->sig[i].rssi);
        cJSON_AddItemToArray(sigs, so);
    }
    sjs = cJSON_PrintUnformatted(sigs);
    cJSON_Delete(sigs);
    NewId("sf", id, (int)sizeof(id));
    NowStr(now, (int)sizeof(now));
    snprintf(xb, sizeof(xb), "%.2f", x);
    snprintf(yb, sizeof(yb), "%.2f", y);
    DbLock();
    {
        sqlite3_stmt* sel = NULL;
        char delids[16][64];
        int ndel = 0;
        if (S.prepare_v2(g_db, "SELECT id,x,y FROM sigloc_fingerprints WHERE case_id=?", -1, &sel, NULL) == SQLITE_OK) {
            sl_bind(sel, 1, case_id);
            while (S.step(sel) == SQLITE_ROW && ndel < 16) {
                double fx = atof(sl_col(sel, 1)), fy = atof(sl_col(sel, 2));
                if (hypot(fx - x, fy - y) <= 0.5) sl_trim_copy(delids[ndel++], 64, sl_col(sel, 0));
            }
            S.finalize(sel);
        }
        for (i = 0; i < ndel; i++) {
            if (S.prepare_v2(g_db, "DELETE FROM sigloc_fingerprints WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
                sl_bind(st, 1, delids[i]);
                S.step(st);
                S.finalize(st);
            }
        }
    }
    if (S.prepare_v2(g_db, "INSERT INTO sigloc_fingerprints(id,case_id,x,y,floor,signals,note,created_at) VALUES(?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        sl_bind(st, 1, id); sl_bind(st, 2, case_id); sl_bind(st, 3, xb); sl_bind(st, 4, yb);
        sl_bind(st, 5, floor ? floor : ""); sl_bind(st, 6, sjs ? sjs : "[]");
        sl_bind(st, 7, note ? note : "auto_fp"); sl_bind(st, 8, now);
        if (S.step(st) == SQLITE_DONE) ok = 1;
        S.finalize(st);
    }
    DbUnlock();
    free(sjs);
    if (ok) Audit("api", "SIGLOC_FP_AUTO", "sigloc", id, "fingerprint auto saved from scan");
    return ok;
}

/* ================= action=ingest ================= */
static char* sl_action_ingest(cJSON* root, char* err, int ecap) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "scans");
    cJSON* single = root;
    int multi = (arr && cJSON_IsArray(arr)) ? 1 : 0;
    int total = multi ? cJSON_GetArraySize(arr) : 1;
    int saved = 0, cnt_wifi = 0, cnt_ble = 0, cnt_nl = 0, skipped = 0, i, fp_saved = 0;
    cJSON* ids = cJSON_CreateArray();
    cJSON* resp = cJSON_CreateObject();
    char first_id[64] = "";
    const char* root_case = sl_jstr(root, "case_id");
    for (i = 0; i < total; i++) {
        cJSON* item = multi ? cJSON_GetArrayItem(arr, i) : single;
        SlScan s;
        char id[64], now[32], sxbuf[40], sybuf[40], latbuf[40], lngbuf[40], accbuf[40], tsbuf[32], altbuf[40], talbuf[40];
        const char* lifej;
        char* wjs; char* bjs; char* njs;
        sqlite3_stmt* st = NULL;
        int ok = 0;
        if (!item || !cJSON_IsObject(item)) { skipped++; continue; }
        sl_parse_scan_obj(item, &s);
        if (!s.case_id[0] && root_case && root_case[0]) sl_trim_copy(s.case_id, (int)sizeof(s.case_id), root_case);
        if (!s.id[0]) NewId("sl", id, (int)sizeof(id)); else sl_trim_copy(id, (int)sizeof(id), s.id);
        sl_trim_copy(s.id, (int)sizeof(s.id), id);
        NowStr(now, (int)sizeof(now));
        sl_trim_copy(s.created_at, (int)sizeof(s.created_at), now);
        if (s.nsig == 0 && !s.has_gnss && !s.life_json[0]) { skipped++; continue; }
        if (!s.ts[0]) snprintf(tsbuf, sizeof(tsbuf), "%lld", (long long)time(NULL));
        else sl_trim_copy(tsbuf, (int)sizeof(tsbuf), s.ts);
        altbuf[0] = talbuf[0] = 0;
        if (s.has_alt) snprintf(altbuf, sizeof(altbuf), "%.2f", s.alt);
        if (s.has_target_alt) snprintf(talbuf, sizeof(talbuf), "%.2f", s.target_alt);
        lifej = s.life_json[0] ? s.life_json : "[]";
        wjs = sl_sigs_json(&s, "wifi");
        bjs = sl_sigs_json(&s, "ble");
        njs = sl_sigs_json(&s, "nearlink");
        sxbuf[0] = sybuf[0] = latbuf[0] = lngbuf[0] = accbuf[0] = 0;
        if (s.has_station) { snprintf(sxbuf, sizeof(sxbuf), "%.3f", s.sx); snprintf(sybuf, sizeof(sybuf), "%.3f", s.sy); }
        if (s.has_gnss) {
            snprintf(latbuf, sizeof(latbuf), "%.7f", s.lat);
            snprintf(lngbuf, sizeof(lngbuf), "%.7f", s.lng);
            snprintf(accbuf, sizeof(accbuf), "%.2f", s.gnss_acc);
        }
        DbLock();
        if (S.prepare_v2(g_db, "INSERT INTO sigloc_scans(id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,note,created_at,ts,alt,target_alt,life) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
            sl_bind(st, 1, id);
            sl_bind(st, 2, s.case_id);
            sl_bind(st, 3, s.device_id);
            sl_bind(st, 4, s.device_name);
            sl_bind(st, 5, sxbuf);
            sl_bind(st, 6, sybuf);
            sl_bind(st, 7, s.floor);
            sl_bind(st, 8, latbuf);
            sl_bind(st, 9, lngbuf);
            sl_bind(st, 10, accbuf);
            sl_bind(st, 11, wjs);
            sl_bind(st, 12, bjs);
            sl_bind(st, 13, njs);
            sl_bind(st, 14, s.target_kind);
            sl_bind(st, 15, s.target_id);
            sl_bind(st, 16, s.role[0] ? s.role : "rescue");
            sl_bind(st, 17, s.note);
            sl_bind(st, 18, s.created_at);
            sl_bind(st, 19, tsbuf);
            sl_bind(st, 20, altbuf);
            sl_bind(st, 21, talbuf);
            sl_bind(st, 22, lifej);
            if (S.step(st) == SQLITE_DONE) ok = 1;
            S.finalize(st);
        }
        DbUnlock();
        free(wjs); free(bjs); free(njs);
        if (ok) {
            saved++;
            if (s.auto_fp && s.case_id[0] && s.has_station && s.nsig > 0) {
                if (sl_save_fp_auto(s.case_id, s.sx, s.sy, s.floor, &s, "auto_fp")) fp_saved++;
            }
            if (!first_id[0]) sl_trim_copy(first_id, (int)sizeof(first_id), id);
            cJSON_AddItemToArray(ids, cJSON_CreateString(id));
            {
                int j;
                for (j = 0; j < s.nsig; j++) {
                    if (!strcmp(s.sig[j].kind, "wifi")) cnt_wifi++;
                    else if (!strcmp(s.sig[j].kind, "ble")) cnt_ble++;
                    else if (!strcmp(s.sig[j].kind, "nearlink")) cnt_nl++;
                }
            }
        } else skipped++;
    }
    cJSON_AddBoolToObject(resp, "ok", saved > 0 ? 1 : 0);
    cJSON_AddNumberToObject(resp, "saved", saved);
    cJSON_AddNumberToObject(resp, "fingerprints_saved", fp_saved);
    cJSON_AddNumberToObject(resp, "skipped", skipped);
    cJSON_AddStringToObject(resp, "scan_id", first_id);
    cJSON_AddItemToObject(resp, "scan_ids", ids);
    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "wifi", cnt_wifi);
        cJSON_AddNumberToObject(c, "ble", cnt_ble);
        cJSON_AddNumberToObject(c, "nearlink", cnt_nl);
        cJSON_AddNumberToObject(c, "total", cnt_wifi + cnt_ble + cnt_nl);
        cJSON_AddItemToObject(resp, "counts", c);
    }
    if (saved <= 0) {
        cJSON_Delete(resp);
        return sl_fail("BAD_REQUEST", "未发现可保存的采集（需要至少一个无线信号或 GNSS）", err, ecap);
    }
    {
        char det[160];
        snprintf(det, sizeof(det), "saved=%d skipped=%d wifi=%d ble=%d nearlink=%d fp_auto=%d", saved, skipped, cnt_wifi, cnt_ble, cnt_nl, fp_saved);
        Audit("api", "SIGLOC_INGEST", "sigloc", first_id, det);
    }
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : _strdup("{\"ok\":false}");
    }
}

/* ================= action=scans ================= */
static cJSON* sl_scan_public(const SlScan* s) {
    cJSON* o = cJSON_CreateObject();
    cJSON* a;
    int i;
    char buf[64];
    cJSON_AddStringToObject(o, "id", s->id);
    cJSON_AddStringToObject(o, "case_id", s->case_id);
    cJSON_AddStringToObject(o, "device_id", s->device_id);
    cJSON_AddStringToObject(o, "device_name", s->device_name);
    cJSON_AddStringToObject(o, "floor", s->floor);
    if (s->has_station) {
        cJSON_AddNumberToObject(o, "station_x", s->sx);
        cJSON_AddNumberToObject(o, "station_y", s->sy);
    }
    if (s->has_gnss) {
        cJSON_AddNumberToObject(o, "lat", s->lat);
        cJSON_AddNumberToObject(o, "lng", s->lng);
        cJSON_AddNumberToObject(o, "gnss_acc", s->gnss_acc);
    }
    cJSON_AddStringToObject(o, "target_kind", s->target_kind);
    cJSON_AddStringToObject(o, "target_id", s->target_id);
    cJSON_AddStringToObject(o, "role", s->role);
    cJSON_AddStringToObject(o, "note", s->note);
    cJSON_AddStringToObject(o, "created_at", s->created_at);
    cJSON_AddStringToObject(o, "ts", s->ts);
    if (s->has_alt) cJSON_AddNumberToObject(o, "alt", s->alt);
    if (s->has_target_alt) cJSON_AddNumberToObject(o, "target_alt", s->target_alt);
    if (s->life_json[0] && strcmp(s->life_json, "[]")) {
        cJSON* lj = cJSON_Parse(s->life_json);
        if (lj) cJSON_AddItemToObject(o, "life", lj);
    }
    a = cJSON_CreateArray();
    for (i = 0; i < s->nsig; i++) {
        cJSON* x;
        if (strcmp(s->sig[i].kind, "wifi")) continue;
        x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "bssid", s->sig[i].id);
        cJSON_AddStringToObject(x, "ssid", s->sig[i].name);
        cJSON_AddNumberToObject(x, "rssi", s->sig[i].rssi);
        cJSON_AddItemToArray(a, x);
    }
    cJSON_AddItemToObject(o, "wifi", a);
    a = cJSON_CreateArray();
    for (i = 0; i < s->nsig; i++) {
        cJSON* x;
        if (strcmp(s->sig[i].kind, "ble")) continue;
        x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "address", s->sig[i].id);
        cJSON_AddStringToObject(x, "name", s->sig[i].name);
        cJSON_AddNumberToObject(x, "rssi", s->sig[i].rssi);
        cJSON_AddItemToArray(a, x);
    }
    cJSON_AddItemToObject(o, "ble", a);
    a = cJSON_CreateArray();
    for (i = 0; i < s->nsig; i++) {
        cJSON* x;
        if (strcmp(s->sig[i].kind, "nearlink")) continue;
        x = cJSON_CreateObject();
        cJSON_AddStringToObject(x, "address", s->sig[i].id);
        cJSON_AddStringToObject(x, "name", s->sig[i].name);
        cJSON_AddNumberToObject(x, "rssi", s->sig[i].rssi);
        cJSON_AddItemToArray(a, x);
    }
    cJSON_AddItemToObject(o, "nearlink", a);
    snprintf(buf, sizeof(buf), "%d", s->nsig);
    cJSON_AddNumberToObject(o, "sig_count", s->nsig);
    return o;
}

static char* sl_action_scans(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    int limit = (int)sl_jnum(root, "limit", 12.0);
    cJSON* resp = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char sql[512];
    int n = 0;
    if (limit < 1) limit = 1;
    if (limit > 80) limit = 80;
    if (case_id && case_id[0]) {
        snprintf(sql, sizeof(sql), "SELECT id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,created_at,ts,alt,target_alt,life FROM sigloc_scans WHERE case_id=? ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    } else {
        snprintf(sql, sizeof(sql), "SELECT id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,created_at,ts,alt,target_alt,life FROM sigloc_scans ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    }
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (case_id && case_id[0]) sl_bind(st, 1, case_id);
        while (S.step(st) == SQLITE_ROW) {
            SlScan s;
            sl_row_to_scan(st, &s);
            cJSON_AddItemToArray(arr, sl_scan_public(&s));
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", n);
    cJSON_AddItemToObject(resp, "scans", arr);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("DB_ERROR", "序列化失败", err, ecap);
    }
}

/* ================= anchors ================= */
static char* sl_action_anchor(cJSON* root, char* err, int ecap) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "anchors");
    cJSON* single = root;
    int multi = (arr && cJSON_IsArray(arr)) ? 1 : 0;
    int total = multi ? cJSON_GetArraySize(arr) : 1;
    int saved = 0, deleted = 0, skipped = 0, i;
    for (i = 0; i < total; i++) {
        cJSON* it = multi ? cJSON_GetArrayItem(arr, i) : single;
        const char* case_id;
        const char* bssid;
        const char* name;
        char k[16];
        int is_del;
        double x, y, tx, pn;
        sqlite3_stmt* st = NULL;
        int ok = 0;
        if (!it || !cJSON_IsObject(it)) { skipped++; continue; }
        case_id = sl_jstr(it, "case_id");
        if (!case_id[0]) case_id = sl_jstr(root, "case_id");
        sl_norm_kind(sl_jstr(it, "kind"), k, (int)sizeof(k));
        bssid = sl_jstr(it, "bssid");
        if (!bssid[0]) bssid = sl_jstr(it, "id");
        if (!bssid[0]) bssid = sl_jstr(it, "address");
        name = sl_jstr(it, "name");
        if (!case_id[0] || !sl_kind_valid(k) || !bssid[0]) { skipped++; continue; }
        is_del = sl_jbool(it, "delete", 0);
        if (is_del) {
            DbLock();
            if (S.prepare_v2(g_db, "DELETE FROM sigloc_anchors WHERE case_id=? AND kind=? AND bssid=?", -1, &st, NULL) == SQLITE_OK) {
                sl_bind(st, 1, case_id); sl_bind(st, 2, k); sl_bind(st, 3, bssid);
                if (S.step(st) == SQLITE_DONE) { deleted++; ok = 1; }
                S.finalize(st);
            }
            DbUnlock();
            if (ok) Audit("api", "SIGLOC_ANCHOR_DEL", "sigloc", bssid, "anchor deleted");
            continue;
        }
        if (!cJSON_GetObjectItemCaseSensitive(it, "x") || !cJSON_GetObjectItemCaseSensitive(it, "y")) { skipped++; continue; }
        x = sl_jnum(it, "x", 0.0);
        y = sl_jnum(it, "y", 0.0);
        tx = sl_jnum(it, "tx_power", -59.0);
        pn = sl_jnum(it, "path_n", 2.2);
        if (tx > -20) tx = -59.0;
        if (tx < -110) tx = -110.0;
        if (pn < 1.3) pn = 2.2;
        if (pn > 4.5) pn = 4.5;
        DbLock();
        if (S.prepare_v2(g_db, "INSERT INTO sigloc_anchors(case_id,kind,bssid,name,x,y,floor,tx_power,path_n,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?) ON CONFLICT(case_id,kind,bssid) DO UPDATE SET name=excluded.name,x=excluded.x,y=excluded.y,floor=excluded.floor,tx_power=excluded.tx_power,path_n=excluded.path_n,updated_at=excluded.updated_at", -1, &st, NULL) == SQLITE_OK) {
            char xb[40], yb[40], tb[40], nb[40], now[32];
            NowStr(now, (int)sizeof(now));
            snprintf(xb, sizeof(xb), "%.2f", x);
            snprintf(yb, sizeof(yb), "%.2f", y);
            snprintf(tb, sizeof(tb), "%.2f", tx);
            snprintf(nb, sizeof(nb), "%.2f", pn);
            sl_bind(st, 1, case_id); sl_bind(st, 2, k); sl_bind(st, 3, bssid); sl_bind(st, 4, name);
            sl_bind(st, 5, xb); sl_bind(st, 6, yb); sl_bind(st, 7, sl_jstr(it, "floor"));
            sl_bind(st, 8, tb); sl_bind(st, 9, nb); sl_bind(st, 10, now);
            if (S.step(st) == SQLITE_DONE) { saved++; ok = 1; }
            S.finalize(st);
        }
        DbUnlock();
        if (ok) Audit("api", "SIGLOC_ANCHOR", "sigloc", bssid, "anchor saved");
    }
    {
        cJSON* resp = cJSON_CreateObject();
        char* js;
        cJSON_AddBoolToObject(resp, "ok", (saved + deleted) > 0 ? 1 : 0);
        cJSON_AddNumberToObject(resp, "saved", saved);
        cJSON_AddNumberToObject(resp, "deleted", deleted);
        cJSON_AddNumberToObject(resp, "skipped", skipped);
        js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

static char* sl_action_anchors(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    SlAnchor arr[128];
    int n = sl_load_anchors(case_id, arr, 128), i;
    cJSON* resp = cJSON_CreateObject();
    cJSON* out = cJSON_CreateArray();
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "kind", arr[i].kind);
        cJSON_AddStringToObject(o, "bssid", arr[i].bssid);
        cJSON_AddStringToObject(o, "name", arr[i].name);
        cJSON_AddNumberToObject(o, "x", arr[i].x);
        cJSON_AddNumberToObject(o, "y", arr[i].y);
        cJSON_AddNumberToObject(o, "tx_power", arr[i].tx);
        cJSON_AddNumberToObject(o, "path_n", arr[i].pn);
        cJSON_AddItemToArray(out, o);
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", n);
    cJSON_AddItemToObject(resp, "anchors", out);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

/* ================= fingerprints ================= */
static char* sl_action_fp(cJSON* root, char* err, int ecap) {
    int is_del = sl_jbool(root, "delete", 0);
    const char* case_id = sl_jstr(root, "case_id");
    if (is_del) {
        const char* id = sl_jstr(root, "id");
        sqlite3_stmt* st = NULL;
        int ch = 0;
        if (!id[0]) return sl_fail("BAD_REQUEST", "删除指纹需要 id", err, ecap);
        DbLock();
        if (S.prepare_v2(g_db, "DELETE FROM sigloc_fingerprints WHERE id=? AND (?='' OR case_id=?)", -1, &st, NULL) == SQLITE_OK) {
            sl_bind(st, 1, id); sl_bind(st, 2, case_id); sl_bind(st, 3, case_id);
            if (S.step(st) == SQLITE_DONE) ch = 1;
            S.finalize(st);
        }
        DbUnlock();
        if (ch) Audit("api", "SIGLOC_FP_DEL", "sigloc", id, "fingerprint deleted");
        {
            cJSON* resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", ch);
            cJSON_AddStringToObject(resp, "id", id);
            cJSON_AddBoolToObject(resp, "deleted", ch);
            {
                char* js = cJSON_PrintUnformatted(resp);
                cJSON_Delete(resp);
                return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
            }
        }
    }
    {
        SlScan tmp;
        cJSON* sigs;
        cJSON* so;
        char* sjs;
        char id[64], now[32], xb[40], yb[40];
        sqlite3_stmt* st = NULL;
        int ok = 0;
        double x, y;
        if (!case_id[0]) return sl_fail("BAD_REQUEST", "缺少 case_id", err, ecap);
        if (!cJSON_GetObjectItemCaseSensitive(root, "x") || !cJSON_GetObjectItemCaseSensitive(root, "y"))
            return sl_fail("BAD_REQUEST", "缺少指纹坐标 x/y", err, ecap);
        x = sl_jnum(root, "x", 0.0);
        y = sl_jnum(root, "y", 0.0);
        memset(&tmp, 0, sizeof(tmp));
        sl_parse_sig_array(&tmp, cJSON_GetObjectItemCaseSensitive(root, "wifi"), "wifi");
        sl_parse_sig_array(&tmp, cJSON_GetObjectItemCaseSensitive(root, "ble"), "ble");
        sl_parse_sig_array(&tmp, cJSON_GetObjectItemCaseSensitive(root, "nearlink"), "nearlink");
        sl_parse_sig_array(&tmp, cJSON_GetObjectItemCaseSensitive(root, "signals"), "auto");
        if (tmp.nsig <= 0) return sl_fail("BAD_REQUEST", "指纹至少需要一个无线信号（wifi/ble/nearlink/signals）", err, ecap);
        sigs = cJSON_CreateArray();
        {
            int i;
            for (i = 0; i < tmp.nsig; i++) {
                so = cJSON_CreateObject();
                cJSON_AddStringToObject(so, "kind", tmp.sig[i].kind);
                cJSON_AddStringToObject(so, "bssid", tmp.sig[i].id);
                cJSON_AddStringToObject(so, "name", tmp.sig[i].name);
                cJSON_AddNumberToObject(so, "rssi", tmp.sig[i].rssi);
                cJSON_AddItemToArray(sigs, so);
            }
        }
        sjs = cJSON_PrintUnformatted(sigs);
        cJSON_Delete(sigs);
        NewId("sf", id, (int)sizeof(id));
        NowStr(now, (int)sizeof(now));
        snprintf(xb, sizeof(xb), "%.2f", x);
        snprintf(yb, sizeof(yb), "%.2f", y);
        DbLock();
        if (S.prepare_v2(g_db, "INSERT INTO sigloc_fingerprints(id,case_id,x,y,floor,signals,note,created_at) VALUES(?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
            sl_bind(st, 1, id); sl_bind(st, 2, case_id); sl_bind(st, 3, xb); sl_bind(st, 4, yb);
            sl_bind(st, 5, sl_jstr(root, "floor")); sl_bind(st, 6, sjs ? sjs : "[]");
            sl_bind(st, 7, sl_jstr(root, "note")); sl_bind(st, 8, now);
            if (S.step(st) == SQLITE_DONE) ok = 1;
            S.finalize(st);
        }
        DbUnlock();
        free(sjs);
        if (!ok) return sl_fail("DB_ERROR", "指纹保存失败", err, ecap);
        Audit("api", "SIGLOC_FP_ADD", "sigloc", id, "fingerprint saved");
        {
            cJSON* resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddStringToObject(resp, "id", id);
            cJSON_AddNumberToObject(resp, "normalized_signals", tmp.nsig);
            {
                char* js = cJSON_PrintUnformatted(resp);
                cJSON_Delete(resp);
                return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
            }
        }
    }
}

static char* sl_action_fps(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    SlFp* fps = (SlFp*)calloc(200, sizeof(SlFp));
    int n, i;
    cJSON* resp = cJSON_CreateObject();
    cJSON* res = cJSON_CreateArray();
    if (!fps) return sl_fail("NOMEM", "内存不足", err, ecap);
    n = sl_load_fingerprints(case_id, fps, 200);
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON* arr = cJSON_CreateArray();
        int j;
        cJSON_AddStringToObject(o, "id", fps[i].id);
        cJSON_AddNumberToObject(o, "x", fps[i].x);
        cJSON_AddNumberToObject(o, "y", fps[i].y);
        cJSON_AddStringToObject(o, "floor", fps[i].floor);
        for (j = 0; j < fps[i].nsig; j++) {
            cJSON* so = cJSON_CreateObject();
            cJSON_AddStringToObject(so, "kind", fps[i].sig[j].kind);
            cJSON_AddStringToObject(so, "bssid", fps[i].sig[j].id);
            cJSON_AddStringToObject(so, "name", fps[i].sig[j].name);
            cJSON_AddNumberToObject(so, "rssi", fps[i].sig[j].rssi);
            cJSON_AddItemToArray(arr, so);
        }
        cJSON_AddItemToObject(o, "signals", arr);
        cJSON_AddItemToArray(res, o);
    }
    free(fps);
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", n);
    cJSON_AddItemToObject(resp, "fingerprints", res);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

/* ================= barriers（墙体/障碍衰减） ================= */
static int sl_load_barriers(const char* case_id, SlBarrier* out, int cap) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!g_db) return 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,x1,y1,x2,y2,loss_db,note FROM sigloc_barriers WHERE case_id=? ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
        sl_bind(st, 1, case_id ? case_id : "");
        while (S.step(st) == SQLITE_ROW && n < cap) {
            SlBarrier* b = &out[n];
            memset(b, 0, sizeof(*b));
            sl_trim_copy(b->id, (int)sizeof(b->id), sl_col(st, 0));
            b->x1 = atof(sl_col(st, 1));
            b->y1 = atof(sl_col(st, 2));
            b->x2 = atof(sl_col(st, 3));
            b->y2 = atof(sl_col(st, 4));
            b->loss = atof(sl_col(st, 5));
            if (b->loss < 0.5) b->loss = 0.5;
            if (b->loss > 40.0) b->loss = 40.0;
            sl_trim_copy(b->note, (int)sizeof(b->note), sl_col(st, 6));
            if (hypot(b->x2 - b->x1, b->y2 - b->y1) > 0.05) n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}

static char* sl_action_barrier(cJSON* root, char* err, int ecap) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "barriers");
    cJSON* single = root;
    int multi = (arr && cJSON_IsArray(arr)) ? 1 : 0;
    int total = multi ? cJSON_GetArraySize(arr) : 1;
    int saved = 0, deleted = 0, skipped = 0, i;
    for (i = 0; i < total; i++) {
        cJSON* it = multi ? cJSON_GetArrayItem(arr, i) : single;
        const char* case_id;
        const char* note;
        char id[64], now[32];
        sqlite3_stmt* st = NULL;
        int is_del, ok = 0;
        if (!it || !cJSON_IsObject(it)) { skipped++; continue; }
        case_id = sl_jstr(it, "case_id");
        if (!case_id[0]) case_id = sl_jstr(root, "case_id");
        is_del = sl_jbool(it, "delete", 0);
        if (!case_id[0]) { skipped++; continue; }
        if (is_del) {
            const char* did = sl_jstr(it, "id");
            DbLock();
            if (did[0]) {
                if (S.prepare_v2(g_db, "DELETE FROM sigloc_barriers WHERE case_id=? AND id=?", -1, &st, NULL) == SQLITE_OK) {
                    sl_bind(st, 1, case_id); sl_bind(st, 2, did);
                    if (S.step(st) == SQLITE_DONE) { deleted++; ok = 1; }
                    S.finalize(st);
                }
            } else {
                if (S.prepare_v2(g_db, "DELETE FROM sigloc_barriers WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
                    sl_bind(st, 1, case_id);
                    if (S.step(st) == SQLITE_DONE) { deleted++; ok = 1; }
                    S.finalize(st);
                }
            }
            DbUnlock();
            if (ok) Audit("api", "SIGLOC_BARRIER_DEL", "sigloc", did[0] ? did : case_id, "barrier deleted");
            continue;
        }
        if (!cJSON_GetObjectItemCaseSensitive(it, "x1") || !cJSON_GetObjectItemCaseSensitive(it, "y1") ||
            !cJSON_GetObjectItemCaseSensitive(it, "x2") || !cJSON_GetObjectItemCaseSensitive(it, "y2")) { skipped++; continue; }
        {
            double x1 = sl_jnum(it, "x1", 0.0), y1 = sl_jnum(it, "y1", 0.0);
            double x2 = sl_jnum(it, "x2", 0.0), y2 = sl_jnum(it, "y2", 0.0);
            double loss = sl_jnum(it, "loss_db", sl_jnum(it, "loss", 6.0));
            if (hypot(x2 - x1, y2 - y1) < 0.05) { skipped++; continue; }
            if (loss < 0.5) loss = 0.5;
            if (loss > 40.0) loss = 40.0;
            sl_trim_copy(id, (int)sizeof(id), sl_jstr(it, "id"));
            if (!id[0]) NewId("sb", id, (int)sizeof(id));
            note = sl_jstr(it, "note");
            NowStr(now, (int)sizeof(now));
            DbLock();
            if (S.prepare_v2(g_db, "INSERT INTO sigloc_barriers(case_id,id,x1,y1,x2,y2,loss_db,note,updated_at) VALUES(?,?,?,?,?,?,?,?,?) ON CONFLICT(case_id,id) DO UPDATE SET x1=excluded.x1,y1=excluded.y1,x2=excluded.x2,y2=excluded.y2,loss_db=excluded.loss_db,note=excluded.note,updated_at=excluded.updated_at", -1, &st, NULL) == SQLITE_OK) {
                char b1[40], b2[40], b3[40], b4[40], bl[40];
                snprintf(b1, sizeof(b1), "%.2f", x1); snprintf(b2, sizeof(b2), "%.2f", y1);
                snprintf(b3, sizeof(b3), "%.2f", x2); snprintf(b4, sizeof(b4), "%.2f", y2);
                snprintf(bl, sizeof(bl), "%.2f", loss);
                sl_bind(st, 1, case_id); sl_bind(st, 2, id); sl_bind(st, 3, b1); sl_bind(st, 4, b2);
                sl_bind(st, 5, b3); sl_bind(st, 6, b4); sl_bind(st, 7, bl); sl_bind(st, 8, note); sl_bind(st, 9, now);
                if (S.step(st) == SQLITE_DONE) { saved++; ok = 1; }
                S.finalize(st);
            }
            DbUnlock();
            if (ok) Audit("api", "SIGLOC_BARRIER", "sigloc", id, "barrier saved");
        }
    }
    {
        cJSON* resp = cJSON_CreateObject();
        char* js;
        cJSON_AddBoolToObject(resp, "ok", (saved + deleted) > 0 ? 1 : 0);
        cJSON_AddNumberToObject(resp, "saved", saved);
        cJSON_AddNumberToObject(resp, "deleted", deleted);
        cJSON_AddNumberToObject(resp, "skipped", skipped);
        js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

static char* sl_action_barriers(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    SlBarrier arr[SL_MAX_BARRIERS];
    int n = sl_load_barriers(case_id, arr, SL_MAX_BARRIERS), i;
    cJSON* resp = cJSON_CreateObject();
    cJSON* out = cJSON_CreateArray();
    for (i = 0; i < n; i++) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "id", arr[i].id);
        cJSON_AddNumberToObject(o, "x1", arr[i].x1);
        cJSON_AddNumberToObject(o, "y1", arr[i].y1);
        cJSON_AddNumberToObject(o, "x2", arr[i].x2);
        cJSON_AddNumberToObject(o, "y2", arr[i].y2);
        cJSON_AddNumberToObject(o, "loss_db", arr[i].loss);
        cJSON_AddStringToObject(o, "note", arr[i].note);
        cJSON_AddItemToArray(out, o);
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", n);
    cJSON_AddItemToObject(resp, "barriers", out);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

/* ================= 数学求解 ================= */
static double sl_dist_from_rssi(double rssi, double tx, double pn) {
    double d;
    if (pn < 1.2) pn = 2.2;
    d = pow(10.0, (tx - rssi) / (10.0 * pn));
    if (d < 0.3) d = 0.3;
    if (d > 600.0) d = 600.0;
    return d;
}

/* 锚点自校准：rssi = tx - 10*n*log10(d) 最小二乘（返回是否成功） */
static void sl_calibrate(const SlScan* scans, int ns, const SlAnchor* anchors, int na,
                         double* out_n, double* out_tx, int* out_pairs, double* out_rms) {
    double sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
    int pairs = 0, i, j, k;
    *out_pairs = 0; *out_rms = 0.0;
    for (i = 0; i < ns; i++) {
        const SlScan* sc = &scans[i];
        if (!sc->has_station) continue;
        for (j = 0; j < sc->nsig; j++) {
            for (k = 0; k < na; k++) {
                double d, lx;
                if (_stricmp(anchors[k].kind, sc->sig[j].kind) || _stricmp(anchors[k].bssid, sc->sig[j].id)) continue;
                d = hypot(sc->sx - anchors[k].x, sc->sy - anchors[k].y);
                if (d < 0.4) continue;
                lx = log10(d);
                sx += lx; sy += sc->sig[j].rssi; sxx += lx * lx; sxy += lx * sc->sig[j].rssi;
                pairs++;
                break;
            }
        }
    }
    *out_pairs = pairs;
    if (pairs >= 4) {
        double mx = sx / pairs, my = sy / pairs;
        double var = sxx - pairs * mx * mx;
        double cov = sxy - pairs * mx * my;
        if (var > 0.02) {
            double slope = cov / var;
            double nn = -slope / 10.0;
            double tx = my - slope * mx;
            double rms = 0.0;
            if (nn < 1.5) nn = 1.5;
            if (nn > 4.5) nn = 4.5;
            if (tx > -30.0) tx = -30.0;
            if (tx < -95.0) tx = -95.0;
            /* 残差 */
            for (i = 0; i < ns; i++) {
                const SlScan* sc = &scans[i];
                if (!sc->has_station) continue;
                for (j = 0; j < sc->nsig; j++) {
                    for (k = 0; k < na; k++) {
                        double d, pred, e;
                        if (_stricmp(anchors[k].kind, sc->sig[j].kind) || _stricmp(anchors[k].bssid, sc->sig[j].id)) continue;
                        d = hypot(sc->sx - anchors[k].x, sc->sy - anchors[k].y);
                        if (d < 0.4) break;
                        pred = tx - 10.0 * nn * log10(d);
                        e = pred - sc->sig[j].rssi;
                        rms += e * e;
                        break;
                    }
                }
            }
            if (pairs > 0) rms = sqrt(rms / pairs);
            *out_n = nn; *out_tx = tx; *out_rms = rms;
            return;
        }
    }
    *out_n = 2.2; *out_tx = -59.0;
}

static double sl_huber_w(double res, double delta);

/* 多站求解：obs 已含 x/y/rssi/dist/w。返回 1 成功 */
static int sl_solve_stations(const SlObs* obs, int n, int mode2,
                             double* ox, double* oy, double* orms, double* orad,
                             SlCand* cands, int* ncand, int* ambiguous) {
    int i, iter;
    *ncand = 0; *ambiguous = 0;
    if (n < 2) return 0;
    if (n == 2) {
        double dx = obs[1].x - obs[0].x, dy = obs[1].y - obs[0].y;
        double D = hypot(dx, dy);
        double d1 = obs[0].dist, d2 = obs[1].dist;
        double a, h2, h, bx, by, px, py, cx0, cy0, cx1, cy1, res0, res1;
        if (D < 0.05) return 0;
        a = (d1 * d1 - d2 * d2 + D * D) / (2.0 * D);
        h2 = d1 * d1 - a * a;
        bx = obs[0].x + a * dx / D;
        by = obs[0].y + a * dy / D;
        if (h2 < 0.0) h2 = 0.0;
        h = sqrt(h2);
        px = -dy / D;
        py = dx / D;
        cx0 = bx + h * px; cy0 = by + h * py;
        cx1 = bx - h * px; cy1 = by - h * py;
        res0 = 0; res1 = 0;
        for (i = 0; i < n; i++) {
            double r0 = hypot(cx0 - obs[i].x, cy0 - obs[i].y) - obs[i].dist;
            double r1 = hypot(cx1 - obs[i].x, cy1 - obs[i].y) - obs[i].dist;
            res0 += obs[i].w * r0 * r0;
            res1 += obs[i].w * r1 * r1;
        }
        {
            double sw = obs[0].w + obs[1].w;
            res0 = sqrt(res0 / sw);
            res1 = sqrt(res1 / sw);
        }
        memset(&cands[0], 0, sizeof(cands[0]));
        cands[0].x = cx0; cands[0].y = cy0; cands[0].residual = res0; cands[0].valid = 1;
        sl_trim_copy(cands[0].note, (int)sizeof(cands[0].note), "station_circle_intersection");
        *ncand = 1;
        if (h > 0.35) {
            memset(&cands[1], 0, sizeof(cands[1]));
            cands[1].x = cx1; cands[1].y = cy1; cands[1].residual = res1; cands[1].valid = 1;
            sl_trim_copy(cands[1].note, (int)sizeof(cands[1].note), "station_circle_intersection_mirror");
            *ncand = 2;
            *ambiguous = 1;
        }
        if (res1 < res0) { cands[0].x = cx1; cands[0].y = cy1; cands[0].residual = res1; }
        *ox = cands[0].x; *oy = cands[0].y; *orms = cands[0].residual;
        *orad = 2.5 + 0.15 * D + (h > 0.35 ? 2.0 : 0.0);
        (void)mode2;
        return 1;
    }
    /* >=3: Gauss-Newton 加权最小二乘 */
    {
        double wx = 0.0, wy = 0.0, sw = 0.0;
        double x, y, lam;
        for (i = 0; i < n; i++) { wx += obs[i].w * obs[i].x; wy += obs[i].w * obs[i].y; sw += obs[i].w; }
        if (sw <= 0) return 0;
        x = wx / sw; y = wy / sw;
        lam = 1e-3;
        for (iter = 0; iter < 60; iter++) {
            double a11 = 0, a12 = 0, a22 = 0, b1 = 0, b2 = 0, det, dx, dy;
            for (i = 0; i < n; i++) {
                double rx = x - obs[i].x, ry = y - obs[i].y;
                double r = hypot(rx, ry);
                double res, ux, uy, w;
                if (r < 1e-3) r = 1e-3;
                res = r - obs[i].dist;
                ux = rx / r; uy = ry / r;
                w = obs[i].w * sl_huber_w(res, 2.0);
                a11 += w * ux * ux; a12 += w * ux * uy; a22 += w * uy * uy;
                b1 += w * ux * res; b2 += w * uy * res;
            }
            a11 += lam * (a11 + 1.0); a22 += lam * (a22 + 1.0);
            det = a11 * a22 - a12 * a12;
            if (fabs(det) < 1e-12) break;
            dx = -(a22 * b1 - a12 * b2) / det;
            dy = -(-a12 * b1 + a11 * b2) / det;
            {
                double step = hypot(dx, dy);
                if (step > 30.0) { dx *= 30.0 / step; dy *= 30.0 / step; }
                x += dx; y += dy;
                if (step < 1e-4) break;
            }
        }
        {
            double rsum = 0.0, sw2 = 0.0, a11 = 0, a12 = 0, a22 = 0, det, cov;
            for (i = 0; i < n; i++) {
                double rx = x - obs[i].x, ry = y - obs[i].y;
                double r = hypot(rx, ry); if (r < 1e-3) r = 1e-3;
                rsum += obs[i].w * (r - obs[i].dist) * (r - obs[i].dist);
                sw2 += obs[i].w;
                a11 += obs[i].w * rx / r * rx / r;
                a12 += obs[i].w * rx / r * ry / r;
                a22 += obs[i].w * ry / r * ry / r;
            }
            *orms = sw2 > 0 ? sqrt(rsum / sw2) : 0.0;
            det = a11 * a22 - a12 * a12;
            if (fabs(det) < 1e-9) cov = 25.0;
            else cov = (a22 + a11) / det;
            if (cov < 0) cov = 25.0;
            *orad = sqrt(cov) * 1.3;
            if (*orad < 1.5) *orad = 1.5;
            if (*orad > 200.0) *orad = 200.0;
        }
        memset(&cands[0], 0, sizeof(cands[0]));
        cands[0].x = x; cands[0].y = y; cands[0].residual = *orms; cands[0].valid = 1;
        sl_trim_copy(cands[0].note, (int)sizeof(cands[0].note), "station_wls");
        *ncand = 1;
        *ox = x; *oy = y;
        return 1;
    }
}

static double sl_clamp(double v, double a, double b) { return v < a ? a : (v > b ? b : v); }

/* Huber 权重（残差单位：米；超过 delta 后线性降权） */
static double sl_huber_w(double res, double delta) {
    double a = fabs(res);
    if (a <= delta) return 1.0;
    return delta / a;
}

/* 线段严格相交判断（用于台站→候选位置连线是否穿过墙体/障碍） */
static int sl_seg_cross(double ax, double ay, double bx, double by, double cx, double cy, double dx, double dy) {
    double d1 = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    double d2 = (bx - ax) * (dy - ay) - (by - ay) * (dx - ax);
    double d3 = (dx - cx) * (ay - cy) - (dy - cy) * (ax - cx);
    double d4 = (dx - cx) * (by - cy) - (dy - cy) * (bx - cx);
    return (((d1 > 1e-9 && d2 < -1e-9) || (d1 < -1e-9 && d2 > 1e-9)) &&
            ((d3 > 1e-9 && d4 < -1e-9) || (d3 < -1e-9 && d4 > 1e-9)));
}

static double sl_barrier_loss(const SlBarrier* bs, int nb, double ax, double ay, double bx, double by, int* crossings) {
    double loss = 0.0;
    int i, c = 0;
    for (i = 0; i < nb; i++) {
        if (sl_seg_cross(ax, ay, bx, by, bs[i].x1, bs[i].y1, bs[i].x2, bs[i].y2)) { loss += bs[i].loss; c++; }
    }
    if (crossings) *crossings = c;
    return loss;
}

/* 穿墙补偿：按台站→目标当前估计的连线穿墙衰减修正 RSSI→距离，返回穿墙总次数 */
static int sl_apply_walls(SlObs* obs, int n, double tx, double pn, const SlBarrier* bs, int nb, double tgtx, double tgty, double* out_loss_db) {
    int i, total_cross = 0;
    double total_loss = 0.0;
    if (!bs || nb <= 0) return 0;
    for (i = 0; i < n; i++) {
        int c = 0;
        double loss;
        if (obs[i].excluded) continue;
        if (obs[i].source == 1) { obs[i].wall_loss_db = 0.0; continue; }
        loss = sl_barrier_loss(bs, nb, obs[i].x, obs[i].y, tgtx, tgty, &c);
        obs[i].wall_loss_db = loss;
        if (loss > 0.0) {
            double eff = obs[i].rssi + loss;
            double d = sl_dist_from_rssi(eff, tx, pn);
            double lo = sl_dist_from_rssi(eff + 4.0, tx, pn);
            double hi = sl_dist_from_rssi(eff - 4.0, tx, pn);
            double sd = (hi - lo) / 2.0 / sqrt((double)(obs[i].samples > 1 ? obs[i].samples : 1));
            if (sd < 0.45) sd = 0.45;
            obs[i].dist = d; obs[i].sd = sd; obs[i].w = 1.0 / (sd * sd);
            total_cross += c; total_loss += loss;
        }
    }
    if (out_loss_db) *out_loss_db = total_loss;
    return total_cross;
}

typedef struct {
    double tx, pn;
    const SlObs* obs; int nobs;
    const SlBarrier* bs; int nb;
    const SlEst* fp; const SlEst* life; const SlEst* gnss;
    int has_prior; double px, py, prior_sigma;
    double x0, y0, rad0;
    int ncand; double candx[4], candy[4];
} SlGridIn;

typedef struct {
    int ok, multimodal, points, prior_used;
    double x, y, sigma, radius, ess, conf, best_prob, step;
    double candp[4];
} SlGridOut;

/* 网格贝叶斯融合 + 不确定度传播 + 运动先验（连续跟踪） */
static void sl_grid_fuse(const SlGridIn* in, SlGridOut* out) {
    double R, step, maxlw = -1e300, sw = 0.0, sx = 0.0, sy = 0.0;
    double *lws = NULL;
    int n, ix, iy, i, npts;
    memset(out, 0, sizeof(*out));
    R = in->rad0 * 1.8 + 4.0;
    if (R < 7.0) R = 7.0;
    if (R > 30.0) R = 30.0;
    n = (int)ceil(2.0 * R / 0.5);
    if (n > 120) n = 120;
    if (n < 40) n = 40;
    step = 2.0 * R / (double)n;
    npts = (n + 1) * (n + 1);
    lws = (double*)malloc(sizeof(double) * (size_t)npts);
    if (!lws) return;
    for (iy = 0; iy <= n; iy++) {
        for (ix = 0; ix <= n; ix++) {
            double px = in->x0 - R + ix * step, py = in->y0 - R + iy * step;
            double lw = 0.0;
            for (i = 0; i < in->nobs; i++) {
                const SlObs* o = &in->obs[i];
                double dx, dy, d, z;
                if (o->excluded) continue;
                dx = px - o->x; dy = py - o->y; d = hypot(dx, dy);
                if (d < 0.3) d = 0.3;
                if (o->source == 1) {
                    double sig = o->sd > 0.3 ? o->sd : 1.5;
                    z = (d - o->dist) / sig;
                } else {
                    double loss = (in->nb > 0) ? sl_barrier_loss(in->bs, in->nb, o->x, o->y, px, py, NULL) : 0.0;
                    double pr = in->tx - 10.0 * in->pn * log10(d) - loss;
                    double sigdb = sl_clamp(4.2 / sqrt((double)(o->samples > 0 ? o->samples : 1)), 2.2, 5.0);
                    z = (pr - o->rssi) / sigdb;
                }
                lw -= 0.5 * z * z;
            }
            if (in->fp && in->fp->valid) {
                double sig = fmax(1.5, in->fp->radius);
                double z = hypot(px - in->fp->x, py - in->fp->y) / sig;
                lw -= 0.5 * z * z;
            }
            if (in->life && in->life->valid) {
                double sig = fmax(1.5, in->life->radius);
                double z = hypot(px - in->life->x, py - in->life->y) / sig;
                lw -= 0.5 * z * z;
            }
            if (in->gnss && in->gnss->valid) {
                double sig = fmax(2.0, in->gnss->radius);
                double z = hypot(px - in->gnss->x, py - in->gnss->y) / sig;
                lw -= 0.5 * z * z;
            }
            if (in->has_prior) {
                double sig = fmax(2.0, in->prior_sigma);
                double z = hypot(px - in->px, py - in->py) / sig;
                lw -= 0.5 * z * z;
            }
            lws[iy * (n + 1) + ix] = lw;
            if (lw > maxlw) maxlw = lw;
        }
    }
    for (iy = 0; iy <= n; iy++) {
        for (ix = 0; ix <= n; ix++) {
            double px = in->x0 - R + ix * step, py = in->y0 - R + iy * step;
            double w = exp(lws[iy * (n + 1) + ix] - maxlw);
            sw += w; sx += w * px; sy += w * py;
            lws[iy * (n + 1) + ix] = w;
        }
    }
    if (sw <= 0.0) { free(lws); return; }
    {
        double mx = sx / sw, my = sy / sw, vx = 0.0, vy = 0.0, sw2 = 0.0;
        int k;
        for (iy = 0; iy <= n; iy++) {
            for (ix = 0; ix <= n; ix++) {
                double px = in->x0 - R + ix * step, py = in->y0 - R + iy * step;
                double w = lws[iy * (n + 1) + ix];
                vx += w * (px - mx) * (px - mx);
                vy += w * (py - my) * (py - my);
                sw2 += w * w;
            }
        }
        out->ok = 1;
        out->prior_used = in->has_prior ? 1 : 0;
        out->points = npts;
        out->step = step;
        out->x = mx; out->y = my;
        out->sigma = sqrt((vx + vy) / sw);
        out->radius = sl_clamp(2.0 * out->sigma, 1.2, 400.0);
        out->ess = sw2 > 0 ? (sw * sw) / sw2 : 0.0;
        out->best_prob = 0.0;
        out->multimodal = 0;
        for (k = 0; k < in->ncand && k < 4; k++) {
            double cw = 0.0;
            for (iy = 0; iy <= n; iy++) {
                for (ix = 0; ix <= n; ix++) {
                    double px = in->x0 - R + ix * step, py = in->y0 - R + iy * step;
                    if (hypot(px - in->candx[k], py - in->candy[k]) <= 3.0) cw += lws[iy * (n + 1) + ix];
                }
            }
            out->candp[k] = cw / sw;
            if (out->candp[k] > out->best_prob) out->best_prob = out->candp[k];
        }
        {
            int active = 0;
            for (k = 0; k < in->ncand && k < 4; k++) if (out->candp[k] >= 0.12) active++;
            if (active >= 2) out->multimodal = 1;
        }
        out->conf = 0.95 / (1.0 + out->radius / 8.0);
        if (out->ess < 12.0) out->conf *= 0.85;
        if (out->multimodal) out->conf *= 0.7;
        out->conf = sl_clamp(out->conf, 0.05, 0.98);
    }
    free(lws);
}


static cJSON* sl_parse_json_loose(const char* s) {
    const char* a;
    const char* b;
    char* tmp;
    cJSON* j;
    size_t n;
    if (!s) return NULL;
    a = strchr(s, '{');
    b = strrchr(s, '}');
    if (!a || !b || b < a) return NULL;
    n = (size_t)(b - a + 1);
    tmp = (char*)malloc(n + 1);
    if (!tmp) return NULL;
    memcpy(tmp, a, n); tmp[n] = 0;
    j = cJSON_Parse(tmp);
    free(tmp);
    return j;
}

/* ================= action=solve ================= */
typedef struct {
    char kind[12], id[96];
    int stations;
    double mean_rssi, std_db, score;
    char reason[160];
} SlTargetCand;

static char* sl_action_solve(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    char caseBuf[128] = ""; /* 承载从已加载采集回填的 case_id，避免指向局部变量悬空 */
    SlScan scans[SL_MAX_SCANS];
    int ns = 0, i, j, k;
    memset(scans, 0, sizeof(scans));
    const char* in_scan_id = sl_jstr(root, "scan_id");
    cJSON* scan_ids = cJSON_GetObjectItemCaseSensitive(root, "scan_ids");
    cJSON* in_scans = cJSON_GetObjectItemCaseSensitive(root, "scans");
    cJSON* single_scan = cJSON_GetObjectItemCaseSensitive(root, "scan");
    int use_llm = sl_jbool(root, "use_llm", 1);
    char tk[12] = "", tid[96] = "";
    int target_auto = 0;
    int include_siblings = sl_jbool(root, "include_siblings", 1);
    SlAnchor anchors[128];
    int na;
    SlFp* fps;
    int nfp;
    double def_tx = sl_jnum(root, "tx_power", -59.0);
    double def_pn = sl_jnum(root, "path_n", 2.2);
    if (def_tx > -20 || def_tx < -110) def_tx = -59.0;
    if (def_pn < 1.3 || def_pn > 4.5) def_pn = 2.2;
    double lat0 = 0.0, lng0 = 0.0;
    int has_origin = 0, manual_station = 0, ref_found = 0;
    double ref_lat = 0.0, ref_lng = 0.0;
    int grid_on = sl_jbool(root, "grid", 1);
    SlBarrier barriers[SL_MAX_BARRIERS];
    int nbar = 0;
    SlTargetCand tc[8];
    int ntc = 0;

    cJSON_Delete(NULL);
    /* 输入采集 */
    if (in_scans && cJSON_IsArray(in_scans)) {
        int n = cJSON_GetArraySize(in_scans);
        for (i = 0; i < n && ns < SL_MAX_SCANS; i++) {
            cJSON* it = cJSON_GetArrayItem(in_scans, i);
            SlScan s;
            sl_parse_scan_obj(it, &s);
            if (!s.case_id[0] && case_id[0]) sl_trim_copy(s.case_id, (int)sizeof(s.case_id), case_id);
            if (s.nsig > 0 || s.has_station || s.has_gnss || (s.life_json[0] && strcmp(s.life_json, "[]"))) scans[ns++] = s;
        }
    } else if (single_scan && cJSON_IsObject(single_scan)) {
        SlScan s;
        sl_parse_scan_obj(single_scan, &s);
        if (!s.case_id[0] && case_id[0]) sl_trim_copy(s.case_id, (int)sizeof(s.case_id), case_id);
        if (s.nsig > 0 || s.has_station || s.has_gnss || (s.life_json[0] && strcmp(s.life_json, "[]"))) scans[ns++] = s;
    } else if (scan_ids && cJSON_IsArray(scan_ids)) {
        int n = cJSON_GetArraySize(scan_ids);
        for (i = 0; i < n && ns < SL_MAX_SCANS; i++) {
            cJSON* it = cJSON_GetArrayItem(scan_ids, i);
            SlScan s;
            if (it && cJSON_IsString(it) && sl_load_scan(it->valuestring, &s)) {
                if (!case_id[0]) { sl_trim_copy(caseBuf, (int)sizeof(caseBuf), s.case_id); case_id = caseBuf; }
                scans[ns++] = s;
            }
        }
    } else if (in_scan_id[0]) {
        SlScan s;
        if (!sl_load_scan(in_scan_id, &s)) return sl_fail("NOT_FOUND", "找不到指定的 scan_id", err, ecap);
        if (!case_id[0]) { sl_trim_copy(caseBuf, (int)sizeof(caseBuf), s.case_id); case_id = caseBuf; }
        scans[ns++] = s;
    }
    /* 仅给 case_id：自动载入该案最近采集 */
    if (ns <= 0 && case_id[0]) {
        sqlite3_stmt* st0 = NULL;
        char sql0[512];
        snprintf(sql0, sizeof(sql0), "SELECT id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,created_at,ts,alt,target_alt,life FROM sigloc_scans WHERE case_id=? ORDER BY created_at DESC, id DESC LIMIT 24");
        DbLock();
        if (S.prepare_v2(g_db, sql0, -1, &st0, NULL) == SQLITE_OK) {
            sl_bind(st0, 1, case_id);
            while (S.step(st0) == SQLITE_ROW && ns < SL_MAX_SCANS) {
                SlScan s0;
                int dupd = 0, di;
                sl_row_to_scan(st0, &s0);
                for (di = 0; di < ns; di++) if (!strcmp(scans[di].id, s0.id)) { dupd = 1; break; }
                if (!dupd && (s0.nsig > 0 || s0.has_station || s0.has_gnss || (s0.life_json[0] && strcmp(s0.life_json, "[]")))) scans[ns++] = s0;
            }
            S.finalize(st0);
        }
        DbUnlock();
    }
    /* 同案件近期兄弟采集（支持两台闻简交叉定位：同目标同时段自动合入） */
    if (include_siblings && case_id[0] && ns > 0) {
        sqlite3_stmt* st = NULL;
        char sql[512];
        snprintf(sql, sizeof(sql), "SELECT id,case_id,device_id,device_name,station_x,station_y,station_floor,lat,lng,gnss_acc,wifi,ble,nearlink,target_kind,target_id,role,created_at,ts,alt,target_alt,life FROM sigloc_scans WHERE case_id=? ORDER BY created_at DESC, id DESC LIMIT 24");
        DbLock();
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            sl_bind(st, 1, case_id);
            while (S.step(st) == SQLITE_ROW && ns < SL_MAX_SCANS) {
                SlScan s;
                int dup = 0;
                sl_row_to_scan(st, &s);
                for (i = 0; i < ns; i++) if (!strcmp(scans[i].id, s.id)) { dup = 1; break; }
                if (dup || !s.created_at[0]) continue;
                /* 时间窗：优先使用采集 ts（±10 分钟，实现两台闻简先后上报也能交叉合入）；无 ts 时退回分钟前缀 */
                {
                    long long tb = atoll(scans[0].ts), ts2 = atoll(s.ts);
                    if (tb > 0 && ts2 > 0) {
                        long long diff = ts2 - tb;
                        if (diff < 0) diff = -diff;
                        if (diff > 600) continue;
                    } else {
                        const char* base_t = scans[0].created_at;
                        if (base_t[0] && s.created_at[0] && strncmp(base_t, s.created_at, 15) != 0) continue;
                    }
                }
                scans[ns++] = s;
            }
            S.finalize(st);
        }
        DbUnlock();
    }
    if (ns <= 0) {
        cJSON* ra0 = cJSON_GetObjectItemCaseSensitive(root, "ranges");
        if (!ra0) ra0 = cJSON_GetObjectItemCaseSensitive(root, "ranging");
        if (!(ra0 && cJSON_IsArray(ra0) && cJSON_GetArraySize(ra0) > 0))
            return sl_fail("BAD_REQUEST", "缺少采集数据（scan_id/scan_ids/scans/scan/ranges 至少一个）", err, ecap);
    }

    /* 坐标系：显式台站坐标 / GNSS 参考 */
    for (i = 0; i < ns; i++) {
        if (scans[i].has_station) manual_station = 1;
        if (scans[i].has_station && scans[i].has_gnss && !ref_found) {
            ref_found = 1; ref_lat = scans[i].lat; ref_lng = scans[i].lng; has_origin = 1; lat0 = ref_lat; lng0 = ref_lng;
        }
    }
    if (!manual_station) {
        double slat = 0.0, slng = 0.0; int c = 0;
        for (i = 0; i < ns; i++) {
            if (scans[i].has_gnss) { slat += scans[i].lat; slng += scans[i].lng; c++; }
        }
        if (c > 0) { lat0 = slat / c; lng0 = slng / c; has_origin = 1; }
    }
    if (has_origin) {
        for (i = 0; i < ns; i++) {
            if (!scans[i].has_station && scans[i].has_gnss) {
                scans[i].sx = (scans[i].lng - lng0) * SL_EARTH_M_PER_DEG_LNG * cos(lat0 * SL_PI / 180.0);
                scans[i].sy = (scans[i].lat - lat0) * SL_EARTH_M_PER_DEG_LAT;
                scans[i].has_station = 1;
            }
        }
    }

    /* 目标选择 */
    sl_norm_kind(sl_jstr(root, "target_kind"), tk, (int)sizeof(tk));
    sl_trim_copy(tid, (int)sizeof(tid), sl_jstr(root, "target_id"));
    if (!tid[0]) {
        for (i = 0; i < ns; i++) {
            if (scans[i].target_id[0]) { sl_trim_copy(tid, (int)sizeof(tid), scans[i].target_id); if (!tk[0]) sl_norm_kind(scans[i].target_kind, tk, (int)sizeof(tk)); break; }
        }
    }
    /* 历史目标（数据关联）：最近一次同案估计的目标 */
    {
        char hist_k[12] = "", hist_id[96] = "";
        if (case_id[0]) {
            sqlite3_stmt* hst = NULL;
            DbLock();
            if (S.prepare_v2(g_db, "SELECT target_kind,target_id FROM sigloc_estimates WHERE case_id=? AND target_id!='' ORDER BY ts DESC, id DESC LIMIT 1", -1, &hst, NULL) == SQLITE_OK) {
                sl_bind(hst, 1, case_id);
                if (S.step(hst) == SQLITE_ROW) {
                    sl_trim_copy(hist_k, (int)sizeof(hist_k), sl_col(hst, 0));
                    sl_trim_copy(hist_id, (int)sizeof(hist_id), sl_col(hst, 1));
                }
                S.finalize(hst);
            }
            DbUnlock();
        }
        if (!tid[0]) {
            /* 自动选目标：跨台站共现次数 + 信号强度 + 样本稳定性 + 非Wi-Fi偏好 + 历史目标关联 */
            int a2, b2;
            for (i = 0; i < ns; i++) {
                for (j = 0; j < scans[i].nsig; j++) {
                    int dupc = 0, c = 0, m;
                    double sum = 0.0, sum2 = 0.0, mean, stdv, score, bonus = 0.0;
                    char reason[160];
                    for (a2 = 0; a2 < ntc; a2++) {
                        if (!_stricmp(tc[a2].kind, scans[i].sig[j].kind) && !_stricmp(tc[a2].id, scans[i].sig[j].id)) { dupc = 1; break; }
                    }
                    if (dupc) continue;
                    for (m = 0; m < ns; m++) {
                        int idx = sl_sig_find(&scans[m], scans[i].sig[j].kind, scans[i].sig[j].id);
                        if (idx >= 0) { double r = scans[m].sig[idx].rssi; sum += r; sum2 += r * r; c++; }
                    }
                    if (c < 1) continue;
                    mean = sum / c;
                    stdv = c > 1 ? sqrt(fmax(0.0, sum2 / c - mean * mean)) : 0.0;
                    if (strcmp(scans[i].sig[j].kind, "wifi")) bonus += 5.0;
                    if (hist_id[0] && !_stricmp(hist_k, scans[i].sig[j].kind) && !_stricmp(hist_id, scans[i].sig[j].id)) bonus += 20.0;
                    score = c * 100.0 + mean + bonus - stdv * 1.2;
                    snprintf(reason, sizeof(reason), "共现%d次 均值%.1fdB 波动%.1fdB%s%s", c, mean, stdv,
                             (strcmp(scans[i].sig[j].kind, "wifi") ? " BLE/星闪优先" : ""),
                             (bonus >= 20.0 ? " 历史目标关联" : ""));
                    if (ntc < 8) {
                        SlTargetCand* q = &tc[ntc++];
                        memset(q, 0, sizeof(*q));
                        sl_trim_copy(q->kind, (int)sizeof(q->kind), scans[i].sig[j].kind);
                        sl_trim_copy(q->id, (int)sizeof(q->id), scans[i].sig[j].id);
                        q->stations = c; q->mean_rssi = mean; q->std_db = stdv; q->score = score;
                        sl_trim_copy(q->reason, (int)sizeof(q->reason), reason);
                    } else {
                        int worst = 0;
                        for (a2 = 1; a2 < ntc; a2++) if (tc[a2].score < tc[worst].score) worst = a2;
                        if (score > tc[worst].score) {
                            SlTargetCand* q = &tc[worst];
                            memset(q, 0, sizeof(*q));
                            sl_trim_copy(q->kind, (int)sizeof(q->kind), scans[i].sig[j].kind);
                            sl_trim_copy(q->id, (int)sizeof(q->id), scans[i].sig[j].id);
                            q->stations = c; q->mean_rssi = mean; q->std_db = stdv; q->score = score;
                            sl_trim_copy(q->reason, (int)sizeof(q->reason), reason);
                        }
                    }
                }
            }
            for (a2 = 0; a2 < ntc; a2++) for (b2 = a2 + 1; b2 < ntc; b2++) {
                if (tc[b2].score > tc[a2].score) { SlTargetCand tmpc = tc[a2]; tc[a2] = tc[b2]; tc[b2] = tmpc; }
            }
            if (ntc > 0) {
                sl_trim_copy(tk, (int)sizeof(tk), tc[0].kind);
                sl_trim_copy(tid, (int)sizeof(tid), tc[0].id);
                target_auto = 1;
            }
        }
    }
    if (!tid[0]) {
        cJSON* ra0 = cJSON_GetObjectItemCaseSensitive(root, "ranges");
        if (!ra0) ra0 = cJSON_GetObjectItemCaseSensitive(root, "ranging");
        if (ra0 && cJSON_IsArray(ra0) && cJSON_GetArraySize(ra0) > 0) {
            sl_trim_copy(tk, (int)sizeof(tk), "ranging");
            sl_trim_copy(tid, (int)sizeof(tid), "ranging");
        }
    }

    na = case_id[0] ? sl_load_anchors(case_id, anchors, 128) : 0;
    nbar = case_id[0] ? sl_load_barriers(case_id, barriers, SL_MAX_BARRIERS) : 0;
    fps = (SlFp*)calloc(200, sizeof(SlFp));
    nfp = (case_id[0] && fps) ? sl_load_fingerprints(case_id, fps, 200) : 0;

    /* 锚点自校准 */
    {
        double cn = def_pn, ctx = def_tx, crms = 0.0;
        int cpairs = 0;
        int cal_ok = 0;
        if (na > 0) {
            sl_calibrate(scans, ns, anchors, na, &cn, &ctx, &cpairs, &crms);
            if (cpairs >= 4 && crms < 8.0) cal_ok = 1;
        }
        /* 目标专属锚点参数优先 */
        if (tid[0] && sl_kind_valid(tk)) {
            for (i = 0; i < na; i++) {
                if (!_stricmp(anchors[i].kind, tk) && !_stricmp(anchors[i].bssid, tid)) {
                    ctx = anchors[i].tx; cn = anchors[i].pn; cal_ok = 1; cpairs = 0; crms = 0;
                    break;
                }
            }
        }
        /* 显式请求参数可覆盖 */
        if (cJSON_GetObjectItemCaseSensitive(root, "path_n")) { cn = def_pn; }
        if (cJSON_GetObjectItemCaseSensitive(root, "tx_power")) { ctx = def_tx; }

        /* 站点观测 */
        {
            SlObs obs[SL_MAX_SCANS];
            int nobs = 0;
            double sx = 0.0, sy = 0.0, srms = 0.0, srad = 0.0;
            int sok = 0, ncand = 0, amb = 0;
            SlCand cands[4];
            SlEst est_sta, est_fp, est_gnss, est_life;
            SlEst est_all[6];
            int ne = 0;
            memset(&est_sta, 0, sizeof(est_sta)); memset(&est_fp, 0, sizeof(est_fp)); memset(&est_gnss, 0, sizeof(est_gnss)); memset(&est_life, 0, sizeof(est_life));
            int ranging_used = 0, outliers_count = 0, samples_total = 0, wall_crossings = 0;
            double wall_loss_total = 0.0;
            if (tid[0] && sl_kind_valid(tk)) {
                typedef struct { char device_id[96]; char scan_id[64]; double x, y; double rs[SL_MAX_SCANS]; int n; } SlGrp;
                SlGrp grp[SL_MAX_OBS];
                int ng = 0, gi;
                memset(grp, 0, sizeof(grp));
                for (i = 0; i < ns; i++) {
                    int idx;
                    double rssi;
                    if (!scans[i].has_station) continue;
                    idx = sl_sig_find(&scans[i], tk, tid);
                    if (idx < 0) continue;
                    rssi = scans[i].sig[idx].rssi;
                    for (gi = 0; gi < ng; gi++) {
                        if (!_stricmp(grp[gi].device_id, scans[i].device_id) &&
                            hypot(grp[gi].x - scans[i].sx, grp[gi].y - scans[i].sy) <= 1.0) break;
                    }
                    if (gi >= ng) {
                        if (ng >= SL_MAX_OBS) continue;
                        memset(&grp[ng], 0, sizeof(grp[ng]));
                        sl_trim_copy(grp[ng].device_id, (int)sizeof(grp[ng].device_id), scans[i].device_id);
                        sl_trim_copy(grp[ng].scan_id, (int)sizeof(grp[ng].scan_id), scans[i].id);
                        grp[ng].x = scans[i].sx; grp[ng].y = scans[i].sy;
                        gi = ng++;
                    }
                    if (grp[gi].n < SL_MAX_SCANS) grp[gi].rs[grp[gi].n++] = rssi;
                }
                for (gi = 0; gi < ng && nobs < SL_MAX_OBS; gi++) {
                    int m, a, b;
                    double rssi, mean = 0.0, var = 0.0, d, dlo, dhi, sd, w;
                    /* 时域中值滤波：同设备同位置（±1m）多次采样取中值，抗单次离群 */
                    for (a = 0; a < grp[gi].n; a++) for (b = a + 1; b < grp[gi].n; b++) {
                        if (grp[gi].rs[b] < grp[gi].rs[a]) { double t = grp[gi].rs[a]; grp[gi].rs[a] = grp[gi].rs[b]; grp[gi].rs[b] = t; }
                    }
                    if (grp[gi].n <= 0) continue;
                    rssi = (grp[gi].n % 2) ? grp[gi].rs[grp[gi].n / 2] : 0.5 * (grp[gi].rs[grp[gi].n / 2 - 1] + grp[gi].rs[grp[gi].n / 2]);
                    for (m = 0; m < grp[gi].n; m++) mean += grp[gi].rs[m];
                    mean /= grp[gi].n;
                    if (grp[gi].n > 1) {
                        double dev[SL_MAX_SCANS]; int da, db;
                        for (m = 0; m < grp[gi].n; m++) dev[m] = fabs(grp[gi].rs[m] - rssi);
                        for (da = 0; da < grp[gi].n; da++) for (db = da + 1; db < grp[gi].n; db++) if (dev[db] < dev[da]) { double t = dev[da]; dev[da] = dev[db]; dev[db] = t; }
                        var = 1.4826 * dev[grp[gi].n / 2];
                    } else var = 0.0;
                    d = sl_dist_from_rssi(rssi, ctx, cn);
                    dlo = sl_dist_from_rssi(rssi + 4.0, ctx, cn);
                    dhi = sl_dist_from_rssi(rssi - 4.0, ctx, cn);
                    sd = (dhi - dlo) / 2.0 / sqrt((double)grp[gi].n);
                    if (sd < 0.45) sd = 0.45;
                    w = 1.0 / (sd * sd);
                    memset(&obs[nobs], 0, sizeof(obs[0]));
                    obs[nobs].obs_index = nobs;
                    sl_trim_copy(obs[nobs].scan_id, (int)sizeof(obs[nobs].scan_id), grp[gi].scan_id);
                    sl_trim_copy(obs[nobs].device_id, (int)sizeof(obs[nobs].device_id), grp[gi].device_id);
                    obs[nobs].x = grp[gi].x; obs[nobs].y = grp[gi].y; obs[nobs].rssi = rssi; obs[nobs].dist = d;
                    obs[nobs].w = w; obs[nobs].sd = sd; obs[nobs].samples = grp[gi].n; obs[nobs].rssi_std = var;
                    obs[nobs].source = 0; obs[nobs].excluded = 0; obs[nobs].wall_loss_db = 0.0;
                    nobs++;
                }
            }
            /* 硬件测距观测（Wi-Fi RTT 802.11mc / UWB / 星闪测距等），直接提供 distance_m */
            {
                cJSON* ra = cJSON_GetObjectItemCaseSensitive(root, "ranges");
                cJSON* r2 = cJSON_GetObjectItemCaseSensitive(root, "ranging");
                if ((!ra || !cJSON_IsArray(ra)) && r2 && cJSON_IsArray(r2)) ra = r2;
                if (ra && cJSON_IsArray(ra)) {
                    cJSON* ri;
                    cJSON_ArrayForEach(ri, ra) {
                        double rx, ry, rd, rsig;
                        const char* dev;
                        if (!cJSON_IsObject(ri) || nobs >= SL_MAX_OBS) continue;
                        if (!cJSON_GetObjectItemCaseSensitive(ri, "distance_m") && !cJSON_GetObjectItemCaseSensitive(ri, "dist")) continue;
                        rx = sl_jnum(ri, "x", sl_jnum(ri, "station_x", 0.0));
                        ry = sl_jnum(ri, "y", sl_jnum(ri, "station_y", 0.0));
                        rd = sl_jnum(ri, "distance_m", sl_jnum(ri, "dist", 0.0));
                        rsig = sl_jnum(ri, "sigma_m", sl_jnum(ri, "sigma", 1.0));
                        if (rd <= 0.05 || rd > 600.0) continue;
                        if (rsig < 0.2) rsig = 0.2;
                        if (rsig > 20.0) rsig = 20.0;
                        dev = sl_jstr(ri, "device");
                        if (!dev[0]) dev = sl_jstr(ri, "device_id");
                        if (!dev[0]) dev = sl_jstr(ri, "observer_device");
                        memset(&obs[nobs], 0, sizeof(obs[0]));
                        obs[nobs].obs_index = nobs;
                        sl_trim_copy(obs[nobs].device_id, (int)sizeof(obs[nobs].device_id), dev[0] ? dev : "ranging");
                        snprintf(obs[nobs].scan_id, sizeof(obs[nobs].scan_id), "range-%d", nobs);
                        obs[nobs].x = rx; obs[nobs].y = ry; obs[nobs].rssi = -999.0; obs[nobs].dist = rd;
                        obs[nobs].sd = rsig; obs[nobs].w = 1.0 / (rsig * rsig); obs[nobs].samples = 1;
                        obs[nobs].rssi_std = 0.0; obs[nobs].source = 1; obs[nobs].excluded = 0; obs[nobs].wall_loss_db = 0.0;
                        nobs++; ranging_used++;
                    }
                }
            }
            for (i = 0; i < nobs; i++) samples_total += (obs[i].samples > 0 ? obs[i].samples : 1);
            if (nobs >= 2) {
                sok = sl_solve_stations(obs, nobs, 0, &sx, &sy, &srms, &srad, cands, &ncand, &amb);
                /* RANSAC 式稳健剔除（≥4 个观测）：留一子集求解 + 内点(残差阈值)计数，选内点最多/中位残差最小的模型 */
                if (sok && nobs >= 4) {
                    double bres[SL_MAX_OBS], bmed = 1e9;
                    int binl = 0, kk, i2;
                    for (i = 0; i < nobs; i++) bres[i] = fabs(hypot(sx - obs[i].x, sy - obs[i].y) - obs[i].dist);
                    for (i = 0; i < nobs; i++) {
                        double thr = fmax(2.2, 1.8 * obs[i].sd);
                        if (bres[i] <= thr) binl++;
                    }
                    {
                        double tmp[SL_MAX_OBS]; int bi = 0, a, b;
                        for (a = 0; a < nobs; a++) if (bres[a] <= fmax(2.2, 1.8 * obs[a].sd)) tmp[bi++] = bres[a];
                        if (bi > 0) { for (a = 0; a < bi; a++) for (b = a + 1; b < bi; b++) if (tmp[b] < tmp[a]) { double t = tmp[a]; tmp[a] = tmp[b]; tmp[b] = t; } bmed = tmp[bi / 2]; }
                    }
                    for (kk = 0; kk < nobs; kk++) {
                        SlObs sub[SL_MAX_OBS]; int nsub = 0, inl = 0;
                        double mx = 0.0, my = 0.0, mrms = 0.0, mrad = 0.0, med = 1e9, inres[SL_MAX_OBS];
                        int ninc, tnc, tamb, a, b;
                        SlCand tc2[4];
                        for (i = 0; i < nobs; i++) if (i != kk) sub[nsub++] = obs[i];
                        if (nsub < 3) continue;
                        if (!sl_solve_stations(sub, nsub, 0, &mx, &my, &mrms, &mrad, tc2, &tnc, &tamb)) continue;
                        ninc = 0;
                        for (i = 0; i < nobs; i++) {
                            double rr = fabs(hypot(mx - obs[i].x, my - obs[i].y) - obs[i].dist);
                            if (rr <= fmax(2.2, 1.8 * obs[i].sd)) { inl++; inres[ninc++] = rr; }
                        }
                        if (ninc > 0) {
                            for (a = 0; a < ninc; a++) for (b = a + 1; b < ninc; b++) if (inres[b] < inres[a]) { double t = inres[a]; inres[a] = inres[b]; inres[b] = t; }
                            med = inres[ninc / 2];
                        }
                        if (inl > binl || (inl == binl && (med < bmed - 0.15))) {
                            binl = inl; bmed = med;
                            sx = mx; sy = my; srms = mrms; srad = mrad; amb = tamb; ncand = tnc;
                            for (k = 0; k < ncand && k < 4; k++) cands[k] = tc2[k];
                            for (i2 = 0; i2 < nobs; i2++) {
                                double rr2 = fabs(hypot(sx - obs[i2].x, sy - obs[i2].y) - obs[i2].dist);
                                obs[i2].excluded = (rr2 > fmax(2.2, 1.8 * obs[i2].sd)) ? 1 : 0;
                            }
                        }
                    }
                    /* 若最终模型剔除过观测，用内点重新求解一次 */
                    {
                        int nin = 0; SlObs inobs[SL_MAX_OBS];
                        for (i = 0; i < nobs; i++) if (!obs[i].excluded) inobs[nin++] = obs[i];
                        if (nin >= 3 && nin < nobs) {
                            double fx2, fy2, frms, frad; int fnc, famb; SlCand fc[4];
                            if (sl_solve_stations(inobs, nin, 0, &fx2, &fy2, &frms, &frad, fc, &fnc, &famb)) {
                                sx = fx2; sy = fy2; srms = frms; srad = frad; amb = famb; ncand = fnc;
                                for (k = 0; k < ncand && k < 4; k++) cands[k] = fc[k];
                                for (i = 0; i < nobs; i++) {
                                    if (obs[i].excluded) continue;
                                    obs[i].excluded = (fabs(hypot(sx - obs[i].x, sy - obs[i].y) - obs[i].dist) > fmax(2.2, 1.8 * obs[i].sd)) ? 1 : 0;
                                }
                            }
                        }
                    }
                    outliers_count = 0;
                    for (i = 0; i < nobs; i++) if (obs[i].excluded) outliers_count++;
                    if (outliers_count == 0 && binl == nobs) {
                        /* 原始模型即是全内点，保留原解 */
                    }
                }
                /* 墙体/障碍衰减迭代补偿（最多 3 轮，穿墙衰减计入路径损耗） */
                if (sok && nbar > 0 && nobs >= 2) {
                    int itr;
                    for (itr = 0; itr < 3; itr++) {
                        int wc, clean = 0, a, b;
                        double wl = 0.0;
                        SlObs wobs[SL_MAX_OBS];
                        for (i = 0; i < nobs; i++) if (!obs[i].excluded) wobs[clean++] = obs[i];
                        if (clean < 2) break;
                        wc = sl_apply_walls(wobs, clean, ctx, cn, barriers, nbar, sx, sy, &wl);
                        wall_loss_total = wl;
                        if (wc <= 0) break;
                        wall_crossings = wc;
                        {
                            double tx2, ty2, trms, trad; int tnc, tamb; SlCand tc2[4];
                            if (!sl_solve_stations(wobs, clean, 0, &tx2, &ty2, &trms, &trad, tc2, &tnc, &tamb)) break;
                            for (a = 0; a < clean; a++) {
                                for (b = 0; b < nobs; b++) {
                                    if (obs[b].obs_index == wobs[a].obs_index) {
                                        obs[b].dist = wobs[a].dist; obs[b].sd = wobs[a].sd;
                                        obs[b].w = wobs[a].w; obs[b].wall_loss_db = wobs[a].wall_loss_db;
                                        break;
                                    }
                                }
                            }
                            {
                                double mv = fabs(tx2 - sx) + fabs(ty2 - sy);
                                sx = tx2; sy = ty2; srms = trms; srad = trad; amb = tamb; ncand = tnc;
                                for (k = 0; k < ncand && k < 4; k++) cands[k] = tc2[k];
                                if (mv < 0.02) break;
                            }
                        }
                    }
                }
                if (sok) {
                    est_sta.valid = 1; est_sta.x = sx; est_sta.y = sy; est_sta.radius = srad;
                    est_sta.weight = 1.0 / (srad * srad + 1.0);
                    if (amb) est_sta.weight *= 0.35;
                    if (nobs == 2) sl_trim_copy(est_sta.method, (int)sizeof(est_sta.method), "two_station_intersection");
                    else sl_trim_copy(est_sta.method, (int)sizeof(est_sta.method), "station_cross_wls");
                    if (ranging_used > 0 && ranging_used == nobs) sl_trim_copy(est_sta.method, (int)sizeof(est_sta.method), "ranging_multilateration");
                    else if (ranging_used > 0) sl_trim_copy(est_sta.method, (int)sizeof(est_sta.method), "hybrid_rssi_ranging");
                }
            }
            /* 指纹 kNN（使用全部扫描信号，不依赖目标是否指定） */
            if (nfp > 0) {
                SlSig avg[SL_MAX_SIG];
                int navg = 0;
                for (i = 0; i < ns; i++) {
                    for (j = 0; j < scans[i].nsig; j++) {
                        int f = -1;
                        for (k = 0; k < navg; k++) if (!_stricmp(avg[k].kind, scans[i].sig[j].kind) && !_stricmp(avg[k].id, scans[i].sig[j].id)) { f = k; break; }
                        if (f < 0 && navg < SL_MAX_SIG) {
                            avg[navg] = scans[i].sig[j]; navg++;
                        } else if (f >= 0) {
                            avg[f].rssi = (avg[f].rssi + scans[i].sig[j].rssi) / 2.0;
                        }
                    }
                }
                if (navg > 0) {
                    typedef struct { int idx; double err; int shared; } SlNN;
                    SlNN nn[8];
                    int nnc = 0;
                    for (i = 0; i < nfp; i++) {
                        int shared = 0, m;
                        double mae = 0.0, unionn, missing, err;
                        for (m = 0; m < navg; m++) {
                            int f = -1;
                            for (k = 0; k < fps[i].nsig; k++) if (!_stricmp(fps[i].sig[k].kind, avg[m].kind) && !_stricmp(fps[i].sig[k].id, avg[m].id)) { f = k; break; }
                            if (f >= 0) { mae += fabs(fps[i].sig[f].rssi - avg[m].rssi); shared++; }
                        }
                        if (shared < 2) continue;
                        mae /= shared;
                        unionn = (double)(navg + fps[i].nsig - shared);
                        missing = unionn > 0 ? (1.0 - shared / unionn) : 1.0;
                        err = mae + 8.0 * missing;
                        if (nnc < 8) {
                            nn[nnc].idx = i; nn[nnc].err = err; nn[nnc].shared = shared; nnc++;
                        } else {
                            int worst = 0;
                            for (k = 1; k < nnc; k++) if (nn[k].err > nn[worst].err) worst = k;
                            if (err < nn[worst].err) { nn[worst].idx = i; nn[worst].err = err; nn[worst].shared = shared; }
                        }
                    }
                    if (nnc > 0) {
                        double sw = 0.0, wx = 0.0, wy = 0.0, smae = 0.0, best_err = 1e9;
                        for (k = 0; k < nnc; k++) {
                            double w = 1.0 / ((0.3 + nn[k].err) * (0.3 + nn[k].err));
                            sw += w; wx += w * fps[nn[k].idx].x; wy += w * fps[nn[k].idx].y;
                            if (nn[k].err < best_err) best_err = nn[k].err;
                        }
                        if (sw > 0 && best_err < 14.0) {
                            double fx = wx / sw, fy = wy / sw, var = 0.0, rad;
                            for (k = 0; k < nnc; k++) {
                                double w = 1.0 / ((0.3 + nn[k].err) * (0.3 + nn[k].err));
                                double dx = fps[nn[k].idx].x - fx, dy = fps[nn[k].idx].y - fy;
                                var += w * (dx * dx + dy * dy);
                            }
                            var = sqrt(var / sw);
                            rad = 2.5 + var;
                            est_fp.valid = 1; est_fp.x = fx; est_fp.y = fy; est_fp.radius = rad;
                            est_fp.weight = 1.0 / (rad * rad + 1.0);
                            sl_trim_copy(est_fp.method, (int)sizeof(est_fp.method), "fingerprint_knn");
                        }
                    }
                }
            }
            /* 目标 GNSS（求救者/目标机自身带 GNSS 上报） */
            if (has_origin) {
                for (i = 0; i < ns; i++) {
                    if ((!_stricmp(scans[i].role, "target") || !_stricmp(scans[i].role, "sos") || !_stricmp(scans[i].role, "caller")) && scans[i].has_gnss) {
                        est_gnss.valid = 1;
                        est_gnss.x = (scans[i].lng - lng0) * SL_EARTH_M_PER_DEG_LNG * cos(lat0 * SL_PI / 180.0);
                        est_gnss.y = (scans[i].lat - lat0) * SL_EARTH_M_PER_DEG_LAT;
                        est_gnss.radius = scans[i].gnss_acc > 1.0 ? scans[i].gnss_acc : 10.0;
                        est_gnss.weight = 1.0 / (est_gnss.radius * est_gnss.radius);
                        sl_trim_copy(est_gnss.method, (int)sizeof(est_gnss.method), "target_gnss");
                        break;
                    }
                }
            }
            if (!est_gnss.valid && has_origin) {
                cJSON* tg = cJSON_GetObjectItemCaseSensitive(root, "target_gnss");
                if (tg && cJSON_IsObject(tg)) {
                    double tlng = sl_jnum(tg, "lng", sl_jnum(tg, "longitude", 0.0));
                    double tlat = sl_jnum(tg, "lat", sl_jnum(tg, "latitude", 0.0));
                    double acc = sl_jnum(tg, "accuracy", 15.0);
                    if (tlat != 0.0 || tlng != 0.0) {
                        est_gnss.valid = 1;
                        est_gnss.x = (tlng - lng0) * SL_EARTH_M_PER_DEG_LNG * cos(lat0 * SL_PI / 180.0);
                        est_gnss.y = (tlat - lat0) * SL_EARTH_M_PER_DEG_LAT;
                        est_gnss.radius = acc > 1.0 ? acc : 10.0;
                        est_gnss.weight = 1.0 / (est_gnss.radius * est_gnss.radius);
                        sl_trim_copy(est_gnss.method, (int)sizeof(est_gnss.method), "target_gnss");
                    }
                }
            }
            /* 生命探测等外部传感器证据（life[]: x,y,strength,accuracy,source） */
            {
                double lw = 0.0, lx = 0.0, ly = 0.0, lvar = 0.0, lrad = 0.0, laccsum = 0.0;
                int lcnt = 0;
                for (i = 0; i < ns; i++) {
                    cJSON* la = NULL;
                    cJSON* li;
                    if (!scans[i].life_json[0]) continue;
                    la = cJSON_Parse(scans[i].life_json);
                    if (!la || !cJSON_IsArray(la)) { if (la) cJSON_Delete(la); continue; }
                    cJSON_ArrayForEach(li, la) {
                        double px, py, strength, acc, w;
                        if (!cJSON_IsObject(li)) continue;
                        px = sl_jnum(li, "x", 0.0); py = sl_jnum(li, "y", 0.0);
                        strength = sl_jnum(li, "strength", 0.6); strength = sl_clamp(strength, 0.05, 1.0);
                        acc = sl_jnum(li, "accuracy", 5.0); if (acc < 1.0) acc = 1.0;
                        w = (0.2 + strength) / (acc * acc + 1.0);
                        lw += w; lx += w * px; ly += w * py;
                        laccsum += acc;
                        lcnt++;
                    }
                    cJSON_Delete(la);
                }
                if (lcnt > 0 && lw > 0) {
                    est_life.valid = 1;
                    est_life.x = lx / lw; est_life.y = ly / lw;
                    lrad = laccsum / lcnt;
                    if (lrad < 2.0) lrad = 2.0;
                    est_life.radius = lrad;
                    est_life.weight = (0.8 + 0.2 * lcnt) / (lrad * lrad + 1.0);
                    sl_trim_copy(est_life.method, (int)sizeof(est_life.method), "life_sensor_fusion");
                    (void)lvar;
                }
            }
            /* 两站模糊时用指纹/生命探测/GNSS 消歧 */
            if (sok && amb && ncand >= 2 && (est_fp.valid || est_life.valid || est_gnss.valid)) {
                double rx = est_fp.valid ? est_fp.x : (est_life.valid ? est_life.x : est_gnss.x);
                double ry = est_fp.valid ? est_fp.y : (est_life.valid ? est_life.y : est_gnss.y);
                double d0 = hypot(cands[0].x - rx, cands[0].y - ry);
                double d1 = hypot(cands[1].x - rx, cands[1].y - ry);
                if (d1 < d0) { double tx2 = cands[0].x, ty2 = cands[0].y; cands[0].x = cands[1].x; cands[0].y = cands[1].y; cands[1].x = tx2; cands[1].y = ty2; }
                est_sta.x = cands[0].x; est_sta.y = cands[0].y; amb = 0;
                est_sta.radius = fmax(1.8, est_sta.radius * 0.7);
                est_sta.weight = 1.0 / (est_sta.radius * est_sta.radius + 1.0);
            }
            if (sok) est_all[ne++] = est_sta;
            if (est_fp.valid) est_all[ne++] = est_fp;
            if (est_gnss.valid) est_all[ne++] = est_gnss;
            if (est_life.valid) est_all[ne++] = est_life;

            /* 可选 LLM 诊断/参数修整（坐标始终由求解器给出） */
            cJSON* ai_out = cJSON_CreateObject();
            int ai_used = 0, ai_applied = 0, ai_enhanced = 0;
            char ai_error[360] = "";
            if (use_llm) {
                if (!AiHasDeepSeek()) {
                    snprintf(ai_error, sizeof(ai_error), "未配置 DeepSeek API Key，已返回确定性求解结果");
                    cJSON_AddBoolToObject(ai_out, "used", 0);
                    cJSON_AddStringToObject(ai_out, "error", ai_error);
                } else {
                    cJSON* uj = cJSON_CreateObject();
                    cJSON* uarr = cJSON_CreateArray();
                    char* ustr;
                    char model_out[65536];
                    char lerr[400] = "";
                    const char* sys = "你是刑侦搜救无线定位工程师。只输出严格 JSON，不要编造坐标。基于给定的多站 RSSI 距离观测、残差、置信半径、指纹/GNSS 结果，诊断异常观测并给出安全参数修整建议。JSON 字段：diagnosis(字符串), reasoning(字符串), path_n(可选数字 1.5~4.0), tx_power(可选数字 -95~-40), exclude(可选整数数组，为 stations 的 obs_index)，confidence_note(字符串)。不要输出最终坐标。";
                    ai_used = 1;
                    cJSON_AddStringToObject(uj, "target_kind", tk);
                    cJSON_AddStringToObject(uj, "target_id", tid);
                    cJSON_AddNumberToObject(uj, "path_n_used", cn);
                    cJSON_AddNumberToObject(uj, "tx_power_used", ctx);
                    cJSON_AddNumberToObject(uj, "station_residual_m", srms);
                    cJSON_AddNumberToObject(uj, "station_radius_m", srad);
                    cJSON_AddNumberToObject(uj, "outliers_auto_excluded", outliers_count);
                    cJSON_AddNumberToObject(uj, "wall_crossings", wall_crossings);
                    cJSON_AddNumberToObject(uj, "ranging_used", ranging_used);
                    cJSON_AddBoolToObject(uj, "two_station_ambiguous", amb);
                    cJSON_AddBoolToObject(uj, "fingerprint_matched", est_fp.valid);
                    if (est_fp.valid) { cJSON_AddNumberToObject(uj, "fingerprint_radius_m", est_fp.radius); cJSON_AddNumberToObject(uj, "fingerprint_x", est_fp.x); cJSON_AddNumberToObject(uj, "fingerprint_y", est_fp.y); }
                    cJSON_AddBoolToObject(uj, "target_gnss_used", est_gnss.valid);
                    for (i = 0; i < nobs; i++) {
                        cJSON* o = cJSON_CreateObject();
                        cJSON_AddNumberToObject(o, "obs_index", obs[i].obs_index);
                        cJSON_AddStringToObject(o, "scan_id", obs[i].scan_id);
                        cJSON_AddNumberToObject(o, "station_x", obs[i].x);
                        cJSON_AddNumberToObject(o, "station_y", obs[i].y);
                        if (obs[i].source == 0) {
                            cJSON_AddNumberToObject(o, "rssi", obs[i].rssi);
                            cJSON_AddNumberToObject(o, "samples", obs[i].samples);
                            cJSON_AddNumberToObject(o, "rssi_std_db", round(obs[i].rssi_std * 10.0) / 10.0);
                        } else {
                            cJSON_AddStringToObject(o, "source", "ranging");
                        }
                        if (obs[i].excluded) cJSON_AddBoolToObject(o, "excluded_by_robust", 1);
                        cJSON_AddNumberToObject(o, "dist_m", obs[i].dist);
                        cJSON_AddItemToArray(uarr, o);
                    }
                    cJSON_AddItemToObject(uj, "stations", uarr);
                    ustr = cJSON_PrintUnformatted(uj);
                    cJSON_Delete(uj);
                    if (ustr) {
                        int rc = AiJsonSimpleRoleMax("chat", case_id, sys, ustr, 1400, model_out, (int)sizeof(model_out), lerr, (int)sizeof(lerr));
                        free(ustr);
                        if (!rc) {
                            snprintf(ai_error, sizeof(ai_error), "大模型调用失败：%s（已返回确定性求解结果）", lerr[0] ? lerr : "未知错误");
                            cJSON_AddBoolToObject(ai_out, "used", 0);
                            cJSON_AddStringToObject(ai_out, "error", ai_error);
                            ai_used = 0;
                        } else {
                            cJSON* mj = sl_parse_json_loose(model_out);
                            if (!mj) {
                                snprintf(ai_error, sizeof(ai_error), "大模型输出不是合法 JSON（已忽略）");
                                cJSON_AddBoolToObject(ai_out, "used", 0);
                                cJSON_AddStringToObject(ai_out, "error", ai_error);
                                ai_used = 0;
                            } else {
                                const char* diag = sl_jstr(mj, "diagnosis");
                                const char* reason = sl_jstr(mj, "reasoning");
                                const char* cnote = sl_jstr(mj, "confidence_note");
                                int new_nobs = 0;
                                int excl[SL_MAX_SCANS]; int nexc = 0;
                                double n_n = cn, n_tx = ctx;
                                int have_n = cJSON_GetObjectItemCaseSensitive(mj, "path_n") != NULL;
                                int have_tx = cJSON_GetObjectItemCaseSensitive(mj, "tx_power") != NULL;
                                cJSON* ex = cJSON_GetObjectItemCaseSensitive(mj, "exclude");
                                if (have_n) { n_n = sl_jnum(mj, "path_n", cn); n_n = sl_clamp(n_n, 1.5, 4.0); }
                                if (have_tx) { n_tx = sl_jnum(mj, "tx_power", ctx); n_tx = sl_clamp(n_tx, -95.0, -40.0); }
                                if (ex && cJSON_IsArray(ex)) {
                                    cJSON* ei;
                                    cJSON_ArrayForEach(ei, ex) {
                                        int exi = cJSON_IsNumber(ei) ? (int)ei->valuedouble : atoi(cJSON_IsString(ei) ? ei->valuestring : "");
                                        if (exi >= 0 && exi < nobs && nexc < SL_MAX_SCANS) excl[nexc++] = exi;
                                    }
                                }
                                cJSON_AddBoolToObject(ai_out, "used", 1);
                                cJSON_AddStringToObject(ai_out, "diagnosis", diag);
                                cJSON_AddStringToObject(ai_out, "reasoning", reason);
                                if (cnote[0]) cJSON_AddStringToObject(ai_out, "confidence_note", cnote);
                                cJSON_AddBoolToObject(ai_out, "enhanced", 0);
                                cJSON_AddBoolToObject(ai_out, "applied", 0);
                                if (nobs >= 2 && (have_n || have_tx || nexc > 0)) {
                                    SlObs obs2[SL_MAX_SCANS];
                                    int j2, dirty = 0;
                                    for (i = 0; i < nobs; i++) {
                                        int excluded = 0;
                                        double eff_rssi;
                                        if (obs[i].excluded) continue;
                                        for (j2 = 0; j2 < nexc; j2++) if (excl[j2] == i) { excluded = 1; break; }
                                        if (excluded) continue;
                                        obs2[new_nobs] = obs[i];
                                        if (obs[i].source == 1) {
                                            obs2[new_nobs].wall_loss_db = 0.0;
                                            new_nobs++;
                                            continue;
                                        }
                                        eff_rssi = obs[i].rssi - obs[i].wall_loss_db;
                                        obs2[new_nobs].dist = sl_dist_from_rssi(eff_rssi, n_tx, n_n);
                                        {
                                            double lo = sl_dist_from_rssi(eff_rssi + 4.0, n_tx, n_n);
                                            double hi = sl_dist_from_rssi(eff_rssi - 4.0, n_tx, n_n);
                                            double sd = (hi - lo) / 2.0 / sqrt((double)(obs[i].samples > 1 ? obs[i].samples : 1));
                                            if (sd < 0.45) sd = 0.45;
                                            obs2[new_nobs].sd = sd;
                                            obs2[new_nobs].w = 1.0 / (sd * sd);
                                        }
                                        new_nobs++;
                                    }
                                    if (new_nobs >= 2) {
                                        double rx2, ry2, rr2, rrad2; int rnc2, ramb2; SlCand rc2[4];
                                        if (sl_solve_stations(obs2, new_nobs, 0, &rx2, &ry2, &rr2, &rrad2, rc2, &rnc2, &ramb2)) {
                                            if (!sok || rr2 <= (srms + 0.05) * 0.97) {
                                                int old_ok = sok;
                                                double oldx = est_sta.x, oldy = est_sta.y, oldrad = est_sta.radius;
                                                (void)old_ok; (void)oldx; (void)oldy; (void)oldrad;
                                                ai_applied = 1; ai_enhanced = 1;
                                                cJSON_AddBoolToObject(ai_out, "applied", 1);
                                                cJSON_AddBoolToObject(ai_out, "enhanced", 1);
                                                cJSON_AddNumberToObject(ai_out, "applied_path_n", n_n);
                                                cJSON_AddNumberToObject(ai_out, "applied_tx_power", n_tx);
                                                cJSON_AddNumberToObject(ai_out, "applied_excluded", (double)nexc);
                                                cJSON_AddNumberToObject(ai_out, "new_residual_m", rr2);
                                                /* 用修整后的站点估计替换（若更高权重/可用） */
                                                {
                                                    double rw2 = 1.0 / (rrad2 * rrad2 + 1.0);
                                                    if (ramb2) rw2 *= 0.35;
                                                    if (nobs >= 2) {
                                                        for (k = 0; k < ne; k++) {
                                                            if (!strcmp(est_all[k].method, "two_station_intersection") || !strcmp(est_all[k].method, "station_cross_wls")) {
                                                                est_all[k].x = rx2; est_all[k].y = ry2; est_all[k].radius = rrad2; est_all[k].weight = rw2;
                                                                srms = rr2; srad = rrad2; sx = rx2; sy = ry2;
                                                                break;
                                                            }
                                                        }
                                                    }
                                                }
                                            } else {
                                                cJSON_AddStringToObject(ai_out, "not_applied_reason", "调整后残差未改善，保留确定性基线结果");
                                            }
                                        }
                                    }
                                }
                                cJSON_Delete(mj);
                            }
                        }
                    }
                }
            } else {
                cJSON_AddBoolToObject(ai_out, "used", 0);
                cJSON_AddStringToObject(ai_out, "skipped", "use_llm=false");
            }
            /* 融合 */
            if (ne <= 0) {
                cJSON_Delete(ai_out);
                if (fps) free(fps);
                return sl_fail("NO_EVIDENCE", "缺少可用定位证据（需要≥2台带坐标的站点观测到目标信号，或指纹库匹配，或目标 GNSS）", err, ecap);
            }
            {
                double sw = 0.0, wx = 0.0, wy = 0.0, fx, fy, var = 0.0, rad, conf;
                char method[120] = "";
                double vx = 0.0, vy = 0.0, speed = 0.0, course = 0.0, dtv = 0.0;
                int vec_ok = 0, have_prev = 0, gused = 0;
                long long ts_now = (long long)time(NULL);
                double prevx = 0.0, prevy = 0.0, prevvx = 0.0, prevvy = 0.0, prevrad = 0.0;
                long long prevts = 0;
                SlGridOut gout;
                int vert_ok = 0; double target_alt_v = 0.0, station_alt_v = 0.0, vert_v = 99.0;
                int have_talt = 0, have_salt = 0, best_rssi_ok = 0; double best_rssi = -999.0;
                cJSON* resp;
                cJSON* est;
                cJSON* stations;
                cJSON* cands_j;
                cJSON* fp_j;
                char eid[64], now[32], xb[40], yb[40], rb[40], cb[40], det[400];
                for (i = 0; i < ne; i++) { sw += est_all[i].weight; wx += est_all[i].weight * est_all[i].x; wy += est_all[i].weight * est_all[i].y; }
                fx = wx / sw; fy = wy / sw;
                for (i = 0; i < ne; i++) {
                    double dx = est_all[i].x - fx, dy = est_all[i].y - fy;
                    var += est_all[i].weight * (est_all[i].radius * est_all[i].radius + dx * dx + dy * dy);
                    if (method[0]) strncat(method, "+", sizeof(method) - strlen(method) - 1);
                    strncat(method, est_all[i].method, sizeof(method) - strlen(method) - 1);
                }
                var = var / sw;
                rad = sqrt(var);
                if (rad < 1.2) rad = 1.2;
                if (rad > 400.0) rad = 400.0;
                conf = 0.95 / (1.0 + rad / 8.0);
                if (conf < 0.1) conf = 0.1;
                if (ne == 1) conf *= 0.85;
                if (amb) conf *= 0.75;
                conf = sl_clamp(conf, 0.05, 0.98);

                /* ---- 读取上一条同目标估计（用于网格融合运动先验 / 连续跟踪）---- */
                if (case_id[0] && tk[0] && tid[0]) {
                    sqlite3_stmt* pst = NULL;
                    DbLock();
                    if (S.prepare_v2(g_db, "SELECT x,y,ts,vx,vy,radius FROM sigloc_estimates WHERE case_id=? AND target_kind=? AND target_id=? ORDER BY ts DESC, id DESC LIMIT 1", -1, &pst, NULL) == SQLITE_OK) {
                        sl_bind(pst, 1, case_id); sl_bind(pst, 2, tk); sl_bind(pst, 3, tid);
                        if (S.step(pst) == SQLITE_ROW) {
                            prevx = atof(sl_col(pst, 0));
                            prevy = atof(sl_col(pst, 1));
                            prevts = (long long)atoll(sl_col(pst, 2));
                            prevvx = atof(sl_col(pst, 3));
                            prevvy = atof(sl_col(pst, 4));
                            prevrad = atof(sl_col(pst, 5));
                            have_prev = 1;
                        }
                        S.finalize(pst);
                    }
                    DbUnlock();
                }
                /* ---- 网格贝叶斯融合：多源似然（RSSI/测距/穿墙/指纹/生命探测/GNSS）+ 运动先验，输出后验均值/半径/多峰概率 ---- */
                memset(&gout, 0, sizeof(gout));
                if (grid_on && sok && nobs >= 2) {
                    int skip_grid = (amb && nobs == 2 && !est_fp.valid && !est_life.valid && !est_gnss.valid && !have_prev);
                    if (!skip_grid) {
                        SlGridIn gin;
                        int ci;
                        memset(&gin, 0, sizeof(gin));
                        gin.tx = ctx; gin.pn = cn; gin.obs = obs; gin.nobs = nobs;
                        gin.bs = barriers; gin.nb = nbar;
                        gin.fp = &est_fp; gin.life = &est_life; gin.gnss = &est_gnss;
                        if (have_prev && prevts > 0) {
                            double pdt = (double)(ts_now - prevts);
                            if (pdt >= 2.0 && pdt <= 600.0) {
                                double pspd = hypot(prevvx, prevvy);
                                gin.has_prior = 1;
                                gin.px = prevx + prevvx * pdt; gin.py = prevy + prevvy * pdt;
                                gin.prior_sigma = sl_clamp(fmax(prevrad > 0.05 ? prevrad : 4.0, 3.0) + 0.6 * pspd * pdt, 3.0, 60.0);
                            }
                        }
                        gin.x0 = fx; gin.y0 = fy; gin.rad0 = rad;
                        gin.ncand = ncand;
                        for (ci = 0; ci < ncand && ci < 4; ci++) { gin.candx[ci] = cands[ci].x; gin.candy[ci] = cands[ci].y; }
                        sl_grid_fuse(&gin, &gout);
                        if (gout.ok) {
                            gused = 1;
                            if (!gout.multimodal) {
                                /* 有额外先验/指纹/生命探测/GNSS 证据时采用贝叶斯后验均值；仅 RSSI 时保留确定性几何解以减少尾部偏置，网格用于后验半径与置信 */
                                int adopt_mean = (gout.prior_used || est_fp.valid || est_life.valid || est_gnss.valid);
                                if (adopt_mean) {
                                    fx = gout.x; fy = gout.y;
                                    conf = sl_clamp(0.4 * conf + 0.6 * gout.conf, 0.05, 0.98);
                                } else {
                                    conf = sl_clamp(0.6 * conf + 0.4 * gout.conf, 0.05, 0.98);
                                }
                                rad = sl_clamp(0.5 * rad + 0.5 * gout.radius, 1.2, 400.0);
                                strncat(method, "+grid_bayes", sizeof(method) - strlen(method) - 1);
                                amb = 0;
                            } else {
                                double p0 = ncand > 0 ? gout.candp[0] : 0.0;
                                conf *= 0.85;
                                if (ncand >= 2 && gout.candp[1] > p0 + 0.1) {
                                    double tx2 = cands[0].x, ty2 = cands[0].y;
                                    cands[0].x = cands[1].x; cands[0].y = cands[1].y;
                                    cands[1].x = tx2; cands[1].y = ty2;
                                    fx = cands[0].x; fy = cands[0].y;
                                }
                            }
                        }
                    }
                }
                /* ---- 速度矢量 + ARPA（CPA/TCPA）+ 预测位置（基于上一条同目标估计）---- */
                if (have_prev && prevts > 0) {
                    dtv = (double)(ts_now - prevts);
                    if (dtv >= 2.0 && dtv <= 3600.0) {
                        vx = (fx - prevx) / dtv; vy = (fy - prevy) / dtv;
                        speed = hypot(vx, vy);
                        if (speed > 0.05) {
                            course = atan2(vx, vy) * 180.0 / SL_PI;
                            if (course < 0.0) course += 360.0;
                            vec_ok = 1;
                        }
                    }
                }
                /* ---- 垂直高度（设备/台站高程，来自 GNSS 高度或人工填写）---- */
                if (cJSON_GetObjectItemCaseSensitive(root, "target_alt") || cJSON_GetObjectItemCaseSensitive(root, "target_altitude")) {
                    target_alt_v = sl_jnum(root, "target_alt", sl_jnum(root, "target_altitude", 0.0));
                    have_talt = 1;
                }
                if (cJSON_GetObjectItemCaseSensitive(root, "alt") || cJSON_GetObjectItemCaseSensitive(root, "altitude")) {
                    station_alt_v = sl_jnum(root, "alt", sl_jnum(root, "altitude", 0.0));
                    have_salt = 1;
                }
                for (i = 0; i < ns; i++) {
                    if (!have_talt && scans[i].has_target_alt) { target_alt_v = scans[i].target_alt; have_talt = 1; }
                    if (!have_talt && (!_stricmp(scans[i].role, "target") || !_stricmp(scans[i].role, "sos") || !_stricmp(scans[i].role, "caller")) && scans[i].has_alt) { target_alt_v = scans[i].alt; have_talt = 1; }
                    if (!have_salt && scans[i].has_alt) { station_alt_v = scans[i].alt; have_salt = 1; }
                }
                if (have_talt && have_salt) { vert_v = target_alt_v - station_alt_v; vert_ok = 1; }

                resp = cJSON_CreateObject();
                cJSON_AddBoolToObject(resp, "ok", 1);
                cJSON_AddStringToObject(resp, "tool", "sigloc_solve");
                cJSON_AddStringToObject(resp, "case_id", case_id);
                {
                    cJSON* tg = cJSON_CreateObject();
                    cJSON_AddStringToObject(tg, "kind", tk);
                    cJSON_AddStringToObject(tg, "id", tid);
                    cJSON_AddBoolToObject(tg, "auto_selected", target_auto);
                    if (ntc > 0 && target_auto) cJSON_AddStringToObject(tg, "reason", tc[0].reason);
                    cJSON_AddItemToObject(resp, "target", tg);
                }
                if (ntc > 0) {
                    cJSON* tca = cJSON_CreateArray();
                    int ti;
                    for (ti = 0; ti < ntc && ti < 8; ti++) {
                        cJSON* tco = cJSON_CreateObject();
                        cJSON_AddStringToObject(tco, "kind", tc[ti].kind);
                        cJSON_AddStringToObject(tco, "id", tc[ti].id);
                        cJSON_AddNumberToObject(tco, "stations", tc[ti].stations);
                        cJSON_AddNumberToObject(tco, "mean_rssi", round(tc[ti].mean_rssi * 10.0) / 10.0);
                        cJSON_AddNumberToObject(tco, "std_db", round(tc[ti].std_db * 10.0) / 10.0);
                        cJSON_AddNumberToObject(tco, "score", round(tc[ti].score * 10.0) / 10.0);
                        cJSON_AddStringToObject(tco, "reason", tc[ti].reason);
                        cJSON_AddBoolToObject(tco, "selected", (ti == 0 && target_auto) ? 1 : 0);
                        cJSON_AddItemToArray(tca, tco);
                    }
                    cJSON_AddItemToObject(resp, "target_candidates", tca);
                }
                cJSON_AddStringToObject(resp, "frame", has_origin ? "local_m+gnss" : "local_m");
                if (has_origin) {
                    cJSON_AddNumberToObject(resp, "origin_lat", lat0);
                    cJSON_AddNumberToObject(resp, "origin_lng", lng0);
                }
                est = cJSON_CreateObject();
                cJSON_AddNumberToObject(est, "x", round(fx * 100.0) / 100.0);
                cJSON_AddNumberToObject(est, "y", round(fy * 100.0) / 100.0);
                if (has_origin) {
                    double res_lng = lng0 + fx / (SL_EARTH_M_PER_DEG_LNG * cos(lat0 * SL_PI / 180.0));
                    double res_lat = lat0 + fy / SL_EARTH_M_PER_DEG_LAT;
                    cJSON_AddNumberToObject(est, "lat", res_lat);
                    cJSON_AddNumberToObject(est, "lng", res_lng);
                }
                cJSON_AddNumberToObject(est, "radius_m", round(rad * 10.0) / 10.0);
                cJSON_AddNumberToObject(est, "confidence", round(conf * 100.0) / 100.0);
                cJSON_AddStringToObject(est, "method", method);
                cJSON_AddBoolToObject(est, "ambiguous", amb);
                cJSON_AddItemToObject(resp, "estimate", est);
                stations = cJSON_CreateArray();
                for (i = 0; i < nobs; i++) {
                    cJSON* so = cJSON_CreateObject();
                    double hd = hypot(fx - obs[i].x, fy - obs[i].y);
                    double az = atan2(fx - obs[i].x, fy - obs[i].y) * 180.0 / SL_PI;
                    double blink = 250.0 + hd * 55.0;
                    double strength = sl_clamp((obs[i].rssi + 100.0) / 60.0, 0.05, 1.0);
                    if (az < 0.0) az += 360.0;
                    if (blink > 2600.0) blink = 2600.0;
                    cJSON_AddNumberToObject(so, "obs_index", obs[i].obs_index);
                    cJSON_AddStringToObject(so, "scan_id", obs[i].scan_id);
                    cJSON_AddStringToObject(so, "device_id", obs[i].device_id);
                    cJSON_AddNumberToObject(so, "x", obs[i].x);
                    cJSON_AddNumberToObject(so, "y", obs[i].y);
                    if (obs[i].source == 1) {
                        cJSON_AddStringToObject(so, "source", "ranging");
                        strength = sl_clamp(1.0 / (1.0 + hd / 10.0), 0.05, 1.0);
                    } else {
                        cJSON_AddNumberToObject(so, "rssi", obs[i].rssi);
                        cJSON_AddStringToObject(so, "source", "rssi");
                        cJSON_AddNumberToObject(so, "samples", obs[i].samples);
                        cJSON_AddNumberToObject(so, "rssi_std_db", round(obs[i].rssi_std * 10.0) / 10.0);
                        if (obs[i].wall_loss_db > 0.0) cJSON_AddNumberToObject(so, "wall_loss_db", round(obs[i].wall_loss_db * 10.0) / 10.0);
                    }
                    cJSON_AddNumberToObject(so, "dist_m", round(obs[i].dist * 100.0) / 100.0);
                    cJSON_AddNumberToObject(so, "dist_sigma_m", round(obs[i].sd * 100.0) / 100.0);
                    cJSON_AddNumberToObject(so, "horiz_dist_m", round(hd * 100.0) / 100.0);
                    cJSON_AddNumberToObject(so, "azimuth_deg", round(az * 10.0) / 10.0);
                    cJSON_AddNumberToObject(so, "blink_ms", (double)(int)round(blink));
                    cJSON_AddNumberToObject(so, "strength", round(strength * 100.0) / 100.0);
                    cJSON_AddBoolToObject(so, "excluded", obs[i].excluded ? 1 : 0);
                    if (obs[i].excluded) cJSON_AddStringToObject(so, "reject_reason", "robust_outlier");
                    cJSON_AddItemToArray(stations, so);
                }
                cJSON_AddItemToObject(resp, "stations", stations);
                /* 目标最强信号（用于雷达闪烁频率与信号强度显示） */
                for (i = 0; i < ns; i++) {
                    int idx;
                    if (!tk[0] || !tid[0]) break;
                    idx = sl_sig_find(&scans[i], tk, tid);
                    if (idx >= 0 && scans[i].sig[idx].rssi > best_rssi) { best_rssi = scans[i].sig[idx].rssi; best_rssi_ok = 1; }
                }
                {
                    cJSON* sigj = cJSON_CreateObject();
                    double hmin = 9999.0; int hs = 0;
                    for (i = 0; i < nobs; i++) { double hd = hypot(fx - obs[i].x, fy - obs[i].y); if (hd < hmin) { hmin = hd; hs = 1; } }
                    cJSON_AddBoolToObject(sigj, "rssi_available", best_rssi_ok);
                    if (best_rssi_ok) {
                        double stg = sl_clamp((best_rssi + 100.0) / 60.0, 0.05, 1.0);
                        cJSON_AddNumberToObject(sigj, "rssi_best", best_rssi);
                        cJSON_AddNumberToObject(sigj, "strength", round(stg * 100.0) / 100.0);
                    }
                    if (hs) {
                        double b = 250.0 + hmin * 55.0; if (b > 2600.0) b = 2600.0;
                        cJSON_AddNumberToObject(sigj, "nearest_station_dist_m", round(hmin * 100.0) / 100.0);
                        cJSON_AddNumberToObject(sigj, "blink_ms", (double)(int)round(b));
                        cJSON_AddStringToObject(sigj, "note", "距离越近闪烁越快、越远越微弱；闪烁周期按最近台站水平距离估算");
                    }
                    cJSON_AddItemToObject(resp, "target_signal", sigj);
                }
                /* 速度 / 预测位置（ARPA 式矢量） */
                {
                    cJSON* vj = cJSON_CreateObject();
                    cJSON_AddBoolToObject(vj, "available", vec_ok);
                    if (have_prev) cJSON_AddNumberToObject(vj, "dt_s", round(dtv * 10.0) / 10.0);
                    if (vec_ok) {
                        cJSON* pj = cJSON_CreateArray();
                        int tt;
                        cJSON_AddNumberToObject(vj, "vx_mps", round(vx * 100.0) / 100.0);
                        cJSON_AddNumberToObject(vj, "vy_mps", round(vy * 100.0) / 100.0);
                        cJSON_AddNumberToObject(vj, "speed_mps", round(speed * 100.0) / 100.0);
                        cJSON_AddNumberToObject(vj, "speed_kmh", round(speed * 3.6 * 10.0) / 10.0);
                        cJSON_AddNumberToObject(vj, "course_deg", round(course * 10.0) / 10.0);
                        for (tt = 0; tt < 3; tt++) {
                            double secs = (tt == 0) ? 5.0 : (tt == 1 ? 10.0 : 30.0);
                            cJSON* po = cJSON_CreateObject();
                            cJSON_AddNumberToObject(po, "t_s", secs);
                            cJSON_AddNumberToObject(po, "x", round((fx + vx * secs) * 100.0) / 100.0);
                            cJSON_AddNumberToObject(po, "y", round((fy + vy * secs) * 100.0) / 100.0);
                            cJSON_AddItemToArray(pj, po);
                        }
                        cJSON_AddItemToObject(vj, "predictions", pj);
                    }
                    cJSON_AddItemToObject(resp, "vector", vj);
                }
                /* ARPA：对每个台站（观察者）计算最近会遇距离 CPA 与时间 TCPA */
                {
                    cJSON* aj = cJSON_CreateArray();
                    for (i = 0; i < nobs; i++) {
                        double rx = fx - obs[i].x, ry = fy - obs[i].y;
                        double range = hypot(rx, ry);
                        double brg = atan2(rx, ry) * 180.0 / SL_PI; if (brg < 0.0) brg += 360.0;
                        double cpa = range, tcpa = 0.0;
                        const char* risk = "low";
                        cJSON* ao = cJSON_CreateObject();
                        if (vec_ok) {
                            double vv = vx * vx + vy * vy;
                            if (vv > 1e-4) {
                                tcpa = -(rx * vx + ry * vy) / vv;
                                if (tcpa < 0.0) tcpa = 0.0;
                                cpa = hypot(rx + vx * tcpa, ry + vy * tcpa);
                            }
                            if (cpa <= 3.0 && tcpa <= 30.0) risk = "high";
                            else if (cpa <= 8.0 && tcpa <= 60.0) risk = "medium";
                        } else risk = "unknown";
                        cJSON_AddStringToObject(ao, "observer_device", obs[i].device_id);
                        cJSON_AddNumberToObject(ao, "range_m", round(range * 100.0) / 100.0);
                        cJSON_AddNumberToObject(ao, "bearing_deg", round(brg * 10.0) / 10.0);
                        cJSON_AddNumberToObject(ao, "cpa_m", round(cpa * 100.0) / 100.0);
                        cJSON_AddNumberToObject(ao, "tcpa_s", round(tcpa * 10.0) / 10.0);
                        cJSON_AddStringToObject(ao, "risk", risk);
                        cJSON_AddItemToArray(aj, ao);
                    }
                    cJSON_AddItemToObject(resp, "arpa", aj);
                }
                {
                    cJSON* vj = cJSON_CreateObject();
                    cJSON_AddBoolToObject(vj, "available", vert_ok);
                    if (have_talt) cJSON_AddNumberToObject(vj, "target_alt_m", round(target_alt_v * 10.0) / 10.0);
                    if (have_salt) cJSON_AddNumberToObject(vj, "station_alt_m", round(station_alt_v * 10.0) / 10.0);
                    if (vert_ok) cJSON_AddNumberToObject(vj, "vertical_m", round(vert_v * 10.0) / 10.0);
                    cJSON_AddItemToObject(resp, "vertical", vj);
                }
                {
                    cJSON* lj = cJSON_CreateObject();
                    cJSON_AddBoolToObject(lj, "used", est_life.valid);
                    if (est_life.valid) {
                        cJSON_AddNumberToObject(lj, "x", round(est_life.x * 100.0) / 100.0);
                        cJSON_AddNumberToObject(lj, "y", round(est_life.y * 100.0) / 100.0);
                        cJSON_AddNumberToObject(lj, "radius_m", round(est_life.radius * 10.0) / 10.0);
                    }
                    cJSON_AddItemToObject(resp, "life_sensors", lj);
                }
                cands_j = cJSON_CreateArray();
                for (k = 0; k < ncand && k < 4; k++) {
                    cJSON* co = cJSON_CreateObject();
                    cJSON_AddNumberToObject(co, "x", round(cands[k].x * 100.0) / 100.0);
                    cJSON_AddNumberToObject(co, "y", round(cands[k].y * 100.0) / 100.0);
                    cJSON_AddNumberToObject(co, "residual_m", round(cands[k].residual * 100.0) / 100.0);
                    cJSON_AddStringToObject(co, "note", cands[k].note);
                    cJSON_AddItemToArray(cands_j, co);
                }
                cJSON_AddItemToObject(resp, "candidates", cands_j);
                {
                    cJSON* cal = cJSON_CreateObject();
                    cJSON_AddBoolToObject(cal, "used", cal_ok);
                    cJSON_AddNumberToObject(cal, "path_n", round(cn * 1000.0) / 1000.0);
                    cJSON_AddNumberToObject(cal, "tx_power", round(ctx * 10.0) / 10.0);
                    cJSON_AddNumberToObject(cal, "anchor_pairs", cpairs);
                    cJSON_AddNumberToObject(cal, "anchor_rms_db", round(crms * 100.0) / 100.0);
                    cJSON_AddItemToObject(resp, "calibration", cal);
                }
                fp_j = cJSON_CreateObject();
                cJSON_AddBoolToObject(fp_j, "matched", est_fp.valid);
                if (est_fp.valid) {
                    cJSON_AddNumberToObject(fp_j, "x", round(est_fp.x * 100.0) / 100.0);
                    cJSON_AddNumberToObject(fp_j, "y", round(est_fp.y * 100.0) / 100.0);
                    cJSON_AddNumberToObject(fp_j, "radius_m", round(est_fp.radius * 10.0) / 10.0);
                }
                cJSON_AddItemToObject(resp, "fingerprint", fp_j);
                {
                    cJSON* gj = cJSON_CreateObject();
                    cJSON_AddBoolToObject(gj, "used", est_gnss.valid);
                    if (est_gnss.valid) { cJSON_AddNumberToObject(gj, "x", est_gnss.x); cJSON_AddNumberToObject(gj, "y", est_gnss.y); cJSON_AddNumberToObject(gj, "radius_m", est_gnss.radius); }
                    cJSON_AddItemToObject(resp, "target_gnss", gj);
                }
                cJSON_AddItemToObject(resp, "ai", ai_out);
                cJSON_AddBoolToObject(resp, "ai_enhanced", ai_applied);
                if (ai_error[0]) cJSON_AddStringToObject(resp, "ai_error", ai_error);
                {
                    cJSON* ids = cJSON_CreateArray();
                    for (i = 0; i < ns; i++) cJSON_AddItemToArray(ids, cJSON_CreateString(scans[i].id));
                    cJSON_AddItemToObject(resp, "scan_ids", ids);
                }
                {
                    cJSON* rj = cJSON_CreateObject();
                    cJSON* oj = cJSON_CreateArray();
                    for (i = 0; i < nobs; i++) if (obs[i].excluded) cJSON_AddItemToArray(oj, cJSON_CreateNumber(obs[i].obs_index));
                    cJSON_AddNumberToObject(rj, "samples_total", samples_total);
                    cJSON_AddNumberToObject(rj, "groups", nobs);
                    cJSON_AddNumberToObject(rj, "outlier_count", outliers_count);
                    cJSON_AddItemToObject(rj, "outliers", oj);
                    cJSON_AddNumberToObject(rj, "ranging_used", ranging_used);
                    cJSON_AddStringToObject(rj, "note", "同设备同位置多次采样取中值；≥4 组观测用残差 MAD 稳健剔除离群台站并重算；硬件测距(RTT/UWB/星闪)按 sigma 加权");
                    cJSON_AddItemToObject(resp, "robust", rj);
                }
                {
                    cJSON* bj = cJSON_CreateObject();
                    cJSON_AddNumberToObject(bj, "count", nbar);
                    cJSON_AddBoolToObject(bj, "applied", wall_crossings > 0 ? 1 : 0);
                    cJSON_AddNumberToObject(bj, "crossings", wall_crossings);
                    cJSON_AddNumberToObject(bj, "total_loss_db", round(wall_loss_total * 10.0) / 10.0);
                    cJSON_AddStringToObject(bj, "note", "台站→目标连线穿过墙体/障碍时按 loss_db 扣减 RSSI 后迭代重算距离与位置");
                    cJSON_AddItemToObject(resp, "barriers", bj);
                }
                {
                    cJSON* fj = cJSON_CreateObject();
                    cJSON* cp = cJSON_CreateArray();
                    int ci;
                    cJSON_AddStringToObject(fj, "method", "grid_bayes");
                    cJSON_AddBoolToObject(fj, "used", gused ? 1 : 0);
                    if (gused) {
                        cJSON_AddNumberToObject(fj, "grid_step_m", round(gout.step * 100.0) / 100.0);
                        cJSON_AddNumberToObject(fj, "points", gout.points);
                        cJSON_AddNumberToObject(fj, "posterior_radius_m", round(gout.radius * 10.0) / 10.0);
                        cJSON_AddNumberToObject(fj, "sigma_m", round(gout.sigma * 100.0) / 100.0);
                        cJSON_AddNumberToObject(fj, "effective_n", round(gout.ess * 10.0) / 10.0);
                        cJSON_AddBoolToObject(fj, "prior_used", gout.prior_used);
                        cJSON_AddBoolToObject(fj, "multimodal", gout.multimodal);
                        cJSON_AddNumberToObject(fj, "best_mode_prob", round(gout.best_prob * 100.0) / 100.0);
                        for (ci = 0; ci < ncand && ci < 4; ci++) {
                            cJSON* cpo = cJSON_CreateObject();
                            cJSON_AddNumberToObject(cpo, "x", round(cands[ci].x * 100.0) / 100.0);
                            cJSON_AddNumberToObject(cpo, "y", round(cands[ci].y * 100.0) / 100.0);
                            cJSON_AddNumberToObject(cpo, "prob", round(gout.candp[ci] * 100.0) / 100.0);
                            cJSON_AddItemToArray(cp, cpo);
                        }
                        cJSON_AddItemToObject(fj, "candidates", cp);
                    } else {
                        cJSON_Delete(cp);
                    }
                    cJSON_AddItemToObject(resp, "fusion", fj);
                }
                {
                    /* 连续跟踪轨迹（历史估计 + 当前） */
                    cJSON* trj = cJSON_CreateArray();
                    cJSON* tmp[16];
                    int hc = 0, h;
                    if (case_id[0] && tk[0] && tid[0]) {
                        sqlite3_stmt* hst = NULL;
                        DbLock();
                        if (S.prepare_v2(g_db, "SELECT ts,x,y,radius,speed,course FROM sigloc_estimates WHERE case_id=? AND target_kind=? AND target_id=? ORDER BY ts DESC, id DESC LIMIT 12", -1, &hst, NULL) == SQLITE_OK) {
                            sl_bind(hst, 1, case_id); sl_bind(hst, 2, tk); sl_bind(hst, 3, tid);
                            while (S.step(hst) == SQLITE_ROW && hc < 16) {
                                cJSON* ho = cJSON_CreateObject();
                                cJSON_AddNumberToObject(ho, "ts", atof(sl_col(hst, 0)));
                                cJSON_AddNumberToObject(ho, "x", atof(sl_col(hst, 1)));
                                cJSON_AddNumberToObject(ho, "y", atof(sl_col(hst, 2)));
                                cJSON_AddNumberToObject(ho, "radius_m", atof(sl_col(hst, 3)));
                                cJSON_AddNumberToObject(ho, "speed_mps", atof(sl_col(hst, 4)));
                                cJSON_AddNumberToObject(ho, "course_deg", atof(sl_col(hst, 5)));
                                tmp[hc++] = ho;
                            }
                            S.finalize(hst);
                        }
                        DbUnlock();
                    }
                    for (h = hc - 1; h >= 0; h--) cJSON_AddItemToArray(trj, tmp[h]);
                    {
                        cJSON* cur = cJSON_CreateObject();
                        cJSON_AddNumberToObject(cur, "ts", (double)ts_now);
                        cJSON_AddNumberToObject(cur, "x", round(fx * 100.0) / 100.0);
                        cJSON_AddNumberToObject(cur, "y", round(fy * 100.0) / 100.0);
                        cJSON_AddNumberToObject(cur, "radius_m", round(rad * 10.0) / 10.0);
                        cJSON_AddNumberToObject(cur, "speed_mps", round(speed * 100.0) / 100.0);
                        cJSON_AddNumberToObject(cur, "course_deg", round(course * 10.0) / 10.0);
                        cJSON_AddBoolToObject(cur, "current", 1);
                        cJSON_AddItemToArray(trj, cur);
                    }
                    cJSON_AddItemToObject(resp, "track", trj);
                }
                /* 保存估计 + 审计 */
                NewId("se", eid, (int)sizeof(eid));
                NowStr(now, (int)sizeof(now));
                snprintf(xb, sizeof(xb), "%.2f", fx);
                snprintf(yb, sizeof(yb), "%.2f", fy);
                snprintf(rb, sizeof(rb), "%.1f", rad);
                snprintf(cb, sizeof(cb), "%.2f", conf);
                snprintf(det, sizeof(det), "target=%s:%s method=%s radius=%.1f conf=%.2f ai_applied=%d", tk, tid, method, rad, conf, ai_applied);
                DbLock();
                {
                    sqlite3_stmt* st = NULL;
                    if (S.prepare_v2(g_db, "INSERT INTO sigloc_estimates(id,case_id,target_kind,target_id,x,y,floor,radius,confidence,method,scans,detail,created_at,ts,vx,vy,speed,course) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
                        char sids[400] = ""; int f;
                        char tsb2[32], vxb2[32], vyb2[32], spb2[32], crb2[32];
                        snprintf(tsb2, sizeof(tsb2), "%lld", ts_now);
                        snprintf(vxb2, sizeof(vxb2), "%.3f", vx);
                        snprintf(vyb2, sizeof(vyb2), "%.3f", vy);
                        snprintf(spb2, sizeof(spb2), "%.3f", speed);
                        snprintf(crb2, sizeof(crb2), "%.1f", course);
                        for (f = 0; f < ns; f++) {
                            if (sids[0]) strncat(sids, ",", sizeof(sids) - strlen(sids) - 1);
                            strncat(sids, scans[f].id, sizeof(sids) - strlen(sids) - 1);
                        }
                        sl_bind(st, 1, eid); sl_bind(st, 2, case_id); sl_bind(st, 3, tk); sl_bind(st, 4, tid);
                        sl_bind(st, 5, xb); sl_bind(st, 6, yb); sl_bind(st, 7, scans[0].floor);
                        sl_bind(st, 8, rb); sl_bind(st, 9, cb); sl_bind(st, 10, method);
                        sl_bind(st, 11, sids); sl_bind(st, 12, det); sl_bind(st, 13, now);
                        sl_bind(st, 14, tsb2); sl_bind(st, 15, vxb2); sl_bind(st, 16, vyb2); sl_bind(st, 17, spb2); sl_bind(st, 18, crb2);
                        S.step(st);
                        S.finalize(st);
                    }
                }
                DbUnlock();
                Audit("api", "SIGLOC_SOLVE", "sigloc", eid, det);
                cJSON_AddStringToObject(resp, "estimate_id", eid);
                if (fps) free(fps);
                {
                    char* js = cJSON_PrintUnformatted(resp);
                    cJSON_Delete(resp);
                    return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
                }
            }
        }
    }
}

static char* sl_action_estimates(cJSON* root, char* err, int ecap) {
    const char* case_id = sl_jstr(root, "case_id");
    int limit = (int)sl_jnum(root, "limit", 20.0);
    cJSON* resp = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char sql[512];
    int n = 0;
    if (limit < 1) limit = 1;
    if (limit > 100) limit = 100;
    if (case_id && case_id[0]) snprintf(sql, sizeof(sql), "SELECT id,case_id,target_kind,target_id,x,y,floor,radius,confidence,method,detail,created_at,ts,vx,vy,speed,course FROM sigloc_estimates WHERE case_id=? ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    else snprintf(sql, sizeof(sql), "SELECT id,case_id,target_kind,target_id,x,y,floor,radius,confidence,method,detail,created_at,ts,vx,vy,speed,course FROM sigloc_estimates ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (case_id && case_id[0]) sl_bind(st, 1, case_id);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            int c = 0;
            cJSON_AddStringToObject(o, "id", sl_col(st, c++));
            cJSON_AddStringToObject(o, "case_id", sl_col(st, c++));
            cJSON_AddStringToObject(o, "target_kind", sl_col(st, c++));
            cJSON_AddStringToObject(o, "target_id", sl_col(st, c++));
            cJSON_AddNumberToObject(o, "x", atof(sl_col(st, c++)));
            cJSON_AddNumberToObject(o, "y", atof(sl_col(st, c++)));
            cJSON_AddStringToObject(o, "floor", sl_col(st, c++));
            cJSON_AddNumberToObject(o, "radius_m", atof(sl_col(st, c++)));
            cJSON_AddNumberToObject(o, "confidence", atof(sl_col(st, c++)));
            cJSON_AddStringToObject(o, "method", sl_col(st, c++));
            cJSON_AddStringToObject(o, "detail", sl_col(st, c++));
            cJSON_AddStringToObject(o, "created_at", sl_col(st, c++));
            cJSON_AddStringToObject(o, "ts", sl_col(st, c++));
            cJSON_AddNumberToObject(o, "vx_mps", atof(sl_col(st, c++)));
            cJSON_AddNumberToObject(o, "vy_mps", atof(sl_col(st, c++)));
            cJSON_AddNumberToObject(o, "speed_mps", atof(sl_col(st, c++)));
            cJSON_AddNumberToObject(o, "course_deg", atof(sl_col(st, c++)));
            cJSON_AddItemToArray(arr, o);
            n++;
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddNumberToObject(resp, "count", n);
    cJSON_AddItemToObject(resp, "estimates", arr);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}


/* ================= action=nl：自然语言/语音语义指令 ================= */
static char* sl_action_nl(cJSON* root, char* err, int ecap) {
    const char* text = sl_jstr(root, "text");
    const char* case_id = sl_jstr(root, "case_id");
    char model_out[16384];
    char lerr[400] = "";
    char sys[1600];
    cJSON* mj = NULL;
    const char* act;
    cJSON* resp = cJSON_CreateObject();
    char user[2400];
    if (!text || !text[0]) { cJSON_Delete(resp); return sl_fail("BAD_REQUEST", "缺少 text（语音/文字指令）", err, ecap); }
    if (!AiHasDeepSeek()) { cJSON_Delete(resp); return sl_fail("AI_UNAVAILABLE", "大模型未配置：无法做语义理解（请配置 DeepSeek API Key）", err, ecap); }
    snprintf(sys, sizeof(sys),
        "你是犀照「应急信号定位」语义指令解析器。只输出严格 JSON："
        "{\"action\":\"solve|latest|scans|barriers|fingerprints|anchors\",\"case_id\":\"\",\"target_kind\":\"wifi|ble|nearlink|\",\"target_id\":\"\",\"use_llm\":true}。"
        "含义：solve=用最近/指定采集求解目标位置（如定位报警人手环/找嫌疑人手机/两台闻简交叉定位/用生命探测与信号融合定位）；"
        "latest=查看最近定位结果；scans=列出最近无线采集；barriers=查看已设置的墙体/障碍衰减；fingerprints=查看指纹库；anchors=查看锚点。"
        "case_id 未知则留空（系统会用当前案件 %s）；target_kind/target_id 只在用户明确给出设备地址/名称时填写，否则留空由系统自动选目标。"
        "不得输出坐标，不得臆造。", case_id[0] ? case_id : "(未提供)");
    snprintf(user, sizeof(user), "用户指令：%s\n当前案件：%s\n当前时间：%lld", text, case_id[0] ? case_id : "", (long long)time(NULL));
    if (!AiJsonSimpleRoleMax("chat", case_id, sys, user, 500, model_out, (int)sizeof(model_out), lerr, (int)sizeof(lerr))) {
        cJSON_Delete(resp);
        {
            char msg[520];
            snprintf(msg, sizeof(msg), "大模型解析失败：%s", lerr[0] ? lerr : "未知错误");
            return sl_fail("AI_ERROR", msg, err, ecap);
        }
    }
    mj = sl_parse_json_loose(model_out);
    if (!mj) { cJSON_Delete(resp); return sl_fail("AI_INVALID_JSON", "大模型输出不是合法 JSON", err, ecap); }
    act = sl_jstr(mj, "action");
    if (strcmp(act, "solve") && strcmp(act, "latest") && strcmp(act, "scans") &&
        strcmp(act, "barriers") && strcmp(act, "fingerprints") && strcmp(act, "anchors")) {
        cJSON_Delete(mj); cJSON_Delete(resp);
        return sl_fail("BAD_INTENT", "未能从指令中识别出可执行的定位动作（支持：定位求解/查看最新定位/列出采集/墙体障碍/指纹库/锚点）", err, ecap);
    }
    {
        const char* cid = sl_jstr(mj, "case_id");
        const char* tk = sl_jstr(mj, "target_kind");
        const char* tid = sl_jstr(mj, "target_id");
        int use_llm = sl_jbool(mj, "use_llm", 1);
        cJSON* args = cJSON_CreateObject();
        char* subreq;
        char* sub;
        cJSON* subj;
        if (!cid[0]) cid = case_id;
        cJSON_AddStringToObject(args, "case_id", cid);
        if (!strcmp(act, "solve")) {
            cJSON_AddBoolToObject(args, "use_llm", use_llm);
            if (tk[0] && tid[0]) { cJSON_AddStringToObject(args, "target_kind", tk); cJSON_AddStringToObject(args, "target_id", tid); }
        } else if (!strcmp(act, "latest") || !strcmp(act, "scans")) {
            cJSON_AddNumberToObject(args, "limit", 10);
        }
        subreq = cJSON_PrintUnformatted(args);
        cJSON_Delete(args);
        sub = XzSigLocAction(act, subreq, err, ecap);
        free(subreq);
        if (!sub) { cJSON_Delete(mj); cJSON_Delete(resp); return NULL; }
        subj = cJSON_Parse(sub);
        {
            cJSON* interp = cJSON_CreateObject();
            cJSON_AddStringToObject(interp, "action", act);
            cJSON_AddStringToObject(interp, "case_id", cid);
            if (tk[0]) cJSON_AddStringToObject(interp, "target_kind", tk);
            if (tid[0]) cJSON_AddStringToObject(interp, "target_id", tid);
            cJSON_AddItemToObject(resp, "interpreted", interp);
        }
        /* ok 必须与子动作结果一致：子动作失败（如 NO_EVIDENCE）时不得假报成功 */
        {
            int subok = (subj && cJSON_IsObject(subj) &&
                         cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(subj, "ok"))) ? 1 : 0;
            cJSON_AddBoolToObject(resp, "ok", subok);
        }
        cJSON_AddStringToObject(resp, "text", text);
        cJSON_AddBoolToObject(resp, "ai_enhanced", 1);
        if (!strcmp(act, "solve")) cJSON_AddStringToObject(resp, "answer", "已按自然语言指令执行定位求解（见 result.estimate）。");
        else if (!strcmp(act, "latest")) cJSON_AddStringToObject(resp, "answer", "已按自然语言指令返回最近定位记录（见 result.estimates）。");
        else if (!strcmp(act, "scans")) cJSON_AddStringToObject(resp, "answer", "已按自然语言指令返回最近无线采集（见 result.scans）。");
        else if (!strcmp(act, "barriers")) cJSON_AddStringToObject(resp, "answer", "已按自然语言指令返回墙体/障碍衰减设置（见 result.barriers）。");
        else if (!strcmp(act, "fingerprints")) cJSON_AddStringToObject(resp, "answer", "已按自然语言指令返回指纹库（见 result.fingerprints）。");
        else cJSON_AddStringToObject(resp, "answer", "已按自然语言指令返回锚点（见 result.anchors）。");
        if (subj) cJSON_AddItemToObject(resp, "result", subj);
        else cJSON_AddStringToObject(resp, "result_raw", sub);
        free(sub);
    }
    cJSON_Delete(mj);
    {
        char* js = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        return js ? js : sl_fail("ERROR", "序列化失败", err, ecap);
    }
}

/* ================= 入口 ================= */
char* XzSigLocAction(const char* action, const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    char* out = NULL;
    if (err && err_cap > 0) err[0] = 0;
    if (!action || !action[0]) return sl_fail("BAD_REQUEST", "缺少 action", err, err_cap);
    if (!g_db) return sl_fail("DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    if (req_json && req_json[0]) root = cJSON_Parse(req_json);
    if (!root) root = cJSON_CreateObject();
    sl_ensure_tables();
    if (!strcmp(action, "ingest")) out = sl_action_ingest(root, err, err_cap);
    else if (!strcmp(action, "scans")) out = sl_action_scans(root, err, err_cap);
    else if (!strcmp(action, "anchor")) out = sl_action_anchor(root, err, err_cap);
    else if (!strcmp(action, "anchors")) out = sl_action_anchors(root, err, err_cap);
    else if (!strcmp(action, "fingerprint")) out = sl_action_fp(root, err, err_cap);
    else if (!strcmp(action, "fingerprints")) out = sl_action_fps(root, err, err_cap);
    else if (!strcmp(action, "barrier")) out = sl_action_barrier(root, err, err_cap);
    else if (!strcmp(action, "barriers")) out = sl_action_barriers(root, err, err_cap);
    else if (!strcmp(action, "solve")) out = sl_action_solve(root, err, err_cap);
    else if (!strcmp(action, "estimates")) out = sl_action_estimates(root, err, err_cap);
    else if (!strcmp(action, "nl")) out = sl_action_nl(root, err, err_cap);
    else out = sl_fail("BAD_ACTION", "未知 action（ingest/scans/anchor/anchors/fingerprint/fingerprints/barrier/barriers/solve/estimates/nl）", err, err_cap);
    cJSON_Delete(root);
    return out;
}
