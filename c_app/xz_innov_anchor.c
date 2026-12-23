/* 创新功能②：3D 现场 <-> 卷宗证据 双向时空锚定（空间证据链）
 * 动作（由 data_cmds.inc 的 XzDataAction 调用，未命中返回 NULL）：
 *   evidence.context             证据上下文 + 3D 锚点 + 照片/文书/时间线
 *   scene.anchor.recommend       规则 + AI 推荐落位候选（不写库）
 *   scene.anchor.save            物证落位幂等 UPSERT（写 scene_annotations / case_events / 审计）
 *   scene.anchor.delete          仅删除空间证据链创建/确认的锚点
 *   scene.anchor.evidence_list   案件物证清单（供 3D 面板选择待落位物证）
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

#define ANCHOR_ARR_SZ(a) ((int)(sizeof(a) / sizeof((a)[0])))

static const char* g_ann_cols =
    "id,COALESCE(case_id,''),COALESCE(evidence_id,''),COALESCE(kind,''),COALESCE(label,''),"
    "COALESCE(x,-1),COALESCE(y,-1),COALESCE(z,-1),COALESCE(note,''),COALESCE(created_at,''),"
    "COALESCE(media_url,''),COALESCE(media_type,''),COALESCE(thumbnail_url,''),COALESCE(observed_at,''),"
    "COALESCE(source,''),COALESCE(status,''),COALESCE(metadata,'')";

/* ---------------- 基础工具 ---------------- */

static const char* Txt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static double ColD(sqlite3_stmt* st, int i) { return atof(Txt(st, i)); }
static int FiniteD(double v) { return (v == v) && v > -1e300 && v < 1e300; }
static double Clamp01(double v) { if (v < 0) return 0; if (v > 1) return 1; return v; }

static void CopyS(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}

/* 按字节上限截断 UTF-8，不切断多字节字符，截断时补省略号 */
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
    if (n < slen && n + 4 < cap) {
        dst[n++] = (char)0xE2; dst[n++] = (char)0x80; dst[n++] = (char)0xA6; dst[n] = 0;
    }
}

/* 把换行/制表符压成空格并限制长度，用于摘要 */
static void SquashText(char* dst, size_t cap, const char* src, size_t maxBytes) {
    char tmp[1024];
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

/* ---------------- 数据库辅助 ---------------- */

static void AnchorEnsureTables(void) {
    DbRun("CREATE TABLE IF NOT EXISTS scene_annotations("
          "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, "
          "x REAL, y REAL, z REAL, note TEXT, created_at TEXT, "
          "media_url TEXT, media_type TEXT, thumbnail_url TEXT, observed_at TEXT, "
          "source TEXT, status TEXT, metadata TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_ann_case ON scene_annotations(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS case_events("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, kind TEXT, "
          "detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
}

/* 调用方已持有 DbLock，直接执行并返回受影响行数 */
static int RunLocked(const char* sql, const char* params[], int n, int* changes) {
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

/* 读取标注行（列顺序见 g_ann_cols） */
static cJSON* AnnFromStmt(sqlite3_stmt* st) {
    cJSON* o = cJSON_CreateObject();
    const char* mj;
    cJSON* mo;
    double x, y, z;
    const char* status;
    if (!o) return NULL;
    x = ColD(st, 5); y = ColD(st, 6); z = ColD(st, 7);
    status = Txt(st, 15);
    cJSON_AddStringToObject(o, "id", Txt(st, 0));
    cJSON_AddStringToObject(o, "case_id", Txt(st, 1));
    cJSON_AddStringToObject(o, "evidence_id", Txt(st, 2));
    cJSON_AddStringToObject(o, "kind", Txt(st, 3));
    cJSON_AddStringToObject(o, "label", Txt(st, 4));
    cJSON_AddNumberToObject(o, "x", x);
    cJSON_AddNumberToObject(o, "y", y);
    cJSON_AddNumberToObject(o, "z", z);
    cJSON_AddStringToObject(o, "note", Txt(st, 8));
    cJSON_AddStringToObject(o, "created_at", Txt(st, 9));
    cJSON_AddStringToObject(o, "media_url", Txt(st, 10));
    cJSON_AddStringToObject(o, "media_type", Txt(st, 11));
    cJSON_AddStringToObject(o, "thumbnail_url", Txt(st, 12));
    cJSON_AddStringToObject(o, "observed_at", Txt(st, 13));
    cJSON_AddStringToObject(o, "source", Txt(st, 14));
    cJSON_AddStringToObject(o, "status", status);
    mj = Txt(st, 16);
    mo = mj[0] ? cJSON_Parse(mj) : NULL;
    if (mo) cJSON_AddItemToObject(o, "metadata", mo);
    else cJSON_AddStringToObject(o, "metadata", mj);
    cJSON_AddBoolToObject(o, "placed",
        (x >= 0 && y >= 0 && z >= 0 && _stricmp(status, "unplaced") != 0) ? 1 : 0);
    return o;
}

static cJSON* ParseMetaObj(const char* raw) {
    cJSON* mo;
    if (!raw || !raw[0]) return NULL;
    mo = cJSON_Parse(raw);
    if (mo && cJSON_IsObject(mo)) return mo;
    if (mo) cJSON_Delete(mo);
    return NULL;
}

static void MetaSetStr(cJSON* obj, const char* key, const char* val) {
    if (!obj || !key) return;
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddStringToObject(obj, key, val ? val : "");
}
static void MetaSetNum(cJSON* obj, const char* key, double val) {
    if (!obj || !key) return;
    cJSON_DeleteItemFromObjectCaseSensitive(obj, key);
    cJSON_AddNumberToObject(obj, key, val);
}

static void MergeMetaObject(cJSON* dst, cJSON* src) {
    cJSON* it;
    if (!dst || !src || !cJSON_IsObject(src)) return;
    for (it = src->child; it; it = it->next) {
        cJSON* dup;
        if (!it->string) continue;
        dup = cJSON_Duplicate(it, 1);
        if (!dup) continue;
        cJSON_DeleteItemFromObjectCaseSensitive(dst, it->string);
        cJSON_AddItemToObject(dst, it->string, dup);
    }
}

/* ---------------- 类型 / 文本匹配辅助 ---------------- */

static int KindValidLocal(const char* k) {
    static const char* kinds[] = {
        "evidence", "footprint", "tool", "body", "camera", "trace",
        "vehicle", "weapon", "document", "photo", "video", "audio",
        "witness", "measurement", "trajectory", "sensor", "reconstruction",
        "voiceprint", "fingerprint", "dna", "blood", "drug", "money",
        "phone", "computer", "other"
    };
    int i;
    if (!k || !k[0]) return 0;
    for (i = 0; i < ANCHOR_ARR_SZ(kinds); i++) if (!_stricmp(k, kinds[i])) return 1;
    return 0;
}

static const char* CanonKind(const char* k) {
    static const char* kinds[] = {
        "evidence", "footprint", "tool", "body", "camera", "trace",
        "vehicle", "weapon", "document", "photo", "video", "audio",
        "witness", "measurement", "trajectory", "sensor", "reconstruction",
        "voiceprint", "fingerprint", "dna", "blood", "drug", "money",
        "phone", "computer", "other"
    };
    int i;
    if (!k || !k[0]) return "evidence";
    for (i = 0; i < ANCHOR_ARR_SZ(kinds); i++) if (!_stricmp(k, kinds[i])) return kinds[i];
    return "evidence";
}

typedef struct { const char* key; const char* en; } KindAlias;
static const KindAlias g_kind_alias[] = {
    { "足迹", "footprint" }, { "脚印", "footprint" }, { "鞋印", "footprint" },
    { "血迹", "blood" }, { "血痕", "blood" },
    { "指纹", "fingerprint" }, { "声纹", "voiceprint" },
    { "凶器工具", "weapon" }, { "凶器", "weapon" }, { "刀具", "weapon" }, { "武器", "weapon" },
    { "工具", "tool" },
    { "尸体", "body" }, { "遗体", "body" },
    { "监控", "camera" }, { "摄像", "camera" }, { "电子设备", "camera" },
    { "痕迹", "trace" },
    { "车辆", "vehicle" }, { "汽车", "vehicle" },
    { "文书", "document" }, { "文档", "document" },
    { "照片", "photo" }, { "图片", "photo" }, { "相片", "photo" },
    { "视频", "video" }, { "录像", "video" },
    { "音频", "audio" }, { "录音", "audio" },
    { "证人", "witness" },
    { "量测", "measurement" }, { "测量", "measurement" },
    { "手机", "phone" }, { "电脑", "computer" }, { "计算机", "computer" },
    { "毒品", "drug" }, { "毒物", "drug" },
    { "资金", "money" }, { "钱款", "money" },
    { "轨迹", "trajectory" }, { "传感器", "sensor" }, { "重建", "reconstruction" },
    { "三维重建", "reconstruction" }, { "三维模型", "reconstruction" }, { "点云", "reconstruction" }, { "重建", "reconstruction" },
    { "重点部位", "other" }, { "出入口", "other" },
    { "物证", "evidence" }, { "证物", "evidence" }, { "证据", "evidence" }, { "其他", "other" }
};

static void TrimCopy(const char* in, char* out, size_t cap) {
    const char* s = in ? in : "";
    const char* e;
    size_t n;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) e--;
    n = (size_t)(e - s);
    if (n >= cap) n = cap - 1;
    if (n) memcpy(out, s, n);
    out[n] = 0;
}

/* 把前端可能传入的中文/英文类型映射为合法英文枚举 */
static const char* KindFromRaw(const char* raw, const char* fallback) {
    char t[64];
    int i;
    TrimCopy(raw, t, sizeof(t));
    if (!t[0]) return fallback && KindValidLocal(fallback) ? CanonKind(fallback) : "evidence";
    for (i = 0; i < ANCHOR_ARR_SZ(g_kind_alias); i++) {
        if (!strcmp(t, g_kind_alias[i].key)) return g_kind_alias[i].en;
    }
    for (i = 0; i < ANCHOR_ARR_SZ(g_kind_alias); i++) {
        if ((unsigned char)g_kind_alias[i].key[0] >= 0x80 && strstr(t, g_kind_alias[i].key)) return g_kind_alias[i].en;
    }
    if (KindValidLocal(t)) return CanonKind(t);
    return fallback && KindValidLocal(fallback) ? CanonKind(fallback) : "evidence";
}

static int StrContainsCI(const char* hay, const char* needle) {
    size_t nl, i;
    const char* p;
    if (!hay || !needle || !needle[0]) return 0;
    nl = strlen(needle);
    for (p = hay; *p; p++) {
        for (i = 0; i < nl; i++) {
            unsigned char a = (unsigned char)p[i];
            unsigned char b = (unsigned char)needle[i];
            if (!a) break;
            if (a >= 'A' && a <= 'Z') a = (unsigned char)(a + 32);
            if (b >= 'A' && b <= 'Z') b = (unsigned char)(b + 32);
            if (a != b) break;
        }
        if (i == nl) return 1;
    }
    return 0;
}

/* 从证据类型/编号/描述/标签推断现场标注类别 */
static const char* InferKindFromText(const char* text) {
    static const char* rules[][2] = {
        { "血迹", "blood" }, { "血痕", "blood" }, { "血", "blood" },
        { "足迹", "footprint" }, { "脚印", "footprint" }, { "鞋印", "footprint" },
        { "指纹", "fingerprint" },
        { "凶器", "weapon" }, { "水果刀", "weapon" }, { "刀具", "weapon" }, { "刀", "weapon" }, { "枪", "weapon" }, { "弹壳", "weapon" },
        { "工具", "tool" },
        { "尸体", "body" }, { "遗体", "body" },
        { "监控", "camera" }, { "摄像头", "camera" }, { "摄像", "camera" },
        { "车辆", "vehicle" }, { "汽车", "vehicle" },
        { "照片", "photo" }, { "图片", "photo" },
        { "视频", "video" }, { "录像", "video" },
        { "音频", "audio" }, { "录音", "audio" },
        { "手机", "phone" }, { "电话", "phone" },
        { "电脑", "computer" }, { "计算机", "computer" },
        { "毒品", "drug" }, { "毒物", "drug" },
        { "资金", "money" }, { "钱款", "money" },
        { "三维", "reconstruction" }, { "点云", "reconstruction" }, { "重建", "reconstruction" },
        { "痕迹", "trace" },
        { "文书", "document" }, { "文档", "document" }
    };
    int i;
    if (!text || !text[0]) return "evidence";
    for (i = 0; i < ANCHOR_ARR_SZ(rules); i++) {
        if (strstr(text, rules[i][0]) || StrContainsCI(text, rules[i][0])) return rules[i][1];
    }
    return "evidence";
}

static int Utf8CharLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int IsStopBigram(const char* t) {
    static const char* stops[] = {
        "现场", "提取", "发现", "物证", "证据", "本案", "疑似", "相关", "情况", "进行",
        "以及", "或者", "其中", "通过", "已经", "一个", "关于", "予以", "依法", "办案",
        "公安", "警方", "材料", "物品", "位置", "地点", "时间", "人员", "单位", "工作",
        "记录", "说明", "备注", "其他", "有关", "上述", "如下", "根据", "可以", "需要",
        "应当", "没有", "不是", "照片", "视频", "录音", "文件", "图片", "痕迹", "物证"
    };
    int i;
    for (i = 0; i < ANCHOR_ARR_SZ(stops); i++) if (!strcmp(t, stops[i])) return 1;
    return 0;
}

/* 提取关键词：ASCII 单词 + 中文二元组，过滤高频停用词 */
static int TokenizeText(const char* s, char toks[][16], int max) {
    int n = 0;
    const char* p = s ? s : "";
    while (*p && n < max) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x80) {
            if (isalnum(c)) {
                char w[16];
                int j = 0;
                while (*p && (unsigned char)*p < 0x80 &&
                       (isalnum((unsigned char)*p) || *p == '_' || *p == '-') && j < 15) {
                    w[j++] = (char)tolower((unsigned char)*p);
                    p++;
                }
                w[j] = 0;
                if (j >= 2) { CopyS(toks[n], 16, w); n++; }
            } else {
                p++;
            }
        } else {
            int l1 = Utf8CharLen(c);
            if (l1 < 1 || l1 > 15) l1 = 1;
            if (p[l1] && (unsigned char)p[l1] >= 0x80) {
                int l2 = Utf8CharLen((unsigned char)p[l1]);
                if (l2 < 1) l2 = 1;
                if (l1 + l2 < 16) {
                    char bg[16];
                    memcpy(bg, p, (size_t)l1);
                    memcpy(bg + l1, p + l1, (size_t)l2);
                    bg[l1 + l2] = 0;
                    if (!IsStopBigram(bg)) { CopyS(toks[n], 16, bg); n++; }
                }
            }
            p += l1;
        }
    }
    return n;
}

static int KeywordOverlap(const char* a, const char* b) {
    char ta[64][16], tb[64][16];
    int na, nb, i, j, ov = 0;
    if (!a || !a[0] || !b || !b[0]) return 0;
    na = TokenizeText(a, ta, 64);
    nb = TokenizeText(b, tb, 64);
    for (i = 0; i < na; i++) {
        for (j = 0; j < nb; j++) {
            if (!strcmp(ta[i], tb[j])) { ov++; break; }
        }
    }
    return ov;
}

static void BuildSuggestedLabel(const char* code, const char* desc, const char* labelArg,
                                const char* evid, char* out, size_t cap) {
    char dd[128];
    if (labelArg && labelArg[0]) { ClipUtf8(out, cap, labelArg, 180); return; }
    dd[0] = 0;
    if (desc && desc[0]) ClipUtf8(dd, sizeof(dd), desc, 60);
    if (code && code[0] && dd[0]) {
        _snprintf(out, cap, "%s %s", code, dd); out[cap - 1] = 0;
    } else if (code && code[0]) {
        CopyS(out, cap, code);
    } else if (dd[0]) {
        CopyS(out, cap, dd);
    } else if (evid && evid[0]) {
        _snprintf(out, cap, "物证 %s", evid); out[cap - 1] = 0;
    } else {
        CopyS(out, cap, "物证");
    }
}

/* ---------------- 证据记录读取 ---------------- */

typedef struct {
    char id[160];
    char case_id[160];
    char code[160];
    char type[160];
    char status[80];
    char desc[2048];
    char collected_at[64];
    char hash[160];
    char source[256];
} EvRow;

static void EvRowFromStmt(sqlite3_stmt* st, EvRow* r) {
    memset(r, 0, sizeof(*r));
    CopyS(r->id, sizeof(r->id), Txt(st, 0));
    CopyS(r->case_id, sizeof(r->case_id), Txt(st, 1));
    CopyS(r->code, sizeof(r->code), Txt(st, 2));
    CopyS(r->type, sizeof(r->type), Txt(st, 3));
    CopyS(r->status, sizeof(r->status), Txt(st, 4));
    CopyS(r->desc, sizeof(r->desc), Txt(st, 5));
    CopyS(r->collected_at, sizeof(r->collected_at), Txt(st, 6));
    CopyS(r->hash, sizeof(r->hash), Txt(st, 7));
    CopyS(r->source, sizeof(r->source), Txt(st, 8));
}

/* 优先按 id 查；找不到时按编号（可限定案件）查。调用方已持有锁。 */
static int LoadEvidenceRow(const char* ev_in, const char* case_hint, EvRow* out) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    static const char* sql =
        "SELECT id,COALESCE(case_id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),"
        "COALESCE(description,''),COALESCE(collected_at,''),COALESCE(hash,''),COALESCE(source,'') "
        "FROM evidence WHERE ";
    char q[512];
    if (!ev_in || !ev_in[0] || !out) return 0;
    _snprintf(q, sizeof(q), "%s id=? LIMIT 1", sql); q[sizeof(q) - 1] = 0;
    if (S.prepare_v2(g_db, q, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev_in, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) { EvRowFromStmt(st, out); found = 1; }
        S.finalize(st);
    }
    if (found) return 1;
    st = NULL;
    _snprintf(q, sizeof(q), "%s code=? AND (?='' OR case_id=?) ORDER BY created_at DESC, rowid DESC LIMIT 1", sql);
    q[sizeof(q) - 1] = 0;
    if (S.prepare_v2(g_db, q, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev_in, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, case_hint ? case_hint : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 3, case_hint ? case_hint : "", -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) { EvRowFromStmt(st, out); found = 1; }
        S.finalize(st);
    }
    return found;
}

static char* FindCaseForEvidence(const char* evid, const char* case_arg) {
    char* r = NULL;
    const char* ps[1];
    if (!evid || !evid[0]) return NULL;
    ps[0] = evid;
    if (case_arg && case_arg[0]) {
        r = ResolveCaseId(case_arg);
        if (r && r[0]) return r;
        free(r);
    }
    r = DbScalar("SELECT COALESCE(case_id,'') FROM scene_annotations WHERE evidence_id=? AND COALESCE(case_id,'')<>'' ORDER BY created_at DESC, rowid DESC LIMIT 1", ps, 1);
    if (r && r[0]) return r;
    free(r);
    r = DbScalar("SELECT COALESCE(case_id,'') FROM mobile_captures WHERE evidence_id=? AND COALESCE(case_id,'')<>'' ORDER BY created_at DESC LIMIT 1", ps, 1);
    if (r && r[0]) return r;
    free(r);
    r = DbScalar("SELECT COALESCE(case_id,'') FROM ingested_files WHERE linked_module='evidence' AND linked_id=? AND COALESCE(case_id,'')<>'' ORDER BY created_at DESC LIMIT 1", ps, 1);
    if (r && r[0]) return r;
    free(r);
    return NULL;
}

/* 证据关联的文书匹配：同案 + 证据编号或描述关键词出现在标题/正文里 */
static int DocMatches(const char* code, const char* desc, const char* title, const char* content) {
    char dclip[1024];
    if (!title) title = "";
    if (!content) content = "";
    if (code && code[0] && (StrContainsCI(title, code) || StrContainsCI(content, code))) return 1;
    if (!desc || !desc[0]) return 0;
    ClipUtf8(dclip, sizeof(dclip), desc, 800);
    if (strlen(dclip) >= 6 && (strstr(title, dclip) || strstr(content, dclip))) return 1;
    if (KeywordOverlap(dclip, title) > 0) return 1;
    if (KeywordOverlap(dclip, content) > 0) return 1;
    return 0;
}

static int TimelineMatches(const char* code, const char* evid, const char* desc, const char* kind, const char* detail) {
    char dclip[1024];
    if (!kind) kind = "";
    if (!detail) detail = "";
    if (code && code[0] && (StrContainsCI(detail, code) || StrContainsCI(kind, code))) return 1;
    if (evid && evid[0] && StrContainsCI(detail, evid)) return 1;
    if (desc && desc[0]) {
        ClipUtf8(dclip, sizeof(dclip), desc, 800);
        if (strlen(dclip) >= 6 && (strstr(detail, dclip) || strstr(kind, dclip))) return 1;
        if (KeywordOverlap(dclip, detail) > 0) return 1;
    }
    return 0;
}

/* ---------------- 1. evidence.context ---------------- */

static char* HandleEvidenceContext(cJSON* args, const char* user) {
    const char* ev_arg = JStrAny(args, "evidence_id", "evidenceId", "id");
    const char* case_arg = JStrAny(args, "case_id", "caseId", NULL);
    EvRow ev;
    char caseid[160] = "";
    char* found_case = NULL;
    cJSON* root = NULL;
    cJSON* evobj = NULL;
    cJSON* photos = NULL;
    cJSON* items = NULL;
    cJSON* docs = NULL;
    cJSON* timeline = NULL;
    cJSON* stats = NULL;
    sqlite3_stmt* st = NULL;
    int cap_n = 0, ing_n = 0, placed_n = 0, unplaced_n = 0, doc_n = 0, tl_n = 0;
    (void)user;
    if (!ev_arg[0]) return FailJson("缺少 evidence_id");
    AnchorEnsureTables();
    DbLock();
    if (!g_db) { DbUnlock(); return FailJson("数据库未就绪"); }
    memset(&ev, 0, sizeof(ev));
    if (!LoadEvidenceRow(ev_arg, case_arg, &ev)) {
        DbUnlock();
        return FailJson("证据不存在");
    }
    if (ev.case_id[0]) CopyS(caseid, sizeof(caseid), ev.case_id);
    else {
        found_case = FindCaseForEvidence(ev.id, case_arg);
        if (found_case && found_case[0]) CopyS(caseid, sizeof(caseid), found_case);
        else if (case_arg[0]) {
            free(found_case);
            found_case = ResolveCaseId(case_arg);
            if (found_case && found_case[0]) CopyS(caseid, sizeof(caseid), found_case);
        }
    }
    free(found_case);
    found_case = NULL;

    root = cJSON_CreateObject();
    if (!root) { DbUnlock(); return FailJson("内存不足"); }
    cJSON_AddBoolToObject(root, "ok", 1);
    evobj = cJSON_CreateObject();
    cJSON_AddStringToObject(evobj, "id", ev.id);
    cJSON_AddStringToObject(evobj, "case_id", caseid);
    cJSON_AddStringToObject(evobj, "code", ev.code);
    cJSON_AddStringToObject(evobj, "type", ev.type);
    cJSON_AddStringToObject(evobj, "status", ev.status);
    cJSON_AddStringToObject(evobj, "description", ev.desc);
    cJSON_AddStringToObject(evobj, "collected_at", ev.collected_at);
    cJSON_AddStringToObject(evobj, "hash", ev.hash);
    cJSON_AddStringToObject(evobj, "source", ev.source);
    {
        char itext[2304];
        const char* ik;
        _snprintf(itext, sizeof(itext), "%s %s %s", ev.type, ev.code, ev.desc);
        itext[sizeof(itext) - 1] = 0;
        ik = InferKindFromText(itext);
        cJSON_AddStringToObject(evobj, "suggested_kind", ik);
    }
    {
        char slabel[256];
        BuildSuggestedLabel(ev.code, ev.desc, "", ev.id, slabel, sizeof(slabel));
        cJSON_AddStringToObject(evobj, "suggested_label", slabel);
    }
    cJSON_AddItemToObject(root, "evidence", evobj);

    /* 已落位锚点（最新一条） */
    {
        char sql[1024];
        cJSON* anchor = NULL;
        _snprintf(sql, sizeof(sql),
            "SELECT %s FROM scene_annotations WHERE evidence_id=? AND (?='' OR case_id=?) "
            "AND x>=0 AND y>=0 AND z>=0 AND LOWER(COALESCE(status,'')) NOT IN ('unplaced') "
            "ORDER BY created_at DESC, rowid DESC LIMIT 1", g_ann_cols);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, caseid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, caseid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { anchor = AnnFromStmt(st); placed_n = 1; }
            S.finalize(st);
            st = NULL;
        }
        cJSON_AddItemToObject(root, "anchor", anchor ? anchor : cJSON_CreateNull());
    }

    /* 未落位自动标注 */
    {
        char sql[1024];
        cJSON* arr = cJSON_CreateArray();
        _snprintf(sql, sizeof(sql),
            "SELECT %s FROM scene_annotations WHERE evidence_id=? AND (?='' OR case_id=?) "
            "AND (LOWER(COALESCE(status,''))='unplaced' OR x<0 OR y<0 OR z<0 OR x IS NULL OR y IS NULL OR z IS NULL) "
            "ORDER BY created_at DESC, rowid DESC LIMIT 20", g_ann_cols);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, caseid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, caseid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* a = AnnFromStmt(st);
                if (a) { cJSON_AddItemToArray(arr, a); unplaced_n++; }
            }
            S.finalize(st);
            st = NULL;
        }
        cJSON_AddItemToObject(root, "unplaced_annotations", arr);
    }

    /* 现场照片 / 关联附件 */
    photos = cJSON_CreateObject();
    items = cJSON_CreateArray();
    if (S.prepare_v2(g_db,
            "SELECT COUNT(*) FROM mobile_captures WHERE evidence_id=? OR (COALESCE(evidence_code,'')<>'' AND evidence_code=?)",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, ev.code, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) cap_n = S.column_int(st, 0);
        S.finalize(st);
        st = NULL;
    }
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(NULLIF(title,''),NULLIF(file_path,''),COALESCE(NULLIF(evidence_code,''),''),id),'mobile_capture' "
            "FROM mobile_captures WHERE evidence_id=? OR (COALESCE(evidence_code,'')<>'' AND evidence_code=?) "
            "ORDER BY created_at DESC LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, ev.code, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* it = cJSON_CreateObject();
            char nm[260];
            ClipUtf8(nm, sizeof(nm), Txt(st, 0), 180);
            cJSON_AddStringToObject(it, "name", nm);
            cJSON_AddStringToObject(it, "source", "mobile_capture");
            cJSON_AddItemToArray(items, it);
        }
        S.finalize(st);
        st = NULL;
    }
    if (S.prepare_v2(g_db,
            "SELECT COUNT(*) FROM ingested_files WHERE linked_module='evidence' AND linked_id=? AND COALESCE(status,'')<>'error'",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) ing_n = S.column_int(st, 0);
        S.finalize(st);
        st = NULL;
    }
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(NULLIF(title,''),NULLIF(name,''),id) FROM ingested_files "
            "WHERE linked_module='evidence' AND linked_id=? AND COALESCE(status,'')<>'error' "
            "ORDER BY created_at DESC LIMIT 20",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, ev.id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* it = cJSON_CreateObject();
            char nm[260];
            ClipUtf8(nm, sizeof(nm), Txt(st, 0), 180);
            cJSON_AddStringToObject(it, "name", nm);
            cJSON_AddStringToObject(it, "source", "ingest");
            cJSON_AddItemToArray(items, it);
        }
        S.finalize(st);
        st = NULL;
    }
    cJSON_AddNumberToObject(photos, "captures", cap_n);
    cJSON_AddNumberToObject(photos, "ingest", ing_n);
    cJSON_AddItemToObject(photos, "items", items);
    cJSON_AddItemToObject(root, "photos", photos);

    /* 关联文书：同案 + 证据编号/描述关键词匹配 */
    docs = cJSON_CreateArray();
    if (caseid[0] && S.prepare_v2(g_db,
            "SELECT id,COALESCE(type,''),COALESCE(title,''),COALESCE(status,''),COALESCE(content,''),COALESCE(created_at,'') "
            "FROM documents WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT 150",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && doc_n < 10) {
            const char* title_raw = Txt(st, 2);
            const char* content_raw = Txt(st, 4);
            char title[300], content[4096];
            ClipUtf8(title, sizeof(title), title_raw, 240);
            ClipUtf8(content, sizeof(content), content_raw, 3800);
            if (!DocMatches(ev.code, ev.desc, title, content)) continue;
            {
                cJSON* d = cJSON_CreateObject();
                char sum[260];
                SquashText(sum, sizeof(sum), content_raw, 200);
                cJSON_AddStringToObject(d, "id", Txt(st, 0));
                cJSON_AddStringToObject(d, "type", Txt(st, 1));
                cJSON_AddStringToObject(d, "title", title);
                cJSON_AddStringToObject(d, "status", Txt(st, 3));
                cJSON_AddStringToObject(d, "created_at", Txt(st, 5));
                cJSON_AddStringToObject(d, "summary", sum);
                cJSON_AddItemToArray(docs, d);
                doc_n++;
            }
        }
        S.finalize(st);
        st = NULL;
    }
    cJSON_AddItemToObject(root, "documents", docs);

    /* 关联时间线（最近 8 条） */
    timeline = cJSON_CreateArray();
    if (caseid[0] && S.prepare_v2(g_db,
            "SELECT COALESCE(at,''),COALESCE(kind,''),COALESCE(detail,'') FROM case_events "
            "WHERE case_id=? ORDER BY seq DESC LIMIT 300",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && tl_n < 8) {
            char detail_full[1024], detail_out[300], kind[80];
            ClipUtf8(detail_full, sizeof(detail_full), Txt(st, 2), 900);
            ClipUtf8(kind, sizeof(kind), Txt(st, 1), 60);
            if (!TimelineMatches(ev.code, ev.id, ev.desc, kind, detail_full)) continue;
            ClipUtf8(detail_out, sizeof(detail_out), detail_full, 220);
            {
                cJSON* t = cJSON_CreateObject();
                cJSON_AddStringToObject(t, "at", Txt(st, 0));
                cJSON_AddStringToObject(t, "kind", kind);
                cJSON_AddStringToObject(t, "detail", detail_out);
                cJSON_AddItemToArray(timeline, t);
                tl_n++;
            }
        }
        S.finalize(st);
        st = NULL;
    }
    cJSON_AddItemToObject(root, "timeline", timeline);

    /* 统计 */
    stats = cJSON_CreateObject();
    cJSON_AddNumberToObject(stats, "placed_anchor", placed_n);
    cJSON_AddNumberToObject(stats, "unplaced_annotations", unplaced_n);
    cJSON_AddNumberToObject(stats, "captures", cap_n);
    cJSON_AddNumberToObject(stats, "ingest", ing_n);
    cJSON_AddNumberToObject(stats, "photos_total", cap_n + ing_n);
    cJSON_AddNumberToObject(stats, "documents", doc_n);
    cJSON_AddNumberToObject(stats, "timeline", tl_n);
    {
        int ann_total = 0;
        if (caseid[0] && S.prepare_v2(g_db, "SELECT COUNT(*) FROM scene_annotations WHERE case_id=?", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) ann_total = S.column_int(st, 0);
            S.finalize(st);
            st = NULL;
        }
        cJSON_AddNumberToObject(stats, "case_annotation_count", ann_total);
    }
    cJSON_AddItemToObject(root, "stats", stats);
    DbUnlock();
    return PrintRoot(root);
}

/* ---------------- 5. scene.anchor.evidence_list ---------------- */

static char* HandleEvidenceList(cJSON* args, const char* user) {
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    const char* q = JStrP(args, "q");
    char* caseid = NULL;
    cJSON* root = NULL;
    cJSON* arr = NULL;
    sqlite3_stmt* st = NULL;
    (void)user;
    if (!case_in[0]) return FailJson("缺少 case_id");
    AnchorEnsureTables();
    caseid = ResolveCaseId(case_in);
    if (!caseid) return FailJson("案件不存在");
    DbLock();
    if (!g_db) { DbUnlock(); free(caseid); return FailJson("数据库未就绪"); }
    root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", caseid);
    arr = cJSON_CreateArray();
    if (S.prepare_v2(g_db,
            "SELECT e.id,COALESCE(e.code,''),COALESCE(e.type,''),COALESCE(e.status,''),"
            "COALESCE(e.description,''),COALESCE(e.collected_at,''),"
            "EXISTS(SELECT 1 FROM scene_annotations a WHERE a.case_id=e.case_id AND a.evidence_id=e.id "
            "AND a.x>=0 AND a.y>=0 AND a.z>=0 AND LOWER(COALESCE(a.status,'')) NOT IN ('unplaced')) "
            "FROM evidence e WHERE e.case_id=? ORDER BY e.collected_at DESC, e.rowid DESC LIMIT 300",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            const char* id = Txt(st, 0);
            const char* code = Txt(st, 1);
            const char* type = Txt(st, 2);
            const char* status = Txt(st, 3);
            const char* desc = Txt(st, 4);
            const char* collected = Txt(st, 5);
            int anchored = S.column_int(st, 6) ? 1 : 0;
            char itext[2304], slabel[256], sdesc[300], ik[32];
            cJSON* it;
            if (q && q[0]) {
                if (!StrContainsCI(id, q) && !StrContainsCI(code, q) && !StrContainsCI(desc, q)) continue;
            }
            _snprintf(itext, sizeof(itext), "%s %s %s", type, code, desc);
            itext[sizeof(itext) - 1] = 0;
            CopyS(ik, sizeof(ik), InferKindFromText(itext));
            BuildSuggestedLabel(code, desc, "", id, slabel, sizeof(slabel));
            SquashText(sdesc, sizeof(sdesc), desc, 200);
            it = cJSON_CreateObject();
            cJSON_AddStringToObject(it, "id", id);
            cJSON_AddStringToObject(it, "code", code);
            cJSON_AddStringToObject(it, "type", type);
            cJSON_AddStringToObject(it, "status", status);
            cJSON_AddStringToObject(it, "description", sdesc);
            cJSON_AddStringToObject(it, "collected_at", collected);
            cJSON_AddBoolToObject(it, "anchored", anchored);
            cJSON_AddStringToObject(it, "suggested_kind", ik);
            cJSON_AddStringToObject(it, "suggested_label", slabel);
            cJSON_AddItemToArray(arr, it);
        }
        S.finalize(st);
        st = NULL;
    }
    cJSON_AddItemToObject(root, "items", arr);
    DbUnlock();
    free(caseid);
    return PrintRoot(root);
}

/* ---------------- 推荐算法（规则 + AI） ---------------- */

typedef struct {
    double x, y, z, conf;
    char reason[420];
    char label[220];
    char kind[32];
    char source[32];
    char ann_id[96];
} Cand;

static int NearXYZ(double x1, double y1, double z1, double x2, double y2, double z2, double d) {
    double dx = x1 - x2, dy = y1 - y2, dz = z1 - z2;
    return (dx * dx + dy * dy + dz * dz) <= d * d;
}

static void SortCands(Cand* a, int n) {
    int i, j;
    for (i = 1; i < n; i++) {
        Cand key = a[i];
        j = i - 1;
        while (j >= 0 && a[j].conf < key.conf) { a[j + 1] = a[j]; j--; }
        a[j + 1] = key;
    }
}

static void CandToJson(cJSON* obj, const Cand* c) {
    cJSON_AddNumberToObject(obj, "x", c->x);
    cJSON_AddNumberToObject(obj, "y", c->y);
    cJSON_AddNumberToObject(obj, "z", c->z);
    cJSON_AddNumberToObject(obj, "confidence", c->conf);
    cJSON_AddStringToObject(obj, "reason", c->reason);
    cJSON_AddStringToObject(obj, "suggested_label", c->label);
    cJSON_AddStringToObject(obj, "annotation_kind", c->kind);
    cJSON_AddStringToObject(obj, "source", c->source);
    if (c->ann_id[0]) cJSON_AddStringToObject(obj, "source_annotation_id", c->ann_id);
}

/* 在 AI 文本里截取 JSON 并解析 */
static cJSON* ParseAiJson(const char* raw) {
    cJSON* root = NULL;
    const char* p;
    const char* a;
    const char* b;
    const char* last_b;
    char* buf;
    size_t n;
    if (!raw) return NULL;
    p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    root = cJSON_Parse(p);
    if (root) return root;
    /* 找首个 '[' 或 '{'，以及对应的最后一个闭合符 */
    a = NULL; b = NULL; last_b = NULL;
    {
        const char* p1 = strchr(p, '[');
        const char* p2 = strchr(p, '{');
        if (p1 && (!p2 || p1 < p2)) { a = p1; b = "]"; }
        else if (p2) { a = p2; b = "}"; }
    }
    if (!a || !b) return NULL;
    for (p = a; *p; p++) if (*p == b[0]) last_b = p;
    if (!last_b || last_b <= a) return NULL;
    n = (size_t)(last_b - a + 1);
    buf = (char*)malloc(n + 1);
    if (!buf) return NULL;
    memcpy(buf, a, n);
    buf[n] = 0;
    root = cJSON_Parse(buf);
    free(buf);
    return root;
}

static int ParseAiCandidates(const char* raw, const char* fallbackLabel, const char* fallbackKind,
                             Cand* out, int maxOut) {
    cJSON* root = NULL;
    cJSON* arr = NULL;
    int n = 0, i, sz;
    if (!raw || !raw[0]) return 0;
    root = ParseAiJson(raw);
    if (!root) return 0;
    if (cJSON_IsArray(root)) arr = root;
    else if (cJSON_IsObject(root)) {
        cJSON* cs = JItem(root, "candidates");
        if (cs && cJSON_IsArray(cs)) arr = cs;
        else if (JItem(root, "x")) arr = root; /* 单个候选对象 */
    }
    if (!arr) { cJSON_Delete(root); return 0; }
    sz = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 1;
    for (i = 0; i < sz && n < maxOut; i++) {
        cJSON* it = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, i) : arr;
        double x, y, z, conf = 0.5;
        cJSON* ci;
        Cand c;
        int j;
        if (!it || !cJSON_IsObject(it)) continue;
        if (!JNumStrict(it, "x", &x) || !JNumStrict(it, "y", &y) || !JNumStrict(it, "z", &z)) continue;
        if (x < 0 || x > 1 || y < 0 || y > 1 || z < 0 || z > 1) continue;
        ci = JItem(it, "confidence");
        if (ci) {
            double cv;
            if (JNumStrict(it, "confidence", &cv)) {
                if (cv > 1.0 && cv <= 100.0) cv /= 100.0;
                if (cv >= 0 && cv <= 1) conf = cv;
            }
        }
        memset(&c, 0, sizeof(c));
        c.x = Clamp01(x); c.y = Clamp01(y); c.z = Clamp01(z); c.conf = Clamp01(conf);
        {
            const char* r = JStrP(it, "reason");
            char rtmp[512];
            ClipUtf8(rtmp, sizeof(rtmp), r[0] ? r : "AI 结合现场标注与物证描述推荐", 320);
            CopyS(c.reason, sizeof(c.reason), rtmp);
        }
        {
            const char* sl = JStrP(it, "suggested_label");
            CopyS(c.label, sizeof(c.label), sl[0] ? sl : fallbackLabel);
        }
        {
            const char* k = JStrAny(it, "annotation_kind", "kind", NULL);
            CopyS(c.kind, sizeof(c.kind), KindFromRaw(k, fallbackKind));
        }
        CopyS(c.source, sizeof(c.source), "ai");
        c.ann_id[0] = 0;
        for (j = 0; j < n; j++) {
            if (NearXYZ(c.x, c.y, c.z, out[j].x, out[j].y, out[j].z, 0.025)) break;
        }
        if (j >= n) out[n++] = c;
    }
    cJSON_Delete(root);
    return n;
}

static const char* g_anchor_ai_system =
    "你是刑侦现场三维空间分析助手。任务：根据现场已有三维标注、现场模型尺寸和卷宗物证描述，为指定物证推荐最多3个最可能的空间落位候选。"
    "坐标必须使用归一化场景坐标：x（左右）0~1，z（前后）0~1，y（高度）0~1（0为地面，1为最高），禁止输出范围外坐标。"
    "优先参考同案已有标注的位置、类别和标签；相似对象可以在其附近推荐。没有把握时给出保守候选并降低 confidence，不得编造不存在的现场结构。"
    "只输出严格 JSON 数组，不要任何解释、Markdown 或代码块标记。数组元素格式："
    "[{\"x\":0.52,\"y\":0.18,\"z\":0.37,\"confidence\":0.72,\"reason\":\"中文理由\",\"suggested_label\":\"物证标签\",\"annotation_kind\":\"evidence\"}]。"
    "annotation_kind 只能取 evidence/footprint/tool/body/camera/trace/vehicle/weapon/document/photo/video/audio/witness/fingerprint/blood/phone/computer/other 之一。最多3个候选。";

static char* HandleRecommend(cJSON* args, const char* user) {
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    const char* ev_in = JStrAny(args, "evidence_id", "evidenceId", "id");
    const char* desc_arg = JStrP(args, "description");
    const char* label_arg = JStrP(args, "label");
    const char* kind_arg = JStrP(args, "kind");
    int use_ai = JBool(args, "use_ai", 1);
    char* caseid = NULL;
    cJSON* root = NULL;
    cJSON* placed = NULL;
    cJSON* docs = NULL;
    cJSON* modelinfo = NULL;
    cJSON* finalArr = NULL;
    EvRow ev;
    char evid[160] = "", case_title[256] = "", case_no[160] = "", case_summary[512] = "";
    char ev_text[2048] = "", suggested_label[256] = "", ekind[32] = "evidence";
    Cand ruleCand[8];
    Cand aiCand[3];
    Cand finalCand[8];
    int ruleN = 0, aiN = 0, finalN = 0, ai_used = 0;
    int i, j;
    sqlite3_stmt* st = NULL;
    char* prompt_str = NULL;

    AnchorEnsureTables();
    memset(&ev, 0, sizeof(ev));
    memset(ruleCand, 0, sizeof(ruleCand));
    memset(aiCand, 0, sizeof(aiCand));
    memset(finalCand, 0, sizeof(finalCand));

    DbLock();
    if (!g_db) { DbUnlock(); return FailJson("数据库未就绪"); }

    /* 若只给了 evidence_id，先推断案件 */
    if (!case_in[0] && ev_in[0]) {
        EvRow tmp;
        memset(&tmp, 0, sizeof(tmp));
        if (LoadEvidenceRow(ev_in, "", &tmp)) {
            if (tmp.case_id[0]) caseid = _strdup(tmp.case_id);
        }
    }
    if (!caseid) caseid = ResolveCaseId(case_in[0] ? case_in : "");
    if (!caseid && ev_in[0]) caseid = FindCaseForEvidence(ev_in, case_in[0] ? case_in : "");
    if (!caseid) {
        DbUnlock();
        return FailJson(case_in[0] ? "案件不存在" : "缺少 case_id");
    }
    if (ev_in[0]) {
        if (LoadEvidenceRow(ev_in, caseid, &ev)) {
            if (ev.case_id[0] && strcmp(ev.case_id, caseid) != 0) {
                /* 证据不属于该案件时忽略证据信息 */
                memset(&ev, 0, sizeof(ev));
            } else {
                CopyS(evid, sizeof(evid), ev.id);
            }
        }
    }
    if (ev_in[0] && !evid[0] && !desc_arg[0] && !label_arg[0]) {
        DbUnlock();
        free(caseid);
        return FailJson("证据不存在");
    }
    /* 案件信息 */
    if (S.prepare_v2(g_db, "SELECT COALESCE(title,''),COALESCE(case_no,''),COALESCE(summary,'') FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            CopyS(case_title, sizeof(case_title), Txt(st, 0));
            CopyS(case_no, sizeof(case_no), Txt(st, 1));
            CopyS(case_summary, sizeof(case_summary), Txt(st, 2));
        }
        S.finalize(st);
        st = NULL;
    }
    /* 证据文本 */
    CopyS(ev_text, sizeof(ev_text), desc_arg[0] ? desc_arg : ev.desc);
    BuildSuggestedLabel(ev.code, ev_text, label_arg, ev_in[0] ? ev_in : evid, suggested_label, sizeof(suggested_label));
    {
        char itext[2304];
        _snprintf(itext, sizeof(itext), "%s %s %s %s", ev.type, ev.code, ev_text, label_arg[0] ? label_arg : "");
        itext[sizeof(itext) - 1] = 0;
        CopyS(ekind, sizeof(ekind), kind_arg[0] ? KindFromRaw(kind_arg, InferKindFromText(itext)) : InferKindFromText(itext));
    }

    /* 现场同案已落位标注 */
    placed = cJSON_CreateArray();
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(evidence_id,''),COALESCE(kind,''),COALESCE(label,''),COALESCE(x,-1),COALESCE(y,-1),COALESCE(z,-1),COALESCE(note,''),COALESCE(created_at,'') "
            "FROM scene_annotations WHERE case_id=? AND x>=0 AND y>=0 AND z>=0 AND LOWER(COALESCE(status,'')) NOT IN ('unplaced') "
            "ORDER BY created_at DESC, rowid DESC LIMIT 80",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* a = cJSON_CreateObject();
            char nt[200];
            ClipUtf8(nt, sizeof(nt), Txt(st, 7), 160);
            cJSON_AddStringToObject(a, "id", Txt(st, 0));
            cJSON_AddStringToObject(a, "evidence_id", Txt(st, 1));
            cJSON_AddStringToObject(a, "kind", Txt(st, 2));
            cJSON_AddStringToObject(a, "label", Txt(st, 3));
            cJSON_AddNumberToObject(a, "x", ColD(st, 4));
            cJSON_AddNumberToObject(a, "y", ColD(st, 5));
            cJSON_AddNumberToObject(a, "z", ColD(st, 6));
            cJSON_AddStringToObject(a, "note", nt);
            cJSON_AddStringToObject(a, "created_at", Txt(st, 8));
            cJSON_AddItemToArray(placed, a);
        }
        S.finalize(st);
        st = NULL;
    }
    /* 同案文书片段（供 AI 参考） */
    docs = cJSON_CreateArray();
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(type,''),COALESCE(title,''),COALESCE(content,'') FROM documents WHERE case_id=? "
            "ORDER BY created_at DESC, rowid DESC LIMIT 30",
            -1, &st, NULL) == SQLITE_OK) {
        int dn = 0;
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && dn < 8) {
            char title[200], sum[260], content[2048];
            ClipUtf8(title, sizeof(title), Txt(st, 1), 160);
            ClipUtf8(content, sizeof(content), Txt(st, 2), 1600);
            if (ev.code[0] || ev_text[0]) {
                if (!DocMatches(ev.code, ev_text, title, content)) continue;
            } else if (dn >= 3) break;
            SquashText(sum, sizeof(sum), Txt(st, 2), 180);
            {
                cJSON* d = cJSON_CreateObject();
                cJSON_AddStringToObject(d, "type", Txt(st, 0));
                cJSON_AddStringToObject(d, "title", title);
                cJSON_AddStringToObject(d, "summary", sum);
                cJSON_AddItemToArray(docs, d);
                dn++;
            }
        }
        S.finalize(st);
        st = NULL;
    }
    /* 现场模型尺寸 */
    modelinfo = cJSON_CreateObject();
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(id,''),COALESCE(name,''),COALESCE(CAST(real_length AS TEXT),''),COALESCE(CAST(real_width AS TEXT),''),COALESCE(CAST(real_height AS TEXT),'') "
            "FROM scene_models WHERE case_id=? ORDER BY created_at DESC LIMIT 1",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            cJSON_AddStringToObject(modelinfo, "id", Txt(st, 0));
            cJSON_AddStringToObject(modelinfo, "name", Txt(st, 1));
            cJSON_AddStringToObject(modelinfo, "real_length", Txt(st, 2));
            cJSON_AddStringToObject(modelinfo, "real_width", Txt(st, 3));
            cJSON_AddStringToObject(modelinfo, "real_height", Txt(st, 4));
        }
        S.finalize(st);
        st = NULL;
    }
    DbUnlock();

    /* ---- 规则候选：匹配同案已有落位标注 ---- */
    {
        int annN = cJSON_GetArraySize(placed);
        double sk_sumx = 0, sk_sumy = 0, sk_sumz = 0;
        int sk_cnt = 0;
        for (i = 0; i < annN; i++) {
            cJSON* a = cJSON_GetArrayItem(placed, i);
            const char* aid = JStrP(a, "id");
            const char* aevid = JStrP(a, "evidence_id");
            const char* akind = JStrP(a, "kind");
            const char* alabel = JStrP(a, "label");
            const char* anote = JStrP(a, "note");
            double ax = 0, ay = 0, az = 0;
            double score = 0.28;
            int matched = 0, sameEv = 0, sameKind = 0, genericKind = 0, codeHit = 0, descHit = 0, ov = 0;
            char atxt[1024], reason[420];
            JNumStrict(a, "x", &ax); JNumStrict(a, "y", &ay); JNumStrict(a, "z", &az);
            if (ax < 0 || ax > 1 || ay < 0 || ay > 1 || az < 0 || az > 1) continue;
            _snprintf(atxt, sizeof(atxt), "%s %s %s %s", akind, alabel, anote, aevid);
            atxt[sizeof(atxt) - 1] = 0;
            sameEv = (evid[0] && aevid[0] && !strcmp(evid, aevid));
            sameKind = (akind[0] && !_stricmp(akind, ekind));
            genericKind = (sameKind && _stricmp(ekind, "evidence") == 0);
            if (sameEv) { score += 0.32; matched = 1; }
            if (ev.code[0] && StrContainsCI(atxt, ev.code)) { score += 0.30; matched = 1; codeHit = 1; }
            if (evid[0] && aevid[0] && !strcmp(evid, aevid)) { /* sameEv 已加分 */ }
            if (sameKind) {
                if (genericKind) score += 0.08;
                else { score += 0.20; matched = 1; }
            }
            if (ev_text[0]) {
                char dclip[300];
                ClipUtf8(dclip, sizeof(dclip), ev_text, 240);
                if (strlen(dclip) >= 6 && (strstr(atxt, dclip) || (strlen(alabel) >= 6 && strstr(ev_text, alabel)))) {
                    score += 0.15; matched = 1; descHit = 1;
                }
                ov = KeywordOverlap(ev_text, atxt);
                if (ov > 0) {
                    score += ov * 0.08 > 0.25 ? 0.25 : ov * 0.08;
                    matched = 1;
                }
            }
            if (sameKind && !genericKind) { sk_sumx += ax; sk_sumy += ay; sk_sumz += az; sk_cnt++; }
            if (!matched) continue;
            if (sameEv) {
                _snprintf(reason, sizeof(reason), "该物证已在 3D 现场落位（标注「%s」），可作为更新或核对参考", alabel[0] ? alabel : aid);
            } else {
                char lshort[80];
                ClipUtf8(lshort, sizeof(lshort), alabel[0] ? alabel : aid, 60);
                _snprintf(reason, sizeof(reason), "同案现场标注「%s」：%s%s%s%s",
                          lshort,
                          codeHit ? "编号匹配" : "",
                          codeHit && (sameKind || ov > 0 || descHit) ? "、" : "",
                          (sameKind && !genericKind) ? "同类物证" : (ov > 0 || descHit ? "描述关键词相近" : ""),
                          (codeHit && !sameKind && ov == 0 && !descHit) ? "" : "");
                if (ov > 0 && codeHit) {
                    size_t l = strlen(reason);
                    _snprintf(reason + l, sizeof(reason) - l, "（关键词重合 %d 个）", ov);
                } else if (ov > 0 && !sameKind && !codeHit) {
                    size_t l = strlen(reason);
                    _snprintf(reason + l, sizeof(reason) - l, "（关键词重合 %d 个）", ov);
                }
            }
            if (ruleN < 8) {
                Cand c;
                memset(&c, 0, sizeof(c));
                c.x = Clamp01(ax); c.y = Clamp01(ay); c.z = Clamp01(az);
                c.conf = score > 0.95 ? 0.95 : score;
                CopyS(c.reason, sizeof(c.reason), reason);
                CopyS(c.label, sizeof(c.label), suggested_label);
                CopyS(c.kind, sizeof(c.kind), KindFromRaw(akind, ekind));
                CopyS(c.source, sizeof(c.source), sameEv ? "existing" : "rule");
                CopyS(c.ann_id, sizeof(c.ann_id), aid);
                ruleCand[ruleN++] = c;
            }
        }
        SortCands(ruleCand, ruleN);
        /* 去重并只取前 3 个规则候选 */
        {
            Cand uniq[3];
            int un = 0;
            for (i = 0; i < ruleN && un < 3; i++) {
                int dup = 0;
                for (j = 0; j < un; j++) if (NearXYZ(ruleCand[i].x, ruleCand[i].y, ruleCand[i].z, uniq[j].x, uniq[j].y, uniq[j].z, 0.025)) { dup = 1; break; }
                if (!dup) uniq[un++] = ruleCand[i];
            }
            for (i = 0; i < un; i++) ruleCand[i] = uniq[i];
            ruleN = un;
        }
        /* 同类标注平均坐标（仍有空位时补充） */
        if (ruleN < 3 && sk_cnt > 0) {
            double cx = sk_sumx / sk_cnt, cy = sk_sumy / sk_cnt, cz = sk_sumz / sk_cnt;
            int dup = 0;
            for (i = 0; i < ruleN; i++) if (NearXYZ(cx, cy, cz, ruleCand[i].x, ruleCand[i].y, ruleCand[i].z, 0.03)) { dup = 1; break; }
            if (!dup) {
                Cand c;
                memset(&c, 0, sizeof(c));
                c.x = Clamp01(cx); c.y = Clamp01(cy); c.z = Clamp01(cz);
                c.conf = sk_cnt >= 2 ? (0.42 + (sk_cnt * 0.02 > 0.08 ? 0.08 : sk_cnt * 0.02)) : 0.32;
                _snprintf(c.reason, sizeof(c.reason), "同案 %d 条同类标注的平均位置参考（规则推算，需现场核对）", sk_cnt);
                CopyS(c.label, sizeof(c.label), suggested_label);
                CopyS(c.kind, sizeof(c.kind), ekind);
                CopyS(c.source, sizeof(c.source), "centroid");
                c.ann_id[0] = 0;
                ruleCand[ruleN++] = c;
            }
        }
        /* 完全没有可参考标注时回退现场中心 */
        if (ruleN == 0) {
            Cand c;
            memset(&c, 0, sizeof(c));
            c.x = 0.5; c.y = 0.5; c.z = 0.5; c.conf = 0.30;
            CopyS(c.reason, sizeof(c.reason), "暂无同案现场标注可参考，默认取现场中心位置（x=0.5,y=0.5,z=0.5），请人工调整");
            CopyS(c.label, sizeof(c.label), suggested_label);
            CopyS(c.kind, sizeof(c.kind), ekind);
            CopyS(c.source, sizeof(c.source), "default");
            c.ann_id[0] = 0;
            ruleCand[ruleN++] = c;
        }
    }

    /* ---- AI 推荐（不持有数据库锁） ---- */
    if (use_ai && AiHasDeepSeek()) {
        cJSON* prompt = cJSON_CreateObject();
        char* placed_dup = NULL;
        char* docs_dup = NULL;
        (void)placed_dup; (void)docs_dup;
        cJSON_AddStringToObject(prompt, "case_id", caseid);
        cJSON_AddStringToObject(prompt, "case_no", case_no);
        cJSON_AddStringToObject(prompt, "case_title", case_title);
        cJSON_AddStringToObject(prompt, "case_summary", case_summary);
        cJSON_AddStringToObject(prompt, "evidence_id", evid[0] ? evid : ev_in);
        cJSON_AddStringToObject(prompt, "evidence_code", ev.code);
        cJSON_AddStringToObject(prompt, "evidence_type", ev.type);
        {
            char etclip[600];
            ClipUtf8(etclip, sizeof(etclip), ev_text, 500);
            cJSON_AddStringToObject(prompt, "evidence_description", etclip);
        }
        cJSON_AddStringToObject(prompt, "suggested_label", suggested_label);
        cJSON_AddStringToObject(prompt, "suggested_kind", ekind);
        cJSON_AddItemToObject(prompt, "scene_model", modelinfo); modelinfo = NULL;
        cJSON_AddItemToObject(prompt, "existing_annotations", placed); placed = NULL;
        cJSON_AddItemToObject(prompt, "related_documents", docs); docs = NULL;
        {
            char* pj = cJSON_PrintUnformatted(prompt);
            cJSON_Delete(prompt);
            if (pj) {
                char* outbuf = (char*)calloc(1, 8193);
                char errbuf[512] = {0};
                if (outbuf) {
                    int aok = AiJsonSimpleRole("extract", caseid, g_anchor_ai_system, pj, outbuf, 8192, errbuf, sizeof(errbuf));
                    if (aok) aiN = ParseAiCandidates(outbuf, suggested_label, ekind, aiCand, 3);
                    free(outbuf);
                }
                free(pj);
            }
        }
    }

    /* ---- 合并结果 ---- */
    if (aiN > 0) {
        ai_used = 1;
        for (i = 0; i < aiN && finalN < 8; i++) finalCand[finalN++] = aiCand[i];
        for (i = 0; i < ruleN && finalN < 8; i++) {
            int dup = 0;
            for (j = 0; j < finalN; j++) if (NearXYZ(ruleCand[i].x, ruleCand[i].y, ruleCand[i].z, finalCand[j].x, finalCand[j].y, finalCand[j].z, 0.03)) { dup = 1; break; }
            if (!dup) finalCand[finalN++] = ruleCand[i];
            if (finalN >= 5) break; /* AI 最多3个 + 规则最多2个参考 */
        }
    } else {
        for (i = 0; i < ruleN && finalN < 8; i++) finalCand[finalN++] = ruleCand[i];
    }

    root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", caseid);
    cJSON_AddStringToObject(root, "evidence_id", evid[0] ? evid : ev_in);
    cJSON_AddNumberToObject(root, "ai_used", ai_used);
    finalArr = cJSON_CreateArray();
    for (i = 0; i < finalN; i++) {
        cJSON* o = cJSON_CreateObject();
        CandToJson(o, &finalCand[i]);
        cJSON_AddItemToArray(finalArr, o);
    }
    cJSON_AddItemToObject(root, "candidates", finalArr);

    if (placed) cJSON_Delete(placed);
    if (docs) cJSON_Delete(docs);
    if (modelinfo) cJSON_Delete(modelinfo);

    {
        char detail[128];
        _snprintf(detail, sizeof(detail), "%s：%d 个候选", ai_used ? "AI 推荐落位" : "规则推荐落位", finalN);
        detail[sizeof(detail) - 1] = 0;
        Audit((user && user[0]) ? user : "admin", "SCENE_ANCHOR_RECOMMEND", "evidence",
              evid[0] ? evid : ev_in, detail);
    }
    free(caseid);
    return PrintRoot(root);
}

/* ---------------- 3. scene.anchor.save ---------------- */

static char* HandleAnchorSave(cJSON* args, const char* user) {
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    const char* ev_in = JStrAny(args, "evidence_id", "evidenceId", NULL);
    const char* kind_in = JStrP(args, "kind");
    const char* label_in = JStrP(args, "label");
    const char* note_in = JStrP(args, "note");
    const char* source_in = JStrP(args, "source");
    const char* model_in = JStrAny(args, "model_id", "modelId", NULL);
    cJSON* label_item = JItem(args, "label");
    cJSON* note_item = JItem(args, "note");
    double x = 0, y = 0, z = 0, conf = -1;
    int has_conf = 0;
    char* caseid = NULL;
    EvRow ev;
    char xs[64], ys[64], zs[64], at[32];
    char kind_final[32], label_final[256], note_final[1024], source_final[64];
    char* meta_json = NULL;
    char ann_id[128] = "";
    int row_found = 0, created = 0, reused_unplaced = 0;
    char old_kind[32] = "", old_label[256] = "", old_note[2048] = "", old_meta[8192] = "", old_status[32] = "";
    cJSON* meta = NULL;
    cJSON* response = NULL;
    cJSON* ann_obj = NULL;
    sqlite3_stmt* st = NULL;
    char detail[512];

    if (!case_in[0]) return FailJson("缺少 case_id");
    if (!ev_in[0]) return FailJson("缺少 evidence_id");
    if (!JNumStrict(args, "x", &x) || !JNumStrict(args, "y", &y) || !JNumStrict(args, "z", &z))
        return FailJson("缺少或非法坐标：x/y/z 必须为 0~1 的数值");
    if (x < 0 || x > 1 || y < 0 || y > 1 || z < 0 || z > 1)
        return FailJson("坐标越界：x/y/z 必须在 0~1 之间");
    {
        cJSON* ci = JItem(args, "confidence");
        if (ci && JNumStrict(args, "confidence", &conf)) {
            if (!FiniteD(conf)) conf = 0;
            conf = Clamp01(conf);
            has_conf = 1;
        }
    }
    AnchorEnsureTables();
    caseid = ResolveCaseId(case_in);
    if (!caseid) return FailJson("案件不存在");

    DbLock();
    if (!g_db) { DbUnlock(); free(caseid); return FailJson("数据库未就绪"); }
    memset(&ev, 0, sizeof(ev));
    if (!LoadEvidenceRow(ev_in, caseid, &ev)) {
        DbUnlock(); free(caseid);
        return FailJson("物证不存在");
    }
    if (ev.case_id[0] && strcmp(ev.case_id, caseid) != 0) {
        DbUnlock(); free(caseid);
        return FailJson("物证不属于该案件");
    }
    if (!ev.id[0]) CopyS(ev.id, sizeof(ev.id), ev_in);

    NowStr(at, sizeof(at));

    /* 找已落位锚点（更新），否则复用未落位自动行，最后新建 */
    {
        char sql[1024];
        _snprintf(sql, sizeof(sql),
            "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(metadata,''),COALESCE(status,'') "
            "FROM scene_annotations WHERE case_id=? AND evidence_id=? AND x>=0 AND y>=0 AND z>=0 "
            "AND LOWER(COALESCE(status,'')) NOT IN ('unplaced') ORDER BY created_at DESC, rowid DESC LIMIT 1");
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, ev.id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                row_found = 1;
                CopyS(ann_id, sizeof(ann_id), Txt(st, 0));
                CopyS(old_kind, sizeof(old_kind), Txt(st, 1));
                CopyS(old_label, sizeof(old_label), Txt(st, 2));
                CopyS(old_note, sizeof(old_note), Txt(st, 3));
                CopyS(old_meta, sizeof(old_meta), Txt(st, 4));
                CopyS(old_status, sizeof(old_status), Txt(st, 5));
            }
            S.finalize(st); st = NULL;
        }
        if (!row_found) {
            _snprintf(sql, sizeof(sql),
                "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(note,''),COALESCE(metadata,''),COALESCE(status,'') "
                "FROM scene_annotations WHERE case_id=? AND evidence_id=? AND (LOWER(COALESCE(status,''))='unplaced' OR x<0 OR y<0 OR z<0 OR x IS NULL OR y IS NULL OR z IS NULL) "
                "ORDER BY created_at DESC, rowid DESC LIMIT 1");
            sql[sizeof(sql) - 1] = 0;
            if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, caseid, -1, SQLITE_TRANSIENT);
                S.bind_text(st, 2, ev.id, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    row_found = 1;
                    reused_unplaced = 1;
                    CopyS(ann_id, sizeof(ann_id), Txt(st, 0));
                    CopyS(old_kind, sizeof(old_kind), Txt(st, 1));
                    CopyS(old_label, sizeof(old_label), Txt(st, 2));
                    CopyS(old_note, sizeof(old_note), Txt(st, 3));
                    CopyS(old_meta, sizeof(old_meta), Txt(st, 4));
                    CopyS(old_status, sizeof(old_status), Txt(st, 5));
                }
                S.finalize(st); st = NULL;
            }
        }
    }

    /* kind/label/note/source 最终值 */
    if (kind_in[0]) CopyS(kind_final, sizeof(kind_final), KindFromRaw(kind_in, "evidence"));
    else if (old_kind[0] && KindValidLocal(old_kind)) CopyS(kind_final, sizeof(kind_final), CanonKind(old_kind));
    else {
        char itext[2304];
        _snprintf(itext, sizeof(itext), "%s %s %s", ev.type, ev.code, ev.desc);
        itext[sizeof(itext) - 1] = 0;
        CopyS(kind_final, sizeof(kind_final), InferKindFromText(itext));
    }
    if (label_item && cJSON_IsString(label_item) && label_item->valuestring && label_item->valuestring[0]) {
        ClipUtf8(label_final, sizeof(label_final), label_item->valuestring, 180);
    } else if (old_label[0]) {
        CopyS(label_final, sizeof(label_final), old_label);
    } else {
        BuildSuggestedLabel(ev.code, ev.desc, "", ev.id, label_final, sizeof(label_final));
    }
    if (note_item && cJSON_IsString(note_item) && note_item->valuestring) {
        ClipUtf8(note_final, sizeof(note_final), note_item->valuestring, 800);
    } else if (row_found && old_note[0]) {
        CopyS(note_final, sizeof(note_final), old_note);
    } else {
        ClipUtf8(note_final, sizeof(note_final), ev.desc, 800);
    }
    if (source_in[0]) { ClipUtf8(source_final, sizeof(source_final), source_in, 48); }
    else CopyS(source_final, sizeof(source_final), "scene_anchor");

    /* metadata 合并 */
    meta = ParseMetaObj(old_meta);
    if (!meta) meta = cJSON_CreateObject();
    {
        cJSON* mi = JItem(args, "metadata");
        if (mi) {
            if (cJSON_IsObject(mi)) MergeMetaObject(meta, mi);
            else if (cJSON_IsString(mi) && mi->valuestring && mi->valuestring[0]) {
                cJSON* mp = cJSON_Parse(mi->valuestring);
                if (mp && cJSON_IsObject(mp)) MergeMetaObject(meta, mp);
                if (mp) cJSON_Delete(mp);
            }
        }
    }
    MetaSetStr(meta, "role", "evidence_anchor");
    MetaSetStr(meta, "source", source_final);
    if (has_conf) MetaSetNum(meta, "confidence", conf);
    if (model_in[0]) MetaSetStr(meta, "model_id", model_in);
    if (ev.code[0]) MetaSetStr(meta, "evidence_code", ev.code);
    MetaSetStr(meta, "evidence_id", ev.id);
    MetaSetStr(meta, "anchored_at", at);
    meta_json = cJSON_PrintUnformatted(meta);
    if (!meta_json) meta_json = _strdup("{}");
    cJSON_Delete(meta); meta = NULL;

    _snprintf(xs, sizeof(xs), "%.6f", x); xs[sizeof(xs) - 1] = 0;
    _snprintf(ys, sizeof(ys), "%.6f", y); ys[sizeof(ys) - 1] = 0;
    _snprintf(zs, sizeof(zs), "%.6f", z); zs[sizeof(zs) - 1] = 0;

    if (!row_found) {
        NewId("ann", ann_id, sizeof(ann_id));
        created = 1;
    }
    if (created) {
        _snprintf(detail, sizeof(detail), "物证落位：%s（%s）", ev.code[0] ? ev.code : ev.id, label_final);
    } else if (reused_unplaced) {
        _snprintf(detail, sizeof(detail), "物证落位：%s（%s）", ev.code[0] ? ev.code : ev.id, label_final);
    } else {
        _snprintf(detail, sizeof(detail), "物证落位更新：%s（%s）", ev.code[0] ? ev.code : ev.id, label_final);
    }
    detail[sizeof(detail) - 1] = 0;

    /* 事务：标注 UPSERT + 时间线哈希链 */
    {
        int ok_write = 0, committed = 0;
        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) == SQLITE_OK) {
            int changes = 0;
            if (row_found) {
                const char* ps[12] = { caseid, ev.id, kind_final, label_final, xs, ys, zs, note_final, at, source_final, meta_json, ann_id };
                ok_write = RunLocked(
                    "UPDATE scene_annotations SET case_id=?,evidence_id=?,kind=?,label=?,x=?,y=?,z=?,note=?,created_at=?,source=?,status='placed',metadata=? WHERE id=?",
                    ps, 12, &changes);
                if (ok_write && changes < 1) ok_write = 0;
            } else {
                const char* ps[17] = { ann_id, caseid, ev.id, kind_final, label_final, xs, ys, zs, note_final, at,
                                       "", "", "", at, source_final, "placed", meta_json };
                ok_write = RunLocked(
                    "INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,"
                    "media_url,media_type,thumbnail_url,observed_at,source,status,metadata) "
                    "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17, &changes);
                if (ok_write && changes < 1) ok_write = 0;
            }
            if (ok_write) {
                char* prev = NULL;
                char canon[2048], hash[65];
                const char* pps[1] = { caseid };
                prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
                if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
                if (!prev) prev = _strdup("GENESIS");
                _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS", caseid, "现场标注", detail, at);
                canon[sizeof(canon) - 1] = 0;
                Sha256Hex(canon, hash);
                {
                    const char* ces[7] = { caseid, (user && user[0]) ? user : "闻简", "现场标注", detail, at,
                                           prev ? prev : "GENESIS", hash };
                    int ce_changes = 0;
                    if (!RunLocked("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ces, 7, &ce_changes))
                        ok_write = 0;
                }
                free(prev);
            }
            if (ok_write && S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) committed = 1;
            if (!committed) S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        }
        if (!committed) {
            DbUnlock(); free(caseid); free(meta_json);
            return FailJson("物证落位失败：数据库写入异常");
        }
    }

    /* 读取最终标注返回 */
    {
        char sql[1024];
        _snprintf(sql, sizeof(sql), "SELECT %s FROM scene_annotations WHERE id=? LIMIT 1", g_ann_cols);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ann_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) ann_obj = AnnFromStmt(st);
            S.finalize(st); st = NULL;
        }
    }
    DbUnlock();
    free(meta_json);

    Audit((user && user[0]) ? user : "admin", "SCENE_ANCHOR_SAVE", "evidence", ev.id, detail);

    response = cJSON_CreateObject();
    cJSON_AddBoolToObject(response, "ok", 1);
    cJSON_AddBoolToObject(response, "created", created);
    cJSON_AddBoolToObject(response, "reused_unplaced", reused_unplaced ? 1 : 0);
    cJSON_AddStringToObject(response, "message", created ? "物证已落位到 3D 现场" : "物证锚点已更新");
    if (ann_obj) cJSON_AddItemToObject(response, "annotation", ann_obj);
    else cJSON_AddItemToObject(response, "annotation", cJSON_CreateObject());
    free(caseid);
    return PrintRoot(response);
}

/* ---------------- 4. scene.anchor.delete ---------------- */

static char* HandleAnchorDelete(cJSON* args, const char* user) {
    const char* id = JStrAny(args, "id", "annotation_id", NULL);
    const char* ev_in = JStrAny(args, "evidence_id", "evidenceId", NULL);
    const char* case_in = JStrAny(args, "case_id", "caseId", NULL);
    int force = JBool(args, "force", 0) || JBool(args, "explicit", 0);
    char* caseid = NULL;
    int deleted = 0;
    sqlite3_stmt* st = NULL;
    if (!id[0] && !ev_in[0]) return FailJson("缺少 id 或 evidence_id");
    AnchorEnsureTables();
    DbLock();
    if (!g_db) { DbUnlock(); return FailJson("数据库未就绪"); }
    if (id[0]) {
        char src[64] = "", meta[2048] = "", row_ev[160] = "", row_case[160] = "";
        int found = 0;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(source,''),COALESCE(metadata,''),COALESCE(evidence_id,''),COALESCE(case_id,'') "
                "FROM scene_annotations WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                found = 1;
                CopyS(src, sizeof(src), Txt(st, 0));
                CopyS(meta, sizeof(meta), Txt(st, 1));
                CopyS(row_ev, sizeof(row_ev), Txt(st, 2));
                CopyS(row_case, sizeof(row_case), Txt(st, 3));
            }
            S.finalize(st); st = NULL;
        }
        if (!found) { DbUnlock(); free(caseid); return FailJson("标注不存在"); }
        if (!force && !(strstr(src, "anchor") || strstr(meta, "evidence_anchor") || (!strcmp(src, "scene_anchor")))) {
            DbUnlock(); free(caseid);
            return FailJson("只能删除由空间证据链创建的锚点（确需删除请传 force:true）");
        }
        {
            const char* ps[1] = { id };
            if (!RunLocked("DELETE FROM scene_annotations WHERE id=?", ps, 1, &deleted) || deleted < 1) {
                DbUnlock(); free(caseid); return FailJson("删除锚点失败");
            }
        }
        if (row_case[0]) {
            char detail[256];
            _snprintf(detail, sizeof(detail), "物证锚点移除：%s", row_ev[0] ? row_ev : id);
            detail[sizeof(detail) - 1] = 0;
            caseid = _strdup(row_case);
        }
    } else {
        if (case_in[0]) caseid = ResolveCaseId(case_in);
        if (force) {
            if (caseid) {
                const char* ps[2] = { ev_in, caseid };
                if (!RunLocked("DELETE FROM scene_annotations WHERE evidence_id=? AND case_id=?", ps, 2, &deleted)) {
                    DbUnlock(); if (caseid) free(caseid); return FailJson("删除锚点失败");
                }
            } else {
                const char* ps[1] = { ev_in };
                if (!RunLocked("DELETE FROM scene_annotations WHERE evidence_id=?", ps, 1, &deleted)) {
                    DbUnlock(); return FailJson("删除锚点失败");
                }
            }
        } else {
            if (caseid) {
                const char* ps[2] = { ev_in, caseid };
                if (!RunLocked("DELETE FROM scene_annotations WHERE evidence_id=? AND case_id=? AND (COALESCE(source,'') IN ('scene_anchor','scene_pick','ai_recommend','rule_recommend') OR COALESCE(metadata,'') LIKE '%evidence_anchor%')", ps, 2, &deleted)) {
                    DbUnlock(); if (caseid) free(caseid); return FailJson("删除锚点失败");
                }
            } else {
                const char* ps[1] = { ev_in };
                if (!RunLocked("DELETE FROM scene_annotations WHERE evidence_id=? AND (COALESCE(source,'') IN ('scene_anchor','scene_pick','ai_recommend','rule_recommend') OR COALESCE(metadata,'') LIKE '%evidence_anchor%')", ps, 1, &deleted)) {
                    DbUnlock(); return FailJson("删除锚点失败");
                }
            }
        }
        if (deleted < 1) {
            DbUnlock(); if (caseid) free(caseid);
            return FailJson("未找到可删除的空间证据链锚点");
        }
    }
    DbUnlock();
    Audit((user && user[0]) ? user : "admin", "SCENE_ANCHOR_DELETE", "evidence",
          ev_in[0] ? ev_in : id, force ? "explicit/force 删除" : "删除空间证据链锚点");
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddNumberToObject(r, "deleted", deleted);
        cJSON_AddStringToObject(r, "message", "锚点已移除");
        if (caseid) free(caseid);
        return PrintRoot(r);
    }
}

/* ---------------- 动作分发 ---------------- */

char* XzAnchorAction(const char* name, cJSON* args, const char* user) {
    if (!name) return NULL;
    if (!strcmp(name, "evidence.context")) return HandleEvidenceContext(args, user);
    if (!strcmp(name, "scene.anchor.recommend")) return HandleRecommend(args, user);
    if (!strcmp(name, "scene.anchor.save")) return HandleAnchorSave(args, user);
    if (!strcmp(name, "scene.anchor.delete")) return HandleAnchorDelete(args, user);
    if (!strcmp(name, "scene.anchor.evidence_list")) return HandleEvidenceList(args, user);
    return NULL;
}
