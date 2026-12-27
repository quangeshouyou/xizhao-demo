/* xz_deictic.c - 犀照「指认 + 语义标注」：语音/文字 + 空间指向 → 解析 → 确认落库
 *
 * 动作（由 data_cmds.inc 的 XzDataAction 末尾分发调用 XzDeicticAction，未命中返回 NULL）：
 *   scene.deictic.resolve   语音/文字 + 指向点解析（AI 优先，未配置/失败确定性规则降级；不写库）
 *   scene.deictic.commit    确认后写入 scene_annotations + case_events(哈希链) + 审计
 *   scene.deictic.update    修改已有标注（kind/label/note/evidence_id），写事件与审计
 *   scene.deictic.list      查询案件标注列表
 *
 * 约定：所有返回值均为 malloc 的 UTF-8 JSON 字符串；AI 调用不持有 DbLock。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"

#define DEICTIC_ARR_SZ(a) ((int)(sizeof(a) / sizeof((a)[0])))
#define DEICTIC_NEAR_RADIUS 0.15

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static const char* Txt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static double ColD(sqlite3_stmt* st, int i) { return atof(Txt(st, i)); }
static int FiniteD(double v) { return (v == v) && v > -1e300 && v < 1e300; }
static double Clamp01(double v) { if (v < 0) return 0; if (v > 1) return 1; return v; }
static double Round3(double v) { return floor(v * 1000.0 + 0.5) / 1000.0; }
static int Pct(double v) { return (int)(Clamp01(v) * 100.0 + 0.5); }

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

static char* ClipDup(const char* src, size_t maxBytes) {
    size_t slen, n;
    char* out;
    if (!src) src = "";
    slen = strlen(src);
    n = slen < maxBytes ? slen : maxBytes;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    out = (char*)malloc(n + 1);
    if (!out) return NULL;
    if (n > 0) memcpy(out, src, n);
    out[n] = 0;
    return out;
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
static int JNumStrict(cJSON* o, const char* k, double* out) {
    cJSON* it = JItem(o, k);
    double v;
    if (!it || !out) return 0;
    if (cJSON_IsNumber(it)) {
        v = cJSON_GetNumberValue(it);
        if (!FiniteD(v)) return 0;
        *out = v; return 1;
    }
    if (cJSON_IsString(it) && it->valuestring) {
        const char* s = it->valuestring;
        char* endp = NULL;
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        if (!*s) return 0;
        v = strtod(s, &endp);
        if (endp == s) return 0;
        while (*endp == ' ' || *endp == '\t' || *endp == '\r' || *endp == '\n') endp++;
        if (*endp) return 0;
        if (!FiniteD(v)) return 0;
        *out = v; return 1;
    }
    return 0;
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
    cJSON_AddStringToObject(r, "message", (msg && msg[0]) ? msg : "操作失败");
    return PrintRoot(r);
}

/* ASCII 大小写不敏感子串查找 */
static char LowerA(char c) { if (c >= 'A' && c <= 'Z') return (char)(c + 32); return c; }
static int ContainsI(const char* hay, const char* needle) {
    size_t nl, i;
    const char* p;
    if (!hay || !needle || !needle[0]) return 0;
    nl = strlen(needle);
    for (p = hay; *p; p++) {
        for (i = 0; i < nl && p[i]; i++) {
            if (LowerA(p[i]) != LowerA(needle[i])) break;
        }
        if (i == nl) return 1;
    }
    return 0;
}

/* ================================================================== */
/* 中文标点裁剪                                                        */
/* ================================================================== */

static int IsPunct3(const char* p) {
    static const char* const p3[] = {
        "，", "。", "；", "、", "！", "？", "：", "“", "”", "「", "」", "（", "）", "《", "》"
    };
    int i;
    for (i = 0; i < DEICTIC_ARR_SZ(p3); i++) {
        if (strncmp(p, p3[i], 3) == 0) return 1;
    }
    return 0;
}
static int IsAsciiTrim(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
           c == '"' || c == '\'' || c == ',' || c == '.' || c == ';' ||
           c == '!' || c == '?' || c == ':';
}
static void TrimValue(char* s) {
    size_t off = 0, n;
    if (!s) return;
    while (s[off]) {
        if (IsPunct3(s + off)) { off += 3; continue; }
        if (IsAsciiTrim((unsigned char)s[off])) { off += 1; continue; }
        break;
    }
    if (off) memmove(s, s + off, strlen(s + off) + 1);
    for (;;) {
        n = strlen(s);
        if (!n) break;
        if (n >= 3 && IsPunct3(s + n - 3)) { s[n - 3] = 0; continue; }
        if (IsAsciiTrim((unsigned char)s[n - 1])) { s[n - 1] = 0; continue; }
        break;
    }
}
static const char* FindEarliest(const char* s, const char* const* kws, int n, int* idx) {
    const char* best = NULL;
    int bi = -1, i;
    if (idx) *idx = -1;
    if (!s) return NULL;
    for (i = 0; i < n; i++) {
        const char* p = strstr(s, kws[i]);
        if (p && (!best || p < best)) { best = p; bi = i; }
    }
    if (idx) *idx = bi;
    return best;
}
/* 截断到分隔符（标签抽取）：含 "并/关联/然后" 等连接词 */
static void CutAtDelim(char* s, int withConj) {
    static const char* const d1[] = { "，", "。", "；", "、", "！", "？", "\n", "\r", ",", ";", "!", "?" };
    static const char* const d2[] = { "并且", "并", "同时", "以及", "关联", "然后把", "然后", "备注", "说明" };
    char* best = NULL;
    char* p;
    int i;
    if (!s) return;
    for (i = 0; i < DEICTIC_ARR_SZ(d1); i++) {
        p = strstr(s, d1[i]);
        if (p && (!best || p < best)) best = p;
    }
    if (withConj) {
        for (i = 0; i < DEICTIC_ARR_SZ(d2); i++) {
            p = strstr(s, d2[i]);
            if (p && (!best || p < best)) best = p;
        }
    }
    if (best) *best = 0;
}

/* ================================================================== */
/* 标注类型枚举（与 agent_api.c KindValid 保持一致）与中文映射          */
/* ================================================================== */

static const char* const g_kinds[] = {
    "evidence", "footprint", "tool", "body", "camera", "trace",
    "vehicle", "weapon", "document", "photo", "video", "audio",
    "witness", "measurement", "trajectory", "sensor", "reconstruction",
    "voiceprint", "fingerprint", "dna", "blood", "drug", "money",
    "phone", "computer", "other"
};
static const struct { const char* en; const char* zh; } g_kindzh[] = {
    { "evidence", "证物" }, { "footprint", "足迹" }, { "tool", "工具" }, { "body", "尸体" },
    { "camera", "监控" }, { "trace", "痕迹" }, { "vehicle", "车辆" }, { "weapon", "凶器" },
    { "document", "文书" }, { "photo", "照片" }, { "video", "视频" }, { "audio", "音频" },
    { "witness", "证人" }, { "measurement", "量测" }, { "trajectory", "轨迹" }, { "sensor", "传感器" },
    { "reconstruction", "重建" }, { "voiceprint", "声纹" }, { "fingerprint", "指纹" }, { "dna", "DNA" },
    { "blood", "血迹" }, { "drug", "毒品" }, { "money", "现金" }, { "phone", "手机" },
    { "computer", "电脑" }, { "other", "其他" }
};
/* 中文关键词 → 英文枚举（按优先级排列：先具体后宽泛） */
static const struct { const char* zh; const char* en; } g_zhmap[] = {
    { "血迹", "blood" }, { "血渍", "blood" }, { "滴血", "blood" }, { "血", "blood" },
    { "足迹", "footprint" }, { "脚印", "footprint" }, { "鞋印", "footprint" },
    { "指纹", "fingerprint" }, { "掌纹", "fingerprint" },
    { "痕迹", "trace" }, { "微量", "trace" }, { "纤维", "trace" },
    { "刀具", "weapon" }, { "凶器", "weapon" }, { "匕首", "weapon" }, { "刀刃", "weapon" }, { "刀", "weapon" },
    { "监控", "camera" }, { "摄像头", "camera" }, { "摄像", "camera" }, { "探头", "camera" }, { "相机", "camera" },
    { "文书", "document" }, { "文件", "document" }, { "纸张", "document" },
    { "尸体", "body" }, { "遗体", "body" },
    { "车辆", "vehicle" }, { "汽车", "vehicle" }, { "车身", "vehicle" },
    { "照片", "photo" }, { "图片", "photo" },
    { "视频", "video" }, { "录像", "video" },
    { "音频", "audio" }, { "录音", "audio" },
    { "证人", "witness" },
    { "量测", "measurement" }, { "测量", "measurement" }, { "尺寸", "measurement" },
    { "轨迹", "trajectory" },
    { "传感器", "sensor" },
    { "重建", "reconstruction" },
    { "声纹", "voiceprint" },
    { "dna", "dna" }, { "检材", "dna" },
    { "毒品", "drug" }, { "现金", "money" }, { "钞票", "money" },
    { "手机", "phone" }, { "电脑", "computer" }, { "计算机", "computer" },
    { "工具", "tool" }, { "器具", "tool" },
    { "物证", "evidence" }, { "证物", "evidence" }, { "证据", "evidence" },
    { "其他", "other" }, { "其它", "other" }
};

static int KindValid(const char* k) {
    int i;
    if (!k || !k[0]) return 0;
    for (i = 0; i < DEICTIC_ARR_SZ(g_kinds); i++) {
        if (_stricmp(k, g_kinds[i]) == 0) return 1;
    }
    return 0;
}
static void CopyLower(char* out, int cap, const char* in) {
    int i = 0;
    if (!out || cap <= 0) return;
    if (!in) { out[0] = 0; return; }
    for (; in[i] && i < cap - 1; i++) out[i] = LowerA(in[i]);
    out[i] = 0;
}
static const char* KindZh(const char* en) {
    int i;
    char lo[24];
    if (!en || !en[0]) return "标注";
    CopyLower(lo, sizeof lo, en);
    for (i = 0; i < DEICTIC_ARR_SZ(g_kindzh); i++) {
        if (strcmp(g_kindzh[i].en, lo) == 0) return g_kindzh[i].zh;
    }
    return "标注";
}
/* exact=1 精确匹配中文类型词；exact=0 子串匹配（按优先级） */
static const char* MapKindZh(const char* s, int exact) {
    int i;
    if (!s || !s[0]) return NULL;
    for (i = 0; i < DEICTIC_ARR_SZ(g_zhmap); i++) {
        if (exact) {
            if (strcmp(s, g_zhmap[i].zh) == 0) return g_zhmap[i].en;
        } else {
            if (ContainsI(s, g_zhmap[i].zh)) return g_zhmap[i].en;
        }
    }
    return NULL;
}
/* 把任意输入（英文枚举/中文类型词）规范到英文枚举；成功返回 1 */
static int MapKindInput(const char* s, char* out, int cap) {
    char tmp[160];
    const char* en;
    if (!s || !s[0]) return 0;
    ClipUtf8(tmp, sizeof tmp, s, 96);
    TrimValue(tmp);
    if (!tmp[0]) return 0;
    if (KindValid(tmp)) { CopyLower(out, cap, tmp); return 1; }
    en = MapKindZh(tmp, 1);
    if (!en) en = MapKindZh(tmp, 0);
    if (en) { CopyS(out, (size_t)cap, en); return 1; }
    return 0;
}
/* 文本是否恰好是一个类型词（中文或英文） */
static int IsPureKindText(const char* s) {
    char tmp[160];
    if (!s || !s[0]) return 0;
    ClipUtf8(tmp, sizeof tmp, s, 96);
    TrimValue(tmp);
    if (!tmp[0]) return 0;
    if (KindValid(tmp)) return 1;
    return MapKindZh(tmp, 1) != NULL;
}

/* ================================================================== */
/* 持久化表兜底（与 agent_api.c 完全一致的列结构）                     */
/* ================================================================== */

static volatile LONG g_deictic_ddl = 0;
static void EnsureTables(void) {
    if (!g_db) return;
    if (InterlockedCompareExchange(&g_deictic_ddl, 1, 0) != 0) return;
    DbRun("CREATE TABLE IF NOT EXISTS scene_annotations("
          "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, "
          "x REAL, y REAL, z REAL, note TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_ann_case ON scene_annotations(case_id)", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN media_url TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN media_type TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN thumbnail_url TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN observed_at TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN source TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN status TEXT", NULL, 0);
    DbRun("ALTER TABLE scene_annotations ADD COLUMN metadata TEXT", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_events("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, "
          "detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
}

static char* ResolveCaseId(const char* case_in) {
    char* r;
    if (!case_in || !case_in[0]) return NULL;
    {
        const char* ps[1] = { case_in };
        r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", ps, 1);
        if (r && r[0]) return r;
        free(r);
        r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", ps, 1);
        if (r && r[0]) return r;
        free(r);
    }
    return NULL;
}

/* 案件时间线哈希链追加（与 data_cmds.inc DCaseEvent / xz_innov_correct.c 同算法） */
static int AppendCaseEventLocked(const char* case_id, const char* actor, const char* kind,
                                 const char* detail, const char* at) {
    char* prev;
    char canon[2048], h[65];
    const char* ps[7];
    int ok;
    if (!case_id || !case_id[0] || !g_db) return 0;
    {
        const char* ps0[1] = { case_id };
        prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", ps0, 1);
    }
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id,
              kind ? kind : "", detail ? detail : "", at ? at : "");
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    ps[0] = case_id;
    ps[1] = (actor && actor[0]) ? actor : "admin";
    ps[2] = kind ? kind : "";
    ps[3] = detail ? detail : "";
    ps[4] = at ? at : "";
    ps[5] = prev;
    ps[6] = h;
    ok = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
    return ok;
}

/* ================================================================== */
/* 上下文结构：指向点 / 标注 / 物证 / 意图提案                          */
/* ================================================================== */

typedef struct { double x, y, z; int ok; } PtNorm;

typedef struct {
    char id[80], kind[24], label[160], note[520], evidence_id[80];
    double x, y, z, dist;
    int present;
} AnnInfo;

typedef struct { char id[80], code[64], type[40], desc[240]; } EvRow;

typedef struct {
    char intent[16];      /* mark / update / select / unknown */
    char kind[24];
    char label[160];
    char note[520];
    char evidence_id[80];
    char evidence_label[260];
    double confidence;
    char reply[512];
    int reply_ai;
    int target_idx;       /* update/select 命中的 nearby 下标（-1 未命中） */
    int target_sel;       /* 1 = 命中 selected */
} Proposal;

/* 解析坐标：支持 point.{x,y,z} / point.norm.{x,y,z} / 顶层 x,y,z；
 * space=world/model 且提供 dims 时按 sceneToAnnNorm 互逆换算；strict=1 拒绝超出 0~1 的归一化坐标，strict=0 夹紧 */
static int ParsePoint(cJSON* args, cJSON* prop, int strict, PtNorm* out, char* err, int ecap) {
    cJSON* pt = JItem(args, "point");
    cJSON* norm;
    const char* space;
    const char* got = "point";
    double x = 0, y = 0, z = 0;
    if (err && ecap > 0) err[0] = 0;
    if (!out) return 0;
    out->ok = 0;
    if (!pt || !cJSON_IsObject(pt)) {
        pt = prop ? JItem(prop, "point") : NULL;
        got = "proposal.point";
    }
    if (pt && cJSON_IsObject(pt)) {
        norm = JItem(pt, "norm");
        if (norm && cJSON_IsObject(norm) && JNumStrict(norm, "x", &x) && JNumStrict(norm, "y", &y) && JNumStrict(norm, "z", &z)) {
            /* ok */
        } else if (!(JNumStrict(pt, "x", &x) && JNumStrict(pt, "y", &y) && JNumStrict(pt, "z", &z))) {
            CopyS(err, (size_t)(ecap > 0 ? ecap : 0), "坐标格式错误，需要 point:{x,y,z} 或 point:{norm:{x,y,z}}");
            return 0;
        }
    } else {
        if (!(JNumStrict(args, "x", &x) && JNumStrict(args, "y", &y) && JNumStrict(args, "z", &z))) {
            CopyS(err, (size_t)(ecap > 0 ? ecap : 0), "缺少指认位置坐标（point）");
            return 0;
        }
        pt = args;
        got = "args";
    }
    if (!FiniteD(x) || !FiniteD(y) || !FiniteD(z)) {
        CopyS(err, (size_t)(ecap > 0 ? ecap : 0), "坐标数值无效");
        return 0;
    }
    space = JStrP(args, "space");
    if (!space[0] && pt && cJSON_IsObject(pt)) space = JStrP(pt, "space");
    if (!space[0]) space = JStrP(args, "coord_space");
    if (space[0] && (_stricmp(space, "world") == 0 || _stricmp(space, "model") == 0)) {
        double dx = 0, dy = 0, dz = 0;
        cJSON* dims = JItem(args, "dims");
        if (!dims && pt) dims = JItem(pt, "dims");
        if (dims && JNumStrict(dims, "x", &dx) && JNumStrict(dims, "y", &dy) && JNumStrict(dims, "z", &dz) &&
            dx > 1e-9 && dy > 1e-9 && dz > 1e-9) {
            x = x / dx + 0.5;
            y = 0.5 - y / dy;
            z = z / dz + 0.5;
        }
    }
    if (strict) {
        if (x < -0.1 || x > 1.1 || y < -0.1 || y > 1.1 || z < -0.1 || z > 1.1) {
            CopyS(err, (size_t)(ecap > 0 ? ecap : 0), "坐标需为 0~1 归一化坐标（超出范围）");
            return 0;
        }
    }
    out->x = Clamp01(x); out->y = Clamp01(y); out->z = Clamp01(z);
    out->ok = 1;
    (void)got;
    return 1;
}

static void ParseSelectedJson(cJSON* args, AnnInfo* sel) {
    cJSON* s = JItem(args, "selected");
    double x, y, z;
    memset(sel, 0, sizeof *sel);
    if (!s || !cJSON_IsObject(s)) return;
    sel->present = 1;
    ClipUtf8(sel->id, sizeof sel->id, JStrP(s, "id"), 72);
    ClipUtf8(sel->kind, sizeof sel->kind, JStrP(s, "kind"), 23);
    ClipUtf8(sel->label, sizeof sel->label, JStrP(s, "label"), 120);
    ClipUtf8(sel->note, sizeof sel->note, JStrP(s, "note"), 480);
    ClipUtf8(sel->evidence_id, sizeof sel->evidence_id, JStrP(s, "evidence_id"), 72);
    if (JNumStrict(s, "x", &x) && JNumStrict(s, "y", &y) && JNumStrict(s, "z", &z)) {
        sel->x = Clamp01(x); sel->y = Clamp01(y); sel->z = Clamp01(z);
    }
}

/* 查询单条标注（调用方已持锁）
 * 查询单条标注（调用方已持锁） */
static int QueryAnnByIdLocked(const char* cid, const char* id, AnnInfo* out) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (!g_db || !cid || !id || !id[0]) return 0;
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),"
            "COALESCE(evidence_id,''),COALESCE(x,0),COALESCE(y,0),COALESCE(z,0) "
            "FROM scene_annotations WHERE id=? AND case_id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            out->present = 1;
            CopyS(out->id, sizeof out->id, Txt(st, 0));
            CopyS(out->kind, sizeof out->kind, Txt(st, 2));
            ClipUtf8(out->label, sizeof out->label, Txt(st, 3), 120);
            ClipUtf8(out->note, sizeof out->note, Txt(st, 4), 480);
            CopyS(out->evidence_id, sizeof out->evidence_id, Txt(st, 5));
            out->x = Clamp01(ColD(st, 6)); out->y = Clamp01(ColD(st, 7)); out->z = Clamp01(ColD(st, 8));
            found = 1;
        }
        S.finalize(st);
    }
    return found;
}

static int QueryEvidenceLocked(const char* cid, EvRow* rows, int maxn) {
    sqlite3_stmt* st = NULL;
    int n = 0;
    if (!g_db || maxn <= 0) return 0;
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(code,''),COALESCE(type,''),COALESCE(description,'') "
            "FROM evidence WHERE case_id=? ORDER BY collected_at DESC LIMIT 40", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && n < maxn) {
            memset(&rows[n], 0, sizeof rows[n]);
            CopyS(rows[n].id, sizeof rows[n].id, Txt(st, 0));
            CopyS(rows[n].code, sizeof rows[n].code, Txt(st, 1));
            CopyS(rows[n].type, sizeof rows[n].type, Txt(st, 2));
            ClipUtf8(rows[n].desc, sizeof rows[n].desc, Txt(st, 3), 180);
            n++;
        }
        S.finalize(st);
    }
    return n;
}

static int QueryNearbyLocked(const char* cid, double px, double py, double pz,
                             AnnInfo* rows, int maxn, int* total_out) {
    sqlite3_stmt* st = NULL;
    int n = 0, total = 0;
    if (total_out) *total_out = 0;
    if (!g_db || maxn <= 0) return 0;
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(evidence_id,''),"
            "COALESCE(x,0),COALESCE(y,0),COALESCE(z,0) "
            "FROM scene_annotations WHERE case_id=? ORDER BY created_at DESC LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            double x = ColD(st, 5), y = ColD(st, 6), z = ColD(st, 7);
            double dx = x - px, dy = y - py, dz = z - pz;
            double dist = sqrt(dx * dx + dy * dy + dz * dz);
            AnnInfo ai;
            int slot = -1, i;
            if (!FiniteD(dist) || dist > DEICTIC_NEAR_RADIUS) continue;
            total++;
            memset(&ai, 0, sizeof ai);
            ai.present = 1;
            CopyS(ai.id, sizeof ai.id, Txt(st, 0));
            CopyS(ai.kind, sizeof ai.kind, Txt(st, 1));
            ClipUtf8(ai.label, sizeof ai.label, Txt(st, 2), 120);
            ClipUtf8(ai.note, sizeof ai.note, Txt(st, 3), 480);
            CopyS(ai.evidence_id, sizeof ai.evidence_id, Txt(st, 4));
            ai.x = Clamp01(x); ai.y = Clamp01(y); ai.z = Clamp01(z);
            ai.dist = dist;
            if (n < maxn) {
                rows[n++] = ai;
            } else {
                double worst = -1;
                for (i = 0; i < n; i++) {
                    if (rows[i].dist > worst) { worst = rows[i].dist; slot = i; }
                }
                if (slot >= 0 && dist < worst) rows[slot] = ai;
            }
        }
        S.finalize(st);
    }
    /* 按距离升序（简单冒泡） */
    {
        int i, j;
        for (i = 0; i < n; i++) {
            for (j = i + 1; j < n; j++) {
                if (rows[j].dist < rows[i].dist) {
                    AnnInfo t = rows[i]; rows[i] = rows[j]; rows[j] = t;
                }
            }
        }
    }
    if (total_out) *total_out = total;
    return n;
}

/* ================================================================== */
/* 规则解析（无 AI / AI 失败时的确定性降级）                            */
/* ================================================================== */

static void RuleParse(const char* utt, const AnnInfo* sel, const AnnInfo* nrs, int nearN,
                      const EvRow* evs, int evN, Proposal* P) {
    char text[640];
    char kind[24] = "";
    char label[160] = "";
    char note[520] = "";
    char evid[80] = "";
    double conf = 0;
    const AnnInfo* target = NULL;
    int target_sel = 0, target_idx = -1;
    int i;
    memset(P, 0, sizeof *P);
    CopyS(P->intent, sizeof P->intent, "unknown");
    P->target_idx = -1;
    if (sel && sel->present) { target = sel; target_sel = 1; }
    else if (nrs && nearN > 0) { target = &nrs[0]; target_idx = 0; }
    ClipUtf8(text, sizeof text, utt ? utt : "", 600);
    TrimValue(text);
    if (!text[0]) return;

    /* 1) 类型关键词 */
    {
        const char* en = MapKindZh(text, 0);
        if (en) CopyS(kind, sizeof kind, en);
    }
    /* 2) 证据编号匹配（EV-0001 / 证据 id） */
    for (i = 0; i < evN; i++) {
        if ((evs[i].code[0] && ContainsI(text, evs[i].code)) ||
            (evs[i].id[0] && strlen(evs[i].id) >= 6 && ContainsI(text, evs[i].id))) {
            CopyS(evid, sizeof evid, evs[i].id);
            break;
        }
    }

    /* 3) update 意图：改成/改为/改名为/标签是/备注是… */
    {
        static const char* const ukws[] = {
            "标签是", "标签为", "改名为", "改名成", "重命名为", "重命名", "改成", "改为",
            "修改为", "修改成", "更新为", "更换为", "备注是", "备注为", "备注改为", "备注改成",
            "备注：", "备注:", "说明是", "说明：", "说明:", "改一下"
        };
        int ki = -1;
        const char* pos = FindEarliest(text, ukws, DEICTIC_ARR_SZ(ukws), &ki);
        if (pos && ki >= 0) {
            char val[700];
            int is_note = (strstr(ukws[ki], "备注") != NULL || strstr(ukws[ki], "说明") != NULL);
            CopyS(val, sizeof val, pos + strlen(ukws[ki]));
            if (is_note) {
                TrimValue(val);
            } else {
                CutAtDelim(val, 1);
                TrimValue(val);
            }
            if (val[0]) {
                if (is_note) {
                    /* 只有“备注是…”且没有标记类动词时才视为修改已有标注；否则作为新建标注的备注 */
                    int has_mark_kw = (strstr(text, "标记") != NULL || strstr(text, "标注") != NULL ||
                                       strstr(text, "标成") != NULL || strstr(text, "标为") != NULL ||
                                       strstr(text, "记录为") != NULL || strstr(text, "记为") != NULL ||
                                       strstr(text, "创建") != NULL || strstr(text, "添加") != NULL);
                    ClipUtf8(note, sizeof note, val, 480);
                    if (target && !has_mark_kw) {
                        CopyS(P->intent, sizeof P->intent, "update");
                        CopyS(P->kind, sizeof P->kind, kind);
                        CopyS(P->note, sizeof P->note, note);
                        CopyS(P->evidence_id, sizeof P->evidence_id, evid);
                        P->confidence = 0.72;
                        P->target_sel = target_sel; P->target_idx = target_idx;
                        return;
                    }
                } else if (IsPureKindText(val)) {
                    char en[24];
                    if (MapKindInput(val, en, sizeof en)) CopyS(kind, sizeof kind, en);
                    if (target) {
                        int same = (strcmp(kind, target->kind) == 0);
                        CopyS(P->intent, sizeof P->intent, "update");
                        CopyS(P->kind, sizeof P->kind, kind);
                        if (!same && kind[0]) CopyS(P->label, sizeof P->label, KindZh(kind));
                        CopyS(P->evidence_id, sizeof P->evidence_id, evid);
                        P->confidence = 0.76;
                        P->target_sel = target_sel; P->target_idx = target_idx;
                        return;
                    }
                    if (!kind[0]) CopyS(kind, sizeof kind, "evidence");
                    CopyS(P->intent, sizeof P->intent, "mark");
                    CopyS(P->kind, sizeof P->kind, kind);
                    CopyS(P->evidence_id, sizeof P->evidence_id, evid);
                    P->confidence = 0.68;
                    return;
                } else {
                    ClipUtf8(label, sizeof label, val, 120);
                    if (target) {
                        CopyS(P->intent, sizeof P->intent, "update");
                        CopyS(P->kind, sizeof P->kind, target->kind);
                        CopyS(P->label, sizeof P->label, label);
                        CopyS(P->evidence_id, sizeof P->evidence_id, evid);
                        P->confidence = 0.72;
                        P->target_sel = target_sel; P->target_idx = target_idx;
                        return;
                    }
                    if (!kind[0]) CopyS(kind, sizeof kind, "evidence");
                    CopyS(P->intent, sizeof P->intent, "mark");
                    CopyS(P->kind, sizeof P->kind, kind);
                    CopyS(P->label, sizeof P->label, label);
                    CopyS(P->evidence_id, sizeof P->evidence_id, evid);
                    P->confidence = 0.64;
                    return;
                }
            }
        }
    }

    /* 4) select 意图（无类型词、无标记词、有目标标注时） */
    {
        static const char* const skws[] = { "选中", "选择", "选它", "选这个", "选那个", "点选" };
        static const char* const mkws[] = { "标记", "标成", "标为", "标一下", "记录", "记为", "设为", "创建", "添加", "打点", "圈出", "注明", "这是", "这里是" };
        int si = -1, mi = -1;
        FindEarliest(text, skws, DEICTIC_ARR_SZ(skws), &si);
        FindEarliest(text, mkws, DEICTIC_ARR_SZ(mkws), &mi);
        if (si >= 0 && mi < 0 && !kind[0] && target) {
            CopyS(P->intent, sizeof P->intent, "select");
            CopyS(P->kind, sizeof P->kind, target->kind);
            CopyS(P->label, sizeof P->label, target->label);
            P->confidence = 0.7;
            P->target_sel = target_sel; P->target_idx = target_idx;
            return;
        }
    }

    /* 5) mark 意图：标签/备注抽取 */
    {
        static const char* const lkws[] = {
            "标记为", "标记成", "标注为", "标注成", "标成为", "标为", "标成", "记录为", "记为",
            "名称是", "名称为", "叫做", "这是", "这个是", "这里是"
        };
        static const char* const nkws[] = { "备注是", "备注为", "备注：", "备注:", "说明是", "说明：", "说明:", "注明" };
        int ki = -1;
        const char* pos = FindEarliest(text, lkws, DEICTIC_ARR_SZ(lkws), &ki);
        if (pos && ki >= 0) {
            char val[700];
            CopyS(val, sizeof val, pos + strlen(lkws[ki]));
            CutAtDelim(val, 1);
            TrimValue(val);
            if (val[0]) {
                if (IsPureKindText(val)) {
                    if (!kind[0]) {
                        char en[24];
                        if (MapKindInput(val, en, sizeof en)) CopyS(kind, sizeof kind, en);
                    }
                    if (conf < 0.7) conf = 0.76;
                } else {
                    ClipUtf8(label, sizeof label, val, 120);
                    if (conf < 0.6) conf = 0.66;
                }
            }
        }
        {
            int ni = -1;
            const char* npos = FindEarliest(text, nkws, DEICTIC_ARR_SZ(nkws), &ni);
            if (npos && ni >= 0) {
                char nval[700];
                CopyS(nval, sizeof nval, npos + strlen(nkws[ni]));
                TrimValue(nval);
                if (nval[0]) ClipUtf8(note, sizeof note, nval, 480);
            }
        }
    }

    /* 6) mark 触发判定 */
    {
        static const char* const mkws[] = {
            "标记", "标注", "标成", "标为", "标一下", "记录", "记为", "设为", "创建", "添加",
            "打点", "圈出", "注明", "这里", "这个位置", "我指的", "指的", "刚才那里", "这个点",
            "这是", "这个是", "这里是", "位置"
        };
        int mi = -1;
        FindEarliest(text, mkws, DEICTIC_ARR_SZ(mkws), &mi);
        if (kind[0] || label[0] || note[0] || mi >= 0) {
            if (!kind[0]) CopyS(kind, sizeof kind, "evidence");
            CopyS(P->intent, sizeof P->intent, "mark");
            CopyS(P->kind, sizeof P->kind, kind);
            CopyS(P->label, sizeof P->label, label);
            CopyS(P->note, sizeof P->note, note);
            CopyS(P->evidence_id, sizeof P->evidence_id, evid);
            if (!P->label[0] && P->evidence_id[0]) {
                for (i = 0; i < evN; i++) {
                    if (strcmp(evs[i].id, P->evidence_id) == 0) {
                        char lb[260];
                        if (evs[i].code[0] && evs[i].desc[0]) _snprintf(lb, sizeof lb, "%s %s", evs[i].code, evs[i].desc);
                        else if (evs[i].code[0]) CopyS(lb, sizeof lb, evs[i].code);
                        else CopyS(lb, sizeof lb, evs[i].desc);
                        lb[sizeof(lb) - 1] = 0;
                        ClipUtf8(P->label, sizeof P->label, lb, 120);
                        break;
                    }
                }
            }
            P->confidence = conf > 0.3 ? conf : (mi >= 0 ? 0.66 : 0.55);
            return;
        }
    }
}

/* ================================================================== */
/* AI 解析（角色 extract；失败/未配置回落到规则）                       */
/* ================================================================== */

static const char* g_deictic_ai_sys =
    "你是“犀照”现场三维场景的语义指认解析器。用户会在三维现场中指着某个位置说话或输入文字，"
    "请解析其意图，并只输出严格紧凑 JSON（不要 markdown、不要解释、不要多余文本）。\n"
    "输出字段：intent（只能是 mark|update|select|unknown）、kind、label、note、evidence_id、confidence、reply。\n"
    "kind 只能是以下英文枚举之一：evidence,footprint,tool,body,camera,trace,vehicle,weapon,document,photo,"
    "video,audio,witness,measurement,trajectory,sensor,reconstruction,voiceprint,fingerprint,dna,blood,drug,"
    "money,phone,computer,other。中文映射：证物/物证/证据→evidence，血迹→blood，足迹/脚印→footprint，"
    "痕迹→trace，刀具/凶器→weapon，指纹→fingerprint，监控/摄像头→camera，文书→document，其他→other；"
    "无法判断时用 evidence。\n"
    "label 是简短中文标签（不超过20字）；用户明确给出名称时使用，未说明则留空字符串。\n"
    "note 是备注（没有则空字符串）。\n"
    "evidence_id：只有用户话语提到物证编号（如 EV-0001）或证据名称且能在输入的 evidence 列表中匹配时，"
    "填对应证据的 id，否则留空字符串。\n"
    "confidence：0~1 的数字。\n"
    "reply：一句面向用户的中文确认语或提示，例如“将在你指的位置（X 52%、高度 46%、Z 48%）标记为【证物·血迹】，是否确认？”。\n"
    "判定规则：用户说“这里/这个位置/我指的这里/刚才那里/它/这个/那个”等指代时指向输入 point；"
    "“标记为/标成/记为/标为/标注”是 mark；“改成/改为/改名为/标签是/备注是/重命名”是 update（修改已有或选中的标注）；"
    "只说“选择/选中它”是 select；完全无法理解时 intent=unknown。";

typedef struct {
    int valid;
    char intent[16];
    char kind[24];
    char label[160];
    char note[520];
    char evidence_id[80];
    double confidence;
    int conf_valid;
    char reply[400];
} AiRes;

/* 宽容 JSON 解析：去围栏/前后杂文本 */
static cJSON* ParseLooseJson(const char* s) {
    const char* p;
    const char* b;
    const char* e;
    char* buf;
    size_t n;
    cJSON* root;
    if (!s) return NULL;
    p = s;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) p += 3;
    root = cJSON_Parse(p);
    if (root) return root;
    b = strchr(p, '{');
    e = strrchr(p, '}');
    if (!b || !e || e <= b) return NULL;
    n = (size_t)(e - b + 1);
    buf = (char*)malloc(n + 1);
    if (!buf) return NULL;
    memcpy(buf, b, n);
    buf[n] = 0;
    root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static void NormalizeIntent(const char* in, char* out, int cap) {
    char lo[32];
    CopyLower(lo, sizeof lo, in ? in : "");
    if (!lo[0]) { out[0] = 0; return; }
    if (strcmp(lo, "mark") == 0 || strcmp(lo, "annotate") == 0 || strcmp(lo, "add") == 0 ||
        strcmp(lo, "create") == 0 || strcmp(lo, "tag") == 0) CopyS(out, (size_t)cap, "mark");
    else if (strcmp(lo, "update") == 0 || strcmp(lo, "modify") == 0 || strcmp(lo, "edit") == 0 ||
             strcmp(lo, "rename") == 0 || strcmp(lo, "change") == 0) CopyS(out, (size_t)cap, "update");
    else if (strcmp(lo, "select") == 0 || strcmp(lo, "choose") == 0 || strcmp(lo, "pick") == 0)
        CopyS(out, (size_t)cap, "select");
    else if (strcmp(lo, "unknown") == 0 || strcmp(lo, "none") == 0 || strcmp(lo, "unclear") == 0 ||
             strcmp(lo, "other") == 0) CopyS(out, (size_t)cap, "unknown");
    else out[0] = 0;
}

static int MatchEvidence(const EvRow* evs, int evN, const char* s, char* out_id, int cap) {
    int i;
    char tmp[128];
    if (!s || !s[0]) return 0;
    ClipUtf8(tmp, sizeof tmp, s, 96);
    TrimValue(tmp);
    if (!tmp[0]) return 0;
    for (i = 0; i < evN; i++) {
        if ((evs[i].id[0] && (strcmp(tmp, evs[i].id) == 0 || ContainsI(tmp, evs[i].id))) ||
            (evs[i].code[0] && (ContainsI(tmp, evs[i].code) || ContainsI(s, evs[i].code)))) {
            CopyS(out_id, (size_t)cap, evs[i].id);
            return 1;
        }
    }
    return 0;
}

static int AiParseResult(const char* outbuf, const EvRow* evs, int evN, AiRes* r) {
    cJSON* root;
    const char* v;
    memset(r, 0, sizeof *r);
    root = ParseLooseJson(outbuf);
    if (!root || !cJSON_IsObject(root)) { if (root) cJSON_Delete(root); return 0; }
    NormalizeIntent(JStrP(root, "intent"), r->intent, sizeof r->intent);
    if (!r->intent[0]) { cJSON_Delete(root); return 0; }
    v = JStrP(root, "kind");
    if (v && v[0]) {
        char k[24];
        if (MapKindInput(v, k, sizeof k)) CopyS(r->kind, sizeof r->kind, k);
    }
    v = JStrP(root, "label");
    if (v && v[0]) {
        char tmp[200];
        ClipUtf8(tmp, sizeof tmp, v, 120);
        TrimValue(tmp);
        CopyS(r->label, sizeof r->label, tmp);
    }
    v = JStrP(root, "note");
    if (v && v[0]) {
        char tmp[600];
        ClipUtf8(tmp, sizeof tmp, v, 480);
        TrimValue(tmp);
        CopyS(r->note, sizeof r->note, tmp);
    }
    v = JStrP(root, "evidence_id");
    if (v && v[0]) MatchEvidence(evs, evN, v, r->evidence_id, sizeof r->evidence_id);
    {
        double cv;
        if (JNumStrict(root, "confidence", &cv)) {
            if (cv < 0) cv = 0;
            if (cv > 1) cv = 1;
            r->confidence = cv;
            r->conf_valid = 1;
        }
    }
    v = JStrP(root, "reply");
    if (v && v[0]) {
        char tmp[480];
        ClipUtf8(tmp, sizeof tmp, v, 380);
        TrimValue(tmp);
        CopyS(r->reply, sizeof r->reply, tmp);
    }
    cJSON_Delete(root);
    r->valid = 1;
    return 1;
}

/* 构造送入 AI 的用户上下文 JSON（malloc 字符串） */
static char* BuildAiUserPrompt(const char* cid, const char* case_no, const char* case_title,
                               const char* utt, const PtNorm* pt, const AnnInfo* sel,
                               const AnnInfo* nrs, int nearN, const EvRow* evs, int evN,
                               const char* modality) {
    cJSON* o = cJSON_CreateObject();
    cJSON* co;
    cJSON* pj;
    cJSON* arr;
    char* js;
    int i;
    if (!o) return NULL;
    co = cJSON_CreateObject();
    cJSON_AddStringToObject(co, "id", cid ? cid : "");
    cJSON_AddStringToObject(co, "case_no", case_no ? case_no : "");
    cJSON_AddStringToObject(co, "title", case_title ? case_title : "");
    cJSON_AddItemToObject(o, "case", co);
    cJSON_AddStringToObject(o, "utterance", utt ? utt : "");
    pj = cJSON_CreateObject();
    cJSON_AddNumberToObject(pj, "x", Round3(pt->x));
    cJSON_AddNumberToObject(pj, "y", Round3(pt->y));
    cJSON_AddNumberToObject(pj, "z", Round3(pt->z));
    cJSON_AddNumberToObject(pj, "x_percent", Pct(pt->x));
    cJSON_AddNumberToObject(pj, "height_percent", Pct(pt->y));
    cJSON_AddNumberToObject(pj, "z_percent", Pct(pt->z));
    cJSON_AddItemToObject(o, "point", pj);
    cJSON_AddStringToObject(o, "modality", modality ? modality : "");
    if (sel && sel->present) {
        cJSON* so = cJSON_CreateObject();
        cJSON_AddStringToObject(so, "id", sel->id);
        cJSON_AddStringToObject(so, "kind", sel->kind);
        cJSON_AddStringToObject(so, "label", sel->label);
        cJSON_AddStringToObject(so, "note", sel->note);
        cJSON_AddStringToObject(so, "evidence_id", sel->evidence_id);
        cJSON_AddNumberToObject(so, "x", Round3(sel->x));
        cJSON_AddNumberToObject(so, "y", Round3(sel->y));
        cJSON_AddNumberToObject(so, "z", Round3(sel->z));
        cJSON_AddItemToObject(o, "selected", so);
    } else {
        cJSON_AddNullToObject(o, "selected");
    }
    arr = cJSON_CreateArray();
    for (i = 0; i < nearN; i++) {
        cJSON* n = cJSON_CreateObject();
        cJSON_AddStringToObject(n, "id", nrs[i].id);
        cJSON_AddStringToObject(n, "kind", nrs[i].kind);
        cJSON_AddStringToObject(n, "label", nrs[i].label);
        cJSON_AddStringToObject(n, "note", nrs[i].note);
        cJSON_AddStringToObject(n, "evidence_id", nrs[i].evidence_id);
        cJSON_AddNumberToObject(n, "x", Round3(nrs[i].x));
        cJSON_AddNumberToObject(n, "y", Round3(nrs[i].y));
        cJSON_AddNumberToObject(n, "z", Round3(nrs[i].z));
        cJSON_AddNumberToObject(n, "distance", Round3(nrs[i].dist));
        cJSON_AddItemToArray(arr, n);
    }
    cJSON_AddItemToObject(o, "nearby", arr);
    arr = cJSON_CreateArray();
    for (i = 0; i < evN; i++) {
        cJSON* e = cJSON_CreateObject();
        cJSON_AddStringToObject(e, "id", evs[i].id);
        cJSON_AddStringToObject(e, "code", evs[i].code);
        cJSON_AddStringToObject(e, "type", evs[i].type);
        cJSON_AddStringToObject(e, "description", evs[i].desc);
        cJSON_AddItemToArray(arr, e);
    }
    cJSON_AddItemToObject(o, "evidence", arr);
    js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return js;
}

/* ================================================================== */
/* 提案收尾：默认值 / 目标解析 / 回复确认句                             */
/* ================================================================== */

static void BuildReply(const Proposal* P, const AnnInfo* target, double x, double y, double z, char* out, int cap) {
    char kindzh[40];
    char newdisp[260];
    const char* k = P->kind[0] ? P->kind : (target && target->kind[0] ? target->kind : "evidence");
    CopyS(kindzh, sizeof kindzh, KindZh(k));
    if (strcmp(P->intent, "mark") == 0) {
        if (P->label[0]) _snprintf(newdisp, sizeof newdisp, "%s·%s", kindzh, P->label);
        else CopyS(newdisp, sizeof newdisp, kindzh);
        newdisp[sizeof(newdisp) - 1] = 0;
        if (P->evidence_id[0] && P->evidence_label[0]) {
            _snprintf(out, cap, "将在你指的位置（X %d%%、高度 %d%%、Z %d%%）标记为【%s】，关联物证 %s，是否确认？",
                      Pct(x), Pct(y), Pct(z), newdisp, P->evidence_label);
        } else {
            _snprintf(out, cap, "将在你指的位置（X %d%%、高度 %d%%、Z %d%%）标记为【%s】，是否确认？",
                      Pct(x), Pct(y), Pct(z), newdisp);
        }
        out[cap - 1] = 0;
    } else if (strcmp(P->intent, "update") == 0) {
        char olddisp[200];
        if (target) {
            if (target->label[0]) CopyS(olddisp, sizeof olddisp, target->label);
            else CopyS(olddisp, sizeof olddisp, KindZh(target->kind));
        } else CopyS(olddisp, sizeof olddisp, "标注");
        if (P->note[0] && !P->label[0]) {
            _snprintf(out, cap, "将为该位置的标注【%s】设置备注“%s”，是否确认？", olddisp, P->note);
        } else if (P->label[0]) {
            if (strcmp(P->label, kindzh) == 0) CopyS(newdisp, sizeof newdisp, kindzh);
            else _snprintf(newdisp, sizeof newdisp, "%s·%s", kindzh, P->label);
            newdisp[sizeof(newdisp) - 1] = 0;
            _snprintf(out, cap, "将在你指的位置把【%s】修改为【%s】，是否确认？", olddisp, newdisp);
        } else if (P->note[0]) {
            _snprintf(out, cap, "将修改该位置的标注【%s】（备注：%s），是否确认？", olddisp, P->note);
        } else {
            _snprintf(out, cap, "将在你指的位置把【%s】修改为【%s】，是否确认？", olddisp, kindzh);
        }
        out[cap - 1] = 0;
    } else if (strcmp(P->intent, "select") == 0) {
        char disp[200];
        if (P->label[0]) CopyS(disp, sizeof disp, P->label);
        else if (target && target->label[0]) CopyS(disp, sizeof disp, target->label);
        else if (target && target->kind[0]) CopyS(disp, sizeof disp, KindZh(target->kind));
        else CopyS(disp, sizeof disp, "标注");
        _snprintf(out, cap, "已选中该位置的标注【%s】，可继续修改标签或备注。", disp);
        out[cap - 1] = 0;
    } else {
        _snprintf(out, cap, "未能理解，请说：标记为证物/血迹/足迹，或说“标签是/改成…”。");
        out[cap - 1] = 0;
    }
}

static void FinalizeProposal(Proposal* P, const AnnInfo* sel, const AnnInfo* nrs, int nearN,
                             const EvRow* evs, int evN, const PtNorm* pt) {
    const AnnInfo* target = NULL;
    int i;
    if (P->target_sel && sel && sel->present) target = sel;
    else if (P->target_idx >= 0 && P->target_idx < nearN) target = &nrs[P->target_idx];
    if (!target) {
        if (sel && sel->present) { target = sel; P->target_sel = 1; }
        else if (nearN > 0) { target = &nrs[0]; P->target_idx = 0; }
    }
    /* update/select 无目标时的降级 */
    if (strcmp(P->intent, "update") == 0 && !target) {
        if (P->kind[0] || P->label[0] || P->note[0]) {
            CopyS(P->intent, sizeof P->intent, "mark");
            if (!P->kind[0]) CopyS(P->kind, sizeof P->kind, "evidence");
        } else {
            CopyS(P->intent, sizeof P->intent, "unknown");
        }
    }
    if (strcmp(P->intent, "select") == 0 && !target) {
        CopyS(P->intent, sizeof P->intent, "unknown");
    }
    if (strcmp(P->intent, "mark") == 0) {
        if (!P->kind[0]) {
            if (P->label[0]) CopyS(P->kind, sizeof P->kind, "evidence");
            else CopyS(P->intent, sizeof P->intent, "unknown");
        }
    }
    if (strcmp(P->intent, "update") == 0 && target) {
        int same_kind = (!P->kind[0] || strcmp(P->kind, target->kind) == 0);
        if (same_kind && !P->label[0] && !P->note[0]) {
            CopyS(P->intent, sizeof P->intent, "unknown");
        } else if (!same_kind) {
            if (!P->kind[0]) CopyS(P->kind, sizeof P->kind, target->kind);
            if (!P->label[0]) CopyS(P->label, sizeof P->label, KindZh(P->kind));
        }
    }
    /* 物证名称 */
    P->evidence_label[0] = 0;
    if (P->evidence_id[0]) {
        for (i = 0; i < evN; i++) {
            if (strcmp(evs[i].id, P->evidence_id) == 0) {
                if (evs[i].code[0] && evs[i].desc[0]) _snprintf(P->evidence_label, sizeof P->evidence_label, "%s %s", evs[i].code, evs[i].desc);
                else if (evs[i].code[0]) CopyS(P->evidence_label, sizeof P->evidence_label, evs[i].code);
                else if (evs[i].desc[0]) CopyS(P->evidence_label, sizeof P->evidence_label, evs[i].desc);
                else CopyS(P->evidence_label, sizeof P->evidence_label, evs[i].id);
                P->evidence_label[sizeof(P->evidence_label) - 1] = 0;
                break;
            }
        }
    }
    /* 置信度 */
    if (P->confidence != P->confidence) P->confidence = 0;
    if (P->confidence < 0) P->confidence = 0;
    if (P->confidence > 1) P->confidence = 1;
    if (strcmp(P->intent, "unknown") == 0) P->confidence = 0;
    else if (P->confidence <= 0) {
        P->confidence = strcmp(P->intent, "mark") == 0 ? 0.6 : 0.65;
    }
    /* 回复 */
    {
        int keep_ai = P->reply_ai && P->reply[0] &&
                      (strstr(P->reply, "确认") || strstr(P->reply, "是否") ||
                       strstr(P->reply, "？") || strstr(P->reply, "?"));
        if (!keep_ai) {
            BuildReply(P, target, pt->x, pt->y, pt->z, P->reply, sizeof P->reply);
        }
    }
}

/* ================================================================== */
/* 1. scene.deictic.resolve                                           */
/* ================================================================== */

static char* HandleResolve(cJSON* args, const char* user) {
    char* cid = NULL;
    PtNorm pt;
    char perr[160];
    char* utt = NULL;
    char case_no[160] = "", case_title[200] = "";
    EvRow* evs = NULL;
    AnnInfo* nrs = NULL;
    AnnInfo sel;
    int evN = 0, nrN = 0, nrTotal = 0;
    Proposal P;
    int used_ai = 0;
    char* prompt = NULL;
    cJSON* root = NULL;
    (void)user;

    EnsureTables();
    cid = ResolveCaseId(JStrP(args, "case_id"));
    if (!cid) return FailJson("案件不存在或未指定案件（case_id）");
    memset(&pt, 0, sizeof pt);
    if (!ParsePoint(args, NULL, 1, &pt, perr, sizeof perr)) { free(cid); return FailJson(perr); }
    utt = ClipDup(JStrP(args, "utterance"), 600);
    if (!utt) utt = _strdup("");
    if (!utt) { free(cid); return FailJson("内存不足"); }

    evs = (EvRow*)calloc(40, sizeof(EvRow));
    nrs = (AnnInfo*)calloc(6, sizeof(AnnInfo));
    ParseSelectedJson(args, &sel);

    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_no,''),COALESCE(title,'') FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                ClipUtf8(case_no, sizeof case_no, Txt(st, 0), 120);
                ClipUtf8(case_title, sizeof case_title, Txt(st, 1), 160);
            }
            S.finalize(st);
        }
        if (sel.present && sel.id[0]) {
            AnnInfo dbrow;
            memset(&dbrow, 0, sizeof dbrow);
            if (QueryAnnByIdLocked(cid, sel.id, &dbrow)) {
                CopyS(sel.kind, sizeof sel.kind, dbrow.kind);
                CopyS(sel.label, sizeof sel.label, dbrow.label);
                CopyS(sel.note, sizeof sel.note, dbrow.note);
                CopyS(sel.evidence_id, sizeof sel.evidence_id, dbrow.evidence_id);
                sel.x = dbrow.x; sel.y = dbrow.y; sel.z = dbrow.z;
            } else {
                sel.present = 0;
            }
        }
        if (evs) evN = QueryEvidenceLocked(cid, evs, 40);
        if (nrs) nrN = QueryNearbyLocked(cid, pt.x, pt.y, pt.z, nrs, 5, &nrTotal);
    }
    DbUnlock();
    if (!evs) evs = (EvRow*)calloc(40, sizeof(EvRow));
    if (!nrs) nrs = (AnnInfo*)calloc(6, sizeof(AnnInfo));

    memset(&P, 0, sizeof P);
    P.target_idx = -1;
    RuleParse(utt, &sel, nrs, nrN, evs, evN, &P);

    /* ---- AI 解析（不持锁） ---- */
    if (AiHasDeepSeek()) {
        const char* modality = JStrP(args, "modality");
        prompt = BuildAiUserPrompt(cid, case_no, case_title, utt, &pt, &sel, nrs, nrN, evs, evN, modality);
        if (prompt) {
            char* outbuf = (char*)calloc(1, 65537);
            if (outbuf) {
                char errbuf[256] = {0};
                if (AiJsonSimpleRole("extract", cid, g_deictic_ai_sys, prompt, outbuf, 65536, errbuf, sizeof errbuf) > 0) {
                    AiRes ar;
                    if (AiParseResult(outbuf, evs, evN, &ar)) {
                        if (strcmp(ar.intent, "unknown") != 0) {
                            used_ai = 1;
                            CopyS(P.intent, sizeof P.intent, ar.intent);
                            if (ar.kind[0]) CopyS(P.kind, sizeof P.kind, ar.kind);
                            if (ar.label[0]) CopyS(P.label, sizeof P.label, ar.label);
                            if (ar.note[0]) CopyS(P.note, sizeof P.note, ar.note);
                            if (ar.evidence_id[0]) CopyS(P.evidence_id, sizeof P.evidence_id, ar.evidence_id);
                            if (ar.conf_valid) P.confidence = ar.confidence;
                            else if (P.confidence <= 0) P.confidence = 0.74;
                            if (ar.reply[0]) {
                                CopyS(P.reply, sizeof P.reply, ar.reply);
                                P.reply_ai = 1;
                            }
                        } else if (strcmp(P.intent, "unknown") == 0 && ar.reply[0]) {
                            CopyS(P.reply, sizeof P.reply, ar.reply);
                            P.reply_ai = 1;
                        }
                    }
                }
                free(outbuf);
            }
        }
    }

    FinalizeProposal(&P, &sel, nrs, nrN, evs, evN, &pt);

    /* ---- 组装响应 ---- */
    root = cJSON_CreateObject();
    if (!root) { free(cid); free(utt); free(evs); free(nrs); free(prompt); return FailJson("内存不足"); }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddNumberToObject(root, "used_ai", used_ai);
    cJSON_AddStringToObject(root, "message", P.reply);
    {
        cJSON* pr = cJSON_CreateObject();
        cJSON* pj = cJSON_CreateObject();
        int need_confirm = (strcmp(P.intent, "mark") == 0 || strcmp(P.intent, "update") == 0);
        cJSON_AddStringToObject(pr, "intent", P.intent);
        cJSON_AddStringToObject(pr, "kind", P.kind);
        cJSON_AddStringToObject(pr, "kind_label", P.kind[0] ? KindZh(P.kind) : "");
        cJSON_AddStringToObject(pr, "label", P.label);
        cJSON_AddStringToObject(pr, "note", P.note);
        cJSON_AddStringToObject(pr, "evidence_id", P.evidence_id);
        cJSON_AddStringToObject(pr, "evidence_label", P.evidence_label);
        cJSON_AddNumberToObject(pr, "confidence", Round3(P.confidence));
        cJSON_AddStringToObject(pr, "reply", P.reply);
        cJSON_AddNumberToObject(pj, "x", Round3(pt.x));
        cJSON_AddNumberToObject(pj, "y", Round3(pt.y));
        cJSON_AddNumberToObject(pj, "z", Round3(pt.z));
        cJSON_AddNumberToObject(pj, "x_percent", Pct(pt.x));
        cJSON_AddNumberToObject(pj, "y_percent", Pct(pt.y));
        cJSON_AddNumberToObject(pj, "z_percent", Pct(pt.z));
        cJSON_AddItemToObject(pr, "point", pj);
        cJSON_AddBoolToObject(pr, "needs_confirm", need_confirm ? 1 : 0);
        cJSON_AddNumberToObject(pr, "target_index", P.target_idx);
        cJSON_AddBoolToObject(pr, "target_selected", P.target_sel ? 1 : 0);
        if (sel.present) {
            cJSON* so = cJSON_CreateObject();
            cJSON_AddStringToObject(so, "id", sel.id);
            cJSON_AddStringToObject(so, "kind", sel.kind);
            cJSON_AddStringToObject(so, "label", sel.label);
            cJSON_AddStringToObject(so, "note", sel.note);
            cJSON_AddStringToObject(so, "evidence_id", sel.evidence_id);
            cJSON_AddNumberToObject(so, "x", Round3(sel.x));
            cJSON_AddNumberToObject(so, "y", Round3(sel.y));
            cJSON_AddNumberToObject(so, "z", Round3(sel.z));
            cJSON_AddItemToObject(pr, "selected", so);
        } else {
            cJSON_AddNullToObject(pr, "selected");
        }
        {
            cJSON* arr = cJSON_CreateArray();
            int i;
            for (i = 0; i < nrN; i++) {
                cJSON* n = cJSON_CreateObject();
                cJSON_AddStringToObject(n, "id", nrs[i].id);
                cJSON_AddStringToObject(n, "kind", nrs[i].kind);
                cJSON_AddStringToObject(n, "kind_label", KindZh(nrs[i].kind));
                cJSON_AddStringToObject(n, "label", nrs[i].label);
                cJSON_AddStringToObject(n, "note", nrs[i].note);
                cJSON_AddStringToObject(n, "evidence_id", nrs[i].evidence_id);
                cJSON_AddNumberToObject(n, "x", Round3(nrs[i].x));
                cJSON_AddNumberToObject(n, "y", Round3(nrs[i].y));
                cJSON_AddNumberToObject(n, "z", Round3(nrs[i].z));
                cJSON_AddNumberToObject(n, "distance", Round3(nrs[i].dist));
                cJSON_AddItemToArray(arr, n);
            }
            cJSON_AddItemToObject(pr, "nearby", arr);
        }
        cJSON_AddItemToObject(root, "proposal", pr);
    }

    free(cid);
    free(utt);
    free(evs);
    free(nrs);
    free(prompt);
    return PrintRoot(root);
}

/* ================================================================== */
/* 2. scene.deictic.commit                                            */
/* ================================================================== */

static cJSON* AnnToJson(const char* id, const char* case_id, const char* evid, const char* kind,
                        const char* label, double x, double y, double z, const char* note,
                        const char* created, const char* source, const char* status,
                        const char* metadata, int parse_meta) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "id", id ? id : "");
    cJSON_AddStringToObject(o, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(o, "evidence_id", evid ? evid : "");
    cJSON_AddStringToObject(o, "kind", kind ? kind : "");
    cJSON_AddStringToObject(o, "kind_label", KindZh(kind));
    cJSON_AddStringToObject(o, "label", label ? label : "");
    cJSON_AddNumberToObject(o, "x", Round3(x));
    cJSON_AddNumberToObject(o, "y", Round3(y));
    cJSON_AddNumberToObject(o, "z", Round3(z));
    cJSON_AddNumberToObject(o, "x_percent", Pct(x));
    cJSON_AddNumberToObject(o, "y_percent", Pct(y));
    cJSON_AddNumberToObject(o, "z_percent", Pct(z));
    cJSON_AddStringToObject(o, "note", note ? note : "");
    cJSON_AddStringToObject(o, "created_at", created ? created : "");
    cJSON_AddStringToObject(o, "source", source ? source : "");
    cJSON_AddStringToObject(o, "status", status ? status : "");
    cJSON_AddStringToObject(o, "metadata", metadata ? metadata : "");
    if (parse_meta && metadata && metadata[0]) {
        cJSON* m = cJSON_Parse(metadata);
        if (m && cJSON_IsObject(m)) cJSON_AddItemToObject(o, "meta", m);
        else if (m) cJSON_Delete(m);
    }
    return o;
}

static void MapModalitySource(const char* modality, const char* utt, char* source, int scap, char* modout, int mcap) {
    char m[96];
    int v = 0, g = 0;
    CopyS(m, sizeof m, modality ? modality : "");
    TrimValue(m);
    if (m[0]) {
        v = ContainsI(m, "voice") || strstr(m, "语音") != NULL;
        g = ContainsI(m, "gesture") || strstr(m, "手势") != NULL;
    }
    if (v && g) CopyS(source, (size_t)scap, "voice_gesture");
    else if (v) CopyS(source, (size_t)scap, "voice");
    else if (g) CopyS(source, (size_t)scap, "gesture");
    else if (utt && utt[0]) CopyS(source, (size_t)scap, "voice_gesture");
    else CopyS(source, (size_t)scap, "gesture");

    if (m[0]) ClipUtf8(modout, (size_t)mcap, m, 48);
    else if (strcmp(source, "voice_gesture") == 0) CopyS(modout, (size_t)mcap, "voice+gesture");
    else CopyS(modout, (size_t)mcap, source);
}

static char* HandleCommit(cJSON* args, const char* user) {
    cJSON* prop = JItem(args, "proposal");
    char* cid = NULL;
    PtNorm pt;
    char perr[160];
    const char* kkind;
    const char* klabel;
    const char* knote;
    const char* kevid;
    const char* utt;
    const char* modality;
    char kind[24] = "";
    char label[160] = "";
    char note[520] = "";
    char evid[80] = "";
    char source[24] = "";
    char modout[64] = "";
    char xs[32], ys[32], zs[32];
    double conf = -1;
    char id[96], at[32];
    char meta_final[2048];
    char metadata[2600];
    char detail[600];
    char msg[400];
    int ok = 0;
    cJSON* root = NULL;

    EnsureTables();
    cid = ResolveCaseId(JStrP(args, "case_id"));
    if (!cid) return FailJson("案件不存在或未指定案件（case_id）");
    memset(&pt, 0, sizeof pt);
    if (!ParsePoint(args, prop, 0, &pt, perr, sizeof perr)) { free(cid); return FailJson(perr); }

    kkind = JStrP(args, "kind");
    if (!kkind[0] && prop) kkind = JStrP(prop, "kind");
    klabel = JStrP(args, "label");
    if (!klabel[0] && prop) klabel = JStrP(prop, "label");
    knote = JStrP(args, "note");
    if (!knote[0] && prop) knote = JStrP(prop, "note");
    kevid = JStrP(args, "evidence_id");
    if (!kevid[0] && prop) kevid = JStrP(prop, "evidence_id");
    utt = JStrP(args, "utterance");
    if (!utt[0]) utt = JStrP(args, "transcript");
    if (!utt[0] && prop) utt = JStrP(prop, "reply");
    if (!utt[0]) utt = "";
    modality = JStrP(args, "modality");
    if (!modality[0]) modality = JStrP(args, "source");

    if (kkind && kkind[0]) {
        if (!MapKindInput(kkind, kind, sizeof kind)) CopyS(kind, sizeof kind, "other");
    } else {
        CopyS(kind, sizeof kind, "evidence");
    }
    if (klabel && klabel[0]) {
        char tmp[400];
        ClipUtf8(tmp, sizeof tmp, klabel, 120);
        TrimValue(tmp);
        CopyS(label, sizeof label, tmp);
    }
    if (knote && knote[0]) {
        char tmp[1200];
        ClipUtf8(tmp, sizeof tmp, knote, 480);
        TrimValue(tmp);
        CopyS(note, sizeof note, tmp);
    }
    if (kevid && kevid[0]) {
        ClipUtf8(evid, sizeof evid, kevid, 72);
        TrimValue(evid);
    }
    if (JNumStrict(args, "confidence", &conf) || (prop && JNumStrict(prop, "confidence", &conf))) {
        if (conf < 0) conf = 0;
        if (conf > 1) conf = 1;
    } else {
        conf = 0.7;
    }
    MapModalitySource(modality, utt, source, sizeof source, modout, sizeof modout);
    _snprintf(xs, sizeof xs, "%.6f", pt.x); xs[sizeof(xs) - 1] = 0;
    _snprintf(ys, sizeof ys, "%.6f", pt.y); ys[sizeof(ys) - 1] = 0;
    _snprintf(zs, sizeof zs, "%.6f", pt.z); zs[sizeof(zs) - 1] = 0;
    id[0] = 0; at[0] = 0; metadata[0] = 0; meta_final[0] = 0; detail[0] = 0;

    DbLock();
    if (!g_db) {
        DbUnlock();
        free(cid);
        return FailJson("数据库不可用");
    }
    /* 关联物证校验（若提供） */
    if (evid[0]) {
        const char* eps[2] = { evid, cid };
        int evc = DbInt("SELECT COUNT(*) FROM evidence WHERE id=? AND case_id=?", eps, 2);
        if (evc <= 0) {
            DbUnlock();
            free(cid);
            return FailJson("关联物证不存在（evidence_id 与当前案件不匹配）");
        }
    }
    {
        char kindzh[40];
        const char* ps0[1] = { cid };
        int seq = DbInt("SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", ps0, 1) + 1;
        char* meta_str = NULL;
        int begin_ok, ok1 = 0, ok2 = 0, committed = 0;
        NewId("ann", id, sizeof id);
        NowStr(at, sizeof at);
        CopyS(kindzh, sizeof kindzh, KindZh(kind));
        if (!label[0]) _snprintf(label, sizeof label, "%s·%d", kindzh, seq);
        label[sizeof(label) - 1] = 0;

        /* metadata JSON */
        {
            cJSON* mo = cJSON_CreateObject();
            if (mo) {
                char* tr = ClipDup(utt, 400);
                cJSON_AddStringToObject(mo, "source", "deictic");
                cJSON_AddStringToObject(mo, "modality", modout);
                cJSON_AddStringToObject(mo, "transcript", tr ? tr : "");
                cJSON_AddNumberToObject(mo, "confidence", Round3(conf));
                cJSON_AddStringToObject(mo, "operator", (user && user[0]) ? user : "admin");
                cJSON_AddBoolToObject(mo, "confirmed", 1);
                cJSON_AddStringToObject(mo, "created_at", at);
                cJSON_AddStringToObject(mo, "point_space", "norm");
                meta_str = cJSON_PrintUnformatted(mo);
                cJSON_Delete(mo);
                free(tr);
            }
        }
        if (!meta_str) meta_str = _strdup("{}");
        ClipUtf8(metadata, sizeof metadata, meta_str ? meta_str : "{}", sizeof metadata - 1);

        begin_ok = (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
        if (begin_ok) {
            const char* aps[17] = {
                id, cid, evid, kind, label, xs, ys, zs, note, at,
                "", "", "", "", source, "placed", metadata
            };
            ok1 = DbRun("INSERT INTO scene_annotations("
                        "id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
                        "media_url,media_type,thumbnail_url,observed_at,source,status,metadata) "
                        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", aps, 17);
            if (strcmp(source, "gesture") == 0)
                _snprintf(detail, sizeof detail, "手势指认标注：%s（%s）", label, kindzh);
            else
                _snprintf(detail, sizeof detail, "语音指认标注：%s（%s）", label, kindzh);
            detail[sizeof(detail) - 1] = 0;
            if (ok1) ok2 = AppendCaseEventLocked(cid, (user && user[0]) ? user : "admin", "现场标注", detail, at);
            if (ok1 && ok2 && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) committed = 1;
            if (!committed) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        }
        if (meta_str) free(meta_str);
        ok = committed;
    }
    DbUnlock();

    if (!ok) { free(cid); return FailJson("标注入库失败"); }
    Audit((user && user[0]) ? user : "admin", "SCENE_DEICTIC_ANNOTATE", "case", cid, detail);

    {
        char disp[260];
        if (label[0]) _snprintf(disp, sizeof disp, "%s·%s", KindZh(kind), label);
        else CopyS(disp, sizeof disp, KindZh(kind));
        disp[sizeof(disp) - 1] = 0;
        _snprintf(msg, sizeof msg, "已标记为【%s】（位置 X %d%%、高度 %d%%、Z %d%%）",
                  disp, Pct(pt.x), Pct(pt.y), Pct(pt.z));
        msg[sizeof(msg) - 1] = 0;
    }
    root = cJSON_CreateObject();
    if (root) {
        cJSON_AddBoolToObject(root, "ok", 1);
        cJSON_AddStringToObject(root, "message", msg);
        cJSON_AddItemToObject(root, "annotation",
            AnnToJson(id, cid, evid, kind, label, pt.x, pt.y, pt.z, note, at, source, "placed", metadata, 1));
    }
    free(cid);
    return PrintRoot(root);
}

/* ================================================================== */
/* 3. scene.deictic.update                                            */
/* ================================================================== */

static char* HandleUpdate(cJSON* args, const char* user) {
    const char* id = JStrP(args, "id");
    const char* cid_req = JStrP(args, "case_id");
    cJSON* jkind = JItem(args, "kind");
    cJSON* jlabel = JItem(args, "label");
    cJSON* jnote = JItem(args, "note");
    cJSON* jevid = JItem(args, "evidence_id");
    char case_id[96] = "", okind[24] = "", olabel[160] = "", onote[520] = "", oev[80] = "";
    char ocreated[40] = "", osource[24] = "", ostatus[24] = "", ometa[2600] = "";
    char nkind[24], nlabel[160], nnote[520], nev[80], nmeta[2600] = "";
    char at[32], detail[600];
    int has_kind = 0, has_label = 0, has_note = 0, has_ev = 0;
    int ok = 0, found = 0, cid_match = 0;
    double ox = 0, oy = 0, oz = 0;
    char* lower_cid = NULL;
    char* out_meta = NULL;
    cJSON* root = NULL;

    EnsureTables();
    if (!id || !id[0]) return FailJson("缺少标注 id");
    /* 校验输入形态 */
    has_kind = (jkind && cJSON_IsString(jkind) && jkind->valuestring && jkind->valuestring[0]);
    has_label = (jlabel && cJSON_IsString(jlabel));
    has_note = (jnote && cJSON_IsString(jnote));
    has_ev = (jevid && cJSON_IsString(jevid));
    if (!has_kind && !has_label && !has_note && !has_ev) return FailJson("未提供要修改的内容（kind/label/note/evidence_id）");
    if (has_kind) {
        if (!MapKindInput(jkind->valuestring, nkind, sizeof nkind))
            return FailJson("不支持的标注类型（kind）");
    } else nkind[0] = 0;
    if (has_label) {
        char tmp[400];
        ClipUtf8(tmp, sizeof tmp, jlabel->valuestring ? jlabel->valuestring : "", 120);
        TrimValue(tmp);
        CopyS(nlabel, sizeof nlabel, tmp);
    } else nlabel[0] = 0;
    if (has_note) {
        char tmp[1200];
        ClipUtf8(tmp, sizeof tmp, jnote->valuestring ? jnote->valuestring : "", 480);
        TrimValue(tmp);
        CopyS(nnote, sizeof nnote, tmp);
    } else nnote[0] = 0;
    if (has_ev) {
        ClipUtf8(nev, sizeof nev, jevid->valuestring ? jevid->valuestring : "", 72);
        TrimValue(nev);
    } else nev[0] = 0;
    if (cid_req && cid_req[0]) {
        lower_cid = ResolveCaseId(cid_req);
        if (!lower_cid) return FailJson("案件不存在（case_id）");
    }

    DbLock();
    if (!g_db) { DbUnlock(); free(lower_cid); return FailJson("数据库不可用"); }
    {
        sqlite3_stmt* st = NULL;
        const char* sql = lower_cid
            ? "SELECT COALESCE(case_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),"
              "COALESCE(evidence_id,''),COALESCE(x,0),COALESCE(y,0),COALESCE(z,0),COALESCE(created_at,''),"
              "COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'') "
              "FROM scene_annotations WHERE id=? AND case_id=? LIMIT 1"
            : "SELECT COALESCE(case_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),"
              "COALESCE(evidence_id,''),COALESCE(x,0),COALESCE(y,0),COALESCE(z,0),COALESCE(created_at,''),"
              "COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'') "
              "FROM scene_annotations WHERE id=? LIMIT 1";
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (lower_cid) S.bind_text(st, 2, lower_cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1; cid_match = 1;
                CopyS(case_id, sizeof case_id, Txt(st, 0));
                CopyS(okind, sizeof okind, Txt(st, 1));
                ClipUtf8(olabel, sizeof olabel, Txt(st, 2), 120);
                ClipUtf8(onote, sizeof onote, Txt(st, 3), 480);
                CopyS(oev, sizeof oev, Txt(st, 4));
                ox = ColD(st, 5); oy = ColD(st, 6); oz = ColD(st, 7);
                CopyS(ocreated, sizeof ocreated, Txt(st, 8));
                CopyS(osource, sizeof osource, Txt(st, 9));
                CopyS(ostatus, sizeof ostatus, Txt(st, 10));
                ClipUtf8(ometa, sizeof ometa, Txt(st, 11), sizeof ometa - 1);
            }
            S.finalize(st);
        }
    }
    if (!found || !cid_match) {
        DbUnlock();
        free(lower_cid);
        return FailJson("标注不存在");
    }
    /* 规范化新值 */
    {
        char fk[24], fl[160], fn[520], fe[80];
        CopyS(fk, sizeof fk, has_kind ? nkind : okind);
        if (has_label && nlabel[0]) CopyS(fl, sizeof fl, nlabel);
        else if (has_kind && strcmp(fk, okind) != 0) CopyS(fl, sizeof fl, KindZh(fk));
        else if (has_label && !nlabel[0]) CopyS(fl, sizeof fl, has_kind ? KindZh(fk) : olabel);
        else CopyS(fl, sizeof fl, olabel);
        CopyS(fn, sizeof fn, has_note ? nnote : onote);
        CopyS(fe, sizeof fe, has_ev ? nev : oev);
        CopyS(nkind, sizeof nkind, fk);
        CopyS(nlabel, sizeof nlabel, fl);
        CopyS(nnote, sizeof nnote, fn);
        CopyS(nev, sizeof nev, fe);
    }
    /* 关联物证校验 */
    if (has_ev && nev[0]) {
        const char* eps[2] = { nev, case_id };
        if (DbInt("SELECT COUNT(*) FROM evidence WHERE id=? AND case_id=?", eps, 2) <= 0) {
            DbUnlock();
            free(lower_cid);
            return FailJson("关联物证不存在（evidence_id 与当前案件不匹配）");
        }
    }
    /* 合并 metadata */
    NowStr(at, sizeof at);
    {
        char* old_trim = _strdup(ometa);
        cJSON* mj = NULL;
        if (old_trim) {
            TrimValue(old_trim);
            if (old_trim[0]) mj = cJSON_Parse(old_trim);
        }
        if (!mj || !cJSON_IsObject(mj)) {
            if (mj) cJSON_Delete(mj);
            mj = cJSON_CreateObject();
            cJSON_AddStringToObject(mj, "source", "deictic");
        }
        if (mj) {
            cJSON_DeleteItemFromObjectCaseSensitive(mj, "updated_at");
            cJSON_DeleteItemFromObjectCaseSensitive(mj, "updated_by");
            cJSON_DeleteItemFromObjectCaseSensitive(mj, "update_source");
            cJSON_AddStringToObject(mj, "updated_at", at);
            cJSON_AddStringToObject(mj, "updated_by", (user && user[0]) ? user : "admin");
            cJSON_AddStringToObject(mj, "update_source", "deictic");
            out_meta = cJSON_PrintUnformatted(mj);
            cJSON_Delete(mj);
        }
        free(old_trim);
    }
    ClipUtf8(nmeta, sizeof nmeta, out_meta ? out_meta : ometa, sizeof nmeta - 1);
    if (out_meta) free(out_meta);

    /* 写库（事务 + 事件 + 哈希链） */
    {
        int begin_ok = (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK);
        int ok1 = 0, ok2 = 0, committed = 0;
        if (begin_ok) {
            const char* aps[6] = { nkind, nlabel, nnote, nev, nmeta, id };
            ok1 = DbRun("UPDATE scene_annotations SET kind=?,label=?,note=?,evidence_id=?,metadata=? WHERE id=?", aps, 6);
            _snprintf(detail, sizeof detail, "指认修正标注：%s（%s）", nlabel, KindZh(nkind));
            detail[sizeof(detail) - 1] = 0;
            if (ok1) ok2 = AppendCaseEventLocked(case_id, (user && user[0]) ? user : "admin", "现场标注", detail, at);
            if (ok1 && ok2 && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) committed = 1;
            if (!committed) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        }
        ok = committed;
    }
    DbUnlock();
    free(lower_cid);

    if (!ok) return FailJson("标注更新失败");
    Audit((user && user[0]) ? user : "admin", "SCENE_DEICTIC_UPDATE", "scene_annotation", id, detail);

    root = cJSON_CreateObject();
    if (root) {
        char msg[300];
        _snprintf(msg, sizeof msg, "已更新标注为【%s·%s】", KindZh(nkind), nlabel);
        msg[sizeof(msg) - 1] = 0;
        cJSON_AddBoolToObject(root, "ok", 1);
        cJSON_AddStringToObject(root, "message", msg);
        cJSON_AddItemToObject(root, "annotation",
            AnnToJson(id, case_id, nev, nkind, nlabel, ox, oy, oz, nnote, ocreated,
                      osource[0] ? osource : "voice_gesture", ostatus[0] ? ostatus : "placed", nmeta, 1));
    }
    return PrintRoot(root);
}

/* ================================================================== */
/* 4. scene.deictic.list                                              */
/* ================================================================== */

static char* HandleList(cJSON* args) {
    char* cid = NULL;
    cJSON* root = NULL;
    cJSON* arr = NULL;

    EnsureTables();
    cid = ResolveCaseId(JStrP(args, "case_id"));
    if (!cid) return FailJson("案件不存在或未指定案件（case_id）");
    root = cJSON_CreateObject();
    if (!root) { free(cid); return FailJson("内存不足"); }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    arr = cJSON_CreateArray();
    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(evidence_id,''),COALESCE(kind,''),COALESCE(label,''),"
                "COALESCE(x,0),COALESCE(y,0),COALESCE(z,0),COALESCE(note,''),COALESCE(created_at,''),"
                "COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'') "
                "FROM scene_annotations WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 500",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = AnnToJson(Txt(st, 0), Txt(st, 1), Txt(st, 2), Txt(st, 3), Txt(st, 4),
                                     ColD(st, 5), ColD(st, 6), ColD(st, 7), Txt(st, 8), Txt(st, 9),
                                     Txt(st, 10), Txt(st, 11), Txt(st, 12), 1);
                if (o) cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddItemToObject(root, "annotations", arr);
    cJSON_AddNumberToObject(root, "count", (double)cJSON_GetArraySize(arr));
    free(cid);
    return PrintRoot(root);
}

/* ================================================================== */
/* 分发                                                                */
/* ================================================================== */

char* XzDeicticAction(const char* name, cJSON* args, const char* user) {
    if (!name) return NULL;
    if (strcmp(name, "scene.deictic.resolve") == 0) return HandleResolve(args, user);
    if (strcmp(name, "scene.deictic.commit") == 0) return HandleCommit(args, user);
    if (strcmp(name, "scene.deictic.update") == 0) return HandleUpdate(args, user);
    if (strcmp(name, "scene.deictic.list") == 0) return HandleList(args);
    return NULL;
}
