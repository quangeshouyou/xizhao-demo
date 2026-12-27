/* xz_innov_reenact.c - 创新功能①「卷宗 → 3D 现场 AI 自动还原」
 *
 * 唯一动作：scene.reenact.generate
 *   mode=generate  从卷宗整体生成动态还原脚本
 *   mode=refine    对话式修改现有脚本（base_script + instruction）
 *   mode=branch    生成与主干对比的假设推演分支（base_script + branch.hypothesis）
 *
 * 数据来源：现场标注坐标（scene_annotations）、现场模型尺寸（scene_models）、
 * 案件概要（cases）、证据清单（evidence）以及 XzInnovReviewInput 组装的卷宗上下文
 *（文书正文 / 人员 / 会议转写）。AI 调用在 Db 锁外执行，失败或未配置时降级为
 * 本地确定性规则生成，绝不返回空脚本。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

extern char* XzInnovReviewInput(const char* cid);
extern char* XzInnovNarrativeInput(const char* cid);

/* ------------------------------------------------------------------ */
/* 字符串缓冲与 UTF-8 安全工具                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    char* p;
    size_t len;
    size_t cap;
} XzSb;

static void SbInit(XzSb* b) { if (b) { b->p = NULL; b->len = 0; b->cap = 0; } }

static void SbFree(XzSb* b) {
    if (!b) return;
    free(b->p);
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
}

static int SbReserve(XzSb* b, size_t need) {
    size_t nc;
    char* np;
    if (!b) return 0;
    if (need + 1 <= b->cap) return 1;
    nc = b->cap ? b->cap : 256;
    while (nc < need + 1) nc *= 2;
    np = (char*)realloc(b->p, nc);
    if (!np) return 0;
    b->p = np;
    b->cap = nc;
    return 1;
}

static void SbAppendN(XzSb* b, const char* s, size_t n) {
    if (!b || !s || n == 0) return;
    if (!SbReserve(b, b->len + n)) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}

static void SbAppend(XzSb* b, const char* s) {
    if (s) SbAppendN(b, s, strlen(s));
}

static void SbAppendf(XzSb* b, const char* fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = _vsnprintf(tmp, sizeof(tmp) - 1, fmt, ap);
    va_end(ap);
    (void)n;
    tmp[sizeof(tmp) - 1] = 0;
    SbAppend(b, tmp);
}

/* 按 UTF-8 字符边界截断缓冲（不会切断多字节字符） */
static void SbCapUtf8(XzSb* b, size_t maxBytes) {
    size_t n;
    if (!b || !b->p || b->len <= maxBytes) return;
    n = maxBytes;
    while (n > 0 && ((unsigned char)b->p[n] & 0xC0) == 0x80) n--;
    b->len = n;
    b->p[n] = 0;
}

/* 复制字符串到 dst：最多 maxBytes 字节、不切断多字节字符；
 * clean=1 时把控制字符（换行/制表等）替换为空格。 */
static void XzUtf8Copy(char* dst, size_t cap, const char* src, size_t maxBytes, int clean) {
    size_t n, i;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    n = strlen(src);
    if (maxBytes < n) n = maxBytes;
    if (n > cap - 1) n = cap - 1;
    while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    if (clean) {
        for (i = 0; i < n; i++) {
            unsigned char ch = (unsigned char)src[i];
            dst[i] = (ch == '\r' || ch == '\n' || ch == '\t' || ch < 0x20 || ch == 0x7f) ? ' ' : (char)ch;
        }
    } else {
        memcpy(dst, src, n);
    }
    dst[n] = 0;
}

static void XzTrimAscii(char* s) {
    size_t n;
    char* p = s;
    if (!s) return;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) s[--n] = 0;
}

/* 去首尾空白 + UTF-8 安全截断 + 控制字符清洗 */
static void XzFieldCopy(char* dst, size_t cap, const char* src, size_t maxBytes) {
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    while (*src == ' ' || *src == '\t' || *src == '\r' || *src == '\n') src++;
    XzUtf8Copy(dst, cap, src, maxBytes, 1);
    XzTrimAscii(dst);
}

/* ------------------------------------------------------------------ */
/* JSON 辅助                                                           */
/* ------------------------------------------------------------------ */

static cJSON* JGet(cJSON* o, const char* k) {
    if (!o || !cJSON_IsObject(o) || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* v = JGet(o, k);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

static int XzToNum(cJSON* v, double* out) {
    if (!v) return 0;
    if (cJSON_IsNumber(v)) {
        double d = v->valuedouble;
        if (d != d) return 0; /* NaN */
        if (out) *out = d;
        return 1;
    }
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) {
        char* endp = NULL;
        double d = strtod(v->valuestring, &endp);
        if (endp && endp != v->valuestring && d == d) {
            if (out) *out = d;
            return 1;
        }
    }
    return 0;
}

static double XzClamp(double v, double lo, double hi) {
    if (v != v) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int XzHexOk(const char* s) {
    int i;
    if (!s || s[0] != '#' || strlen(s) != 7) return 0;
    for (i = 1; i < 7; i++) {
        if (!isxdigit((unsigned char)s[i])) return 0;
    }
    return 1;
}

static const char* XzNormType(const char* t) {
    if (!t || !*t) return "trace";
    if (_stricmp(t, "strike") == 0 || _stricmp(t, "hit") == 0 || _stricmp(t, "attack") == 0 ||
        strstr(t, "击") || strstr(t, "打")) return "strike";
    if (_stricmp(t, "collision") == 0 || _stricmp(t, "impact") == 0 || _stricmp(t, "crash") == 0 ||
        strstr(t, "撞") || strstr(t, "碰")) return "collision";
    if (_stricmp(t, "blood") == 0 || _stricmp(t, "stain") == 0 || strstr(t, "血")) return "blood";
    if (_stricmp(t, "drop") == 0 || _stricmp(t, "fall") == 0 || _stricmp(t, "fell") == 0 ||
        strstr(t, "掉") || strstr(t, "落")) return "drop";
    if (_stricmp(t, "trace") == 0 || _stricmp(t, "mark") == 0 || strstr(t, "痕迹")) return "trace";
    return "trace";
}

static const char* XzTypeLabel(const char* type) {
    if (!type) return "痕迹";
    if (strcmp(type, "strike") == 0) return "击打";
    if (strcmp(type, "collision") == 0) return "碰撞";
    if (strcmp(type, "blood") == 0) return "血迹";
    if (strcmp(type, "drop") == 0) return "掉落";
    return "痕迹";
}

/* ------------------------------------------------------------------ */
/* 脚本规范化（AI 输出 / 基础脚本都走这里，确保结构合法）                 */
/* ------------------------------------------------------------------ */

static cJSON* XzNormScript(cJSON* raw) {
    double dur = 10.0;
    double d;
    cJSON* out;
    cJSON* actors;
    cJSON* events;
    cJSON* srcA;
    cJSON* srcE;
    static const char* defNames[4] = { "嫌疑人", "受害人", "证人", "物证" };
    static const char* pal[4] = { "#ff5c7a", "#42c6ff", "#ffd23e", "#6ee7a8" };

    if (!raw || !cJSON_IsObject(raw)) return NULL;

    if (XzToNum(JGet(raw, "duration"), &d) && d > 0) {
        dur = XzClamp(d, 8.0, 20.0);
    }

    out = cJSON_CreateObject();
    if (!out) return NULL;
    cJSON_AddNumberToObject(out, "duration", dur);

    /* ---- actors ---- */
    actors = cJSON_CreateArray();
    if (!actors) { cJSON_Delete(out); return NULL; }
    srcA = JGet(raw, "actors");
    if (srcA && cJSON_IsArray(srcA)) {
        int i, n = cJSON_GetArraySize(srcA);
        for (i = 0; i < n && cJSON_GetArraySize(actors) < 4; i++) {
            cJSON* a = cJSON_GetArrayItem(srcA, i);
            int k;
            char nb[96];
            char color[16];
            const char* nm;
            const char* col;
            double t0 = 0.0, t1 = dur;
            cJSON* path;
            cJSON* sp;
            cJSON* o;
            cJSON* dv;

            if (!a || !cJSON_IsObject(a)) continue;
            k = cJSON_GetArraySize(actors);
            nm = JStr(a, "name");
            if (!nm[0]) nm = JStr(a, "role");
            if (!nm[0]) nm = JStr(a, "label");
            XzFieldCopy(nb, sizeof(nb), nm[0] ? nm : defNames[k % 4], 60);
            if (!nb[0]) XzFieldCopy(nb, sizeof(nb), defNames[k % 4], 60);
            if (!nb[0]) XzUtf8Copy(nb, sizeof(nb), defNames[k % 4], 60, 1);
            col = JStr(a, "color");
            if (XzHexOk(col)) snprintf(color, sizeof(color), "%s", col);
            else snprintf(color, sizeof(color), "%s", pal[k % 4]);

            dv = JGet(a, "t0");
            if (XzToNum(dv, &d)) t0 = XzClamp(d, 0.0, dur);
            dv = JGet(a, "t1");
            if (XzToNum(dv, &d)) t1 = XzClamp(d, 0.0, dur);
            if (!(t1 > t0)) {
                if (t0 >= dur - 1e-6) t0 = 0.0;
                t1 = dur;
                if (!(t1 > t0)) t1 = t0 + 0.1;
            }

            path = cJSON_CreateArray();
            if (!path) continue;
            sp = JGet(a, "path");
            if (sp && cJSON_IsArray(sp)) {
                int pi, pn = cJSON_GetArraySize(sp);
                for (pi = 0; pi < pn && cJSON_GetArraySize(path) < 5; pi++) {
                    cJSON* pt = cJSON_GetArrayItem(sp, pi);
                    double x = 0.0, z = 0.0;
                    int ok = 0;
                    cJSON* np;
                    if (pt && cJSON_IsArray(pt) && cJSON_GetArraySize(pt) >= 2) {
                        ok = XzToNum(cJSON_GetArrayItem(pt, 0), &x) && XzToNum(cJSON_GetArrayItem(pt, 1), &z);
                    } else if (pt && cJSON_IsObject(pt)) {
                        ok = XzToNum(JGet(pt, "x"), &x) && XzToNum(JGet(pt, "z"), &z);
                    }
                    if (!ok) continue;
                    np = cJSON_CreateArray();
                    if (!np) continue;
                    cJSON_AddItemToArray(np, cJSON_CreateNumber(XzClamp(x, 0.0, 1.0)));
                    cJSON_AddItemToArray(np, cJSON_CreateNumber(XzClamp(z, 0.0, 1.0)));
                    cJSON_AddItemToArray(path, np);
                }
            }
            if (cJSON_GetArraySize(path) == 0) { cJSON_Delete(path); continue; }

            o = cJSON_CreateObject();
            if (!o) { cJSON_Delete(path); continue; }
            cJSON_AddStringToObject(o, "name", nb);
            cJSON_AddStringToObject(o, "color", color);
            cJSON_AddNumberToObject(o, "t0", t0);
            cJSON_AddNumberToObject(o, "t1", t1);
            cJSON_AddItemToObject(o, "path", path);
            cJSON_AddItemToArray(actors, o);
        }
    }
    if (cJSON_GetArraySize(actors) == 0) {
        cJSON_Delete(actors);
        cJSON_Delete(out);
        return NULL;
    }
    cJSON_AddItemToObject(out, "actors", actors);

    /* ---- events ---- */
    events = cJSON_CreateArray();
    if (!events) { cJSON_Delete(out); return NULL; }
    srcE = JGet(raw, "events");
    if (srcE && cJSON_IsArray(srcE)) {
        int i, n = cJSON_GetArraySize(srcE);
        for (i = 0; i < n && cJSON_GetArraySize(events) < 8; i++) {
            cJSON* e = cJSON_GetArrayItem(srcE, i);
            double t = 0.0, x = 0.5, z = 0.5;
            const char* type;
            const char* l;
            const char* ec;
            char lb[160];
            char eid[80];
            cJSON* pp;
            cJSON* pos;
            cJSON* o;

            if (!e || !cJSON_IsObject(e)) continue;
            if (XzToNum(JGet(e, "t"), &t)) t = XzClamp(t, 0.0, dur);
            else t = 0.0;
            pp = JGet(e, "pos");
            if (pp && cJSON_IsArray(pp) && cJSON_GetArraySize(pp) >= 2) {
                double px = 0.5, pz = 0.5;
                if (XzToNum(cJSON_GetArrayItem(pp, 0), &px) && XzToNum(cJSON_GetArrayItem(pp, 1), &pz)) {
                    x = XzClamp(px, 0.0, 1.0);
                    z = XzClamp(pz, 0.0, 1.0);
                }
            } else if (pp && cJSON_IsObject(pp)) {
                double px = 0.5, pz = 0.5;
                if (XzToNum(JGet(pp, "x"), &px) && XzToNum(JGet(pp, "z"), &pz)) {
                    x = XzClamp(px, 0.0, 1.0);
                    z = XzClamp(pz, 0.0, 1.0);
                }
            }
            type = XzNormType(JStr(e, "type"));
            l = JStr(e, "label");
            if (!l[0]) l = JStr(e, "name");
            if (!l[0]) l = JStr(e, "description");
            if (!l[0]) l = XzTypeLabel(type);
            XzFieldCopy(lb, sizeof(lb), l, 120);
            if (!lb[0]) XzFieldCopy(lb, sizeof(lb), XzTypeLabel(type), 120);
            XzFieldCopy(eid, sizeof(eid), JStr(e, "evidence_id"), 64);

            o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddNumberToObject(o, "t", t);
            cJSON_AddStringToObject(o, "type", type);
            pos = cJSON_CreateArray();
            if (pos) {
                cJSON_AddItemToArray(pos, cJSON_CreateNumber(x));
                cJSON_AddItemToArray(pos, cJSON_CreateNumber(z));
                cJSON_AddItemToObject(o, "pos", pos);
            }
            cJSON_AddStringToObject(o, "label", lb);
            cJSON_AddStringToObject(o, "evidence_id", eid);
            ec = JStr(e, "color");
            if (XzHexOk(ec)) cJSON_AddStringToObject(o, "color", ec);
            cJSON_AddItemToArray(events, o);
        }
    }
    cJSON_AddItemToObject(out, "events", events);

    /* ---- summary ---- */
    {
        char sb[520];
        XzFieldCopy(sb, sizeof(sb), JStr(raw, "summary"), 400);
        if (!sb[0]) {
            snprintf(sb, sizeof(sb), "推演脚本：%d 个主体、%d 个事件",
                     cJSON_GetArraySize(actors), cJSON_GetArraySize(events));
        }
        cJSON_AddStringToObject(out, "summary", sb);
    }

    /* ---- provenance ---- */
    {
        cJSON* prov = cJSON_CreateArray();
        cJSON* sp2 = JGet(raw, "provenance");
        if (prov) {
            if (sp2 && cJSON_IsArray(sp2)) {
                int i, n = cJSON_GetArraySize(sp2);
                for (i = 0; i < n && cJSON_GetArraySize(prov) < 8; i++) {
                    cJSON* it = cJSON_GetArrayItem(sp2, i);
                    if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                        char pb[200];
                        XzFieldCopy(pb, sizeof(pb), it->valuestring, 160);
                        if (pb[0]) cJSON_AddItemToArray(prov, cJSON_CreateString(pb));
                    }
                }
            } else if (sp2 && cJSON_IsString(sp2) && sp2->valuestring && sp2->valuestring[0]) {
                char pb[200];
                XzFieldCopy(pb, sizeof(pb), sp2->valuestring, 160);
                if (pb[0]) cJSON_AddItemToArray(prov, cJSON_CreateString(pb));
            }
            cJSON_AddItemToObject(out, "provenance", prov);
        }
    }
    return out;
}

/* 解析 AI 返回文本中的 JSON：容忍 ``` 围栏与前后说明文字 */
static cJSON* XzParseAiJson(const char* raw) {
    const char* end;
    const char* start;
    int tries = 0;
    if (!raw || !*raw) return NULL;
    end = strrchr(raw, '}');
    if (!end) return NULL;
    start = strchr(raw, '{');
    while (start && start < end && tries < 6) {
        size_t n = (size_t)(end - start + 1);
        char* tmp = (char*)malloc(n + 1);
        if (!tmp) return NULL;
        memcpy(tmp, start, n);
        tmp[n] = 0;
        {
            cJSON* j = cJSON_Parse(tmp);
            free(tmp);
            if (j) return j;
        }
        start = strchr(start + 1, '{');
        tries++;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 事件构建 / 排序 / 依据追加                                          */
/* ------------------------------------------------------------------ */

static void XzAddActor(cJSON* actors, const char* name, const char* color,
                       double t0, double t1, const double (*pts)[2], int n, double dur) {
    int i;
    cJSON* a;
    cJSON* path;
    if (!actors || n <= 0) return;
    a = cJSON_CreateObject();
    if (!a) return;
    cJSON_AddStringToObject(a, "name", name ? name : "主体");
    cJSON_AddStringToObject(a, "color", color ? color : "#ff5c7a");
    cJSON_AddNumberToObject(a, "t0", XzClamp(t0, 0.0, dur));
    cJSON_AddNumberToObject(a, "t1", XzClamp(t1, 0.0, dur));
    path = cJSON_CreateArray();
    if (path) {
        for (i = 0; i < n && i < 5; i++) {
            cJSON* p = cJSON_CreateArray();
            if (!p) continue;
            cJSON_AddItemToArray(p, cJSON_CreateNumber(XzClamp(pts[i][0], 0.0, 1.0)));
            cJSON_AddItemToArray(p, cJSON_CreateNumber(XzClamp(pts[i][1], 0.0, 1.0)));
            cJSON_AddItemToArray(path, p);
        }
        cJSON_AddItemToObject(a, "path", path);
    }
    cJSON_AddItemToArray(actors, a);
}

static void XzAddEvent(cJSON* events, double t, const char* type, double x, double z,
                       const char* label, const char* eid, double dur) {
    cJSON* e;
    cJSON* pos;
    if (!events) return;
    e = cJSON_CreateObject();
    if (!e) return;
    cJSON_AddNumberToObject(e, "t", XzClamp(t, 0.0, dur));
    cJSON_AddStringToObject(e, "type", type ? type : "trace");
    pos = cJSON_CreateArray();
    if (pos) {
        cJSON_AddItemToArray(pos, cJSON_CreateNumber(XzClamp(x, 0.0, 1.0)));
        cJSON_AddItemToArray(pos, cJSON_CreateNumber(XzClamp(z, 0.0, 1.0)));
        cJSON_AddItemToObject(e, "pos", pos);
    }
    cJSON_AddStringToObject(e, "label", label ? label : "");
    cJSON_AddStringToObject(e, "evidence_id", eid ? eid : "");
    cJSON_AddItemToArray(events, e);
}

static void XzSortEvents(cJSON* events) {
    int n, i, j;
    if (!events || !cJSON_IsArray(events)) return;
    n = cJSON_GetArraySize(events);
    for (i = 1; i < n; i++) {
        cJSON* cur = cJSON_DetachItemFromArray(events, i);
        double ct = 0.0;
        if (!cur) break;
        XzToNum(JGet(cur, "t"), &ct);
        j = i - 1;
        while (j >= 0) {
            cJSON* prev = cJSON_GetArrayItem(events, j);
            double pt = 0.0;
            XzToNum(JGet(prev, "t"), &pt);
            if (pt <= ct) break;
            j--;
        }
        cJSON_InsertItemInArray(events, j + 1, cur);
    }
}

static void XzProvAdd(cJSON* script, const char* s) {
    cJSON* prov;
    if (!script || !s || !s[0]) return;
    prov = JGet(script, "provenance");
    if (!prov || !cJSON_IsArray(prov)) {
        prov = cJSON_CreateArray();
        if (!prov) return;
        cJSON_AddItemToObject(script, "provenance", prov);
    }
    if (cJSON_GetArraySize(prov) < 8) {
        cJSON_AddItemToArray(prov, cJSON_CreateString(s));
    }
}

/* ------------------------------------------------------------------ */
/* 上下文收集（数据库 + 卷宗输入）                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    cJSON* anns;     /* [{kind,label,x,z,y,note,evidence_id}] 已落位空间锚点 */
    cJSON* review;   /* XzInnovReviewInput / XzInnovNarrativeInput 解析结果 */
    cJSON* evs;      /* [{id,code,type,description,collected_at}] */
    cJSON* portraits;/* 本案模拟画像成果 [{id,target_type,name,features,note,updated_at}] */
    double mlen, mwid, mhgt;
    int hasDims;
    char title[256];
    char summary[1536];
    char occurred[64];
    char ctype[64];
} XzCtx;

static const char* ColTxt(sqlite3_stmt* st, int i) {
    const unsigned char* v = S.column_text(st, i);
    return v ? (const char*)v : "";
}

static void XzCtxFree(XzCtx* c) {
    if (!c) return;
    if (c->anns) cJSON_Delete(c->anns);
    if (c->review) cJSON_Delete(c->review);
    if (c->evs) cJSON_Delete(c->evs);
    if (c->portraits) cJSON_Delete(c->portraits);
    memset(c, 0, sizeof(*c));
}

static int XzCtxLoad(const char* cid, XzCtx* c) {
    char* rj;
    memset(c, 0, sizeof(*c));
    c->anns = cJSON_CreateArray();
    c->evs = cJSON_CreateArray();
    c->portraits = cJSON_CreateArray();
    if (!c->anns || !c->evs || !c->portraits) { XzCtxFree(c); return 0; }

    /* 卷宗上下文：先 review 输入，失败再尝试 narrative 输入（两者内部自行加锁） */
    rj = XzInnovReviewInput(cid);
    if (rj && rj[0]) c->review = cJSON_Parse(rj);
    if (rj) free(rj);
    if (!c->review) {
        rj = XzInnovNarrativeInput(cid);
        if (rj && rj[0]) c->review = cJSON_Parse(rj);
        if (rj) free(rj);
    }

    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;

        /* 现场标注：空间坐标来源（x,z 为平面归一化坐标，y 为高度） */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(kind,''),COALESCE(label,''),COALESCE(x,-1),COALESCE(y,-1),COALESCE(z,-1),"
                "COALESCE(note,''),COALESCE(evidence_id,''),COALESCE(status,''),CAST(COALESCE(metadata,'') AS TEXT) "
                "FROM scene_annotations WHERE case_id=? ORDER BY created_at",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* kind = ColTxt(st, 0);
                const char* label = ColTxt(st, 1);
                double x = atof(ColTxt(st, 2));
                double y = atof(ColTxt(st, 3));
                double z = atof(ColTxt(st, 4));
                const char* note = ColTxt(st, 5);
                const char* eid = ColTxt(st, 6);
                const char* status = ColTxt(st, 7);
                const char* meta = ColTxt(st, 8);
                cJSON* o;
                char kb[48], lb[128], nb[220], eb[96];

                /* 过滤未落位 / 负坐标 / 动态还原脚本行 / 模型本体中心点 */
                if (x < 0.0 || y < 0.0 || z < 0.0) continue;
                if (status[0] && _stricmp(status, "unplaced") == 0) continue;
                if (strcmp(label, "动态还原") == 0) continue;
                if (meta[0] && strstr(meta, "\"script\"")) continue;
                if (kind[0] && _stricmp(kind, "reconstruction") == 0) continue;
                if (cJSON_GetArraySize(c->anns) >= 64) continue;

                XzFieldCopy(kb, sizeof(kb), kind, 32);
                XzFieldCopy(lb, sizeof(lb), label, 100);
                XzFieldCopy(nb, sizeof(nb), note, 160);
                XzFieldCopy(eb, sizeof(eb), eid, 64);
                o = cJSON_CreateObject();
                if (!o) continue;
                cJSON_AddStringToObject(o, "kind", kb);
                cJSON_AddStringToObject(o, "label", lb);
                cJSON_AddNumberToObject(o, "x", XzClamp(x, 0.0, 1.0));
                cJSON_AddNumberToObject(o, "z", XzClamp(z, 0.0, 1.0));
                cJSON_AddNumberToObject(o, "y", y);
                cJSON_AddStringToObject(o, "note", nb);
                cJSON_AddStringToObject(o, "evidence_id", eb);
                cJSON_AddItemToArray(c->anns, o);
            }
            S.finalize(st);
            st = NULL;
        }

        /* 现场模型尺寸 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(CAST(real_length AS TEXT),'0'),COALESCE(CAST(real_width AS TEXT),'0'),"
                "COALESCE(CAST(real_height AS TEXT),'0') FROM scene_models WHERE case_id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                c->mlen = atof(ColTxt(st, 0));
                c->mwid = atof(ColTxt(st, 1));
                c->mhgt = atof(ColTxt(st, 2));
                c->hasDims = (c->mlen > 0.0 || c->mwid > 0.0 || c->mhgt > 0.0) ? 1 : 0;
            }
            S.finalize(st);
            st = NULL;
        }

        /* 案件概要 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(title,''),COALESCE(summary,''),COALESCE(occurred_at,''),COALESCE(type,'') "
                "FROM cases WHERE id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                XzFieldCopy(c->title, sizeof(c->title), ColTxt(st, 0), 200);
                XzFieldCopy(c->summary, sizeof(c->summary), ColTxt(st, 1), 1200);
                XzFieldCopy(c->occurred, sizeof(c->occurred), ColTxt(st, 2), 50);
                XzFieldCopy(c->ctype, sizeof(c->ctype), ColTxt(st, 3), 50);
            }
            S.finalize(st);
            st = NULL;
        }

        /* 证据清单 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(description,''),"
                "COALESCE(collected_at,'') FROM evidence WHERE case_id=? LIMIT 40",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                char ib[96], cb[64], tb[64], db[320], ab[40];
                if (!o) continue;
                XzFieldCopy(ib, sizeof(ib), ColTxt(st, 0), 64);
                XzFieldCopy(cb, sizeof(cb), ColTxt(st, 1), 40);
                XzFieldCopy(tb, sizeof(tb), ColTxt(st, 2), 40);
                XzFieldCopy(db, sizeof(db), ColTxt(st, 3), 240);
                XzFieldCopy(ab, sizeof(ab), ColTxt(st, 4), 32);
                cJSON_AddStringToObject(o, "id", ib);
                cJSON_AddStringToObject(o, "code", cb);
                cJSON_AddStringToObject(o, "type", tb);
                cJSON_AddStringToObject(o, "description", db);
                cJSON_AddStringToObject(o, "collected_at", ab);
                cJSON_AddItemToArray(c->evs, o);
            }
            S.finalize(st);
            st = NULL;
        }

        /* 模拟画像成果（portrait_sketches）：真实读取，features 解析为 JSON，不含 png_b64 */
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(id,''),COALESCE(target_type,''),COALESCE(name,''),COALESCE(features,''),"
                "COALESCE(note,''),COALESCE(updated_at,'') FROM portrait_sketches WHERE case_id=? "
                "ORDER BY CASE COALESCE(target_type,'') WHEN 'scene' THEN 0 WHEN 'suspect' THEN 1 "
                "WHEN 'vehicle' THEN 2 WHEN 'evidence' THEN 3 WHEN 'object' THEN 4 ELSE 5 END, "
                "COALESCE(updated_at,'') DESC, rowid DESC LIMIT 12",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* feats = ColTxt(st, 3);
                cJSON* fj = NULL;
                char ib[96], tb[24], nb[160], upb[40];
                if (!o) continue;
                if (feats && feats[0]) fj = cJSON_Parse(feats);
                if (fj && !cJSON_IsObject(fj) && !cJSON_IsArray(fj)) { cJSON_Delete(fj); fj = NULL; }
                XzFieldCopy(ib, sizeof(ib), ColTxt(st, 0), 64);
                XzFieldCopy(tb, sizeof(tb), ColTxt(st, 1), 20);
                XzFieldCopy(nb, sizeof(nb), ColTxt(st, 2), 120);
                XzFieldCopy(upb, sizeof(upb), ColTxt(st, 5), 32);
                cJSON_AddStringToObject(o, "id", ib);
                cJSON_AddStringToObject(o, "target_type", tb);
                cJSON_AddStringToObject(o, "name", nb);
                if (fj) cJSON_AddItemToObject(o, "features", fj);
                else cJSON_AddItemToObject(o, "features", cJSON_CreateObject());
                {
                    char noteBuf[300];
                    XzFieldCopy(noteBuf, sizeof(noteBuf), ColTxt(st, 4), 220);
                    cJSON_AddStringToObject(o, "note", noteBuf);
                }
                cJSON_AddStringToObject(o, "updated_at", upb);
                cJSON_AddItemToArray(c->portraits, o);
            }
            S.finalize(st);
            st = NULL;
        }
    }
    DbUnlock();
    return 1;
}

/* 画像 features 摘要（跳过 png_b64 / entities，供上下文与提示词阅读） */
static void XzPortraitFeatBrief(cJSON* f, char* out, size_t cap) {
    cJSON* it;
    size_t len = 0;
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!f || !cJSON_IsObject(f)) return;
    cJSON_ArrayForEach(it, f) {
        const char* k = it->string ? it->string : "";
        char vb[120], kv[240];
        if (!k[0] || !strcmp(k, "png_b64") || !strcmp(k, "entities")) continue;
        vb[0] = 0;
        if (cJSON_IsString(it) && it->valuestring) XzFieldCopy(vb, sizeof(vb), it->valuestring, 80);
        else if (cJSON_IsNumber(it)) { _snprintf(vb, sizeof(vb), "%.4g", it->valuedouble); vb[sizeof(vb) - 1] = 0; }
        else if (cJSON_IsBool(it)) { _snprintf(vb, sizeof(vb), "%s", cJSON_IsTrue(it) ? "true" : "false"); vb[sizeof(vb) - 1] = 0; }
        else if (cJSON_IsArray(it)) { _snprintf(vb, sizeof(vb), "[%d项]", cJSON_GetArraySize(it)); vb[sizeof(vb) - 1] = 0; }
        if (!vb[0]) continue;
        _snprintf(kv, sizeof(kv), "%s%s=%s", len ? "；" : "", k, vb);
        kv[sizeof(kv) - 1] = 0;
        if (len + strlen(kv) + 1 >= cap) break;
        memcpy(out + len, kv, strlen(kv) + 1);
        len += strlen(kv);
        if (len > 300) break;
    }
}

static char* XzCtxBuildText(XzCtx* c) {
    XzSb b;
    int i, n;
    char tmp[1024];

    SbInit(&b);
    if (!c) return NULL;

    SbAppendf(&b, "【案件】%s（类型：%s；发生时间：%s）\n",
              c->title[0] ? c->title : "未命名案件",
              c->ctype[0] ? c->ctype : "未知",
              c->occurred[0] ? c->occurred : "未知");
    SbAppend(&b, "概要：");
    SbAppend(&b, c->summary[0] ? c->summary : "（无）");
    SbAppend(&b, "\n");

    if (c->hasDims) {
        SbAppendf(&b, "【现场尺寸】长 %.2f 米 × 宽 %.2f 米 × 高 %.2f 米\n",
                  c->mlen, c->mwid, c->mhgt);
    } else {
        SbAppend(&b, "【现场尺寸】未知（无真实尺寸标定）\n");
    }

    n = cJSON_GetArraySize(c->anns);
    if (n > 0) {
        SbAppendf(&b, "【现场标注坐标】归一化 0~1 平面坐标 [x,z]（x=左右、z=前后；y 为高度不作平面坐标），共 %d 处可落位：\n", n);
        for (i = 0; i < n && i < 20; i++) {
            cJSON* a = cJSON_GetArrayItem(c->anns, i);
            double x = 0.0, z = 0.0, y = 0.0;
            const char* note;
            if (!a) continue;
            XzToNum(JGet(a, "x"), &x);
            XzToNum(JGet(a, "z"), &z);
            XzToNum(JGet(a, "y"), &y);
            note = JStr(a, "note");
            SbAppendf(&b, "- P%d kind=%s 标签=%s 坐标=[%.3f,%.3f] 高度y=%.3f 证据id=%s 备注=%s\n",
                      i + 1, JStr(a, "kind"), JStr(a, "label"), x, z, y,
                      JStr(a, "evidence_id"), note[0] ? note : "无");
        }
    } else {
        SbAppend(&b, "【现场标注坐标】无已落位现场标注（所有位置只能推测）\n");
    }

    n = cJSON_GetArraySize(c->evs);
    if (n > 0) {
        SbAppend(&b, "【证据清单】\n");
        for (i = 0; i < n && i < 12; i++) {
            cJSON* e = cJSON_GetArrayItem(c->evs, i);
            if (!e) continue;
            SbAppendf(&b, "- [%s] %s / %s / %s / 提取时间=%s\n",
                      JStr(e, "code"), JStr(e, "type"),
                      JStr(e, "description")[0] ? JStr(e, "description") : "无描述",
                      JStr(e, "id"), JStr(e, "collected_at"));
        }
    }

    /* 模拟画像成果（portrait_sketches）：画像特征与现场还原实体 */
    n = c->portraits ? cJSON_GetArraySize(c->portraits) : 0;
    if (n > 0) {
        SbAppendf(&b, "【模拟画像成果】共 %d 条（portraits，请参考其画像特征与现场实体，provenance 中注明画像 id）：\n", n);
        for (i = 0; i < n && i < 8; i++) {
            cJSON* pr = cJSON_GetArrayItem(c->portraits, i);
            const char* pid;
            const char* pt;
            const char* pn;
            cJSON* pf;
            char brief[420];
            if (!pr) continue;
            pid = JStr(pr, "id");
            pt = JStr(pr, "target_type");
            pn = JStr(pr, "name");
            pf = JGet(pr, "features");
            XzPortraitFeatBrief(pf, brief, sizeof(brief));
            SbAppendf(&b, "- portrait:%s 类型=%s 名称=%s 特征：%s\n", pid, pt, pn[0] ? pn : "未命名", brief[0] ? brief : "（无）");
            if (!strcmp(pt, "scene") && pf) {
                cJSON* ents = JGet(pf, "entities");
                if (ents && cJSON_IsArray(ents)) {
                    int en = cJSON_GetArraySize(ents), ei;
                    SbAppend(&b, "  现场实体：");
                    for (ei = 0; ei < en && ei < 12; ei++) {
                        cJSON* e = cJSON_GetArrayItem(ents, ei);
                        const char* enm;
                        const char* erole;
                        const char* ekind;
                        const char* epos;
                        const char* eact;
                        cJSON* ef;
                        char eb[160];
                        if (!e || !cJSON_IsObject(e)) continue;
                        enm = JStr(e, "name"); erole = JStr(e, "role"); ekind = JStr(e, "kind");
                        epos = JStr(e, "position"); eact = JStr(e, "action");
                        ef = JGet(e, "features");
                        XzPortraitFeatBrief(ef, eb, sizeof(eb));
                        SbAppendf(&b, "%s%s(%s/%s) 位置=%s 动作=%s 特征=%s",
                                  ei ? "；" : "", enm[0] ? enm : (erole[0] ? erole : "实体"),
                                  ekind[0] ? ekind : "suspect", erole[0] ? erole : "其他",
                                  epos[0] ? epos : "画面中央", eact[0] ? eact : "站立", eb[0] ? eb : "无");
                    }
                    SbAppend(&b, "\n");
                }
                if (JStr(pf, "env_type")[0] || JStr(pf, "time_of_day")[0] || JStr(pf, "weather")[0] ||
                    JStr(pf, "lighting")[0] || JStr(pf, "ground")[0]) {
                    SbAppendf(&b, "  现场环境：环境=%s 时段=%s 天气=%s 光线=%s 地面=%s\n",
                              JStr(pf, "env_type"), JStr(pf, "time_of_day"), JStr(pf, "weather"),
                              JStr(pf, "lighting"), JStr(pf, "ground"));
                }
            }
        }
    }

    /* 文书摘要（来自 review/narrative 输入） */
    if (c->review) {
        cJSON* docs = JGet(c->review, "documents");
        if (docs && cJSON_IsArray(docs)) {
            int shown = 0, dn = cJSON_GetArraySize(docs);
            SbAppend(&b, "【文书摘要】\n");
            for (i = 0; i < dn && shown < 4; i++) {
                cJSON* doc = cJSON_GetArrayItem(docs, i);
                const char* ct;
                char cb[520];
                if (!doc) continue;
                ct = JStr(doc, "content");
                if (!ct[0]) continue;
                XzUtf8Copy(cb, sizeof(cb), ct, 480, 1);
                if (!cb[0]) continue;
                SbAppendf(&b, "- [%s] %s：%s\n", JStr(doc, "type"), JStr(doc, "title"), cb);
                shown++;
            }
            if (shown == 0) SbAppend(&b, "（无带正文的文书）\n");
        }

        /* 涉案人员 */
        {
            cJSON* persons = JGet(c->review, "persons");
            if (persons && cJSON_IsArray(persons) && cJSON_GetArraySize(persons) > 0) {
                int pn = cJSON_GetArraySize(persons), shown = 0;
                SbAppend(&b, "【涉案人员】");
                for (i = 0; i < pn && shown < 8; i++) {
                    cJSON* p = cJSON_GetArrayItem(persons, i);
                    const char* nm = p ? JStr(p, "name") : "";
                    const char* role = p ? JStr(p, "role") : "";
                    if (!nm[0] && !role[0]) continue;
                    SbAppendf(&b, "%s%s%s %s", shown ? "、" : "", role[0] ? role : "人员", nm[0] ? "" : "", nm[0] ? nm : "");
                    shown++;
                }
                SbAppend(&b, "\n");
            }
        }

        /* 会议转写摘录 */
        {
            cJSON* utts = JGet(c->review, "utterances");
            if (utts && cJSON_IsArray(utts) && cJSON_GetArraySize(utts) > 0) {
                int un = cJSON_GetArraySize(utts), shown = 0;
                SbAppend(&b, "【会议转写摘录】\n");
                for (i = 0; i < un && shown < 4; i++) {
                    cJSON* u = cJSON_GetArrayItem(utts, i);
                    const char* tx = u ? JStr(u, "text") : "";
                    if (!tx[0]) continue;
                    XzUtf8Copy(tmp, sizeof(tmp), tx, 180, 1);
                    SbAppendf(&b, "- %s\n", tmp);
                    shown++;
                }
            }
        }
    }

    SbCapUtf8(&b, 19000);
    if (!b.p) {
        char* e = (char*)malloc(1);
        if (e) e[0] = 0;
        return e;
    }
    return b.p;
}

/* ------------------------------------------------------------------ */
/* 提示词构建                                                          */
/* ------------------------------------------------------------------ */

static char* XzBuildSystemPrompt(void) {
    static const char* sys =
        "你是刑事现场动态还原推演引擎。根据卷宗与现场标注，输出用于三维现场动画回放的推演脚本。"
        "只输出紧凑的单行 JSON（不要换行、不要 markdown 代码块、不要任何解释文字），结构必须为："
        "{\"summary\":\"一句话概述\",\"duration\":10,\"actors\":[{\"name\":\"嫌疑人\",\"color\":\"#ff5c7a\",\"t0\":0,\"t1\":10,\"path\":[[0.9,0.9],[0.6,0.5],[0.42,0.1]]}],"
        "\"events\":[{\"t\":4.5,\"type\":\"strike\",\"pos\":[0.5,0.5],\"label\":\"中文说明\",\"evidence_id\":\"\"}],\"provenance\":[\"依据：...\"]}。"
        "硬性规则："
        "1. duration 为 8~20 的秒数；actors 最多 4 个，每个 path 最多 5 个点；events 最多 8 个。"
        "2. path 与 pos 一律为 0~1 归一化平面坐标 [x,z]（x 左右、z 前后）。"
        "3. 现场标注坐标必须优先使用：主体起止/途经点与事件位置尽量直接采用标注给出的 [x,z]（标注的 y 是高度，不要当平面坐标用）；没有依据的位置放 [0.5,0.5]，并在 provenance 注明“推测”。"
        "4. actors[].name 用简短中文角色（嫌疑人/受害人/证人/物证）；color 用 #RRGGBB；t0、t1 在 0~duration 内。"
        "5. events[].type 只能是 strike（击打）、collision（碰撞）、blood（血迹）、drop（掉落）、trace（痕迹）之一；label 用中文简述；evidence_id 填所引用证据的 id，没有则填空字符串。"
        "6. provenance 为字符串数组（2~5 条），写明依据来源（标注标签、证据编号、文书名称），推测项明确写“推测”。"
        "7. 不得编造卷宗中没有的事实；信息不足时做最小合理推断并在 provenance 说明。"
        "输出必须是合法 JSON：中文都用双引号字符串，不要出现尾随逗号。";
    size_t n = strlen(sys);
    char* p = (char*)malloc(n + 1);
    if (p) memcpy(p, sys, n + 1);
    return p;
}

static char* XzBuildUserPrompt(const char* aiMode, const char* ctxText,
                               const char* instruction, cJSON* baseNorm, cJSON* baseRaw,
                               const char* branchName, const char* branchHyp) {
    XzSb b;
    char baseJson[4200];
    cJSON* bsrc = NULL;

    SbInit(&b);
    baseJson[0] = 0;
    if (baseNorm) bsrc = baseNorm;
    else if (baseRaw && cJSON_IsObject(baseRaw)) bsrc = baseRaw;
    if (bsrc) {
        char* pj = cJSON_PrintUnformatted(bsrc);
        if (pj) {
            XzFieldCopy(baseJson, sizeof(baseJson), pj, 3800);
            free(pj);
        }
    }

    if (strcmp(aiMode, "refine") == 0) {
        SbAppend(&b, "任务：对话式修改现有动态还原脚本。\n");
        SbAppendf(&b, "【用户修改指令】%s\n", instruction[0] ? instruction : "（未提供，保持原脚本）");
        SbAppendf(&b, "【现有脚本 base_script】%s\n", baseJson);
        SbAppend(&b, "要求：在现有脚本基础上严格按用户修改指令修改；未提及的主体、路径与事件必须保留；输出修改后的完整新脚本（结构与规则同系统提示，必须包含全部 actors 与 events）。\n");
    } else if (strcmp(aiMode, "branch") == 0) {
        SbAppend(&b, "任务：生成假设推演分支（用于与主干脚本对比）。\n");
        SbAppendf(&b, "【假设分支名称】%s\n", branchName[0] ? branchName : "假设分支");
        SbAppendf(&b, "【假设内容】%s\n", branchHyp[0] ? branchHyp : "（未提供明确假设，请基于卷宗提出另一合理过程）");
        SbAppendf(&b, "【主干脚本 base_script】%s\n", baseJson);
        SbAppend(&b, "要求：基于主干脚本推演一个与主干显著不同的过程假设（主体进入路线、事件顺序或关键位置至少一项明显不同），输出完整的新分支脚本；summary 必须写明该假设与主干的主要差异。\n");
    } else {
        SbAppend(&b, "任务：根据以下卷宗与现场标注，生成案发过程的动态还原脚本。\n");
        SbAppendf(&b, "【用户要求】%s\n", instruction[0] ? instruction : "无（按卷宗整体还原案发经过）");
    }
    SbAppend(&b, "【现场上下文】\n");
    SbAppend(&b, ctxText ? ctxText : "");
    SbAppend(&b, "\n要求：若现场上下文包含【模拟画像成果】（portraits），请参考其中的画像特征与现场还原实体（姓名/角色、类别、位置、动作、特征、环境）生成主体轨迹与事件，并在 provenance 中注明所依据的 portrait id。\n");
    SbAppend(&b, "请直接输出符合系统提示结构的紧凑单行 JSON。");
    if (!b.p) {
        char* e = (char*)malloc(1);
        if (e) e[0] = 0;
        return e;
    }
    return b.p;
}

/* ------------------------------------------------------------------ */
/* 本地确定性规则生成（降级路径）                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    int has;
    double x, z;
    char kind[48];
    char label[120];
    char eid[80];
} XzAnchor;

static void XzAnchorRead(cJSON* a, XzAnchor* an) {
    memset(an, 0, sizeof(*an));
    if (!a) return;
    XzToNum(JGet(a, "x"), &an->x);
    XzToNum(JGet(a, "z"), &an->z);
    XzFieldCopy(an->kind, sizeof(an->kind), JStr(a, "kind"), 32);
    XzFieldCopy(an->label, sizeof(an->label), JStr(a, "label"), 100);
    XzFieldCopy(an->eid, sizeof(an->eid), JStr(a, "evidence_id"), 64);
    an->has = 1;
}

static int XzHasAny(const char* text, const char* const* kws, int n) {
    int i;
    if (!text) return 0;
    for (i = 0; i < n; i++) {
        if (kws[i] && kws[i][0] && strstr(text, kws[i])) return 1;
    }
    return 0;
}

#define XZ_ARR_N(a) ((int)(sizeof(a) / sizeof((a)[0])))

static const char* XZ_KW_BLOOD[] = { "血", "伤口", "尸", "死", "杀害", "刺伤", "砍伤", "伤亡" };
static const char* XZ_KW_STRIKE[] = { "打", "击", "殴", "刺", "砍", "杀", "刀", "棍", "拳", "踢", "掐", "勒", "伤害" };
static const char* XZ_KW_COLLISION[] = { "撞", "碰", "摔", "倒", "跌", "翻", "坠" };
static const char* XZ_KW_DROP[] = { "掉落", "掉", "落下", "散落", "丢失", "抛弃", "扔", "抛" };
static const char* XZ_KW_THEFT[] = { "盗", "窃", "偷", "抢", "夺", "骗", "取走", "拿走", "转移", "搬", "运", "携", "赃" };
static const char* XZ_KW_VICTIM[] = { "被害", "受害", "死者", "尸体", "伤者", "被打", "被刺", "被砍", "被抢", "被绑", "重伤" };
static const char* XZ_KW_WITNESS[] = { "证人", "目击", "围观", "报案", "报警" };
static const char* XZ_KW_TRACE[] = { "足迹", "脚印", "鞋印", "指纹", "痕迹", "毛发", "纤维", "血痕" };
static const char* XZ_KW_CAMERA[] = { "监控", "视频", "录像", "摄像", "探头" };

static void XzKwAdd(char* buf, size_t cap, const char* name) {
    size_t l = strlen(buf);
    size_t m = strlen(name);
    if (l + m + 4 >= cap) return;
    if (l > 0) strcat(buf, "、");
    strcat(buf, name);
}

static void XzFirstActorEnd(cJSON* actors, double* ox, double* oz) {
    cJSON* a;
    cJSON* path;
    *ox = 0.5;
    *oz = 0.5;
    if (!actors || !cJSON_IsArray(actors)) return;
    a = cJSON_GetArrayItem(actors, 0);
    if (!a) return;
    path = JGet(a, "path");
    if (path && cJSON_IsArray(path) && cJSON_GetArraySize(path) > 0) {
        cJSON* p = cJSON_GetArrayItem(path, cJSON_GetArraySize(path) - 1);
        double x = 0.5, z = 0.5;
        if (p && cJSON_IsArray(p) && cJSON_GetArraySize(p) >= 2 &&
            XzToNum(cJSON_GetArrayItem(p, 0), &x) && XzToNum(cJSON_GetArrayItem(p, 1), &z)) {
            *ox = XzClamp(x, 0.0, 1.0);
            *oz = XzClamp(z, 0.0, 1.0);
        }
    }
}

/* ---- 模拟画像实体/特征 → 规则脚本辅助 ---- */
static void XzPtPosNorm(const char* pos, double* ox, double* oz) {
    static const struct { const char* pos; double x, z; } pt[] = {
        { "画面左侧前景", 0.22, 0.25 }, { "画面左侧中景", 0.22, 0.50 },
        { "画面中央前景", 0.50, 0.25 }, { "画面中央中景", 0.50, 0.55 }, { "画面中央", 0.50, 0.40 },
        { "画面右侧前景", 0.78, 0.25 }, { "画面右侧中景", 0.78, 0.50 },
        { "画面远景", 0.50, 0.85 }, { "背景左侧", 0.18, 0.85 }, { "背景右侧", 0.82, 0.85 }
    };
    int i;
    *ox = 0.5; *oz = 0.5;
    if (!pos || !pos[0]) return;
    for (i = 0; i < (int)(sizeof(pt) / sizeof(pt[0])); i++) {
        if (strcmp(pos, pt[i].pos) == 0) { *ox = pt[i].x; *oz = pt[i].z; return; }
    }
    for (i = 0; i < (int)(sizeof(pt) / sizeof(pt[0])); i++) {
        if (strstr(pos, pt[i].pos)) { *ox = pt[i].x; *oz = pt[i].z; return; }
    }
    if (strstr(pos, "左")) *ox = 0.22;
    else if (strstr(pos, "右")) *ox = 0.78;
    if (strstr(pos, "前景")) *oz = 0.25;
    else if (strstr(pos, "远景") || strstr(pos, "背景")) *oz = 0.85;
    else if (strstr(pos, "中景")) *oz = 0.55;
    else *oz = 0.45;
}
static const char* XzPtKindColor(const char* kind, const char* role) {
    if (role && (strstr(role, "受害") || strstr(role, "被害"))) return "#42c6ff";
    if (role && (strstr(role, "目击") || strstr(role, "证人"))) return "#6ee7a8";
    if (role && strstr(role, "民警")) return "#7c8cff";
    if (kind && strcmp(kind, "vehicle") == 0) return "#ffb347";
    if (kind && strcmp(kind, "evidence") == 0) return "#ffd23e";
    return "#ff5c7a";
}
static const char* XzPtColorHex(const char* colorText) {
    if (!colorText) return "#b9c0c9";
    if (strstr(colorText, "白")) return "#eef1f5";
    if (strstr(colorText, "黑")) return "#22252c";
    if (strstr(colorText, "银")) return "#b9c0c9";
    if (strstr(colorText, "灰")) return "#7c828c";
    if (strstr(colorText, "红")) return "#b23a3a";
    if (strstr(colorText, "蓝")) return "#2f5d9e";
    if (strstr(colorText, "黄")) return "#d9a92b";
    if (strstr(colorText, "绿")) return "#3a7a55";
    if (strstr(colorText, "棕")) return "#6e4a2f";
    if (strstr(colorText, "橙")) return "#d17a2f";
    if (strstr(colorText, "紫")) return "#6d4a9e";
    if (strstr(colorText, "粉")) return "#d98ca0";
    return "#b9c0c9";
}
static const char* XzPtActionEventType(const char* action) {
    if (!action || !action[0]) return "trace";
    if (XzHasAny(action, XZ_KW_STRIKE, XZ_ARR_N(XZ_KW_STRIKE))) return "strike";
    if (XzHasAny(action, XZ_KW_BLOOD, XZ_ARR_N(XZ_KW_BLOOD))) return "blood";
    if (XzHasAny(action, XZ_KW_COLLISION, XZ_ARR_N(XZ_KW_COLLISION))) return "collision";
    if (XzHasAny(action, XZ_KW_DROP, XZ_ARR_N(XZ_KW_DROP))) return "drop";
    return "trace";
}
static void XzPtFeatGet(cJSON* f, const char* k, char* out, size_t cap) {
    cJSON* v;
    if (!out || cap == 0) return;
    out[0] = 0;
    v = JGet(f, k);
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) {
        if (!v->valuestring[0] || !strcmp(v->valuestring, "无") || !strcmp(v->valuestring, "不确定") || !strcmp(v->valuestring, "不明")) return;
        XzFieldCopy(out, cap, v->valuestring, cap > 1 ? cap - 1 : 0);
    } else if (cJSON_IsNumber(v)) {
        _snprintf(out, cap, "%.4g", v->valuedouble);
        out[cap - 1] = 0;
    }
}
static void XzPtTextAppend(char* buf, size_t cap, const char* s) {
    size_t l;
    if (!buf || !s || !s[0]) return;
    l = strlen(buf);
    if (l >= cap - 1) return;
    if (l > 0 && l + 1 < cap) { buf[l++] = ' '; buf[l] = 0; }
    if (l < cap - 1) XzFieldCopy(buf + l, cap - l, s, cap - l - 1);
}

static cJSON* XzRuleGenerate(XzCtx* c, const char* searchText, const char* instruction) {
    const double dur = 10.0;
    cJSON* script;
    cJSON* actors;
    cJSON* events;
    XzAnchor fp, blood, cam, others[3];
    int othersN = 0;
    int i, nAnn;
    int kwBlood, kwStrike, kwCollision, kwDrop, kwTheft, kwVictim, kwWitness, kwTrace, kwCamera;
    char kws[220];
    double sp[5][2];
    int sn = 0;
    double vx = 0.5, vz = 0.5;
    int wantVictim, wantProp;
    int portraitUsed = 0;
    double sumAct, sumEv;

    memset(&fp, 0, sizeof(fp));
    memset(&blood, 0, sizeof(blood));
    memset(&cam, 0, sizeof(cam));
    memset(others, 0, sizeof(others));
    nAnn = c && c->anns ? cJSON_GetArraySize(c->anns) : 0;

    for (i = 0; i < nAnn; i++) {
        cJSON* a = cJSON_GetArrayItem(c->anns, i);
        const char* kind;
        const char* label;
        int isFp, isBlood, isCam, isObjKind;
        if (!a) continue;
        kind = JStr(a, "kind");
        label = JStr(a, "label");
        /* evidence/money/weapon/tool 等物证类标注即使是“带血刀具”也不当作血迹锚点 */
        isObjKind = (_stricmp(kind, "evidence") == 0 || _stricmp(kind, "money") == 0 ||
                     _stricmp(kind, "property") == 0 || _stricmp(kind, "weapon") == 0 ||
                     _stricmp(kind, "tool") == 0 || _stricmp(kind, "object") == 0);
        isFp = (_stricmp(kind, "footprint") == 0 || strstr(kind, "footprint") != NULL ||
                (!isObjKind && (strstr(label, "足迹") != NULL || strstr(label, "脚印") != NULL || strstr(label, "鞋印") != NULL)));
        isBlood = (_stricmp(kind, "blood") == 0 || _stricmp(kind, "stain") == 0 || strstr(kind, "blood") != NULL ||
                   (!isObjKind && strstr(label, "血") != NULL));
        isCam = (_stricmp(kind, "camera") == 0 || _stricmp(kind, "video") == 0 || strstr(kind, "camera") != NULL ||
                 (!isObjKind && strstr(label, "监控") != NULL));
        if (isFp) { if (!fp.has) XzAnchorRead(a, &fp); continue; }
        if (isBlood) { if (!blood.has) XzAnchorRead(a, &blood); continue; }
        if (isCam) { if (!cam.has) XzAnchorRead(a, &cam); continue; }
        if (othersN < 3) { XzAnchorRead(a, &others[othersN]); othersN++; }
    }

    kwBlood = XzHasAny(searchText, XZ_KW_BLOOD, XZ_ARR_N(XZ_KW_BLOOD));
    kwStrike = XzHasAny(searchText, XZ_KW_STRIKE, XZ_ARR_N(XZ_KW_STRIKE));
    kwCollision = XzHasAny(searchText, XZ_KW_COLLISION, XZ_ARR_N(XZ_KW_COLLISION));
    kwDrop = XzHasAny(searchText, XZ_KW_DROP, XZ_ARR_N(XZ_KW_DROP));
    kwTheft = XzHasAny(searchText, XZ_KW_THEFT, XZ_ARR_N(XZ_KW_THEFT));
    kwVictim = XzHasAny(searchText, XZ_KW_VICTIM, XZ_ARR_N(XZ_KW_VICTIM));
    kwWitness = XzHasAny(searchText, XZ_KW_WITNESS, XZ_ARR_N(XZ_KW_WITNESS));
    kwTrace = XzHasAny(searchText, XZ_KW_TRACE, XZ_ARR_N(XZ_KW_TRACE));
    kwCamera = XzHasAny(searchText, XZ_KW_CAMERA, XZ_ARR_N(XZ_KW_CAMERA));

    kws[0] = 0;
    if (fp.has || kwTrace) XzKwAdd(kws, sizeof(kws), "足迹/痕迹");
    if (blood.has || kwBlood) XzKwAdd(kws, sizeof(kws), "血迹/伤情");
    if (kwStrike) XzKwAdd(kws, sizeof(kws), "击打/伤害");
    if (kwCollision) XzKwAdd(kws, sizeof(kws), "碰撞/倒地");
    if (kwDrop) XzKwAdd(kws, sizeof(kws), "掉落");
    if (kwTheft) XzKwAdd(kws, sizeof(kws), "盗窃/财物转移");
    if (kwVictim) XzKwAdd(kws, sizeof(kws), "受害人");
    if (kwWitness) XzKwAdd(kws, sizeof(kws), "证人");
    if (cam.has || kwCamera) XzKwAdd(kws, sizeof(kws), "监控");

    script = cJSON_CreateObject();
    actors = cJSON_CreateArray();
    events = cJSON_CreateArray();
    if (!script || !actors || !events) {
        if (script) cJSON_Delete(script);
        if (actors) cJSON_Delete(actors);
        if (events) cJSON_Delete(events);
        return NULL;
    }

    /* ---- 嫌疑人路径：优先使用足迹标注坐标 [x,z] ---- */
    if (fp.has) {
        sp[0][0] = fp.x < 0.5 ? 0.9 : 0.1;
        sp[0][1] = fp.z < 0.5 ? 0.9 : 0.1;
        sp[1][0] = (sp[0][0] + fp.x) * 0.5;
        sp[1][1] = (sp[0][1] + fp.z) * 0.5;
        sp[2][0] = fp.x;
        sp[2][1] = fp.z;
        sn = 3;
    } else if (others[0].has) {
        sp[0][0] = others[0].x < 0.5 ? 0.9 : 0.1;
        sp[0][1] = others[0].z < 0.5 ? 0.9 : 0.1;
        sp[1][0] = (sp[0][0] + others[0].x) * 0.5;
        sp[1][1] = (sp[0][1] + others[0].z) * 0.5;
        sp[2][0] = others[0].x;
        sp[2][1] = others[0].z;
        sn = 3;
    } else {
        sp[0][0] = 0.15; sp[0][1] = 0.85;
        sp[1][0] = 0.35; sp[1][1] = 0.65;
        sp[2][0] = 0.55; sp[2][1] = 0.50;
        sp[3][0] = 0.72; sp[3][1] = 0.32;
        sn = 4;
    }
    XzAddActor(actors, "嫌疑人", "#ff5c7a", 0.0, dur, (const double (*)[2])sp, sn, dur);

    /* ---- 受害人 ---- */
    if (blood.has) { vx = blood.x; vz = blood.z; }
    else if (others[0].has) { vx = others[0].x; vz = others[0].z; }
    wantVictim = kwVictim || kwStrike || kwBlood || blood.has;
    if (wantVictim && cJSON_GetArraySize(actors) < 3) {
        double vp[2][2];
        vp[0][0] = 0.5 + (vx < 0.5 ? 0.12 : -0.12);
        vp[0][1] = 0.5 + (vz < 0.5 ? 0.12 : -0.12);
        vp[1][0] = vx;
        vp[1][1] = vz;
        XzAddActor(actors, "受害人", "#42c6ff", 0.0, dur, (const double (*)[2])vp, 2, dur);
    }

    /* ---- 物证 ---- */
    wantProp = kwTheft || kwDrop || others[0].has;
    if (wantProp && cJSON_GetArraySize(actors) < 3) {
        double pp[2][2];
        if (others[0].has) {
            pp[0][0] = others[0].x; pp[0][1] = others[0].z;
            pp[1][0] = 0.5; pp[1][1] = 0.5;
        } else if (fp.has) {
            pp[0][0] = fp.x; pp[0][1] = fp.z;
            pp[1][0] = 0.5; pp[1][1] = 0.5;
        } else {
            pp[0][0] = 0.5; pp[0][1] = 0.5;
            pp[1][0] = 0.78; pp[1][1] = 0.22;
        }
        XzAddActor(actors, "物证", "#ffd23e", 0.0, dur, (const double (*)[2])pp, 2, dur);
    }

    /* ---- 证人（仅在仍有空位时） ---- */
    if (kwWitness && cJSON_GetArraySize(actors) < 3) {
        double wp[2][2];
        wp[0][0] = 0.18; wp[0][1] = 0.22;
        wp[1][0] = 0.32; wp[1][1] = 0.36;
        XzAddActor(actors, "证人", "#6ee7a8", 0.0, dur, (const double (*)[2])wp, 2, dur);
    }

    /* ---- 事件：标注锚点优先 ---- */
    {
        char lb[220];
        if (fp.has) {
            snprintf(lb, sizeof(lb), "足迹/痕迹位置：%s", fp.label[0] ? fp.label : "现场标注");
            XzAddEvent(events, dur * 0.35, "trace", fp.x, fp.z, lb, fp.eid, dur);
        }
        if (blood.has) {
            snprintf(lb, sizeof(lb), "血迹位置：%s", blood.label[0] ? blood.label : "现场标注");
            XzAddEvent(events, dur * 0.60, "blood", blood.x, blood.z, lb, blood.eid, dur);
        }
        if (cam.has) {
            snprintf(lb, sizeof(lb), "监控位置：%s", cam.label[0] ? cam.label : "现场标注");
            XzAddEvent(events, dur * 0.20, "trace", cam.x, cam.z, lb, cam.eid, dur);
        }
        for (i = 0; i < othersN && i < 2; i++) {
            const char* t = (strstr(others[i].kind, "weapon") || strstr(others[i].kind, "tool") ||
                             strstr(others[i].kind, "knife") || strstr(others[i].label, "刀")) ? "drop" : "trace";
            snprintf(lb, sizeof(lb), "物证/痕迹位置：%s", others[i].label[0] ? others[i].label : "现场标注");
            XzAddEvent(events, dur * (0.42 + 0.12 * i), t, others[i].x, others[i].z, lb, others[i].eid, dur);
        }

        /* ---- 事件：关键词推演 ---- */
        if (kwStrike) {
            XzAddEvent(events, dur * 0.55, "strike", vx, vz, "击打/伤害行为（规则推演）", "", dur);
        }
        if (kwBlood && !blood.has) {
            XzAddEvent(events, dur * 0.65, "blood", vx, vz, "血迹形成（规则推演）", "", dur);
        }
        if (kwCollision) {
            XzAddEvent(events, dur * 0.45, "collision", sp[sn - 1][0], sp[sn - 1][1], "碰撞/倒地（规则推演）", "", dur);
        }
        if (kwTheft) {
            double tx = others[0].has ? others[0].x : 0.5;
            double tz = others[0].has ? others[0].z : 0.5;
            XzAddEvent(events, dur * 0.50, "drop", tx, tz, "财物被转移（规则推演）", "", dur);
        } else if (kwDrop && !others[0].has) {
            XzAddEvent(events, dur * 0.50, "drop", 0.5, 0.5, "物品掉落（规则推演）", "", dur);
        }
        if (kwTrace && !fp.has && !blood.has) {
            XzAddEvent(events, dur * 0.40, "trace", 0.5, 0.5, "现场痕迹（规则推演）", "", dur);
        }

        /* 至少 2 个事件 */
        if (cJSON_GetArraySize(events) < 2) {
            if (cJSON_GetArraySize(events) == 0) {
                XzAddEvent(events, dur * 0.75, "trace", sp[sn - 1][0], sp[sn - 1][1], "行为结束位置（规则推演）", "", dur);
            }
            if (cJSON_GetArraySize(events) < 2) {
                XzAddEvent(events, dur * 0.90, "trace", 0.5, 0.5, "现场综合位置（规则推断）", "", dur);
            }
        }
    }

    /* ---- 模拟画像成果：把画像实体/嫌疑人/车辆/物证/环境写入还原脚本 ---- */
    {
        int pn = c && c->portraits ? cJSON_GetArraySize(c->portraits) : 0;
        int pi;
        cJSON* pids = cJSON_CreateArray();
        for (pi = 0; pn > 0 && pi < pn && pi < 6; pi++) {
            cJSON* pr = cJSON_GetArrayItem(c->portraits, pi);
            const char* pid;
            const char* ptype;
            const char* pname;
            cJSON* pf;
            char rid[100];
            if (!pr) continue;
            pid = JStr(pr, "id");
            ptype = JStr(pr, "target_type");
            pname = JStr(pr, "name");
            pf = JGet(pr, "features");
            if (!pid[0]) continue;
            _snprintf(rid, sizeof(rid), "portrait:%s", pid);
            rid[sizeof(rid) - 1] = 0;
            if (pids && cJSON_GetArraySize(pids) < 8) cJSON_AddItemToArray(pids, cJSON_CreateString(rid));
            if (!strcmp(ptype, "scene") && pf && cJSON_IsObject(pf)) {
                char env[260], e1[40], e2[40], e3[40], e4[40], e5[40], pv[260];
                cJSON* ents = JGet(pf, "entities");
                int en = (ents && cJSON_IsArray(ents)) ? cJSON_GetArraySize(ents) : 0;
                int ei;
                XzPtFeatGet(pf, "env_type", e1, sizeof(e1));
                XzPtFeatGet(pf, "time_of_day", e2, sizeof(e2));
                XzPtFeatGet(pf, "weather", e3, sizeof(e3));
                XzPtFeatGet(pf, "lighting", e4, sizeof(e4));
                XzPtFeatGet(pf, "ground", e5, sizeof(e5));
                env[0] = 0;
                if (e1[0]) XzPtTextAppend(env, sizeof(env), e1);
                if (e2[0]) XzPtTextAppend(env, sizeof(env), e2);
                if (e3[0]) XzPtTextAppend(env, sizeof(env), e3);
                if (e4[0]) XzPtTextAppend(env, sizeof(env), e4);
                if (e5[0]) XzPtTextAppend(env, sizeof(env), e5);
                if (env[0] && cJSON_GetArraySize(events) < 8) {
                    char lb[220];
                    snprintf(lb, sizeof(lb), "现场环境（画像）：%s", env);
                    XzAddEvent(events, dur * 0.15, "trace", 0.5, 0.5, lb, "", dur);
                }
                for (ei = 0; ei < en && ei < 8; ei++) {
                    cJSON* e = cJSON_GetArrayItem(ents, ei);
                    const char* ekind;
                    const char* erole;
                    const char* enm;
                    const char* epos;
                    const char* eact;
                    cJSON* ef;
                    char label[200], v[60], nameBuf[80], lb[260];
                    double nx, nz;
                    if (!e || !cJSON_IsObject(e)) continue;
                    ekind = JStr(e, "kind");
                    if (strcmp(ekind, "vehicle") != 0 && strcmp(ekind, "evidence") != 0) ekind = "suspect";
                    erole = JStr(e, "role");
                    enm = JStr(e, "name");
                    epos = JStr(e, "position");
                    eact = JStr(e, "action");
                    ef = JGet(e, "features");
                    XzPtPosNorm(epos, &nx, &nz);
                    label[0] = 0;
                    if (enm[0]) XzPtTextAppend(label, sizeof(label), enm);
                    if (erole[0] && strcmp(erole, "其他") != 0) XzPtTextAppend(label, sizeof(label), erole);
                    if (strcmp(ekind, "vehicle") == 0) {
                        XzPtFeatGet(ef, "color", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "vehicle_type", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "plate", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                    } else if (strcmp(ekind, "evidence") == 0) {
                        XzPtFeatGet(ef, "category", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "color", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "material", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                    } else {
                        XzPtFeatGet(ef, "gender", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "glasses", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "hat", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "mask", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "clothing_outer", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "clothing_top", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                        XzPtFeatGet(ef, "bag", v, sizeof(v)); if (v[0] && !strstr(label, v)) XzPtTextAppend(label, sizeof(label), v);
                    }
                    if (eact[0] && strcmp(eact, "站立") != 0) XzPtTextAppend(label, sizeof(label), eact);
                    if (!label[0]) snprintf(label, sizeof(label), "%s", !strcmp(ekind, "vehicle") ? "车辆" : (!strcmp(ekind, "evidence") ? "物证" : "嫌疑人"));
                    /* 主体：最多 4 个 */
                    if (cJSON_GetArraySize(actors) < 4) {
                        double ep[1][2];
                        ep[0][0] = nx;
                        ep[0][1] = nz;
                        XzUtf8Copy(nameBuf, sizeof(nameBuf), label, 60, 1);
                        XzAddActor(actors, nameBuf, XzPtKindColor(ekind, erole), 0.0, dur, (const double (*)[2])ep, 1, dur);
                    }
                    /* 事件：实体位置 + 动作类型 */
                    if (cJSON_GetArraySize(events) < 8) {
                        double t = dur * (0.30 + 0.05 * ei);
                        if (t > dur * 0.9) t = dur * 0.9;
                        snprintf(lb, sizeof(lb), "画像实体：%s%s%s", label, (eact[0] && strcmp(eact, "站立") != 0) ? " · " : "", (eact[0] && strcmp(eact, "站立") != 0) ? eact : "");
                        XzAddEvent(events, t, XzPtActionEventType(eact), nx, nz, lb, "", dur);
                    }
                }
                snprintf(pv, sizeof(pv), "依据：模拟画像现场还原图《%s》（%s）实体 %d 个%s%s",
                         pname[0] ? pname : "现场还原图", rid, en,
                         env[0] ? "；环境：" : "", env[0] ? env : "");
                XzProvAdd(script, pv);
                portraitUsed++;
            } else if (!strcmp(ptype, "suspect") && pf && cJSON_IsObject(pf)) {
                char brief[300], nm[100], raw[340], lb[300], pv[420];
                XzPortraitFeatBrief(pf, brief, sizeof(brief));
                if (brief[0] || pname[0]) {
                    snprintf(raw, sizeof(raw), "嫌疑人·%s", brief[0] ? brief : pname);
                    XzUtf8Copy(nm, sizeof(nm), raw, 64, 1);
                    if (cJSON_GetArraySize(actors) > 0) {
                        cJSON* a0 = cJSON_GetArrayItem(actors, 0);
                        if (a0) {
                            cJSON_DeleteItemFromObjectCaseSensitive(a0, "name");
                            cJSON_AddStringToObject(a0, "name", nm);
                        }
                    }
                    if (cJSON_GetArraySize(events) < 8) {
                        snprintf(lb, sizeof(lb), "嫌疑人画像特征：%s", brief[0] ? brief : pname);
                        XzAddEvent(events, dur * 0.22, "trace", sp[sn - 1][0], sp[sn - 1][1], lb, "", dur);
                    }
                }
                snprintf(pv, sizeof(pv), "依据：模拟画像嫌疑人画像《%s》（%s）特征：%s",
                         pname[0] ? pname : "嫌疑人画像", rid, brief[0] ? brief : "无");
                XzProvAdd(script, pv);
                portraitUsed++;
            } else if (!strcmp(ptype, "vehicle") && pf && cJSON_IsObject(pf)) {
                char col[40], vt[40], raw[240], label[80], lb[240], pv[400];
                double vx2 = 0.78, vz2 = 0.30;
                XzPtFeatGet(pf, "color", col, sizeof(col));
                XzPtFeatGet(pf, "vehicle_type", vt, sizeof(vt));
                raw[0] = 0;
                if (pname[0]) XzPtTextAppend(raw, sizeof(raw), pname);
                else XzPtTextAppend(raw, sizeof(raw), "车辆");
                if (col[0] && !strstr(raw, col)) XzPtTextAppend(raw, sizeof(raw), col);
                if (vt[0] && !strstr(raw, vt)) XzPtTextAppend(raw, sizeof(raw), vt);
                XzUtf8Copy(label, sizeof(label), raw, 56, 1);
                if (cJSON_GetArraySize(actors) < 4) {
                    double vp[1][2];
                    vp[0][0] = vx2; vp[0][1] = vz2;
                    XzAddActor(actors, label, XzPtColorHex(col[0] ? col : pname), 0.0, dur, (const double (*)[2])vp, 1, dur);
                }
                if (cJSON_GetArraySize(events) < 8) {
                    snprintf(lb, sizeof(lb), "车辆画像：%s", label);
                    XzAddEvent(events, dur * 0.25, "trace", vx2, vz2, lb, "", dur);
                }
                snprintf(pv, sizeof(pv), "依据：模拟画像车辆画像《%s》（%s）颜色=%s 类型=%s",
                         pname[0] ? pname : label, rid, col[0] ? col : "未知", vt[0] ? vt : "未知");
                XzProvAdd(script, pv);
                portraitUsed++;
            } else if (pf && cJSON_IsObject(pf)) {
                char brief[260], raw[300], label[80], lb[280], pv[400];
                XzPortraitFeatBrief(pf, brief, sizeof(brief));
                snprintf(raw, sizeof(raw), "物证·%s", pname[0] ? pname : "画像物证");
                XzUtf8Copy(label, sizeof(label), raw, 56, 1);
                if (cJSON_GetArraySize(actors) < 4) {
                    double ep[1][2];
                    ep[0][0] = 0.50; ep[0][1] = 0.58;
                    XzAddActor(actors, label, "#ffd23e", 0.0, dur, (const double (*)[2])ep, 1, dur);
                }
                if (cJSON_GetArraySize(events) < 8) {
                    snprintf(lb, sizeof(lb), "物证画像：%s%s%s", pname[0] ? pname : "物证", brief[0] ? " " : "", brief[0] ? brief : "");
                    XzAddEvent(events, dur * 0.55, "drop", 0.50, 0.58, lb, "", dur);
                }
                snprintf(pv, sizeof(pv), "依据：模拟画像物证画像《%s》（%s）特征：%s",
                         pname[0] ? pname : "物证画像", rid, brief[0] ? brief : "无");
                XzProvAdd(script, pv);
                portraitUsed++;
            }
        }
        if (pids) {
            if (cJSON_GetArraySize(pids) > 0) cJSON_AddItemToObject(script, "_portrait_ids", pids);
            else cJSON_Delete(pids);
        }
    }

    XzSortEvents(events);
    while (cJSON_GetArraySize(events) > 6) {
        cJSON_DeleteItemFromArray(events, cJSON_GetArraySize(events) - 1);
    }

    /* ---- summary ---- */
    {
        char sum[900];
        sumAct = cJSON_GetArraySize(actors);
        sumEv = cJSON_GetArraySize(events);
        if (kws[0]) {
            snprintf(sum, sizeof(sum),
                     "本地规则推演：基于现场标注 %d 处与卷宗文本（关键词：%s），还原 %d 个主体轨迹、%d 个事件",
                     nAnn, kws, (int)sumAct, (int)sumEv);
        } else {
            snprintf(sum, sizeof(sum),
                     "本地规则推演：基于现场标注 %d 处与卷宗文本，还原 %d 个主体轨迹、%d 个事件",
                     nAnn, (int)sumAct, (int)sumEv);
        }
        if (portraitUsed > 0) {
            size_t sl = strlen(sum);
            if (sl + 48 < sizeof(sum)) {
                _snprintf(sum + sl, sizeof(sum) - sl, "；结合模拟画像成果 %d 份", portraitUsed);
                sum[sizeof(sum) - 1] = 0;
            }
        }
        sum[sizeof(sum) - 1] = 0;
        cJSON_AddStringToObject(script, "summary", sum);
    }

    /* ---- provenance ---- */
    {
        char pv[260];
        if (fp.has) {
            snprintf(pv, sizeof(pv), "依据：现场标注《%s》坐标[x,z]=[%.2f,%.2f]",
                     fp.label[0] ? fp.label : "足迹", fp.x, fp.z);
            XzProvAdd(script, pv);
        }
        if (blood.has) {
            snprintf(pv, sizeof(pv), "依据：现场标注《%s》坐标[x,z]=[%.2f,%.2f]",
                     blood.label[0] ? blood.label : "血迹", blood.x, blood.z);
            XzProvAdd(script, pv);
        }
        for (i = 0; i < othersN && i < 2; i++) {
            snprintf(pv, sizeof(pv), "依据：现场标注《%s》坐标[x,z]=[%.2f,%.2f]",
                     others[i].label[0] ? others[i].label : "物证", others[i].x, others[i].z);
            XzProvAdd(script, pv);
        }
        if (kws[0]) {
            snprintf(pv, sizeof(pv), "依据：卷宗概要/证据/文书关键词（%s）", kws);
            XzProvAdd(script, pv);
        } else {
            XzProvAdd(script, "依据：卷宗概要、证据与文书文本（未匹配到具体动作关键词）");
        }
        if (!fp.has && !blood.has && othersN == 0) {
            XzProvAdd(script, "说明：现场无已落位标注坐标，所有位置均为规则推测（约 [0.5,0.5]），非实测坐标");
        } else {
            XzProvAdd(script, "说明：未直接对应现场标注的位置为规则推测，需结合现场核实");
        }
        if (instruction[0]) {
            char iv[160];
            XzFieldCopy(iv, sizeof(iv), instruction, 120);
            snprintf(pv, sizeof(pv), "用户要求：%s", iv);
            XzProvAdd(script, pv);
        }
    }

    cJSON_AddNumberToObject(script, "duration", dur);
    cJSON_AddItemToObject(script, "actors", actors);
    cJSON_AddItemToObject(script, "events", events);
    return script;
}

/* 在已有脚本上按指令做确定性修改（refine 降级） */
static cJSON* XzRuleRefine(cJSON* base, const char* instruction) {
    char instr[180];
    cJSON* actors;
    cJSON* events;
    double dur = 10.0, d;
    int changed = 0;
    if (!base || !cJSON_IsObject(base)) return base;
    XzFieldCopy(instr, sizeof(instr), instruction, 150);
    if (XzToNum(JGet(base, "duration"), &d) && d > 0) dur = XzClamp(d, 8.0, 20.0);

    actors = JGet(base, "actors");
    if (!actors || !cJSON_IsArray(actors)) {
        actors = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(base, "actors");
        cJSON_AddItemToObject(base, "actors", actors);
    }
    events = JGet(base, "events");
    if (!events || !cJSON_IsArray(events)) {
        events = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(base, "events");
        cJSON_AddItemToObject(base, "events", events);
    }
    if (!actors || !events) return base;

    /* 时长调整 */
    if (strstr(instruction, "快")) {
        double nd = dur * 0.8;
        if (nd < 8.0) nd = 8.0;
        if (nd < dur - 0.01) { dur = nd; changed = 1; }
    } else if (strstr(instruction, "慢") || strstr(instruction, "久")) {
        double nd = dur * 1.25;
        if (nd > 20.0) nd = 20.0;
        if (nd > dur + 0.01) { dur = nd; changed = 1; }
    }
    if (changed) {
        cJSON_DeleteItemFromObjectCaseSensitive(base, "duration");
        cJSON_AddNumberToObject(base, "duration", dur);
    }

    /* 时间夹紧到新时长 */
    {
        int i, n = cJSON_GetArraySize(events);
        for (i = 0; i < n; i++) {
            cJSON* e = cJSON_GetArrayItem(events, i);
            double t;
            if (e && XzToNum(JGet(e, "t"), &t)) {
                t = XzClamp(t, 0.0, dur);
                cJSON_DeleteItemFromObjectCaseSensitive(e, "t");
                cJSON_AddNumberToObject(e, "t", t);
            }
        }
        n = cJSON_GetArraySize(actors);
        for (i = 0; i < n; i++) {
            cJSON* a = cJSON_GetArrayItem(actors, i);
            double t0 = 0.0, t1 = dur;
            if (!a) continue;
            if (XzToNum(JGet(a, "t0"), &t0)) t0 = XzClamp(t0, 0.0, dur);
            if (XzToNum(JGet(a, "t1"), &t1)) t1 = XzClamp(t1, 0.0, dur);
            if (!(t1 > t0)) {
                if (t0 >= dur - 1e-6) t0 = 0.0;
                t1 = dur;
                if (!(t1 > t0)) t1 = t0 + 0.1;
            }
            cJSON_DeleteItemFromObjectCaseSensitive(a, "t0");
            cJSON_DeleteItemFromObjectCaseSensitive(a, "t1");
            cJSON_AddNumberToObject(a, "t0", t0);
            cJSON_AddNumberToObject(a, "t1", t1);
        }
    }

    /* 增加主体 */
    if (strstr(instruction, "增加") || strstr(instruction, "添加") || strstr(instruction, "加入") || strstr(instruction, "新增")) {
        const char* aname = NULL;
        const char* acolor = NULL;
        if (strstr(instruction, "受害") || strstr(instruction, "被害")) { aname = "受害人"; acolor = "#42c6ff"; }
        else if (strstr(instruction, "证人")) { aname = "证人"; acolor = "#6ee7a8"; }
        else if (strstr(instruction, "嫌疑")) { aname = "嫌疑人"; acolor = "#ff5c7a"; }
        else if (strstr(instruction, "物证")) { aname = "物证"; acolor = "#ffd23e"; }
        if (aname && cJSON_GetArraySize(actors) < 4) {
            double ap[2][2];
            ap[0][0] = 0.5; ap[0][1] = 0.5;
            ap[1][0] = (strcmp(aname, "受害人") == 0) ? 0.42 : 0.6;
            ap[1][1] = (strcmp(aname, "受害人") == 0) ? 0.58 : 0.4;
            XzAddActor(actors, aname, acolor, 0.0, dur, (const double (*)[2])ap, 2, dur);
            changed = 1;
        }
    }

    /* 删除主体（至少保留一个） */
    if (strstr(instruction, "删除") || strstr(instruction, "移除") || strstr(instruction, "去掉") || strstr(instruction, "去除")) {
        const char* target = NULL;
        if (strstr(instruction, "受害") || strstr(instruction, "被害")) target = "受害";
        else if (strstr(instruction, "证人")) target = "证人";
        else if (strstr(instruction, "嫌疑")) target = "嫌疑";
        else if (strstr(instruction, "物证")) target = "物证";
        if (target) {
            int i;
            for (i = cJSON_GetArraySize(actors) - 1; i >= 0; i--) {
                cJSON* a = cJSON_GetArrayItem(actors, i);
                if (!a) continue;
                if (strstr(JStr(a, "name"), target) && cJSON_GetArraySize(actors) > 1) {
                    cJSON_DeleteItemFromArray(actors, i);
                    changed = 1;
                }
            }
        }
    }

    /* 按指令补充事件 */
    {
        double ex = 0.5, ez = 0.5;
        int canAdd;
        XzFirstActorEnd(actors, &ex, &ez);
        canAdd = cJSON_GetArraySize(events) < 8;
        if (canAdd && strstr(instruction, "血")) {
            XzAddEvent(events, dur * 0.65, "blood", ex, ez, "按指令补充血迹事件（规则推演）", "", dur);
            changed = 1;
            canAdd = cJSON_GetArraySize(events) < 8;
        }
        if (canAdd && (strstr(instruction, "击打") || strstr(instruction, "击") || strstr(instruction, "打") ||
                       strstr(instruction, "刺") || strstr(instruction, "砍"))) {
            XzAddEvent(events, dur * 0.55, "strike", ex, ez, "按指令补充击打事件（规则推演）", "", dur);
            changed = 1;
            canAdd = cJSON_GetArraySize(events) < 8;
        }
        if (canAdd && (strstr(instruction, "碰撞") || strstr(instruction, "撞") || strstr(instruction, "倒") ||
                       strstr(instruction, "摔"))) {
            XzAddEvent(events, dur * 0.45, "collision", ex, ez, "按指令补充碰撞事件（规则推演）", "", dur);
            changed = 1;
            canAdd = cJSON_GetArraySize(events) < 8;
        }
        if (canAdd && (strstr(instruction, "掉落") || strstr(instruction, "掉") || strstr(instruction, "落") ||
                       strstr(instruction, "抛"))) {
            XzAddEvent(events, dur * 0.50, "drop", ex, ez, "按指令补充掉落事件（规则推演）", "", dur);
            changed = 1;
            canAdd = cJSON_GetArraySize(events) < 8;
        }
        if (canAdd && strstr(instruction, "痕迹")) {
            XzAddEvent(events, dur * 0.40, "trace", 0.5, 0.5, "按指令补充痕迹事件（规则推演）", "", dur);
            changed = 1;
            canAdd = cJSON_GetArraySize(events) < 8;
        }
    }

    /* 未命中具体关键词时也保证产生确定性修改（增加关注点事件 / 改写末事件标签） */
    if (!changed) {
        if (cJSON_GetArraySize(events) < 8) {
            char lb2[260];
            snprintf(lb2, sizeof(lb2), "按指令调整关注点：%s", instr[0] ? instr : "脚本细节");
            XzAddEvent(events, dur * 0.50, "trace", 0.5, 0.5, lb2, "", dur);
        } else if (cJSON_GetArraySize(events) > 0) {
            cJSON* e = cJSON_GetArrayItem(events, cJSON_GetArraySize(events) - 1);
            if (e) {
                char lb2[260];
                snprintf(lb2, sizeof(lb2), "按指令调整：%s", instr[0] ? instr : "脚本细节");
                cJSON_DeleteItemFromObjectCaseSensitive(e, "label");
                cJSON_AddStringToObject(e, "label", lb2);
            }
        }
        changed = 1;
    }

    /* summary 与 provenance */
    {
        char old[320], ns[760], fin[620];
        XzFieldCopy(old, sizeof(old), JStr(base, "summary"), 240);
        snprintf(ns, sizeof(ns), "已按指令修改：%s%s%s",
                 instr[0] ? instr : "（未提供指令）", old[0] ? "；原脚本：" : "", old[0] ? old : "");
        XzUtf8Copy(fin, sizeof(fin), ns, 520, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(base, "summary");
        cJSON_AddStringToObject(base, "summary", fin);
    }
    {
        char pv[260];
        snprintf(pv, sizeof(pv), "修改指令：%s", instr[0] ? instr : "（无）");
        XzProvAdd(base, pv);
        XzProvAdd(base, "说明：以上为基于原脚本的本地规则确定性修改，需结合现场核实");
    }
    XzSortEvents(events);
    (void)changed;
    return base;
}

/* 生成假设分支（降级）：路径绕行 + 事件镜像/后移 + 写入假设 */
static cJSON* XzRuleBranch(cJSON* base, const char* name, const char* hyp, const char* instruction) {
    cJSON* actors;
    cJSON* events;
    double dur = 10.0, d;
    char hy[240];
    (void)instruction;
    if (!base || !cJSON_IsObject(base)) return base;
    XzFieldCopy(hy, sizeof(hy), hyp, 180);
    if (XzToNum(JGet(base, "duration"), &d) && d > 0) dur = XzClamp(d, 8.0, 20.0);

    actors = JGet(base, "actors");
    if (!actors || !cJSON_IsArray(actors)) {
        actors = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(base, "actors");
        cJSON_AddItemToObject(base, "actors", actors);
    }
    events = JGet(base, "events");
    if (!events || !cJSON_IsArray(events)) {
        events = cJSON_CreateArray();
        cJSON_DeleteItemFromObjectCaseSensitive(base, "events");
        cJSON_AddItemToObject(base, "events", events);
    }
    if (!actors || !events) return base;

    /* 1) 首个主体路径旋转 90°：[x,z] -> [1-z, x]，形成显著不同的绕行路线 */
    {
        cJSON* a = cJSON_GetArrayItem(actors, 0);
        cJSON* path = a ? JGet(a, "path") : NULL;
        if (path && cJSON_IsArray(path)) {
            int i, n = cJSON_GetArraySize(path);
            for (i = 0; i < n; i++) {
                cJSON* p = cJSON_GetArrayItem(path, i);
                double x, z;
                if (p && cJSON_IsArray(p) && cJSON_GetArraySize(p) >= 2 &&
                    XzToNum(cJSON_GetArrayItem(p, 0), &x) && XzToNum(cJSON_GetArrayItem(p, 1), &z)) {
                    double nx = XzClamp(1.0 - z, 0.0, 1.0);
                    double nz = XzClamp(x, 0.0, 1.0);
                    cJSON_ReplaceItemInArray(p, 0, cJSON_CreateNumber(nx));
                    cJSON_ReplaceItemInArray(p, 1, cJSON_CreateNumber(nz));
                }
            }
        }
    }

    /* 2) 事件位置镜像（x -> 1-x）并整体后移约 10% 时长 */
    {
        int i, n = cJSON_GetArraySize(events);
        for (i = 0; i < n; i++) {
            cJSON* e = cJSON_GetArrayItem(events, i);
            double t, x, z;
            if (!e) continue;
            if (XzToNum(JGet(e, "t"), &t)) {
                t = XzClamp(t + dur * 0.1, 0.0, dur);
                cJSON_DeleteItemFromObjectCaseSensitive(e, "t");
                cJSON_AddNumberToObject(e, "t", t);
            }
            {
                cJSON* pos = JGet(e, "pos");
                if (pos && cJSON_IsArray(pos) && cJSON_GetArraySize(pos) >= 2 &&
                    XzToNum(cJSON_GetArrayItem(pos, 0), &x) && XzToNum(cJSON_GetArrayItem(pos, 1), &z)) {
                    double nx = XzClamp(1.0 - x, 0.0, 1.0);
                    cJSON_ReplaceItemInArray(pos, 0, cJSON_CreateNumber(nx));
                }
            }
        }
    }

    /* 3) 依据假设关键词补充一个分支特有事件 */
    {
        double ex = 0.5, ez = 0.5;
        const char* etype = "trace";
        const char* elabel = "假设推演：关键位置";
        XzFirstActorEnd(actors, &ex, &ez);
        if (strstr(hyp, "血")) { etype = "blood"; elabel = "假设推演：出现血迹"; }
        else if (strstr(hyp, "撞") || strstr(hyp, "碰") || strstr(hyp, "倒")) { etype = "collision"; elabel = "假设推演：发生碰撞/倒地"; }
        else if (strstr(hyp, "打") || strstr(hyp, "击") || strstr(hyp, "刺") || strstr(hyp, "砍") || strstr(hyp, "伤")) { etype = "strike"; elabel = "假设推演：发生击打/伤害"; }
        else if (strstr(hyp, "掉") || strstr(hyp, "丢") || strstr(hyp, "落") || strstr(hyp, "抛")) { etype = "drop"; elabel = "假设推演：物品掉落"; }
        if (cJSON_GetArraySize(events) < 8) {
            XzAddEvent(events, dur * 0.70, etype, ex, ez, elabel, "", dur);
        }
    }

    /* 4) summary / provenance */
    {
        char ns[860], fin[620];
        snprintf(ns, sizeof(ns),
                 "假设分支「%s」：%s。与主干对比：首个主体改走绕行路线，事件位置镜像、时序后移约10%%（本地规则推演）",
                 name[0] ? name : "假设分支", hy[0] ? hy : "未提供具体假设");
        XzUtf8Copy(fin, sizeof(fin), ns, 520, 1);
        cJSON_DeleteItemFromObjectCaseSensitive(base, "summary");
        cJSON_AddStringToObject(base, "summary", fin);
    }
    {
        char pv[280];
        snprintf(pv, sizeof(pv), "假设分支：%s（本地规则推演）", hy[0] ? hy : "未提供");
        XzProvAdd(base, pv);
        XzProvAdd(base, "对比主干：主体路径改为绕行路线、事件位置镜像并延后约10%，与主干显著不同");
    }
    XzSortEvents(events);
    return base;
}

/* ------------------------------------------------------------------ */
/* 最终脚本字段收尾：branch / instruction / provenance / meta          */
/* ------------------------------------------------------------------ */

static void XzFinalizeScript(cJSON* script, const char* mode, const char* instruction,
                             const char* branchName, const char* branchHyp,
                             cJSON* baseRaw, int aiUsed, const char* cid) {
    cJSON* prov;
    cJSON* meta;

    if (!script || !cJSON_IsObject(script)) return;

    /* branch 字段 */
    if (strcmp(mode, "branch") == 0) {
        cJSON* br;
        const char* cur = JStr(script, "summary");
        /* 保证 summary 说明与主干对比 */
        if (cur[0] && !strstr(cur, "假设") && !strstr(cur, "分支")) {
            char ns[760], fin[620];
            snprintf(ns, sizeof(ns), "假设分支「%s」：%s", branchName[0] ? branchName : "假设分支", cur);
            XzUtf8Copy(fin, sizeof(fin), ns, 480, 1);
            cJSON_DeleteItemFromObjectCaseSensitive(script, "summary");
            cJSON_AddStringToObject(script, "summary", fin);
        }
        cJSON_DeleteItemFromObjectCaseSensitive(script, "branch");
        br = cJSON_CreateObject();
        if (br) {
            cJSON_AddStringToObject(br, "name", branchName[0] ? branchName : "假设分支");
            cJSON_AddStringToObject(br, "hypothesis", branchHyp[0] ? branchHyp : "");
            cJSON_AddItemToObject(script, "branch", br);
        }
    } else if (strcmp(mode, "refine") == 0) {
        cJSON* bbr = baseRaw && cJSON_IsObject(baseRaw) ? JGet(baseRaw, "branch") : NULL;
        if (bbr && cJSON_IsObject(bbr)) {
            cJSON_DeleteItemFromObjectCaseSensitive(script, "branch");
            cJSON_AddItemToObject(script, "branch", cJSON_Duplicate(bbr, 1));
        }
    } else {
        if (JGet(script, "branch")) cJSON_DeleteItemFromObjectCaseSensitive(script, "branch");
    }

    /* instruction */
    if (instruction && instruction[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(script, "instruction");
        cJSON_AddStringToObject(script, "instruction", instruction);
    }

    /* provenance 至少一条 */
    prov = JGet(script, "provenance");
    if (!prov || !cJSON_IsArray(prov) || cJSON_GetArraySize(prov) == 0) {
        cJSON_DeleteItemFromObjectCaseSensitive(script, "provenance");
        prov = cJSON_CreateArray();
        if (prov) {
            cJSON_AddItemToArray(prov, cJSON_CreateString("依据：卷宗与现场标注（推演结果需结合现场核实）"));
            cJSON_AddItemToObject(script, "provenance", prov);
        }
    }

    /* meta */
    cJSON_DeleteItemFromObjectCaseSensitive(script, "meta");
    meta = cJSON_CreateObject();
    if (meta) {
        char now[40] = "";
        NowStr(now, (int)sizeof(now));
        cJSON_AddStringToObject(meta, "mode", mode);
        cJSON_AddStringToObject(meta, "source", aiUsed ? "ai" : "rule");
        cJSON_AddBoolToObject(meta, "ai_used", aiUsed ? 1 : 0);
        cJSON_AddStringToObject(meta, "at", now);
        cJSON_AddStringToObject(meta, "case_id", cid ? cid : "");
        /* 本地规则生成时记录的画像来源 id（portrait:<id>）写入 meta 并清理临时字段 */
        {
            cJSON* pids = JGet(script, "_portrait_ids");
            if (pids && cJSON_IsArray(pids) && cJSON_GetArraySize(pids) > 0) {
                cJSON* dup = cJSON_Duplicate(pids, 1);
                if (dup) cJSON_AddItemToObject(meta, "portraits", dup);
                cJSON_AddNumberToObject(meta, "portrait_count", cJSON_GetArraySize(pids));
                cJSON_AddStringToObject(meta, "portrait_source", "portrait_sketches");
            }
            if (pids) cJSON_DeleteItemFromObjectCaseSensitive(script, "_portrait_ids");
        }
        cJSON_AddItemToObject(script, "meta", meta);
    }

    /* summary 兜底 */
    if (!JStr(script, "summary")[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(script, "summary");
        cJSON_AddStringToObject(script, "summary", "动态还原推演脚本");
    }
}

/* ------------------------------------------------------------------ */
/* 动作入口                                                            */
/* ------------------------------------------------------------------ */

static char* XzFailJson(cJSON* res, const char* msg) {
    char* out;
    cJSON_AddBoolToObject(res, "ok", 0);
    cJSON_AddStringToObject(res, "message", msg ? msg : "生成失败");
    out = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    return out;
}

char* XzReenactAction(const char* name, cJSON* args, const char* user) {
    cJSON* res;
    char cid[128];
    char mode[16];
    char instruction[2048];
    char branchName[128];
    char branchHyp[1024];
    cJSON* baseRaw = NULL;
    cJSON* baseNorm = NULL;
    XzCtx ctx;
    int ctxOk = 0;
    char* ctxText = NULL;
    XzSb searchSb;
    const char* aiMode;
    cJSON* finalScript = NULL;
    int ai_tried = 0;
    int ai_ok = 0;
    int ai_bad = 0;
    char ai_err[256];
    char msg[700];
    char sumBuf[600];
    char* outJson;
    int aiUsed;

    if (!name || strcmp(name, "scene.reenact.generate") != 0) return NULL;

    res = cJSON_CreateObject();
    if (!res) return NULL;

    XzFieldCopy(cid, sizeof(cid), JStr(args, "case_id"), 100);
    if (!cid[0]) return XzFailJson(res, "缺少 case_id：请先选择案件");

    {
        char mb[24];
        XzFieldCopy(mb, sizeof(mb), JStr(args, "mode"), 20);
        if (_stricmp(mb, "refine") == 0) snprintf(mode, sizeof(mode), "%s", "refine");
        else if (_stricmp(mb, "branch") == 0) snprintf(mode, sizeof(mode), "%s", "branch");
        else snprintf(mode, sizeof(mode), "%s", "generate");
    }

    XzFieldCopy(instruction, sizeof(instruction), JStr(args, "instruction"), 1600);
    if (strcmp(mode, "refine") == 0 && !instruction[0]) {
        return XzFailJson(res, "请输入修改指令（对话改脚本需要 instruction）");
    }

    branchName[0] = 0;
    branchHyp[0] = 0;
    {
        cJSON* bj = JGet(args, "branch");
        if (bj && cJSON_IsObject(bj)) {
            XzFieldCopy(branchName, sizeof(branchName), JStr(bj, "name"), 100);
            XzFieldCopy(branchHyp, sizeof(branchHyp), JStr(bj, "hypothesis"), 900);
        } else if (bj && cJSON_IsString(bj) && bj->valuestring) {
            XzFieldCopy(branchHyp, sizeof(branchHyp), bj->valuestring, 900);
        }
    }
    if (strcmp(mode, "branch") == 0) {
        if (!branchHyp[0] && instruction[0]) XzFieldCopy(branchHyp, sizeof(branchHyp), instruction, 900);
        if (!branchHyp[0]) snprintf(branchHyp, sizeof(branchHyp), "%s", "嫌疑人沿另一条路线进入现场，实施行为后从相反方向离开");
        if (!branchName[0]) snprintf(branchName, sizeof(branchName), "%s", "假设分支");
        if (!instruction[0]) XzFieldCopy(instruction, sizeof(instruction), branchHyp, 900);
    }

    /* base_script：cJSON 对象或 JSON 字符串 */
    {
        cJSON* bv = JGet(args, "base_script");
        if (bv) {
            if (cJSON_IsObject(bv)) {
                baseRaw = cJSON_Duplicate(bv, 1);
            } else if (cJSON_IsString(bv) && bv->valuestring && bv->valuestring[0]) {
                baseRaw = cJSON_Parse(bv->valuestring);
                if (baseRaw && !cJSON_IsObject(baseRaw)) { cJSON_Delete(baseRaw); baseRaw = NULL; }
                if (!baseRaw) baseRaw = XzParseAiJson(bv->valuestring);
                if (baseRaw && !cJSON_IsObject(baseRaw)) { cJSON_Delete(baseRaw); baseRaw = NULL; }
            }
        }
    }
    if (strcmp(mode, "generate") != 0 && baseRaw) {
        baseNorm = XzNormScript(baseRaw);
    }
    aiMode = (strcmp(mode, "generate") == 0 || baseNorm) ? mode : "generate";

    /* ---- 收集卷宗与现场上下文（内部自行加锁/解锁） ---- */
    ctxOk = XzCtxLoad(cid, &ctx);
    if (!ctxOk) {
        if (baseNorm) cJSON_Delete(baseNorm);
        if (baseRaw) cJSON_Delete(baseRaw);
        return XzFailJson(res, "读取案件上下文失败");
    }
    ctxText = XzCtxBuildText(&ctx);
    SbInit(&searchSb);
    SbAppend(&searchSb, ctxText ? ctxText : "");
    SbAppend(&searchSb, "\n");
    SbAppend(&searchSb, instruction);

    /* ---- AI 调用（Db 锁外） ---- */
    ai_err[0] = 0;
    if (AiHasDeepSeek()) {
        char* sys;
        char* usr;
        ai_tried = 1;
        sys = XzBuildSystemPrompt();
        usr = XzBuildUserPrompt(aiMode, ctxText ? ctxText : "", instruction, baseNorm, baseRaw, branchName, branchHyp);
        if (sys && usr) {
            char* out = (char*)malloc(16384);
            if (out) {
                char err[256] = "";
                int ok = AiChatSimpleRole("extract", cid, sys, usr, out, 16384, err, sizeof(err));
                if (ok) {
                    cJSON* raw = XzParseAiJson(out);
                    if (raw) {
                        finalScript = XzNormScript(raw);
                        cJSON_Delete(raw);
                    }
                    if (finalScript) ai_ok = 1;
                    else ai_bad = 1;
                } else {
                    XzFieldCopy(ai_err, sizeof(ai_err), err, 200);
                }
                free(out);
            }
        }
        free(sys);
        free(usr);
    }

    /* ---- 降级：本地确定性规则生成 / 修改 ---- */
    if (!finalScript) {
        if (strcmp(mode, "refine") == 0 && baseNorm) {
            finalScript = XzRuleRefine(cJSON_Duplicate(baseNorm, 1), instruction);
        } else if (strcmp(mode, "branch") == 0 && baseNorm) {
            finalScript = XzRuleBranch(cJSON_Duplicate(baseNorm, 1), branchName, branchHyp, instruction);
        } else {
            cJSON* gen = XzRuleGenerate(&ctx, searchSb.p ? searchSb.p : "", instruction);
            if (!gen) {
                SbFree(&searchSb);
                free(ctxText);
                XzCtxFree(&ctx);
                if (baseNorm) cJSON_Delete(baseNorm);
                if (baseRaw) cJSON_Delete(baseRaw);
                return XzFailJson(res, "生成动态还原脚本失败：内存不足");
            }
            if (strcmp(mode, "refine") == 0) {
                finalScript = XzRuleRefine(gen, instruction);
                if (!finalScript) finalScript = gen;
            } else if (strcmp(mode, "branch") == 0) {
                finalScript = XzRuleBranch(gen, branchName, branchHyp, instruction);
                if (!finalScript) finalScript = gen;
            } else {
                finalScript = gen;
            }
        }
    }

    if (!finalScript) {
        SbFree(&searchSb);
        free(ctxText);
        XzCtxFree(&ctx);
        if (baseNorm) cJSON_Delete(baseNorm);
        if (baseRaw) cJSON_Delete(baseRaw);
        return XzFailJson(res, "生成动态还原脚本失败：无法构建有效脚本");
    }

    aiUsed = ai_ok ? 1 : 0;

    /* ---- 收尾：branch / instruction / meta / provenance ---- */
    XzFinalizeScript(finalScript, mode, instruction, branchName, branchHyp, baseRaw, aiUsed, cid);

    /* ---- 返回消息 ---- */
    if (aiUsed) {
        if (strcmp(mode, "refine") == 0) snprintf(msg, sizeof(msg), "%s", "已由 AI 按指令修改动态还原脚本");
        else if (strcmp(mode, "branch") == 0) snprintf(msg, sizeof(msg), "%s", "已由 AI 生成假设分支脚本");
        else snprintf(msg, sizeof(msg), "%s", "已由 AI 从卷宗生成动态还原脚本");
    } else if (!ai_tried) {
        snprintf(msg, sizeof(msg), "%s", "未配置 DeepSeek，已用本地规则生成");
    } else if (ai_bad) {
        snprintf(msg, sizeof(msg), "%s", "AI 返回脚本格式无效，已用本地规则生成");
    } else {
        snprintf(msg, sizeof(msg), "AI 调用失败（%s），已用本地规则生成", ai_err[0] ? ai_err : "未知错误");
    }
    if (strcmp(mode, "refine") == 0 || strcmp(mode, "branch") == 0) {
        if (!baseNorm) {
            size_t l = strlen(msg);
            if (l + 48 < sizeof(msg)) {
                strncat(msg, "（缺少有效基础脚本，已从卷宗重新生成）", sizeof(msg) - l - 1);
            }
        }
    }

    XzFieldCopy(sumBuf, sizeof(sumBuf), JStr(finalScript, "summary"), 420);

    cJSON_AddBoolToObject(res, "ok", 1);
    cJSON_AddItemToObject(res, "script", finalScript);
    cJSON_AddStringToObject(res, "summary", sumBuf);
    cJSON_AddNumberToObject(res, "ai_used", aiUsed);
    if (msg[0]) cJSON_AddStringToObject(res, "message", msg);
    outJson = cJSON_PrintUnformatted(res);
    cJSON_Delete(res);
    finalScript = NULL;

    SbFree(&searchSb);
    free(ctxText);
    XzCtxFree(&ctx);
    if (baseNorm) cJSON_Delete(baseNorm);
    if (baseRaw) cJSON_Delete(baseRaw);

    if (outJson) {
        Audit(user && user[0] ? user : "admin", "SCENE_REENACT_AI", "case", cid, "AI生成动态还原脚本");
    }
    return outJson;
}
