/* xz_equip.c - 犀照 · 警用装备智能中枢（详见 xz_equip.h 契约） */
#define _CRT_SECURE_NO_WARNINGS
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "ai.h"
#include "httpjson.h"
#include "xz_equip.h"
#include "xz_sigloc.h"
#include "xz_clues.h"
#include "db.h"

#define EQ_MAX_DEV 80

typedef struct {
    const char* id;
    const char* label;
    const char* group;
    const char* desc;
    const char* protocols;
    const char* actions;
} EquipCat;

static const EquipCat EQ_CATS[] = {
    {"pda", "移动警务终端/警务通/PDA", "移动终端", "移动警务终端、背夹：信号扫描、证件识别、扫码、打印、位置上报、紧急求助", "http,android,ble,nfc,usb,sim,queue", "signal_scan,identify_card,scan_qr,print_ticket,report_location,panic,locate"},
    {"bodycam", "5G/4G智能执法记录仪", "单兵视音频", "实时图传、录像、拍照、定位、SOS 确认、车牌/人脸抓拍（GA/T 947/1987、GB/T 28181、GA/T 1400 网关）", "http,rtsp,gb28181,gat1400,sim,queue", "record_start,record_stop,snapshot,live_stream,locate,sos_ack"},
    {"ptz_ball", "4G/5G移动布控球", "移动监控", "云台控制、变焦、录像、抓拍、车牌/人脸布控（RTSP/ONVIF/GB28181/SIP）", "http,rtsp,gb28181,onvif,sim,queue", "ptz_move,zoom,snapshot,record_start,record_stop,locate,track_plate,track_face"},
    {"drone", "警用无人机", "空中装备", "起飞、降落、返航、悬停、航点、云台、热成像、喊话、图传（SDK/RTMP/GB28181）", "http,rtsp,gb28181,sdk,sim,queue", "takeoff,land,rth,hover,goto,gimbal,snapshot,record_start,record_stop,thermal_scan,megaphone,locate"},
    {"robot_dog", "警用机器狗", "地面机器人", "站立、行进、巡逻、拍照、录像、定位", "http,sdk,sim,queue", "stand,lie,forward,back,left,right,patrol,snapshot,record_start,record_stop,stop,locate"},
    {"robot_boat", "智能感知艇/无人船", "水域装备", "下水、航点巡航、声呐扫描、拍照、返航", "http,sdk,sim,queue", "launch,navigate,return,snapshot,sonar_scan,stop,locate"},
    {"life_detector", "雷达/音视频生命探测仪", "搜救探测", "穿墙/多目标生命探测、二维定位、音视频探头（WiFi/USB/SDK）", "http,wifi,usb,sdk,sim,queue", "scan,locate,snapshot,stop"},
    {"thermal", "红外热成像仪", "搜救探测", "热成像、热点追踪、拍照、录像", "http,rtsp,sdk,sim,queue", "snapshot,thermal_scan,record_start,record_stop,stop,locate"},
    {"ar_glasses", "警用AR眼镜/智能头盔", "单兵智能", "第一视角、人脸车牌识别、地图/指令投射、协作分发", "http,sdk,android,sim,queue", "display_push,snapshot,identify_person,locate,record_start"},
    {"e_anklet", "电子脚环", "管控装备", "实时定位、电子围栏、报警确认、震动提醒（BLE/UWB/北斗）", "http,ble,uwb,sim,queue", "locate,fence_set,alarm_ack,buzz"},
    {"beacon", "蓝牙肩灯/信标", "单兵定位", "信标广播、闪烁、求救、定位", "http,ble,sim,queue", "beacon_on,beacon_off,locate,flash,sos"},
    {"pdt_radio", "PDT数字集群/公网PoC对讲机", "通信装备", "对讲、短消息、定位、紧急呼叫（PDT 350M/PoC/SDK）", "http,ble,sdk,sim,queue", "ptt_on,ptt_off,locate,message_send,sos"},
    {"vehicle", "智能警车/车载终端", "车辆装备", "定位、警灯警报、车载图传、录像、OBD 读取", "http,rtsp,gb28181,sim,queue", "locate,siren,record_start,live_stream,obd_read"},
    {"mobile_command", "移动指挥车/单兵图传", "通信装备", "图传、录像、定位、语音广播", "http,rtsp,gb28181,sim,queue", "live_stream,record_start,locate,broadcast"},
    {"ims_detector", "毒品/爆炸物检测仪", "检测装备", "痕量采样检测、结果获取（IMS/拉曼）", "http,usb,ble,sim,queue", "sample_scan,result_get,locate"},
    {"alcohol_tester", "酒精检测仪", "检测装备", "呼气检测、结果获取", "http,ble,usb,sim,queue", "test,result_get,locate"},
    {"id_reader", "身份证阅读器/指纹采集", "信息采集", "身份证读取、指纹采集、人像采集", "http,usb,nfc,pcsc,sim,queue", "read_id,fingerprint,portrait"},
    {"phone_forensics", "手机取证/电子数据设备", "取证装备", "手机数据提取、分析与导出", "http,usb,sdk,sim,queue", "analyze,export"},
    {"uwb_anchor", "UWB/室内定位基站", "定位基础设施", "UWB 测距、锚点校准、信标", "http,uwb,ble,sim,queue", "locate,calibrate,beacon"},
    {"gateway", "视图库/接处警/情指行平台网关", "平台对接", "警情同步、视图推送、报警拉取", "http,rest,sim,queue", "sync_case,push_view,pull_alarm"},
    {"custom", "自定义设备", "其他", "自定义能力清单（capabilities 字段）", "http,sim,queue", "ping,status,locate,stop"}
};
#define EQ_NCAT ((int)(sizeof(EQ_CATS) / sizeof(EQ_CATS[0])))

typedef struct {
    char id[96], case_id[128], category[32], name[128], vendor[64], model[64];
    char protocol[32], endpoint[512], token[256], status[32];
    char battery[32], lat[32], lng[32], alt[32], x[32], y[32], heading[32], speed[32];
    char capabilities[256], meta[1024], created_at[32], updated_at[32];
    int found;
} EquipDev;

static void eq_copy(char* out, int cap, const char* in) {
    int n;
    if (cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    n = (int)strlen(in);
    if (n > cap - 1) n = cap - 1;
    memcpy(out, in, (size_t)n);
    out[n] = 0;
}
static const char* eq_jstr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static double eq_jnum(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsNumber(v)) return v->valuedouble;
    if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    return def;
}
static int eq_jbool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v && cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (v && cJSON_IsNumber(v)) return v->valuedouble != 0;
    if (v && cJSON_IsString(v) && v->valuestring) {
        if (!_stricmp(v->valuestring, "true") || !_stricmp(v->valuestring, "1")) return 1;
        if (!_stricmp(v->valuestring, "false") || !_stricmp(v->valuestring, "0")) return 0;
    }
    return def;
}
static char* eq_fail(const char* code, const char* msg, char* err, int ecap) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(o, "message", msg ? msg : "装备处理失败");
    if (err && ecap > 0) eq_copy(err, ecap, msg ? msg : "装备处理失败");
    { char* s = cJSON_PrintUnformatted(o); cJSON_Delete(o); return s ? s : _strdup("{\"ok\":false}"); }
}
static cJSON* eq_fail_obj(const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(o, "message", msg ? msg : "装备处理失败");
    return o;
}
static void eq_bind(sqlite3_stmt* st, int i, const char* v) { S.bind_text(st, i, v ? v : "", -1, SQLITE_TRANSIENT); }
static const char* eq_col(sqlite3_stmt* st, int i) { const unsigned char* p = S.column_text(st, i); return p ? (const char*)p : ""; }
static char* eq_print(cJSON* o) { char* s = cJSON_PrintUnformatted(o); cJSON_Delete(o); return s ? s : _strdup("{\"ok\":false}"); }
static int eq_add_evidence_record(const char* case_id, const char* type, const char* source, const char* desc, const char* hash_seed, char* out_id, int idcap);
static int eq_add_clue_record(const char* case_id, const char* kind, const char* label, cJSON* payload, char* out_id, int idcap);
static int eq_add_todo_record(const char* case_id, const char* title, const char* priority, const char* meta_json, char* out_id, int idcap);

static void eq_exec_raw(const char* sql) {
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) { S.step(st); S.finalize(st); }
}
static void eq_tables(void) {
    DbLock();
    eq_exec_raw("CREATE TABLE IF NOT EXISTS equip_devices(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', category TEXT DEFAULT 'custom', name TEXT DEFAULT '', vendor TEXT DEFAULT '', model TEXT DEFAULT '', protocol TEXT DEFAULT 'queue', endpoint TEXT DEFAULT '', token TEXT DEFAULT '', status TEXT DEFAULT 'IDLE', battery TEXT DEFAULT '', lat TEXT DEFAULT '', lng TEXT DEFAULT '', alt TEXT DEFAULT '', x TEXT DEFAULT '', y TEXT DEFAULT '', heading TEXT DEFAULT '', speed TEXT DEFAULT '', capabilities TEXT DEFAULT '', meta TEXT DEFAULT '', created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')");
    eq_exec_raw("CREATE TABLE IF NOT EXISTS equip_telemetry(seq INTEGER PRIMARY KEY AUTOINCREMENT, device_id TEXT, ts TEXT, data TEXT)");
    eq_exec_raw("CREATE TABLE IF NOT EXISTS equip_commands(id TEXT PRIMARY KEY, device_id TEXT, mission_id TEXT DEFAULT '', action TEXT, params TEXT, status TEXT, result TEXT, created_at TEXT, dispatched_at TEXT DEFAULT '', acked_at TEXT DEFAULT '')");
    eq_exec_raw("CREATE TABLE IF NOT EXISTS equip_missions(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', goal TEXT DEFAULT '', title TEXT DEFAULT '', status TEXT DEFAULT '', plan TEXT DEFAULT '[]', results TEXT DEFAULT '[]', report TEXT DEFAULT '', created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')");
    eq_exec_raw("CREATE TABLE IF NOT EXISTS equip_events(id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', kind TEXT DEFAULT '', device_id TEXT DEFAULT '', severity TEXT DEFAULT 'info', message TEXT DEFAULT '', created_at TEXT DEFAULT '', handled TEXT DEFAULT '0')");
    DbUnlock();
}

static const EquipCat* eq_find_cat(const char* id) {
    int i;
    for (i = 0; i < EQ_NCAT; i++) if (!_stricmp(EQ_CATS[i].id, id ? id : "")) return &EQ_CATS[i];
    return NULL;
}
static void eq_norm_cat(const char* raw, char* out, int cap) {
    const char* t = raw ? raw : "";
    if (!t[0]) { eq_copy(out, cap, "custom"); return; }
    if (!_stricmp(t, "pda") || strstr(t, "警务通") || strstr(t, "PDA") || strstr(t, "移动警务") || strstr(t, "mobile")) { eq_copy(out, cap, "pda"); return; }
    if (strstr(t, "bodycam") || strstr(t, "记录仪") || strstr(t, "camera")) { eq_copy(out, cap, "bodycam"); return; }
    if (strstr(t, "ptz") || strstr(t, "布控球") || strstr(t, "ball")) { eq_copy(out, cap, "ptz_ball"); return; }
    if (strstr(t, "drone") || strstr(t, "无人机") || strstr(t, "uav")) { eq_copy(out, cap, "drone"); return; }
    if (strstr(t, "dog") || strstr(t, "机器狗") || strstr(t, "robot")) { eq_copy(out, cap, "robot_dog"); return; }
    if (strstr(t, "boat") || strstr(t, "无人船") || strstr(t, "感知艇")) { eq_copy(out, cap, "robot_boat"); return; }
    if (strstr(t, "life") || strstr(t, "生命探测")) { eq_copy(out, cap, "life_detector"); return; }
    if (strstr(t, "thermal") || strstr(t, "热成像")) { eq_copy(out, cap, "thermal"); return; }
    if (strstr(t, "glass") || strstr(t, "AR") || strstr(t, "头盔")) { eq_copy(out, cap, "ar_glasses"); return; }
    if (strstr(t, "anklet") || strstr(t, "脚环")) { eq_copy(out, cap, "e_anklet"); return; }
    if (strstr(t, "beacon") || strstr(t, "肩灯") || strstr(t, "信标")) { eq_copy(out, cap, "beacon"); return; }
    if (strstr(t, "pdt") || strstr(t, "对讲")) { eq_copy(out, cap, "pdt_radio"); return; }
    if (strstr(t, "vehicle") || strstr(t, "警车") || strstr(t, "car")) { eq_copy(out, cap, "vehicle"); return; }
    if (strstr(t, "command") || strstr(t, "指挥车") || strstr(t, "图传")) { eq_copy(out, cap, "mobile_command"); return; }
    if (strstr(t, "ims") || strstr(t, "drug") || strstr(t, "爆炸") || strstr(t, "毒品") || strstr(t, "拉曼")) { eq_copy(out, cap, "ims_detector"); return; }
    if (strstr(t, "alcohol") || strstr(t, "酒精")) { eq_copy(out, cap, "alcohol_tester"); return; }
    if (strstr(t, "id_reader") || strstr(t, "身份证") || strstr(t, "finger") || strstr(t, "指纹")) { eq_copy(out, cap, "id_reader"); return; }
    if (strstr(t, "forensic") || strstr(t, "取证") || strstr(t, "phone")) { eq_copy(out, cap, "phone_forensics"); return; }
    if (strstr(t, "uwb") || strstr(t, "基站")) { eq_copy(out, cap, "uwb_anchor"); return; }
    if (strstr(t, "gateway") || strstr(t, "视图库") || strstr(t, "接处警") || strstr(t, "情指")) { eq_copy(out, cap, "gateway"); return; }
    if (eq_find_cat(t)) { eq_copy(out, cap, t); return; }
    eq_copy(out, cap, "custom");
}
static const char* eq_action_label(const char* a) {
    static const char* const P[][2] = {
        {"takeoff", "起飞"}, {"land", "降落"}, {"rth", "返航"}, {"hover", "悬停"}, {"goto", "飞往/前往"}, {"gimbal", "云台调节"},
        {"snapshot", "抓拍"}, {"record_start", "开始录像"}, {"record_stop", "停止录像"}, {"thermal_scan", "热成像扫描"}, {"megaphone", "喊话"},
        {"locate", "定位"}, {"stand", "站立"}, {"lie", "趴下"}, {"forward", "前进"}, {"back", "后退"}, {"left", "左转"}, {"right", "右转"},
        {"patrol", "巡逻"}, {"stop", "停止"}, {"launch", "下水"}, {"navigate", "航行"}, {"return", "返航"}, {"sonar_scan", "声呐扫描"},
        {"scan", "生命探测扫描"}, {"display_push", "推送显示"}, {"identify_person", "人员识别"}, {"fence_set", "设置电子围栏"},
        {"alarm_ack", "确认报警"}, {"buzz", "震动提醒"}, {"beacon_on", "开启信标"}, {"beacon_off", "关闭信标"}, {"flash", "闪烁"},
        {"sos", "紧急求助"}, {"ptt_on", "发起对讲"}, {"ptt_off", "结束对讲"}, {"message_send", "发送短消息"}, {"siren", "警灯警报"},
        {"obd_read", "读取OBD"}, {"live_stream", "实时图传"}, {"broadcast", "语音广播"}, {"sample_scan", "采样检测"}, {"result_get", "读取结果"},
        {"test", "检测"}, {"read_id", "读取身份证"}, {"fingerprint", "采集指纹"}, {"portrait", "采集人像"}, {"analyze", "数据提取分析"},
        {"export", "导出"}, {"calibrate", "锚点校准"}, {"beacon", "信标"}, {"sync_case", "同步案件"}, {"push_view", "推送视图"},
        {"pull_alarm", "拉取警情"}, {"ptz_move", "云台转动"}, {"zoom", "变焦"}, {"track_plate", "车牌布控"}, {"track_face", "人脸布控"},
        {"signal_scan", "无线信号扫描"}, {"identify_card", "读取证件"}, {"scan_qr", "扫码"}, {"print_ticket", "打印凭条"},
        {"report_location", "上报位置"}, {"panic", "一键告警"}, {"sos_ack", "SOS确认"}, {"ping", "连通性"}, {"status", "状态查询"}
    };
    int i;
    for (i = 0; i < (int)(sizeof(P) / sizeof(P[0])); i++) if (!strcmp(P[i][0], a ? a : "")) return P[i][1];
    return a ? a : "";
}
static int eq_csv_has(const char* csv, const char* key) {
    const char* p = csv ? csv : "";
    size_t kl = strlen(key ? key : "");
    if (!kl) return 0;
    while (*p) {
        const char* q = strchr(p, ',');
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len == kl && !_strnicmp(p, key, kl)) return 1;
        if (!q) break;
        p = q + 1;
    }
    return 0;
}
static int eq_cat_can(const EquipCat* c, const char* action) {
    if (!c || !action || !action[0]) return 0;
    if (!strcmp(action, "ping") || !strcmp(action, "status") || !strcmp(action, "stream_probe")) return 1;
    return eq_csv_has(c->actions, action);
}
static int eq_dev_can(const EquipDev* d, const char* action) {
    const EquipCat* c = eq_find_cat(d->category);
    if (eq_cat_can(c, action)) return 1;
    return eq_csv_has(d->capabilities, action);
}

static void eq_row_to_dev(sqlite3_stmt* st, EquipDev* d) {
    memset(d, 0, sizeof(*d));
    eq_copy(d->id, sizeof(d->id), eq_col(st, 0));
    eq_copy(d->case_id, sizeof(d->case_id), eq_col(st, 1));
    eq_copy(d->category, sizeof(d->category), eq_col(st, 2));
    eq_copy(d->name, sizeof(d->name), eq_col(st, 3));
    eq_copy(d->vendor, sizeof(d->vendor), eq_col(st, 4));
    eq_copy(d->model, sizeof(d->model), eq_col(st, 5));
    eq_copy(d->protocol, sizeof(d->protocol), eq_col(st, 6));
    eq_copy(d->endpoint, sizeof(d->endpoint), eq_col(st, 7));
    eq_copy(d->token, sizeof(d->token), eq_col(st, 8));
    eq_copy(d->status, sizeof(d->status), eq_col(st, 9));
    eq_copy(d->battery, sizeof(d->battery), eq_col(st, 10));
    eq_copy(d->lat, sizeof(d->lat), eq_col(st, 11));
    eq_copy(d->lng, sizeof(d->lng), eq_col(st, 12));
    eq_copy(d->alt, sizeof(d->alt), eq_col(st, 13));
    eq_copy(d->x, sizeof(d->x), eq_col(st, 14));
    eq_copy(d->y, sizeof(d->y), eq_col(st, 15));
    eq_copy(d->heading, sizeof(d->heading), eq_col(st, 16));
    eq_copy(d->speed, sizeof(d->speed), eq_col(st, 17));
    eq_copy(d->capabilities, sizeof(d->capabilities), eq_col(st, 18));
    eq_copy(d->meta, sizeof(d->meta), eq_col(st, 19));
    eq_copy(d->created_at, sizeof(d->created_at), eq_col(st, 20));
    eq_copy(d->updated_at, sizeof(d->updated_at), eq_col(st, 21));
    d->found = d->id[0] ? 1 : 0;
}
static const char* EQ_SELECT_COLS =
    "id,case_id,category,name,vendor,model,protocol,endpoint,token,status,battery,lat,lng,alt,x,y,heading,speed,capabilities,meta,created_at,updated_at";
static int eq_dev_load(const char* id, EquipDev* d) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    memset(d, 0, sizeof(*d));
    if (!id || !id[0]) return 0;
    DbLock();
    {
        char sql[512];
        snprintf(sql, sizeof(sql), "SELECT %s FROM equip_devices WHERE id=?", EQ_SELECT_COLS);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, id);
            if (S.step(st) == SQLITE_ROW) { eq_row_to_dev(st, d); ok = 1; }
            S.finalize(st);
        }
    }
    DbUnlock();
    return ok;
}
static int eq_dev_save(EquipDev* d) {
    sqlite3_stmt* st = NULL;
    int ok = 0;
    const char* sql = "INSERT INTO equip_devices(id,case_id,category,name,vendor,model,protocol,endpoint,token,status,battery,lat,lng,alt,x,y,heading,speed,capabilities,meta,created_at,updated_at) "
                      "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) ON CONFLICT(id) DO UPDATE SET case_id=excluded.case_id,category=excluded.category,name=excluded.name,"
                      "vendor=excluded.vendor,model=excluded.model,protocol=excluded.protocol,endpoint=excluded.endpoint,token=excluded.token,status=excluded.status,"
                      "battery=excluded.battery,lat=excluded.lat,lng=excluded.lng,alt=excluded.alt,x=excluded.x,y=excluded.y,heading=excluded.heading,speed=excluded.speed,"
                      "capabilities=excluded.capabilities,meta=excluded.meta,updated_at=excluded.updated_at";
    if (!d->created_at[0]) NowStr(d->created_at, (int)sizeof(d->created_at));
    if (!d->updated_at[0]) NowStr(d->updated_at, (int)sizeof(d->updated_at));
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        int i = 1;
        eq_bind(st, i++, d->id); eq_bind(st, i++, d->case_id); eq_bind(st, i++, d->category); eq_bind(st, i++, d->name);
        eq_bind(st, i++, d->vendor); eq_bind(st, i++, d->model); eq_bind(st, i++, d->protocol); eq_bind(st, i++, d->endpoint);
        eq_bind(st, i++, d->token); eq_bind(st, i++, d->status); eq_bind(st, i++, d->battery); eq_bind(st, i++, d->lat);
        eq_bind(st, i++, d->lng); eq_bind(st, i++, d->alt); eq_bind(st, i++, d->x); eq_bind(st, i++, d->y);
        eq_bind(st, i++, d->heading); eq_bind(st, i++, d->speed); eq_bind(st, i++, d->capabilities); eq_bind(st, i++, d->meta);
        eq_bind(st, i++, d->created_at); eq_bind(st, i++, d->updated_at);
        if (S.step(st) == SQLITE_DONE) ok = 1;
        S.finalize(st);
    }
    DbUnlock();
    return ok;
}
static int eq_load_all(EquipDev* arr, int cap, const char* case_id, const char* category) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    char sql[1024];
    snprintf(sql, sizeof(sql), "SELECT %s FROM equip_devices ORDER BY updated_at DESC, id LIMIT 120", EQ_SELECT_COLS);
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW && n < cap) {
            EquipDev d;
            eq_row_to_dev(st, &d);
            if (case_id && case_id[0] && strcmp(d.case_id, case_id)) continue;
            if (category && category[0] && strcmp(d.category, category)) continue;
            arr[n++] = d;
        }
        S.finalize(st);
    }
    DbUnlock();
    return n;
}
static int eq_is_online_db(const char* id) {
    sqlite3_stmt* st = NULL;
    int online = 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT CASE WHEN (strftime('%s','now','localtime') - strftime('%s',updated_at)) <= 90 THEN 1 ELSE 0 END FROM equip_devices WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, id);
        if (S.step(st) == SQLITE_ROW) online = S.column_int(st, 0);
        S.finalize(st);
    }
    DbUnlock();
    return online;
}
static void eq_dev_add(cJSON* o, const EquipDev* d) {
    const EquipCat* c = eq_find_cat(d->category);
    cJSON* acts = cJSON_CreateArray();
    const char* csv = c ? c->actions : "ping,status";
    const char* p = csv;
    while (p && *p) {
        const char* q = strchr(p, ',');
        char tok[48];
        size_t len = q ? (size_t)(q - p) : strlen(p);
        if (len > sizeof(tok) - 1) len = sizeof(tok) - 1;
        memcpy(tok, p, len); tok[len] = 0;
        if (tok[0]) {
            cJSON* ao = cJSON_CreateObject();
            cJSON_AddStringToObject(ao, "id", tok);
            cJSON_AddStringToObject(ao, "label", eq_action_label(tok));
            cJSON_AddItemToArray(acts, ao);
        }
        if (!q) break;
        p = q + 1;
    }
    cJSON_AddStringToObject(o, "id", d->id);
    cJSON_AddStringToObject(o, "case_id", d->case_id);
    cJSON_AddStringToObject(o, "category", d->category);
    cJSON_AddStringToObject(o, "category_label", c ? c->label : d->category);
    cJSON_AddStringToObject(o, "group", c ? c->group : "其他");
    cJSON_AddStringToObject(o, "name", d->name);
    cJSON_AddStringToObject(o, "vendor", d->vendor);
    cJSON_AddStringToObject(o, "model", d->model);
    cJSON_AddStringToObject(o, "protocol", d->protocol);
    cJSON_AddStringToObject(o, "endpoint", d->endpoint);
    cJSON_AddStringToObject(o, "status", d->status);
    if (d->battery[0]) cJSON_AddNumberToObject(o, "battery", atof(d->battery));
    if (d->lat[0]) cJSON_AddNumberToObject(o, "lat", atof(d->lat));
    if (d->lng[0]) cJSON_AddNumberToObject(o, "lng", atof(d->lng));
    if (d->alt[0]) cJSON_AddNumberToObject(o, "alt", atof(d->alt));
    if (d->x[0]) cJSON_AddNumberToObject(o, "x", atof(d->x));
    if (d->y[0]) cJSON_AddNumberToObject(o, "y", atof(d->y));
    if (d->heading[0]) cJSON_AddNumberToObject(o, "heading", atof(d->heading));
    if (d->speed[0]) cJSON_AddNumberToObject(o, "speed", atof(d->speed));
    cJSON_AddStringToObject(o, "updated_at", d->updated_at);
    cJSON_AddBoolToObject(o, "online", eq_is_online_db(d->id) ? 1 : 0);
    cJSON_AddStringToObject(o, "driver", !strcmp(d->protocol, "sim") ? "simulator" : ((!strcmp(d->protocol, "http") || !strcmp(d->protocol, "https")) ? "http_direct" : (!strcmp(d->protocol, "tcp") ? "tcp_direct" : (!strcmp(d->protocol, "rtsp") ? "rtsp_probe+gateway" : "gateway_queue"))));
    cJSON* caps = cJSON_CreateArray();
    if (d->capabilities[0]) {
        const char* cp = d->capabilities;
        while (cp && *cp) {
            const char* q = strchr(cp, ',');
            char tok[48]; size_t len = q ? (size_t)(q - cp) : strlen(cp);
            if (len > sizeof(tok) - 1) len = sizeof(tok) - 1;
            memcpy(tok, cp, len); tok[len] = 0;
            if (tok[0]) cJSON_AddItemToArray(caps, cJSON_CreateString(tok));
            if (!q) break;
            cp = q + 1;
        }
    }
    cJSON_AddItemToObject(o, "capabilities", caps);
    cJSON_AddItemToObject(o, "actions", acts);
}
static cJSON* eq_catalog_json(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    int i;
    for (i = 0; i < EQ_NCAT; i++) {
        const EquipCat* c = &EQ_CATS[i];
        cJSON* o = cJSON_CreateObject();
        cJSON* ps = cJSON_CreateArray();
        cJSON* as = cJSON_CreateArray();
        const char *p = c->protocols, *a = c->actions;
        cJSON_AddStringToObject(o, "id", c->id);
        cJSON_AddStringToObject(o, "label", c->label);
        cJSON_AddStringToObject(o, "group", c->group);
        cJSON_AddStringToObject(o, "description", c->desc);
        while (p && *p) {
            const char* q = strchr(p, ',');
            char tok[40]; size_t len = q ? (size_t)(q - p) : strlen(p);
            if (len > sizeof(tok) - 1) len = sizeof(tok) - 1;
            memcpy(tok, p, len); tok[len] = 0;
            if (tok[0]) cJSON_AddItemToArray(ps, cJSON_CreateString(tok));
            if (!q) break;
            p = q + 1;
        }
        while (a && *a) {
            const char* q = strchr(a, ',');
            char tok[48]; size_t len = q ? (size_t)(q - a) : strlen(a);
            if (len > sizeof(tok) - 1) len = sizeof(tok) - 1;
            memcpy(tok, a, len); tok[len] = 0;
            if (tok[0]) {
                cJSON* ao = cJSON_CreateObject();
                cJSON_AddStringToObject(ao, "id", tok);
                cJSON_AddStringToObject(ao, "label", eq_action_label(tok));
                cJSON_AddItemToArray(as, ao);
            }
            if (!q) break;
            a = q + 1;
        }
        cJSON_AddItemToObject(o, "protocols", ps);
        cJSON_AddItemToObject(o, "actions", as);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "count", EQ_NCAT);
    cJSON_AddItemToObject(root, "categories", arr);
    {
        cJSON* dr = cJSON_CreateObject();
        cJSON_AddStringToObject(dr, "sim", "内置虚拟仿真（响应带 simulated:true，仅演示/测试）");
        cJSON_AddStringToObject(dr, "http", "HTTP 直连转发：POST {endpoint}/command，同步返回结果与遥测");
        cJSON_AddStringToObject(dr, "tcp", "TCP 行协议直连：连接 host:port，发送一行 JSON 指令并读取一行/JSON 响应并同步遥测（串口服务器/RS485网关/工业设备/警务通Socket等）");
        cJSON_AddStringToObject(dr, "rtsp", "RTSP 流：支持 stream_probe 真实探测（OPTIONS/DESCRIBE 解析 SDP 轨道），录像/图传动作经网关队列或返回 rtsp URL 联动证据");
        cJSON_AddStringToObject(dr, "https", "HTTPS 直连转发（同 http）");
        cJSON_AddStringToObject(dr, "queue", "离线指令队列：设备 GET /equip/commands 拉取，POST /equip/ack 回执（RTSP/GB28181/ONVIF/PDT/BLE/USB/SDK 等网关）");
        cJSON_AddItemToObject(root, "drivers", dr);
    }
    cJSON_AddStringToObject(root, "note", "装备类别来自公开警用采购/装备资料整理；真实设备接入请按其 SDK/标准（GB/T 28181、GA/T 1400、GA/T 947、GA/T 1987 等）或 HTTP/队列网关对接。");
    return root;
}

static void eq_append_telemetry(const char* device_id, cJSON* data) {
    char now[32];
    char* js = data ? cJSON_PrintUnformatted(data) : NULL;
    sqlite3_stmt* st = NULL;
    NowStr(now, (int)sizeof(now));
    DbLock();
    if (S.prepare_v2(g_db, "INSERT INTO equip_telemetry(device_id,ts,data) VALUES(?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, device_id); eq_bind(st, 2, now); eq_bind(st, 3, js ? js : "{}");
        S.step(st); S.finalize(st);
    }
    if (S.prepare_v2(g_db, "DELETE FROM equip_telemetry WHERE device_id=? AND seq NOT IN (SELECT seq FROM equip_telemetry WHERE device_id=? ORDER BY seq DESC LIMIT 300)", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, device_id); eq_bind(st, 2, device_id);
        S.step(st); S.finalize(st);
    }
    DbUnlock();
    if (js) free(js);
}
static void eq_num_to_str(double v, char* out, int cap) { if (out && cap > 0) snprintf(out, (size_t)cap, "%.6f", v); }
static double eq_str_num(const char* s, double def) { return (s && s[0]) ? atof(s) : def; }
static void eq_apply_state(EquipDev* d, cJSON* st) {
    if (!d || !st || !cJSON_IsObject(st)) return;
    if (cJSON_GetObjectItemCaseSensitive(st, "status")) eq_copy(d->status, sizeof(d->status), eq_jstr(st, "status"));
    if (cJSON_GetObjectItemCaseSensitive(st, "battery")) eq_num_to_str(eq_jnum(st, "battery", 0), d->battery, sizeof(d->battery));
    if (cJSON_GetObjectItemCaseSensitive(st, "lat")) eq_num_to_str(eq_jnum(st, "lat", 0), d->lat, sizeof(d->lat));
    if (cJSON_GetObjectItemCaseSensitive(st, "lng")) eq_num_to_str(eq_jnum(st, "lng", 0), d->lng, sizeof(d->lng));
    if (cJSON_GetObjectItemCaseSensitive(st, "alt")) eq_num_to_str(eq_jnum(st, "alt", 0), d->alt, sizeof(d->alt));
    if (cJSON_GetObjectItemCaseSensitive(st, "x")) eq_num_to_str(eq_jnum(st, "x", 0), d->x, sizeof(d->x));
    if (cJSON_GetObjectItemCaseSensitive(st, "y")) eq_num_to_str(eq_jnum(st, "y", 0), d->y, sizeof(d->y));
    if (cJSON_GetObjectItemCaseSensitive(st, "heading")) eq_num_to_str(eq_jnum(st, "heading", 0), d->heading, sizeof(d->heading));
    if (cJSON_GetObjectItemCaseSensitive(st, "speed")) eq_num_to_str(eq_jnum(st, "speed", 0), d->speed, sizeof(d->speed));
}

/* ================= 内置虚拟仿真器（明确标记 simulated，仅演示/测试） ================= */
static cJSON* eq_sim_exec(EquipDev* d, const char* action, cJSON* params) {
    cJSON* r = cJSON_CreateObject();
    double x = eq_str_num(d->x, 0), y = eq_str_num(d->y, 0), lat = eq_str_num(d->lat, 39.90), lng = eq_str_num(d->lng, 116.40);
    double alt = eq_str_num(d->alt, 0), heading = eq_str_num(d->heading, 0), bat = eq_str_num(d->battery, 90);
    double px = eq_jnum(params, "x", NAN), py = eq_jnum(params, "y", NAN);
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddBoolToObject(r, "simulated", 1);
    cJSON_AddStringToObject(r, "note", "虚拟演示设备（未连接真实硬件，仅用于功能验证/培训）");
    cJSON_AddStringToObject(r, "device_id", d->id);
    cJSON_AddStringToObject(r, "action", action);
    if (bat > 0.5) bat -= 0.5;
    if (!strcmp(action, "takeoff")) { eq_copy(d->status, sizeof(d->status), "AIRBORNE"); alt = alt > 10 ? alt : 12.0; eq_copy(d->alt, sizeof(d->alt), "12.000000"); }
    else if (!strcmp(action, "land")) { eq_copy(d->status, sizeof(d->status), "LANDED"); alt = 0; eq_copy(d->alt, sizeof(d->alt), "0.000000"); }
    else if (!strcmp(action, "rth") || !strcmp(action, "return")) { eq_copy(d->status, sizeof(d->status), "RETURNING"); }
    else if (!strcmp(action, "hover")) { eq_copy(d->status, sizeof(d->status), "HOVERING"); }
    else if (!strcmp(action, "goto") || !strcmp(action, "navigate") || !strcmp(action, "forward") || !strcmp(action, "back") || !strcmp(action, "left") || !strcmp(action, "right")) {
        if (!isnan(px)) x += px; else if (cJSON_GetObjectItemCaseSensitive(params, "distance")) x += eq_jnum(params, "distance", 1.0);
        if (!isnan(py)) y += py;
        eq_copy(d->status, sizeof(d->status), "MOVING");
    }
    else if (!strcmp(action, "ptz_move")) { heading = fmod(heading + eq_jnum(params, "pan", 15.0) + 360.0, 360.0); eq_copy(d->status, sizeof(d->status), "TRACKING"); }
    else if (!strcmp(action, "patrol") || !strcmp(action, "record_start") || !strcmp(action, "live_stream")) eq_copy(d->status, sizeof(d->status), "RECORDING");
    else if (!strcmp(action, "record_stop") || !strcmp(action, "stop")) eq_copy(d->status, sizeof(d->status), "IDLE");
    else if (!strcmp(action, "stand")) eq_copy(d->status, sizeof(d->status), "STANDING");
    else if (!strcmp(action, "lie")) eq_copy(d->status, sizeof(d->status), "LYING");
    else if (!strcmp(action, "beacon_on") || !strcmp(action, "siren") || !strcmp(action, "ptt_on")) eq_copy(d->status, sizeof(d->status), "ACTIVE");
    else if (!strcmp(action, "beacon_off") || !strcmp(action, "ptt_off")) eq_copy(d->status, sizeof(d->status), "IDLE");
    if (!strcmp(action, "snapshot")) cJSON_AddStringToObject(r, "image", "sim://snapshot/demo.jpg");
    if (!strcmp(action, "live_stream") || !strcmp(action, "record_start")) cJSON_AddStringToObject(r, "stream_url", "sim://stream/demo");
    if (!strcmp(action, "locate")) {
        cJSON_AddNumberToObject(r, "x", x); cJSON_AddNumberToObject(r, "y", y);
        cJSON_AddNumberToObject(r, "lat", lat); cJSON_AddNumberToObject(r, "lng", lng); cJSON_AddNumberToObject(r, "alt", alt);
    }
    if (!strcmp(action, "thermal_scan")) {
        cJSON* hs = cJSON_CreateArray();
        cJSON* h1 = cJSON_CreateObject();
        cJSON_AddNumberToObject(h1, "x", x + eq_jnum(params, "dx", 2.0));
        cJSON_AddNumberToObject(h1, "y", y + eq_jnum(params, "dy", 1.5));
        cJSON_AddNumberToObject(h1, "temp_c", 36.8); cJSON_AddNumberToObject(h1, "confidence", 0.86);
        cJSON_AddStringToObject(h1, "source", "simulated");
        cJSON_AddItemToArray(hs, h1);
        cJSON_AddItemToObject(r, "hotspots", hs);
        cJSON_AddNumberToObject(r, "count", 1);
    }
    if (!strcmp(action, "scan") && !strcmp(d->category, "life_detector")) {
        cJSON* dts = cJSON_CreateArray();
        cJSON* h1 = cJSON_CreateObject();
        cJSON_AddNumberToObject(h1, "x", eq_jnum(params, "x", 4.0));
        cJSON_AddNumberToObject(h1, "y", eq_jnum(params, "y", 3.0));
        cJSON_AddNumberToObject(h1, "strength", 0.82); cJSON_AddNumberToObject(h1, "accuracy", 3.0);
        cJSON_AddStringToObject(h1, "source", "simulated_life_radar");
        cJSON_AddItemToArray(dts, h1);
        cJSON_AddItemToObject(r, "detections", dts);
        cJSON_AddNumberToObject(r, "count", 1);
    }
    if (!strcmp(action, "signal_scan")) {
        cJSON_AddNumberToObject(r, "wifi", 3); cJSON_AddNumberToObject(r, "ble", 4); cJSON_AddNumberToObject(r, "nearlink", 2);
        cJSON_AddStringToObject(r, "scan_note", "虚拟演示：未执行真实射频扫描");
    }
    if (!strcmp(action, "identify_card")) { cJSON_AddStringToObject(r, "name", "模拟人员"); cJSON_AddStringToObject(r, "id_no", "SIM-0000-0001"); }
    if (!strcmp(action, "megaphone") || !strcmp(action, "broadcast") || !strcmp(action, "message_send") || !strcmp(action, "display_push")) {
        cJSON_AddStringToObject(r, "text", eq_jstr(params, "text")); cJSON_AddBoolToObject(r, "delivered", 1);
    }
    if (!strcmp(action, "sample_scan") || !strcmp(action, "test")) {
        cJSON_AddStringToObject(r, "result", "negative"); cJSON_AddNumberToObject(r, "confidence", 0.9);
    }
    if (!strcmp(action, "read_id")) { cJSON_AddStringToObject(r, "name", "模拟人员"); cJSON_AddStringToObject(r, "id_no", "SIM-0000-0001"); }
    if (!strcmp(action, "fence_set")) { cJSON_AddStringToObject(r, "fence", eq_jstr(params, "fence")); cJSON_AddBoolToObject(r, "active", 1); }
    if (!strcmp(action, "obd_read")) { cJSON_AddNumberToObject(r, "speed", eq_str_num(d->speed, 0)); cJSON_AddNumberToObject(r, "rpm", 1800); cJSON_AddNumberToObject(r, "fuel", 62); }
    eq_num_to_str(x, d->x, sizeof(d->x)); eq_num_to_str(y, d->y, sizeof(d->y));
    eq_num_to_str(lat, d->lat, sizeof(d->lat)); eq_num_to_str(lng, d->lng, sizeof(d->lng));
    eq_num_to_str(alt, d->alt, sizeof(d->alt)); eq_num_to_str(heading, d->heading, sizeof(d->heading));
    eq_num_to_str(bat, d->battery, sizeof(d->battery));
    NowStr(d->updated_at, (int)sizeof(d->updated_at));
    eq_dev_save(d);
    eq_append_telemetry(d->id, r);
    return r;
}

/* ================= 指令执行 ================= */
static char* eq_http_dispatch(const EquipDev* d, const char* action, cJSON* params, const char* cid, const char* mission_id, char* out, int cap, int* http_code, char* err, int ecap) {
    char url[900], headers[768], body_buf[64];
    cJSON* body = cJSON_CreateObject();
    char* bs = NULL;
    int rc;
    eq_copy(url, sizeof(url), d->endpoint);
    if (!strstr(url, "/command")) {
        size_t l = strlen(url);
        while (l > 0 && url[l - 1] == '/') url[--l] = 0;
        strncat(url, "/command", sizeof(url) - strlen(url) - 1);
    }
    eq_copy(headers, sizeof(headers), "Content-Type: application/json\r\nAccept: application/json\r\n");
    if (d->token[0]) {
        strncat(headers, "X-Device-Token: ", sizeof(headers) - strlen(headers) - 1);
        strncat(headers, d->token, sizeof(headers) - strlen(headers) - 1);
        strncat(headers, "\r\n", sizeof(headers) - strlen(headers) - 1);
    }
    cJSON_AddStringToObject(body, "command_id", cid);
    cJSON_AddStringToObject(body, "device_id", d->id);
    cJSON_AddStringToObject(body, "action", action);
    if (params && cJSON_IsObject(params)) cJSON_AddItemToObject(body, "params", cJSON_Duplicate(params, 1));
    else cJSON_AddItemToObject(body, "params", cJSON_CreateObject());
    cJSON_AddStringToObject(body, "case_id", d->case_id);
    cJSON_AddStringToObject(body, "mission_id", mission_id ? mission_id : "");
    NowStr(body_buf, (int)sizeof(body_buf));
    cJSON_AddStringToObject(body, "ts", body_buf);
    bs = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    /* 不得按字节截断 JSON 文本（会破坏 JSON 语法导致对端必然解析失败）；完整下发 */
    rc = HttpJsonPost(url, headers, bs ? bs : "{}", out, cap, err, ecap);
    if (bs) free(bs);
    if (http_code) *http_code = rc;
    return rc >= 200 && rc < 300 ? _strdup("OK") : _strdup("FAIL");
}

/* ================= TCP 行协议与 RTSP 真实探测（跨平台 Winsock/POSIX） ================= */
#ifdef _WIN32
typedef SOCKET eq_sock_t;
#define EQ_INVALID_SOCK INVALID_SOCKET
#define eq_closesock closesocket
#else
#include <sys/socket.h>
#include <netdb.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/select.h>
typedef int eq_sock_t;
#define EQ_INVALID_SOCK (-1)
#define eq_closesock close
#endif

static int eq_parse_hostport(const char* endpoint, char* host, int hcap, int* port, char* path, int pcap) {
    const char* p = endpoint ? endpoint : "";
    const char* slash;
    const char* colon;
    char* c2;
    int n;
    if (!strncmp(p, "tcp://", 6)) p += 6;
    else if (!strncmp(p, "rtsp://", 7)) {
        p += 7;
        /* 跳过 userinfo@ */
        slash = strchr(p, '/');
        colon = strchr(p, '@');
        if (colon && (!slash || colon < slash)) p = colon + 1;
    }
    slash = strchr(p, '/');
    n = slash ? (int)(slash - p) : (int)strlen(p);
    if (slash && path && pcap > 0) { eq_copy(path, pcap, slash); } else if (path && pcap > 0) path[0] = 0;
    {
        char hp[160];
        if (n <= 0 || n >= (int)sizeof(hp)) return 0;
        memcpy(hp, p, (size_t)n); hp[n] = 0;
        /* IPv6 [::1]:port 简化处理 */
        c2 = strrchr(hp, ':');
        if (!c2) return 0;
        *port = atoi(c2 + 1);
        *c2 = 0;
        if (*port <= 0 || *port > 65535 || !hp[0]) return 0;
        eq_copy(host, hcap, hp);
    }
    return 1;
}

static eq_sock_t eq_dial(const char* host, int port, char* err, int ecap, int timeout_ms) {
    struct addrinfo hints, *res = NULL, *ai;
    char ps[16];
    eq_sock_t fd = EQ_INVALID_SOCK;
#ifdef _WIN32
    static int wsa_ready = 0;
    if (!wsa_ready) { WSADATA wd; if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) { if (err) eq_copy(err, ecap, "WSAStartup 失败"); return EQ_INVALID_SOCK; } wsa_ready = 1; }
#endif
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(ps, sizeof(ps), "%d", port);
    if (getaddrinfo(host, ps, &hints, &res) != 0 || !res) { if (err) eq_copy(err, ecap, "地址解析失败"); return EQ_INVALID_SOCK; }
    for (ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd == EQ_INVALID_SOCK) continue;
        {
#ifdef XIZHAO_OHOS
            /* 鸿蒙兼容层不提供 ioctlsocket：直接阻塞 connect（局域网设备连接快速失败） */
            int rc = connect(fd, ai->ai_addr, (int)ai->ai_addrlen);
            if (rc != 0) { eq_closesock(fd); fd = EQ_INVALID_SOCK; continue; }
#else
#ifdef _WIN32
            u_long nb = 1; ioctlsocket(fd, FIONBIO, &nb);
#else
            int fl = fcntl(fd, F_GETFL, 0); fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
            int rc = connect(fd, ai->ai_addr, (int)ai->ai_addrlen);
            if (rc != 0) {
                fd_set wfds, efds;
                struct timeval tv;
                tv.tv_sec = timeout_ms / 1000;
                tv.tv_usec = (timeout_ms % 1000) * 1000;
                FD_ZERO(&wfds); FD_ZERO(&efds);
                FD_SET(fd, &wfds); FD_SET(fd, &efds);
                rc = select((int)fd + 1, NULL, &wfds, &efds, &tv);
                if (rc <= 0 || FD_ISSET(fd, &efds)) { eq_closesock(fd); fd = EQ_INVALID_SOCK; continue; }
                {
                    int soerr = 0; int sl = (int)sizeof(soerr);
                    getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&soerr, &sl);
                    if (soerr != 0) { eq_closesock(fd); fd = EQ_INVALID_SOCK; continue; }
                }
            }
#ifdef _WIN32
            nb = 0; ioctlsocket(fd, FIONBIO, &nb);
#else
            fl = fcntl(fd, F_GETFL, 0); fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
#endif
#endif
        }
        break;
    }
    freeaddrinfo(res);
    if (fd == EQ_INVALID_SOCK && err) eq_copy(err, ecap, "TCP 连接失败/超时");
    return fd;
}

static int eq_sock_send_all(eq_sock_t fd, const char* data, int len) {
    int sent = 0;
    while (sent < len) {
        int n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) return 0;
        sent += n;
    }
    return 1;
}

static int eq_sock_recv_timeout(eq_sock_t fd, char* out, int cap, int timeout_ms, int stop_on_json) {
    int total = 0, depth = 0, started = 0;
    {
        int loops = timeout_ms / 200 + 1, k;
        for (k = 0; k < loops && total < cap - 1; k++) {
            fd_set rfds; struct timeval tv;
            int rc;
            FD_ZERO(&rfds); FD_SET(fd, &rfds);
            tv.tv_sec = 0; tv.tv_usec = 200000;
            rc = select((int)fd + 1, &rfds, NULL, NULL, &tv);
            if (rc < 0) break;
            if (rc == 0) continue;
            {
                int n = recv(fd, out + total, cap - 1 - total, 0);
                int i;
                if (n <= 0) break;
                for (i = 0; i < n; i++) {
                    char c = out[total + i];
                    if (c == '{') { depth++; started = 1; }
                    else if (c == '}') { depth--; }
                    if (c == '\n') { if (!started || depth <= 0) { out[total + i] = 0; return total + i; } }
                }
                total += n;
                out[total] = 0;
                if (stop_on_json && started && depth <= 0) return total;
            }
        }
    }
    out[total] = 0;
    return total;
}

/* TCP 行协议：发送一行 JSON，读取 JSON/一行响应 */
static int eq_tcp_command(const char* endpoint, const char* req_json, char* out, int cap, char* err, int ecap) {
    char host[160], path[256];
    int port = 0;
    eq_sock_t fd;
    char* line;
    size_t rl;
    if (!eq_parse_hostport(endpoint, host, (int)sizeof(host), &port, path, (int)sizeof(path))) {
        if (err) eq_copy(err, ecap, "TCP endpoint 需要 host:port（或 tcp://host:port）");
        return -1;
    }
    fd = eq_dial(host, port, err, ecap, 3000);
    if (fd == EQ_INVALID_SOCK) return -1;
    rl = strlen(req_json ? req_json : "{}");
    line = (char*)malloc(rl + 2);
    if (!line) { eq_closesock(fd); return -1; }
    memcpy(line, req_json ? req_json : "{}", rl);
    line[rl] = '\n'; line[rl + 1] = 0;
    if (!eq_sock_send_all(fd, line, (int)(rl + 1))) {
        free(line); eq_closesock(fd);
        if (err) eq_copy(err, ecap, "TCP 发送失败");
        return -1;
    }
    free(line);
    {
        int n = eq_sock_recv_timeout(fd, out, cap, 5000, 1);
        eq_closesock(fd);
        if (n <= 0) {
            if (err) eq_copy(err, ecap, "TCP 无响应/超时");
            return -1;
        }
    }
    return 200;
}

static int eq_sock_recv_idle(eq_sock_t fd, char* out, int cap, int total_ms, int idle_ms) {
    int total = 0, idle = 0;
    int loops = total_ms / 100 + 1, k;
    out[0] = 0;
    for (k = 0; k < loops && total < cap - 1; k++) {
        fd_set rfds; struct timeval tv; int rc;
        FD_ZERO(&rfds); FD_SET(fd, &rfds);
        tv.tv_sec = 0; tv.tv_usec = 100000;
        rc = select((int)fd + 1, &rfds, NULL, NULL, &tv);
        if (rc > 0) {
            int n = recv(fd, out + total, cap - 1 - total, 0);
            if (n <= 0) break;
            total += n; out[total] = 0; idle = 0;
        } else {
            idle += 100;
            if (idle >= idle_ms) break;
        }
    }
    return total;
}

/* RTSP 真实探测：OPTIONS + DESCRIBE，解析状态码与 SDP 轨道（不拉流、不解码） */
static void eq_rtsp_probe(const char* endpoint, cJSON* res) {
    char host[160], path[256], url[512];
    int port = 0;
    eq_sock_t fd;
    char buf[4096], req[900], err[160] = "";
    int n;
    cJSON* tracks = cJSON_CreateArray();
    cJSON_AddBoolToObject(res, "reachable", 0);
    cJSON_AddStringToObject(res, "rtsp_url", endpoint ? endpoint : "");
    if (!eq_parse_hostport(endpoint, host, (int)sizeof(host), &port, path, (int)sizeof(path)) || port <= 0) {
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "message", "RTSP endpoint 需要 rtsp://host:port/path");
        cJSON_AddItemToObject(res, "tracks", tracks);
        return;
    }
    if (port == 0) port = 554;
    {
        /* 重建用于 RTSP 请求的完整 URL */
        const char* p = endpoint;
        if (!strncmp(p, "rtsp://", 7)) eq_copy(url, sizeof(url), p);
        else snprintf(url, sizeof(url), "rtsp://%s:%d%s", host, port, path[0] ? path : "/");
    }
    fd = eq_dial(host, port, err, (int)sizeof(err), 3000);
    if (fd == EQ_INVALID_SOCK) {
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "message", err[0] ? err : "RTSP 连接失败");
        cJSON_AddItemToObject(res, "tracks", tracks);
        return;
    }
    cJSON_AddBoolToObject(res, "reachable", 1);
    snprintf(req, sizeof(req), "OPTIONS %s RTSP/1.0\r\nCSeq: 1\r\nUser-Agent: XizhaoProbe/7.0\r\n\r\n", url);
    buf[0] = 0;
    if (eq_sock_send_all(fd, req, (int)strlen(req))) {
        n = eq_sock_recv_idle(fd, buf, (int)sizeof(buf), 1200, 150);
        if (n > 0 && strstr(buf, "RTSP/1.0 200")) cJSON_AddBoolToObject(res, "options_ok", 1);
        else cJSON_AddBoolToObject(res, "options_ok", 0);
    } else cJSON_AddBoolToObject(res, "options_ok", 0);
    snprintf(req, sizeof(req), "DESCRIBE %s RTSP/1.0\r\nCSeq: 2\r\nAccept: application/sdp\r\nUser-Agent: XizhaoProbe/7.0\r\n\r\n", url);
    buf[0] = 0;
    if (eq_sock_send_all(fd, req, (int)strlen(req))) {
        n = eq_sock_recv_idle(fd, buf, (int)sizeof(buf), 1800, 250);
        if (n > 0) {
            cJSON_AddBoolToObject(res, "describe_ok", strstr(buf, "RTSP/1.0 200") ? 1 : 0);
            {
                const char* p = buf;
                while ((p = strstr(p, "\r\n")) != NULL) {
                    p += 2;
                    if (!strncmp(p, "m=", 2)) {
                        const char* e = strstr(p, "\r\n");
                        char tr[120]; int len = e ? (int)(e - p) : (int)strlen(p);
                        if (len > (int)sizeof(tr) - 1) len = (int)sizeof(tr) - 1;
                        memcpy(tr, p, (size_t)len); tr[len] = 0;
                        cJSON_AddItemToArray(tracks, cJSON_CreateString(tr));
                    }
                    if (!strncmp(p, "a=control:", 10)) {
                        const char* e = strstr(p, "\r\n");
                        char ctl[160]; int len = e ? (int)(e - p) : (int)strlen(p);
                        if (len > (int)sizeof(ctl) - 1) len = (int)sizeof(ctl) - 1;
                        memcpy(ctl, p, (size_t)len); ctl[len] = 0;
                        if (cJSON_GetArraySize(tracks) > 0) {
                            cJSON_AddItemToObject(cJSON_GetArrayItem(tracks, cJSON_GetArraySize(tracks) - 1), "control", cJSON_CreateString(ctl + 10));
                        }
                    }
                }
            }
        } else cJSON_AddBoolToObject(res, "describe_ok", 0);
    } else cJSON_AddBoolToObject(res, "describe_ok", 0);
    eq_closesock(fd);
    cJSON_AddItemToObject(res, "tracks", tracks);
    cJSON_AddNumberToObject(res, "track_count", cJSON_GetArraySize(tracks));
    if (cJSON_GetObjectItemCaseSensitive(res, "options_ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "options_ok"))) {
        cJSON_AddBoolToObject(res, "ok", 1);
        cJSON_AddStringToObject(res, "message", "RTSP 可达（OPTIONS/DESCRIBE 成功；可在案件监控分析中作为视频源接入）");
    } else {
        cJSON_AddBoolToObject(res, "ok", 0);
        cJSON_AddStringToObject(res, "message", "RTSP 有连接但握手未成功（可能需要认证或非标准 RTSP），请检查设备/网关");
    }
}

static cJSON* eq_run_command(const char* device_id, const char* action, cJSON* params, const char* mission_id, const char* case_hint) {
    EquipDev d;
    char cid[64], now[32], pstr[3600] = "{}";
    cJSON* pj = params && cJSON_IsObject(params) ? params : NULL;
    cJSON* res = NULL;
    if (!action || !action[0]) return eq_fail_obj("BAD_REQUEST", "缺少 action");
    if (!device_id || !device_id[0]) return eq_fail_obj("BAD_REQUEST", "缺少 device_id");
    if (!eq_dev_load(device_id, &d)) {
        char msg[200]; snprintf(msg, sizeof(msg), "装备不存在：%s", device_id);
        return eq_fail_obj("NOT_FOUND", msg);
    }
    if (!eq_dev_can(&d, action)) {
        char msg[360];
        const EquipCat* c = eq_find_cat(d.category);
        snprintf(msg, sizeof(msg), "装备 %s（%s）不支持动作 %s；允许：%s%s", d.name, d.category, action, c ? c->actions : "", d.capabilities[0] ? d.capabilities : "");
        return eq_fail_obj("ACTION_NOT_ALLOWED", msg);
    }
    res = cJSON_CreateObject();
    if (pj) { char* ps = cJSON_PrintUnformatted(pj); if (ps) { eq_copy(pstr, sizeof(pstr), ps); free(ps); } }
    NewId("cmd", cid, (int)sizeof(cid));
    NowStr(now, (int)sizeof(now));
    {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "INSERT INTO equip_commands(id,device_id,mission_id,action,params,status,result,created_at) VALUES(?,?,?,?,?,'PENDING','',?)", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, cid); eq_bind(st, 2, d.id); eq_bind(st, 3, mission_id ? mission_id : "");
            eq_bind(st, 4, action); eq_bind(st, 5, pstr); eq_bind(st, 6, now);
            S.step(st); S.finalize(st);
        }
        DbUnlock();
    }
    cJSON_AddBoolToObject(res, "ok", 1);
    cJSON_AddStringToObject(res, "command_id", cid);
    cJSON_AddStringToObject(res, "device_id", d.id);
    cJSON_AddStringToObject(res, "device_name", d.name);
    cJSON_AddStringToObject(res, "action", action);
    if (!strcmp(action, "stream_probe")) {
        cJSON* pr = cJSON_CreateObject();
        if (!strcmp(d.protocol, "rtsp")) {
            eq_rtsp_probe(d.endpoint, pr);
        } else {
            cJSON_AddBoolToObject(pr, "ok", 0);
            cJSON_AddStringToObject(pr, "message", "stream_probe 目前仅支持 rtsp:// 设备（HTTP 设备可直接用状态/抓拍动作）");
        }
        {
            char* rs = cJSON_PrintUnformatted(pr);
            const char* pst = (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(pr, "ok"))) ? "DONE" : "FAILED";
            sqlite3_stmt* st = NULL;
            DbLock();
            if (S.prepare_v2(g_db, "UPDATE equip_commands SET status=?,result=?,dispatched_at=?,acked_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
                eq_bind(st, 1, pst); eq_bind(st, 2, rs ? rs : "{}"); eq_bind(st, 3, now); eq_bind(st, 4, now); eq_bind(st, 5, cid);
                S.step(st); S.finalize(st);
            }
            DbUnlock();
            if (rs) free(rs);
            cJSON_AddStringToObject(res, "status", pst);
            cJSON_AddBoolToObject(res, "executed", !strcmp(pst, "DONE") ? 1 : 0);
            cJSON_AddItemToObject(res, "result", pr);
            cJSON_AddStringToObject(res, "message", eq_jstr(pr, "message"));
        }
    } else if (!strcmp(d.protocol, "sim")) {
        cJSON* pjTmp = pj ? NULL : cJSON_CreateObject();
        cJSON* sim = eq_sim_exec(&d, action, pj ? pj : pjTmp);
        char* rs = cJSON_PrintUnformatted(sim);
        sqlite3_stmt* st = NULL;
        if (pjTmp) cJSON_Delete(pjTmp);
        DbLock();
        if (S.prepare_v2(g_db, "UPDATE equip_commands SET status='DONE',result=?,dispatched_at=?,acked_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, rs ? rs : "{}"); eq_bind(st, 2, now); eq_bind(st, 3, now); eq_bind(st, 4, cid);
            S.step(st); S.finalize(st);
        }
        DbUnlock();
        cJSON_AddStringToObject(res, "status", "DONE");
        cJSON_AddBoolToObject(res, "executed", 1);
        cJSON_AddBoolToObject(res, "simulated", 1);
        cJSON_AddItemToObject(res, "result", sim);
        cJSON_AddStringToObject(res, "message", "虚拟演示设备已执行（simulated，不代表真实硬件动作）");
        if (rs) free(rs);
    } else if (!strcmp(d.protocol, "tcp")) {
        char out[8192] = "", lerr[300] = "", now2[32];
        cJSON* reqj = cJSON_CreateObject();
        char* reqs = NULL;
        int rc;
        cJSON_AddStringToObject(reqj, "command_id", cid);
        cJSON_AddStringToObject(reqj, "device_id", d.id);
        cJSON_AddStringToObject(reqj, "action", action);
        cJSON_AddItemToObject(reqj, "params", pj ? cJSON_Duplicate(pj, 1) : cJSON_CreateObject());
        cJSON_AddStringToObject(reqj, "case_id", d.case_id);
        cJSON_AddStringToObject(reqj, "mission_id", mission_id ? mission_id : "");
        cJSON_AddStringToObject(reqj, "ts", now);
        reqs = cJSON_PrintUnformatted(reqj);
        cJSON_Delete(reqj);
        rc = eq_tcp_command(d.endpoint, reqs ? reqs : "{}", out, (int)sizeof(out), lerr, (int)sizeof(lerr));
        if (reqs) free(reqs);
        {
            cJSON* rj = out[0] ? cJSON_Parse(out) : NULL;
            const char* newst = "FAILED";
            if (rc >= 200 && rc < 300) newst = (rj && cJSON_GetObjectItemCaseSensitive(rj, "ok") && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(rj, "ok"))) ? "FAILED" : "DONE";
            NowStr(now2, (int)sizeof(now2));
            {
                sqlite3_stmt* st = NULL;
                char rbuf[4500];
                eq_copy(rbuf, (int)sizeof(rbuf), out[0] ? out : lerr);
                DbLock();
                if (S.prepare_v2(g_db, "UPDATE equip_commands SET status=?,result=?,dispatched_at=?,acked_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
                    eq_bind(st, 1, newst); eq_bind(st, 2, rbuf); eq_bind(st, 3, now2); eq_bind(st, 4, now2); eq_bind(st, 5, cid);
                    S.step(st); S.finalize(st);
                }
                DbUnlock();
            }
            if (!strcmp(newst, "DONE")) {
                cJSON* tele = rj ? cJSON_GetObjectItemCaseSensitive(rj, "telemetry") : NULL;
                if (rj) eq_apply_state(&d, cJSON_IsObject(tele) ? tele : rj);
                eq_copy(d.updated_at, sizeof(d.updated_at), now2);
                eq_dev_save(&d);
                {
                    cJSON* tj = rj ? rj : cJSON_CreateObject();
                    eq_append_telemetry(d.id, tj);
                    if (!rj) cJSON_Delete(tj);
                }
            }
            cJSON_AddStringToObject(res, "status", newst);
            cJSON_AddBoolToObject(res, "executed", !strcmp(newst, "DONE") ? 1 : 0);
            if (rj) cJSON_AddItemToObject(res, "result", rj);
            else if (out[0]) cJSON_AddStringToObject(res, "result_raw", out);
            if (!strcmp(newst, "DONE")) cJSON_AddStringToObject(res, "message", "已通过 TCP 行协议直连设备并收到响应");
            else {
                char mm[500]; snprintf(mm, sizeof(mm), "TCP 设备通信失败：%s", lerr[0] ? lerr : "无有效响应");
                cJSON_AddStringToObject(res, "message", mm);
            }
        }
    } else if (!strcmp(d.protocol, "http") || !strcmp(d.protocol, "https")) {
        if (!d.endpoint[0] || (strncmp(d.endpoint, "http://", 7) && strncmp(d.endpoint, "https://", 8))) {
            cJSON_AddStringToObject(res, "status", "FAILED");
            cJSON_AddBoolToObject(res, "executed", 0);
            cJSON_AddStringToObject(res, "message", "HTTP 设备未配置合法 endpoint（需 http:// 或 https://）");
        } else {
            char out[8192] = "", lerr[300] = "", now2[32];
            int hc = 0;
            eq_http_dispatch(&d, action, pj, cid, mission_id, out, (int)sizeof(out), &hc, lerr, (int)sizeof(lerr));
            cJSON* rj = out[0] ? cJSON_Parse(out) : NULL;
            const char* newst = "FAILED";
            if (hc >= 200 && hc < 300) newst = (rj && cJSON_GetObjectItemCaseSensitive(rj, "ok") && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(rj, "ok"))) ? "FAILED" : "DONE";
            NowStr(now2, (int)sizeof(now2));
            {
                sqlite3_stmt* st = NULL;
                char rbuf[4500];
                eq_copy(rbuf, (int)sizeof(rbuf), out[0] ? out : (rj ? "" : lerr));
                DbLock();
                if (S.prepare_v2(g_db, "UPDATE equip_commands SET status=?,result=?,dispatched_at=?,acked_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
                    eq_bind(st, 1, newst); eq_bind(st, 2, rbuf); eq_bind(st, 3, now2); eq_bind(st, 4, now2); eq_bind(st, 5, cid);
                    S.step(st); S.finalize(st);
                }
                DbUnlock();
            }
            if (!strcmp(newst, "DONE")) {
                cJSON* tele = rj ? cJSON_GetObjectItemCaseSensitive(rj, "telemetry") : NULL;
                if (rj) eq_apply_state(&d, cJSON_IsObject(tele) ? tele : rj);
                eq_copy(d.updated_at, sizeof(d.updated_at), now2);
                eq_dev_save(&d);
                if (rj) eq_append_telemetry(d.id, rj);
                else {
                    cJSON* emptyTele = cJSON_CreateObject();
                    eq_append_telemetry(d.id, emptyTele);
                    cJSON_Delete(emptyTele);
                }
            }
            cJSON_AddStringToObject(res, "status", newst);
            cJSON_AddBoolToObject(res, "executed", !strcmp(newst, "DONE") ? 1 : 0);
            cJSON_AddNumberToObject(res, "http_code", hc);
            if (rj) cJSON_AddItemToObject(res, "result", rj);
            else if (out[0]) cJSON_AddStringToObject(res, "result_raw", out);
            if (hc >= 200 && hc < 300) cJSON_AddStringToObject(res, "message", "已通过 HTTP 直连设备并收到响应");
            else {
                char mm[500]; snprintf(mm, sizeof(mm), "HTTP 设备转发失败（code=%d）：%s", hc, lerr[0] ? lerr : "无响应");
                cJSON_AddStringToObject(res, "message", mm);
            }
        }
    } else {
        cJSON_AddStringToObject(res, "status", "PENDING");
        cJSON_AddBoolToObject(res, "executed", 0);
        cJSON_AddStringToObject(res, "message", "已进入设备指令队列，等待设备/网关 GET /equip/commands 拉取并 POST /equip/ack 回执");
    }
    {
        char det[300];
        const char* rs = cJSON_GetObjectItemCaseSensitive(res, "status") ? eq_jstr(res, "status") : "";
        snprintf(det, sizeof(det), "device=%s action=%s status=%s mission=%s", d.id, action, rs, mission_id ? mission_id : "");
        Audit("api", "EQUIP_COMMAND", "equip", cid, det);
    }
    return res;
}

/* ================= 参数净化 ================= */
static const char* EQ_PARAM_KEYS[] = {
    "x","y","lat","lng","alt","angle","pan","tilt","zoom","seconds","text","distance","direction","plate","name","threshold",
    "duration","route","hotspot","radius","channel","mode","fence","megaphone","area","target","source","tag","person","dx","dy",
    "waypoints","count","speed","heading","azimuth","floor","reason","note","id_no","sample","device"
};
static int eq_key_ok(const char* k) {
    int i;
    for (i = 0; i < (int)(sizeof(EQ_PARAM_KEYS) / sizeof(EQ_PARAM_KEYS[0])); i++) if (!strcmp(EQ_PARAM_KEYS[i], k)) return 1;
    return 0;
}
static cJSON* eq_sanitize_params(cJSON* in) {
    cJSON* out = cJSON_CreateObject();
    cJSON* it = NULL;
    if (!in || !cJSON_IsObject(in)) return out;
    cJSON_ArrayForEach(it, in) {
        if (!it || !it->string || !eq_key_ok(it->string)) continue;
        if (cJSON_IsNumber(it)) {
            double v = it->valuedouble;
            if (isfinite(v) && v > -1e9 && v < 1e9) cJSON_AddNumberToObject(out, it->string, v);
        } else if (cJSON_IsBool(it)) {
            cJSON_AddBoolToObject(out, it->string, cJSON_IsTrue(it) ? 1 : 0);
        } else if (cJSON_IsString(it)) {
            char buf[300]; eq_copy(buf, (int)sizeof(buf), it->valuestring ? it->valuestring : "");
            cJSON_AddStringToObject(out, it->string, buf);
        } else if (cJSON_IsArray(it)) {
            cJSON* arr = cJSON_CreateArray();
            cJSON* e; int c = 0;
            cJSON_ArrayForEach(e, it) {
                if (c >= 16) break;
                if (cJSON_IsNumber(e)) cJSON_AddItemToArray(arr, cJSON_CreateNumber(e->valuedouble));
                else if (cJSON_IsString(e)) { char b[160]; eq_copy(b, (int)sizeof(b), e->valuestring); cJSON_AddItemToArray(arr, cJSON_CreateString(b)); }
                c++;
            }
            if (cJSON_GetArraySize(arr) > 0) cJSON_AddItemToObject(out, it->string, arr);
            else cJSON_Delete(arr);
        }
    }
    return out;
}

/* ================= actions ================= */
static char* eq_action_register(cJSON* root, char* err, int ecap) {
    EquipDev d;
    const char* rawid = eq_jstr(root, "id");
    const char* rawcat = eq_jstr(root, "category");
    if (!rawcat[0]) rawcat = eq_jstr(root, "type");
    if (!rawcat[0]) rawcat = eq_jstr(root, "kind");
    if (!rawid[0]) rawid = eq_jstr(root, "device_id");
    memset(&d, 0, sizeof(d));
    if (rawid[0]) eq_copy(d.id, sizeof(d.id), rawid);
    else NewId("eq", d.id, (int)sizeof(d.id));
    eq_dev_load(d.id, &d);
    if (!d.found) {
        memset(&d, 0, sizeof(d));
        if (rawid[0]) eq_copy(d.id, sizeof(d.id), rawid); else NewId("eq", d.id, (int)sizeof(d.id));
    }
    /* 更新已有装备且未传类别时保留原类别，避免被误重置为 custom */
    if (rawcat[0] || !d.category[0]) eq_norm_cat(rawcat, d.category, (int)sizeof(d.category));
    if (!eq_find_cat(d.category)) return eq_fail("BAD_CATEGORY", "未知装备类别（可先 GET /equip/catalog 查看）", err, ecap);
    if (eq_jstr(root, "case_id")[0] || !d.case_id[0]) {
        if (cJSON_GetObjectItemCaseSensitive(root, "case_id")) eq_copy(d.case_id, sizeof(d.case_id), eq_jstr(root, "case_id"));
    }
    if (eq_jstr(root, "name")[0]) eq_copy(d.name, sizeof(d.name), eq_jstr(root, "name"));
    if (!d.name[0]) {
        const EquipCat* c = eq_find_cat(d.category);
        snprintf(d.name, sizeof(d.name), "%s %s", c ? c->label : "装备", d.id);
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "vendor")) eq_copy(d.vendor, sizeof(d.vendor), eq_jstr(root, "vendor"));
    if (cJSON_GetObjectItemCaseSensitive(root, "model")) eq_copy(d.model, sizeof(d.model), eq_jstr(root, "model"));
    if (eq_jstr(root, "protocol")[0]) {
        char pr[32]; int i;
        const char* allowed[] = { "http","https","tcp","sim","queue","rtsp","gb28181","onvif","sdk","usb","ble","uwb","wifi","mqtt","android","nfc","pcsc","gat1400","rest","pdt" };
        eq_copy(pr, sizeof(pr), eq_jstr(root, "protocol"));
        for (i = 0; pr[i]; i++) if (pr[i] >= 'A' && pr[i] <= 'Z') pr[i] = (char)(pr[i] - 'A' + 'a');
        for (i = 0; i < (int)(sizeof(allowed) / sizeof(allowed[0])); i++) if (!strcmp(pr, allowed[i])) break;
        if (i >= (int)(sizeof(allowed) / sizeof(allowed[0]))) return eq_fail("BAD_PROTOCOL", "不支持的协议（支持 http/https/sim/queue/rtsp/gb28181/onvif/sdk/usb/ble/uwb/wifi/mqtt/android/nfc/pcsc/gat1400/rest/pdt）", err, ecap);
        eq_copy(d.protocol, sizeof(d.protocol), pr);
    } else if (!d.protocol[0]) eq_copy(d.protocol, sizeof(d.protocol), "queue");
    if (cJSON_GetObjectItemCaseSensitive(root, "endpoint")) eq_copy(d.endpoint, sizeof(d.endpoint), eq_jstr(root, "endpoint"));
    if ((!strcmp(d.protocol, "http") || !strcmp(d.protocol, "https")) && d.endpoint[0] && strncmp(d.endpoint, "http://", 7) && strncmp(d.endpoint, "https://", 8))
        return eq_fail("BAD_ENDPOINT", "HTTP/HTTPS 协议 endpoint 必须以 http:// 或 https:// 开头", err, ecap);
    if (cJSON_GetObjectItemCaseSensitive(root, "token")) eq_copy(d.token, sizeof(d.token), eq_jstr(root, "token"));
    if (cJSON_GetObjectItemCaseSensitive(root, "status")) { eq_copy(d.status, sizeof(d.status), eq_jstr(root, "status")); }
    else if (!d.status[0]) eq_copy(d.status, sizeof(d.status), !strcmp(d.protocol, "sim") ? "READY" : "IDLE");
    {
        const char* nums[] = { "battery","lat","lng","alt","x","y","heading","speed" };
        char* dst[] = { d.battery, d.lat, d.lng, d.alt, d.x, d.y, d.heading, d.speed };
        int lens[] = { (int)sizeof(d.battery),(int)sizeof(d.lat),(int)sizeof(d.lng),(int)sizeof(d.alt),(int)sizeof(d.x),(int)sizeof(d.y),(int)sizeof(d.heading),(int)sizeof(d.speed) };
        int k;
        for (k = 0; k < 8; k++) if (cJSON_GetObjectItemCaseSensitive(root, nums[k])) eq_num_to_str(eq_jnum(root, nums[k], 0), dst[k], lens[k]);
    }
    {
        cJSON* cv = cJSON_GetObjectItemCaseSensitive(root, "capabilities");
        if (cv && cJSON_IsArray(cv)) {
            char capbuf[256] = ""; cJSON* it; int first = 1;
            cJSON_ArrayForEach(it, cv) {
                if (!cJSON_IsString(it) || !it->valuestring[0]) continue;
                if (!first) strncat(capbuf, ",", sizeof(capbuf) - strlen(capbuf) - 1);
                strncat(capbuf, it->valuestring, sizeof(capbuf) - strlen(capbuf) - 1);
                first = 0;
            }
            eq_copy(d.capabilities, sizeof(d.capabilities), capbuf);
        } else if (cv && cJSON_IsString(cv)) eq_copy(d.capabilities, sizeof(d.capabilities), cv->valuestring);
    }
    if (cJSON_GetObjectItemCaseSensitive(root, "meta")) {
        cJSON* mv = cJSON_GetObjectItemCaseSensitive(root, "meta");
        if (cJSON_IsString(mv)) eq_copy(d.meta, sizeof(d.meta), mv->valuestring);
        else { char* ms = cJSON_PrintUnformatted(mv); if (ms) { eq_copy(d.meta, sizeof(d.meta), ms); free(ms); } }
    }
    NowStr(d.updated_at, (int)sizeof(d.updated_at));
    if (!eq_dev_save(&d)) return eq_fail("DB_ERROR", "装备保存失败", err, ecap);
    {
        cJSON* t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "kind", "register");
        cJSON_AddStringToObject(t, "name", d.name);
        cJSON_AddStringToObject(t, "category", d.category);
        eq_append_telemetry(d.id, t);
    }
    {
        char det[256]; snprintf(det, sizeof(det), "category=%s protocol=%s case=%s", d.category, d.protocol, d.case_id);
        Audit("api", "EQUIP_REGISTER", "equip", d.id, det);
    }
    {
        cJSON* o = cJSON_CreateObject();
        cJSON* dj = cJSON_CreateObject();
        eq_dev_add(dj, &d);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddItemToObject(o, "device", dj);
        cJSON_AddStringToObject(o, "message", "装备已登记");
        return eq_print(o);
    }
}

static char* eq_action_list(cJSON* root) {
    const char* cid = eq_jstr(root, "case_id");
    const char* cat = eq_jstr(root, "category");
    char ncat[32] = "";
    EquipDev ds[EQ_MAX_DEV];
    int n, i;
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    if (cat[0]) { eq_norm_cat(cat, ncat, (int)sizeof(ncat)); cat = ncat; }
    n = eq_load_all(ds, EQ_MAX_DEV, cid, cat);
    for (i = 0; i < n; i++) { cJSON* dj = cJSON_CreateObject(); eq_dev_add(dj, &ds[i]); cJSON_AddItemToArray(arr, dj); }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddNumberToObject(o, "count", n);
    cJSON_AddItemToObject(o, "devices", arr);
    return eq_print(o);
}

static char* eq_action_status(cJSON* root) {
    const char* id = eq_jstr(root, "id");
    EquipDev d;
    cJSON* o;
    if (!id[0]) id = eq_jstr(root, "device_id");
    if (!id[0] || !eq_dev_load(id, &d)) return eq_fail("NOT_FOUND", "装备不存在", NULL, 0);
    o = cJSON_CreateObject();
    {
        cJSON* dj = cJSON_CreateObject();
        eq_dev_add(dj, &d);
        cJSON_AddItemToObject(o, "device", dj);
    }
    {
        cJSON* tarr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT seq,ts,data FROM equip_telemetry WHERE device_id=? ORDER BY seq DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, d.id);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* t = cJSON_CreateObject();
                cJSON_AddNumberToObject(t, "seq", S.column_int(st, 0));
                cJSON_AddStringToObject(t, "ts", eq_col(st, 1));
                cJSON_AddStringToObject(t, "data", eq_col(st, 2));
                cJSON_AddItemToArray(tarr, t);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(o, "telemetry", tarr);
    }
    {
        cJSON* carr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,action,params,status,result,created_at,acked_at FROM equip_commands WHERE device_id=? ORDER BY created_at DESC LIMIT 12", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, d.id);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* c = cJSON_CreateObject();
                cJSON_AddStringToObject(c, "id", eq_col(st, 0));
                cJSON_AddStringToObject(c, "action", eq_col(st, 1));
                cJSON_AddStringToObject(c, "params", eq_col(st, 2));
                cJSON_AddStringToObject(c, "status", eq_col(st, 3));
                cJSON_AddStringToObject(c, "result", eq_col(st, 4));
                cJSON_AddStringToObject(c, "created_at", eq_col(st, 5));
                cJSON_AddStringToObject(c, "acked_at", eq_col(st, 6));
                cJSON_AddItemToArray(carr, c);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(o, "commands", carr);
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    return eq_print(o);
}

static char* eq_action_telemetry(cJSON* root) {
    const char* rawid = eq_jstr(root, "id");
    EquipDev d;
    if (!rawid[0]) rawid = eq_jstr(root, "device_id");
    if (!rawid[0]) rawid = eq_jstr(root, "deviceId");
    if (!rawid[0]) return eq_fail("BAD_REQUEST", "缺少设备 id", NULL, 0);
    if (!eq_dev_load(rawid, &d)) {
        memset(&d, 0, sizeof(d));
        eq_copy(d.id, sizeof(d.id), rawid);
        if (eq_jstr(root, "category")[0] || eq_jstr(root, "type")[0]) {
            const char* c = eq_jstr(root, "category")[0] ? eq_jstr(root, "category") : eq_jstr(root, "type");
            eq_norm_cat(c, d.category, (int)sizeof(d.category));
        } else eq_copy(d.category, sizeof(d.category), "custom");
        eq_copy(d.name, sizeof(d.name), eq_jstr(root, "name")[0] ? eq_jstr(root, "name") : rawid);
        eq_copy(d.protocol, sizeof(d.protocol), eq_jstr(root, "protocol")[0] ? eq_jstr(root, "protocol") : "queue");
        eq_copy(d.case_id, sizeof(d.case_id), eq_jstr(root, "case_id"));
        /* 状态留空，由下方 eq_apply_state/默认 ONLINE 处理（收到遥测即视为在线） */
    }
    eq_apply_state(&d, root);
    if (!cJSON_GetObjectItemCaseSensitive(root, "status") && !d.status[0]) eq_copy(d.status, sizeof(d.status), "ONLINE");
    if (cJSON_GetObjectItemCaseSensitive(root, "link")) eq_copy(d.endpoint, sizeof(d.endpoint), eq_jstr(root, "link"));
    if (cJSON_GetObjectItemCaseSensitive(root, "meta")) {
        cJSON* mv = cJSON_GetObjectItemCaseSensitive(root, "meta");
        if (cJSON_IsString(mv)) eq_copy(d.meta, sizeof(d.meta), mv->valuestring);
        else { char* ms = cJSON_PrintUnformatted(mv); if (ms) { eq_copy(d.meta, sizeof(d.meta), ms); free(ms); } }
    }
    NowStr(d.updated_at, (int)sizeof(d.updated_at));
    if (!eq_dev_save(&d)) return eq_fail("DB_ERROR", "遥测保存失败", NULL, 0);
    {
        cJSON* t = cJSON_CreateObject();
        cJSON_AddStringToObject(t, "kind", "telemetry");
        cJSON_AddStringToObject(t, "status", d.status);
        if (d.battery[0]) cJSON_AddNumberToObject(t, "battery", atof(d.battery));
        eq_append_telemetry(d.id, t);
    }
    {
        const char* stt = d.status;
        if (d.case_id[0] && (strstr(stt, "SOS") || strstr(stt, "ALARM") || strstr(stt, "PANIC") || strstr(stt, "EMERGENCY"))) {
            char eid[64], nowe[32], msg[300];
            sqlite3_stmt* st2 = NULL;
            char todo_id[64] = "";
            NewId("eqe", eid, (int)sizeof(eid));
            NowStr(nowe, (int)sizeof(nowe));
            snprintf(msg, sizeof(msg), "装备 %s（%s）触发状态告警：%s", d.name, d.id, stt);
            DbLock();
            if (S.prepare_v2(g_db, "INSERT INTO equip_events(id,case_id,kind,device_id,severity,message,created_at,handled) VALUES(?,?,?,?,?,?,?,'0')", -1, &st2, NULL) == SQLITE_OK) {
                eq_bind(st2, 1, eid); eq_bind(st2, 2, d.case_id); eq_bind(st2, 3, "device_alarm"); eq_bind(st2, 4, d.id);
                eq_bind(st2, 5, "high"); eq_bind(st2, 6, msg); eq_bind(st2, 7, nowe);
                S.step(st2); S.finalize(st2);
            }
            DbUnlock();
            {
                char title[300], meta[300];
                snprintf(title, sizeof(title), "处置装备告警：%s（%s）", d.name, stt);
                snprintf(meta, sizeof(meta), "{\"device_id\":\"%s\",\"status\":\"%s\"}", d.id, stt);
                if (eq_add_todo_record(d.case_id, title, "high", meta, todo_id, (int)sizeof(todo_id))) {
                    /* 告警写入待办 */
                }
            }
            Audit("api", "EQUIP_ALARM", "equip", d.id, msg);
        }
    }
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "id", d.id);
        cJSON_AddStringToObject(o, "ts", d.updated_at);
        cJSON_AddBoolToObject(o, "online", 1);
        return eq_print(o);
    }
}

static char* eq_action_command(cJSON* root) {
    const char* did = eq_jstr(root, "device_id");
    cJSON* params = cJSON_GetObjectItemCaseSensitive(root, "params");
    cJSON* res;
    char* out;
    if (!did[0]) did = eq_jstr(root, "id");
    if (!did[0]) did = eq_jstr(root, "device");
    if (!did[0]) return eq_fail("BAD_REQUEST", "缺少 device_id", NULL, 0);
    if (!eq_jstr(root, "action")[0]) return eq_fail("BAD_REQUEST", "缺少 action", NULL, 0);
    res = eq_run_command(did, eq_jstr(root, "action"), params, eq_jstr(root, "mission_id"), eq_jstr(root, "case_id"));
    out = eq_print(res);
    return out;
}

static char* eq_action_commands(cJSON* root) {
    const char* id = eq_jstr(root, "id");
    sqlite3_stmt* st = NULL;
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    if (!id[0]) id = eq_jstr(root, "device_id");
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,device_id,mission_id,action,params,status,created_at FROM equip_commands WHERE status='PENDING' AND (?='' OR device_id=?) ORDER BY created_at ASC LIMIT 50", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, id); eq_bind(st, 2, id);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* c = cJSON_CreateObject();
            cJSON_AddStringToObject(c, "id", eq_col(st, 0));
            cJSON_AddStringToObject(c, "device_id", eq_col(st, 1));
            cJSON_AddStringToObject(c, "mission_id", eq_col(st, 2));
            cJSON_AddStringToObject(c, "action", eq_col(st, 3));
            cJSON_AddStringToObject(c, "params", eq_col(st, 4));
            cJSON_AddStringToObject(c, "status", eq_col(st, 5));
            cJSON_AddStringToObject(c, "created_at", eq_col(st, 6));
            cJSON_AddItemToArray(arr, c);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "commands", arr);
    cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
    return eq_print(o);
}

static char* eq_action_ack(cJSON* root) {
    const char* cid = eq_jstr(root, "command_id");
    const char* stt = eq_jstr(root, "status");
    char now[32];
    sqlite3_stmt* st = NULL;
    if (!cid[0]) cid = eq_jstr(root, "id");
    if (!cid[0]) return eq_fail("BAD_REQUEST", "缺少 command_id", NULL, 0);
    if (!stt[0]) stt = "DONE";
    if (_stricmp(stt, "DONE") && _stricmp(stt, "FAILED")) return eq_fail("BAD_PARAM", "status 仅支持 DONE/FAILED", NULL, 0);
    {
        cJSON* rv = cJSON_GetObjectItemCaseSensitive(root, "result");
        char rbuf[4000] = "";
        if (rv) {
            if (cJSON_IsString(rv)) eq_copy(rbuf, (int)sizeof(rbuf), rv->valuestring);
            else { char* rs = cJSON_PrintUnformatted(rv); if (rs) { eq_copy(rbuf, (int)sizeof(rbuf), rs); free(rs); } }
        }
        NowStr(now, (int)sizeof(now));
        DbLock();
        if (S.prepare_v2(g_db, "UPDATE equip_commands SET status=?,result=?,acked_at=? WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, stt); eq_bind(st, 2, rbuf); eq_bind(st, 3, now); eq_bind(st, 4, cid);
            S.step(st); S.finalize(st);
        }
        if (S.prepare_v2(g_db, "UPDATE equip_devices SET updated_at=? WHERE id=(SELECT device_id FROM equip_commands WHERE id=?)", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, now); eq_bind(st, 2, cid);
            S.step(st); S.finalize(st);
        }
        DbUnlock();
    }
    {
        char det[180]; snprintf(det, sizeof(det), "status=%s", stt);
        Audit("api", "EQUIP_ACK", "equip", cid, det);
    }
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "command_id", cid);
        cJSON_AddStringToObject(o, "status", stt);
        return eq_print(o);
    }
}

static char* eq_action_remove(cJSON* root) {
    const char* id = eq_jstr(root, "id");
    char sql[64];
    if (!id[0]) id = eq_jstr(root, "device_id");
    if (!id[0]) return eq_fail("BAD_REQUEST", "缺少设备 id", NULL, 0);
    DbLock();
    {
        sqlite3_stmt* st = NULL;
        const char* tables[] = { "equip_devices", "equip_telemetry", "equip_commands" };
        int i;
        for (i = 0; i < 3; i++) {
            snprintf(sql, sizeof(sql), "DELETE FROM %s WHERE %s=?", tables[i], i == 0 ? "id" : "device_id");
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) { eq_bind(st, 1, id); S.step(st); S.finalize(st); }
        }
    }
    DbUnlock();
    Audit("api", "EQUIP_REMOVE", "equip", id, "device removed");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "id", id);
        cJSON_AddStringToObject(o, "message", "装备已移除");
        return eq_print(o);
    }
}

static char* eq_action_health(cJSON* root) {
    const char* cid = eq_jstr(root, "case_id");
    EquipDev ds[EQ_MAX_DEV];
    int n = eq_load_all(ds, EQ_MAX_DEV, cid, ""), i, online = 0, lowbat = 0;
    cJSON* o = cJSON_CreateObject();
    cJSON* probs = cJSON_CreateArray();
    int nl = 0;
    for (i = 0; i < n; i++) {
        int on = eq_is_online_db(ds[i].id);
        double bat = eq_str_num(ds[i].battery, -1);
        if (on) online++; else nl++;
        if (!on) {
            cJSON* p = cJSON_CreateObject();
            cJSON_AddStringToObject(p, "type", "offline");
            cJSON_AddStringToObject(p, "severity", "medium");
            cJSON_AddStringToObject(p, "device_id", ds[i].id);
            cJSON_AddStringToObject(p, "device_name", ds[i].name);
            cJSON_AddStringToObject(p, "message", "超过 90 秒未收到遥测，可能离线或电量耗尽");
            cJSON_AddStringToObject(p, "suggestion", "检查设备网络/网关；协议为 queue/sdk 时确认设备正在拉取 /equip/commands；必要时重新登记或切换 sim 演示设备");
            cJSON_AddItemToArray(probs, p);
        }
        if (bat >= 0 && bat < 20) {
            cJSON* p = cJSON_CreateObject();
            lowbat++;
            cJSON_AddStringToObject(p, "type", "low_battery");
            cJSON_AddStringToObject(p, "severity", "medium");
            cJSON_AddStringToObject(p, "device_id", ds[i].id);
            cJSON_AddStringToObject(p, "device_name", ds[i].name);
            cJSON_AddStringToObject(p, "message", "电量低于 20%");
            cJSON_AddStringToObject(p, "suggestion", "尽快返航/更换电池或充电，避免任务中断");
            cJSON_AddItemToArray(probs, p);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT c.id,c.device_id,c.action,c.created_at,d.name FROM equip_commands c LEFT JOIN equip_devices d ON d.id=c.device_id WHERE c.status='PENDING' AND (strftime('%s','now','localtime') - strftime('%s',c.created_at)) > 30 LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* p = cJSON_CreateObject();
                char msg[240];
                snprintf(msg, sizeof(msg), "指令 %s（%s）已超过 30 秒未回执", eq_col(st, 0), eq_col(st, 2));
                cJSON_AddStringToObject(p, "type", "stale_command");
                cJSON_AddStringToObject(p, "severity", "high");
                cJSON_AddStringToObject(p, "device_id", eq_col(st, 1));
                cJSON_AddStringToObject(p, "command_id", eq_col(st, 0));
                cJSON_AddStringToObject(p, "action", eq_col(st, 2));
                cJSON_AddStringToObject(p, "message", msg);
                cJSON_AddStringToObject(p, "suggestion", "确认设备/网关在线与协议适配：GET /equip/commands 拉取、POST /equip/ack 回执；http 设备检查 endpoint 连通性");
                cJSON_AddItemToArray(probs, p);
            }
            S.finalize(st);
        }
        DbUnlock();
    }
    /* 写入事件并清理旧事件 */
    {
        int np = cJSON_GetArraySize(probs), k;
        cJSON* pj;
        DbLock();
        eq_exec_raw("DELETE FROM equip_events WHERE id NOT IN (SELECT id FROM equip_events ORDER BY created_at DESC LIMIT 500)");
        for (k = 0; k < np && k < 20; k++) {
            pj = cJSON_GetArrayItem(probs, k);
            sqlite3_stmt* st = NULL;
            char eid[64], now[32];
            NewId("eqe", eid, (int)sizeof(eid));
            NowStr(now, (int)sizeof(now));
            if (S.prepare_v2(g_db, "INSERT INTO equip_events(id,case_id,kind,device_id,severity,message,created_at,handled) VALUES(?,?,?,?,?,?,?,'0')", -1, &st, NULL) == SQLITE_OK) {
                eq_bind(st, 1, eid); eq_bind(st, 2, cid); eq_bind(st, 3, eq_jstr(pj, "type")); eq_bind(st, 4, eq_jstr(pj, "device_id"));
                eq_bind(st, 5, eq_jstr(pj, "severity")); eq_bind(st, 6, eq_jstr(pj, "message")); eq_bind(st, 7, now);
                S.step(st); S.finalize(st);
            }
        }
        DbUnlock();
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddNumberToObject(o, "device_count", n);
    cJSON_AddNumberToObject(o, "online_count", online);
    cJSON_AddNumberToObject(o, "offline_count", nl);
    cJSON_AddNumberToObject(o, "low_battery_count", lowbat);
    cJSON_AddNumberToObject(o, "problem_count", cJSON_GetArraySize(probs));
    cJSON_AddItemToObject(o, "problems", probs);
    cJSON_AddStringToObject(o, "note", "巡检结果来自真实设备表与遥测时间戳；不会虚构在线状态。");
    {
        char det[160]; snprintf(det, sizeof(det), "devices=%d online=%d offline=%d problems=%d", n, online, nl, cJSON_GetArraySize(probs));
        Audit("api", "EQUIP_HEALTH", "equip", cid, det);
    }
    return eq_print(o);
}

static char* eq_action_events(cJSON* root) {
    const char* cid = eq_jstr(root, "case_id");
    sqlite3_stmt* st = NULL;
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,case_id,kind,device_id,severity,message,created_at,handled FROM equip_events WHERE (?='' OR case_id=?) ORDER BY created_at DESC LIMIT 50", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, cid); eq_bind(st, 2, cid);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* e = cJSON_CreateObject();
            cJSON_AddStringToObject(e, "id", eq_col(st, 0));
            cJSON_AddStringToObject(e, "case_id", eq_col(st, 1));
            cJSON_AddStringToObject(e, "kind", eq_col(st, 2));
            cJSON_AddStringToObject(e, "device_id", eq_col(st, 3));
            cJSON_AddStringToObject(e, "severity", eq_col(st, 4));
            cJSON_AddStringToObject(e, "message", eq_col(st, 5));
            cJSON_AddStringToObject(e, "created_at", eq_col(st, 6));
            cJSON_AddStringToObject(e, "handled", eq_col(st, 7));
            cJSON_AddItemToArray(arr, e);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "events", arr);
    cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
    return eq_print(o);
}

/* ================= 刑侦全流程落库：证据/保管链/线索/待办 ================= */
static int eq_add_evidence_record(const char* case_id, const char* type, const char* source, const char* desc, const char* hash_seed, char* out_id, int idcap) {
    char id[64], now[32], code[128], hash[65], canon[1200], prev[80] = "GENESIS";
    const char* ps[9];
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (!case_id || !case_id[0]) return 0;
    NewId("ev", id, (int)sizeof(id));
    NowStr(now, (int)sizeof(now));
    snprintf(code, sizeof(code), "EQ-%s", id + (strlen(id) > 8 ? strlen(id) - 8 : 0));
    snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", code, desc ? desc : "", type ? type : "", now, hash_seed ? hash_seed : "");
    Sha256Hex(canon, hash);
    ps[0] = id; ps[1] = case_id; ps[2] = code; ps[3] = type ? type : "视听资料"; ps[4] = source ? source : "equipment";
    ps[5] = hash; ps[6] = desc ? desc : ""; ps[7] = now; ps[8] = NULL;
    DbLock();
    {
        char sql[256];
        snprintf(sql, sizeof(sql), "CREATE TABLE IF NOT EXISTS evidence(id TEXT PRIMARY KEY, case_id TEXT, code TEXT, type TEXT, status TEXT, source TEXT, hash TEXT, description TEXT, collected_at TEXT)");
        eq_exec_raw(sql);
    }
    if (S.prepare_v2(g_db, "INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, id); eq_bind(st, 2, case_id); eq_bind(st, 3, code); eq_bind(st, 4, ps[3]);
        eq_bind(st, 5, "DISCOVERED"); eq_bind(st, 6, ps[4]); eq_bind(st, 7, hash); eq_bind(st, 8, ps[6]); eq_bind(st, 9, now);
        if (S.step(st) == SQLITE_DONE) ok = 1;
        S.finalize(st);
    }
    if (ok) {
        /* 保管链首条记录（与证据模块同一哈希链结构） */
        char cid[64], chash[65], prevbuf[80];
        sqlite3_stmt* s2 = NULL;
        eq_exec_raw("CREATE TABLE IF NOT EXISTS evidence_custody(id TEXT PRIMARY KEY, evidence_id TEXT, action TEXT, from_party TEXT, to_party TEXT, at TEXT, prev_hash TEXT, hash TEXT)");
        if (S.prepare_v2(g_db, "SELECT hash FROM evidence_custody WHERE evidence_id=? ORDER BY rowid DESC LIMIT 1", -1, &s2, NULL) == SQLITE_OK) {
            eq_bind(s2, 1, id);
            if (S.step(s2) == SQLITE_ROW) eq_copy(prevbuf, sizeof(prevbuf), eq_col(s2, 0));
            else eq_copy(prevbuf, sizeof(prevbuf), "GENESIS");
            S.finalize(s2);
            eq_copy(prev, sizeof(prev), prevbuf[0] ? prevbuf : "GENESIS");
        }
        {
            /* canonical 必须与入库列 from_party="equipment"、to_party="" 一致，否则保管链校验必然报哈希不符 */
            char canon2[400];
            snprintf(canon2, sizeof(canon2), "%s|%s|DISCOVERED|equipment||%s", prev, id, now);
            Sha256Hex(canon2, chash);
            NewId("cust", cid, (int)sizeof(cid));
            if (S.prepare_v2(g_db, "INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?,?)", -1, &s2, NULL) == SQLITE_OK) {
                eq_bind(s2, 1, cid); eq_bind(s2, 2, id); eq_bind(s2, 3, "DISCOVERED"); eq_bind(s2, 4, "equipment"); eq_bind(s2, 5, "");
                eq_bind(s2, 6, now); eq_bind(s2, 7, prev); eq_bind(s2, 8, chash);
                S.step(s2); S.finalize(s2);
            }
        }
    }
    DbUnlock();
    if (ok) {
        Audit("api", "EVIDENCE_CREATED", "evidence", id, code);
        if (out_id && idcap > 0) eq_copy(out_id, idcap, id);
    }
    return ok;
}

static int eq_add_clue_record(const char* case_id, const char* kind, const char* label, cJSON* payload, char* out_id, int idcap) {
    cJSON* req = cJSON_CreateObject();
    char* rq; char* rs; int ok = 0;
    if (!case_id || !case_id[0]) { cJSON_Delete(req); return 0; }
    cJSON_AddStringToObject(req, "case_id", case_id);
    cJSON_AddStringToObject(req, "modality", "manual");
    cJSON_AddStringToObject(req, "kind", kind ? kind : "equip_result");
    cJSON_AddStringToObject(req, "label", label ? label : "装备发现");
    cJSON_AddNumberToObject(req, "confidence", 0.7);
    cJSON_AddStringToObject(req, "source", "equip_linkage");
    cJSON_AddItemToObject(req, "payload", payload ? cJSON_Duplicate(payload, 1) : cJSON_CreateObject());
    rq = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    rs = XzCluesAdd(rq ? rq : "{}", NULL, 0);
    if (rq) free(rq);
    if (rs) {
        cJSON* rj = cJSON_Parse(rs);
        if (rj && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok"))) {
            ok = 1;
            if (out_id && idcap > 0) {
                cJSON* cl = cJSON_GetObjectItemCaseSensitive(rj, "clue");
                if (cl) { const char* cid = eq_jstr(cl, "clue_uid"); if (!cid[0]) cid = eq_jstr(cl, "id"); eq_copy(out_id, idcap, cid); }
            }
        }
        if (rj) cJSON_Delete(rj);
        free(rs);
    }
    return ok;
}

static int eq_add_todo_record(const char* case_id, const char* title, const char* priority, const char* meta_json, char* out_id, int idcap) {
    char id[64], now[32];
    sqlite3_stmt* st = NULL;
    int ok = 0;
    if (!case_id || !case_id[0]) return 0;
    NewId("todo", id, (int)sizeof(id));
    NowStr(now, (int)sizeof(now));
    DbLock();
    eq_exec_raw("CREATE TABLE IF NOT EXISTS agent_todos(id TEXT PRIMARY KEY, case_id TEXT, run_id TEXT DEFAULT '', agent TEXT DEFAULT '', title TEXT, status TEXT DEFAULT 'pending', priority TEXT DEFAULT 'normal', created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '', meta_json TEXT DEFAULT '{}')");
    if (S.prepare_v2(g_db, "INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) VALUES(?,?,?,?,?,'pending',?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, id); eq_bind(st, 2, case_id); eq_bind(st, 3, ""); eq_bind(st, 4, "equip_linkage");
        eq_bind(st, 5, title ? title : "复核装备协同结果"); eq_bind(st, 6, priority ? priority : "normal");
        eq_bind(st, 7, now); eq_bind(st, 8, now); eq_bind(st, 9, meta_json ? meta_json : "{}");
        if (S.step(st) == SQLITE_DONE) ok = 1;
        S.finalize(st);
    }
    DbUnlock();
    if (ok) {
        Audit("api", "EQUIP_TODO", "equip", id, title ? title : "");
        if (out_id && idcap > 0) eq_copy(out_id, idcap, id);
    }
    return ok;
}

/* ================= 多设备/多模块联动：生命探测/热成像→信号定位；抓拍/身份/检测→证据/线索/待办 ================= */
static cJSON* eq_case_linkage(const char* case_id, cJSON* steps) {
    cJSON* link = cJSON_CreateObject();
    cJSON* life = cJSON_CreateArray();
    cJSON* it;
    cJSON* ev_ids = cJSON_CreateArray();
    cJSON* clue_ids = cJSON_CreateArray();
    cJSON* todo_ids = cJSON_CreateArray();
    int npts = 0, nev = 0, nclue = 0;
    cJSON_AddBoolToObject(link, "ok", 0);
    cJSON_AddItemToObject(link, "evidence_ids", ev_ids);
    cJSON_AddItemToObject(link, "clue_ids", clue_ids);
    cJSON_AddItemToObject(link, "todo_ids", todo_ids);
    if (!case_id || !case_id[0]) { cJSON_AddStringToObject(link, "reason", "缺少 case_id，未执行联动"); cJSON_Delete(life); return link; }
    if (steps && cJSON_IsArray(steps)) {
        cJSON_ArrayForEach(it, steps) {
            cJSON* res = cJSON_GetObjectItemCaseSensitive(it, "result");
            cJSON* arrs[2];
            int ai;
            if (!res || !cJSON_IsObject(res)) res = it;
            arrs[0] = cJSON_GetObjectItemCaseSensitive(res, "detections");
            arrs[1] = cJSON_GetObjectItemCaseSensitive(res, "hotspots");
            for (ai = 0; ai < 2; ai++) {
                cJSON* p;
                cJSON* arr = arrs[ai];
                if (!arr || !cJSON_IsArray(arr)) continue;
                cJSON_ArrayForEach(p, arr) {
                    cJSON* lp;
                    double x, y, strength, acc;
                    if (!cJSON_IsObject(p)) continue;
                    if (!cJSON_GetObjectItemCaseSensitive(p, "x") || !cJSON_GetObjectItemCaseSensitive(p, "y")) continue;
                    x = eq_jnum(p, "x", 0); y = eq_jnum(p, "y", 0);
                    strength = eq_jnum(p, "strength", eq_jnum(p, "confidence", ai == 1 ? 0.7 : 0.8));
                    acc = eq_jnum(p, "accuracy", ai == 1 ? 3.0 : 4.0);
                    lp = cJSON_CreateObject();
                    cJSON_AddNumberToObject(lp, "x", x);
                    cJSON_AddNumberToObject(lp, "y", y);
                    cJSON_AddNumberToObject(lp, "strength", strength);
                    cJSON_AddNumberToObject(lp, "accuracy", acc);
                    cJSON_AddStringToObject(lp, "source", eq_jstr(p, "source")[0] ? eq_jstr(p, "source") : (ai == 1 ? "equip_thermal" : "equip_life_detector"));
                    cJSON_AddItemToArray(life, lp);
                    npts++;
                    if (npts >= 8) break;
                }
                if (npts >= 8) break;
            }
            if (npts >= 8) break;
        }
    }
    cJSON_AddNumberToObject(link, "life_points", npts);
    /* 证据 / 线索 / 待办：抓拍图、流地址、身份读取、检测结果、数据取证、生命/热成像检测 */
    if (steps && cJSON_IsArray(steps)) {
        cJSON_ArrayForEach(it, steps) {
            cJSON* res = cJSON_GetObjectItemCaseSensitive(it, "result");
            const char* did = eq_jstr(it, "device_id");
            const char* dname = eq_jstr(it, "device_name");
            const char* act = eq_jstr(it, "action");
            const char* label = eq_jstr(it, "label");
            const char* cid = eq_jstr(it, "command_id");
            int sim = eq_jbool(it, "simulated", 0);
            if (!res || !cJSON_IsObject(res)) continue;
            {
                const char* img = eq_jstr(res, "image");
                const char* stream = eq_jstr(res, "stream_url");
                if (img[0] || stream[0]) {
                    char desc[600], idbuf[64], source[220];
                    snprintf(desc, sizeof(desc), "装备抓拍/图传：%s（%s %s）%s%s%s", label[0] ? label : act, dname[0] ? dname : did, act,
                             img[0] ? " 图像=" : "", img[0] ? img : stream, sim ? " [虚拟演示数据]" : "");
                    snprintf(source, sizeof(source), "equip:%s:%s%s", did, cid, sim ? ":simulated" : "");
                    if (eq_add_evidence_record(case_id, "视听资料", source, desc, img[0] ? img : stream, idbuf, (int)sizeof(idbuf))) {
                        cJSON_AddItemToArray(ev_ids, cJSON_CreateString(idbuf)); nev++;
                    }
                }
                if (eq_jstr(res, "id_no")[0] || (eq_jstr(res, "name")[0] && !strcmp(act, "identify_card"))) {
                    char lab[300];
                    snprintf(lab, sizeof(lab), "装备读取证件：%s %s%s", eq_jstr(res, "name"), eq_jstr(res, "id_no"), sim ? "（虚拟演示）" : "");
                    if (eq_add_clue_record(case_id, "identity", lab, res, NULL, 0)) nclue++;
                }
                if (!strcmp(act, "sample_scan") || !strcmp(act, "test")) {
                    char desc[360], idbuf[64], source[220];
                    snprintf(desc, sizeof(desc), "装备检测结果：%s → %s%s", label[0] ? label : act, eq_jstr(res, "result")[0] ? eq_jstr(res, "result") : "见原始结果", sim ? " [虚拟演示数据]" : "");
                    snprintf(source, sizeof(source), "equip:%s:%s%s", did, cid, sim ? ":simulated" : "");
                    if (eq_add_evidence_record(case_id, "检测结果", source, desc, eq_jstr(res, "result"), idbuf, (int)sizeof(idbuf))) {
                        cJSON_AddItemToArray(ev_ids, cJSON_CreateString(idbuf)); nev++;
                    }
                }
                if (!strcmp(act, "analyze") || !strcmp(act, "export")) {
                    char desc[320], idbuf[64], source[220];
                    snprintf(desc, sizeof(desc), "电子数据装备：%s %s%s", dname[0] ? dname : did, label[0] ? label : act, sim ? " [虚拟演示数据]" : "");
                    snprintf(source, sizeof(source), "equip:%s:%s%s", did, cid, sim ? ":simulated" : "");
                    if (eq_add_evidence_record(case_id, "电子数据", source, desc, eq_jstr(res, "action"), idbuf, (int)sizeof(idbuf))) {
                        cJSON_AddItemToArray(ev_ids, cJSON_CreateString(idbuf)); nev++;
                    }
                }
            }
        }
    }
    if (!strcmp(eq_jstr(link, "reason"), "")) {
        if (npts <= 0) {
            char title[360], meta[360], todo_id[64];
            cJSON_AddNumberToObject(link, "evidence_created", nev);
            cJSON_AddNumberToObject(link, "clues_created", nclue);
            snprintf(title, sizeof(title), "复核装备协同结果：证据 %d 份 / 线索 %d 条 / 生命热成像点 0 个", nev, nclue);
            snprintf(meta, sizeof(meta), "{\"evidence\":%d,\"clues\":%d,\"life_points\":0}", nev, nclue);
            if ((nev > 0 || nclue > 0) && eq_add_todo_record(case_id, title, "normal", meta, todo_id, (int)sizeof(todo_id))) {
                cJSON_AddItemToArray(todo_ids, cJSON_CreateString(todo_id));
            }
            cJSON_AddBoolToObject(link, "ok", (nev > 0 || nclue > 0) ? 1 : 0);
            cJSON_AddStringToObject(link, "reason", (nev > 0 || nclue > 0) ? "已联动生成案件证据/线索/待办（无生命热成像点位）" : "本次设备执行结果中未发现可联动数据");
            cJSON_Delete(life);
            return link;
        }
    }
    {
        cJSON* ing = cJSON_CreateObject();
        cJSON* sol = cJSON_CreateObject();
        char* rq = NULL; char* rs = NULL;
        cJSON_AddStringToObject(ing, "case_id", case_id);
        cJSON_AddStringToObject(ing, "device_id", "equip-linkage");
        cJSON_AddStringToObject(ing, "device_name", "装备联动(生命探测/热成像)");
        cJSON_AddStringToObject(ing, "role", "sensor");
        cJSON_AddItemToObject(ing, "life", cJSON_Duplicate(life, 1));
        rq = cJSON_PrintUnformatted(ing); cJSON_Delete(ing);
        rs = XzSigLocAction("ingest", rq ? rq : "{}", NULL, 0);
        if (rq) free(rq);
        {
            cJSON* rj = rs ? cJSON_Parse(rs) : NULL;
            int ing_ok = rj && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok"));
            cJSON_AddBoolToObject(link, "sigloc_ingested", ing_ok ? 1 : 0);
            if (!ing_ok) cJSON_AddStringToObject(link, "ingest_message", rj ? eq_jstr(rj, "message") : "信号定位 ingest 无返回");
            if (rj) cJSON_Delete(rj);
        }
        if (rs) free(rs);
        cJSON_AddStringToObject(sol, "case_id", case_id);
        cJSON_AddBoolToObject(sol, "use_llm", 0);
        cJSON_AddBoolToObject(sol, "include_siblings", 1);
        rq = cJSON_PrintUnformatted(sol); cJSON_Delete(sol);
        rs = XzSigLocAction("solve", rq ? rq : "{}", NULL, 0);
        if (rq) free(rq);
        {
            cJSON* rj = rs ? cJSON_Parse(rs) : NULL;
            cJSON* lr = cJSON_CreateObject();
            if (rj && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok"))) {
                cJSON* est = cJSON_GetObjectItemCaseSensitive(rj, "estimate");
                cJSON_AddBoolToObject(lr, "ok", 1);
                if (est) cJSON_AddItemToObject(lr, "estimate", cJSON_Duplicate(est, 1));
                if (cJSON_GetObjectItemCaseSensitive(rj, "estimate_id")) cJSON_AddStringToObject(lr, "estimate_id", eq_jstr(rj, "estimate_id"));
            } else {
                cJSON_AddBoolToObject(lr, "ok", 0);
                cJSON_AddStringToObject(lr, "code", rj ? eq_jstr(rj, "code") : "NO_RESPONSE");
                cJSON_AddStringToObject(lr, "message", rj ? eq_jstr(rj, "message") : "信号定位求解无返回（点位已入库，等待其他证据）");
            }
            cJSON_AddBoolToObject(link, "ok", 1);
            cJSON_AddItemToObject(link, "sigloc", lr);
            if (rj) cJSON_Delete(rj);
        }
        if (rs) free(rs);
        {
            cJSON* pl = cJSON_CreateObject();
            cJSON* pts = cJSON_CreateArray();
            cJSON_ArrayForEach(it, life) cJSON_AddItemToArray(pts, cJSON_Duplicate(it, 1));
            cJSON_AddItemToObject(pl, "points", pts);
            cJSON_AddNumberToObject(pl, "count", npts);
            {
                char lab[320], cbuf[64];
                snprintf(lab, sizeof(lab), "装备联动：生命探测/热成像发现 %d 个疑似目标点位，已写入信号定位融合", npts);
                if (eq_add_clue_record(case_id, "equip_detection", lab, pl, cbuf, (int)sizeof(cbuf))) {
                    cJSON_AddItemToArray(clue_ids, cJSON_CreateString(cbuf)); nclue++;
                }
            }
            cJSON_Delete(pl);
        }
        cJSON_AddNumberToObject(link, "evidence_created", nev);
        cJSON_AddNumberToObject(link, "clues_created", nclue);
        {
            char title[360], meta[360], todo_id[64];
            snprintf(title, sizeof(title), "复核装备协同结果：证据 %d 份 / 线索 %d 条 / 生命热成像点 %d 个", nev, nclue, npts);
            snprintf(meta, sizeof(meta), "{\"evidence\":%d,\"clues\":%d,\"life_points\":%d}", nev, nclue, npts);
            if (eq_add_todo_record(case_id, title, "high", meta, todo_id, (int)sizeof(todo_id))) cJSON_AddItemToArray(todo_ids, cJSON_CreateString(todo_id));
        }
        {
            char det[260];
            snprintf(det, sizeof(det), "life_points=%d evidence=%d clues=%d linked case=%s", npts, nev, nclue, case_id);
            Audit("api", "EQUIP_LINKAGE", "equip", case_id, det);
        }
    }
    cJSON_Delete(life);
    return link;
}

static int eq_pick_device(EquipDev* ds, int n, const char* category, const char* case_id, EquipDev** out) {
    int i, best = -1;
    double best_score = -1e9;
    for (i = 0; i < n; i++) {
        double sc = 0;
        if (strcmp(ds[i].category, category)) continue;
        if (case_id && case_id[0] && !strcmp(ds[i].case_id, case_id)) sc += 500;
        if (eq_is_online_db(ds[i].id)) sc += 200;
        sc += eq_str_num(ds[i].battery, 0) * 0.5;
        if (!strcmp(ds[i].protocol, "sim")) sc += 1;
        if (!strcmp(ds[i].protocol, "http")) sc += 30;
        if (sc > best_score) { best_score = sc; best = i; }
    }
    if (best < 0) return 0;
    *out = &ds[best];
    return 1;
}

typedef struct { const char* category; const char* action; const char* label; } EqStepReq;
static char* eq_action_mission(cJSON* root, char* err, int ecap) {
    const char* cid = eq_jstr(root, "case_id");
    char goal[32];
    cJSON* params_in = cJSON_GetObjectItemCaseSensitive(root, "params");
    cJSON* params = eq_sanitize_params(params_in);
    EquipDev* ds = (EquipDev*)calloc(EQ_MAX_DEV, sizeof(EquipDev));
    int nd, i;
    int execute = eq_jbool(root, "execute", 1);
    const EqStepReq* reqs = NULL;
    int nreq = 0;
    static const EqStepReq R_RESCUE[] = {
        {"life_detector","scan","生命探测扫描"}, {"thermal","thermal_scan","热成像搜索"}, {"drone","thermal_scan","无人机热成像搜寻"},
        {"robot_dog","patrol","机器狗巡逻搜索"}, {"ptz_ball","snapshot","布控球抓拍"}, {"bodycam","record_start","执法记录仪录像"},
        {"pda","signal_scan","移动终端信号扫描"}, {"pda","report_location","上报本机位置"}, {"beacon","beacon_on","肩灯信标"}, {"e_anklet","locate","电子脚环定位"}
    };
    static const EqStepReq R_SUSPECT[] = {
        {"ptz_ball","snapshot","布控球抓拍"}, {"ptz_ball","track_plate","车牌布控"}, {"bodycam","record_start","执法记录仪录像"},
        {"drone","thermal_scan","无人机热成像搜寻"}, {"robot_dog","patrol","机器狗巡查"}, {"pda","signal_scan","移动终端信号扫描"},
        {"e_anklet","locate","电子脚环定位"}, {"vehicle","locate","警车定位"}, {"ar_glasses","display_push","AR眼镜推送目标"}
    };
    static const EqStepReq R_SURVEIL[] = {
        {"ptz_ball","record_start","布控球录像"}, {"bodycam","record_start","执法记录仪录像"}, {"drone","record_start","无人机录像"},
        {"mobile_command","live_stream","指挥车图传"}, {"vehicle","record_start","车载录像"}
    };
    static const EqStepReq R_PATROL[] = {
        {"vehicle","locate","警车定位"}, {"robot_dog","patrol","机器狗巡逻"}, {"drone","thermal_scan","无人机巡查"},
        {"beacon","beacon_on","警员肩灯定位"}, {"pda","report_location","警务通上报位置"}, {"ar_glasses","locate","AR眼镜定位"}
    };
    static const EqStepReq R_FORENSIC[] = {
        {"bodycam","snapshot","执法记录仪抓拍"}, {"ar_glasses","snapshot","AR第一视角抓拍"}, {"phone_forensics","analyze","手机取证分析"},
        {"id_reader","read_id","身份证读取"}, {"ims_detector","sample_scan","毒品/爆炸物采样检测"}, {"alcohol_tester","test","酒精检测"}
    };
    static const EqStepReq R_CASE[] = {
        {"pda","signal_scan","移动终端信号扫描"}, {"life_detector","scan","生命探测扫描"}, {"thermal","thermal_scan","热成像搜索"},
        {"drone","thermal_scan","无人机热成像搜寻"}, {"robot_dog","patrol","机器狗现场巡查"}, {"ptz_ball","snapshot","布控球抓拍"},
        {"bodycam","record_start","执法记录仪录像"}, {"ar_glasses","snapshot","AR第一视角抓拍"}, {"vehicle","locate","警车定位"},
        {"phone_forensics","analyze","手机取证分析"}, {"id_reader","read_id","身份证读取"}, {"ims_detector","sample_scan","毒品/爆炸物采样检测"},
        {"alcohol_tester","test","酒精检测"}
    };
    cJSON *plan = cJSON_CreateArray();
    cJSON* o;
    cJSON* linkage = NULL;
    char mid[64], title[160], report[2000], now[32];
    int done = 0, pending = 0, failed = 0, skipped = 0, ran = 0;
    const char* rawgoal = eq_jstr(root, "goal");
    if (!rawgoal[0]) rawgoal = eq_jstr(root, "type");
    if (!rawgoal[0]) rawgoal = eq_jstr(root, "mission");
    if (!rawgoal[0]) { cJSON_Delete(params); free(ds); return eq_fail("BAD_REQUEST", "缺少 goal（search_rescue/search_suspect/surveil/patrol/forensics）", err, ecap); }
    if (strstr(rawgoal, "搜救") || strstr(rawgoal, "search_rescue") || strstr(rawgoal, "rescue") || strstr(rawgoal, "搜索救援")) { eq_copy(goal, sizeof(goal), "search_rescue"); reqs = R_RESCUE; nreq = (int)(sizeof(R_RESCUE) / sizeof(R_RESCUE[0])); eq_copy(title, sizeof(title), "搜救搜索协同任务"); }
    else if (strstr(rawgoal, "搜捕") || strstr(rawgoal, "嫌疑人") || strstr(rawgoal, "search_suspect") || strstr(rawgoal, "suspect")) { eq_copy(goal, sizeof(goal), "search_suspect"); reqs = R_SUSPECT; nreq = (int)(sizeof(R_SUSPECT) / sizeof(R_SUSPECT[0])); eq_copy(title, sizeof(title), "搜捕嫌疑人协同任务"); }
    else if (strstr(rawgoal, "布控") || strstr(rawgoal, "监控") || strstr(rawgoal, "surveil")) { eq_copy(goal, sizeof(goal), "surveil"); reqs = R_SURVEIL; nreq = (int)(sizeof(R_SURVEIL) / sizeof(R_SURVEIL[0])); eq_copy(title, sizeof(title), "监控布控协同任务"); }
    else if (strstr(rawgoal, "巡逻") || strstr(rawgoal, "patrol")) { eq_copy(goal, sizeof(goal), "patrol"); reqs = R_PATROL; nreq = (int)(sizeof(R_PATROL) / sizeof(R_PATROL[0])); eq_copy(title, sizeof(title), "立体巡逻协同任务"); }
    else if (strstr(rawgoal, "取证") || strstr(rawgoal, "forensic")) { eq_copy(goal, sizeof(goal), "forensics"); reqs = R_FORENSIC; nreq = (int)(sizeof(R_FORENSIC) / sizeof(R_FORENSIC[0])); eq_copy(title, sizeof(title), "现场取证协同任务"); }
    else if (strstr(rawgoal, "全流程") || strstr(rawgoal, "案件") || strstr(rawgoal, "case_full") || strstr(rawgoal, "investigation")) { eq_copy(goal, sizeof(goal), "case_full"); reqs = R_CASE; nreq = (int)(sizeof(R_CASE) / sizeof(R_CASE[0])); eq_copy(title, sizeof(title), "刑侦全流程装备协同任务"); }
    else { cJSON_Delete(params); free(ds); return eq_fail("BAD_GOAL", "未知任务目标（支持 search_rescue / search_suspect / surveil / patrol / forensics / case_full）", err, ecap); }
    if (!ds) { cJSON_Delete(params); return eq_fail("NOMEM", "内存不足", err, ecap); }
    NewId("ms", mid, (int)sizeof(mid));
    NowStr(now, (int)sizeof(now));
    nd = eq_load_all(ds, EQ_MAX_DEV, cid, "");
    for (i = 0; i < nreq; i++) {
        EquipDev* dv = NULL;
        cJSON* st = cJSON_CreateObject();
        cJSON_AddNumberToObject(st, "step", i + 1);
        cJSON_AddStringToObject(st, "label", reqs[i].label);
        cJSON_AddStringToObject(st, "category_required", reqs[i].category);
        cJSON_AddStringToObject(st, "action", reqs[i].action);
        if (!eq_pick_device(ds, nd, reqs[i].category, cid, &dv)) {
            cJSON_AddStringToObject(st, "status", "SKIPPED");
            cJSON_AddStringToObject(st, "reason", "未接入该类装备");
            skipped++;
        } else {
            cJSON_AddStringToObject(st, "device_id", dv->id);
            cJSON_AddStringToObject(st, "device_name", dv->name);
            if (!execute) {
                cJSON_AddStringToObject(st, "status", "PLANNED");
            } else {
                cJSON* r = eq_run_command(dv->id, reqs[i].action, params, mid, cid);
                const char* rs = eq_jstr(r, "status");
                cJSON_AddStringToObject(st, "status", rs[0] ? rs : "FAILED");
                if (cJSON_GetObjectItemCaseSensitive(r, "result")) cJSON_AddItemToObject(st, "result", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(r, "result"), 1));
                if (cJSON_GetObjectItemCaseSensitive(r, "message")) cJSON_AddStringToObject(st, "message", eq_jstr(r, "message"));
                if (cJSON_GetObjectItemCaseSensitive(r, "simulated")) cJSON_AddBoolToObject(st, "simulated", eq_jbool(r, "simulated", 0));
                if (cJSON_GetObjectItemCaseSensitive(r, "command_id")) cJSON_AddStringToObject(st, "command_id", eq_jstr(r, "command_id"));
                if (eq_jbool(r, "executed", 0)) done++; else if (!strcmp(rs, "PENDING")) pending++; else failed++;
                cJSON_Delete(r);
                ran++;
            }
        }
        cJSON_AddItemToArray(plan, st);
    }
    {
        const char* mstatus;
        if (execute && cid[0]) linkage = eq_case_linkage(cid, plan);
        if (!execute) mstatus = "PLANNED";
        else if (ran == 0) mstatus = "NO_DEVICE";
        else if (failed == 0 && pending == 0 && done > 0) mstatus = "COMPLETED";
        else if (done > 0) mstatus = "PARTIAL";
        else if (pending > 0 && failed == 0) mstatus = "QUEUED";
        else mstatus = "FAILED";
        if (!execute) snprintf(report, sizeof(report), "任务「%s」已规划 %d 步（仅规划未执行）：可执行 %d 类，缺设备跳过 %d 步。", title, nreq, nreq - skipped, skipped);
        else snprintf(report, sizeof(report), "任务「%s」状态 %s：共 %d 步，已执行 %d，排队待回执 %d，失败 %d，因缺少装备跳过 %d。%s",
                      title, mstatus, nreq, done, pending, failed, skipped,
                      !strcmp(mstatus, "NO_DEVICE") ? "请先登记/接入对应装备，或使用虚拟演示设备体验。" : "执行结果均可按 command_id 追溯，请人工监护真实设备动作。");
        if (linkage && eq_jbool(linkage, "ok", 0)) {
            char ltxt[300];
            snprintf(ltxt, sizeof(ltxt), " 自动联动：已将 %d 个生命探测/热成像点位写入信号定位并尝试融合求解。", (int)eq_jnum(linkage, "life_points", 0));
            strncat(report, ltxt, sizeof(report) - strlen(report) - 1);
        }
        {
            cJSON* pj = plan;
            char* ps = cJSON_PrintUnformatted(pj);
            sqlite3_stmt* st = NULL;
            DbLock();
            if (S.prepare_v2(g_db, "INSERT INTO equip_missions(id,case_id,goal,title,status,plan,results,report,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
                eq_bind(st, 1, mid); eq_bind(st, 2, cid); eq_bind(st, 3, goal); eq_bind(st, 4, title); eq_bind(st, 5, mstatus);
                eq_bind(st, 6, ps ? ps : "[]"); eq_bind(st, 7, ps ? ps : "[]"); eq_bind(st, 8, report); eq_bind(st, 9, now); eq_bind(st, 10, now);
                S.step(st); S.finalize(st);
            }
            DbUnlock();
            if (ps) free(ps);
        }
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "tool", "equip_mission");
        cJSON_AddStringToObject(o, "mission_id", mid);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddStringToObject(o, "goal", goal);
        cJSON_AddStringToObject(o, "title", title);
        cJSON_AddStringToObject(o, "status", mstatus);
        cJSON_AddStringToObject(o, "summary", report);
        cJSON_AddItemToObject(o, "steps", plan);
        {
            cJSON* c = cJSON_CreateObject();
            cJSON_AddNumberToObject(c, "done", done); cJSON_AddNumberToObject(c, "pending", pending);
            cJSON_AddNumberToObject(c, "failed", failed); cJSON_AddNumberToObject(c, "skipped", skipped);
            cJSON_AddItemToObject(o, "counts", c);
        }
        if (linkage) cJSON_AddItemToObject(o, "linkage", linkage);
        cJSON_AddBoolToObject(o, "requires_human_review", 1);
        Audit("api", "EQUIP_MISSION", "equip", mid, report);
    }
    cJSON_Delete(params);
    { char* outm = eq_print(o); free(ds); return outm; }
}

static char* eq_action_missions(cJSON* root) {
    const char* cid = eq_jstr(root, "case_id");
    int limit = (int)eq_jnum(root, "limit", 20);
    sqlite3_stmt* st = NULL;
    cJSON* o = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char sql[256];
    if (limit < 1) limit = 1;
    if (limit > 50) limit = 50;
    snprintf(sql, sizeof(sql), "SELECT id,case_id,goal,title,status,report,created_at FROM equip_missions WHERE (?='' OR case_id=?) ORDER BY created_at DESC, id DESC LIMIT %d", limit);
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        eq_bind(st, 1, cid); eq_bind(st, 2, cid);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* m = cJSON_CreateObject();
            cJSON_AddStringToObject(m, "id", eq_col(st, 0));
            cJSON_AddStringToObject(m, "case_id", eq_col(st, 1));
            cJSON_AddStringToObject(m, "goal", eq_col(st, 2));
            cJSON_AddStringToObject(m, "title", eq_col(st, 3));
            cJSON_AddStringToObject(m, "status", eq_col(st, 4));
            cJSON_AddStringToObject(m, "report", eq_col(st, 5));
            cJSON_AddStringToObject(m, "created_at", eq_col(st, 6));
            cJSON_AddItemToArray(arr, m);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "missions", arr);
    cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
    return eq_print(o);
}

static cJSON* eq_parse_json_loose(const char* s) {
    const char* a = s ? strchr(s, '{') : NULL;
    const char* b = s ? strrchr(s, '}') : NULL;
    char* tmp;
    size_t n;
    cJSON* j;
    if (!a || !b || b < a) return NULL;
    n = (size_t)(b - a + 1);
    tmp = (char*)malloc(n + 1);
    if (!tmp) return NULL;
    memcpy(tmp, a, n); tmp[n] = 0;
    j = cJSON_Parse(tmp);
    free(tmp);
    return j;
}

static char* eq_action_nl(cJSON* root, char* err, int ecap) {
    const char* text = eq_jstr(root, "text");
    const char* cid = eq_jstr(root, "case_id");
    int execute = eq_jbool(root, "execute", 1);
    EquipDev* ds = (EquipDev*)calloc(EQ_MAX_DEV, sizeof(EquipDev));
    int nd, i;
    char devbuf[16000], sys[12000], user[2400], model_out[65536], lerr[400] = "";
    cJSON *mj = NULL;
    cJSON* steps_out = NULL;
    int done = 0, pending = 0, failed = 0, executed = 0, nsteps = 0;
    char mid[64], now[32];
    if (!text[0]) { free(ds); return eq_fail("BAD_REQUEST", "缺少 text（自然语言/语音指令）", err, ecap); }
    if (!AiHasDeepSeek()) { free(ds); return eq_fail("AI_UNAVAILABLE", "大模型未配置：无法进行语义装备调度（可先使用 /equip/mission 规则任务或 /equip/command）", err, ecap); }
    if (!ds) return eq_fail("NOMEM", "内存不足", err, ecap);
    nd = eq_load_all(ds, EQ_MAX_DEV, cid[0] ? cid : NULL, "");
    if (nd == 0) nd = eq_load_all(ds, EQ_MAX_DEV, NULL, "");
    if (nd == 0) { free(ds); return eq_fail("NO_DEVICES", "尚未登记任何装备：请先 POST /equip/register 接入真实装备，或 POST /equip/seed_demo 登记虚拟演示设备", err, ecap); }
    if (nd > 40) nd = 40;
    devbuf[0] = 0;
    {
        cJSON* darr = cJSON_CreateArray();
        for (i = 0; i < nd; i++) {
            cJSON* d = cJSON_CreateObject();
            const EquipCat* c = eq_find_cat(ds[i].category);
            cJSON_AddStringToObject(d, "device_id", ds[i].id);
            cJSON_AddStringToObject(d, "name", ds[i].name);
            cJSON_AddStringToObject(d, "category", ds[i].category);
            cJSON_AddStringToObject(d, "category_label", c ? c->label : ds[i].category);
            cJSON_AddStringToObject(d, "protocol", ds[i].protocol);
            cJSON_AddBoolToObject(d, "online", eq_is_online_db(ds[i].id) ? 1 : 0);
            cJSON_AddStringToObject(d, "status", ds[i].status);
            cJSON_AddStringToObject(d, "case_id", ds[i].case_id);
            cJSON_AddStringToObject(d, "allowed_actions", c ? c->actions : "ping,status");
            if (ds[i].capabilities[0]) cJSON_AddStringToObject(d, "extra_capabilities", ds[i].capabilities);
            if (ds[i].x[0] || ds[i].y[0]) { char pos[96]; snprintf(pos, sizeof(pos), "x=%.1f,y=%.1f", eq_str_num(ds[i].x, 0), eq_str_num(ds[i].y, 0)); cJSON_AddStringToObject(d, "local_pos", pos); }
            if (ds[i].lat[0] || ds[i].lng[0]) { char pos[128]; snprintf(pos, sizeof(pos), "lat=%.5f,lng=%.5f", eq_str_num(ds[i].lat, 0), eq_str_num(ds[i].lng, 0)); cJSON_AddStringToObject(d, "gnss", pos); }
            if (ds[i].battery[0]) cJSON_AddNumberToObject(d, "battery", eq_str_num(ds[i].battery, 0));
            cJSON_AddItemToArray(darr, d);
        }
        { char* js = cJSON_PrintUnformatted(darr); if (js) { eq_copy(devbuf, (int)sizeof(devbuf), js); free(js); } cJSON_Delete(darr); }
    }
    {
        char cats[3000] = "";
        for (i = 0; i < EQ_NCAT; i++) {
            char ln[360];
            snprintf(ln, sizeof(ln), "%s(%s): %s; ", EQ_CATS[i].id, EQ_CATS[i].label, EQ_CATS[i].actions);
            if (strlen(cats) + strlen(ln) < sizeof(cats) - 4) strncat(cats, ln, sizeof(cats) - strlen(cats) - 1);
        }
        snprintf(sys, sizeof(sys),
            "你是犀照「警用装备智能中枢」调度器。根据用户自然语言（可能来自语音转写）理解意图，并用给定装备清单规划 1~6 步设备动作。"
            "严格规则：只能使用设备清单中出现的 device_id 与该设备 allowed_actions/extra_capabilities 中存在的 action，禁止编造设备、动作或执行结果；"
            "跨多台设备可做蜂群协同（例如无人机热成像搜索 + 布控球抓拍 + 执法记录仪录像）。只输出严格 JSON，不要 Markdown："
            "{\"intent\":\"简短意图\",\"summary\":\"一句话计划\",\"steps\":[{\"device_id\":\"清单中的设备ID\",\"action\":\"允许的动作ID\",\"params\":{},\"label\":\"中文步骤名\",\"reason\":\"为什么这样做\"}]}。"
            "params 仅可包含键：x,y,lat,lng,alt,angle,pan,tilt,zoom,seconds,text,distance,direction,plate,name,threshold,duration,route,hotspot,radius,channel,mode,fence,megaphone,area,target,source,tag,person,dx,dy,count,speed,heading,azimuth,floor,note；值必须是数字/布尔/字符串/简单数组。"
            "设备列表（含允许动作）：%s 。装备类别允许动作目录：%s", devbuf, cats);
    }
    snprintf(user, sizeof(user), "用户指令：%s\n当前案件：%s\n当前时间：%lld", text, cid[0] ? cid : "(未指定)", (long long)time(NULL));
    if (!AiJsonSimpleRoleMax("chat", cid, sys, user, 4096, model_out, (int)sizeof(model_out), lerr, (int)sizeof(lerr))) {
        char msg[520];
        snprintf(msg, sizeof(msg), "大模型解析失败：%s", lerr[0] ? lerr : "未知错误");
        free(ds);
        return eq_fail("AI_ERROR", msg, err, ecap);
    }
    mj = eq_parse_json_loose(model_out);
    if (!mj) { free(ds); return eq_fail("AI_INVALID_JSON", "大模型输出不是合法 JSON", err, ecap); }
    {
        cJSON* starr = cJSON_GetObjectItemCaseSensitive(mj, "steps");
        cJSON* warns = cJSON_CreateArray();
        cJSON* resarr = cJSON_CreateArray();
        const char* intent = eq_jstr(mj, "intent");
        const char* summary = eq_jstr(mj, "summary");
        char answer[1600];
        NewId("ms", mid, (int)sizeof(mid));
        NowStr(now, (int)sizeof(now));
        steps_out = cJSON_CreateArray();
        if (!starr || !cJSON_IsArray(starr)) {
            cJSON_Delete(warns); cJSON_Delete(resarr); cJSON_Delete(steps_out); cJSON_Delete(mj); free(ds);
            return eq_fail("INVALID_PLAN", "大模型未返回 steps 数组", err, ecap);
        }
        {
            cJSON* it;
            cJSON_ArrayForEach(it, starr) {
                const char* did;
                const char* act;
                EquipDev* dv = NULL;
                cJSON* params;
                cJSON* stobj;
                int k;
                if (nsteps >= 6) { cJSON_AddItemToArray(warns, cJSON_CreateString("步骤超过 6 步，已截断")); break; }
                if (!cJSON_IsObject(it)) continue;
                did = eq_jstr(it, "device_id");
                if (!did[0]) did = eq_jstr(it, "device");
                act = eq_jstr(it, "action");
                for (k = 0; k < nd; k++) if (!_stricmp(ds[k].id, did)) { dv = &ds[k]; break; }
                if (!dv) {
                    char w[240]; snprintf(w, sizeof(w), "步骤 %d 引用未知设备 %s，已丢弃", nsteps + 1, did);
                    cJSON_AddItemToArray(warns, cJSON_CreateString(w));
                    continue;
                }
                if (!eq_dev_can(dv, act)) {
                    char w[280]; snprintf(w, sizeof(w), "步骤 %d 动作 %s 不在装备 %s 能力白名单，已丢弃", nsteps + 1, act, dv->id);
                    cJSON_AddItemToArray(warns, cJSON_CreateString(w));
                    continue;
                }
                params = eq_sanitize_params(cJSON_GetObjectItemCaseSensitive(it, "params"));
                stobj = cJSON_CreateObject();
                cJSON_AddNumberToObject(stobj, "step", nsteps + 1);
                cJSON_AddStringToObject(stobj, "device_id", dv->id);
                cJSON_AddStringToObject(stobj, "device_name", dv->name);
                cJSON_AddStringToObject(stobj, "action", act);
                cJSON_AddStringToObject(stobj, "label", eq_jstr(it, "label")[0] ? eq_jstr(it, "label") : eq_action_label(act));
                if (eq_jstr(it, "reason")[0]) cJSON_AddStringToObject(stobj, "reason", eq_jstr(it, "reason"));
                cJSON_AddItemToObject(stobj, "params", params);
                if (!execute) {
                    cJSON_AddStringToObject(stobj, "status", "PLANNED");
                } else {
                    cJSON* r = eq_run_command(dv->id, act, params, mid, cid);
                    const char* rs = eq_jstr(r, "status");
                    cJSON_AddStringToObject(stobj, "status", rs[0] ? rs : "FAILED");
                    if (cJSON_GetObjectItemCaseSensitive(r, "command_id")) cJSON_AddStringToObject(stobj, "command_id", eq_jstr(r, "command_id"));
                    if (cJSON_GetObjectItemCaseSensitive(r, "result")) cJSON_AddItemToObject(stobj, "result", cJSON_Duplicate(cJSON_GetObjectItemCaseSensitive(r, "result"), 1));
                    if (cJSON_GetObjectItemCaseSensitive(r, "message")) cJSON_AddStringToObject(stobj, "message", eq_jstr(r, "message"));
                    if (cJSON_GetObjectItemCaseSensitive(r, "simulated")) cJSON_AddBoolToObject(stobj, "simulated", eq_jbool(r, "simulated", 0));
                    if (eq_jbool(r, "executed", 0)) { done++; executed++; }
                    else if (!strcmp(rs, "PENDING")) pending++;
                    else failed++;
                    cJSON_AddItemToArray(resarr, cJSON_Duplicate(stobj, 1));
                    cJSON_Delete(r);
                }
                cJSON_AddItemToArray(steps_out, stobj);
                nsteps++;
            }
        }
        if (nsteps == 0) {
            cJSON_Delete(warns); cJSON_Delete(resarr); cJSON_Delete(steps_out); cJSON_Delete(mj); free(ds);
            return eq_fail("INVALID_PLAN", "模型输出的所有步骤均未通过设备/动作白名单校验（未执行任何动作）", err, ecap);
        }
        {
            cJSON* linkage = (execute && cid[0]) ? eq_case_linkage(cid, steps_out) : NULL;
            char ltxt[280] = "";
            if (linkage && eq_jbool(linkage, "ok", 0)) {
                snprintf(ltxt, sizeof(ltxt), " 自动联动：已将 %d 个生命探测/热成像点位写入信号定位并尝试融合求解。", (int)eq_jnum(linkage, "life_points", 0));
            }
            snprintf(answer, sizeof(answer), "已理解意图：%s。%s。%s（执行 %d / 排队 %d / 失败 %d，%s；真实设备动作须人工监护）%s",
                     intent[0] ? intent : text, summary[0] ? summary : "已生成装备调度计划", execute ? "已按白名单执行" : "仅生成计划未执行",
                     executed, pending, failed, execute ? "可在任务与指令记录中追溯" : "可确认后重新下发", ltxt);
            {
                cJSON* mo = cJSON_CreateObject();
                cJSON* plan_for_store = cJSON_Duplicate(steps_out, 1);
                char* ps = cJSON_PrintUnformatted(plan_for_store);
                char* rs2 = cJSON_PrintUnformatted(resarr);
                sqlite3_stmt* st = NULL;
                const char* mstatus = !execute ? "PLANNED" : (failed == 0 && pending == 0 ? "COMPLETED" : (executed > 0 ? "PARTIAL" : (pending > 0 ? "QUEUED" : "FAILED")));
                DbLock();
                if (S.prepare_v2(g_db, "INSERT INTO equip_missions(id,case_id,goal,title,status,plan,results,report,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?)", -1, &st, NULL) == SQLITE_OK) {
                    eq_bind(st, 1, mid); eq_bind(st, 2, cid); eq_bind(st, 3, "nl"); eq_bind(st, 4, summary[0] ? summary : text);
                    eq_bind(st, 5, mstatus); eq_bind(st, 6, ps ? ps : "[]"); eq_bind(st, 7, rs2 ? rs2 : "[]"); eq_bind(st, 8, answer);
                    eq_bind(st, 9, now); eq_bind(st, 10, now);
                    S.step(st); S.finalize(st);
                }
                DbUnlock();
                if (ps) free(ps);
                if (rs2) free(rs2);
                cJSON_Delete(plan_for_store);
                cJSON_AddBoolToObject(mo, "ok", 1);
                cJSON_AddStringToObject(mo, "tool", "equip_nl");
                cJSON_AddStringToObject(mo, "text", text);
                cJSON_AddStringToObject(mo, "case_id", cid);
                cJSON_AddStringToObject(mo, "intent", intent);
                cJSON_AddStringToObject(mo, "summary", summary);
                cJSON_AddStringToObject(mo, "mission_id", mid);
                cJSON_AddStringToObject(mo, "status", mstatus);
                cJSON_AddItemToObject(mo, "plan", steps_out);
                cJSON_AddItemToObject(mo, "results", resarr);
                if (linkage) cJSON_AddItemToObject(mo, "linkage", linkage);
                cJSON_AddStringToObject(mo, "answer", answer);
                cJSON_AddNumberToObject(mo, "executed", executed);
                {
                    cJSON* c = cJSON_CreateObject();
                    cJSON_AddNumberToObject(c, "planned", nsteps); cJSON_AddNumberToObject(c, "done", done);
                    cJSON_AddNumberToObject(c, "pending", pending); cJSON_AddNumberToObject(c, "failed", failed);
                    cJSON_AddItemToObject(mo, "counts", c);
                }
                cJSON_AddItemToObject(mo, "warnings", warns);
                cJSON_AddBoolToObject(mo, "ai_used", 1);
                cJSON_AddNumberToObject(mo, "devices_considered", nd);
                cJSON_AddBoolToObject(mo, "requires_human_review", 1);
                cJSON_AddStringToObject(mo, "note", "大模型只理解意图并规划，设备/动作/参数均经 C 侧白名单校验后执行；sim 设备结果带 simulated 标记，非真实硬件；生命探测/热成像点位自动联动信号定位融合。");
                cJSON_Delete(mj);
                Audit("api", "EQUIP_NL", "equip", mid, answer);
                { char* outn = eq_print(mo); free(ds); return outn; }
            }
        }
    }
}

static char* eq_action_linkage(cJSON* root) {
    const char* cid = eq_jstr(root, "case_id");
    const char* mid = eq_jstr(root, "mission_id");
    cJSON* steps = cJSON_GetObjectItemCaseSensitive(root, "steps");
    cJSON* steps_local = NULL;
    cJSON* link;
    cJSON* o;
    if (!cid[0]) return eq_fail("BAD_REQUEST", "缺少 case_id", NULL, 0);
    if ((!steps || !cJSON_IsArray(steps)) && mid[0]) {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT plan FROM equip_missions WHERE id=?", -1, &st, NULL) == SQLITE_OK) {
            eq_bind(st, 1, mid);
            if (S.step(st) == SQLITE_ROW) steps_local = cJSON_Parse(eq_col(st, 0));
            S.finalize(st);
        }
        DbUnlock();
        steps = steps_local;
    }
    if (!steps || !cJSON_IsArray(steps)) { if (steps_local) cJSON_Delete(steps_local); return eq_fail("BAD_REQUEST", "需要 mission_id 或 steps 数组（含 detections/hotspots 结果）", NULL, 0); }
    link = eq_case_linkage(cid, steps);
    if (steps_local) cJSON_Delete(steps_local);
    o = cJSON_CreateObject();
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "tool", "equip_linkage");
    cJSON_AddStringToObject(o, "case_id", cid);
    cJSON_AddItemToObject(o, "linkage", link);
    return eq_print(o);
}

static char* eq_action_seed_demo(cJSON* root, char* err, int ecap) {
    const char* cid = eq_jstr(root, "case_id");
    typedef struct { const char* id; const char* cat; const char* name; double x, y, bat; } Seed;
    static const Seed S[] = {
        {"sim-drone", "drone", "[虚拟演示] 警用无人机", 10, 12, 92},
        {"sim-ball", "ptz_ball", "[虚拟演示] 移动布控球", 0, 0, 88},
        {"sim-bodycam", "bodycam", "[虚拟演示] 5G执法记录仪", 2, 1, 76},
        {"sim-life", "life_detector", "[虚拟演示] 雷达生命探测仪", 3, 1, 90},
        {"sim-thermal", "thermal", "[虚拟演示] 红外热成像仪", 4, 2, 85},
        {"sim-dog", "robot_dog", "[虚拟演示] 警用机器狗", 5, 3, 70},
        {"sim-pda", "pda", "[虚拟演示] 移动警务终端PDA", 1, 2, 95},
        {"sim-anklet", "e_anklet", "[虚拟演示] 电子脚环", 6.0, 3.0, 64},
        {"sim-vehicle", "vehicle", "[虚拟演示] 智能警车", 2, 2, 80},
        {"sim-command", "mobile_command", "[虚拟演示] 移动指挥车", 5, 6, 90},
        {"sim-uwb", "uwb_anchor", "[虚拟演示] UWB定位基站", 0, 5, 100},
        {"sim-ims", "ims_detector", "[虚拟演示] 毒品爆炸物检测仪", 3, 5, 82},
        {"sim-ar", "ar_glasses", "[虚拟演示] 警用AR眼镜", 2, 3, 75},
        {"sim-beacon", "beacon", "[虚拟演示] 蓝牙肩灯信标", 4, 4, 78},
        {"sim-pdt", "pdt_radio", "[虚拟演示] PDT数字对讲机", 1, 4, 86},
        {"sim-alcohol", "alcohol_tester", "[虚拟演示] 酒精检测仪", 2, 5, 84},
        {"sim-id", "id_reader", "[虚拟演示] 身份证/指纹采集", 1, 5, 90},
        {"sim-forensic", "phone_forensics", "[虚拟演示] 手机取证设备", 3, 6, 83}
    };
    int i, n = (int)(sizeof(S) / sizeof(S[0]));
    cJSON* arr = cJSON_CreateArray();
    char now[32];
    NowStr(now, (int)sizeof(now));
    for (i = 0; i < n; i++) {
        EquipDev d;
        memset(&d, 0, sizeof(d));
        eq_copy(d.id, sizeof(d.id), S[i].id);
        eq_copy(d.case_id, sizeof(d.case_id), cid);
        eq_copy(d.category, sizeof(d.category), S[i].cat);
        eq_copy(d.name, sizeof(d.name), S[i].name);
        eq_copy(d.protocol, sizeof(d.protocol), "sim");
        eq_copy(d.status, sizeof(d.status), "READY");
        eq_num_to_str(S[i].bat, d.battery, sizeof(d.battery));
        eq_num_to_str(S[i].x, d.x, sizeof(d.x));
        eq_num_to_str(S[i].y, d.y, sizeof(d.y));
        eq_num_to_str(39.90 + S[i].y * 0.0001, d.lat, sizeof(d.lat));
        eq_num_to_str(116.40 + S[i].x * 0.0001, d.lng, sizeof(d.lng));
        eq_copy(d.created_at, sizeof(d.created_at), now);
        eq_copy(d.updated_at, sizeof(d.updated_at), now);
        eq_copy(d.meta, sizeof(d.meta), "{\"virtual\":true,\"note\":\"演示/测试虚拟设备，不代表真实硬件\"}");
        eq_dev_save(&d);
        {
            cJSON* t = cJSON_CreateObject();
            cJSON_AddStringToObject(t, "kind", "seed_demo");
            cJSON_AddBoolToObject(t, "virtual", 1);
            eq_append_telemetry(d.id, t);
        }
        {
            cJSON* dj = cJSON_CreateObject();
            eq_dev_add(dj, &d);
            cJSON_AddItemToArray(arr, dj);
        }
    }
    Audit("api", "EQUIP_SEED", "equip", cid, "virtual demo devices seeded");
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddNumberToObject(o, "count", n);
        cJSON_AddBoolToObject(o, "virtual", 1);
        cJSON_AddItemToObject(o, "devices", arr);
        cJSON_AddStringToObject(o, "message", "已登记 18 类虚拟演示设备（sim 仿真，响应带 simulated 标记，仅用于演示/测试，不代表真实硬件）");
        return eq_print(o);
    }
}

char* XzEquipAction(const char* action, const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    char* out = NULL;
    if (err && err_cap > 0) err[0] = 0;
    if (!g_db) return eq_fail("DB_UNAVAILABLE", "数据库未就绪", err, err_cap);
    if (!action || !action[0]) return eq_fail("BAD_ACTION", "缺少装备操作", err, err_cap);
    if (req_json && req_json[0]) root = cJSON_Parse(req_json);
    if (!root) root = cJSON_CreateObject();
    eq_tables();
    if (!strcmp(action, "catalog")) out = eq_print(eq_catalog_json());
    else if (!strcmp(action, "register")) out = eq_action_register(root, err, err_cap);
    else if (!strcmp(action, "list")) out = eq_action_list(root);
    else if (!strcmp(action, "status")) out = eq_action_status(root);
    else if (!strcmp(action, "telemetry")) out = eq_action_telemetry(root);
    else if (!strcmp(action, "command")) out = eq_action_command(root);
    else if (!strcmp(action, "commands")) out = eq_action_commands(root);
    else if (!strcmp(action, "ack")) out = eq_action_ack(root);
    else if (!strcmp(action, "remove")) out = eq_action_remove(root);
    else if (!strcmp(action, "health")) out = eq_action_health(root);
    else if (!strcmp(action, "events")) out = eq_action_events(root);
    else if (!strcmp(action, "mission")) out = eq_action_mission(root, err, err_cap);
    else if (!strcmp(action, "missions")) out = eq_action_missions(root);
    else if (!strcmp(action, "nl")) out = eq_action_nl(root, err, err_cap);
    else if (!strcmp(action, "seed_demo")) out = eq_action_seed_demo(root, err, err_cap);
    else if (!strcmp(action, "linkage")) out = eq_action_linkage(root);
    else out = eq_fail("BAD_ACTION", "未知装备操作（catalog/register/list/status/telemetry/command/commands/ack/remove/health/events/mission/missions/nl/seed_demo/linkage）", err, err_cap);
    cJSON_Delete(root);
    return out;
}
