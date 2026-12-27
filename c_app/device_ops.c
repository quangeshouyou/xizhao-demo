/* 警用无人机 / 机器狗 设备网关：设备注册、实时遥测存储、指令队列与回执。
 * 数据全部落 SQLite（devices / device_telemetry / device_commands），不伪造遥测。 */
#define _CRT_SECURE_NO_WARNINGS
#include "device_ops.h"
#include "db.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

static char* DevOk(cJSON* o) {
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 1);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
static char* DevFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "设备操作失败");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
static const char* JStr2(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int JHas(cJSON* o, const char* k) { return o && cJSON_GetObjectItemCaseSensitive(o, k) != NULL; }
static double JNum2(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsNumber(v)) return v->valuedouble;
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}
static void DevEsc(const char* in, char* out, int cap) {
    if (!out || cap <= 0) return;
    SqlEscape(in ? in : "", out, cap);
}
/* 有界追加 SQL 片段：返回的真实长度可能超过剩余容量，必须夹紧偏移，避免后续写入越界栈缓冲 */
static void DevSqlAdd(char* sql, size_t cap, size_t* off, const char* fmt, ...) {
    if (*off >= cap) { *off = cap - 1; return; }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(sql + *off, cap - *off, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    *off += (size_t)n;
    if (*off >= cap) *off = cap - 1;
}
static void DevNormType(const char* raw, char* out, int cap) {
    if (!out || cap <= 0) return;
    if (!raw) raw = "";
    if (strstr(raw, "dog") || strstr(raw, "机器狗") || strstr(raw, "机器犬") || strstr(raw, "robot")) {
        snprintf(out, cap, "robot_dog");
    } else {
        snprintf(out, cap, "drone");
    }
}
static void DevEnsureTables(void) {
    DbRun("CREATE TABLE IF NOT EXISTS devices(id TEXT PRIMARY KEY, type TEXT, name TEXT, status TEXT, "
          "battery REAL, lat REAL, lng REAL, alt REAL, speed REAL, heading REAL, link TEXT, camera TEXT, "
          "meta TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS device_telemetry(seq INTEGER PRIMARY KEY AUTOINCREMENT, device_id TEXT, ts TEXT, data TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS device_commands(id TEXT PRIMARY KEY, device_id TEXT, action TEXT, params TEXT, "
          "status TEXT DEFAULT 'PENDING', result TEXT, created_at TEXT, acked_at TEXT)", NULL, 0);
}
static void DevAddDeviceFields(cJSON* o, sqlite3_stmt* st) {
    const char* cols[] = { "id", "type", "name", "status", "battery", "lat", "lng", "alt", "speed", "heading",
                           "link", "camera", "meta", "created_at", "updated_at" };
    for (int i = 0; i < 15; i++) {
        if (i >= 4 && i <= 9) {
            { const unsigned char* nv = S.column_text(st, i); cJSON_AddNumberToObject(o, cols[i], nv ? atof((const char*)nv) : 0); }
        } else {
            const unsigned char* v = S.column_text(st, i);
            cJSON_AddStringToObject(o, cols[i], v ? (const char*)v : "");
        }
    }
    cJSON_AddNumberToObject(o, "online", S.column_int(st, 15));
}

static char* DevRegister(cJSON* a) {
    char id[128], name[256], type[32], status[32], now[32];
    const char* rawId = JStr2(a, "id");
    if (!rawId[0]) rawId = JStr2(a, "device_id");
    if (!rawId[0]) rawId = JStr2(a, "deviceId");
    if (rawId[0]) snprintf(id, sizeof(id), "%s", rawId);
    else NewId("dev", id, (int)sizeof(id));
    const char* rawType = JStr2(a, "type");
    if (!rawType[0]) rawType = JStr2(a, "kind");
    DevNormType(rawType, type, sizeof(type));
    const char* nm = JStr2(a, "name");
    if (!nm[0]) nm = id;
    snprintf(name, sizeof(name), "%s", nm);
    const char* stt = JStr2(a, "status");
    snprintf(status, sizeof(status), "%s", stt[0] ? stt : "IDLE");
    NowStr(now, sizeof(now));
    const char* ps[6] = { id, type, name, status, now, now };
    DbRun("INSERT INTO devices(id,type,name,status,created_at,updated_at) VALUES(?,?,?,?,?,?) "
          "ON CONFLICT(id) DO UPDATE SET type=excluded.type, name=excluded.name, updated_at=excluded.updated_at",
          ps, 6);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "type", type);
    cJSON_AddStringToObject(o, "name", name);
    cJSON_AddStringToObject(o, "message", "设备已登记");
    return DevOk(o);
}

static char* DevTelemetry(cJSON* a) {
    char id[128], now[32], sql[2048], esc[4096], idEsc[256];
    const char* rawId = JStr2(a, "id");
    if (!rawId[0]) rawId = JStr2(a, "device_id");
    if (!rawId[0]) rawId = JStr2(a, "deviceId");
    if (!rawId[0]) return DevFail("缺少设备 id");
    snprintf(id, sizeof(id), "%s", rawId);
    DevEsc(id, idEsc, (int)sizeof(idEsc));
    NowStr(now, sizeof(now));
    int exists = DbInt("SELECT COUNT(*) FROM devices WHERE id=?", (const char*[]){ id }, 1);
    if (exists == 0) {
        char* rg = DevRegister(a);
        if (rg) free(rg);
    }
    size_t off = 0;
    DevSqlAdd(sql, sizeof(sql), &off, "UPDATE devices SET updated_at='%s'", now);
    if (JHas(a, "status")) {
        DevEsc(JStr2(a, "status"), esc, sizeof(esc));
        DevSqlAdd(sql, sizeof(sql), &off, ", status='%s'", esc);
    }
    const char* nums[] = { "battery", "lat", "lng", "alt", "speed", "heading" };
    for (int i = 0; i < 6; i++) {
        if (JHas(a, nums[i])) DevSqlAdd(sql, sizeof(sql), &off, ", %s=%.6f", nums[i], JNum2(a, nums[i], 0));
    }
    if (JHas(a, "link")) {
        DevEsc(JStr2(a, "link"), esc, sizeof(esc));
        DevSqlAdd(sql, sizeof(sql), &off, ", link='%s'", esc);
    }
    if (JHas(a, "camera")) {
        DevEsc(JStr2(a, "camera"), esc, sizeof(esc));
        DevSqlAdd(sql, sizeof(sql), &off, ", camera='%s'", esc);
    }
    if (JHas(a, "meta")) {
        cJSON* mv = cJSON_GetObjectItemCaseSensitive(a, "meta");
        char* ms = NULL;
        if (mv && cJSON_IsString(mv)) ms = cJSON_GetStringValue(mv);
        else if (mv) ms = cJSON_PrintUnformatted(mv);
        if (ms) {
            DevEsc(ms, esc, sizeof(esc));
            DevSqlAdd(sql, sizeof(sql), &off, ", meta='%s'", esc);
            if (!mv || !cJSON_IsString(mv)) free(ms);
        }
    }
    DevSqlAdd(sql, sizeof(sql), &off, " WHERE id='%s'", idEsc);
    DbRun(sql, NULL, 0);
    {
        char* full = cJSON_PrintUnformatted(a);
        const char* dps[3];
        char trunc[8001];
        snprintf(trunc, sizeof(trunc), "%s", full ? full : "{}");
        dps[0] = id; dps[1] = now; dps[2] = trunc;
        DbRun("INSERT INTO device_telemetry(device_id,ts,data) VALUES(?,?,?)", dps, 3);
        if (full) free(full);
    }
    DbRun("DELETE FROM device_telemetry WHERE device_id=? AND seq NOT IN (SELECT seq FROM device_telemetry WHERE device_id=? ORDER BY seq DESC LIMIT 300)",
          (const char*[]){ id, id }, 2);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "ts", now);
    return DevOk(o);
}

static char* DevList(void) {
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT id,type,name,status,battery,lat,lng,alt,speed,heading,link,camera,meta,created_at,updated_at,"
        "CASE WHEN (strftime('%s','now','localtime') - strftime('%s',updated_at)) <= 15 THEN 1 ELSE 0 END "
        "FROM devices ORDER BY updated_at DESC", -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            DevAddDeviceFields(o, st);
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "devices", arr);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    return DevOk(root);
}

static char* DevStatus(cJSON* a) {
    const char* id = JStr2(a, "id");
    if (!id[0]) id = JStr2(a, "device_id");
    if (!id[0]) return DevFail("缺少设备 id");
    cJSON* dev = NULL;
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db,
        "SELECT id,type,name,status,battery,lat,lng,alt,speed,heading,link,camera,meta,created_at,updated_at,"
        "CASE WHEN (strftime('%s','now','localtime') - strftime('%s',updated_at)) <= 15 THEN 1 ELSE 0 END "
        "FROM devices WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) { dev = cJSON_CreateObject(); DevAddDeviceFields(dev, st); }
        S.finalize(st);
    }
    if (!dev) return DevFail("设备不存在");
    cJSON* arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db, "SELECT seq,ts,data FROM device_telemetry WHERE device_id=? ORDER BY seq DESC LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "seq", S.column_int(st, 0));
            const unsigned char* ts = S.column_text(st, 1);
            const unsigned char* data = S.column_text(st, 2);
            cJSON_AddStringToObject(o, "ts", ts ? (const char*)ts : "");
            cJSON_AddStringToObject(o, "data", data ? (const char*)data : "");
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "device", dev);
    cJSON_AddItemToObject(root, "telemetry", arr);
    return DevOk(root);
}

static char* DevCommand(cJSON* a) {
    char did[128], name[256], type[32], action[64], cid[64], now[32], esc[4096];
    const char* rawId = JStr2(a, "device_id");
    if (!rawId[0]) rawId = JStr2(a, "id");
    const char* act = JStr2(a, "action");
    if (!act[0]) return DevFail("缺少 action");
    snprintf(action, sizeof(action), "%s", act);
    /* 设备解析：指定 device_id/name 时只按 id/name 精确匹配（避免被类型规则误配到其他设备）；
     * 未指定时按显式 type（缺省 drone）选择最近在线/最近更新的设备 */
    type[0] = 0;
    {
        const char* targ = JStr2(a, "type");
        if (targ[0]) DevNormType(targ, type, sizeof(type));
        else if (!rawId[0]) DevNormType("drone", type, sizeof(type));
    }
    sqlite3_stmt* st = NULL;
    const char* key = rawId[0] ? rawId : "";
    const char* sql2 = rawId[0]
        ? "SELECT id,name FROM devices WHERE (id=? OR name=?) "
          "ORDER BY (strftime('%s','now','localtime') - strftime('%s',updated_at)) ASC, updated_at DESC LIMIT 1"
        : "SELECT id,name FROM devices WHERE type=? "
          "ORDER BY (strftime('%s','now','localtime') - strftime('%s',updated_at)) ASC, updated_at DESC LIMIT 1";
    if (S.prepare_v2(g_db, sql2, -1, &st, NULL) == SQLITE_OK) {
        if (rawId[0]) {
            S.bind_text(st, 1, key, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, key, -1, SQLITE_TRANSIENT);
        } else {
            S.bind_text(st, 1, type, -1, SQLITE_TRANSIENT);
        }
        if (S.step(st) == SQLITE_ROW) {
            const unsigned char* v = S.column_text(st, 0); snprintf(did, sizeof(did), "%s", v ? (const char*)v : "");
            v = S.column_text(st, 1); snprintf(name, sizeof(name), "%s", v ? (const char*)v : "");
        }
        S.finalize(st);
    }
    if (!did[0]) return DevFail("未找到匹配的设备（请先登记或由设备上报遥测）");
    NewId("cmd", cid, (int)sizeof(cid));
    NowStr(now, sizeof(now));
    cJSON* pv = cJSON_GetObjectItemCaseSensitive(a, "params");
    char* ps = pv ? cJSON_PrintUnformatted(pv) : NULL;
    snprintf(esc, sizeof(esc), "%s", ps ? ps : "{}");
    if (ps) free(ps);
    const char* ip[6] = { cid, did, action, esc, now, "" };
    DbRun("INSERT INTO device_commands(id,device_id,action,params,status,result,created_at) VALUES(?,?,?,?,'PENDING','',?)", ip, 5);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "command_id", cid);
    cJSON_AddStringToObject(o, "device_id", did);
    cJSON_AddStringToObject(o, "device_name", name);
    cJSON_AddStringToObject(o, "action", action);
    char msg[320];
    snprintf(msg, sizeof(msg), "已向 %s 下发指令 %s，等待设备执行回执", name, action);
    cJSON_AddStringToObject(o, "message", msg);
    return DevOk(o);
}

static char* DevCommands(cJSON* a) {
    const char* id = JStr2(a, "id");
    if (!id[0]) id = JStr2(a, "device_id");
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    const char* sql = id[0]
        ? "SELECT id,device_id,action,params,status,result,created_at,acked_at FROM device_commands WHERE device_id=? AND status IN ('PENDING','DELIVERED') ORDER BY created_at ASC LIMIT 100"
        : "SELECT id,device_id,action,params,status,result,created_at,acked_at FROM device_commands WHERE status='PENDING' ORDER BY created_at ASC LIMIT 100";
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (id[0]) S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            const char* cols[] = { "id", "device_id", "action", "params", "status", "result", "created_at", "acked_at" };
            for (int i = 0; i < 8; i++) {
                const unsigned char* v = S.column_text(st, i);
                cJSON_AddStringToObject(o, cols[i], v ? (const char*)v : "");
            }
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "commands", arr);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    return DevOk(root);
}

static char* DevAck(cJSON* a) {
    const char* cid = JStr2(a, "command_id");
    if (!cid[0]) cid = JStr2(a, "id");
    if (!cid[0]) return DevFail("缺少 command_id");
    const char* stt = JStr2(a, "status");
    if (!stt[0]) stt = "DONE";
    char now[32]; NowStr(now, sizeof(now));
    char esc[2048]; DevEsc(JStr2(a, "result"), esc, sizeof(esc));
    const char* ps[4] = { stt, esc, now, cid };
    DbRunEx("UPDATE device_commands SET status=?, result=?, acked_at=? WHERE id=?", ps, 4, NULL);
    DbRunEx("UPDATE devices SET updated_at=? WHERE id=(SELECT device_id FROM device_commands WHERE id=?)", (const char*[]){ now, cid }, 2, NULL);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "command_id", cid);
    cJSON_AddStringToObject(o, "status", stt);
    return DevOk(o);
}

static char* DevRemove(cJSON* a) {
    const char* id = JStr2(a, "id");
    if (!id[0]) id = JStr2(a, "device_id");
    if (!id[0]) return DevFail("缺少设备 id");
    DbRun("DELETE FROM devices WHERE id=?", (const char*[]){ id }, 1);
    DbRun("DELETE FROM device_telemetry WHERE device_id=?", (const char*[]){ id }, 1);
    DbRun("DELETE FROM device_commands WHERE device_id=?", (const char*[]){ id }, 1);
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", id);
    cJSON_AddStringToObject(o, "message", "设备已移除");
    return DevOk(o);
}

char* DeviceOpsHandle(const char* op, const char* args_json) {
    if (!g_db) return DevFail("数据库未就绪");
    if (!op || !op[0]) return DevFail("缺少操作");
    DbLock();
    DevEnsureTables();
    cJSON* a = (args_json && args_json[0]) ? cJSON_Parse(args_json) : cJSON_CreateObject();
    if (!a) a = cJSON_CreateObject();
    char* res = NULL;
    if (!strcmp(op, "list")) res = DevList();
    else if (!strcmp(op, "register")) res = DevRegister(a);
    else if (!strcmp(op, "telemetry")) res = DevTelemetry(a);
    else if (!strcmp(op, "status")) res = DevStatus(a);
    else if (!strcmp(op, "command")) res = DevCommand(a);
    else if (!strcmp(op, "commands")) res = DevCommands(a);
    else if (!strcmp(op, "ack")) res = DevAck(a);
    else if (!strcmp(op, "remove")) res = DevRemove(a);
    else res = DevFail("未知设备操作");
    if (a) cJSON_Delete(a);
    DbUnlock();
    return res;
}
