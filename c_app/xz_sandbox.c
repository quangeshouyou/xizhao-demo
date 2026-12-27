/* xz_sandbox.c - 犀照「智能假设推演 / 时空沙盘」模块（桌面/鸿蒙双端同源）
 *
 * 目标：用户选择/输入假设场景（嫌疑人、进入时间、地点、是否多人作案、是否内部人员、
 * 交通工具、工具手法等关键变量），系统基于本案真实业务数据（证据、现场标注、时间线事件、
 * 结构化监控事件、笔录/纪要、记忆矛盾、人员关联）做可解释的规则推演：
 *   - 逐项检查：支持 / 反对 / 未知 证据（均带真实 ID 引用与匹配关键词）
 *   - 一致性评分（透明加权公式）与结论（高度一致/部分一致/存在矛盾/材料不足）
 *   - 需要补查项清单
 *   - 时空可视化数据（时间线节点相关性、现场标注空间数据）
 * 支持保存场景、历史推演、方案对比、导出 Markdown 报告；数据持久化，可删除。
 *
 * 表：sandbox_scenarios / sandbox_runs（幂等创建）
 * 动作：case.sandbox.evaluate / suggest / scenarios / runs / get / save / delete / compare / export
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
#include "xz_innov_util.h"
#include "xz_sandbox.h"

static void SbEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS sandbox_scenarios("
          "id TEXT PRIMARY KEY, case_id TEXT, name TEXT DEFAULT '', description TEXT DEFAULT '', "
          "params_json TEXT DEFAULT '{}', created_by TEXT DEFAULT '', created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_sbx_scen_case ON sandbox_scenarios(case_id, updated_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS sandbox_runs("
          "id TEXT PRIMARY KEY, scenario_id TEXT DEFAULT '', case_id TEXT, name TEXT DEFAULT '', "
          "hypothesis TEXT DEFAULT '', params_json TEXT DEFAULT '{}', consistency REAL DEFAULT 0, "
          "verdict TEXT DEFAULT '', checks_json TEXT DEFAULT '[]', support_json TEXT DEFAULT '[]', "
          "refute_json TEXT DEFAULT '[]', unknown_json TEXT DEFAULT '[]', missing_json TEXT DEFAULT '[]', "
          "timeline_json TEXT DEFAULT '[]', spatial_json TEXT DEFAULT '{}', report_md TEXT DEFAULT '', "
          "elapsed_ms INTEGER DEFAULT 0, created_by TEXT DEFAULT '', created_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_sbx_run_case ON sandbox_runs(case_id, created_at)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_sbx_run_scen ON sandbox_runs(scenario_id, created_at)", NULL, 0);
}
void XzSandboxEnsureTables(void) { SbEnsureTables(); }

/* ================= 文本/时间工具 ================= */

static void SbUpperCopy(char* out, int cap, const char* s) {
    int n = 0;
    if (!out || cap <= 0) return;
    if (!s) s = "";
    while (*s && n < cap - 1) { out[n++] = (char)toupper((unsigned char)*s); s++; }
    out[n] = 0;
}

/* 在一段文本中查找任一关键词，命中返回关键词指针，否则 NULL */
static const char* SbMatchAny(const char* text, const char* const* kws, int nk) {
    int i;
    if (!text || !text[0]) return NULL;
    for (i = 0; i < nk; i++) {
        if (kws[i] && kws[i][0] && strstr(text, kws[i])) return kws[i];
    }
    return NULL;
}

/* 从时间文本中解析 HH:MM（返回分钟数）；失败返回 0 */
static int SbParseTime(const char* ts, int* outMin) {
    const char* p = ts;
    if (!ts) return 0;
    while (*p) {
        if (p[0] >= '0' && p[0] <= '9') {
            int h = 0, m = 0, digits = 0;
            while (*p >= '0' && *p <= '9' && digits < 2) { h = h * 10 + (*p - '0'); p++; digits++; }
            if (*p == ':' && p[1] >= '0' && p[1] <= '9' && p[2] >= '0' && p[2] <= '9') {
                m = (p[1] - '0') * 10 + (p[2] - '0');
                if (h >= 0 && h <= 23 && m >= 0 && m <= 59) { if (outMin) *outMin = h * 60 + m; return 1; }
            }
            continue;
        }
        p++;
    }
    return 0;
}

static int SbTimeNear(int a, int b, int win) {
    int d = a > b ? a - b : b - a;
    if (d > 720) d = 1440 - d;
    return d <= win;
}

/* 拼接行内多个字段到缓冲区 */
static void SbRowText(cJSON* row, const char* f1, const char* f2, const char* f3, char* out, int cap) {
    if (cap <= 0) return;
    out[0] = 0;
    if (!row) return;
    {
        int n = 0;
        const char* fields[3];
        int i;
        fields[0] = f1; fields[1] = f2; fields[2] = f3;
        for (i = 0; i < 3; i++) {
            const char* v;
            if (!fields[i] || !fields[i][0]) continue;
            v = XuJStr(row, fields[i]);
            if (!v[0]) continue;
            if (n > 0 && n < cap - 1) out[n++] = ' ';
            while (*v && n < cap - 1) out[n++] = *v++;
        }
        out[n] = 0;
    }
}

/* ================= 证据/缺口条目 ================= */

static void SbAddItem(cJSON* arr, const char* check, const char* title, const char* detail,
                      const char* refKind, const char* refId, int weight, const char* keyword) {
    cJSON* o = cJSON_CreateObject();
    cJSON* refs = cJSON_CreateArray();
    if (!o) return;
    if (refId && refId[0]) {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddStringToObject(r, "kind", refKind ? refKind : "");
        cJSON_AddStringToObject(r, "id", refId);
        cJSON_AddItemToArray(refs, r);
    }
    cJSON_AddStringToObject(o, "check", check);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddNumberToObject(o, "weight", weight);
    if (keyword && keyword[0]) cJSON_AddStringToObject(o, "keyword", keyword);
    cJSON_AddItemToObject(o, "refs", refs);
    cJSON_AddItemToArray(arr, o);
}

static void SbAddMissing(cJSON* arr, const char* check, const char* title, const char* detail, const char* suggestion) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "check", check);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "detail", detail ? detail : "");
    cJSON_AddStringToObject(o, "suggestion", suggestion ? suggestion : "");
    cJSON_AddItemToArray(arr, o);
}

static void SbAddCheck(cJSON* arr, const char* key, const char* title, const char* status, double score, const char* summary) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "key", key);
    cJSON_AddStringToObject(o, "title", title);
    cJSON_AddStringToObject(o, "status", status);
    cJSON_AddNumberToObject(o, "score", floor(score * 10.0 + 0.5) / 10.0);
    cJSON_AddStringToObject(o, "summary", summary ? summary : "");
    cJSON_AddItemToArray(arr, o);
}

/* 在若干文本行中检索关键词，命中则写入 resultArr，返回命中次数 */
typedef struct SbTextSrc { const char* kind; const char* idField; const char* f1; const char* f2; const char* f3; const char* titleField; } SbTextSrc;

static int SbScanRows(cJSON* rows, const SbTextSrc* src, const char* const* kws, int nkw,
                      const char* check, const char* label, const char* refKindOverride, int weight,
                      cJSON* resultArr, int maxHits, XuBuf* corpusBuf) {
    int hits = 0;
    cJSON* r;
    if (!rows || !kws || nkw <= 0) return 0;
    cJSON_ArrayForEach(r, rows) {
        char text[1400];
        const char* kw;
        SbRowText(r, src->f1, src->f2, src->f3, text, sizeof(text));
        if (corpusBuf) { XuBufAdd(corpusBuf, " | "); XuBufAdd(corpusBuf, text); }
        if (hits >= maxHits) continue;
        kw = SbMatchAny(text, kws, nkw);
        if (kw) {
            char title[300], detail[600];
            const char* idv = src->idField ? XuJStr(r, src->idField) : "";
            const char* ttl = src->titleField ? XuJStr(r, src->titleField) : "";
            snprintf(title, sizeof(title), "%s：%s", label, ttl[0] ? ttl : kw);
            XuClipUtf8(title, sizeof(title), title, 240);
            snprintf(detail, sizeof(detail), "命中「%s」。原文：%s", kw, text);
            XuClipUtf8(detail, sizeof(detail), detail, 520);
            SbAddItem(resultArr, check, title, detail, refKindOverride ? refKindOverride : src->kind, idv, weight, kw);
            hits++;
        }
    }
    return hits;
}

/* ================= 模拟画像特征核对 ================= */

/* 从 features 对象取字段文本（字符串/数字/数组拼接） */
static void SbJValText(cJSON* o, const char* k, char* out, int cap) {
    cJSON* v;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!o || !k) return;
    v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!v) return;
    if (cJSON_IsString(v) && v->valuestring) {
        XuCopy(out, (size_t)cap, v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        _snprintf(out, (size_t)cap, "%.4g", v->valuedouble);
        out[cap - 1] = 0;
    } else if (cJSON_IsArray(v)) {
        int i, n = cJSON_GetArraySize(v), len = 0;
        for (i = 0; i < n && len < cap - 1; i++) {
            cJSON* it = cJSON_GetArrayItem(v, i);
            if (it && cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
                int need = (int)strlen(it->valuestring) + (len ? 3 : 0);
                if (len + need >= cap - 1) break;
                if (len) { memcpy(out + len, "、", 3); len += 3; out[len] = 0; }
                memcpy(out + len, it->valuestring, strlen(it->valuestring));
                len += (int)strlen(it->valuestring);
                out[len] = 0;
            }
        }
    }
}

/* UTF-8 分隔符判断（返回分隔符字节数，0 表示非分隔符） */
static int SbDelimLen(const char* p) {
    unsigned char c0, c1, c2;
    if (!p || !*p) return 0;
    if (*p == ' ' || *p == ',' || *p == '/' || *p == '|' || *p == ';' || *p == '\t') return 1;
    c0 = (unsigned char)p[0]; c1 = (unsigned char)p[1]; c2 = (unsigned char)p[2];
    if (c0 == 0xE3 && c1 == 0x80 && c2 == 0x81) return 3; /* 、 */
    if (c0 == 0xEF && c1 == 0xBC && c2 == 0x8C) return 3; /* ， */
    if (c0 == 0xEF && c1 == 0xBC && c2 == 0x9B) return 3; /* ； */
    if (c0 == 0xE5 && ((c1 == 0x8F && c2 == 0x8A) || (c1 == 0x92 && c2 == 0x8C) || (c1 == 0xAE && c2 == 0xA2))) return 3; /* 及/和/与 */
    return 0;
}

/* 画像特征值是否被假设文本提及（直接包含 / 分隔词元 / 关键名词）；命中返回 1 并写 hit */
static int SbPortraitMentioned(const char* value, const char* q, char* hit, int hitCap) {
    static const char* const nouns[] = {
        "眼镜", "墨镜", "老花镜", "护目镜", "帽子", "鸭舌帽", "棒球帽", "毛线帽", "渔夫帽", "安全帽", "礼帽", "头盔", "头巾",
        "口罩", "面罩", "围巾", "胡须", "胡子", "背包", "双肩包", "挎包", "手提包", "单肩包", "行李箱",
        "上衣", "外套", "夹克", "卫衣", "衬衫", "T恤", "羽绒服", "毛衣", "西装", "风衣", "长裤", "短裤", "牛仔裤", "裙子", "运动鞋", "皮鞋",
        "SUV", "轿车", "面包车", "MPV", "货车", "卡车", "客车", "大巴", "摩托车", "电动车", "自行车", "三轮车",
        "白色", "黑色", "红色", "蓝色", "黄色", "绿色", "棕色", "橙色", "紫色", "粉色", "银色", "灰色", "银灰", "金黄", "深蓝", "浅蓝", "藏青"
    };
    char buf[260];
    int i;
    char* p;
    if (hit && hitCap > 0) hit[0] = 0;
    if (!value || !value[0] || !q || !q[0]) return 0;
    if (!strcmp(value, "无") || !strcmp(value, "无。") || !strcmp(value, "不确定") || !strcmp(value, "不明") ||
        !strcmp(value, "其他") || !_stricmp(value, "none") || !strcmp(value, "-")) return 0;
    if (strstr(q, value)) { if (hit && hitCap > 0) XuCopy(hit, (size_t)hitCap, value); return 1; }
    memset(buf, 0, sizeof(buf));
    XuCopy(buf, sizeof(buf) - 4, value);
    p = buf;
    while (*p) {
        char* st;
        int dl = SbDelimLen(p);
        if (dl > 0) { p += dl; continue; }
        st = p;
        while (*p && !SbDelimLen(p)) {
            unsigned char c = (unsigned char)*p;
            int step = 1;
            if (c >= 0xF0) step = 4; else if (c >= 0xE0) step = 3; else if (c >= 0xC0) step = 2;
            p += step;
        }
        {
            char saved = *p;
            *p = 0;
            if (strlen(st) >= 3 && strstr(q, st)) {
                if (hit && hitCap > 0) XuCopy(hit, (size_t)hitCap, st);
                *p = saved;
                return 1;
            }
            if (!saved) break;
            *p = saved;
        }
    }
    for (i = 0; i < (int)(sizeof(nouns) / sizeof(nouns[0])); i++) {
        if (strstr(value, nouns[i]) && strstr(q, nouns[i])) {
            if (hit && hitCap > 0) XuCopy(hit, (size_t)hitCap, nouns[i]);
            return 1;
        }
    }
    return 0;
}

/* 颜色族位掩码：黑 白 银 灰 红 蓝 黄 绿 棕 橙 紫 粉 */
static const char* const SB_COLOR_ROOTS[12] = { "黑", "白", "银", "灰", "红", "蓝", "黄", "绿", "棕", "橙", "紫", "粉" };
static int SbColorMask(const char* text) {
    int i, mask = 0;
    if (!text) return 0;
    for (i = 0; i < 12; i++) if (strstr(text, SB_COLOR_ROOTS[i])) mask |= (1 << i);
    return mask;
}
static int SbMaskCount(int m) {
    int n = 0;
    while (m) { n += (m & 1); m >>= 1; }
    return n;
}
static const char* SbMaskFirstName(int m) {
    int i;
    for (i = 0; i < 12; i++) if (m & (1 << i)) return SB_COLOR_ROOTS[i];
    return "";
}

static int SbGenderCheck(const char* value, const char* q, int* contra, char* hit, int hitCap) {
    int qMale, qFemale, vMale, vFemale;
    *contra = 0;
    if (hit && hitCap > 0) hit[0] = 0;
    vMale = strstr(value, "男") != NULL;
    vFemale = strstr(value, "女") != NULL;
    if (!vMale && !vFemale) return 0;
    qMale = (strstr(q, "男") != NULL || strstr(q, "先生") != NULL || strstr(q, "男子") != NULL || strstr(q, "男士") != NULL);
    qFemale = (strstr(q, "女") != NULL || strstr(q, "女士") != NULL || strstr(q, "女子") != NULL);
    if (vMale && qMale) { if (hit && hitCap > 0) XuCopy(hit, (size_t)hitCap, "男性"); return 1; }
    if (vFemale && qFemale) { if (hit && hitCap > 0) XuCopy(hit, (size_t)hitCap, "女性"); return 1; }
    if (vMale && qFemale && !qMale) { *contra = 1; return 0; }
    if (vFemale && qMale && !qFemale) { *contra = 1; return 0; }
    return 0;
}

static int SbAgeCheck(const char* value, const char* q, int* contra, char* hit, int hitCap) {
    static const struct { const char* w; int a; } cmap[] = {
        { "十多", 15 }, { "十几", 15 }, { "二十多", 25 }, { "二十几", 25 }, { "三十多", 35 }, { "三十几", 35 },
        { "四十多", 45 }, { "四十几", 45 }, { "五十多", 55 }, { "五十几", 55 }, { "六十多", 65 }, { "六十几", 65 },
        { "七十多", 75 }, { "七十几", 75 }, { "中年", 40 }, { "青年", 25 }, { "老年", 65 }, { "老人", 65 }, { "少年", 15 }
    };
    const char* p;
    int lo = 0, hi = 0, age = -1, i, k;
    *contra = 0;
    if (hit && hitCap > 0) hit[0] = 0;
    if (!value || !value[0]) return 0;
    p = value;
    while (*p && (*p < '0' || *p > '9')) p++;
    if (!*p) return 0;
    lo = atoi(p);
    while (*p >= '0' && *p <= '9') p++;
    hi = lo;
    if (*p == '-' || *p == '~' || strncmp(p, "到", 3) == 0 || strncmp(p, "至", 3) == 0) {
        if (strncmp(p, "到", 3) == 0 || strncmp(p, "至", 3) == 0) p += 3; else p++;
        while (*p && (*p < '0' || *p > '9')) p++;
        if (*p >= '0' && *p <= '9') hi = atoi(p);
    }
    if (hi < lo) { int t = lo; lo = hi; hi = t; }
    if (lo <= 0) return 0;
    /* 在假设文本中提取年龄估计 */
    p = q;
    while (*p && age < 0) {
        if (*p >= '0' && *p <= '9') {
            const char* q2 = p;
            int n = 0;
            while (*q2 >= '0' && *q2 <= '9') { n = n * 10 + (*q2 - '0'); q2++; }
            if (!strncmp(q2, "多", 3)) { age = n + 5; break; }
            if (!strncmp(q2, "岁", 3)) { age = n; break; }
            p = q2;
            continue;
        }
        p++;
    }
    if (age < 0) {
        for (i = 0; i < (int)(sizeof(cmap) / sizeof(cmap[0])); i++) {
            if (strstr(q, cmap[i].w)) { age = cmap[i].a; break; }
        }
    }
    if (age < 0) return 0;
    if (age >= lo - 2 && age <= hi + 2) {
        if (hit && hitCap > 0) {
            _snprintf(hit, (size_t)hitCap, "年龄段 %d-%d 岁", lo, hi);
            hit[hitCap - 1] = 0;
        }
        return 1;
    }
    if (age < lo - 5 || age > hi + 5) { *contra = 1; return 0; }
    (void)k;
    return 0;
}

/* 单字段核对：返回 1 一致 / 2 矛盾 / 0 无结论；hit/contra 写入说明 */
static int SbPortraitFieldCheck(const char* field, const char* value, const char* q,
                                char* hit, int hitCap, char* contra, int contraCap) {
    char h[160];
    if (hit && hitCap > 0) hit[0] = 0;
    if (contra && contraCap > 0) contra[0] = 0;
    if (!field || !value || !value[0] || !q || !q[0]) return 0;
    if (!strcmp(field, "gender")) {
        int ct = 0;
        int r = SbGenderCheck(value, q, &ct, h, (int)sizeof(h));
        if (r) { if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "性别特征「%s」命中「%s」", value, h); return 1; }
        if (ct) {
            if (contra && contraCap > 0) _snprintf(contra, (size_t)contraCap, "画像性别为「%s」，与假设描述相反", value);
            return 2;
        }
        return 0;
    }
    if (!strcmp(field, "age_range")) {
        int ct = 0;
        int r = SbAgeCheck(value, q, &ct, h, (int)sizeof(h));
        if (r) { if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "年龄段「%s」命中「%s」", value, h); return 1; }
        if (ct) {
            if (contra && contraCap > 0) _snprintf(contra, (size_t)contraCap, "画像年龄段为「%s」，与假设描述明显不符", value);
            return 2;
        }
        return 0;
    }
    if (!strcmp(field, "glasses")) {
        int none = (!strcmp(value, "无") || !strcmp(value, "无。") || !strcmp(value, "不确定") || !strcmp(value, "不明"));
        int qNeg = (strstr(q, "没戴眼镜") || strstr(q, "不戴眼镜") || strstr(q, "无眼镜") || strstr(q, "未戴眼镜") || strstr(q, "没眼镜"));
        int qPos = (strstr(q, "戴眼镜") || strstr(q, "眼镜") || strstr(q, "墨镜"));
        if (none) {
            if (qPos && !qNeg) {
                if (contra && contraCap > 0) _snprintf(contra, (size_t)contraCap, "画像记录为不戴眼镜，假设描述了眼镜特征");
                return 2;
            }
            return 0;
        }
        if (qNeg) {
            if (contra && contraCap > 0) _snprintf(contra, (size_t)contraCap, "画像记录为「%s」，假设称未戴眼镜", value);
            return 2;
        }
        if (SbPortraitMentioned(value, q, h, (int)sizeof(h))) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "眼镜特征「%s」命中「%s」", value, h);
            return 1;
        }
        return 0;
    }
    if (!strcmp(field, "color") || !strcmp(field, "color2")) {
        int vm = SbColorMask(value), qm = SbColorMask(q);
        if (vm && qm) {
            if (vm & qm) {
                if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "颜色特征「%s」命中假设颜色「%s」", value, SbMaskFirstName(vm & qm));
                return 1;
            }
            if (SbMaskCount(qm) == 1) {
                if (contra && contraCap > 0) _snprintf(contra, (size_t)contraCap, "画像颜色为「%s」，假设描述颜色为「%s」", value, SbMaskFirstName(qm));
                return 2;
            }
        }
        if (SbPortraitMentioned(value, q, h, (int)sizeof(h))) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "颜色特征「%s」命中「%s」", value, h);
            return 1;
        }
        return 0;
    }
    if (!strcmp(field, "vehicle_type")) {
        if (SbPortraitMentioned(value, q, h, (int)sizeof(h)) ||
            (strstr(value, "轿车") && (strstr(q, "小轿车") || strstr(q, "三厢") || strstr(q, "小汽车"))) ||
            (strstr(value, "SUV") && strstr(q, "越野"))) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "车辆类型「%s」命中「%s」", value, h[0] ? h : value);
            return 1;
        }
        return 0;
    }
    if (!strcmp(field, "time_of_day")) {
        static const struct { const char* v; const char* w; } tm[] = {
            { "夜晚", "夜晚" }, { "夜晚", "晚上" }, { "夜晚", "夜里" }, { "夜晚", "夜间" }, { "夜晚", "深夜" },
            { "深夜", "深夜" }, { "深夜", "凌晨" }, { "清晨", "清晨" }, { "清晨", "早上" }, { "清晨", "早晨" },
            { "白天", "白天" }, { "白天", "上午" }, { "白天", "下午" }, { "白天", "中午" }, { "正午", "正午" },
            { "正午", "中午" }, { "傍晚", "傍晚" }, { "傍晚", "黄昏" }, { "傍晚", "晚上" }
        };
        int i;
        if (strstr(value, "不明") || strstr(value, "不确定")) return 0;
        for (i = 0; i < (int)(sizeof(tm) / sizeof(tm[0])); i++) {
            if (strstr(value, tm[i].v) && strstr(q, tm[i].w)) {
                if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "时段「%s」命中「%s」", value, tm[i].w);
                return 1;
            }
        }
        if (SbPortraitMentioned(value, q, h, (int)sizeof(h))) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "时段「%s」命中「%s」", value, h);
            return 1;
        }
        return 0;
    }
    if (!strcmp(field, "weather")) {
        if (strstr(value, "晴") && (strstr(q, "晴") || strstr(q, "晴朗"))) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "天气「%s」命中「晴」", value);
            return 1;
        }
        if (strstr(value, "雨") && strstr(q, "雨")) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "天气「%s」命中「雨」", value);
            return 1;
        }
        if (strstr(value, "雪") && strstr(q, "雪")) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "天气「%s」命中「雪」", value);
            return 1;
        }
        if (strstr(value, "雾") && strstr(q, "雾")) {
            if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "天气「%s」命中「雾」", value);
            return 1;
        }
        return 0;
    }
    if (SbPortraitMentioned(value, q, h, (int)sizeof(h))) {
        if (hit && hitCap > 0) _snprintf(hit, (size_t)hitCap, "特征「%s」命中「%s」", value, h);
        return 1;
    }
    return 0;
}

/* ================= 推演核心 ================= */

static char* SbEvaluate(cJSON* args, const char* user) {
    const char* cin = XuJStr(args, "case_id");
    char* cid;
    char at[32], runId[64], scenId[64] = "";
    char name[200] = "", suspect[120] = "", hypothesis[600] = "", location[200] = "";
    char entryTime[32] = "", transport[120] = "", tools[120] = "", motive[120] = "";
    int entryMin = -1, accomplices = 1, insider = 0, saveScen = 1;
    double elapsedStart = (double)GetTickCount();
    cJSON* caseRow = NULL;
    cJSON* vars = NULL;
    cJSON* evRows = NULL, *annRows = NULL, *evtRows = NULL, *svEvRows = NULL, *plateRows = NULL, *docRows = NULL, *uttRows = NULL, *confRows = NULL, *perRows = NULL, *portraitRows = NULL;
    cJSON* checks = cJSON_CreateArray(), *support = cJSON_CreateArray(), *refute = cJSON_CreateArray(), *unknown = cJSON_CreateArray(), *missing = cJSON_CreateArray();
    cJSON* timeline = cJSON_CreateArray(), *spatial = cJSON_CreateObject();
    double supportW = 0, refuteW = 0, consistency = 0;
    char ctitle[200] = "", cno[64] = "";
    XuBuf report, portraitBuf;
    int nPortraitTotal = 0;
    char verdict[24] = "insufficient", verdictLabel[64] = "证据不足需补查";

    if (!g_db) return XuFail("数据库未就绪");
    cid = XuResolveCaseId(cin);
    if (!cid) return XuFail("案件不存在");
    SbEnsureTables();
    NowStr(at, sizeof(at));
    XuBufInit(&report);
    XuBufInit(&portraitBuf);
    vars = cJSON_GetObjectItemCaseSensitive(args, "variables");
    if (vars && !cJSON_IsObject(vars)) vars = NULL;

    XuCopy(name, sizeof(name), XuJStr(args, "name"));
    XuCopy(hypothesis, sizeof(hypothesis), XuJStr(args, "hypothesis"));
    XuCopy(suspect, sizeof(suspect), XuJStr(args, "suspect"));
    if (!suspect[0]) XuCopy(suspect, sizeof(suspect), XuJStr(args, "suspect_name"));
    XuCopy(entryTime, sizeof(entryTime), XuJStr(args, "entry_time"));
    if (!entryTime[0] && vars) XuCopy(entryTime, sizeof(entryTime), XuJStr(vars, "entry_time"));
    XuCopy(location, sizeof(location), XuJStr(args, "location"));
    if (!location[0] && vars) XuCopy(location, sizeof(location), XuJStr(vars, "location"));
    XuCopy(transport, sizeof(transport), XuJStr(args, "transport"));
    if (!transport[0] && vars) XuCopy(transport, sizeof(transport), XuJStr(vars, "transport"));
    XuCopy(tools, sizeof(tools), XuJStr(args, "tools"));
    if (!tools[0] && vars) XuCopy(tools, sizeof(tools), XuJStr(vars, "tools"));
    XuCopy(motive, sizeof(motive), XuJStr(args, "motive"));
    if (!motive[0] && vars) XuCopy(motive, sizeof(motive), XuJStr(vars, "motive"));
    if (cJSON_HasObjectItem(args, "accomplices")) accomplices = XuJInt(args, "accomplices", 1);
    else if (vars && cJSON_HasObjectItem(vars, "accomplices")) accomplices = XuJInt(vars, "accomplices", 1);
    if (accomplices < 1) accomplices = 1;
    if (accomplices > 20) accomplices = 20;
    if (cJSON_HasObjectItem(args, "insider")) insider = XuJBool(args, "insider", 0);
    else if (vars && cJSON_HasObjectItem(vars, "insider")) insider = XuJBool(vars, "insider", 0);
    if (cJSON_HasObjectItem(args, "save")) saveScen = XuJBool(args, "save", 1);
    if (entryTime[0]) { int t; if (SbParseTime(entryTime, &t)) entryMin = t; }
    if (!name[0]) {
        if (entryTime[0]) snprintf(name, sizeof(name), "%s @ %s", suspect[0] ? suspect : "假设场景", entryTime);
        else snprintf(name, sizeof(name), "%s", suspect[0] ? suspect : "假设场景");
    }

    caseRow = XuQ1("SELECT COALESCE(title,'') title,COALESCE(case_no,'') case_no,COALESCE(status,'') status,COALESCE(summary,'') summary FROM cases WHERE id=?", cid, NULL, NULL);
    if (!caseRow) { free(cid); return XuFail("案件不存在"); }
    XuCopy(ctitle, sizeof(ctitle), XuJStr(caseRow, "title"));
    XuCopy(cno, sizeof(cno), XuJStr(caseRow, "case_no"));

    evRows = XuQ("SELECT id,COALESCE(code,'') code,COALESCE(type,'') type,COALESCE(description,'') description,COALESCE(source,'') source,COALESCE(collected_at,'') collected_at,COALESCE(status,'') status FROM evidence WHERE case_id=? ORDER BY rowid", cid, NULL, NULL, 0);
    annRows = XuQ("SELECT id,COALESCE(kind,'') kind,COALESCE(label,'') label,COALESCE(note,'') note,COALESCE(observed_at,'') observed_at,COALESCE(created_at,'') created_at,COALESCE(metadata,'') metadata,COALESCE(x,0) x,COALESCE(y,0) y,COALESCE(z,0) z FROM scene_annotations WHERE case_id=? ORDER BY rowid", cid, NULL, NULL, 0);
    evtRows = XuQ("SELECT seq,COALESCE(kind,'') kind,COALESCE(detail,'') detail,COALESCE(at,'') at FROM case_events WHERE case_id=? ORDER BY seq", cid, NULL, NULL, 0);
    svEvRows = XuQ("SELECT id,COALESCE(description,'') description,COALESCE(location,'') location,COALESCE(actions,'') actions,COALESCE(visible_text,'') visible_text,COALESCE(occurred_at,'') occurred_at,COALESCE(persons_json,'') persons_json,COALESCE(vehicles_json,'') vehicles_json FROM surveil_events WHERE case_id=? ORDER BY rowid LIMIT 120", cid, NULL, NULL, 0);
    plateRows = XuQ("SELECT id,COALESCE(plate_no,'') plate_no,COALESCE(vehicle_type,'') vehicle_type,COALESCE(color,'') color FROM surveil_plates WHERE case_id=? LIMIT 60", cid, NULL, NULL, 0);
    docRows = XuQ("SELECT id,COALESCE(type,'') type,COALESCE(title,'') title,substr(COALESCE(content,''),1,900) content FROM documents WHERE case_id=? LIMIT 30", cid, NULL, NULL, 0);
    uttRows = XuQ("SELECT u.id id,COALESCE(u.text,'') text,COALESCE(m.title,'') mtitle FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? LIMIT 150", cid, NULL, NULL, 0);
    confRows = XuQ("SELECT id,COALESCE(key,'') key,COALESCE(field,'') field,COALESCE(value_a,'') value_a,COALESCE(value_b,'') value_b,COALESCE(status,'open') status FROM memory_conflicts WHERE case_id=? AND COALESCE(status,'open')='open'", cid, NULL, NULL, 0);
    perRows = XuQ("SELECT p.id id,COALESCE(p.name,'') name,COALESCE(p.tags,'') tags,COALESCE(cp.role,'') role FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?", cid, NULL, NULL, 0);
    portraitRows = XuQ("SELECT COALESCE(id,'') id,COALESCE(target_type,'') target_type,COALESCE(name,'') name,COALESCE(substr(features,1,8000),'') features,COALESCE(note,'') note FROM portrait_sketches WHERE case_id=? ORDER BY COALESCE(updated_at,'') DESC, rowid DESC LIMIT 20", cid, NULL, NULL, 0);

    /* ---------- 1. 嫌疑人与案件关联 ---------- */
    {
        int linked = 0, hits = 0;
        cJSON* r;
        if (suspect[0]) {
            cJSON_ArrayForEach(r, perRows) {
                const char* pn = XuJStr(r, "name");
                /* 空姓名不得被 strstr(x, "") 误判为匹配 */
                if (pn[0] && (strstr(pn, suspect) || strstr(suspect, pn))) {
                    char detail[300];
                    snprintf(detail, sizeof(detail), "人员「%s」已在案件人员关联中，角色：%s，标签：%s。", XuJStr(r, "name"),
                             XuJStr(r, "role")[0] ? XuJStr(r, "role") : "未标注", XuJStr(r, "tags"));
                    SbAddItem(support, "suspect_link", "嫌疑人与本案存在人员关联", detail, "person", XuJStr(r, "id"), 3, NULL);
                    supportW += 3;
                    linked = 1;
                    break;
                }
            }
            if (!linked) {
                SbAddMissing(missing, "suspect_link", "嫌疑人尚未关联本案",
                             "案件关联人员中未找到该嫌疑人。", "核实身份后通过人员关联将嫌疑人关联到本案并注明角色。");
                SbAddItem(unknown, "suspect_link", "嫌疑人身份尚未与本案建立关联", "人员关联表无匹配记录，推演以姓名匹配材料文本。", "case", cid, 0, NULL);
            }
            {
                const char* kws[1];
                const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
                const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
                const SbTextSrc sSv = { "surveil_event", "id", "description", "visible_text", "location", "description" };
                const SbTextSrc sUtt = { "utterance", "id", "text", NULL, NULL, "mtitle" };
                const SbTextSrc sDoc = { "document", "id", "title", "content", NULL, "title" };
                kws[0] = suspect;
                hits += SbScanRows(evRows, &sEv, kws, 1, "suspect_mention", "证据提及嫌疑人", NULL, 2, support, 3, NULL);
                hits += SbScanRows(annRows, &sAnn, kws, 1, "suspect_mention", "现场标注提及嫌疑人", NULL, 2, support, 2, NULL);
                hits += SbScanRows(svEvRows, &sSv, kws, 1, "suspect_mention", "监控事件提及嫌疑人", NULL, 2, support, 2, NULL);
                hits += SbScanRows(uttRows, &sUtt, kws, 1, "suspect_mention", "笔录/发言提及嫌疑人", NULL, 2, support, 2, NULL);
                hits += SbScanRows(docRows, &sDoc, kws, 1, "suspect_mention", "文书提及嫌疑人", NULL, 1, support, 2, NULL);
                /* 重新累加权重（上面直接写入数组，这里按新增数量加权） */
                supportW += hits * 2;
                if (hits > 0) SbAddCheck(checks, "suspect_mention", "材料中嫌疑人出现情况", "support", 90, "在多类材料中发现嫌疑人姓名，与假设关联一致");
                else {
                    SbAddCheck(checks, "suspect_mention", "材料中嫌疑人出现情况", "unknown", 0, "材料中未直接检索到嫌疑人姓名");
                    SbAddMissing(missing, "suspect_mention", "材料未直接提及该嫌疑人", "现有证据/标注/笔录/监控事件中未检索到嫌疑人姓名。", "补充询问笔录、辨认笔录或调取实名信息关联材料。");
                    SbAddItem(unknown, "suspect_mention", "材料中未见嫌疑人姓名", "需通过其他特征（体貌、车辆、通讯）建立关联。", NULL, NULL, 0, NULL);
                }
            }
        } else {
            SbAddCheck(checks, "suspect_link", "嫌疑人选择", "unknown", 0, "未指定嫌疑人");
            SbAddMissing(missing, "suspect_link", "未指定嫌疑人或关键人物", "假设未包含嫌疑人。", "在沙盘中选择或输入嫌疑人后重新推演。");
        }
    }

    /* ---------- 2. 进入时间窗与时间线 ---------- */
    {
        int matched = 0, totalTime = 0;
        cJSON* r;
        if (entryMin >= 0) {
            const SbTextSrc s;
            (void)s;
            /* 时间线事件 */
            cJSON_ArrayForEach(r, evtRows) {
                int tm;
                if (SbParseTime(XuJStr(r, "at"), &tm)) {
                    totalTime++;
                    if (SbTimeNear(tm, entryMin, 60)) {
                        char title[240], detail[420], seqs[32];
                        snprintf(seqs, sizeof(seqs), "seq%s", XuJStr(r, "seq"));
                        snprintf(title, sizeof(title), "时间线事件发生在假设时间窗内：%s", XuJStr(r, "kind"));
                        snprintf(detail, sizeof(detail), "事件时间 %s，详情：%s（假设进入时间 %s，窗口 ±60 分钟）", XuJStr(r, "at"), XuJStr(r, "detail"), entryTime);
                        XuClipUtf8(detail, sizeof(detail), detail, 380);
                        SbAddItem(support, "time_window", title, detail, "case_event", seqs, 2, NULL);
                        supportW += 2; matched++;
                    }
                }
            }
            /* 现场标注观察时间 */
            cJSON_ArrayForEach(r, annRows) {
                int tm;
                const char* ts = XuJStr(r, "observed_at")[0] ? XuJStr(r, "observed_at") : XuJStr(r, "created_at");
                if (SbParseTime(ts, &tm)) {
                    totalTime++;
                    if (SbTimeNear(tm, entryMin, 60)) {
                        char title[240], detail[420];
                        snprintf(title, sizeof(title), "现场标注时间与假设吻合：%s", XuJStr(r, "label"));
                        snprintf(detail, sizeof(detail), "标注时间 %s，备注：%s", ts, XuJStr(r, "note"));
                        XuClipUtf8(detail, sizeof(detail), detail, 360);
                        SbAddItem(support, "time_window", title, detail, "annotation", XuJStr(r, "id"), 2, NULL);
                        supportW += 2; matched++;
                    }
                }
            }
            /* 监控事件时间 */
            cJSON_ArrayForEach(r, svEvRows) {
                int tm;
                if (SbParseTime(XuJStr(r, "occurred_at"), &tm)) {
                    totalTime++;
                    if (SbTimeNear(tm, entryMin, 60)) {
                        char title[240], detail[420];
                        snprintf(title, sizeof(title), "监控事件落在假设时间窗内：%s", XuJStr(r, "description"));
                        snprintf(detail, sizeof(detail), "监控事件时间 %s，地点：%s，行为：%s", XuJStr(r, "occurred_at"), XuJStr(r, "location"), XuJStr(r, "actions"));
                        XuClipUtf8(title, sizeof(title), title, 200);
                        XuClipUtf8(detail, sizeof(detail), detail, 360);
                        SbAddItem(support, "time_window", title, detail, "surveil_event", XuJStr(r, "id"), 3, NULL);
                        supportW += 3; matched++;
                    }
                }
            }
            if (matched > 0) {
                SbAddCheck(checks, "time_window", "进入时间与时间线/监控吻合度", "support", 85, "假设进入时间前后 60 分钟内存在事件/标注/监控记录");
            } else {
                SbAddCheck(checks, "time_window", "进入时间与时间线/监控吻合度", "unknown", 0, totalTime > 0 ? "时间窗内未匹配到已有记录" : "材料中缺少可比对时间点");
                SbAddMissing(missing, "time_window", "进入时间窗缺少印证材料", "在假设进入时间前后未找到可印证的时间记录。", "调取该时段监控、门禁、卡口、支付或通讯记录以验证进入时间。");
                SbAddItem(unknown, "time_window", "假设时间窗缺少记录", "未匹配到时间窗内的真实事件/标注/监控。", NULL, NULL, 0, NULL);
            }
        } else {
            SbAddCheck(checks, "time_window", "进入时间与时间线/监控吻合度", "unknown", 0, "未指定进入时间");
            SbAddMissing(missing, "time_window", "未指定关键时间", "假设未包含进入时间。", "结合案发时间与监控时段设定进入时间后推演。");
        }
    }

    /* ---------- 3. 地点吻合 ---------- */
    {
        int hits = 0;
        if (location[0]) {
            const char* kws[1];
            const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
            const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
            const SbTextSrc sSv = { "surveil_event", "id", "description", "location", "visible_text", "description" };
            const SbTextSrc sDoc = { "document", "id", "title", "content", NULL, "title" };
            kws[0] = location;
            hits += SbScanRows(evRows, &sEv, kws, 1, "location_match", "证据涉及该地点", NULL, 2, support, 2, NULL);
            hits += SbScanRows(annRows, &sAnn, kws, 1, "location_match", "现场标注位于该地点", NULL, 2, support, 2, NULL);
            hits += SbScanRows(svEvRows, &sSv, kws, 1, "location_match", "监控事件位于该地点", NULL, 2, support, 2, NULL);
            hits += SbScanRows(docRows, &sDoc, kws, 1, "location_match", "文书涉及该地点", NULL, 1, support, 1, NULL);
            supportW += hits * 2;
            if (hits > 0) SbAddCheck(checks, "location_match", "地点匹配", "support", 80, "在证据/标注/监控/文书中找到该地点");
            else {
                SbAddCheck(checks, "location_match", "地点匹配", "unknown", 0, "材料中未匹配到该地点");
                SbAddMissing(missing, "location_match", "假设地点缺少现场材料", "未在现有材料中检索到该地点。", "补充该地点的现场勘查、标注、监控或走访材料。");
                SbAddItem(unknown, "location_match", "地点未在材料中出现", "需补充该地点的空间证据。", NULL, NULL, 0, NULL);
            }
        } else {
            SbAddCheck(checks, "location_match", "地点匹配", "unknown", 0, "未指定地点");
            SbAddMissing(missing, "location_match", "未指定关键地点", "假设未包含地点。", "设置假设地点（出入口/房间/路段）以获得空间一致性评估。");
        }
    }

    /* ---------- 4. 多人作案 vs 单独作案 ---------- */
    {
        const char* multiKws[] = { "多人", "同伙", "结伙", "共同", "分工", "望风", "接应", "两人", "三人", "数名", "团伙", "配合" };
        const char* singleKws[] = { "单独", "独自", "一人", "单人", "一个人" };
        int hitMulti = 0, hitSingle = 0;
        const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
        const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
        const SbTextSrc sSv = { "surveil_event", "id", "description", "visible_text", "actions", "description" };
        const SbTextSrc sUtt = { "utterance", "id", "text", NULL, NULL, "mtitle" };
        {
            cJSON* arrMulti = accomplices >= 2 ? support : refute;
            cJSON* arrSingle = accomplices >= 2 ? refute : support;
            hitMulti += SbScanRows(evRows, &sEv, multiKws, (int)(sizeof(multiKws) / sizeof(multiKws[0])), "accomplices", "证据显示多人作案特征", NULL, 2, arrMulti, 2, NULL);
            hitMulti += SbScanRows(annRows, &sAnn, multiKws, (int)(sizeof(multiKws) / sizeof(multiKws[0])), "accomplices", "现场标注显示多人作案特征", NULL, 2, arrMulti, 2, NULL);
            hitMulti += SbScanRows(svEvRows, &sSv, multiKws, (int)(sizeof(multiKws) / sizeof(multiKws[0])), "accomplices", "监控显示多人作案特征", NULL, 2, arrMulti, 2, NULL);
            hitMulti += SbScanRows(uttRows, &sUtt, multiKws, (int)(sizeof(multiKws) / sizeof(multiKws[0])), "accomplices", "笔录提及多人作案特征", NULL, 2, arrMulti, 2, NULL);
            hitSingle += SbScanRows(evRows, &sEv, singleKws, (int)(sizeof(singleKws) / sizeof(singleKws[0])), "accomplices", "证据显示单独作案特征", NULL, 2, arrSingle, 2, NULL);
            hitSingle += SbScanRows(annRows, &sAnn, singleKws, (int)(sizeof(singleKws) / sizeof(singleKws[0])), "accomplices", "现场标注显示单独作案特征", NULL, 2, arrSingle, 2, NULL);
            hitSingle += SbScanRows(uttRows, &sUtt, singleKws, (int)(sizeof(singleKws) / sizeof(singleKws[0])), "accomplices", "笔录显示单独作案特征", NULL, 2, arrSingle, 2, NULL);
        }
        if (accomplices >= 2) {
            supportW += hitMulti * 2;
            refuteW += hitSingle * 2;
            if (hitMulti > 0) SbAddCheck(checks, "accomplices", "多人作案假设", "support", 75, "材料中出现多人/结伙/分工等特征");
            else if (hitSingle > 0) SbAddCheck(checks, "accomplices", "多人作案假设", "refute", 25, "材料更倾向单独作案");
            else {
                SbAddCheck(checks, "accomplices", "多人作案假设", "unknown", 0, "材料未体现人数特征");
                SbAddMissing(missing, "accomplices", "作案人数缺少直接依据", "现场/笔录/监控未提取到明确人数特征。", "补充现场足迹数量、监控同框人数、通讯关系与分工证据。");
                SbAddItem(unknown, "accomplices", "作案人数未知", "未找到多人或单独作案的直接表述。", NULL, NULL, 0, NULL);
            }
        } else {
            supportW += hitSingle * 2;
            refuteW += hitMulti * 2;
            if (hitSingle > 0) SbAddCheck(checks, "accomplices", "单独作案假设", "support", 75, "材料中出现单独/独自等特征");
            else if (hitMulti > 0) SbAddCheck(checks, "accomplices", "单独作案假设", "refute", 25, "材料显示存在多人/同伙特征");
            else {
                SbAddCheck(checks, "accomplices", "单独作案假设", "unknown", 0, "材料未体现人数特征");
                SbAddMissing(missing, "accomplices", "作案人数缺少直接依据", "未找到单独作案的直接依据。", "核查监控同框人数与现场痕迹数量。");
                SbAddItem(unknown, "accomplices", "作案人数未知", "未找到单独作案的直接表述。", NULL, NULL, 0, NULL);
            }
        }
    }

    /* ---------- 5. 内部人员假设 ---------- */
    {
        const char* inKws[] = { "内应", "内部人员", "员工", "职员", "离职", "门禁卡", "权限", "熟悉现场", "值班", "仓管", "保安", "内部" };
        const char* outKws[] = { "外部人员", "陌生人", "翻墙", "翻窗", "强行进入", "破门", "破坏门锁", "外来人员", "潜入" };
        int hitIn = 0, hitOut = 0;
        const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
        const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
        const SbTextSrc sSv = { "surveil_event", "id", "description", "visible_text", "actions", "description" };
        const SbTextSrc sUtt = { "utterance", "id", "text", NULL, NULL, "mtitle" };
        const SbTextSrc sDoc = { "document", "id", "title", "content", NULL, "title" };
        {
            cJSON* arrIn = insider ? support : refute;
            cJSON* arrOut = insider ? refute : support;
            hitIn += SbScanRows(evRows, &sEv, inKws, (int)(sizeof(inKws) / sizeof(inKws[0])), "insider", "证据显示内部人员特征", NULL, 2, arrIn, 2, NULL);
            hitIn += SbScanRows(annRows, &sAnn, inKws, (int)(sizeof(inKws) / sizeof(inKws[0])), "insider", "现场标注显示内部人员特征", NULL, 2, arrIn, 2, NULL);
            hitIn += SbScanRows(svEvRows, &sSv, inKws, (int)(sizeof(inKws) / sizeof(inKws[0])), "insider", "监控显示内部人员特征", NULL, 2, arrIn, 2, NULL);
            hitIn += SbScanRows(uttRows, &sUtt, inKws, (int)(sizeof(inKws) / sizeof(inKws[0])), "insider", "笔录提及内部人员特征", NULL, 2, arrIn, 2, NULL);
            hitIn += SbScanRows(docRows, &sDoc, inKws, (int)(sizeof(inKws) / sizeof(inKws[0])), "insider", "文书提及内部人员特征", NULL, 1, arrIn, 1, NULL);
            hitOut += SbScanRows(evRows, &sEv, outKws, (int)(sizeof(outKws) / sizeof(outKws[0])), "insider", "证据显示外部侵入特征", NULL, 2, arrOut, 2, NULL);
            hitOut += SbScanRows(annRows, &sAnn, outKws, (int)(sizeof(outKws) / sizeof(outKws[0])), "insider", "现场标注显示外部侵入特征", NULL, 2, arrOut, 2, NULL);
            hitOut += SbScanRows(svEvRows, &sSv, outKws, (int)(sizeof(outKws) / sizeof(outKws[0])), "insider", "监控显示外部侵入特征", NULL, 2, arrOut, 2, NULL);
        }
        if (insider) {
            supportW += hitIn * 2;
            refuteW += hitOut * 2;
            if (hitIn > 0) SbAddCheck(checks, "insider", "内部人员假设", "support", 75, "材料出现门禁/权限/内部/熟悉等特征");
            else if (hitOut > 0) SbAddCheck(checks, "insider", "内部人员假设", "refute", 35, "材料出现外部侵入/破坏特征");
            else {
                SbAddCheck(checks, "insider", "内部人员假设", "unknown", 0, "材料未体现内部或外部侵入特征");
                SbAddMissing(missing, "insider", "内外部作案条件缺少依据", "未找到门禁记录、钥匙管理或破坏痕迹等。", "调取门禁刷卡记录、钥匙保管台账与现场出入口痕迹。");
                SbAddItem(unknown, "insider", "内外部条件未知", "缺少门禁/权限/侵入痕迹材料。", NULL, NULL, 0, NULL);
            }
        } else {
            supportW += hitOut * 2;
            refuteW += hitIn * 2;
            if (hitOut > 0) SbAddCheck(checks, "insider", "外部人员侵入假设", "support", 75, "材料出现翻窗/破门/外部人员等特征");
            else if (hitIn > 0) SbAddCheck(checks, "insider", "外部人员侵入假设", "refute", 35, "材料出现内部人员/门禁/熟悉现场等特征");
            else {
                SbAddCheck(checks, "insider", "外部人员侵入假设", "unknown", 0, "材料未体现内外部特征");
                SbAddMissing(missing, "insider", "出入方式缺少依据", "未找到翻窗/破门/门禁等出入方式记录。", "补查出入口痕迹、门锁状态与门禁监控。");
                SbAddItem(unknown, "insider", "出入方式未知", "缺少出入口与门禁材料。", NULL, NULL, 0, NULL);
            }
        }
    }

    /* ---------- 6. 交通工具 ---------- */
    {
        if (transport[0]) {
            const char* kws[1];
            const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
            const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
            const SbTextSrc sSv = { "surveil_event", "id", "description", "visible_text", "vehicles_json", "description" };
            int hits = 0;
            kws[0] = transport;
            hits += SbScanRows(evRows, &sEv, kws, 1, "transport", "证据涉及该交通工具", NULL, 2, support, 2, NULL);
            hits += SbScanRows(annRows, &sAnn, kws, 1, "transport", "现场标注涉及该交通工具", NULL, 2, support, 2, NULL);
            hits += SbScanRows(svEvRows, &sSv, kws, 1, "transport", "监控事件涉及该交通工具", NULL, 3, support, 2, NULL);
            /* 车牌表也检索 */
            if (plateRows) {
                cJSON* r;
                cJSON_ArrayForEach(r, plateRows) {
                    char text[300];
                    const char* kw;
                    snprintf(text, sizeof(text), "%s %s %s", XuJStr(r, "plate_no"), XuJStr(r, "vehicle_type"), XuJStr(r, "color"));
                    kw = SbMatchAny(text, kws, 1);
                    if (kw) {
                        char title[240];
                        snprintf(title, sizeof(title), "监控车牌/车辆记录匹配：%s %s", XuJStr(r, "plate_no"), XuJStr(r, "vehicle_type"));
                        SbAddItem(support, "transport", title, text, "surveil_plate", XuJStr(r, "id"), 3, kw);
                        hits += 2;
                    }
                }
            }
            supportW += hits * 2;
            if (hits > 0) SbAddCheck(checks, "transport", "交通工具假设", "support", 80, "材料或监控车牌中发现该交通工具特征");
            else {
                SbAddCheck(checks, "transport", "交通工具假设", "unknown", 0, "材料中未找到该交通工具特征");
                SbAddMissing(missing, "transport", "交通工具缺少印证", "未在证据/标注/监控/车牌中发现该交通工具。", "调取周边卡口、车牌识别与租车/维修记录。");
                SbAddItem(unknown, "transport", "交通工具未出现", "现有材料未匹配该交通工具。", NULL, NULL, 0, NULL);
            }
        } else {
            SbAddCheck(checks, "transport", "交通工具假设", "unknown", 0, "未指定交通工具");
        }
    }

    /* ---------- 7. 工具/手法 ---------- */
    {
        if (tools[0]) {
            const SbTextSrc sEv = { "evidence", "id", "description", "source", NULL, "code" };
            const SbTextSrc sAnn = { "annotation", "id", "label", "note", NULL, "label" };
            const SbTextSrc sSv = { "surveil_event", "id", "description", "actions", "visible_text", "description" };
            const char* kws[1];
            int hits = 0;
            kws[0] = tools;
            hits += SbScanRows(evRows, &sEv, kws, 1, "tools", "证据涉及该工具/手法", NULL, 2, support, 2, NULL);
            hits += SbScanRows(annRows, &sAnn, kws, 1, "tools", "现场标注涉及该工具/手法", NULL, 2, support, 2, NULL);
            hits += SbScanRows(svEvRows, &sSv, kws, 1, "tools", "监控事件涉及该工具/手法", NULL, 2, support, 2, NULL);
            supportW += hits * 2;
            if (hits > 0) SbAddCheck(checks, "tools", "工具/手法假设", "support", 80, "材料中出现该工具或手法描述");
            else {
                SbAddCheck(checks, "tools", "工具/手法假设", "unknown", 0, "材料中未发现该工具/手法");
                SbAddMissing(missing, "tools", "工具/手法缺少物证或痕迹支撑", "现有材料未检索到该工具/手法。", "对现场痕迹/工具痕迹进行勘验鉴定，或补充作案工具来源调查。");
                SbAddItem(unknown, "tools", "工具/手法未在材料中出现", "需结合现场痕迹进一步验证。", NULL, NULL, 0, NULL);
            }
        } else {
            SbAddCheck(checks, "tools", "工具/手法假设", "unknown", 0, "未指定工具/手法");
        }
    }

    /* ---------- 8. 矛盾与反证 ---------- */
    {
        int nConf = cJSON_GetArraySize(confRows), nRel = 0;
        cJSON* r;
        cJSON_ArrayForEach(r, confRows) {
            char text[800], title[300], detail[600];
            const char* kw = suspect[0] ? suspect : NULL;
            snprintf(text, sizeof(text), "%s %s %s %s", XuJStr(r, "key"), XuJStr(r, "field"), XuJStr(r, "value_a"), XuJStr(r, "value_b"));
            if (kw && strstr(text, kw)) {
                snprintf(title, sizeof(title), "未解决事实矛盾涉及嫌疑人：%s", XuJStr(r, "key"));
                nRel++;
            } else {
                snprintf(title, sizeof(title), "案件存在未解决事实矛盾：%s", XuJStr(r, "key")[0] ? XuJStr(r, "key") : XuJStr(r, "field"));
            }
            snprintf(detail, sizeof(detail), "矛盾内容：%s ｜ %s", XuJStr(r, "value_a"), XuJStr(r, "value_b"));
            XuClipUtf8(detail, sizeof(detail), detail, 520);
            SbAddItem(refute, "conflicts", title, detail, "memory_conflict", XuJStr(r, "id"), kw && strstr(text, kw) ? 2 : 1, NULL);
            refuteW += kw && strstr(text, kw) ? 2 : 1;
        }
        if (nConf > 0) SbAddCheck(checks, "conflicts", "事实矛盾检查", "refute", 35, nConf > 0 ? "存在未解决事实矛盾，需要排除" : "");
        else SbAddCheck(checks, "conflicts", "事实矛盾检查", "support", 70, "长期记忆冲突表中未发现未解决矛盾");
    }

    /* ---------- 9. 不在场/否认可疑表述（弱反证） ---------- */
    {
        const char* denyKws[] = { "不在场", "没有作案时间", "没有去过", "否认", "未曾到过", "从未去过" };
        const SbTextSrc sUtt = { "utterance", "id", "text", NULL, NULL, "mtitle" };
        int hits;
        hits = SbScanRows(uttRows, &sUtt, denyKws, (int)(sizeof(denyKws) / sizeof(denyKws[0])), "alibi", "笔录出现不在场/否认表述", NULL, 2, refute, 2, NULL);
        if (hits > 0) {
            refuteW += hits * 2;
            SbAddCheck(checks, "alibi", "不在场/否认表述", "refute", 30, "笔录中存在不在场或否认相关表述，需核实");
        } else {
            SbAddCheck(checks, "alibi", "不在场/否认表述", "support", 60, "未发现不在场或否认表述");
            /* 不额外加权，避免无材料被高估 */
        }
    }

    /* ---------- 10. 证据基础 ---------- */
    {
        int nEv = cJSON_GetArraySize(evRows);
        if (nEv > 0) {
            char detail[240];
            snprintf(detail, sizeof(detail), "本案已登记证据 %d 件，可作为推演基础。", nEv);
            SbAddItem(support, "evidence_base", "案件证据基础", detail, "case", cid, 1, NULL);
            supportW += 1;
            SbAddCheck(checks, "evidence_base", "证据基础", "support", 70, detail);
        } else {
            SbAddCheck(checks, "evidence_base", "证据基础", "unknown", 0, "案件尚无证据登记");
            SbAddMissing(missing, "evidence_base", "案件缺少证据基础", "无法对假设形成证据支撑。", "优先完成现场物证、书证与电子数据登记。");
        }
    }

    /* ---------- 11. 模拟画像核对 ---------- */
    {
        static const char* const susKeys[] = { "gender", "age_range", "glasses", "hat", "mask", "beard", "mustache",
            "clothing_top", "clothing_outer", "clothing_bottom", "bag", "shoes", "hair_style" };
        static const char* const vehKeys[] = { "vehicle_type", "color", "color2", "plate", "brand_mark", "text_mark", "pattern", "damage" };
        static const char* const evdKeys[] = { "category", "color", "material", "size" };
        static const char* const scnKeys[] = { "env_type", "time_of_day", "weather", "lighting", "ground" };
        char qtext[1600];
        int nP = 0, pmatch = 0, pcontra = 0, punknown = 0;
        cJSON* r;
        int qlen = 0;
        qtext[0] = 0;
        {
            const char* parts[6];
            int pi;
            parts[0] = hypothesis; parts[1] = suspect; parts[2] = transport;
            parts[3] = tools; parts[4] = motive; parts[5] = location;
            for (pi = 0; pi < 6; pi++) {
                if (!parts[pi] || !parts[pi][0]) continue;
                if (qlen && qlen + 1 < (int)sizeof(qtext)) qtext[qlen++] = ' ';
                if (qlen + (int)strlen(parts[pi]) >= (int)sizeof(qtext) - 1) {
                    int room = (int)sizeof(qtext) - 1 - qlen;
                    if (room > 0) memcpy(qtext + qlen, parts[pi], (size_t)room);
                    qtext[sizeof(qtext) - 1] = 0;
                    qlen = (int)strlen(qtext);
                    break;
                }
                memcpy(qtext + qlen, parts[pi], strlen(parts[pi]) + 1);
                qlen += (int)strlen(parts[pi]);
            }
        }
        XuBufAdd(&portraitBuf, "\n## 模拟画像核对\n\n");
        nP = portraitRows ? cJSON_GetArraySize(portraitRows) : 0;
        nPortraitTotal = nP;
        if (nP == 0) {
            XuBufAdd(&portraitBuf, "- 本案暂无模拟画像成果（portrait_sketches），未生成画像核对项。\n");
        } else {
            cJSON_ArrayForEach(r, portraitRows) {
                const char* pid = XuJStr(r, "id");
                const char* ptype = XuJStr(r, "target_type");
                const char* pname = XuJStr(r, "name");
                const char* pfeat = XuJStr(r, "features");
                cJSON* fj = NULL;
                cJSON* fo = NULL;
                char refid[96];
                char typeLabel[24];
                char hitLines[4][200];
                char contraLines[2][200];
                char firstKw[96];
                char pf[400];
                int nHits = 0, nContra = 0, fi;
                const char* const* keys = evdKeys;
                int nk = (int)(sizeof(evdKeys) / sizeof(evdKeys[0]));
                if (pid[0]) _snprintf(refid, sizeof(refid), "portrait:%s", pid);
                else _snprintf(refid, sizeof(refid), "%s", "portrait:");
                refid[sizeof(refid) - 1] = 0;
                firstKw[0] = 0;
                if (!strcmp(ptype, "suspect")) { keys = susKeys; nk = (int)(sizeof(susKeys) / sizeof(susKeys[0])); _snprintf(typeLabel, sizeof(typeLabel), "%s", "嫌疑人画像"); }
                else if (!strcmp(ptype, "vehicle")) { keys = vehKeys; nk = (int)(sizeof(vehKeys) / sizeof(vehKeys[0])); _snprintf(typeLabel, sizeof(typeLabel), "%s", "车辆画像"); }
                else if (!strcmp(ptype, "scene")) { keys = scnKeys; nk = (int)(sizeof(scnKeys) / sizeof(scnKeys[0])); _snprintf(typeLabel, sizeof(typeLabel), "%s", "现场还原图"); }
                else { _snprintf(typeLabel, sizeof(typeLabel), "%s", "物证画像"); }
                typeLabel[sizeof(typeLabel) - 1] = 0;
                if (pfeat && pfeat[0]) {
                    fj = cJSON_Parse(pfeat);
                    if (fj && cJSON_IsObject(fj)) fo = fj;
                    else if (fj) { cJSON_Delete(fj); fj = NULL; }
                }
                if (fo && qtext[0]) {
                    /* 画像名称被假设直接提及 */
                    if (pname[0] && strlen(pname) >= 3 && strstr(qtext, pname) && nHits < 4) {
                        _snprintf(hitLines[nHits], sizeof(hitLines[0]), "画像名称「%s」在假设中被提及", pname);
                        hitLines[nHits][sizeof(hitLines[0]) - 1] = 0;
                        _snprintf(firstKw, sizeof(firstKw), "%s", pname);
                        firstKw[sizeof(firstKw) - 1] = 0;
                        nHits++;
                    }
                    for (fi = 0; fi < nk; fi++) {
                        char val[256], hline[200], cline[200];
                        int res;
                        SbJValText(fo, keys[fi], val, (int)sizeof(val));
                        if (!val[0]) continue;
                        res = SbPortraitFieldCheck(keys[fi], val, qtext, hline, (int)sizeof(hline), cline, (int)sizeof(cline));
                        if (res == 1 && nHits < 4) {
                            _snprintf(hitLines[nHits], sizeof(hitLines[0]), "%s＝%s", keys[fi], hline[0] ? hline : val);
                            hitLines[nHits][sizeof(hitLines[0]) - 1] = 0;
                            if (!firstKw[0]) { _snprintf(firstKw, sizeof(firstKw), "%s", val); firstKw[sizeof(firstKw) - 1] = 0; }
                            nHits++;
                        } else if (res == 2 && nContra < 2) {
                            _snprintf(contraLines[nContra], sizeof(contraLines[0]), "%s＝%s：%s", keys[fi], val, cline);
                            contraLines[nContra][sizeof(contraLines[0]) - 1] = 0;
                            nContra++;
                        }
                    }
                    /* 现场还原图中的实体名称被假设提及 */
                    if (!strcmp(ptype, "scene") && fo) {
                        cJSON* ents = cJSON_GetObjectItemCaseSensitive(fo, "entities");
                        if (ents && cJSON_IsArray(ents)) {
                            cJSON* e;
                            cJSON_ArrayForEach(e, ents) {
                                const char* en = e ? XuJStr(e, "name") : "";
                                if (en[0] && strlen(en) >= 3 && strstr(qtext, en)) {
                                    if (nHits < 4) {
                                        _snprintf(hitLines[nHits], sizeof(hitLines[0]), "现场还原实体「%s」在假设中被提及", en);
                                        hitLines[nHits][sizeof(hitLines[0]) - 1] = 0;
                                        if (!firstKw[0]) { _snprintf(firstKw, sizeof(firstKw), "%s", en); firstKw[sizeof(firstKw) - 1] = 0; }
                                        nHits++;
                                    }
                                    break;
                                }
                            }
                        }
                    }
                }
                if (fj) cJSON_Delete(fj);
                pf[0] = 0;
                if (pname[0]) _snprintf(pf, sizeof(pf), "%s「%s」", typeLabel, pname);
                else _snprintf(pf, sizeof(pf), "%s", typeLabel);
                pf[sizeof(pf) - 1] = 0;
                if (nHits > 0) {
                    char title[300], detail[700];
                    int di = 0;
                    snprintf(title, sizeof(title), "模拟画像核对：%s与假设描述吻合 %d 项", pf, nHits);
                    XuClipUtf8(title, sizeof(title), title, 240);
                    detail[0] = 0;
                    for (fi = 0; fi < nHits; fi++) {
                        char seg[240];
                        _snprintf(seg, sizeof(seg), "%s%s", fi ? "；" : "命中", hitLines[fi]);
                        seg[sizeof(seg) - 1] = 0;
                        if (di + (int)strlen(seg) + 2 >= (int)sizeof(detail)) break;
                        if (di) { memcpy(detail + di, "；", 3); di += 3; detail[di] = 0; }
                        memcpy(detail + di, seg, strlen(seg) + 1);
                        di += (int)strlen(seg);
                    }
                    XuClipUtf8(detail, sizeof(detail), detail, 520);
                    SbAddItem(support, "portrait", title, detail, "portrait", refid, 2, firstKw[0] ? firstKw : NULL);
                    pmatch++;
                }
                if (nContra > 0) {
                    char title[300], detail[700];
                    int di = 0;
                    snprintf(title, sizeof(title), "模拟画像核对：%s与假设描述存在矛盾 %d 项", pf, nContra);
                    XuClipUtf8(title, sizeof(title), title, 240);
                    detail[0] = 0;
                    for (fi = 0; fi < nContra; fi++) {
                        if (di + (int)strlen(contraLines[fi]) + 4 >= (int)sizeof(detail)) break;
                        if (di) { memcpy(detail + di, "；", 3); di += 3; detail[di] = 0; }
                        memcpy(detail + di, contraLines[fi], strlen(contraLines[fi]) + 1);
                        di += (int)strlen(contraLines[fi]);
                    }
                    XuClipUtf8(detail, sizeof(detail), detail, 520);
                    SbAddItem(refute, "portrait", title, detail, "portrait", refid, 2, NULL);
                    pcontra++;
                }
                if (nHits == 0 && nContra == 0 && qtext[0]) {
                    char detail[360];
                    snprintf(detail, sizeof(detail), "%s（portrait:%s）的结构化特征未在假设描述中匹配到关键词，无法据此印证或排除。", pf, pid);
                    XuClipUtf8(detail, sizeof(detail), detail, 300);
                    SbAddItem(unknown, "portrait", "模拟画像核对：画像特征未在假设中体现", detail, "portrait", refid, 0, NULL);
                    punknown++;
                }
                /* 报告段落 */
                {
                    char rline[800];
                    _snprintf(rline, sizeof(rline), "- %s（portrait:%s）：支持 %d 项、矛盾 %d 项%s%s%s\n",
                              pf, pid, nHits, nContra,
                              nHits > 0 ? "；命中：" : "",
                              nHits > 0 ? hitLines[0] : "",
                              nContra > 0 ? (nHits > 0 ? "；矛盾：" : "；矛盾：") : "");
                    rline[sizeof(rline) - 1] = 0;
                    XuBufAdd(&portraitBuf, rline);
                    if (nContra > 0) {
                        char cline[420];
                        _snprintf(cline, sizeof(cline), "  - 矛盾项：%s\n", contraLines[0]);
                        cline[sizeof(cline) - 1] = 0;
                        XuBufAdd(&portraitBuf, cline);
                    }
                }
            }
            if (pmatch > 0 && pcontra == 0) {
                char sm[280];
                snprintf(sm, sizeof(sm), "本案 %d 条画像成果中 %d 条与假设特征吻合，无矛盾项", nP, pmatch);
                SbAddCheck(checks, "portrait_check", "模拟画像核对", "support", 82, sm);
            } else if (pcontra > 0 && pmatch == 0) {
                char sm[280];
                snprintf(sm, sizeof(sm), "本案 %d 条画像成果中 %d 条与假设特征矛盾", nP, pcontra);
                SbAddCheck(checks, "portrait_check", "模拟画像核对", "refute", 30, sm);
            } else if (pmatch > 0 && pcontra > 0) {
                char sm[280];
                snprintf(sm, sizeof(sm), "画像核对存在吻合 %d 条、矛盾 %d 条，需核实身份/车辆归属", pmatch, pcontra);
                SbAddCheck(checks, "portrait_check", "模拟画像核对", "refute", 45, sm);
            } else {
                char sm[300];
                snprintf(sm, sizeof(sm), "本案有 %d 条模拟画像成果，但假设描述未体现可核对的特征（未匹配 %d 条，%s）",
                         nP, punknown, qtext[0] ? "假设描述未命中画像关键词" : "假设未填写嫌疑人/交通/工具等描述");
                SbAddCheck(checks, "portrait_check", "模拟画像核对", "unknown", 0, sm);
            }
        }
    }

    /* ---------- 一致性评分 ---------- */
    {
        double denom;
        int nUnknown = cJSON_GetArraySize(missing);
        cJSON* w;
        supportW = 0; refuteW = 0;
        cJSON_ArrayForEach(w, support) supportW += XuJNum(w, "weight", 0);
        cJSON_ArrayForEach(w, refute) refuteW += XuJNum(w, "weight", 0);
        if (supportW <= 0 && refuteW <= 0) consistency = 0;
        else {
            denom = supportW + refuteW * 1.4 + nUnknown * 0.5 + 0.5;
            consistency = 100.0 * supportW / denom;
        }
        if (consistency > 100) consistency = 100;
        if (consistency < 0) consistency = 0;
        consistency = floor(consistency * 10.0 + 0.5) / 10.0;
        if (supportW <= 0 && refuteW <= 0) { XuCopy(verdict, sizeof(verdict), "insufficient"); XuCopy(verdictLabel, sizeof(verdictLabel), "材料不足，无法推演"); }
        else if (refuteW > supportW * 1.2) { XuCopy(verdict, sizeof(verdict), "contradicted"); XuCopy(verdictLabel, sizeof(verdictLabel), "存在明显矛盾/反证"); }
        else if (consistency >= 68) { XuCopy(verdict, sizeof(verdict), "consistent"); XuCopy(verdictLabel, sizeof(verdictLabel), "高度一致"); }
        else if (consistency >= 42) { XuCopy(verdict, sizeof(verdict), "partial"); XuCopy(verdictLabel, sizeof(verdictLabel), "部分一致，仍需补查"); }
        else { XuCopy(verdict, sizeof(verdict), "insufficient"); XuCopy(verdictLabel, sizeof(verdictLabel), "证据不足需补查"); }
    }

    /* ---------- 时空可视化数据 ---------- */
    {
        typedef struct SbTl { char at[32]; int relevant; int order; cJSON* obj; } SbTl;
        SbTl* items = (SbTl*)calloc(160, sizeof(SbTl));
        int ni = 0, i;
        cJSON* r;
        const char* locKw = location[0] ? location : NULL;
        const char* susKw = suspect[0] ? suspect : NULL;
        if (items) {
            cJSON_ArrayForEach(r, evtRows) {
                if (ni >= 160) break;
                {
                    SbTl* it = &items[ni];
                    char detail[300];
                    int tm, rel = 0;
                    XuCopy(it->at, sizeof(it->at), XuJStr(r, "at"));
                    if (entryMin >= 0 && SbParseTime(it->at, &tm) && SbTimeNear(tm, entryMin, 60)) rel = 1;
                    XuClipUtf8(detail, sizeof(detail), XuJStr(r, "detail"), 200);
                    it->obj = cJSON_CreateObject();
                    cJSON_AddStringToObject(it->obj, "source", "case_event");
                    cJSON_AddStringToObject(it->obj, "kind", XuJStr(r, "kind"));
                    cJSON_AddStringToObject(it->obj, "title", XuJStr(r, "kind"));
                    cJSON_AddStringToObject(it->obj, "detail", detail);
                    cJSON_AddStringToObject(it->obj, "at", it->at);
                    {
                        char seqs[32]; snprintf(seqs, sizeof(seqs), "seq%s", XuJStr(r, "seq"));
                        cJSON_AddStringToObject(it->obj, "ref_id", seqs);
                    }
                    it->relevant = rel; it->order = ni; ni++;
                }
            }
            cJSON_ArrayForEach(r, annRows) {
                if (ni >= 160) break;
                {
                    SbTl* it = &items[ni];
                    const char* ts = XuJStr(r, "observed_at")[0] ? XuJStr(r, "observed_at") : XuJStr(r, "created_at");
                    char text[500];
                    int tm, rel = 0;
                    XuCopy(it->at, sizeof(it->at), ts);
                    SbRowText(r, "kind", "label", "note", text, sizeof(text));
                    if (entryMin >= 0 && SbParseTime(ts, &tm) && SbTimeNear(tm, entryMin, 60)) rel = 1;
                    if (locKw && strstr(text, locKw)) rel = 1;
                    if (susKw && strstr(text, susKw)) rel = 1;
                    it->obj = cJSON_CreateObject();
                    cJSON_AddStringToObject(it->obj, "source", "annotation");
                    cJSON_AddStringToObject(it->obj, "kind", XuJStr(r, "kind"));
                    cJSON_AddStringToObject(it->obj, "title", XuJStr(r, "label"));
                    cJSON_AddStringToObject(it->obj, "detail", XuJStr(r, "note"));
                    cJSON_AddStringToObject(it->obj, "at", it->at);
                    cJSON_AddStringToObject(it->obj, "ref_id", XuJStr(r, "id"));
                    it->relevant = rel; it->order = ni; ni++;
                }
            }
            cJSON_ArrayForEach(r, svEvRows) {
                if (ni >= 160) break;
                {
                    SbTl* it = &items[ni];
                    char text[700];
                    int tm, rel = 0;
                    XuCopy(it->at, sizeof(it->at), XuJStr(r, "occurred_at"));
                    SbRowText(r, "description", "visible_text", "location", text, sizeof(text));
                    if (entryMin >= 0 && SbParseTime(it->at, &tm) && SbTimeNear(tm, entryMin, 60)) rel = 1;
                    it->obj = cJSON_CreateObject();
                    cJSON_AddStringToObject(it->obj, "source", "surveil_event");
                    cJSON_AddStringToObject(it->obj, "kind", "监控事件");
                    cJSON_AddStringToObject(it->obj, "title", XuJStr(r, "description"));
                    cJSON_AddStringToObject(it->obj, "detail", XuJStr(r, "location"));
                    cJSON_AddStringToObject(it->obj, "at", it->at);
                    cJSON_AddStringToObject(it->obj, "ref_id", XuJStr(r, "id"));
                    it->relevant = rel; it->order = ni; ni++;
                }
            }
            /* 简单插入排序：按时间升序，无时间放最后 */
            for (i = 1; i < ni; i++) {
                SbTl key = items[i];
                int j = i - 1;
                while (j >= 0) {
                    int cmp;
                    if (!items[j].at[0] && key.at[0]) cmp = 1;
                    else if (items[j].at[0] && !key.at[0]) cmp = 0;
                    else cmp = strcmp(items[j].at, key.at);
                    if (cmp <= 0) break;
                    items[j + 1] = items[j];
                    j--;
                }
                items[j + 1] = key;
            }
            for (i = 0; i < ni; i++) {
                cJSON_AddBoolToObject(items[i].obj, "relevant", items[i].relevant);
                cJSON_AddItemToArray(timeline, items[i].obj);
            }
            free(items);
        }
        /* 空间标注数据 */
        {
            cJSON* anns = cJSON_CreateArray();
            cJSON* r2;
            int relCount = 0;
            cJSON_ArrayForEach(r2, annRows) {
                cJSON* a = cJSON_CreateObject();
                char text[500];
                int rel = 0;
                SbRowText(r2, "kind", "label", "note", text, sizeof(text));
                if (locKw && strstr(text, locKw)) rel = 1;
                if (susKw && strstr(text, susKw)) rel = 1;
                {
                    int tm;
                    const char* ts = XuJStr(r2, "observed_at")[0] ? XuJStr(r2, "observed_at") : XuJStr(r2, "created_at");
                    if (entryMin >= 0 && SbParseTime(ts, &tm) && SbTimeNear(tm, entryMin, 60)) rel = 1;
                }
                if (rel) relCount++;
                cJSON_AddStringToObject(a, "id", XuJStr(r2, "id"));
                cJSON_AddStringToObject(a, "kind", XuJStr(r2, "kind"));
                cJSON_AddStringToObject(a, "label", XuJStr(r2, "label"));
                cJSON_AddStringToObject(a, "note", XuJStr(r2, "note"));
                cJSON_AddNumberToObject(a, "x", atof(XuJStr(r2, "x")));
                cJSON_AddNumberToObject(a, "y", atof(XuJStr(r2, "y")));
                cJSON_AddNumberToObject(a, "z", atof(XuJStr(r2, "z")));
                cJSON_AddStringToObject(a, "observed_at", XuJStr(r2, "observed_at"));
                cJSON_AddBoolToObject(a, "relevant", rel);
                cJSON_AddItemToArray(anns, a);
            }
            cJSON_AddNumberToObject(spatial, "annotation_total", cJSON_GetArraySize(annRows));
            cJSON_AddNumberToObject(spatial, "relevant_count", relCount);
            cJSON_AddItemToObject(spatial, "annotations", anns);
            cJSON_AddNumberToObject(spatial, "surveil_events", cJSON_GetArraySize(svEvRows));
            cJSON_AddNumberToObject(spatial, "plates", cJSON_GetArraySize(plateRows));
            cJSON_AddNumberToObject(spatial, "portraits", nPortraitTotal);
            cJSON_AddStringToObject(spatial, "focus_location", location);
        }
    }

    /* ---------- 生成报告 ---------- */
    {
        cJSON* it;
        int n;
        XuBufAddF(&report, "# 假设推演报告 · %s\n\n- 案件：%s（%s）\n- 场景名称：%s\n- 生成时间：%s\n", name, ctitle, cno, name, at);
        XuBufAddF(&report, "- 一致性评分：%.1f / 100（%s）\n- 变量：嫌疑人=%s；进入时间=%s；地点=%s；人数=%d；内部人员=%s；交通=%s；工具=%s\n",
                  consistency, verdictLabel, suspect[0] ? suspect : "未指定", entryTime[0] ? entryTime : "未指定",
                  location[0] ? location : "未指定", accomplices, insider ? "是" : "否",
                  transport[0] ? transport : "未指定", tools[0] ? tools : "未指定");
        if (hypothesis[0]) XuBufAddF(&report, "- 假设描述：%s\n", hypothesis);
        XuBufAddF(&report, "- 评分公式：100 × 支持权重 / (支持权重 %.0f + 反对权重 %.0f×1.4 + 缺口数 %d×0.5 + 0.5)\n\n",
                  supportW, refuteW, cJSON_GetArraySize(missing));
        XuBufAdd(&report, "## 一、检查项\n\n| 检查 | 结论 | 得分 | 说明 |\n|---|---|---|---|\n");
        cJSON_ArrayForEach(it, checks) {
            const char* stt = XuJStr(it, "status");
            XuBufAddF(&report, "| %s | %s | %.1f | %s |\n", XuJStr(it, "title"),
                      !strcmp(stt, "support") ? "支持" : (!strcmp(stt, "refute") ? "反对" : "未知"),
                      XuJNum(it, "score", 0), XuJStr(it, "summary"));
        }
        XuBufAdd(&report, "\n## 二、支持证据\n\n");
        n = 0;
        cJSON_ArrayForEach(it, support) {
            if (n++ >= 20) break;
            XuBufAddF(&report, "- 【%s】%s（权重 %d）：%s\n", XuJStr(it, "check"), XuJStr(it, "title"), (int)XuJNum(it, "weight", 0), XuJStr(it, "detail"));
        }
        if (n == 0) XuBufAdd(&report, "- 暂无\n");
        XuBufAdd(&report, "\n## 三、反对/矛盾证据\n\n");
        n = 0;
        cJSON_ArrayForEach(it, refute) {
            if (n++ >= 20) break;
            XuBufAddF(&report, "- 【%s】%s（权重 %d）：%s\n", XuJStr(it, "check"), XuJStr(it, "title"), (int)XuJNum(it, "weight", 0), XuJStr(it, "detail"));
        }
        if (n == 0) XuBufAdd(&report, "- 暂无\n");
        XuBufAdd(&report, "\n## 四、未知与需要补查项\n\n");
        cJSON_ArrayForEach(it, missing) {
            XuBufAddF(&report, "- %s：%s 建议：%s\n", XuJStr(it, "title"), XuJStr(it, "detail"), XuJStr(it, "suggestion"));
        }
        if (cJSON_GetArraySize(missing) == 0) XuBufAdd(&report, "- 无\n");
        if (portraitBuf.p) XuBufAdd(&report, portraitBuf.p);
        XuBufAdd(&report, "\n## 五、说明\n\n本推演基于本机真实数据与公开规则权重，仅用于假设检验与侦查方向参考，不构成事实认定；结论需结合补充侦查与法制审核。\n");
    }

    /* ---------- 持久化场景与推演 ---------- */
    {
        char* paramsJson;
        cJSON* pm = cJSON_CreateObject();
        char* pmj;
        int scenNew = 0;
        cJSON_AddStringToObject(pm, "hypothesis", hypothesis);
        cJSON_AddStringToObject(pm, "suspect", suspect);
        cJSON_AddStringToObject(pm, "entry_time", entryTime);
        cJSON_AddStringToObject(pm, "location", location);
        cJSON_AddStringToObject(pm, "transport", transport);
        cJSON_AddStringToObject(pm, "tools", tools);
        cJSON_AddStringToObject(pm, "motive", motive);
        cJSON_AddNumberToObject(pm, "accomplices", accomplices);
        cJSON_AddBoolToObject(pm, "insider", insider ? 1 : 0);
        pmj = cJSON_PrintUnformatted(pm);
        paramsJson = _strdup(pmj ? pmj : "{}");
        if (pmj) free(pmj);
        cJSON_Delete(pm);
        (void)scenNew;

        {
            const char* sidIn = XuJStr(args, "scenario_id");
            if (sidIn[0]) {
                char* chk = DbScalar2("SELECT id FROM sandbox_scenarios WHERE id=? AND case_id=?", sidIn, cid);
                if (chk && chk[0]) XuCopy(scenId, sizeof(scenId), sidIn);
                free(chk);
            }
            if (!scenId[0] && name[0] && saveScen) {
                char* existing = DbScalar2("SELECT id FROM sandbox_scenarios WHERE case_id=? AND name=?", cid, name);
                if (existing && existing[0]) {
                    XuCopy(scenId, sizeof(scenId), existing);
                    DbRun("UPDATE sandbox_scenarios SET params_json=?,description=?,updated_at=? WHERE id=?",
                          (const char*[]){ paramsJson, hypothesis[0] ? hypothesis : name, at, scenId }, 4);
                } else {
                    NewId("sbx", scenId, sizeof(scenId));
                    DbRun("INSERT INTO sandbox_scenarios(id,case_id,name,description,params_json,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?)",
                          (const char*[]){ scenId, cid, name, hypothesis[0] ? hypothesis : name, paramsJson, user, at, at }, 8);
                }
                free(existing);
            }
        }
        NewId("sbr", runId, sizeof(runId));
        {
            char *cj = cJSON_PrintUnformatted(checks), *sj = cJSON_PrintUnformatted(support), *rj = cJSON_PrintUnformatted(refute);
            char *uj = cJSON_PrintUnformatted(unknown), *mj2 = cJSON_PrintUnformatted(missing), *tj = cJSON_PrintUnformatted(timeline), *spj = cJSON_PrintUnformatted(spatial);
            char cs[32], elb[32];
            snprintf(cs, sizeof(cs), "%.1f", consistency);
            snprintf(elb, sizeof(elb), "%.0f", (double)GetTickCount() - elapsedStart);
            DbRun("INSERT INTO sandbox_runs(id,scenario_id,case_id,name,hypothesis,params_json,consistency,verdict,checks_json,support_json,refute_json,unknown_json,missing_json,timeline_json,spatial_json,report_md,elapsed_ms,created_by,created_at) "
                  "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)",
                  (const char*[]){ runId, scenId, cid, name, hypothesis, paramsJson, cs, verdict,
                                   cj ? cj : "[]", sj ? sj : "[]", rj ? rj : "[]", uj ? uj : "[]", mj2 ? mj2 : "[]",
                                   tj ? tj : "[]", spj ? spj : "{}", report.p ? report.p : "", elb, user, at }, 19);
            if (cj) free(cj); if (sj) free(sj); if (rj) free(rj); if (uj) free(uj); if (mj2) free(mj2); if (tj) free(tj); if (spj) free(spj);
        }
        Audit(user, "SANDBOX_EVALUATE", "case", cid, runId);
        XuCaseEvent(cid, user, "假设沙盘推演", name);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON* sum = cJSON_CreateObject();
            cJSON_AddNumberToObject(sum, "support_weight", supportW);
            cJSON_AddNumberToObject(sum, "refute_weight", refuteW);
            cJSON_AddNumberToObject(sum, "support_count", cJSON_GetArraySize(support));
            cJSON_AddNumberToObject(sum, "refute_count", cJSON_GetArraySize(refute));
            cJSON_AddNumberToObject(sum, "unknown_count", cJSON_GetArraySize(unknown));
            cJSON_AddNumberToObject(sum, "missing_count", cJSON_GetArraySize(missing));
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "run_id", runId);
            cJSON_AddStringToObject(o, "scenario_id", scenId);
            cJSON_AddStringToObject(o, "case_id", cid);
            cJSON_AddStringToObject(o, "name", name);
            cJSON_AddStringToObject(o, "hypothesis", hypothesis);
            cJSON_AddNumberToObject(o, "consistency", consistency);
            cJSON_AddStringToObject(o, "verdict", verdict);
            cJSON_AddStringToObject(o, "verdict_label", verdictLabel);
            cJSON_AddItemToObject(o, "checks", checks);
            cJSON_AddItemToObject(o, "support", support);
            cJSON_AddItemToObject(o, "refute", refute);
            cJSON_AddItemToObject(o, "unknown", unknown);
            cJSON_AddItemToObject(o, "missing", missing);
            cJSON_AddItemToObject(o, "timeline", timeline);
            cJSON_AddItemToObject(o, "spatial", spatial);
            cJSON_AddStringToObject(o, "report_md", report.p ? report.p : "");
            cJSON_AddItemToObject(o, "summary", sum);
            cJSON_AddNumberToObject(o, "elapsed_ms", (double)GetTickCount() - elapsedStart);
            cJSON_AddStringToObject(o, "created_at", at);
            free(paramsJson);
            XuBufFree(&report);
            if (caseRow) cJSON_Delete(caseRow);
            if (evRows) cJSON_Delete(evRows); if (annRows) cJSON_Delete(annRows); if (evtRows) cJSON_Delete(evtRows);
            if (svEvRows) cJSON_Delete(svEvRows); if (plateRows) cJSON_Delete(plateRows); if (docRows) cJSON_Delete(docRows);
            if (uttRows) cJSON_Delete(uttRows); if (confRows) cJSON_Delete(confRows); if (perRows) cJSON_Delete(perRows);
            if (portraitRows) cJSON_Delete(portraitRows);
            XuBufFree(&portraitBuf);
            free(cid);
            return XuPrint(o);
        }
    }
}

/* ================= 其他动作 ================= */

static cJSON* SbRunRowJson(cJSON* r, int full) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "id", XuJStr(r, "id"));
    cJSON_AddStringToObject(o, "scenario_id", XuJStr(r, "scenario_id"));
    cJSON_AddStringToObject(o, "case_id", XuJStr(r, "case_id"));
    cJSON_AddStringToObject(o, "name", XuJStr(r, "name"));
    cJSON_AddStringToObject(o, "hypothesis", XuJStr(r, "hypothesis"));
    cJSON_AddNumberToObject(o, "consistency", atof(XuJStr(r, "consistency")));
    cJSON_AddStringToObject(o, "verdict", XuJStr(r, "verdict"));
    cJSON_AddStringToObject(o, "created_by", XuJStr(r, "created_by"));
    cJSON_AddStringToObject(o, "created_at", XuJStr(r, "created_at"));
    cJSON_AddNumberToObject(o, "elapsed_ms", atof(XuJStr(r, "elapsed_ms")));
    if (full) {
        const char* flds[] = { "params_json", "checks_json", "support_json", "refute_json", "unknown_json", "missing_json", "timeline_json", "spatial_json" };
        const char* keys[] = { "params", "checks", "support", "refute", "unknown", "missing", "timeline", "spatial" };
        int i;
        for (i = 0; i < 8; i++) {
            const char* s = XuJStr(r, flds[i]);
            cJSON* v = (s && s[0]) ? cJSON_Parse(s) : NULL;
            if (!v) v = (i == 0 || i == 7) ? cJSON_CreateObject() : cJSON_CreateArray();
            cJSON_AddItemToObject(o, keys[i], v);
        }
        cJSON_AddStringToObject(o, "report_md", XuJStr(r, "report_md"));
    }
    return o;
}

static char* SbSuggest(cJSON* args) {
    const char* cin = XuJStr(args, "case_id");
    char* cid;
    cJSON* o = cJSON_CreateObject();
    cJSON* suspects = cJSON_CreateArray();
    cJSON* times = cJSON_CreateArray();
    cJSON* locs = cJSON_CreateArray();
    cJSON* r;
    if (!cin[0]) return XuFail("缺少 case_id");
    cid = XuResolveCaseId(cin);
    if (!cid) return XuFail("案件不存在");
    {
        cJSON* rows = XuQ("SELECT p.id id,COALESCE(p.name,'') name,COALESCE(cp.role,'') role,COALESCE(p.tags,'') tags FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, rows) {
            cJSON* s = cJSON_CreateObject();
            cJSON_AddStringToObject(s, "id", XuJStr(r, "id"));
            cJSON_AddStringToObject(s, "name", XuJStr(r, "name"));
            cJSON_AddStringToObject(s, "role", XuJStr(r, "role"));
            cJSON_AddStringToObject(s, "tags", XuJStr(r, "tags"));
            cJSON_AddItemToArray(suspects, s);
        }
        cJSON_Delete(rows);
    }
    {
        cJSON* rows;
        int i;
        char seen[24][8];
        int nseen = 0;
        rows = XuQ("SELECT COALESCE(observed_at,'') t FROM scene_annotations WHERE case_id=? AND observed_at<>'' UNION SELECT COALESCE(at,'') t FROM case_events WHERE case_id=? AND at<>'' UNION SELECT COALESCE(occurred_at,'') t FROM surveil_events WHERE case_id=? AND occurred_at<>'' LIMIT 80", cid, cid, cid, 0);
        cJSON_ArrayForEach(r, rows) {
            int tm;
            if (SbParseTime(XuJStr(r, "t"), &tm)) {
                char hm[8];
                snprintf(hm, sizeof(hm), "%02d:%02d", tm / 60, tm % 60);
                for (i = 0; i < nseen; i++) if (!strcmp(seen[i], hm)) break;
                if (i >= nseen && nseen < 24) {
                    XuCopy(seen[nseen++], sizeof(seen[0]), hm);
                    cJSON_AddItemToArray(times, cJSON_CreateString(hm));
                }
            }
        }
        cJSON_Delete(rows);
    }
    {
        cJSON* rows = XuQ("SELECT DISTINCT COALESCE(source,'') v FROM evidence WHERE case_id=? AND source<>'' UNION SELECT DISTINCT COALESCE(location,'') v FROM surveil_events WHERE case_id=? AND location<>'' UNION SELECT DISTINCT COALESCE(label,'') v FROM scene_annotations WHERE case_id=? AND label<>'' LIMIT 40", cid, cid, cid, 0);
        cJSON_ArrayForEach(r, rows) {
            const char* v = XuJStr(r, "v");
            if (v[0] && strlen(v) <= 80) cJSON_AddItemToArray(locs, cJSON_CreateString(v));
        }
        cJSON_Delete(rows);
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "case_id", cid);
    cJSON_AddItemToObject(o, "suspects", suspects);
    cJSON_AddItemToObject(o, "times", times);
    cJSON_AddItemToObject(o, "locations", locs);
    cJSON_AddStringToObject(o, "defaults_note", "候选来自本案真实人员关联、标注/事件时间、证据来源与监控地点");
    free(cid);
    return XuPrint(o);
}

char* XzSandboxAction(const char* name, cJSON* args, const char* user) {
    const char* u = (user && user[0]) ? user : "admin";
    if (!name || strncmp(name, "case.sandbox.", 13) != 0) return NULL;
    if (!g_db) return XuFail("数据库未就绪");
    SbEnsureTables();
    if (!strcmp(name, "case.sandbox.evaluate") || !strcmp(name, "case.sandbox.run") || !strcmp(name, "case.sandbox.simulate"))
        return SbEvaluate(args, u);
    if (!strcmp(name, "case.sandbox.suggest")) return SbSuggest(args);
    if (!strcmp(name, "case.sandbox.scenarios")) {
        const char* cin = XuJStr(args, "case_id");
        char* cid;
        cJSON* rows;
        cJSON* o = cJSON_CreateObject();
        if (!cin[0]) return XuFail("缺少 case_id");
        cid = XuResolveCaseId(cin);
        if (!cid) return XuFail("案件不存在");
        rows = XuQ("SELECT s.*,(SELECT COUNT(*) FROM sandbox_runs r WHERE r.scenario_id=s.id) run_count FROM sandbox_scenarios s WHERE s.case_id=? ORDER BY s.updated_at DESC", cid, NULL, NULL, 0);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "case_id", cid);
        cJSON_AddItemToObject(o, "scenarios", rows);
        free(cid);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.sandbox.runs")) {
        const char* cin = XuJStr(args, "case_id");
        const char* sid = XuJStr(args, "scenario_id");
        int limit = XuJInt(args, "limit", 30);
        cJSON* rows;
        cJSON* arr = cJSON_CreateArray();
        cJSON* r;
        cJSON* o = cJSON_CreateObject();
        if (!cin[0] && !sid[0]) return XuFail("缺少 case_id 或 scenario_id");
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        {
            char sql[300];
            snprintf(sql, sizeof(sql), "SELECT * FROM sandbox_runs WHERE (?='' OR case_id=?) AND (?='' OR scenario_id=?) ORDER BY created_at DESC, rowid DESC LIMIT %d", limit * 3);
            rows = NULL;
            if (sid[0]) rows = XuQ("SELECT * FROM sandbox_runs WHERE scenario_id=? ORDER BY created_at DESC, rowid DESC", sid, NULL, NULL, limit);
            else rows = XuQ("SELECT * FROM sandbox_runs WHERE case_id=? ORDER BY created_at DESC, rowid DESC", cin, NULL, NULL, limit);
        }
        cJSON_ArrayForEach(r, rows) cJSON_AddItemToArray(arr, SbRunRowJson(r, 0));
        if (rows) cJSON_Delete(rows);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddItemToObject(o, "runs", arr);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.sandbox.get")) {
        const char* rid = XuJStr(args, "run_id");
        cJSON* row;
        cJSON* o;
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) return XuFail("缺少 run_id");
        row = XuQ1("SELECT * FROM sandbox_runs WHERE id=?", rid, NULL, NULL);
        if (!row) return XuFail("推演记录不存在");
        o = SbRunRowJson(row, 1);
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_Delete(row);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.sandbox.save")) {
        const char* sid = XuJStr(args, "scenario_id");
        const char* cin = XuJStr(args, "case_id");
        const char* nm = XuJStr(args, "name");
        const char* desc = XuJStr(args, "description");
        char at[32], id[64], *pj;
        cJSON* pm = cJSON_GetObjectItemCaseSensitive(args, "variables");
        char* pmj = pm ? cJSON_PrintUnformatted(pm) : _strdup("{}");
        NowStr(at, sizeof(at));
        if (!nm[0]) return XuFail("请填写场景名称");
        if (sid[0]) {
            char* chk = DbScalar2("SELECT id FROM sandbox_scenarios WHERE id=?", sid, NULL);
            if (!chk || !chk[0]) { free(chk); free(pmj); return XuFail("场景不存在"); }
            free(chk);
            DbRun("UPDATE sandbox_scenarios SET name=?,description=?,params_json=?,updated_at=? WHERE id=?",
                  (const char*[]){ nm, desc, pmj ? pmj : "{}", at, sid }, 5);
            XuCopy(id, sizeof(id), sid);
        } else {
            char* cid;
            if (!cin[0]) { free(pmj); return XuFail("缺少 case_id"); }
            cid = XuResolveCaseId(cin);
            if (!cid) { free(pmj); return XuFail("案件不存在"); }
            NewId("sbx", id, sizeof(id));
            DbRun("INSERT INTO sandbox_scenarios(id,case_id,name,description,params_json,created_by,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?)",
                  (const char*[]){ id, cid, nm, desc, pmj ? pmj : "{}", u, at, at }, 8);
            free(cid);
        }
        free(pmj);
        pj = NULL; (void)pj;
        Audit(u, "SANDBOX_SCENARIO_SAVED", "sandbox_scenario", id, nm);
        {
            cJSON* row = XuQ1("SELECT * FROM sandbox_scenarios WHERE id=?", id, NULL, NULL);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            if (row) { cJSON_AddItemToObject(o, "scenario", row); }
            cJSON_AddStringToObject(o, "scenario_id", id);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.sandbox.delete")) {
        const char* sid = XuJStr(args, "scenario_id");
        const char* rid = XuJStr(args, "run_id");
        int ch = 0;
        if (rid[0]) {
            char* cid = DbScalar2("SELECT COALESCE(case_id,'') FROM sandbox_runs WHERE id=?", rid, NULL);
            if (!cid || !cid[0]) { free(cid); return XuFail("推演记录不存在"); }
            if (!DbRunEx("DELETE FROM sandbox_runs WHERE id=?", (const char*[]){ rid }, 1, &ch) || ch <= 0) { free(cid); return XuFail("删除失败"); }
            Audit(u, "SANDBOX_RUN_DELETED", "case", cid, rid);
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "run_id", rid);
                cJSON_AddStringToObject(o, "message", "推演记录已删除");
                free(cid);
                return XuPrint(o);
            }
        }
        if (sid[0]) {
            char* chk = DbScalar2("SELECT id FROM sandbox_scenarios WHERE id=?", sid, NULL);
            if (!chk || !chk[0]) { free(chk); return XuFail("场景不存在"); }
            free(chk);
            DbRun("DELETE FROM sandbox_runs WHERE scenario_id=?", (const char*[]){ sid }, 1);
            if (!DbRunEx("DELETE FROM sandbox_scenarios WHERE id=?", (const char*[]){ sid }, 1, &ch) || ch <= 0) return XuFail("删除失败");
            Audit(u, "SANDBOX_SCENARIO_DELETED", "sandbox_scenario", sid, "");
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "scenario_id", sid);
                cJSON_AddStringToObject(o, "message", "场景及其推演记录已删除");
                return XuPrint(o);
            }
        }
        return XuFail("缺少 scenario_id 或 run_id");
    }
    if (!strcmp(name, "case.sandbox.compare")) {
        const char* ra = XuJStr(args, "run_a");
        const char* rb = XuJStr(args, "run_b");
        cJSON* a, *b;
        cJSON* rows = cJSON_CreateArray();
        cJSON* o;
        cJSON* checksA, *checksB, *ca;
        double da, caScore, cbScore;
        if (!ra[0]) ra = XuJStr(args, "a");
        if (!rb[0]) rb = XuJStr(args, "b");
        if (!ra[0] || !rb[0]) return XuFail("缺少 run_a 或 run_b");
        a = XuQ1("SELECT * FROM sandbox_runs WHERE id=?", ra, NULL, NULL);
        b = XuQ1("SELECT * FROM sandbox_runs WHERE id=?", rb, NULL, NULL);
        if (!a || !b) { if (a) cJSON_Delete(a); if (b) cJSON_Delete(b); return XuFail("推演记录不存在"); }
        checksA = cJSON_Parse(XuJStr(a, "checks_json"));
        checksB = cJSON_Parse(XuJStr(b, "checks_json"));
        if (!checksA) checksA = cJSON_CreateArray();
        if (!checksB) checksB = cJSON_CreateArray();
        cJSON_ArrayForEach(ca, checksA) {
            cJSON* row = cJSON_CreateObject();
            const char* key = XuJStr(ca, "key");
            cJSON* cb = NULL;
            const char* sa = XuJStr(ca, "status");
            const char* sb = "missing";
            const char* summaryB = "对方方案未包含该检查项";
            cJSON_ArrayForEach(cb, checksB) if (!strcmp(XuJStr(cb, "key"), key)) break;
            if (cb) { sb = XuJStr(cb, "status"); summaryB = XuJStr(cb, "summary"); }
            cJSON_AddStringToObject(row, "key", key);
            cJSON_AddStringToObject(row, "title", XuJStr(ca, "title"));
            cJSON_AddStringToObject(row, "a_status", sa);
            cJSON_AddStringToObject(row, "b_status", sb);
            cJSON_AddStringToObject(row, "a_summary", XuJStr(ca, "summary"));
            cJSON_AddStringToObject(row, "b_summary", summaryB);
            cJSON_AddBoolToObject(row, "changed", strcmp(sa, sb) != 0 ? 1 : 0);
            cJSON_AddItemToArray(rows, row);
        }
        cJSON_ArrayForEach(ca, checksB) {
            int found = 0;
            cJSON* da2;
            cJSON_ArrayForEach(da2, checksA) if (!strcmp(XuJStr(da2, "key"), XuJStr(ca, "key"))) { found = 1; break; }
            if (!found) {
                cJSON* row = cJSON_CreateObject();
                cJSON_AddStringToObject(row, "key", XuJStr(ca, "key"));
                cJSON_AddStringToObject(row, "title", XuJStr(ca, "title"));
                cJSON_AddStringToObject(row, "a_status", "missing");
                cJSON_AddStringToObject(row, "b_status", XuJStr(ca, "status"));
                cJSON_AddStringToObject(row, "a_summary", "方案A 未包含该检查项");
                cJSON_AddStringToObject(row, "b_summary", XuJStr(ca, "summary"));
                cJSON_AddBoolToObject(row, "changed", 1);
                cJSON_AddItemToArray(rows, row);
            }
        }
        caScore = atof(XuJStr(a, "consistency"));
        cbScore = atof(XuJStr(b, "consistency"));
        da = cbScore - caScore;
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        {
            cJSON* ja = cJSON_CreateObject();
            cJSON* jb = cJSON_CreateObject();
            cJSON_AddStringToObject(ja, "id", ra);
            cJSON_AddStringToObject(ja, "name", XuJStr(a, "name"));
            cJSON_AddStringToObject(ja, "hypothesis", XuJStr(a, "hypothesis"));
            cJSON_AddNumberToObject(ja, "consistency", caScore);
            cJSON_AddStringToObject(ja, "verdict", XuJStr(a, "verdict"));
            cJSON_AddStringToObject(ja, "created_at", XuJStr(a, "created_at"));
            cJSON_AddStringToObject(jb, "id", rb);
            cJSON_AddStringToObject(jb, "name", XuJStr(b, "name"));
            cJSON_AddStringToObject(jb, "hypothesis", XuJStr(b, "hypothesis"));
            cJSON_AddNumberToObject(jb, "consistency", cbScore);
            cJSON_AddStringToObject(jb, "verdict", XuJStr(b, "verdict"));
            cJSON_AddStringToObject(jb, "created_at", XuJStr(b, "created_at"));
            cJSON_AddItemToObject(o, "run_a", ja);
            cJSON_AddItemToObject(o, "run_b", jb);
        }
        cJSON_AddNumberToObject(o, "delta", floor(da * 10.0 + 0.5) / 10.0);
        cJSON_AddItemToObject(o, "rows", rows);
        cJSON_AddStringToObject(o, "conclusion", da > 5 ? "方案B 一致性更高" : (da < -5 ? "方案A 一致性更高" : "两方案一致性接近，建议结合补查项复核"));
        cJSON_Delete(checksA);
        cJSON_Delete(checksB);
        cJSON_Delete(a);
        cJSON_Delete(b);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.sandbox.export")) {
        const char* rid = XuJStr(args, "run_id");
        cJSON* row;
        char fn[128], stamp[32], at[32], absPath[512] = "", relPath[256] = "", hash[65] = "";
        time_t tt; struct tm tmv;
        XuBuf b;
        if (!rid[0]) rid = XuJStr(args, "id");
        if (!rid[0]) return XuFail("缺少 run_id");
        row = XuQ1("SELECT * FROM sandbox_runs WHERE id=?", rid, NULL, NULL);
        if (!row) return XuFail("推演记录不存在");
        NowStr(at, sizeof(at));
        tt = time(NULL); localtime_s(&tmv, &tt);
        strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
        snprintf(fn, sizeof(fn), "sandbox_%s.md", stamp);
        XuBufInit(&b);
        XuBufAddF(&b, "<!-- 假设沙盘推演导出 · %s · 生成 %s -->\n\n", rid, at);
        XuBufAdd(&b, XuJStr(row, "report_md"));
        Sha256Hex(b.p ? b.p : "", hash);
        XuWriteExport("sandbox", fn, b.p ? b.p : "", absPath, sizeof(absPath), relPath, sizeof(relPath));
        Audit(u, "SANDBOX_EXPORT", "case", XuJStr(row, "case_id"), fn);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "run_id", rid);
            cJSON_AddStringToObject(o, "format", "md");
            cJSON_AddStringToObject(o, "filename", fn);
            cJSON_AddStringToObject(o, "path", relPath);
            cJSON_AddStringToObject(o, "abs_path", absPath);
            cJSON_AddStringToObject(o, "sha256", hash);
            cJSON_AddStringToObject(o, "content", b.p ? b.p : "");
            XuBufFree(&b);
            cJSON_Delete(row);
            return XuPrint(o);
        }
    }
    return NULL;
}
