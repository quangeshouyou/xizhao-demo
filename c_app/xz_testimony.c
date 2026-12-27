/* xz_testimony.c - 犀照「言景核验」：证言 × 3D 现场物理一致性引擎（C99 / 双端同源）
 *
 * 能力：把证人陈述（中文）解析为三类可核验空间断言——
 *   1) visibility  谁看到了谁（看到/没看到 + 目标）
 *   2) location    目标位于某地点（在/站在/蹲在/位于… + 地点）
 *   3) distance    观察者与目标的距离（离/距/距离 + 数值 + 单位）
 * 再以 3D 现场（对象/锚点/房间的 AABB、观察者眼点）做真实几何核验：
 *   - 可见性：目标 AABB 15 个采样点（中心 + 8 角 + 6 面心）与观察者眼点连线，
 *             用 slab 法判断是否被其它对象 AABB 遮挡，得可见采样比例与遮挡物；
 *   - 距离：  眼点到目标中心的欧氏距离与声称距离比较（容差 max(0.5, 30%)）；
 *   - 位置：  目标中心是否落在地点 AABB 外扩 0.6m 内 / 中心距离是否 > 1.5m。
 *
 * 输入/输出契约（与 Python 插件、前端严格一致，tool = "testimony_scene_verify"）：
 *   请求：{ case_id?, world_id?, scene{name,dims,objects[],anchors[],rooms[]},
 *           observer{pos:[x,y,z]}, testimony, testimonies[{id,speaker,text}] }
 *   响应：{ ok, tool, scene{name,dims,object_count,anchor_count},
 *           results[{id,speaker,text,status,confidence,claims[],suggestions[],evidence{}}],
 *           cross_exam[{a,b,target,conflict,status,explanation}],
 *           summary{total,consistent,questionable,contradicted,unverifiable,score,text},
 *           clarifications[] }
 *
 * 坐标约定：米制；anchors 的 x/y/z 为归一化 [0,1]，乘 dims 得米制中心，构造边长 0.25m 的
 * 小 AABB；objects/rooms 直接使用给定 min/max。观察者未显式给 observer.pos 时，按证言中
 * 观察地点对应 AABB 的 x/z 中心 + y = 0.75*dims.y 作为眼点。
 *
 * 说明：本模块只读（不写 DB）；DB 路径仅在请求缺 scene 或 scene.objects 为空时读取
 * scene_worlds / scene_models，用于构造现场；几何/解析全部为确定性本地算法，不调用 AI。
 * XzTestimonyVerifyScene 完全不访问数据库，可用于独立测试。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include "db.h"
#include "cJSON.h"
#include "xz_testimony.h"

/* ================= 常量与数据结构 ================= */

#define TS_MAX_OBJ      256
#define TS_MAX_ANCH     128
#define TS_MAX_ROOM     96
#define TS_MAX_CLAIMS   24
#define TS_MAX_RES      32
#define TS_MAX_SUGG     8
#define TS_MAX_CROSS    96
#define TS_MAX_CLAR     24
#define TS_MAX_SENT     48
#define TS_SENT_LEN     1024

#define TS_REF_ANCH     1000     /* 引用编码：objs 0..999，anchors 1000..，rooms 2000.. */
#define TS_REF_ROOM     2000

typedef struct {
    char id[64];
    char name[160];
    char type[48];
    double mn[3];
    double mx[3];
    int has_box;
} TsObj;

typedef struct {
    char name[96];
    double dims[3];
    TsObj objs[TS_MAX_OBJ];      int n_obj;
    TsObj anchors[TS_MAX_ANCH];  int n_anch;
    TsObj rooms[TS_MAX_ROOM];    int n_room;
    int skipped_structs;
} TsScene;

typedef struct {
    char type[16];          /* visibility / location / distance */
    char subject[128];
    char target[160];
    char place[160];
    char polarity[16];      /* sees / not_sees / is_at / distance */
    char status[16];        /* consistent / questionable / contradicted / unverifiable */
    char explanation[640];
    int has_vis;   double visible_ratio;
    char blockers[4][128]; int n_block;
    int has_obs;   double obs[3];
    int has_tgt;   double tgt[3];
    int has_dist;  double distance_m;
    int has_claimed; double claimed_m;
    int target_ref;         /* -1 表示未匹配现场对象 */
    int place_ref;          /* -1 表示未匹配现场地点 */
} TsClaim;

typedef struct {
    char id[48];
    char speaker[128];
    char text[4096];
    char status[16];
    double confidence;
    TsClaim claims[TS_MAX_CLAIMS]; int n_claims;
    char sugg[TS_MAX_SUGG][256]; int n_sugg;
} TsResult;

typedef struct {
    char a[48], b[48];
    char target[160];
    char conflict[24];
    char status[16];
    char explanation[640];
} TsCross;

typedef struct {
    TsScene scene;
    char clar[TS_MAX_CLAR][320];
    int n_clar;
    char case_cid[128];     /* 从 scene_worlds 解析出的案件 id（world_id 请求时使用） */
    char pt_id[64];
    char pt_name[160];
    int pt_entities;
    int pt_used;
} TsCtx;

typedef struct {
    int hasEye;
    double eye[3];
    int obsPlaceRef;
    char obsPlaceTok[192];
    int lastVisIdx;
    int lastVisRef;
    char lastVisTarget[160];
} TsParseState;

typedef struct {
    int visIdx;             /* 本句最后一条可见性 claim 索引（-1 无） */
    int visTargetRef;
    char visTarget[160];
    int nVis;
} TsSentInfo;

/* ================= 基础工具 ================= */

static void TsErr(char* err, int cap, const char* msg) {
    if (!err || cap <= 0) return;
    _snprintf(err, (size_t)cap, "%s", msg ? msg : "");
    err[cap - 1] = 0;
}

static void CapCopy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}

static void ClipUtf8Copy(char* dst, size_t cap, const char* src, size_t maxBytes) {
    size_t slen, n;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    slen = strlen(src);
    n = slen < maxBytes ? slen : maxBytes;
    if (n >= cap) n = cap - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
}

static int Utf8CharLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static void TrimSpace(char* s) {
    size_t n, i = 0, j;
    if (!s) return;
    n = strlen(s);
    j = n;
    while (i < j && (unsigned char)s[i] <= 32) i++;
    while (j > i && (unsigned char)s[j - 1] <= 32) j--;
    if (i > 0) memmove(s, s + i, j - i);
    s[j - i] = 0;
}

static int EndsWith(const char* s, const char* suf) {
    size_t a, b;
    if (!s || !suf) return 0;
    a = strlen(s); b = strlen(suf);
    return a >= b && strcmp(s + a - b, suf) == 0;
}

static void StripLeadingAny(char* s, const char* const* list, int n) {
    int changed = 1, k;
    if (!s) return;
    while (changed) {
        changed = 0;
        for (k = 0; k < n; k++) {
            size_t l = strlen(list[k]);
            if (l > 0 && strncmp(s, list[k], l) == 0) {
                memmove(s, s + l, strlen(s + l) + 1);
                changed = 1;
                break;
            }
        }
    }
}

static void StripTrailingAny(char* s, const char* const* list, int n) {
    int changed = 1, k;
    if (!s) return;
    while (changed) {
        changed = 0;
        for (k = 0; k < n; k++) {
            size_t l = strlen(s), wl = strlen(list[k]);
            if (wl > 0 && l >= wl && strcmp(s + l - wl, list[k]) == 0) {
                s[l - wl] = 0;
                changed = 1;
                break;
            }
        }
    }
}

/* 在 s[startOff..] 中找最早出现的任一关键词；返回绝对字节偏移（-1 未找到），kwIdx 输出命中下标 */
static int FindAny(const char* s, const char* const* kws, int n, int startOff, int* kwIdx) {
    int best = -1, bi = -1, i;
    if (!s) return -1;
    if (startOff < 0) startOff = 0;
    for (i = 0; i < n; i++) {
        const char* p = strstr(s + startOff, kws[i]);
        int off;
        if (!p) continue;
        off = (int)(p - s);
        if (best < 0 || off < best ||
            (off == best && (int)strlen(kws[i]) > (int)strlen(kws[bi]))) {
            best = off; bi = i;
        }
    }
    if (kwIdx) *kwIdx = bi;
    return best;
}

static void CopySlice(char* dst, size_t cap, const char* a, const char* b) {
    size_t len;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!a || !b || b <= a) return;
    len = (size_t)(b - a);
    if (len >= cap) len = cap - 1;
    memcpy(dst, a, len);
    dst[len] = 0;
}

static int CiContains(const char* hay, const char* needle) {
    size_t n;
    const char* p;
    if (!hay || !needle || !needle[0]) return 0;
    n = strlen(needle);
    for (p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i]) {
            unsigned char a = (unsigned char)p[i], b = (unsigned char)needle[i];
            if (a < 128) a = (unsigned char)tolower(a);
            if (b < 128) b = (unsigned char)tolower(b);
            if (a != b) break;
            i++;
        }
        if (i == n) return 1;
    }
    return 0;
}

static double R3(double v) {
    if (!(v == v) || v > 1e9 || v < -1e9) return 0.0;
    return floor(v * 1000.0 + 0.5) / 1000.0;
}
static double R4(double v) {
    if (!(v == v) || v > 1e9 || v < -1e9) return 0.0;
    return floor(v * 10000.0 + 0.5) / 10000.0;
}
static double R2(double v) {
    if (!(v == v) || v > 1e9 || v < -1e9) return 0.0;
    return floor(v * 100.0 + 0.5) / 100.0;
}

/* ---- cJSON 取值助手 ---- */
static cJSON* JItem(cJSON* o, const char* k) {
    if (!o || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}
static const char* JStr(cJSON* o, const char* k) {
    cJSON* j = JItem(o, k);
    return (j && cJSON_IsString(j) && j->valuestring) ? j->valuestring : "";
}
static double JNumDef(cJSON* o, const char* k, double def) {
    cJSON* j = JItem(o, k);
    return (j && cJSON_IsNumber(j)) ? j->valuedouble : def;
}
static int JArr3(cJSON* arr, double out[3]) {
    int i;
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < 3) return 0;
    for (i = 0; i < 3; i++) {
        cJSON* v = cJSON_GetArrayItem(arr, i);
        if (!v || !cJSON_IsNumber(v)) return 0;
        out[i] = v->valuedouble;
    }
    return 1;
}

static char* PrintTake(cJSON* root) {
    char* s;
    if (!root) return NULL;
    s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static char* JsonFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "tool", "testimony_scene_verify");
    cJSON_AddStringToObject(o, "error", msg && msg[0] ? msg : "核验失败");
    return PrintTake(o);
}

/* ---- 澄清清单（去重） ---- */
static void AddClar(TsCtx* ctx, const char* msg) {
    int i;
    if (!ctx || !msg || !msg[0]) return;
    for (i = 0; i < ctx->n_clar; i++) {
        if (strcmp(ctx->clar[i], msg) == 0) return;
    }
    if (ctx->n_clar >= TS_MAX_CLAR) return;
    CapCopy(ctx->clar[ctx->n_clar], sizeof ctx->clar[0], msg);
    ctx->n_clar++;
}
static void AddClarF(TsCtx* ctx, const char* fmt, ...) {
    char buf[320];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf), fmt, ap);
    buf[sizeof(buf) - 1] = 0;
    va_end(ap);
    AddClar(ctx, buf);
}

/* ================= 场景模型 ================= */

static TsObj* SceneSlot(TsScene* sc, int kind) {
    if (kind == TS_REF_ANCH) return sc->n_anch < TS_MAX_ANCH ? &sc->anchors[sc->n_anch] : NULL;
    if (kind == TS_REF_ROOM) return sc->n_room < TS_MAX_ROOM ? &sc->rooms[sc->n_room] : NULL;
    return sc->n_obj < TS_MAX_OBJ ? &sc->objs[sc->n_obj] : NULL;
}

static int SceneAddBox(TsScene* sc, int kind, const char* id, const char* name, const char* type,
                       const double mnIn[3], const double mxIn[3]) {
    TsObj* o = SceneSlot(sc, kind);
    int i;
    if (!o) return 0;
    memset(o, 0, sizeof(*o));
    CapCopy(o->id, sizeof(o->id), (id && id[0]) ? id : ((name && name[0]) ? name : (type ? type : "obj")));
    CapCopy(o->name, sizeof(o->name), (name && name[0]) ? name : ((id && id[0]) ? id : (type ? type : "对象")));
    CapCopy(o->type, sizeof(o->type), type ? type : "");
    for (i = 0; i < 3; i++) {
        double a = mnIn[i], b = mxIn[i];
        if (!(a == a)) a = 0.0;
        if (!(b == b)) b = 0.0;
        if (a > b) { double t = a; a = b; b = t; }
        o->mn[i] = a;
        o->mx[i] = b;
    }
    o->has_box = 1;
    if (kind == TS_REF_ANCH) sc->n_anch++;
    else if (kind == TS_REF_ROOM) sc->n_room++;
    else sc->n_obj++;
    return 1;
}

static TsObj* RefObj(TsCtx* ctx, int ref) {
    if (!ctx || ref < 0) return NULL;
    if (ref < TS_REF_ANCH) return ref < ctx->scene.n_obj ? &ctx->scene.objs[ref] : NULL;
    if (ref < TS_REF_ROOM) {
        int i = ref - TS_REF_ANCH;
        return i < ctx->scene.n_anch ? &ctx->scene.anchors[i] : NULL;
    }
    {
        int i = ref - TS_REF_ROOM;
        return (i >= 0 && i < ctx->scene.n_room) ? &ctx->scene.rooms[i] : NULL;
    }
}

static void SceneDimsFromJson(TsScene* sc, cJSON* dimsJ) {
    double x = 1.0, y = 1.0, z = 1.0;
    if (dimsJ && cJSON_IsObject(dimsJ)) {
        x = JNumDef(dimsJ, "x", 1.0);
        y = JNumDef(dimsJ, "y", 1.0);
        z = JNumDef(dimsJ, "z", 1.0);
    }
    sc->dims[0] = (x > 0 && x == x) ? x : 1.0;
    sc->dims[1] = (y > 0 && y == y) ? y : 1.0;
    sc->dims[2] = (z > 0 && z == z) ? z : 1.0;
}

/* 从 JSON 对象解析 min/max（米制）。支持 min/max 数组、bbox 对象/6 元数组、pos+size（米） */
static int ParseBoxJson(cJSON* o, double mn[3], double mx[3]) {
    cJSON* bb;
    double pos[3], sz[3];
    int i;
    if (!o || !cJSON_IsObject(o)) return 0;
    if (JArr3(JItem(o, "min"), mn) && JArr3(JItem(o, "max"), mx)) return 1;
    bb = JItem(o, "bbox");
    if (bb) {
        if (cJSON_IsObject(bb) && JArr3(JItem(bb, "min"), mn) && JArr3(JItem(bb, "max"), mx)) return 1;
        if (cJSON_IsArray(bb) && cJSON_GetArraySize(bb) >= 6) {
            for (i = 0; i < 3; i++) {
                cJSON* a = cJSON_GetArrayItem(bb, i);
                cJSON* b = cJSON_GetArrayItem(bb, i + 3);
                if (!a || !cJSON_IsNumber(a) || !b || !cJSON_IsNumber(b)) return 0;
                mn[i] = a->valuedouble;
                mx[i] = b->valuedouble;
            }
            return 1;
        }
    }
    if (JArr3(JItem(o, "pos"), pos) && JArr3(JItem(o, "size"), sz)) {
        for (i = 0; i < 3; i++) {
            if (sz[i] < 0) return 0;
            mn[i] = pos[i] - sz[i] * 0.5;
            mx[i] = pos[i] + sz[i] * 0.5;
        }
        return 1;
    }
    return 0;
}

/* 显式 scene（请求内）：objects 用 min/max；anchors 归一化×dims；rooms 同 objects */
static void SceneFromClientJson(TsCtx* ctx, cJSON* scJ) {
    TsScene* sc = &ctx->scene;
    cJSON* arr;
    int n, i;
    memset(sc, 0, sizeof(*sc));
    CapCopy(sc->name, sizeof(sc->name), JStr(scJ, "name"));
    if (!sc->name[0]) CapCopy(sc->name, sizeof(sc->name), "案件现场");
    SceneDimsFromJson(sc, JItem(scJ, "dims"));

    arr = JItem(scJ, "objects");
    if (arr && cJSON_IsArray(arr)) {
        n = cJSON_GetArraySize(arr);
        for (i = 0; i < n; i++) {
            cJSON* o = cJSON_GetArrayItem(arr, i);
            double mn[3], mx[3];
            const char* id; const char* name; const char* type;
            if (!o || !cJSON_IsObject(o)) continue;
            id = JStr(o, "id");
            name = JStr(o, "name");
            if (!name[0]) name = JStr(o, "label");
            type = JStr(o, "type");
            if (!ParseBoxJson(o, mn, mx)) {
                AddClarF(ctx, "场景对象「%s」缺少有效 min/max，已跳过", name[0] ? name : (id[0] ? id : "未命名"));
                continue;
            }
            if (!name[0]) name = id[0] ? id : (type[0] ? type : "对象");
            if (!id[0]) id = name;
            if (!SceneAddBox(sc, 0, id, name, type[0] ? type : "object", mn, mx))
                AddClarF(ctx, "场景对象数量超过上限（%d），其余已忽略", TS_MAX_OBJ);
        }
    }

    arr = JItem(scJ, "anchors");
    if (arr && cJSON_IsArray(arr)) {
        n = cJSON_GetArraySize(arr);
        for (i = 0; i < n; i++) {
            cJSON* a = cJSON_GetArrayItem(arr, i);
            double mn[3], mx[3];
            int ok = 0, k;
            const char* id; const char* label; const char* kind;
            cJSON* jx; cJSON* jy; cJSON* jz;
            if (!a || !cJSON_IsObject(a)) continue;
            id = JStr(a, "id");
            label = JStr(a, "label");
            kind = JStr(a, "kind");
            jx = JItem(a, "x"); jy = JItem(a, "y"); jz = JItem(a, "z");
            if (jx && jy && jz && cJSON_IsNumber(jx) && cJSON_IsNumber(jy) && cJSON_IsNumber(jz)) {
                double cc[3];
                cc[0] = jx->valuedouble * sc->dims[0];
                cc[1] = jy->valuedouble * sc->dims[1];
                cc[2] = jz->valuedouble * sc->dims[2];
                for (k = 0; k < 3; k++) { mn[k] = cc[k] - 0.125; mx[k] = cc[k] + 0.125; }
                ok = 1;
            } else if (ParseBoxJson(a, mn, mx)) {
                ok = 1;
            }
            if (!ok) {
                AddClarF(ctx, "场景锚点「%s」缺少坐标信息，已跳过", label[0] ? label : (id[0] ? id : "未命名"));
                continue;
            }
            {
                const char* nm = label[0] ? label : (id[0] ? id : (kind[0] ? kind : "锚点"));
                if (!SceneAddBox(sc, TS_REF_ANCH, id[0] ? id : nm, nm, kind[0] ? kind : "anchor", mn, mx))
                    AddClarF(ctx, "场景锚点数量超过上限（%d），其余已忽略", TS_MAX_ANCH);
            }
        }
    }

    arr = JItem(scJ, "rooms");
    if (arr && cJSON_IsArray(arr)) {
        n = cJSON_GetArraySize(arr);
        for (i = 0; i < n; i++) {
            cJSON* r = cJSON_GetArrayItem(arr, i);
            double mn[3], mx[3];
            const char* name;
            if (!r || !cJSON_IsObject(r)) continue;
            name = JStr(r, "name");
            if (!name[0]) name = JStr(r, "id");
            if (!ParseBoxJson(r, mn, mx)) {
                AddClarF(ctx, "房间「%s」缺少有效 min/max，已跳过", name[0] ? name : "未命名");
                continue;
            }
            if (!name[0]) name = "房间";
            if (!SceneAddBox(sc, TS_REF_ROOM, JStr(r, "id"), name, "room", mn, mx))
                AddClarF(ctx, "房间数量超过上限（%d），其余已忽略", TS_MAX_ROOM);
        }
    }
}

/* ================= 数据库读取（只读） ================= */

static char* DupCol(sqlite3_stmt* st, int col) {
    const unsigned char* u;
    if (!S.column_text) return NULL;
    u = S.column_text(st, col);
    return _strdup(u ? (const char*)u : "");
}

/* 调用方持有 DbLock：把案件 id/case_no 解析为 cases.id */
static char* ResolveCaseIdLocked(const char* in) {
    sqlite3_stmt* st = NULL;
    char* out = NULL;
    if (!in || !in[0] || !g_db) return NULL;
    if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) out = DupCol(st, 0);
        S.finalize(st); st = NULL;
    }
    if (out && out[0]) return out;
    if (out) { free(out); out = NULL; }
    if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) out = DupCol(st, 0);
        S.finalize(st); st = NULL;
    }
    return out;
}

/* 若 scene_json 的 bbox 为归一化坐标（各分量均在 [0,1]），按 dims 放大为米制 */
static int BoxLooksNormalized(const double mn[3], const double mx[3]) {
    int i;
    for (i = 0; i < 3; i++) {
        if (mn[i] < -0.001 || mx[i] > 1.001) return 0;
    }
    return 1;
}

/* 从 DB 读取世界（指定 world_id 或案件最新 scene_worlds）和 scene_models 尺寸，构造场景。调用方不持锁 */
static int SceneLoadFromDb(TsCtx* ctx, const char* case_in, const char* world_id, char* err, int ecap) {
    TsScene* sc = &ctx->scene;
    char* scene_json = NULL;
    char* title = NULL;
    char* world_cid = NULL;
    char* cid = NULL;
    double dbdims[3] = { 1.0, 1.0, 1.0 };
    int found = 0, i, k;
    cJSON* sj = NULL;

    memset(sc, 0, sizeof(*sc));
    CapCopy(sc->name, sizeof(sc->name), "案件现场");

    DbLock();
    if (!g_db) {
        DbUnlock();
        TsErr(err, ecap, "数据库未就绪");
        return 0;
    }
    if (world_id && world_id[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(title,''),COALESCE(case_id,''),COALESCE(scene_json,'') "
                "FROM scene_worlds WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, world_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                title = DupCol(st, 0);
                world_cid = DupCol(st, 1);
                scene_json = DupCol(st, 2);
            }
            S.finalize(st); st = NULL;
        }
    } else if (case_in && case_in[0]) {
        sqlite3_stmt* st = NULL;
        cid = ResolveCaseIdLocked(case_in);
        if (!cid || !cid[0]) {
            free(cid);
            cid = _strdup(case_in);
        }
        if (cid && S.prepare_v2(g_db,
                "SELECT COALESCE(title,''),COALESCE(case_id,''),COALESCE(scene_json,'') "
                "FROM scene_worlds WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                title = DupCol(st, 0);
                world_cid = DupCol(st, 1);
                scene_json = DupCol(st, 2);
            }
            S.finalize(st); st = NULL;
        }
    } else {
        DbUnlock();
        TsErr(err, ecap, "缺少 case_id 或 world_id");
        return 0;
    }

    if (!found) {
        DbUnlock();
        free(title); free(world_cid); free(scene_json); free(cid);
        TsErr(err, ecap, "未找到案件现场场景记录（scene_worlds），请先在 3D 现场中保存场景");
        return 0;
    }

    {
        const char* qcid = (world_cid && world_cid[0]) ? world_cid : ((cid && cid[0]) ? cid : case_in);
        if (qcid && qcid[0]) {
            sqlite3_stmt* st = NULL;
            CapCopy(ctx->case_cid, sizeof(ctx->case_cid), qcid);
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(real_length,0),COALESCE(real_height,0),COALESCE(real_width,0) "
                    "FROM scene_models WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1",
                    -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, qcid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    const unsigned char* a = S.column_text(st, 0);
                    const unsigned char* b = S.column_text(st, 1);
                    const unsigned char* c = S.column_text(st, 2);
                    double L = a ? atof((const char*)a) : 0.0;
                    double H = b ? atof((const char*)b) : 0.0;
                    double W = c ? atof((const char*)c) : 0.0;
                    if (L > 0) dbdims[0] = L;
                    if (H > 0) dbdims[1] = H;
                    if (W > 0) dbdims[2] = W;
                }
                S.finalize(st); st = NULL;
            }
        }
    }
    DbUnlock();

    if (title && title[0]) CapCopy(sc->name, sizeof(sc->name), title);
    for (i = 0; i < 3; i++) sc->dims[i] = dbdims[i];

    sj = (scene_json && scene_json[0]) ? cJSON_Parse(scene_json) : NULL;
    if (!sj || !cJSON_IsObject(sj)) {
        if (sj) cJSON_Delete(sj);
        free(title); free(world_cid); free(scene_json); free(cid);
        TsErr(err, ecap, "现场场景数据损坏，无法解析 scene_json");
        return 0;
    }

    {
        cJSON* dj = JItem(sj, "dims");
        const char* nm = JStr(sj, "name");
        if (dj && cJSON_IsObject(dj)) SceneDimsFromJson(sc, dj);
        if (!title || !title[0]) {
            if (nm[0]) CapCopy(sc->name, sizeof(sc->name), nm);
        }
    }

    /* anchors：归一化坐标 × dims → 边长 0.25m 小 AABB */
    {
        cJSON* arr = JItem(sj, "anchors");
        int n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
        for (i = 0; i < n; i++) {
            cJSON* a = cJSON_GetArrayItem(arr, i);
            cJSON* jx; cJSON* jy; cJSON* jz;
            double mn[3], mx[3];
            const char* id; const char* label; const char* kind; const char* nm;
            if (!a || !cJSON_IsObject(a)) continue;
            id = JStr(a, "id");
            label = JStr(a, "label");
            kind = JStr(a, "kind");
            jx = JItem(a, "x"); jy = JItem(a, "y"); jz = JItem(a, "z");
            if (!jx || !jy || !jz || !cJSON_IsNumber(jx) || !cJSON_IsNumber(jy) || !cJSON_IsNumber(jz)) continue;
            {
                double cc[3];
                cc[0] = jx->valuedouble * sc->dims[0];
                cc[1] = jy->valuedouble * sc->dims[1];
                cc[2] = jz->valuedouble * sc->dims[2];
                for (k = 0; k < 3; k++) { mn[k] = cc[k] - 0.125; mx[k] = cc[k] + 0.125; }
            }
            nm = label[0] ? label : (id[0] ? id : (kind[0] ? kind : "锚点"));
            if (!SceneAddBox(sc, TS_REF_ANCH, id[0] ? id : nm, nm, kind[0] ? kind : "anchor", mn, mx))
                AddClarF(ctx, "现场锚点数量超过上限（%d），其余已忽略", TS_MAX_ANCH);
        }
    }

    /* structures：pos+size（归一化）或 bbox（归一化/米制）→ objects；信息不足则跳过并说明 */
    {
        cJSON* arr = JItem(sj, "structures");
        int n = (arr && cJSON_IsArray(arr)) ? cJSON_GetArraySize(arr) : 0;
        for (i = 0; i < n; i++) {
            cJSON* o = cJSON_GetArrayItem(arr, i);
            double mn[3], mx[3];
            int ok = 0;
            const char* id; const char* name; const char* type;
            if (!o || !cJSON_IsObject(o)) continue;
            id = JStr(o, "id");
            name = JStr(o, "name");
            if (!name[0]) name = JStr(o, "label");
            type = JStr(o, "kind");
            if (!type[0]) type = JStr(o, "type");
            {
                cJSON* bb = JItem(o, "bbox");
                if (bb && cJSON_IsObject(bb)) {
                    double a[3], b[3];
                    if (JArr3(JItem(bb, "min"), a) && JArr3(JItem(bb, "max"), b)) {
                        if (BoxLooksNormalized(a, b)) {
                            for (k = 0; k < 3; k++) { mn[k] = a[k] * sc->dims[k]; mx[k] = b[k] * sc->dims[k]; }
                        } else {
                            for (k = 0; k < 3; k++) { mn[k] = a[k]; mx[k] = b[k]; }
                        }
                        ok = 1;
                    }
                } else if (bb && cJSON_IsArray(bb) && cJSON_GetArraySize(bb) >= 6) {
                    double a[3], b[3];
                    int good = 1;
                    for (k = 0; k < 3; k++) {
                        cJSON* pa = cJSON_GetArrayItem(bb, k);
                        cJSON* pb = cJSON_GetArrayItem(bb, k + 3);
                        if (!pa || !cJSON_IsNumber(pa) || !pb || !cJSON_IsNumber(pb)) { good = 0; break; }
                        a[k] = pa->valuedouble; b[k] = pb->valuedouble;
                    }
                    if (good) {
                        if (BoxLooksNormalized(a, b)) {
                            for (k = 0; k < 3; k++) { mn[k] = a[k] * sc->dims[k]; mx[k] = b[k] * sc->dims[k]; }
                        } else {
                            for (k = 0; k < 3; k++) { mn[k] = a[k]; mx[k] = b[k]; }
                        }
                        ok = 1;
                    }
                }
                if (!ok) {
                    double pos[3], size[3];
                    if (JArr3(JItem(o, "pos"), pos) && JArr3(JItem(o, "size"), size)) {
                        int bad = 0;
                        for (k = 0; k < 3; k++) if (size[k] <= 0) { bad = 1; break; }
                        if (!bad) {
                            for (k = 0; k < 3; k++) {
                                double c = pos[k] * sc->dims[k];
                                double h = size[k] * sc->dims[k] * 0.5;
                                mn[k] = c - h;
                                mx[k] = c + h;
                            }
                            ok = 1;
                        }
                    }
                }
            }
            if (!ok) { sc->skipped_structs++; continue; }
            if (!name[0]) name = id[0] ? id : (type[0] ? type : "结构");
            if (!id[0]) id = name;
            if (!SceneAddBox(sc, 0, id, name, type[0] ? type : "structure", mn, mx)) {
                sc->skipped_structs++;
            }
        }
        if (sc->skipped_structs > 0) {
            AddClarF(ctx, "现场结构中有 %d 个缺少 name/pos/size 或 bbox 信息，已跳过", sc->skipped_structs);
        }
    }

    cJSON_Delete(sj);
    free(title); free(world_cid); free(scene_json); free(cid);
    return 1;
}

/* ================= 模拟画像现场还原图补充 ================= */

/* 现场画布中的位置描述 → 3D 场景归一化平面坐标 [x,z]（x 左右 / z 由前景到远景） */
typedef struct { const char* pos; double x, z; } TsPtPos;
static const TsPtPos kPtPos[] = {
    { "画面左侧前景", 0.22, 0.25 }, { "画面左侧中景", 0.22, 0.50 },
    { "画面中央前景", 0.50, 0.25 }, { "画面中央中景", 0.50, 0.55 }, { "画面中央", 0.50, 0.40 },
    { "画面右侧前景", 0.78, 0.25 }, { "画面右侧中景", 0.78, 0.50 },
    { "画面远景", 0.50, 0.85 }, { "背景左侧", 0.18, 0.85 }, { "背景右侧", 0.82, 0.85 }
};
static void PtPosNorm(const char* pos, double* nx, double* nz) {
    int i;
    *nx = 0.5; *nz = 0.5;
    if (!pos || !pos[0]) return;
    for (i = 0; i < (int)(sizeof(kPtPos) / sizeof(kPtPos[0])); i++) {
        if (strcmp(pos, kPtPos[i].pos) == 0) { *nx = kPtPos[i].x; *nz = kPtPos[i].z; return; }
    }
    for (i = 0; i < (int)(sizeof(kPtPos) / sizeof(kPtPos[0])); i++) {
        if (strstr(pos, kPtPos[i].pos)) { *nx = kPtPos[i].x; *nz = kPtPos[i].z; return; }
    }
    if (strstr(pos, "左")) *nx = 0.22;
    else if (strstr(pos, "右")) *nx = 0.78;
    if (strstr(pos, "前景")) *nz = 0.25;
    else if (strstr(pos, "远景") || strstr(pos, "背景")) *nz = 0.85;
    else if (strstr(pos, "中景")) *nz = 0.55;
    else *nz = 0.45;
}

static void PtFeatVal(cJSON* f, const char* k, char* out, size_t cap) {
    cJSON* v = JItem(f, k);
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!s[0] || !strcmp(s, "无") || !strcmp(s, "不确定") || !strcmp(s, "不明") || !strcmp(s, "其他")) return;
        CapCopy(out, cap, s);
    } else if (cJSON_IsNumber(v)) {
        _snprintf(out, cap, "%.4g", v->valuedouble);
        out[cap - 1] = 0;
    } else if (cJSON_IsArray(v)) {
        int i, n = cJSON_GetArraySize(v);
        size_t len = 0;
        for (i = 0; i < n && len + 4 < cap; i++) {
            cJSON* it = cJSON_GetArrayItem(v, i);
            if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                if (len) { out[len++] = ' '; out[len] = 0; }
                CapCopy(out + len, cap - len, it->valuestring);
                len = strlen(out);
            }
        }
    }
}

static void PtAppendPart(char* buf, size_t cap, const char* s) {
    size_t l;
    if (!buf || !s || !s[0]) return;
    l = strlen(buf);
    if (l >= cap - 1) return;
    if (l > 0 && l + 1 < cap) { buf[l++] = ' '; buf[l] = 0; }
    if (l < cap - 1) CapCopy(buf + l, cap - l, s);
}

/* 由画像实体生成可被证言关键词命中的对象名称（名称/角色 + 特征，含颜色/车型/眼镜/衣着等） */
static void PtEntName(cJSON* ent, const char* kind, char* out, size_t cap) {
    cJSON* f = JItem(ent, "features");
    char tmp[160];
    char buf[480];
    const char* nm = JStr(ent, "name");
    const char* role = JStr(ent, "role");
    const char* action = JStr(ent, "action");
    buf[0] = 0;
    if (nm[0]) PtAppendPart(buf, sizeof(buf), nm);
    if (role[0] && strcmp(role, "其他") != 0) PtAppendPart(buf, sizeof(buf), role);
    if (strcmp(kind, "vehicle") == 0) {
        PtFeatVal(f, "color", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "color2", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "vehicle_type", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "brand_mark", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "text_mark", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "plate", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "damage", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
    } else if (strcmp(kind, "evidence") == 0) {
        PtFeatVal(f, "category", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "color", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "material", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "size", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
    } else {
        PtFeatVal(f, "gender", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "age_range", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "glasses", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "hat", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "mask", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "beard", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "clothing_top", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "clothing_outer", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "clothing_bottom", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "bag", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        PtFeatVal(f, "shoes", tmp, sizeof(tmp)); PtAppendPart(buf, sizeof(buf), tmp);
        if (JStr(ent, "clothing")[0]) PtAppendPart(buf, sizeof(buf), JStr(ent, "clothing"));
    }
    if (action[0] && strcmp(action, "站立") != 0) PtAppendPart(buf, sizeof(buf), action);
    if (!buf[0]) CapCopy(buf, sizeof(buf), nm[0] ? nm : (role[0] ? role : kind));
    out[0] = 0;
    ClipUtf8Copy(out, cap, buf, cap > 1 ? cap - 1 : 0);
}

/* 读取本案最近一条 target_type='scene' 的模拟画像（现场还原图），把 entities 转为现场 objects。
 * create_scene=1：现场对象为空时按画像构造现场（补默认尺寸/名称）；create_scene=0：仅补充尚未出现的实体（按名称去重）。
 * 返回新增对象数。调用方不持锁。 */
static int SceneApplyPortrait(TsCtx* ctx, const char* case_in, int create_scene) {
    TsScene* sc = &ctx->scene;
    char* cid = NULL;
    char* pid = NULL;
    char* pname = NULL;
    char* feat = NULL;
    cJSON* fj = NULL;
    int added = 0;
    if (!ctx || !g_db) return 0;
    if (!case_in || !case_in[0]) case_in = ctx->case_cid;
    if (!case_in || !case_in[0]) return 0;
    DbLock();
    cid = ResolveCaseIdLocked(case_in);
    if (!cid || !cid[0]) { free(cid); cid = _strdup(case_in); }
    if (cid && cid[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(name,''),COALESCE(features,'') FROM portrait_sketches "
                "WHERE case_id=? AND target_type='scene' ORDER BY COALESCE(updated_at,'') DESC, rowid DESC LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                pid = DupCol(st, 0);
                pname = DupCol(st, 1);
                feat = DupCol(st, 2);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    free(cid);
    if (!pid || !pid[0] || !feat || !feat[0]) { free(pid); free(pname); free(feat); return 0; }
    fj = cJSON_Parse(feat);
    free(feat);
    if (!fj || !cJSON_IsObject(fj)) { if (fj) cJSON_Delete(fj); free(pid); free(pname); return 0; }
    {
        cJSON* ents = JItem(fj, "entities");
        int n = (ents && cJSON_IsArray(ents)) ? cJSON_GetArraySize(ents) : 0;
        int i;
        if (n <= 0) {
            cJSON_Delete(fj);
            free(pid);
            free(pname);
            return 0;
        }
        if (create_scene) {
            const char* title = JStr(fj, "title");
            if (!sc->name[0] || strcmp(sc->name, "案件现场") == 0) {
                if (pname && pname[0]) CapCopy(sc->name, sizeof(sc->name), pname);
                else if (title[0]) CapCopy(sc->name, sizeof(sc->name), title);
            }
            if (sc->dims[0] <= 1.0 && sc->dims[1] <= 1.0 && sc->dims[2] <= 1.0) {
                sc->dims[0] = 12.0; sc->dims[1] = 7.0; sc->dims[2] = 12.0;
            } else {
                int k;
                for (k = 0; k < 3; k++) if (!(sc->dims[k] > 0.5)) sc->dims[k] = (k == 1) ? 7.0 : 12.0;
            }
        }
        for (i = 0; i < n && i < 24; i++) {
            cJSON* e = cJSON_GetArrayItem(ents, i);
            const char* kind;
            const char* baseNm;
            char nm[160], id[96], posText[80];
            double nx, nz, w, h, d, cx, cy, cz, mn[3], mx[3];
            int k, dup = 0;
            if (!e || !cJSON_IsObject(e)) continue;
            kind = JStr(e, "kind");
            if (strcmp(kind, "vehicle") != 0 && strcmp(kind, "evidence") != 0) kind = "suspect";
            baseNm = JStr(e, "name");
            CapCopy(posText, sizeof(posText), JStr(e, "position"));
            PtEntName(e, kind, nm, sizeof(nm));
            if (!nm[0]) CapCopy(nm, sizeof(nm), !strcmp(kind, "vehicle") ? "车辆" : (!strcmp(kind, "evidence") ? "物证" : "嫌疑人"));
            /* 去重：已有对象名称与该实体名称相同或互相包含（按多字节长度避免单字误判） */
            for (k = 0; k < sc->n_obj; k++) {
                const char* on = sc->objs[k].name;
                if (!on[0]) continue;
                if (strcmp(on, nm) == 0) { dup = 1; break; }
                if (strlen(on) >= 6 && strlen(nm) >= 3 && strstr(on, nm)) { dup = 1; break; }
                if (strlen(nm) >= 6 && strlen(on) >= 6 && strstr(nm, on)) { dup = 1; break; }
                if (baseNm[0] && strlen(baseNm) >= 6 && strstr(on, baseNm)) { dup = 1; break; }
            }
            if (dup) continue;
            if (!strcmp(kind, "vehicle")) { w = 1.9; h = 1.5; d = 4.4; }
            else if (!strcmp(kind, "evidence")) { w = 0.6; h = 0.6; d = 0.6; }
            else { w = 0.5; h = 1.7; d = 0.4; }
            PtPosNorm(posText, &nx, &nz);
            cx = nx * sc->dims[0];
            cz = nz * sc->dims[2];
            cy = h * 0.5;
            if (cy > sc->dims[1] * 0.9) cy = sc->dims[1] * 0.45;
            if (sc->dims[0] > w) {
                if (cx < w * 0.5) cx = w * 0.5;
                if (cx > sc->dims[0] - w * 0.5) cx = sc->dims[0] - w * 0.5;
            } else cx = sc->dims[0] * 0.5;
            if (sc->dims[2] > d) {
                if (cz < d * 0.5) cz = d * 0.5;
                if (cz > sc->dims[2] - d * 0.5) cz = sc->dims[2] - d * 0.5;
            } else cz = sc->dims[2] * 0.5;
            mn[0] = cx - w * 0.5; mx[0] = cx + w * 0.5;
            mn[1] = 0.0; mx[1] = h;
            mn[2] = cz - d * 0.5; mx[2] = cz + d * 0.5;
            _snprintf(id, sizeof(id), "portrait:%s:%d", pid, i);
            id[sizeof(id) - 1] = 0;
            if (SceneAddBox(sc, 0, id, nm, kind, mn, mx)) added++;
            else break;
        }
    }
    cJSON_Delete(fj);
    if (added > 0) {
        ctx->pt_used = 1;
        if (pid) CapCopy(ctx->pt_id, sizeof(ctx->pt_id), pid);
        if (pname) CapCopy(ctx->pt_name, sizeof(ctx->pt_name), pname);
        ctx->pt_entities += added;
        if (create_scene) {
            AddClarF(ctx, "现场对象来自模拟画像现场还原图《%s》（portrait:%s），已构造 %d 个实体对象",
                     (pname && pname[0]) ? pname : "现场还原图", pid, added);
        } else {
            AddClarF(ctx, "已从模拟画像现场还原图《%s》（portrait:%s）补充 %d 个未出现的现场实体",
                     (pname && pname[0]) ? pname : "现场还原图", pid, added);
        }
    }
    free(pid);
    free(pname);
    return added;
}

/* ================= 名称/地点匹配 ================= */

typedef struct {
    const char* alias;
    const char* key;     /* 候选 name/id 中包含的中文关键字 */
    const char* type;    /* 候选 type 英文等价名 */
} TsAlias;

static const TsAlias kAlias[] = {
    { "门口", "门", "door" }, { "入口", "门", "door" }, { "大门", "门", "door" },
    { "门边", "门", "door" }, { "门前", "门", "door" }, { "门", "门", "door" },
    { "窗户", "窗", "window" }, { "窗边", "窗", "window" }, { "窗口", "窗", "window" }, { "窗", "窗", "window" },
    { "冰箱", "冰箱", "fridge" }, { "冰柜", "冰箱", "fridge" }, { "电冰箱", "冰箱", "fridge" },
    { "厨房", "厨", "kitchen" }, { "灶台", "灶", "stove" }, { "灶", "灶", "stove" },
    { "客厅", "客厅", "living" }, { "卧室", "卧室", "bedroom" },
    { "卫生间", "卫生", "bathroom" }, { "洗手间", "卫生", "bathroom" }, { "厕所", "卫生", "bathroom" },
    { "阳台", "阳台", "balcony" }, { "走廊", "走", "corridor" }, { "楼梯", "楼梯", "stairs" },
    { "墙", "墙", "wall" }, { "桌", "桌", "table" }, { "床", "床", "bed" },
    { "沙发", "沙发", "sofa" }, { "柜", "柜", "cabinet" }
};

static int TypeMatchesAlias(const char* type, const TsAlias* al) {
    if (!type || !type[0] || !al || !al->type || !al->type[0]) return 0;
    return _stricmp(type, al->type) == 0;
}

static void PlaceBase(const char* token, char* out, size_t cap) {
    static const char* const sfx[] = {
        "旁边", "附近", "里面", "上面", "下面", "中间", "一侧", "两侧", "左侧", "右侧",
        "旁", "边", "里", "中", "上", "下", "内", "外", "处", "前", "后"
    };
    static const char* const lead[] = { "的", "在" };
    char buf[192];
    int changed = 1, i;
    CapCopy(buf, sizeof(buf), token);
    TrimSpace(buf);
    StripLeadingAny(buf, lead, (int)(sizeof(lead) / sizeof(lead[0])));
    TrimSpace(buf);
    while (changed) {
        changed = 0;
        for (i = 0; i < (int)(sizeof(sfx) / sizeof(sfx[0])); i++) {
            size_t l = strlen(buf), wl = strlen(sfx[i]);
            if (wl > 0 && l > wl && strcmp(buf + l - wl, sfx[i]) == 0) {
                buf[l - wl] = 0;
                changed = 1;
                break;
            }
        }
    }
    TrimSpace(buf);
    CapCopy(out, cap, buf);
}

/* 给候选池中的一个对象打分（名称/id/类型/地点别名） */
static int ScoreCand(const char* token, const char* base, const char* name, const char* id, const char* type) {
    int best = 0, s, i;
    size_t ti;
    if (name && name[0]) {
        if (strcmp(name, token) == 0 || strcmp(name, base) == 0) s = 1000 + (int)strlen(name);
        else if (strstr(token, name)) s = 700 + (int)strlen(name);
        else if (base[0] && strstr(name, base)) s = 400 + (int)strlen(base);
        else s = 0;
        if (s > best) best = s;
    }
    if (id && id[0]) {
        if (_stricmp(id, token) == 0 || _stricmp(id, base) == 0) s = 950 + (int)strlen(id);
        else if (CiContains(token, id) && strlen(id) >= 2) s = 650 + (int)strlen(id);
        else if (base[0] && CiContains(id, base) && strlen(base) >= 2) s = 380 + (int)strlen(base);
        else s = 0;
        if (s > best) best = s;
    }
    if (type && type[0]) {
        if (_stricmp(type, token) == 0 || _stricmp(type, base) == 0) s = 900 + (int)strlen(type);
        else if (CiContains(token, type) && strlen(type) >= 3) s = 600 + (int)strlen(type);
        else s = 0;
        if (s > best) best = s;
    }
    for (ti = 0; ti < sizeof(kAlias) / sizeof(kAlias[0]); ti++) {
        const TsAlias* al = &kAlias[ti];
        int hit = 0;
        if (!strstr(token, al->alias) && !(base[0] && strstr(base, al->alias))) continue;
        if (name && name[0] && strstr(name, al->key)) hit = 1;
        else if (id && id[0] && strstr(id, al->key)) hit = 1;
        else if (TypeMatchesAlias(type, al)) hit = 1;
        if (hit) {
            s = 300 + (int)strlen(al->alias);
            if (s > best) best = s;
        }
    }
    i = 0;
    (void)i;
    return best;
}

/* 地点匹配：objects + anchors + rooms（需有 AABB）；最长匹配/精确优先 */
static int MatchPlace(TsCtx* ctx, const char* token, int* outRef) {
    char tok[192], base[192];
    int bestScore = 0, bestRef = -1, i;
    TsScene* sc;
    if (!ctx || !token || !token[0]) return 0;
    sc = &ctx->scene;
    CapCopy(tok, sizeof(tok), token);
    TrimSpace(tok);
    if (!tok[0]) return 0;
    PlaceBase(tok, base, sizeof(base));
    for (i = 0; i < sc->n_obj; i++) {
        TsObj* o = &sc->objs[i];
        int s;
        if (!o->has_box) continue;
        s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = i; }
    }
    for (i = 0; i < sc->n_anch; i++) {
        TsObj* o = &sc->anchors[i];
        int s;
        if (!o->has_box) continue;
        s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = TS_REF_ANCH + i; }
    }
    for (i = 0; i < sc->n_room; i++) {
        TsObj* o = &sc->rooms[i];
        int s;
        if (!o->has_box) continue;
        s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = TS_REF_ROOM + i; }
    }
    if (bestScore > 0 && outRef) *outRef = bestRef;
    return bestScore > 0;
}

/* 目标对象匹配：objects + anchors + rooms（对象/锚点/房间/角色名均可） */
static int MatchTarget(TsCtx* ctx, const char* token, int* outRef) {
    char tok[192], base[192];
    int bestScore = 0, bestRef = -1, i;
    TsScene* sc;
    if (!ctx || !token || !token[0]) return 0;
    sc = &ctx->scene;
    CapCopy(tok, sizeof(tok), token);
    TrimSpace(tok);
    if (!tok[0]) return 0;
    PlaceBase(tok, base, sizeof(base));
    for (i = 0; i < sc->n_obj; i++) {
        TsObj* o = &sc->objs[i];
        int s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = i; }
    }
    for (i = 0; i < sc->n_anch; i++) {
        TsObj* o = &sc->anchors[i];
        int s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = TS_REF_ANCH + i; }
    }
    for (i = 0; i < sc->n_room; i++) {
        TsObj* o = &sc->rooms[i];
        int s = ScoreCand(tok, base, o->name, o->id, o->type);
        if (s > bestScore) { bestScore = s; bestRef = TS_REF_ROOM + i; }
    }
    if (bestScore > 0 && outRef) *outRef = bestRef;
    return bestScore > 0;
}

/* ================= 几何核验 ================= */

static double Dist3(const double a[3], const double b[3]) {
    double dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return sqrt(dx * dx + dy * dy + dz * dz);
}

static void BoxCenter(const TsObj* o, double c[3]) {
    int k;
    for (k = 0; k < 3; k++) c[k] = (o->mn[k] + o->mx[k]) * 0.5;
}

static int PointInBox(const double p[3], const TsObj* o, double eps) {
    int k;
    for (k = 0; k < 3; k++) {
        if (p[k] < o->mn[k] - eps || p[k] > o->mx[k] + eps) return 0;
    }
    return 1;
}

/* 线段 a->b 与 AABB 的 slab 求交；命中返回 1（tHit 为进入参数 t∈[0,1)，只命中端点不算） */
static int SegHitsBox(const double a[3], const double b[3], const TsObj* o, double* tHit) {
    double tmin = 0.0, tmax = 1.0;
    int k;
    for (k = 0; k < 3; k++) {
        double d = b[k] - a[k];
        if (fabs(d) < 1e-12) {
            if (a[k] < o->mn[k] - 1e-9 || a[k] > o->mx[k] + 1e-9) return 0;
            continue;
        }
        {
            double t1 = (o->mn[k] - a[k]) / d;
            double t2 = (o->mx[k] - a[k]) / d;
            if (t1 > t2) { double t = t1; t1 = t2; t2 = t; }
            if (t1 > tmin) tmin = t1;
            if (t2 < tmax) tmax = t2;
            if (tmin > tmax) return 0;
        }
    }
    if (tmax < 0.0 || tmin > 1.0) return 0;
    if (tmin < 0.999) {
        if (tHit) *tHit = tmin;
        return 1;
    }
    return 0;
}

/* 15 个采样点：中心 + 8 角 + 6 面心；某轴尺寸为 0 时自动去重 */
static const int kSampleIdx[15][3] = {
    { 1, 1, 1 },
    { 0, 0, 0 }, { 0, 0, 2 }, { 0, 2, 0 }, { 0, 2, 2 },
    { 2, 0, 0 }, { 2, 0, 2 }, { 2, 2, 0 }, { 2, 2, 2 },
    { 1, 0, 1 }, { 1, 2, 1 }, { 0, 1, 1 }, { 2, 1, 1 }, { 1, 1, 0 }, { 1, 1, 2 }
};

static int BuildSamples(const TsObj* o, double out[15][3]) {
    double v[3][3];
    int n = 0, s, k, j;
    for (k = 0; k < 3; k++) {
        v[k][0] = o->mn[k];
        v[k][1] = (o->mn[k] + o->mx[k]) * 0.5;
        v[k][2] = o->mx[k];
    }
    for (s = 0; s < 15; s++) {
        double p[3];
        int dup = 0;
        p[0] = v[0][kSampleIdx[s][0]];
        p[1] = v[1][kSampleIdx[s][1]];
        p[2] = v[2][kSampleIdx[s][2]];
        for (j = 0; j < n; j++) {
            if (fabs(p[0] - out[j][0]) < 1e-6 &&
                fabs(p[1] - out[j][1]) < 1e-6 &&
                fabs(p[2] - out[j][2]) < 1e-6) { dup = 1; break; }
        }
        if (!dup) {
            out[n][0] = p[0]; out[n][1] = p[1]; out[n][2] = p[2];
            n++;
        }
    }
    return n;
}

typedef struct {
    int ref;
    int hits;
    char name[128];
} TsBlk;

static void SetUnverifiable(TsClaim* cl, const char* why) {
    CapCopy(cl->status, sizeof(cl->status), "unverifiable");
    CapCopy(cl->explanation, sizeof(cl->explanation), why);
}

static void EvalVisibility(TsCtx* ctx, TsClaim* cl, int targetRef, int hasEye, const double eye[3], int obsPlaceRef) {
    TsObj* t = RefObj(ctx, targetRef);
    double tcenter[3];
    double pts[15][3];
    int nPts, i, k, pass, visible = 0;
    TsBlk blks[64];
    int nBlk = 0, nb, sees;
    double ratio;
    const char* status;
    char blockersText[260];
    char extra[200];
    char tname[160];

    if (!hasEye) {
        cl->has_obs = 0;
        SetUnverifiable(cl, "未能确定观察者位置（缺少 observer.pos 且证言中未解析到可匹配的观察地点），无法核验可见性。");
        return;
    }
    for (k = 0; k < 3; k++) cl->obs[k] = eye[k];
    cl->has_obs = 1;
    if (!t || !t->has_box) {
        SetUnverifiable(cl, "目标对象缺少空间范围（AABB），无法计算可见性。");
        return;
    }
    BoxCenter(t, tcenter);
    for (k = 0; k < 3; k++) cl->tgt[k] = tcenter[k];
    cl->has_tgt = 1;
    cl->distance_m = Dist3(eye, tcenter);
    cl->has_dist = 1;

    nPts = BuildSamples(t, pts);
    for (i = 0; i < nPts; i++) {
        int blocked = 0;
        for (pass = 0; pass < 3 && !blocked; pass++) {
            int count = pass == 0 ? ctx->scene.n_obj : (pass == 1 ? ctx->scene.n_anch : ctx->scene.n_room);
            int baseRef = pass == 0 ? 0 : (pass == 1 ? TS_REF_ANCH : TS_REF_ROOM);
            int j;
            for (j = 0; j < count; j++) {
                TsObj* o = pass == 0 ? &ctx->scene.objs[j] :
                            (pass == 1 ? &ctx->scene.anchors[j] : &ctx->scene.rooms[j]);
                int ref = baseRef + j;
                if (ref == targetRef) continue;
                if (ref == obsPlaceRef) continue;
                if (!o->has_box) continue;
                if (PointInBox(eye, o, 1e-6)) continue;
                if (SegHitsBox(eye, pts[i], o, NULL)) {
                    int b, found = -1;
                    blocked = 1;
                    for (b = 0; b < nBlk; b++) {
                        if (blks[b].ref == ref) { found = b; break; }
                    }
                    if (found < 0 && nBlk < 64) {
                        found = nBlk++;
                        blks[found].ref = ref;
                        blks[found].hits = 0;
                        CapCopy(blks[found].name, sizeof(blks[found].name), o->name[0] ? o->name : o->id);
                    }
                    if (found >= 0) blks[found].hits++;
                    break;
                }
            }
        }
        if (!blocked) visible++;
    }

    ratio = nPts > 0 ? (double)visible / (double)nPts : 0.0;
    cl->has_vis = 1;
    cl->visible_ratio = ratio;

    /* 遮挡物按遮挡次数降序，取前 4 个去重名称 */
    for (i = 0; i < nBlk; i++) {
        int j;
        for (j = i + 1; j < nBlk; j++) {
            if (blks[j].hits > blks[i].hits) {
                TsBlk tmp = blks[i]; blks[i] = blks[j]; blks[j] = tmp;
            }
        }
    }
    nb = 0;
    for (i = 0; i < nBlk && nb < 4; i++) {
        int dup = 0, j;
        for (j = 0; j < nb; j++) {
            if (strcmp(cl->blockers[j], blks[i].name) == 0) { dup = 1; break; }
        }
        if (!dup) CapCopy(cl->blockers[nb++], sizeof(cl->blockers[0]), blks[i].name);
    }
    cl->n_block = nb;

    sees = (strcmp(cl->polarity, "sees") == 0);
    if (sees) {
        status = ratio >= 0.5 ? "consistent" : (ratio >= 0.2 ? "questionable" : "contradicted");
    } else {
        status = ratio >= 0.5 ? "contradicted" : (ratio >= 0.2 ? "questionable" : "consistent");
    }
    extra[0] = 0;
    if (!sees && strcmp(status, "consistent") == 0 && cl->distance_m > 15.0) {
        status = "questionable";
        CapCopy(extra, sizeof(extra), "（目标距观察者超过 15 米，远距离可见性判断降级为存疑）");
    }
    CapCopy(cl->status, sizeof(cl->status), status);

    blockersText[0] = 0;
    if (nb > 0) {
        _snprintf(blockersText, sizeof(blockersText), "主要遮挡物：%s%s%s%s。",
                  cl->blockers[0],
                  nb > 1 ? "、" : "", nb > 1 ? cl->blockers[1] : "",
                  nb > 2 ? " 等" : "");
        blockersText[sizeof(blockersText) - 1] = 0;
    }
    CapCopy(tname, sizeof(tname), t->name[0] ? t->name : t->id);
    if (sees) {
        _snprintf(cl->explanation, sizeof(cl->explanation),
                  "从观察位置到「%s」的连线在 %d/%d 个采样点未被遮挡（可见率 %.0f%%），%s%s",
                  tname, visible, nPts, ratio * 100.0,
                  strcmp(status, "consistent") == 0 ? "与「看到了」的陈述一致。" :
                  (strcmp(status, "questionable") == 0 ? "部分视线被遮挡，与「看到了」的陈述存在疑点。" :
                   "视线被严重遮挡，与「看到了」的陈述矛盾。"),
                  extra);
    } else {
        _snprintf(cl->explanation, sizeof(cl->explanation),
                  "从观察位置到「%s」的连线在 %d/%d 个采样点未被遮挡（可见率 %.0f%%），%s%s",
                  tname, visible, nPts, ratio * 100.0,
                  strcmp(status, "consistent") == 0 ? "视线确实受阻，与「没有看到」的陈述一致。" :
                  (strcmp(status, "questionable") == 0 ? "视线部分受阻，与「没有看到」的陈述存在疑点。" :
                   "目标大部分可见，与「没有看到」的陈述矛盾。"),
                  extra);
    }
    cl->explanation[sizeof(cl->explanation) - 1] = 0;
    if (nb > 0) {
        size_t cur = strlen(cl->explanation);
        _snprintf(cl->explanation + cur, sizeof(cl->explanation) - cur, "%s", blockersText);
        cl->explanation[sizeof(cl->explanation) - 1] = 0;
    }
}

static void EvalLocation(TsCtx* ctx, TsClaim* cl, int targetRef, int placeRef) {
    TsObj* t = RefObj(ctx, targetRef);
    TsObj* p = RefObj(ctx, placeRef);
    double tc[3], pc[3];
    int inside = 1, k;
    double d, ex = 0.6;
    char tname[160], pname[160];

    if (!t || !p || !t->has_box || !p->has_box) {
        SetUnverifiable(cl, "目标或地点缺少空间范围（AABB），无法核验位置关系。");
        return;
    }
    BoxCenter(t, tc);
    BoxCenter(p, pc);
    for (k = 0; k < 3; k++) cl->tgt[k] = tc[k];
    cl->has_tgt = 1;
    d = Dist3(tc, pc);
    cl->distance_m = d;
    cl->has_dist = 1;
    for (k = 0; k < 3; k++) {
        if (tc[k] < p->mn[k] - ex || tc[k] > p->mx[k] + ex) { inside = 0; break; }
    }
    CapCopy(tname, sizeof(tname), t->name[0] ? t->name : t->id);
    CapCopy(pname, sizeof(pname), p->name[0] ? p->name : p->id);
    if (inside) {
        CapCopy(cl->status, sizeof(cl->status), "consistent");
        _snprintf(cl->explanation, sizeof(cl->explanation),
                  "「%s」中心位于「%s」范围（外扩 0.6 米）内，中心距离约 %.2f 米，位置描述与现场几何一致。",
                  tname, pname, d);
    } else if (d > 1.5) {
        CapCopy(cl->status, sizeof(cl->status), "contradicted");
        _snprintf(cl->explanation, sizeof(cl->explanation),
                  "「%s」中心距「%s」约 %.2f 米，不在其外扩 0.6 米范围内且超过 1.5 米，位置描述与现场几何矛盾。",
                  tname, pname, d);
    } else {
        CapCopy(cl->status, sizeof(cl->status), "questionable");
        _snprintf(cl->explanation, sizeof(cl->explanation),
                  "「%s」中心距「%s」约 %.2f 米，位于位置关系边界（超出外扩 0.6 米但不足 1.5 米），位置描述存疑。",
                  tname, pname, d);
    }
    cl->explanation[sizeof(cl->explanation) - 1] = 0;
}

static void EvalDistance(TsCtx* ctx, TsClaim* cl, int targetRef, int hasEye, const double eye[3]) {
    TsObj* t = RefObj(ctx, targetRef);
    double tc[3], actual, claimed, tol, diff;
    int k;
    if (!hasEye) {
        SetUnverifiable(cl, "未能确定观察者位置，无法核验距离。");
        return;
    }
    for (k = 0; k < 3; k++) cl->obs[k] = eye[k];
    cl->has_obs = 1;
    if (!t || !t->has_box) {
        SetUnverifiable(cl, "目标对象缺少空间范围（AABB），无法计算距离。");
        return;
    }
    BoxCenter(t, tc);
    for (k = 0; k < 3; k++) cl->tgt[k] = tc[k];
    cl->has_tgt = 1;
    actual = Dist3(eye, tc);
    cl->distance_m = actual;
    cl->has_dist = 1;
    claimed = cl->claimed_m;
    tol = claimed * 0.3;
    if (tol < 0.5) tol = 0.5;
    diff = fabs(actual - claimed);
    if (diff <= tol) CapCopy(cl->status, sizeof(cl->status), "consistent");
    else if (diff <= 2.0 * tol) CapCopy(cl->status, sizeof(cl->status), "questionable");
    else CapCopy(cl->status, sizeof(cl->status), "contradicted");
    _snprintf(cl->explanation, sizeof(cl->explanation),
              "证人称距离约 %.2f 米，按观察者眼点与「%s」中心计算为 %.2f 米（偏差 %.2f 米，容差 %.2f 米），距离描述%s。",
              claimed, t->name[0] ? t->name : t->id, actual, diff, tol,
              strcmp(cl->status, "consistent") == 0 ? "一致" :
              (strcmp(cl->status, "questionable") == 0 ? "存疑" : "与现场几何矛盾"));
    cl->explanation[sizeof(cl->explanation) - 1] = 0;
}

/* 观察者眼点：observer.pos 优先；否则匹配地点的 AABB x/z 中心 + y = 0.75*dims.y */
static int ComputeEye(TsCtx* ctx, cJSON* observerJ, const char* obsPlaceTok, double eye[3], int* obsPlaceRef) {
    *obsPlaceRef = -1;
    if (observerJ && cJSON_IsObject(observerJ)) {
        double pos[3];
        if (JArr3(JItem(observerJ, "pos"), pos)) {
            eye[0] = pos[0]; eye[1] = pos[1]; eye[2] = pos[2];
            if (obsPlaceTok && obsPlaceTok[0]) {
                int r = -1;
                if (MatchPlace(ctx, obsPlaceTok, &r)) *obsPlaceRef = r;
            }
            return 1;
        }
    }
    if (obsPlaceTok && obsPlaceTok[0]) {
        int ref = -1;
        if (MatchPlace(ctx, obsPlaceTok, &ref)) {
            TsObj* p = RefObj(ctx, ref);
            if (p && p->has_box) {
                BoxCenter(p, eye);
                eye[1] = 0.75 * ctx->scene.dims[1];
                *obsPlaceRef = ref;
                return 1;
            }
        }
    }
    return 0;
}

/* ================= 中文证言解析 ================= */

static int SplitSentences(const char* text, char out[][TS_SENT_LEN], int max) {
    const unsigned char* p = (const unsigned char*)text;
    int n = 0, len = 0;
    if (!text) return 0;
    while (*p && n < max) {
        unsigned char c = *p;
        int dlen = 0;
        if (c == ',' || c == ';' || c == '\n' || c == '\r') dlen = 1;
        else if (c == 0xEF && p[1] == 0xBC &&
                 (p[2] == 0x8C || p[2] == 0x9B || p[2] == 0x81 || p[2] == 0x9F)) dlen = 3; /* ，；！？ */
        else if (c == 0xE3 && p[1] == 0x80 && p[2] == 0x82) dlen = 3; /* 。 */
        if (dlen) {
            out[n][len] = 0;
            TrimSpace(out[n]);
            if (out[n][0]) n++;
            len = 0;
            p += dlen;
            continue;
        }
        if (len < TS_SENT_LEN - 1) out[n][len++] = (char)c;
        p++;
    }
    if (n < max && len > 0) {
        out[n][len] = 0;
        TrimSpace(out[n]);
        if (out[n][0]) n++;
    }
    return n;
}

static const char* const kSelfVerbs[] = { "站在", "坐在", "蹲在", "躺在", "靠在", "躲在", "待在", "位于", "在" };
static const char* const kObsPlaceStop[] = {
    "看到", "看见", "目击", "发现", "注意到", "望着", "盯着", "离开", "离", "距", "距离",
    "和", "与", "跟", "把", "被", "说", "称", "向", "往", "的", "了", "着", "过"
};
static const char* const kFromPlaceStop[] = {
    "看到", "看见", "目击", "发现", "注意到", "望着", "盯着", "走", "跑", "进", "出",
    "离开", "离", "距", "距离", "到", "向", "往", "说", "称", "来", "的", "了"
};
static const char* const kLeadDe[] = { "在", "的", "了", "着" };
static const char* const kLeadParticles[] = { "正在", "了", "着", "过", "正" };
static const char* const kTrailParticles[] = { "了", "着", "过", "的" };

static const char* const kVisTargetStop[] = {
    "蹲在", "站在", "坐在", "躺在", "靠在", "躲在", "位于", "处于", "在",
    "离开", "离", "距", "距离", "旁边", "附近", "旁", "边", "里", "中", "上", "下", "内", "外",
    "和", "与", "跟", "把", "被", "正在", "正", "说", "称", "表示", "向", "往", "到",
    "了", "着", "过", "的"
};

static const char* const kLocBackStop[] = {
    "看到", "看见", "目击", "发现", "注意到", "望着", "盯着", "离开", "离", "距", "距离",
    "我", "你", "他", "她", "它", "和", "与", "跟", "把", "被", "向", "往", "的", "说", "称",
    "表示", "对", "给", "让", "叫", "是", "有", "从", "到", "了", "着", "过", "能", "会", "要", "正在"
};

static const char* const kLocPlaceStop[] = {
    "离开", "离", "距", "距离", "和", "与", "跟", "把", "被", "的",
    "看到", "看见", "目击", "发现", "注意到", "望着", "盯着", "正在", "说", "称", "表示",
    "向", "往", "来", "去", "走", "进", "出", "在", "了", "着", "过"
};

static const char* const kLocVerbs[] = { "蹲在", "站在", "坐在", "躺在", "靠在", "躲在", "位于", "处于", "在" };

static const char* const kNegVis[] = {
    "没有看到", "没有看见", "没看到", "没看见", "未看到", "未看见",
    "看不到", "看不见", "没注意到", "未注意到", "没有注意到"
};
static const char* const kPosVis[] = {
    "看到", "看见", "目击", "发现", "注意到", "望着", "盯着", "看清"
};

static const char* const kDistAnchors[] = { "距离", "离", "距" };

/* 解析观察者地点（“我站在门口”/“我在门口”/“从门口”），返回 1 并输出地点词 */
static int ParseObserverPlace(const char* sent, char* out, size_t cap) {
    const char* q;
    if (!sent || !sent[0]) return 0;
    for (q = sent; (q = strstr(q, "我")) != NULL; q += 3) {
        const char* after = q + 3;
        int verbLen = 0, vi;
        const char* placeStart;
        const char* placeEnd;
        char tmp[192];
        int stopIdx, stopOff;
        if (!after[0]) continue;
        if (strncmp(after, "们", 3) == 0) continue;
        for (vi = 0; vi < (int)(sizeof(kSelfVerbs) / sizeof(kSelfVerbs[0])); vi++) {
            size_t l = strlen(kSelfVerbs[vi]);
            if (strncmp(after, kSelfVerbs[vi], l) == 0) { verbLen = (int)l; break; }
        }
        if (!verbLen) continue;
        placeStart = after + verbLen;
        if (strncmp(placeStart, "在", 3) == 0) placeStart += 3;
        stopOff = FindAny(placeStart, kObsPlaceStop, (int)(sizeof(kObsPlaceStop) / sizeof(kObsPlaceStop[0])), 0, &stopIdx);
        placeEnd = stopOff >= 0 ? placeStart + stopOff : placeStart + strlen(placeStart);
        CopySlice(tmp, sizeof(tmp), placeStart, placeEnd);
        TrimSpace(tmp);
        StripLeadingAny(tmp, kLeadDe, (int)(sizeof(kLeadDe) / sizeof(kLeadDe[0])));
        StripTrailingAny(tmp, kTrailParticles, (int)(sizeof(kTrailParticles) / sizeof(kTrailParticles[0])));
        TrimSpace(tmp);
        if (tmp[0]) {
            CapCopy(out, cap, tmp);
            return 1;
        }
    }
    for (q = sent; (q = strstr(q, "从")) != NULL; q += 3) {
        const char* placeStart = q + 3;
        const char* placeEnd;
        char tmp[192];
        int stopIdx, stopOff;
        stopOff = FindAny(placeStart, kFromPlaceStop, (int)(sizeof(kFromPlaceStop) / sizeof(kFromPlaceStop[0])), 0, &stopIdx);
        placeEnd = stopOff >= 0 ? placeStart + stopOff : placeStart + strlen(placeStart);
        CopySlice(tmp, sizeof(tmp), placeStart, placeEnd);
        TrimSpace(tmp);
        StripLeadingAny(tmp, kLeadDe, (int)(sizeof(kLeadDe) / sizeof(kLeadDe[0])));
        TrimSpace(tmp);
        if (tmp[0]) {
            CapCopy(out, cap, tmp);
            return 1;
        }
    }
    return 0;
}

/* 从句首到 p 之前，找最近一个停用词的结束位置（字节偏移） */
static int LastStopEndBefore(const char* sent, const char* p, const char* const* stops, int n) {
    int best = 0, i;
    int off = (int)(p - sent);
    for (i = 0; i < n; i++) {
        size_t wl = strlen(stops[i]);
        const char* q;
        if (wl == 0) continue;
        for (q = sent; q + wl <= p; q++) {
            if (strncmp(q, stops[i], wl) == 0) {
                int e = (int)(q - sent) + (int)wl;
                if (e <= off && e > best) best = e;
            }
        }
    }
    return best;
}

/* 解析一句中的可见性/位置/距离断言，追加到 res；更新 st 的 lastVis* */
static void ParseSentenceClaims(TsCtx* ctx, const char* sent, TsParseState* st, TsResult* res, TsSentInfo* info) {
    int slen = (int)strlen(sent);
    int scan, startClaim;
    const char* p;

    startClaim = res->n_claims;
    info->visIdx = -1;
    info->visTargetRef = -1;
    info->visTarget[0] = 0;
    info->nVis = 0;

    /* ---------- 1) 可见性 ---------- */
    scan = 0;
    while (scan < slen && res->n_claims < TS_MAX_CLAIMS) {
        int bestPos = -1, bestNeg = 0, bestLen = 0, i;
        const char* bestKw = NULL;
        const char* after;
        const char* tstart;
        const char* tend;
        char raw[192];
        int stopIdx, stopOff, tref = -1, matched;
        TsObj* tobj;
        char tdisplay[160];
        TsClaim* cl;

        for (i = 0; i < (int)(sizeof(kNegVis) / sizeof(kNegVis[0])); i++) {
            const char* f = strstr(sent + scan, kNegVis[i]);
            if (!f) continue;
            {
                int off = (int)(f - sent);
                int len = (int)strlen(kNegVis[i]);
                if (bestPos < 0 || off < bestPos || (off == bestPos && len > bestLen)) {
                    bestPos = off; bestNeg = 1; bestLen = len; bestKw = kNegVis[i];
                }
            }
        }
        for (i = 0; i < (int)(sizeof(kPosVis) / sizeof(kPosVis[0])); i++) {
            const char* f = strstr(sent + scan, kPosVis[i]);
            if (!f) continue;
            {
                int off = (int)(f - sent);
                int len = (int)strlen(kPosVis[i]);
                if (bestPos < 0 || off < bestPos ||
                    (off == bestPos && !bestNeg && len > bestLen)) {
                    bestPos = off; bestNeg = 0; bestLen = len; bestKw = kPosVis[i];
                }
            }
        }
        if (bestPos < 0 || !bestKw) break;
        after = sent + bestPos + bestLen;
        scan = bestPos + bestLen;
        if (scan <= bestPos) scan = bestPos + 1;

        tstart = after;
        while (*tstart == ' ' || *tstart == '\t') tstart++;
        for (i = 0; i < 2; i++) {
            if (strncmp(tstart, "了", 3) == 0) tstart += 3;
            else if (strncmp(tstart, "着", 3) == 0) tstart += 3;
            else if (strncmp(tstart, "过", 3) == 0) tstart += 3;
            else break;
        }
        stopOff = FindAny(tstart, kVisTargetStop, (int)(sizeof(kVisTargetStop) / sizeof(kVisTargetStop[0])), 0, &stopIdx);
        tend = stopOff >= 0 ? tstart + stopOff : tstart + strlen(tstart);
        CopySlice(raw, sizeof(raw), tstart, tend);
        TrimSpace(raw);
        StripTrailingAny(raw, kTrailParticles, (int)(sizeof(kTrailParticles) / sizeof(kTrailParticles[0])));
        StripLeadingAny(raw, kLeadParticles, (int)(sizeof(kLeadParticles) / sizeof(kLeadParticles[0])));
        TrimSpace(raw);
        if (!raw[0]) continue;

        matched = MatchTarget(ctx, raw, &tref);
        tobj = matched ? RefObj(ctx, tref) : NULL;
        CapCopy(tdisplay, sizeof(tdisplay), (tobj && tobj->name[0]) ? tobj->name : raw);

        cl = &res->claims[res->n_claims];
        memset(cl, 0, sizeof(*cl));
        CapCopy(cl->type, sizeof(cl->type), "visibility");
        CapCopy(cl->subject, sizeof(cl->subject), "我");
        CapCopy(cl->target, sizeof(cl->target), tdisplay);
        CapCopy(cl->polarity, sizeof(cl->polarity), bestNeg ? "not_sees" : "sees");
        cl->target_ref = matched ? tref : -1;
        cl->place_ref = -1;

        if (!matched) {
            if (st->hasEye) {
                int k;
                for (k = 0; k < 3; k++) cl->obs[k] = st->eye[k];
                cl->has_obs = 1;
            }
            SetUnverifiable(cl, "证言提到的对象未在现场对象/锚点/房间标注中找到，无法核验可见性。");
            _snprintf(cl->explanation, sizeof(cl->explanation),
                      "证言提到的对象「%s」未在现场对象/锚点/房间标注中找到，无法核验可见性。", raw);
            cl->explanation[sizeof(cl->explanation) - 1] = 0;
            AddClarF(ctx, "证言对象「%s」未在现场标注中，可见性断言无法核验（未标注对象）", raw);
        } else {
            EvalVisibility(ctx, cl, tref, st->hasEye, st->eye, st->obsPlaceRef);
            if (!(strcmp(cl->status, "unverifiable") == 0)) {
                /* 已评估 */
            } else {
                AddClar(ctx, "未能完成可见性核验：请提供 observer.pos 或在证言中明确观察地点，并确保目标有空间范围");
            }
        }
        {
            int idx = res->n_claims++;
            if (info->visIdx < 0) info->visIdx = idx;
            info->visTargetRef = matched ? tref : -1;
            CapCopy(info->visTarget, sizeof(info->visTarget), tdisplay);
            info->nVis++;
            st->lastVisIdx = idx;
            st->lastVisRef = matched ? tref : -1;
            CapCopy(st->lastVisTarget, sizeof(st->lastVisTarget), tdisplay);
        }
    }

    /* ---------- 2) 目标位置 ---------- */
    p = sent;
    while (*p && res->n_claims < TS_MAX_CLAIMS) {
        int vlen = 0, vi;
        const char* after;
        char tgt[192], pl[192];
        int mt, mp, tref = -1, pref = -1, dup = 0, ci;
        TsObj* tobj;
        char tdisp[160];
        TsClaim* cl;
        int lastEnd, stopIdx, stopOff;
        const char* pend;

        for (vi = 0; vi < (int)(sizeof(kLocVerbs) / sizeof(kLocVerbs[0])); vi++) {
            size_t l = strlen(kLocVerbs[vi]);
            if (strncmp(p, kLocVerbs[vi], l) == 0) { vlen = (int)l; break; }
        }
        if (!vlen) {
            p += Utf8CharLen((unsigned char)*p);
            continue;
        }
        lastEnd = LastStopEndBefore(sent, p, kLocBackStop,
                                    (int)(sizeof(kLocBackStop) / sizeof(kLocBackStop[0])));
        CopySlice(tgt, sizeof(tgt), sent + lastEnd, p);
        TrimSpace(tgt);
        StripLeadingAny(tgt, kLeadParticles, (int)(sizeof(kLeadParticles) / sizeof(kLeadParticles[0])));
        StripTrailingAny(tgt, kTrailParticles, (int)(sizeof(kTrailParticles) / sizeof(kTrailParticles[0])));
        TrimSpace(tgt);

        after = p + vlen;
        p = after;
        if (strcmp(kLocVerbs[vi], "位于") == 0 || strcmp(kLocVerbs[vi], "处于") == 0) {
            if (strncmp(after, "在", 3) == 0) { after += 3; p = after; }
        }
        stopOff = FindAny(after, kLocPlaceStop, (int)(sizeof(kLocPlaceStop) / sizeof(kLocPlaceStop[0])), 0, &stopIdx);
        pend = stopOff >= 0 ? after + stopOff : after + strlen(after);
        CopySlice(pl, sizeof(pl), after, pend);
        TrimSpace(pl);
        StripLeadingAny(pl, kLeadDe, (int)(sizeof(kLeadDe) / sizeof(kLeadDe[0])));
        TrimSpace(pl);
        StripTrailingAny(pl, kTrailParticles, (int)(sizeof(kTrailParticles) / sizeof(kTrailParticles[0])));
        TrimSpace(pl);
        if (!tgt[0] || !pl[0]) continue;
        if (strcmp(tgt, "我") == 0) continue;
        if (strstr(tgt, "我") != NULL) continue;

        mt = MatchTarget(ctx, tgt, &tref);
        mp = MatchPlace(ctx, pl, &pref);
        tobj = mt ? RefObj(ctx, tref) : NULL;
        CapCopy(tdisp, sizeof(tdisp), (tobj && tobj->name[0]) ? tobj->name : tgt);

        for (ci = 0; ci < res->n_claims; ci++) {
            TsClaim* ex = &res->claims[ci];
            if (strcmp(ex->type, "location") != 0) continue;
            if (strcmp(ex->place, pl) != 0) continue;
            if ((mt && ex->target_ref == tref) || (!mt && strcmp(ex->target, tdisp) == 0)) { dup = 1; break; }
        }
        if (dup) continue;

        cl = &res->claims[res->n_claims];
        memset(cl, 0, sizeof(*cl));
        CapCopy(cl->type, sizeof(cl->type), "location");
        CapCopy(cl->subject, sizeof(cl->subject), tdisp);
        CapCopy(cl->target, sizeof(cl->target), tdisp);
        CapCopy(cl->place, sizeof(cl->place), pl);
        CapCopy(cl->polarity, sizeof(cl->polarity), "is_at");
        cl->target_ref = mt ? tref : -1;
        cl->place_ref = mp ? pref : -1;
        if (!mt) {
            SetUnverifiable(cl, "证言所述对象未在现场对象/锚点/房间标注中找到，无法核验位置关系。");
            _snprintf(cl->explanation, sizeof(cl->explanation),
                      "证言所述对象「%s」未在现场标注中找到，无法核验其与「%s」的位置关系。", tgt, pl);
            cl->explanation[sizeof(cl->explanation) - 1] = 0;
            AddClarF(ctx, "证言对象「%s」未在现场标注中，位置断言无法核验", tgt);
        } else if (!mp) {
            SetUnverifiable(cl, "证言所述地点未在现场对象/锚点/房间标注中找到，无法核验位置关系。");
            _snprintf(cl->explanation, sizeof(cl->explanation),
                      "证言所述地点「%s」未在现场对象/锚点/房间标注中找到，无法核验「%s」的位置关系。", pl, tdisp);
            cl->explanation[sizeof(cl->explanation) - 1] = 0;
            AddClarF(ctx, "证言地点「%s」未在现场标注中，位置断言无法核验", pl);
        } else {
            EvalLocation(ctx, cl, tref, pref);
        }
        res->n_claims++;
    }

    /* ---------- 3) 距离 ---------- */
    {
        int ds = 0;
        while (ds < slen && res->n_claims < TS_MAX_CLAIMS) {
            int ai = -1;
            int off = FindAny(sent, kDistAnchors, (int)(sizeof(kDistAnchors) / sizeof(kDistAnchors[0])), ds, &ai);
            const char* kw;
            int kwl;
            const char* q;
            const char* numStart = NULL;
            char* endp = NULL;
            double num, mult = 0.0, claimed;
            const char* u;
            int steps = 0, tref = -1, dup = 0, ci;
            char tname[160] = "";
            TsClaim* cl;

            if (off < 0) break;
            kw = kDistAnchors[ai];
            kwl = (int)strlen(kw);
            ds = off + kwl;
            if (strcmp(kw, "离") == 0 && strncmp(sent + ds, "开", 3) == 0) continue;
            q = sent + ds;
            while (*q && steps < 90) {
                if ((*q >= '0' && *q <= '9') || *q == '.') { numStart = q; break; }
                if (strncmp(q, "离", 3) == 0 || strncmp(q, "距", 3) == 0) break;
                {
                    int ul = Utf8CharLen((unsigned char)*q);
                    q += ul;
                    steps += ul;
                }
            }
            if (!numStart) continue;
            num = strtod(numStart, &endp);
            if (!endp || endp == numStart) continue;
            u = endp;
            while (*u == ' ' || *u == '\t') u++;
            if (strncmp(u, "厘米", 6) == 0) { mult = 0.01; u += 6; }
            else if (strncmp(u, "cm", 2) == 0 || strncmp(u, "CM", 2) == 0 || strncmp(u, "Cm", 2) == 0) { mult = 0.01; u += 2; }
            else if (strncmp(u, "步", 3) == 0) { mult = 0.7; u += 3; }
            else if (strncmp(u, "米", 3) == 0) { mult = 1.0; u += 3; }
            else if (*u == 'm' || *u == 'M') { mult = 1.0; u += 1; }
            if (mult <= 0.0) continue;
            claimed = num * mult;
            ds = (int)(u - sent);
            if (claimed <= 0.0) continue;

            if (info->visIdx >= 0) {
                tref = info->visTargetRef;
                CapCopy(tname, sizeof(tname), info->visTarget);
            } else if (st->lastVisIdx >= 0) {
                tref = st->lastVisRef;
                CapCopy(tname, sizeof(tname), st->lastVisTarget);
            }
            if (!tname[0]) {
                AddClar(ctx, "距离表述未找到对应观察目标，未生成距离断言");
                continue;
            }
            for (ci = 0; ci < res->n_claims; ci++) {
                TsClaim* ex = &res->claims[ci];
                if (strcmp(ex->type, "distance") != 0) continue;
                if (strcmp(ex->target, tname) == 0 && ex->has_claimed && fabs(ex->claimed_m - claimed) < 1e-6) { dup = 1; break; }
            }
            if (dup) continue;

            cl = &res->claims[res->n_claims];
            memset(cl, 0, sizeof(*cl));
            CapCopy(cl->type, sizeof(cl->type), "distance");
            CapCopy(cl->subject, sizeof(cl->subject), "我");
            CapCopy(cl->target, sizeof(cl->target), tname);
            CapCopy(cl->polarity, sizeof(cl->polarity), "distance");
            cl->target_ref = tref;
            cl->place_ref = -1;
            cl->has_claimed = 1;
            cl->claimed_m = claimed;
            EvalDistance(ctx, cl, tref, st->hasEye, st->eye);
            res->n_claims++;
        }
    }

    /* 把同句中目标位置的地点回填到可见性断言的 place 字段 */
    {
        int ci, cj;
        for (ci = startClaim; ci < res->n_claims; ci++) {
            TsClaim* v = &res->claims[ci];
            if (strcmp(v->type, "visibility") != 0 || v->place[0]) continue;
            for (cj = startClaim; cj < res->n_claims; cj++) {
                TsClaim* l = &res->claims[cj];
                if (strcmp(l->type, "location") != 0) continue;
                if (v->target_ref >= 0 && v->target_ref == l->target_ref) {
                    CapCopy(v->place, sizeof(v->place), l->place);
                    break;
                }
            }
            if (!v->place[0] && st->obsPlaceTok[0]) CapCopy(v->place, sizeof(v->place), st->obsPlaceTok);
        }
    }
}

/* ================= 结果汇总/建议 ================= */

static int StatusRank(const char* s) {
    if (strcmp(s, "contradicted") == 0) return 3;
    if (strcmp(s, "questionable") == 0) return 2;
    if (strcmp(s, "unverifiable") == 0) return 1;
    return 0;
}

static void AddSugg(TsResult* res, const char* s) {
    int i;
    if (!res || !s || !s[0]) return;
    for (i = 0; i < res->n_sugg; i++) {
        if (strcmp(res->sugg[i], s) == 0) return;
    }
    if (res->n_sugg >= TS_MAX_SUGG) return;
    CapCopy(res->sugg[res->n_sugg++], sizeof(res->sugg[0]), s);
}

static void FinalizeResult(TsResult* res) {
    int i;
    const char* worst = "consistent";
    int worstRank = -1;

    if (res->n_claims == 0) {
        CapCopy(res->status, sizeof(res->status), "unverifiable");
        res->confidence = 0.30;
        AddSugg(res, "未从证言中解析出可核验的空间断言，建议使用明确的对象、地点与距离表述（如“我看到张三站在冰箱旁边，离我约3米”）。");
        return;
    }
    for (i = 0; i < res->n_claims; i++) {
        int r = StatusRank(res->claims[i].status);
        if (r > worstRank) { worstRank = r; worst = res->claims[i].status; }
    }
    CapCopy(res->status, sizeof(res->status), worst);

    /* 置信度 0.2–0.95：状态基础分 + 可见率偏离度 + 多断言加成 */
    {
        double base;
        double sum;
        int nvis = 0;
        double visAvg = 0.0;
        if (strcmp(worst, "contradicted") == 0) base = 0.78;
        else if (strcmp(worst, "questionable") == 0) base = 0.55;
        else if (strcmp(worst, "unverifiable") == 0) base = 0.32;
        else base = 0.85;
        sum = base;
        for (i = 0; i < res->n_claims; i++) {
            if (res->claims[i].has_vis) { visAvg += res->claims[i].visible_ratio; nvis++; }
        }
        if (nvis > 0) {
            visAvg /= nvis;
            sum += fabs(visAvg - 0.5) * 0.12;
        }
        if (res->n_claims > 1) sum += 0.03;
        if (sum > 0.95) sum = 0.95;
        if (sum < 0.20) sum = 0.20;
        res->confidence = R2(sum);
    }

    for (i = 0; i < res->n_claims; i++) {
        TsClaim* cl = &res->claims[i];
        char buf[256];
        if (strcmp(cl->status, "contradicted") == 0) {
            if (strcmp(cl->type, "visibility") == 0) {
                if (strcmp(cl->polarity, "sees") == 0) {
                    _snprintf(buf, sizeof(buf), "「%s」视线被现场物体遮挡，建议核对观察位置或补充现场遮挡物标注后复核。", cl->target);
                } else {
                    _snprintf(buf, sizeof(buf), "按现场几何「%s」应可见，建议核实证人是否注意到目标，或现场布局是否发生变化。", cl->target);
                }
                buf[sizeof(buf) - 1] = 0;
                AddSugg(res, buf);
            } else if (strcmp(cl->type, "location") == 0) {
                _snprintf(buf, sizeof(buf), "「%s」与「%s」位置关系矛盾，建议结合现场照片/平面图复测该地点坐标。", cl->target, cl->place);
                buf[sizeof(buf) - 1] = 0;
                AddSugg(res, buf);
            } else if (strcmp(cl->type, "distance") == 0) {
                AddSugg(res, "声称距离与现场几何偏差较大，建议重新测量证人位置与目标位置，或核对距离参照物。");
            }
        } else if (strcmp(cl->status, "questionable") == 0) {
            if (strcmp(cl->type, "visibility") == 0) {
                _snprintf(buf, sizeof(buf), "「%s」的可见性存疑（视线部分受阻或距离较远），建议结合监控、照片或其他证据复核。", cl->target);
                buf[sizeof(buf) - 1] = 0;
                AddSugg(res, buf);
            } else if (strcmp(cl->type, "location") == 0) {
                _snprintf(buf, sizeof(buf), "「%s」相对「%s」的位置处于边界范围，建议补充精确坐标或现场标注。", cl->target, cl->place);
                buf[sizeof(buf) - 1] = 0;
                AddSugg(res, buf);
            } else if (strcmp(cl->type, "distance") == 0) {
                AddSugg(res, "距离偏差在 2 倍容差内，建议复核证人站位与距离估算基准。");
            } else {
                AddSugg(res, "该证言存在疑点，建议结合其他证据交叉验证。");
            }
        } else if (strcmp(cl->status, "unverifiable") == 0) {
            if (cl->target_ref < 0 || cl->place_ref < 0) {
                AddSugg(res, "存在未标注的对象或地点，建议在 3D 现场中补充标注其位置与范围后重新核验。");
            } else {
                AddSugg(res, "证据不足导致断言无法核验，建议补充观察者位置（observer.pos）或现场标注后重试。");
            }
        }
    }
}

/* 每份证言独立核验：解析观察者位置 → 逐句解析 → 汇总 */
static void VerifyTestimony(TsCtx* ctx, cJSON* root, const char* id, const char* speaker, const char* text, TsResult* res) {
    char sents[TS_MAX_SENT][TS_SENT_LEN];
    int nsent, i, foundObs = 0;
    TsParseState st;
    char obsTok[192];

    memset(res, 0, sizeof(*res));
    CapCopy(res->id, sizeof(res->id), id && id[0] ? id : "t1");
    CapCopy(res->speaker, sizeof(res->speaker), speaker ? speaker : "");
    ClipUtf8Copy(res->text, sizeof(res->text), text ? text : "", 4000);

    memset(&st, 0, sizeof(st));
    st.lastVisIdx = -1;
    st.lastVisRef = -1;
    obsTok[0] = 0;

    nsent = SplitSentences(res->text, sents, TS_MAX_SENT);
    for (i = 0; i < nsent; i++) {
        if (ParseObserverPlace(sents[i], obsTok, sizeof(obsTok))) { foundObs = 1; break; }
    }
    CapCopy(st.obsPlaceTok, sizeof(st.obsPlaceTok), obsTok);
    if (foundObs) {
        /* 观察地点必须在场景中匹配到，否则眼点无法确定（由 ComputeEye 处理） */
        int refTry = -1;
        if (!MatchPlace(ctx, obsTok, &refTry)) {
            AddClarF(ctx, "证言中的观察地点「%s」未在现场标注中，无法确定观察者眼点", obsTok);
        }
    }
    st.hasEye = ComputeEye(ctx, JItem(root, "observer"), obsTok, st.eye, &st.obsPlaceRef);
    if (!st.hasEye && !(JItem(root, "observer") && cJSON_IsObject(JItem(root, "observer")) && JArr3(JItem(JItem(root, "observer"), "pos"), st.eye))) {
        AddClar(ctx, "未能确定观察者位置：请提供 observer.pos，或在证言中说明观察地点（如“我站在门口”）");
    }

    for (i = 0; i < nsent; i++) {
        TsSentInfo info;
        ParseSentenceClaims(ctx, sents[i], &st, res, &info);
    }
    FinalizeResult(res);
}

/* ================= 证言互核 ================= */

static int HasCross(TsCross* out, int n, const char* a, const char* b, const char* target, const char* conflict) {
    int i;
    for (i = 0; i < n; i++) {
        if (strcmp(out[i].a, a) == 0 && strcmp(out[i].b, b) == 0 &&
            strcmp(out[i].target, target) == 0 && strcmp(out[i].conflict, conflict) == 0) return 1;
    }
    return 0;
}

static void BuildCrossExam(TsCtx* ctx, TsResult* rs, int nres, TsCross* out, int* nOut) {
    int i, j, a, b;
    *nOut = 0;
    for (i = 0; i < nres; i++) {
        for (j = i + 1; j < nres; j++) {
            /* 同一目标的 sees vs not_sees */
            for (a = 0; a < rs[i].n_claims; a++) {
                TsClaim* ca = &rs[i].claims[a];
                if (strcmp(ca->type, "visibility") != 0) continue;
                if (ca->target_ref < 0) continue;
                for (b = 0; b < rs[j].n_claims; b++) {
                    TsClaim* cb = &rs[j].claims[b];
                    TsCross* x;
                    if (strcmp(cb->type, "visibility") != 0) continue;
                    if (cb->target_ref != ca->target_ref) continue;
                    if (strcmp(ca->polarity, cb->polarity) == 0) continue;
                    if (HasCross(out, *nOut, rs[i].id, rs[j].id, ca->target, "visibility")) continue;
                    if (*nOut >= TS_MAX_CROSS) continue;
                    x = &out[(*nOut)++];
                    memset(x, 0, sizeof(*x));
                    CapCopy(x->a, sizeof(x->a), rs[i].id);
                    CapCopy(x->b, sizeof(x->b), rs[j].id);
                    CapCopy(x->target, sizeof(x->target), ca->target[0] ? ca->target : cb->target);
                    CapCopy(x->conflict, sizeof(x->conflict), "visibility");
                    CapCopy(x->status, sizeof(x->status), "contradicted");
                    _snprintf(x->explanation, sizeof(x->explanation),
                              "证人「%s」与「%s」对「%s」的可见性描述相反（看到 vs 没有看到），两份证言相互矛盾。",
                              rs[i].speaker[0] ? rs[i].speaker : rs[i].id,
                              rs[j].speaker[0] ? rs[j].speaker : rs[j].id,
                              x->target);
                    x->explanation[sizeof(x->explanation) - 1] = 0;
                }
            }
            /* 同一目标的 location 地点相距 > 2m */
            for (a = 0; a < rs[i].n_claims; a++) {
                TsClaim* ca = &rs[i].claims[a];
                TsObj* pa;
                double pca[3];
                if (strcmp(ca->type, "location") != 0) continue;
                if (ca->target_ref < 0 || ca->place_ref < 0) continue;
                pa = RefObj(ctx, ca->place_ref);
                if (!pa || !pa->has_box) continue;
                BoxCenter(pa, pca);
                for (b = 0; b < rs[j].n_claims; b++) {
                    TsClaim* cb = &rs[j].claims[b];
                    TsObj* pb;
                    double pcb[3], dist;
                    TsCross* x;
                    if (strcmp(cb->type, "location") != 0) continue;
                    if (cb->target_ref != ca->target_ref) continue;
                    if (cb->place_ref < 0 || cb->place_ref == ca->place_ref) continue;
                    pb = RefObj(ctx, cb->place_ref);
                    if (!pb || !pb->has_box) continue;
                    BoxCenter(pb, pcb);
                    dist = Dist3(pca, pcb);
                    if (dist <= 2.0) continue;
                    if (HasCross(out, *nOut, rs[i].id, rs[j].id, ca->target, "location")) continue;
                    if (*nOut >= TS_MAX_CROSS) continue;
                    x = &out[(*nOut)++];
                    memset(x, 0, sizeof(*x));
                    CapCopy(x->a, sizeof(x->a), rs[i].id);
                    CapCopy(x->b, sizeof(x->b), rs[j].id);
                    CapCopy(x->target, sizeof(x->target), ca->target);
                    CapCopy(x->conflict, sizeof(x->conflict), "location");
                    CapCopy(x->status, sizeof(x->status), "contradicted");
                    _snprintf(x->explanation, sizeof(x->explanation),
                              "证人「%s」称「%s」在「%s」，证人「%s」称其在「%s」，两地点相距约 %.2f 米（>2 米），位置描述相互矛盾。",
                              rs[i].speaker[0] ? rs[i].speaker : rs[i].id, x->target, ca->place,
                              rs[j].speaker[0] ? rs[j].speaker : rs[j].id, cb->place, dist);
                    x->explanation[sizeof(x->explanation) - 1] = 0;
                }
            }
        }
    }
}

/* ================= 响应 JSON ================= */

static cJSON* Arr3Json(const double v[3]) {
    cJSON* a = cJSON_CreateArray();
    if (!a) return NULL;
    cJSON_AddItemToArray(a, cJSON_CreateNumber(R3(v[0])));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(R3(v[1])));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(R3(v[2])));
    return a;
}

static cJSON* ClaimToJson(const TsClaim* cl) {
    cJSON* o = cJSON_CreateObject();
    int i;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "type", cl->type);
    cJSON_AddStringToObject(o, "subject", cl->subject);
    cJSON_AddStringToObject(o, "target", cl->target);
    cJSON_AddStringToObject(o, "place", cl->place);
    cJSON_AddStringToObject(o, "polarity", cl->polarity);
    cJSON_AddStringToObject(o, "status", cl->status);
    cJSON_AddStringToObject(o, "explanation", cl->explanation);
    if (strcmp(cl->type, "visibility") == 0) {
        cJSON* bl;
        if (cl->has_vis) cJSON_AddNumberToObject(o, "visible_ratio", R4(cl->visible_ratio));
        bl = cJSON_CreateArray();
        for (i = 0; i < cl->n_block && i < 4; i++) {
            cJSON_AddItemToArray(bl, cJSON_CreateString(cl->blockers[i]));
        }
        cJSON_AddItemToObject(o, "blockers", bl);
    }
    if (cl->has_obs) cJSON_AddItemToObject(o, "observer_pos", Arr3Json(cl->obs));
    if (cl->has_tgt) cJSON_AddItemToObject(o, "target_pos", Arr3Json(cl->tgt));
    if (cl->has_dist) cJSON_AddNumberToObject(o, "distance_m", R3(cl->distance_m));
    if (cl->has_claimed) cJSON_AddNumberToObject(o, "claimed_m", R3(cl->claimed_m));
    return o;
}

static char* BuildResponse(TsCtx* ctx, TsResult* rs, int nres) {
    cJSON* root = cJSON_CreateObject();
    cJSON* sceneO;
    cJSON* results;
    cJSON* cross;
    cJSON* summary;
    cJSON* clar;
    TsCross* xs;
    int nCross = 0, i, j;
    int total = 0, ncons = 0, nques = 0, ncontra = 0, nunv = 0, score;
    char stext[400];

    if (!root) return NULL;
    xs = (TsCross*)calloc(TS_MAX_CROSS, sizeof(TsCross));
    if (!xs) { cJSON_Delete(root); return NULL; }

    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "tool", "testimony_scene_verify");

    sceneO = cJSON_CreateObject();
    cJSON_AddStringToObject(sceneO, "name", ctx->scene.name);
    {
        cJSON* dimsO = cJSON_CreateObject();
        cJSON_AddNumberToObject(dimsO, "x", R3(ctx->scene.dims[0]));
        cJSON_AddNumberToObject(dimsO, "y", R3(ctx->scene.dims[1]));
        cJSON_AddNumberToObject(dimsO, "z", R3(ctx->scene.dims[2]));
        cJSON_AddItemToObject(sceneO, "dims", dimsO);
    }
    cJSON_AddNumberToObject(sceneO, "object_count", ctx->scene.n_obj);
    cJSON_AddNumberToObject(sceneO, "anchor_count", ctx->scene.n_anch);
    cJSON_AddItemToObject(root, "scene", sceneO);
    if (ctx->pt_used) {
        cJSON* pu = cJSON_CreateObject();
        if (pu) {
            cJSON_AddStringToObject(pu, "id", ctx->pt_id);
            cJSON_AddStringToObject(pu, "name", ctx->pt_name);
            cJSON_AddStringToObject(pu, "target_type", "scene");
            cJSON_AddNumberToObject(pu, "entity_count", ctx->pt_entities);
            cJSON_AddStringToObject(pu, "source", "portrait_sketches");
            cJSON_AddItemToObject(root, "portrait_used", pu);
        }
    }

    results = cJSON_CreateArray();
    for (i = 0; i < nres; i++) {
        TsResult* r = &rs[i];
        cJSON* ro = cJSON_CreateObject();
        cJSON* claimsO;
        cJSON* suggO;
        cJSON* ev;
        cJSON_AddStringToObject(ro, "id", r->id);
        cJSON_AddStringToObject(ro, "speaker", r->speaker);
        cJSON_AddStringToObject(ro, "text", r->text);
        cJSON_AddStringToObject(ro, "status", r->status);
        cJSON_AddNumberToObject(ro, "confidence", R2(r->confidence));
        claimsO = cJSON_CreateArray();
        for (j = 0; j < r->n_claims; j++) {
            cJSON* co = ClaimToJson(&r->claims[j]);
            if (co) cJSON_AddItemToArray(claimsO, co);
        }
        cJSON_AddItemToObject(ro, "claims", claimsO);
        suggO = cJSON_CreateArray();
        for (j = 0; j < r->n_sugg; j++) {
            cJSON_AddItemToArray(suggO, cJSON_CreateString(r->sugg[j]));
        }
        cJSON_AddItemToObject(ro, "suggestions", suggO);
        ev = cJSON_CreateObject();
        cJSON_AddNumberToObject(ev, "claim_count", r->n_claims);
        cJSON_AddNumberToObject(ev, "scene_objects", ctx->scene.n_obj);
        cJSON_AddNumberToObject(ev, "scene_anchors", ctx->scene.n_anch);
        cJSON_AddNumberToObject(ev, "scene_rooms", ctx->scene.n_room);
        cJSON_AddItemToObject(ro, "evidence", ev);
        cJSON_AddItemToArray(results, ro);

        total++;
        if (strcmp(r->status, "consistent") == 0) ncons++;
        else if (strcmp(r->status, "questionable") == 0) nques++;
        else if (strcmp(r->status, "contradicted") == 0) ncontra++;
        else nunv++;
    }
    cJSON_AddItemToObject(root, "results", results);

    BuildCrossExam(ctx, rs, nres, xs, &nCross);
    cross = cJSON_CreateArray();
    for (i = 0; i < nCross; i++) {
        cJSON* xo = cJSON_CreateObject();
        cJSON_AddStringToObject(xo, "a", xs[i].a);
        cJSON_AddStringToObject(xo, "b", xs[i].b);
        cJSON_AddStringToObject(xo, "target", xs[i].target);
        cJSON_AddStringToObject(xo, "conflict", xs[i].conflict);
        cJSON_AddStringToObject(xo, "status", xs[i].status);
        cJSON_AddStringToObject(xo, "explanation", xs[i].explanation);
        cJSON_AddItemToArray(cross, xo);
    }
    cJSON_AddItemToObject(root, "cross_exam", cross);

    score = total > 0 ? (int)floor(100.0 * (ncons + 0.5 * nques) / (double)(total > 0 ? total : 1) + 0.5) : 0;
    if (score < 0) score = 0;
    if (score > 100) score = 100;
    summary = cJSON_CreateObject();
    cJSON_AddNumberToObject(summary, "total", total);
    cJSON_AddNumberToObject(summary, "consistent", ncons);
    cJSON_AddNumberToObject(summary, "questionable", nques);
    cJSON_AddNumberToObject(summary, "contradicted", ncontra);
    cJSON_AddNumberToObject(summary, "unverifiable", nunv);
    cJSON_AddNumberToObject(summary, "score", score);
    _snprintf(stext, sizeof(stext),
              "共核验 %d 条证言：一致 %d 条、存疑 %d 条、矛盾 %d 条、无法核验 %d 条，综合可信度 %d 分。",
              total, ncons, nques, ncontra, nunv, score);
    stext[sizeof(stext) - 1] = 0;
    if (nCross > 0) {
        size_t cur = strlen(stext);
        _snprintf(stext + cur, sizeof(stext) - cur, "发现 %d 处证言互核冲突。", nCross);
        stext[sizeof(stext) - 1] = 0;
    }
    cJSON_AddStringToObject(summary, "text", stext);
    cJSON_AddItemToObject(root, "summary", summary);

    clar = cJSON_CreateArray();
    for (i = 0; i < ctx->n_clar; i++) cJSON_AddItemToArray(clar, cJSON_CreateString(ctx->clar[i]));
    cJSON_AddItemToObject(root, "clarifications", clar);

    free(xs);
    return PrintTake(root);
}

/* 核验核心：从 root 读取 observer / testimony / testimonies，逐条核验并输出 JSON */
static char* VerifyWithCtx(TsCtx* ctx, cJSON* root, char* err, int ecap) {
    TsResult* rs = (TsResult*)calloc(TS_MAX_RES, sizeof(TsResult));
    cJSON* tj;
    cJSON* single;
    int nres = 0, i;

    if (!rs) { TsErr(err, ecap, "内存不足"); return NULL; }

    tj = JItem(root, "testimonies");
    single = JItem(root, "testimony");
    if (tj && cJSON_IsArray(tj) && cJSON_GetArraySize(tj) > 0) {
        int n = cJSON_GetArraySize(tj);
        for (i = 0; i < n && nres < TS_MAX_RES; i++) {
            cJSON* t = cJSON_GetArrayItem(tj, i);
            const char* id = "";
            const char* sp = "";
            const char* tx = "";
            char idbuf[48];
            if (!t) continue;
            if (cJSON_IsString(t)) {
                tx = t->valuestring ? t->valuestring : "";
            } else if (cJSON_IsObject(t)) {
                id = JStr(t, "id");
                sp = JStr(t, "speaker");
                tx = JStr(t, "text");
            } else {
                continue;
            }
            if (!tx[0]) continue;
            if (!id[0]) {
                _snprintf(idbuf, sizeof(idbuf), "t%d", i + 1);
                idbuf[sizeof(idbuf) - 1] = 0;
                id = idbuf;
            }
            if (!sp[0]) sp = "证人";
            VerifyTestimony(ctx, root, id, sp, tx, &rs[nres]);
            nres++;
        }
    } else if (single && cJSON_IsString(single) && single->valuestring && single->valuestring[0]) {
        const char* sp = JStr(root, "speaker");
        const char* id = JStr(root, "testimony_id");
        if (!sp[0]) sp = "证人";
        if (!id[0]) id = "t1";
        VerifyTestimony(ctx, root, id, sp, single->valuestring, &rs[nres]);
        nres++;
    }
    if (nres == 0) {
        free(rs);
        TsErr(err, ecap, "缺少证言文本：请提供 testimony 或 testimonies");
        return NULL;
    }
    {
        char* out = BuildResponse(ctx, rs, nres);
        free(rs);
        if (!out) { TsErr(err, ecap, "生成核验响应失败"); return NULL; }
        return out;
    }
}

/* ================= 对外 API ================= */

char* XzTestimonyVerifyScene(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* sceneJ;
    TsCtx* ctx;
    char* out;
    if (err && err_cap > 0) err[0] = 0;
    if (!req_json || !req_json[0]) { TsErr(err, err_cap, "请求体为空"); return NULL; }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        TsErr(err, err_cap, "请求体不是有效 JSON 对象");
        return NULL;
    }
    sceneJ = JItem(root, "scene");
    if (!sceneJ || !cJSON_IsObject(sceneJ)) {
        cJSON_Delete(root);
        TsErr(err, err_cap, "缺少 scene（现场场景数据）");
        return NULL;
    }
    ctx = (TsCtx*)calloc(1, sizeof(TsCtx));
    if (!ctx) { cJSON_Delete(root); TsErr(err, err_cap, "内存不足"); return NULL; }
    SceneFromClientJson(ctx, sceneJ);
    out = VerifyWithCtx(ctx, root, err, err_cap);
    free(ctx);
    cJSON_Delete(root);
    return out;
}

char* XzTestimonyVerify(const char* req_json, char* err, int err_cap) {
    cJSON* root = NULL;
    cJSON* sceneJ;
    TsCtx* ctx;
    char* out;
    int has_scene_obj = 0, scene_objs = 0;

    if (err && err_cap > 0) err[0] = 0;
    if (!req_json || !req_json[0]) { TsErr(err, err_cap, "请求体为空"); return NULL; }
    root = cJSON_Parse(req_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        TsErr(err, err_cap, "请求体不是有效 JSON 对象");
        return NULL;
    }
    ctx = (TsCtx*)calloc(1, sizeof(TsCtx));
    if (!ctx) { cJSON_Delete(root); TsErr(err, err_cap, "内存不足"); return NULL; }

    sceneJ = JItem(root, "scene");
    if (sceneJ && cJSON_IsObject(sceneJ)) {
        cJSON* objs;
        has_scene_obj = 1;
        objs = JItem(sceneJ, "objects");
        if (objs && cJSON_IsArray(objs)) scene_objs = cJSON_GetArraySize(objs);
    }

    if (has_scene_obj && scene_objs > 0) {
        /* 请求显式提供 scene 覆盖 */
        const char* case_id = JStr(root, "case_id");
        const char* world_id = JStr(root, "world_id");
        if (!case_id[0]) case_id = JStr(root, "caseId");
        if (!world_id[0]) world_id = JStr(root, "worldId");
        SceneFromClientJson(ctx, sceneJ);
        if (case_id[0] || world_id[0])
            SceneApplyPortrait(ctx, case_id[0] ? case_id : NULL, 0);
    } else {
        const char* case_id = JStr(root, "case_id");
        const char* world_id = JStr(root, "world_id");
        if (!case_id[0]) case_id = JStr(root, "caseId");
        if (!world_id[0]) world_id = JStr(root, "worldId");
        if (case_id[0] || world_id[0]) {
            char derr[256] = "";
            if (SceneLoadFromDb(ctx, case_id[0] ? case_id : NULL, world_id[0] ? world_id : NULL, derr, sizeof(derr))) {
                /* 已有现场：补充画像中尚未出现的实体；现场对象为空时用画像现场还原图构造 */
                SceneApplyPortrait(ctx, case_id[0] ? case_id : NULL, ctx->scene.n_obj == 0 ? 1 : 0);
            } else {
                /* DB 无现场模型：优先用模拟画像现场还原图构造现场 */
                memset(&ctx->scene, 0, sizeof(ctx->scene));
                CapCopy(ctx->scene.name, sizeof(ctx->scene.name), "案件现场");
                if (SceneApplyPortrait(ctx, case_id[0] ? case_id : NULL, 1) > 0) {
                    /* 已由画像构造现场对象，核验继续 */
                } else if (has_scene_obj) {
                    /* DB 读不到但请求带 scene：照常核验，并说明 */
                    ctx->n_clar = 0;
                    memset(&ctx->scene, 0, sizeof(ctx->scene));
                    SceneFromClientJson(ctx, sceneJ);
                    AddClarF(ctx, "未能从数据库读取现场场景（%s），已使用请求中的 scene 核验", derr[0] ? derr : "无记录");
                } else {
                    char* js = JsonFail(derr[0] ? derr : "未能从数据库读取现场场景");
                    free(ctx);
                    cJSON_Delete(root);
                    return js;
                }
            }
        } else if (has_scene_obj) {
            SceneFromClientJson(ctx, sceneJ);
        } else {
            char* js = JsonFail("缺少现场场景：请提供 scene，或提供 case_id/world_id 以读取已保存的 3D 现场");
            free(ctx);
            cJSON_Delete(root);
            return js;
        }
    }

    out = VerifyWithCtx(ctx, root, err, err_cap);
    free(ctx);
    cJSON_Delete(root);
    return out;
}
