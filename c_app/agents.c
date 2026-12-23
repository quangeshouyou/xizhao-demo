#define _CRT_SECURE_NO_WARNINGS
#include "agents.h"
#include "db.h"
#include "kg.h"
#include "care_mem.h"
#include "cJSON.h"
#include "system_api.h"
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ===================== 通用工具 ===================== */

typedef struct {
    char* out;
    int cap;
    const char* task_id;
    const char* cid;      /* 解析后的案件 id，可为空串（全库） */
    int has_case;
    cJSON* findings;
    double conf;
    int sug_count;
} Actx;

static void AOut(Actx* a, const char* fmt, ...) {
    size_t n;
    int wrote;
    va_list ap;
    if (!a || !a->out || a->cap <= 0) return;
    n = strlen(a->out);
    if (n + 1 >= (size_t)a->cap) return;
    va_start(ap, fmt);
    wrote = _vsnprintf(a->out + n, (size_t)(a->cap - (int)n), fmt, ap);
    va_end(ap);
    a->out[a->cap - 1] = 0;
    /* 截断时回退不完整的 UTF-8 多字节尾字符 */
    if (wrote < 0 || n + (size_t)wrote >= (size_t)a->cap - 1) {
        size_t len = strlen(a->out);
        size_t i = len;
        int cont = 0;
        while (i > 0 && ((unsigned char)a->out[i - 1] & 0xC0) == 0x80) { i--; cont++; }
        if (i > 0) {
            unsigned char lead = (unsigned char)a->out[i - 1];
            int need = 1;
            if ((lead & 0x80) == 0) need = 1;
            else if ((lead & 0xE0) == 0xC0) need = 2;
            else if ((lead & 0xF0) == 0xE0) need = 3;
            else if ((lead & 0xF8) == 0xF0) need = 4;
            else need = 1;
            if (cont + 1 < need) a->out[i - 1] = 0;
        }
    }
}

static void AFind(Actx* a, const char* sev, const char* ref, const char* fmt, ...) {
    char buf[900];
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    if (a->findings) {
        cJSON* f = cJSON_CreateObject();
        if (f) {
            cJSON_AddStringToObject(f, "severity", sev ? sev : "info");
            if (ref && ref[0]) cJSON_AddStringToObject(f, "ref", ref);
            cJSON_AddStringToObject(f, "text", buf);
            cJSON_AddItemToArray(a->findings, f);
        }
    }
    AOut(a, "- [%s] %s\n", sev ? sev : "info", buf);
}

static void ASug(Actx* a, const char* type, cJSON* content, double conf) {
    char* js;
    char cf[24];
    char id[64];
    const char* ps[5];
    if (!a || !a->task_id || !a->task_id[0]) {
        if (content) cJSON_Delete(content);
        return;
    }
    js = content ? cJSON_PrintUnformatted(content) : _strdup("{}");
    if (content) cJSON_Delete(content);
    if (conf < 0) conf = 0;
    if (conf > 0.99) conf = 0.99;
    _snprintf(cf, sizeof(cf), "%.2f", conf);
    NewId("sug", id, sizeof(id));
    ps[0] = id; ps[1] = a->task_id; ps[2] = type; ps[3] = js ? js : "{}"; ps[4] = cf;
    DbRun("INSERT INTO agent_suggestions(id,task_id,type,content,confidence) VALUES(?,?,?,?,?)", ps, 5);
    free(js);
    a->sug_count++;
}

static double ConfClamp(double v) {
    if (v < 0.30) return 0.30;
    if (v > 0.98) return 0.98;
    return v;
}

static const char* Txt1(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static int DInt1(const char* sql, const char* p1) {
    const char* ps[1] = { p1 ? p1 : "" };
    return DbInt(sql, ps, 1);
}

static char* DStr1(const char* sql, const char* p1) {
    const char* ps[1] = { p1 ? p1 : "" };
    return DbScalar(sql, ps, 1);
}

static int HasTable(const char* t) {
    if (!g_db || !t) return 0;
    const char* ps[1] = { t };
    return DbInt("SELECT COUNT(*) FROM sqlite_master WHERE type='table' AND name=?", ps, 1) > 0;
}

/* UTF-8 安全截断：不切断多字节字符 */
static void ClipU8(const char* src, char* dst, int cap) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

static void AddCsv(char* buf, int cap, const char* s) {
    if (!s || !s[0] || !buf || cap <= 0) return;
    if (buf[0] && strlen(buf) + 2 < (size_t)cap) strncat(buf, ",", (size_t)cap - strlen(buf) - 1);
    if (strlen(buf) + strlen(s) < (size_t)cap) strncat(buf, s, (size_t)cap - strlen(buf) - 1);
}

typedef struct {
    char no[64], title[256], type[64], status[48], sev[32], owner[64];
    char summary[1024], created[32], occurred[32];
    int ok;
} CaseInfo;

static void LoadCaseInfo(const char* cid, CaseInfo* ci) {
    sqlite3_stmt* st = NULL;
    memset(ci, 0, sizeof(*ci));
    if (!cid || !cid[0] || !g_db) return;
    if (S.prepare_v2(g_db,
            "SELECT COALESCE(case_no,''),COALESCE(title,''),COALESCE(type,''),COALESCE(status,''),"
            "COALESCE(severity,''),COALESCE(owner,''),COALESCE(summary,''),"
            "COALESCE(created_at,''),COALESCE(occurred_at,'') FROM cases WHERE id=? LIMIT 1",
            -1, &st, NULL) != SQLITE_OK) return;
    S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
    if (S.step(st) == SQLITE_ROW) {
        ClipU8(Txt1(st, 0), ci->no, (int)sizeof(ci->no));
        ClipU8(Txt1(st, 1), ci->title, (int)sizeof(ci->title));
        ClipU8(Txt1(st, 2), ci->type, (int)sizeof(ci->type));
        ClipU8(Txt1(st, 3), ci->status, (int)sizeof(ci->status));
        ClipU8(Txt1(st, 4), ci->sev, (int)sizeof(ci->sev));
        ClipU8(Txt1(st, 5), ci->owner, (int)sizeof(ci->owner));
        ClipU8(Txt1(st, 6), ci->summary, (int)sizeof(ci->summary));
        ClipU8(Txt1(st, 7), ci->created, (int)sizeof(ci->created));
        ClipU8(Txt1(st, 8), ci->occurred, (int)sizeof(ci->occurred));
        ci->ok = 1;
    }
    S.finalize(st);
}

static int ResolveCid(const char* case_in, char* out, int cap) {
    char* id;
    out[0] = 0;
    if (!case_in || !case_in[0] || !g_db) return 0;
    id = DStr1("SELECT id FROM cases WHERE id=? LIMIT 1", case_in);
    if (id && id[0]) { ClipU8(id, out, cap); free(id); return 1; }
    free(id);
    id = DStr1("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1", case_in);
    if (id && id[0]) { ClipU8(id, out, cap); free(id); return 1; }
    free(id);
    return 0;
}

/* 上游 Agent 输出作为输入：提取命中本领域关键词的行，记入 findings 并返回命中数 */
static int UpstreamFocus(Actx* a, const char* input, const char* const* kws, int nk) {
    char tmp[2048];
    char first[220];
    char* ctx = NULL;
    char* line;
    int hit = 0;
    if (!input || !input[0]) return 0;
    ClipU8(input, tmp, (int)sizeof(tmp));
    first[0] = 0;
    line = strtok_s(tmp, "\r\n", &ctx);
    while (line) {
        for (int i = 0; i < nk; i++) {
            if (kws[i] && kws[i][0] && strstr(line, kws[i])) {
                hit++;
                if (!first[0]) ClipU8(line, first, (int)sizeof(first));
                break;
            }
        }
        line = strtok_s(NULL, "\r\n", &ctx);
    }
    if (hit > 0) AFind(a, "info", "UPSTREAM", "上游输入命中本领域 %d 条要点，例：%s", hit, first);
    return hit;
}

static const char* ChargeHint(const char* type) {
    if (!type) return "待人工确定罪名";
    if (strstr(type, "THEFT")) return "盗窃罪（刑法第264条）";
    if (strstr(type, "FRAUD")) return "诈骗罪（刑法第266条）";
    if (strstr(type, "ROBBERY")) return "抢劫罪（刑法第263条）";
    if (strstr(type, "ASSAULT")) return "故意伤害罪（刑法第234条）";
    if (strstr(type, "HOMICIDE")) return "故意杀人罪（刑法第232条）";
    if (strstr(type, "DRUG")) return "涉毒犯罪（刑法第347条等）";
    return "待人工确定罪名";
}

/* ===================== 1. 接处警 ===================== */
static int AgIntake(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "警情", "接警", "报案", "案发", "要素", "分级" };
    char text[4096];
    char type[32] = "OTHER", sev[32] = "NORMAL";
    const char* names[7] = { "时间", "地点", "人物", "经过", "手段工具", "财物损失", "后果" };
    int found[7] = { 0 };
    int fc = 0;
    char miss[160] = "";
    int dup = 0;
    char dupList[300] = "";
    int up;

    text[0] = 0;
    if (input && input[0]) ClipU8(input, text, 1600);
    if (ci->ok) {
        if (strlen(text) + 2 < sizeof(text)) { strcat(text, "\n"); strncat(text, ci->title, sizeof(text) - strlen(text) - 1); }
        if (strlen(text) + 2 < sizeof(text)) { strcat(text, "\n"); strncat(text, ci->summary, sizeof(text) - strlen(text) - 1); }
        if (HasTable("ingested_files")) {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT substr(COALESCE(extracted_text,''),1,1200) FROM ingested_files WHERE case_id=? AND COALESCE(extracted_text,'')<>'' ORDER BY created_at DESC LIMIT 2", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW && strlen(text) + 8 < sizeof(text)) {
                    strcat(text, "\n");
                    strncat(text, Txt1(st, 0), sizeof(text) - strlen(text) - 1);
                }
                S.finalize(st);
            }
        }
    }
    if (strstr(text, "盗") || strstr(text, "窃") || strstr(text, "偷")) strcpy(type, "THEFT");
    else if (strstr(text, "诈") || strstr(text, "骗")) strcpy(type, "FRAUD");
    else if (strstr(text, "抢")) strcpy(type, "ROBBERY");
    else if (strstr(text, "死亡") || strstr(text, "尸") || strstr(text, "杀")) strcpy(type, "HOMICIDE");
    else if (strstr(text, "伤") || strstr(text, "殴") || strstr(text, "打")) strcpy(type, "ASSAULT");
    else if (strstr(text, "毒")) strcpy(type, "DRUG");
    if (strstr(text, "死亡") || strstr(text, "枪") || strstr(text, "爆炸") || strstr(text, "绑架")) strcpy(sev, "CRITICAL");
    else if (strstr(text, "伤") || strstr(text, "抢") || strstr(text, "万")) strcpy(sev, "HIGH");

    found[0] = (strstr(text, "年") || strstr(text, "月") || strstr(text, "日") || strstr(text, "点") || strstr(text, "时") ||
                strstr(text, "凌晨") || strstr(text, "上午") || strstr(text, "下午") || strstr(text, "晚上") || strstr(text, "今天") || strstr(text, "昨天")) ? 1 : 0;
    found[1] = (strstr(text, "路") || strstr(text, "街") || strstr(text, "小区") || strstr(text, "村") || strstr(text, "室") ||
                strstr(text, "楼") || strstr(text, "门") || strstr(text, "广场") || strstr(text, "市场") || strstr(text, "店") || strstr(text, "公司")) ? 1 : 0;
    found[2] = (strstr(text, "嫌疑人") || strstr(text, "被害人") || strstr(text, "报警人") || strstr(text, "事主") || strstr(text, "群众") || strstr(text, "男") || strstr(text, "女")) ? 1 : 0;
    found[3] = (strstr(text, "报称") || strstr(text, "称") || strstr(text, "发现") || strstr(text, "发生") || strstr(text, "报警") || strstr(text, "报案") || strstr(text, "被盗") || strstr(text, "被骗")) ? 1 : 0;
    found[4] = (strstr(text, "刀") || strstr(text, "棍") || strstr(text, "锤") || strstr(text, "枪") || strstr(text, "撬") || strstr(text, "砸") || strstr(text, "翻窗") || strstr(text, "网络") || strstr(text, "电话") || strstr(text, "微信")) ? 1 : 0;
    found[5] = (strstr(text, "元") || strstr(text, "万") || strstr(text, "现金") || strstr(text, "手机") || strstr(text, "首饰") || strstr(text, "财物") || strstr(text, "损失") || strstr(text, "价值")) ? 1 : 0;
    found[6] = (strstr(text, "死亡") || strstr(text, "受伤") || strstr(text, "轻伤") || strstr(text, "重伤") || strstr(text, "昏迷") || strstr(text, "逃跑") || strstr(text, "逃离") || strstr(text, "被抢")) ? 1 : 0;
    for (int i = 0; i < 7; i++) {
        if (found[i]) fc++;
        else AddCsv(miss, (int)sizeof(miss), names[i]);
    }

    if (ci->ok && ci->type[0] && ci->created[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT case_no,title FROM cases WHERE id<>? AND type=? AND "
                "ABS(julianday(created_at)-julianday(?))<=3 ORDER BY created_at DESC LIMIT 5",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, ci->type, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 3, ci->created, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[96];
                _snprintf(item, sizeof(item), "%s(%s)", Txt1(st, 0), Txt1(st, 1));
                item[sizeof(item) - 1] = 0;
                AddCsv(dupList, (int)sizeof(dupList), item);
                dup++;
            }
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "事件类型：%s · 建议等级：%s\n", type, sev);
    AOut(a, "七何要素：%d/7，缺失：%s\n", fc, miss[0] ? miss : "无");
    if (ci->ok) AOut(a, "串并初筛：同类型 3 日内案件 %d 起%s\n", dup, dup > 0 ? "：" : "");
    if (dupList[0]) AOut(a, "  %s\n", dupList);
    if (up) AOut(a, "已结合上游输入 %d 条要点。\n", up);

    if (fc < 4) AFind(a, "medium", "INTAKE", "警情要素仅 %d/7，缺少：%s", fc, miss[0] ? miss : "无");
    else AFind(a, "info", "INTAKE", "警情要素较完整（%d/7）", fc);
    if (dup > 0) AFind(a, "medium", "CASE", "发现 %d 起同类型 3 日内案件，需人工核实是否重复警情：%s", dup, dupList);
    if (strcmp(sev, "CRITICAL") == 0) AFind(a, "high", "INTAKE", "文本命中死亡/枪/爆炸/绑架等高危关键词，建议按重大警情处置");

    a->conf = ConfClamp(0.42 + fc * 0.05 + (dup > 0 ? 0.04 : 0.0) + (ci->ok ? 0.04 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* missArr = cJSON_CreateArray();
        for (int i = 0; i < 7; i++) if (!found[i]) cJSON_AddItemToArray(missArr, cJSON_CreateString(names[i]));
        cJSON_AddStringToObject(c, "eventType", type);
        cJSON_AddStringToObject(c, "severity", sev);
        cJSON_AddNumberToObject(c, "elementsFound", fc);
        cJSON_AddNumberToObject(c, "elementsTotal", 7);
        cJSON_AddItemToObject(c, "missingElements", missArr);
        cJSON_AddStringToObject(c, "duplicateCandidates", dupList);
        ASug(a, "POLICE_CALL_STRUCTURED", c, a->conf);
    }
    {
        cJSON* c = cJSON_CreateObject();
        cJSON* ch = cJSON_CreateArray();
        cJSON_AddItemToArray(ch, cJSON_CreateString(ChargeHint(type)));
        cJSON_AddItemToObject(c, "charges", ch);
        cJSON_AddStringToObject(c, "note", "定性必须人工确认");
        cJSON_AddNumberToObject(c, "elementsFound", fc);
        ASug(a, "CLASSIFICATION_CANDIDATE", c, ConfClamp(a->conf - 0.10));
    }
    return 1;
}

/* ===================== 2. 受立案 ===================== */
static int AgFiling(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "立案", "受案", "不立案", "罪名", "管辖" };
    int ev = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=?", a->cid);
    int evHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')<>''", a->cid);
    int docs = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=?", a->cid);
    int acceptedDocs = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND type LIKE '%受案%'", a->cid);
    int filingDec = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND (type LIKE '%立案决定%' OR type='FILING_DECISION' OR type LIKE '%不予立案%')", a->cid);
    int persons = DInt1("SELECT COUNT(*) FROM case_persons WHERE case_id=?", a->cid);
    int overdueDl = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int openDl = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", a->cid);
    double hours = 0;
    int up;
    char missing[200] = "";

    if (ci->ok && ci->created[0]) {
        char* hs = DStr1("SELECT CAST((julianday('now','localtime')-julianday(?))*24 AS REAL)", ci->created);
        if (hs) { hours = atof(hs); free(hs); }
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "立案审查：状态=%s · 受案已 %.1f 小时\n", ci->ok ? ci->status : "?", hours);
    AOut(a, "证据 %d 项（有哈希 %d）· 文书 %d 份（受案表 %d / 立案类 %d）· 人员 %d · 未结期限 %d（超期 %d）\n",
         ev, evHash, docs, acceptedDocs, filingDec, persons, openDl, overdueDl);
    if (filingDec == 0) AddCsv(missing, (int)sizeof(missing), "立案/不予立案决定书");
    if (acceptedDocs == 0) AddCsv(missing, (int)sizeof(missing), "受案登记表");
    if (ev == 0) AddCsv(missing, (int)sizeof(missing), "证据材料");
    if (persons == 0) AddCsv(missing, (int)sizeof(missing), "涉案人员");
    AOut(a, "候选罪名：%s（须人工确认）；缺失：%s\n", ChargeHint(ci->ok ? ci->type : ""), missing[0] ? missing : "无");
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (ci->ok && strcmp(ci->status, "ACCEPTED") == 0 && hours > 24.0)
        AFind(a, "high", a->cid, "受案已 %.1f 小时仍未立案，超过 24 小时立案审查时限", hours);
    if (filingDec == 0) AFind(a, "high", "documents", "缺少立案决定书/不予立案决定书（仅有受案类文书 %d 份）", acceptedDocs);
    if (acceptedDocs == 0) AFind(a, "medium", "documents", "缺少受案登记表（文书总数 %d）", docs);
    if (ev == 0) AFind(a, "high", "evidence", "案件尚无证据登记，不符合立案证明要求");
    else if (evHash < ev) AFind(a, "medium", "evidence", "%d/%d 项证据缺少哈希", ev - evHash, ev);
    if (persons == 0) AFind(a, "low", "case_persons", "尚未关联涉案人员");
    if (overdueDl > 0) AFind(a, "high", "deadlines", "%d 项期限已超期（未结 %d 项），立案流转需先处置", overdueDl, openDl);
    if (ci->ok && strcmp(ci->status, "ACCEPTED") == 0 && hours > 12.0 && hours <= 24.0)
        AFind(a, "medium", a->cid, "受案 %.1f 小时尚未立案，临近 24 小时审查时限", hours);

    a->conf = ConfClamp(0.48 + (ev > 0 ? 0.08 : 0.0) + (docs > 0 ? 0.06 : 0.0) + (filingDec > 0 ? 0.08 : 0.0) + (ci->ok ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* missArr = cJSON_CreateArray();
        if (filingDec == 0) cJSON_AddItemToArray(missArr, cJSON_CreateString("立案/不予立案决定书"));
        if (acceptedDocs == 0) cJSON_AddItemToArray(missArr, cJSON_CreateString("受案登记表"));
        if (ev == 0) cJSON_AddItemToArray(missArr, cJSON_CreateString("证据材料"));
        if (persons == 0) cJSON_AddItemToArray(missArr, cJSON_CreateString("涉案人员"));
        cJSON_AddStringToObject(c, "caseStatus", ci->ok ? ci->status : "");
        cJSON_AddStringToObject(c, "candidateCharge", ChargeHint(ci->ok ? ci->type : ""));
        cJSON_AddNumberToObject(c, "evidenceCount", ev);
        cJSON_AddNumberToObject(c, "hashedEvidence", evHash);
        cJSON_AddNumberToObject(c, "documentCount", docs);
        cJSON_AddNumberToObject(c, "acceptedDocs", acceptedDocs);
        cJSON_AddNumberToObject(c, "filingDocs", filingDec);
        cJSON_AddNumberToObject(c, "persons", persons);
        cJSON_AddNumberToObject(c, "elapsedHours", hours);
        cJSON_AddNumberToObject(c, "overdueDeadlines", overdueDl);
        cJSON_AddItemToObject(c, "missing", missArr);
        ASug(a, "FILING_REVIEW", c, a->conf);
    }
    return 1;
}

/* ===================== 3. 情报 ===================== */
static int AgIntelligence(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "串并", "关系", "轨迹", "同案", "关联", "线索" };
    int pn = 0, noRole = 0;
    char plist[300] = "";
    int shared = 0;
    char sharedList[260] = "";
    int same = 0;
    char sameList[300] = "";
    int clueFiles = 0, phoneHits = 0, acctHits = 0;
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(p.name,''),COALESCE(cp.role,'') FROM case_persons cp "
                "LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? ORDER BY cp.rowid LIMIT 20",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[72];
                if (!Txt1(st, 0)[0]) continue;
                pn++;
                if (!Txt1(st, 1)[0]) noRole++;
                _snprintf(item, sizeof(item), "%s/%s", Txt1(st, 0), Txt1(st, 1)[0] ? Txt1(st, 1) : "未标注");
                item[sizeof(item) - 1] = 0;
                AddCsv(plist, (int)sizeof(plist), item);
            }
            S.finalize(st);
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(p.name,''),COUNT(DISTINCT cp.case_id) FROM case_persons cp "
                "JOIN persons p ON p.id=cp.person_id WHERE cp.person_id IN "
                "(SELECT person_id FROM case_persons WHERE case_id=?) GROUP BY p.id "
                "HAVING COUNT(DISTINCT cp.case_id)>1 LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[80];
                _snprintf(item, sizeof(item), "%s(%d案)", Txt1(st, 0), S.column_int(st, 1));
                item[sizeof(item) - 1] = 0;
                AddCsv(sharedList, (int)sizeof(sharedList), item);
                shared++;
            }
            S.finalize(st);
        }
    }
    if (ci->ok && ci->type[0]) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT case_no,title,COALESCE(created_at,'') FROM cases WHERE type=? AND id<>? ORDER BY created_at DESC LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, ci->type, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[96];
                _snprintf(item, sizeof(item), "%s(%s)", Txt1(st, 0), Txt1(st, 1));
                item[sizeof(item) - 1] = 0;
                AddCsv(sameList, (int)sizeof(sameList), item);
                same++;
            }
            S.finalize(st);
        }
    }
    if (HasTable("ingested_files")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(extracted_text,'') FROM ingested_files WHERE case_id=? AND COALESCE(extracted_text,'')<>'' ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* t = Txt1(st, 0);
                int run = 0;
                if (strstr(t, "微信") || strstr(t, "QQ") || strstr(t, "账号") || strstr(t, "银行卡") || strstr(t, "电话")) clueFiles++;
                for (const char* p = t; ; p++) {
                    if (*p >= '0' && *p <= '9') run++;
                    else {
                        if (run == 11) phoneHits++;
                        else if (run >= 16 && run <= 19) acctHits++;
                        run = 0;
                        if (!*p) break;
                    }
                }
            }
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "涉案人员：%d 名%s%s\n", pn, pn ? "：" : "", plist);
    if (noRole > 0) AOut(a, "其中 %d 名未标注角色\n", noRole);
    AOut(a, "跨案关联人员：%d%s%s\n", shared, shared ? "：" : "", sharedList);
    if (ci->ok) AOut(a, "同类型案件：%d 起%s%s\n", same, same ? "：" : "", sameList);
    AOut(a, "材料线索提取：含账号/通讯关键词文件 %d 份，11位号码 %d 个，16-19位账号 %d 个\n", clueFiles, phoneHits, acctHits);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (pn == 0) AFind(a, "high", "case_persons", "案件未关联任何人员，关系网络无从建立");
    if (noRole > 0) AFind(a, "low", "case_persons", "%d 名涉案人员缺少角色标注", noRole);
    if (shared > 0) AFind(a, "medium", "persons", "发现 %d 名跨案人员可作串并线索：%s", shared, sharedList);
    if (same > 0) AFind(a, "info", "cases", "同类型案件 %d 起：%s（串并需人工核实）", same, sameList);
    if (phoneHits + acctHits > 0) AFind(a, "medium", "ingested_files", "从入库材料中提取到号码 %d 个/账号 %d 个，可扩线核查", phoneHits, acctHits);

    a->conf = ConfClamp(0.42 + (pn > 0 ? 0.10 : 0.0) + shared * 0.05 + same * 0.02 + clueFiles * 0.03 + (phoneHits + acctHits > 0 ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* sh = cJSON_CreateArray();
        {
            char tmp[260]; ClipU8(sharedList, tmp, sizeof(tmp));
            if (tmp[0]) cJSON_AddItemToArray(sh, cJSON_CreateString(tmp));
        }
        cJSON* stArr = cJSON_CreateArray();
        cJSON_AddNumberToObject(c, "persons", pn);
        cJSON_AddNumberToObject(c, "missingRole", noRole);
        cJSON_AddNumberToObject(c, "sameTypeCases", same);
        cJSON_AddItemToObject(c, "sharedPersons", sh);
        cJSON_AddStringToObject(c, "sameTypeList", sameList);
        cJSON_AddItemToArray(stArr, cJSON_CreateString(sameList[0] ? sameList : ""));
        cJSON_AddNumberToObject(c, "phoneHits", phoneHits);
        cJSON_AddNumberToObject(c, "accountHits", acctHits);
        cJSON_AddNumberToObject(c, "clueFiles", clueFiles);
        ASug(a, "RELATION_SUMMARY", c, a->conf);
    }
    return 1;
}

/* ===================== 4. 画像 ===================== */
static int AgPortrait(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "画像", "特征", "体貌", "身高", "年龄", "性别" };
    char desc[1200];
    int fc = 0;
    char feats[200] = "";
    const char* candNames[5]; int candScore[5]; char candReason[5][96]; int candN = 0;
    int up;

    ClipU8(input && input[0] ? input : (ci->ok ? ci->summary : ""), desc, (int)sizeof(desc));
    if (strstr(desc, "男") || strstr(desc, "女")) { fc++; AddCsv(feats, sizeof(feats), "性别"); }
    if (strstr(desc, "岁")) { fc++; AddCsv(feats, sizeof(feats), "年龄"); }
    if (strstr(desc, "身高") || strstr(desc, "厘米") || strstr(desc, "cm") || strstr(desc, "CM")) { fc++; AddCsv(feats, sizeof(feats), "身高"); }
    if (strstr(desc, "体形") || strstr(desc, "体型") || strstr(desc, "胖") || strstr(desc, "瘦") || strstr(desc, "魁梧")) { fc++; AddCsv(feats, sizeof(feats), "体貌"); }
    if (strstr(desc, "纹身") || strstr(desc, "疤痕") || strstr(desc, "疤") || strstr(desc, "眼镜") || strstr(desc, "胡子") || strstr(desc, "短发") || strstr(desc, "长发")) { fc++; AddCsv(feats, sizeof(feats), "特殊标记"); }
    if (strstr(desc, "口音") || strstr(desc, "方言") || strstr(desc, "普通话")) { fc++; AddCsv(feats, sizeof(feats), "口音"); }
    up = UpstreamFocus(a, input, kws, 6);

    if (HasTable("persons")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,name,COALESCE(gender,''),COALESCE(tags,'') FROM persons ORDER BY created_at DESC LIMIT 300", -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW && candN < 5) {
                const char* name = Txt1(st, 1);
                const char* gender = Txt1(st, 2);
                const char* tags = Txt1(st, 3);
                int score = 0;
                char reason[96] = "";
                if (desc[0] && name[0] && strstr(desc, name)) { score += 3; AddCsv(reason, sizeof(reason), "姓名一致"); }
                if (gender[0] && ((strstr(gender, "男") && strstr(desc, "男")) || (strstr(gender, "女") && strstr(desc, "女")))) {
                    score += 1; AddCsv(reason, sizeof(reason), "性别一致");
                }
                if (tags[0] && desc[0]) {
                    char tb[256]; char* ctx = NULL; char* tok;
                    ClipU8(tags, tb, sizeof(tb));
                    tok = strtok_s(tb, ",，、;； ", &ctx);
                    while (tok) {
                        if (strlen(tok) >= 2 && strstr(desc, tok)) { score += 2; AddCsv(reason, sizeof(reason), tok); break; }
                        tok = strtok_s(NULL, ",，、;； ", &ctx);
                    }
                }
                if (score > 0) {
                    candNames[candN] = _strdup(name);
                    candScore[candN] = score;
                    _snprintf(candReason[candN], sizeof(candReason[candN]), "%s", reason);
                    candN++;
                }
            }
            S.finalize(st);
        }
    }
    for (int i = 0; i < candN; i++) {
        AOut(a, "候选 %d：%s（匹配分 %d，依据：%s）\n", i + 1, candNames[i] ? candNames[i] : "", candScore[i], candReason[i]);
    }

    AOut(a, "输入描述：%s\n", desc[0] ? desc : "（无）");
    AOut(a, "可提取特征槽位 %d/6：%s\n", fc, feats[0] ? feats : "无");
    AOut(a, "人员库候选：%d 名（仅供线索比对，不作同一性认定）\n", candN);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (fc == 0) AFind(a, "medium", "portrait", "描述中未提取到结构化体貌特征，需人工补充");
    if (candN > 0) AFind(a, "info", "persons", "按特征匹配到 %d 名人员库候选，须人工核验", candN);
    if (candN == 0) AFind(a, "low", "persons", "人员库未产生候选匹配（人员库总数与特征匹配均真实查询）");

    a->conf = ConfClamp(0.38 + fc * 0.07 + (candN > 0 ? 0.12 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* carr = cJSON_CreateArray();
        for (int i = 0; i < candN; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", candNames[i] ? candNames[i] : "");
            cJSON_AddNumberToObject(o, "score", candScore[i]);
            cJSON_AddStringToObject(o, "reason", candReason[i]);
            cJSON_AddItemToArray(carr, o);
        }
        cJSON_AddStringToObject(c, "features", feats);
        cJSON_AddNumberToObject(c, "featureCount", fc);
        cJSON_AddItemToObject(c, "candidates", carr);
        cJSON_AddStringToObject(c, "note", "候选不代表同一性认定");
        cJSON_AddStringToObject(c, "inputExcerpt", desc);
        ASug(a, "PORTRAIT_FEATURES", c, a->conf);
    }
    for (int i = 0; i < candN; i++) free((void*)candNames[i]);
    return 1;
}

/* ===================== 5. 现场勘查 ===================== */
static int KindPresent(char kinds[][24], int nk, const char* const* want, int nw) {
    for (int i = 0; i < nk; i++)
        for (int j = 0; j < nw; j++)
            if (_stricmp(kinds[i], want[j]) == 0) return 1;
    return 0;
}

static int AgScene(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "现场", "标注", "勘查", "物证", "清单", "痕迹" };
    char kinds[16][24]; int nk = 0;
    int annN = 0, unplaced = 0, noEv = 0, noMedia = 0;
    char unplacedEx[200] = "";
    char kindCsv[200] = "";
    const char* missingChk[8]; int nmiss = 0;
    int evTotal = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=?", a->cid);
    int evNoHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int evNoCustody = DInt1("SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", a->cid);
    int models = 0;
    int up;

    if (HasTable("scene_annotations")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(kind,''),COALESCE(label,''),COALESCE(status,''),COALESCE(evidence_id,''),COALESCE(media_url,'') "
                "FROM scene_annotations WHERE (?1='' OR case_id=?1) ORDER BY created_at DESC LIMIT 500", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* kind = Txt1(st, 1);
                const char* label = Txt1(st, 2);
                const char* status = Txt1(st, 3);
                annN++;
                if (!kind[0]) kind = "other";
                {
                    int found = 0;
                    for (int i = 0; i < nk; i++) if (_stricmp(kinds[i], kind) == 0) { found = 1; break; }
                    if (!found && nk < 16) { ClipU8(kind, kinds[nk], 24); AddCsv(kindCsv, sizeof(kindCsv), kind); nk++; }
                }
                if (_stricmp(status, "placed") != 0 && _stricmp(status, "confirmed") != 0 && _stricmp(status, "verified") != 0 && status[0] && _stricmp(status, "reviewed") != 0) {
                    unplaced++;
                    if (!unplacedEx[0]) _snprintf(unplacedEx, sizeof(unplacedEx), "id=%s label=%s status=%s", Txt1(st, 0), label, status);
                } else if (!status[0]) {
                    unplaced++;
                    if (!unplacedEx[0]) _snprintf(unplacedEx, sizeof(unplacedEx), "id=%s label=%s status=空", Txt1(st, 0), label);
                }
                if (!Txt1(st, 4)[0]) noEv++;
                if (!Txt1(st, 5)[0]) noMedia++;
            }
            S.finalize(st);
        }
    }
    if (HasTable("scene_models")) models = DInt1("SELECT COUNT(*) FROM scene_models WHERE case_id=?", a->cid);

    {
        static const char* c1[] = { "photo", "video", "measurement", "reconstruction" };
        static const char* c2[] = { "evidence", "tool", "trace", "body", "blood", "dna", "fingerprint", "footprint", "weapon" };
        static const char* c3[] = { "trajectory", "vehicle", "measurement" };
        static const char* c4[] = { "trace", "fingerprint", "footprint", "dna", "blood" };
        static const char* c5[] = { "phone", "computer", "sensor" };
        static const char* c6[] = { "blood", "dna" };
        static const char* c7[] = { "video", "camera" };
        static const char* c8[] = { "money", "drug", "document", "weapon" };
        if (!KindPresent(kinds, nk, c1, 4)) missingChk[nmiss++] = "方位/概貌";
        if (!KindPresent(kinds, nk, c2, 9)) missingChk[nmiss++] = "重点部位/物证";
        if (!KindPresent(kinds, nk, c3, 3)) missingChk[nmiss++] = "出入口/轨迹";
        if (!KindPresent(kinds, nk, c4, 5)) missingChk[nmiss++] = "痕迹";
        if (!KindPresent(kinds, nk, c5, 3)) missingChk[nmiss++] = "电子设备";
        if (!KindPresent(kinds, nk, c6, 2)) missingChk[nmiss++] = "生物检材";
        if (!KindPresent(kinds, nk, c7, 2)) missingChk[nmiss++] = "视频监控";
        if (!KindPresent(kinds, nk, c8, 4)) missingChk[nmiss++] = "涉案财物";
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "现场标注 %d 项，类型 %d 种：%s\n", annN, nk, kindCsv[0] ? kindCsv : "无");
    AOut(a, "未落位 %d · 未关联证据 %d · 缺媒体 %d · 现场模型 %d 个\n", unplaced, noEv, noMedia, models);
    AOut(a, "证据 %d 项（缺哈希 %d，缺保管链 %d）\n", evTotal, evNoHash, evNoCustody);
    AOut(a, "勘查清单缺口：");
    if (nmiss == 0) AOut(a, "无\n");
    else {
        for (int i = 0; i < nmiss; i++) AOut(a, "%s%s", i ? "、" : "", missingChk[i]);
        AOut(a, "\n");
    }
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (annN == 0) AFind(a, "high", "scene_annotations", "本案现场标注为 0，尚未建立现场对象档案");
    if (unplaced > 0) AFind(a, "medium", "scene_annotations", "%d 项标注未落位/未确认：%s", unplaced, unplacedEx);
    if (noEv > 0) AFind(a, "low", "scene_annotations", "%d 项标注未关联证据记录", noEv);
    if (noMedia > 0) AFind(a, "low", "scene_annotations", "%d 项标注缺少媒体文件 URL", noMedia);
    if (nmiss > 0) AFind(a, "medium", "checklist", "现场勘查清单缺少 %d 类：%s", nmiss, missingChk[0]);
    if (evNoHash > 0) AFind(a, "high", "evidence", "%d 项物证缺少哈希", evNoHash);
    if (evNoCustody > 0) AFind(a, "medium", "evidence", "%d 项物证缺少保管链流转记录", evNoCustody);
    if (models == 0) AFind(a, "low", "scene_models", "尚无现场 3D 模型记录");

    a->conf = ConfClamp(0.42 + (annN > 0 ? 0.10 : 0.0) + nk * 0.03 + (models > 0 ? 0.06 : 0.0) + (evTotal > 0 ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* mc = cJSON_CreateArray();
        for (int i = 0; i < nmiss; i++) cJSON_AddItemToArray(mc, cJSON_CreateString(missingChk[i]));
        cJSON_AddNumberToObject(c, "annotations", annN);
        cJSON_AddNumberToObject(c, "kindCount", nk);
        cJSON_AddStringToObject(c, "kinds", kindCsv);
        cJSON_AddNumberToObject(c, "unplaced", unplaced);
        cJSON_AddNumberToObject(c, "noEvidence", noEv);
        cJSON_AddNumberToObject(c, "noMedia", noMedia);
        cJSON_AddNumberToObject(c, "models", models);
        cJSON_AddNumberToObject(c, "evidenceTotal", evTotal);
        cJSON_AddNumberToObject(c, "evidenceNoHash", evNoHash);
        cJSON_AddNumberToObject(c, "evidenceNoCustody", evNoCustody);
        cJSON_AddItemToObject(c, "missingChecklist", mc);
        ASug(a, "SCENE_CHECKLIST", c, a->conf);
    }
    return 1;
}

/* ===================== 6. 三维重建 ===================== */
static int AgReconstruction(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "重建", "3DGS", "PLY", "模型", "三维" };
    int jobs = 0, pending = 0, failed = 0, succ = 0;
    char jlist[260] = "";
    int ev3d = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (type LIKE '%三维%' OR code LIKE '3DGS-%')", a->cid);
    int models = 0, realModels = 0;
    int plyFiles = 0;
    int up;

    if (HasTable("recon_jobs")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(status,'') FROM recon_jobs WHERE (?1='' OR case_id=?1) ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* status = Txt1(st, 1);
                char item[72];
                jobs++;
                if (_stricmp(status, "succeeded") == 0) succ++;
                else if (_stricmp(status, "failed") == 0) failed++;
                else pending++;
                _snprintf(item, sizeof(item), "%s:%s", Txt1(st, 0), status);
                item[sizeof(item) - 1] = 0;
                AddCsv(jlist, (int)sizeof(jlist), item);
            }
            S.finalize(st);
        }
    }
    if (HasTable("scene_models")) {
        models = DInt1("SELECT COUNT(*) FROM scene_models WHERE case_id=?", a->cid);
        realModels = DInt1("SELECT COUNT(*) FROM scene_models WHERE case_id=? AND COALESCE(real_length,0)>0 AND COALESCE(real_width,0)>0", a->cid);
    }
    if (HasTable("ingested_files")) {
        plyFiles = DInt1("SELECT COUNT(*) FROM ingested_files WHERE case_id=? AND (COALESCE(mime,'') LIKE '%ply%' OR name LIKE '%.ply' OR kind LIKE '%model%' OR kind LIKE '%3d%')", a->cid);
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "重建任务 %d 个（成功 %d / 进行中 %d / 失败 %d）%s%s\n", jobs, succ, pending, failed, jlist[0] ? "：" : "", jlist);
    AOut(a, "三维证据 %d 项 · 现场模型 %d 个（含真实尺寸 %d）· PLY/模型文件 %d 份\n", ev3d, models, realModels, plyFiles);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (pending > 0) AFind(a, "medium", "recon_jobs", "%d 个重建任务仍在进行，进度以服务端真实状态为准，不得伪造完成", pending);
    if (failed > 0) AFind(a, "high", "recon_jobs", "%d 个重建任务失败，需检查采集图片/服务配置", failed);
    if (succ > 0 && ev3d == 0) AFind(a, "high", "recon_jobs", "%d 个重建任务已完成但尚未归档为证据（请调用 recon.attach）", succ);
    if (jobs == 0) {
        if (plyFiles > 0) AFind(a, "low", "recon_jobs", "存在 %d 份 PLY/模型文件但无重建任务记录", plyFiles);
        else AFind(a, "medium", "recon_jobs", "尚无 3DGS 重建任务：需在支持 SpatialReconKit 的设备端采集并回传");
    }
    if (models == 0) AFind(a, "low", "scene_models", "尚无现场 3D 模型记录（scene_models）");
    else if (realModels < models) AFind(a, "low", "scene_models", "%d/%d 个模型缺少真实尺寸标定", models - realModels, models);

    a->conf = ConfClamp(0.48 + (jobs > 0 ? 0.12 : 0.0) + (succ > 0 ? 0.08 : 0.0) + models * 0.04 + (plyFiles > 0 ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "jobs", jobs);
        cJSON_AddNumberToObject(c, "succeeded", succ);
        cJSON_AddNumberToObject(c, "pending", pending);
        cJSON_AddNumberToObject(c, "failed", failed);
        cJSON_AddNumberToObject(c, "evidence3d", ev3d);
        cJSON_AddNumberToObject(c, "models", models);
        cJSON_AddNumberToObject(c, "realSizedModels", realModels);
        cJSON_AddNumberToObject(c, "plyFiles", plyFiles);
        cJSON_AddStringToObject(c, "jobIds", jlist);
        cJSON_AddStringToObject(c, "engine", "SpatialRecon");
        cJSON_AddStringToObject(c, "status", jobs == 0 ? "REQUIRES_DEVICE" : "TRACKED");
        ASug(a, jobs == 0 ? "RECONSTRUCTION_REQUIRED" : "RECONSTRUCTION_STATUS", c, a->conf);
    }
    return 1;
}

/* ===================== 7. 视频侦查 ===================== */
static int AgVideo(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "视频", "监控", "录像", "轨迹", "比对" };
    int vTotal = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (UPPER(COALESCE(type,'')) LIKE '%VIDEO%' OR type LIKE '%视频%' OR type LIKE '%监控%' OR type LIKE '%录像%')", a->cid);
    int vNoHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (UPPER(COALESCE(type,'')) LIKE '%VIDEO%' OR type LIKE '%视频%' OR type LIKE '%监控%' OR type LIKE '%录像%') AND COALESCE(hash,'')=''", a->cid);
    int vNoDesc = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND (UPPER(COALESCE(type,'')) LIKE '%VIDEO%' OR type LIKE '%视频%' OR type LIKE '%监控%' OR type LIKE '%录像%') AND COALESCE(description,'')=''", a->cid);
    char vcodes[260] = "";
    int vf = 0;
    char vfnames[220] = "";
    int camAnn = 0, camNoMedia = 0;
    int clueFiles = 0;
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT code,COALESCE(status,'') FROM evidence WHERE case_id=? AND (UPPER(COALESCE(type,'')) LIKE '%VIDEO%' OR type LIKE '%视频%' OR type LIKE '%监控%' OR type LIKE '%录像%') ORDER BY collected_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[64];
                _snprintf(item, sizeof(item), "%s(%s)", Txt1(st, 0), Txt1(st, 1));
                item[sizeof(item) - 1] = 0;
                AddCsv(vcodes, (int)sizeof(vcodes), item);
            }
            S.finalize(st);
        }
    }
    if (HasTable("ingested_files")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT name,COALESCE(extracted_text,'') FROM ingested_files WHERE case_id=? AND "
                "(COALESCE(mime,'') LIKE 'video/%' OR name LIKE '%.mp4' OR name LIKE '%.mov' OR name LIKE '%.avi' OR name LIKE '%.mkv' OR kind LIKE '%video%' OR kind LIKE '%视频%') ORDER BY created_at DESC LIMIT 10",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                vf++;
                if (vf <= 3) AddCsv(vfnames, (int)sizeof(vfnames), Txt1(st, 0));
                if (strstr(Txt1(st, 1), "车牌") || strstr(Txt1(st, 1), "监控") || strstr(Txt1(st, 1), "人脸") || strstr(Txt1(st, 1), "时间")) clueFiles++;
            }
            S.finalize(st);
        }
    }
    if (HasTable("scene_annotations")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(media_url,''),COALESCE(observed_at,'') FROM scene_annotations WHERE case_id=? AND LOWER(COALESCE(kind,'')) IN ('video','camera') LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                camAnn++;
                if (!Txt1(st, 0)[0]) camNoMedia++;
            }
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "视频类证据 %d 项（缺哈希 %d / 缺描述 %d）%s%s\n", vTotal, vNoHash, vNoDesc, vcodes[0] ? "：" : "", vcodes);
    AOut(a, "入库视频文件 %d 份%s%s；含检索线索文件 %d 份\n", vf, vfnames[0] ? "：" : "", vfnames, clueFiles);
    AOut(a, "监控/视频标注 %d 项（缺媒体 %d）\n", camAnn, camNoMedia);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (vTotal == 0 && vf == 0) AFind(a, "medium", "evidence", "本案未登记视频类证据或视频文件");
    if (vNoHash > 0) AFind(a, "high", "evidence", "%d 项视频证据缺少哈希", vNoHash);
    if (vNoDesc > 0) AFind(a, "low", "evidence", "%d 项视频证据缺少描述信息", vNoDesc);
    if (camAnn > 0 && camNoMedia > 0) AFind(a, "medium", "scene_annotations", "%d 个监控/视频标注缺少媒体 URL", camNoMedia);
    if (clueFiles > 0) AFind(a, "info", "ingested_files", "%d 份文件正文含车牌/监控/人脸/时间等检索线索", clueFiles);

    a->conf = ConfClamp(0.40 + (vTotal > 0 ? 0.12 : 0.0) + vf * 0.05 + camAnn * 0.03 + clueFiles * 0.03 + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "videoEvidence", vTotal);
        cJSON_AddStringToObject(c, "codes", vcodes);
        cJSON_AddNumberToObject(c, "noHash", vNoHash);
        cJSON_AddNumberToObject(c, "noDescription", vNoDesc);
        cJSON_AddNumberToObject(c, "videoFiles", vf);
        cJSON_AddNumberToObject(c, "cameraAnnotations", camAnn);
        cJSON_AddNumberToObject(c, "cameraNoMedia", camNoMedia);
        cJSON_AddNumberToObject(c, "clueFiles", clueFiles);
        cJSON_AddStringToObject(c, "note", "ReID/人脸比对需接入视频解析服务，当前为真实检索统计");
        ASug(a, "VIDEO_SUMMARY", c, a->conf);
    }
    return 1;
}

/* ===================== 8. 电子数据 ===================== */
static int AgCyber(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "电子", "手机", "数据", "哈希", "检查笔录" };
    const char* cond = "(type LIKE '%电子%' OR type LIKE '%手机%' OR type LIKE '%电脑%' OR type LIKE '%计算机%' OR type LIKE '%数据%' OR type LIKE '%通讯%')";
    char sql[512];
    int eTotal, noHash, noCustody, openEv, ingested = 0, extractedChars = 0, devFiles = 0;
    char noHashCodes[200] = "", openCodes[180] = "";
    int up;

    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM evidence WHERE case_id=? AND %s", cond);
    eTotal = DInt1(sql, a->cid);
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM evidence WHERE case_id=? AND %s AND COALESCE(hash,'')=''", cond);
    noHash = DInt1(sql, a->cid);
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND %s AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", cond);
    noCustody = DInt1(sql, a->cid);
    _snprintf(sql, sizeof(sql), "SELECT COUNT(*) FROM evidence WHERE case_id=? AND %s AND status IN ('DISCOVERED','EXTRACTED')", cond);
    openEv = DInt1(sql, a->cid);

    /* 精确列出缺哈希与未封存编号 */
    {
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql), "SELECT code FROM evidence WHERE case_id=? AND %s AND COALESCE(hash,'')='' LIMIT 6", cond);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(noHashCodes, (int)sizeof(noHashCodes), Txt1(st, 0));
            S.finalize(st);
        }
        _snprintf(sql, sizeof(sql), "SELECT code FROM evidence WHERE case_id=? AND %s AND status IN ('DISCOVERED','EXTRACTED') LIMIT 6", cond);
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(openCodes, (int)sizeof(openCodes), Txt1(st, 0));
            S.finalize(st);
        }
    }
    if (HasTable("ingested_files")) {
        int totalChars = 0;
        char* tc = DStr1("SELECT COALESCE(SUM(LENGTH(COALESCE(extracted_text,''))),0) FROM ingested_files WHERE case_id=?", a->cid);
        if (tc) { totalChars = atoi(tc); free(tc); }
        extractedChars = totalChars;
        ingested = DInt1("SELECT COUNT(*) FROM ingested_files WHERE case_id=? AND COALESCE(extracted_text,'')<>''", a->cid);
        devFiles = DInt1("SELECT COUNT(*) FROM ingested_files WHERE case_id=? AND (COALESCE(extracted_text,'') LIKE '%设备%' OR COALESCE(extracted_text,'') LIKE '%账号%' OR COALESCE(extracted_text,'') LIKE '%聊天%' OR COALESCE(extracted_text,'') LIKE '%转账%' OR COALESCE(extracted_text,'') LIKE '%登录%')", a->cid);
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "电子数据类证据 %d 项（缺哈希 %d%s%s；缺保管链 %d；未封存 %d%s%s）\n",
         eTotal, noHash, noHashCodes[0] ? "：" : "", noHashCodes, noCustody, openEv, openCodes[0] ? "：" : "", openCodes);
    AOut(a, "已提取文本文件 %d 份，正文合计 %d 字，含设备/账号线索文件 %d 份\n", ingested, extractedChars, devFiles);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (noHash > 0) AFind(a, "high", "evidence", "%d 项电子数据缺少哈希：%s", noHash, noHashCodes);
    if (noCustody > 0) AFind(a, "medium", "evidence", "%d 项电子数据缺少保管链流转记录", noCustody);
    if (openEv > 0) AFind(a, "medium", "evidence", "%d 项电子数据仍处于发现/提取状态未封存：%s", openEv, openCodes);
    if (eTotal == 0) AFind(a, "low", "evidence", "未登记电子数据类证据（手机/电脑/电子数据）");
    if (ingested > 0) AFind(a, "info", "ingested_files", "已从 %d 份入库文件提取正文 %d 字，可作电子数据检查笔录附件", ingested, extractedChars);

    a->conf = ConfClamp(0.40 + (eTotal > 0 ? 0.12 : 0.0) + (noHash == 0 && eTotal > 0 ? 0.12 : 0.0) + ingested * 0.03 + (devFiles > 0 ? 0.06 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "electronicEvidence", eTotal);
        cJSON_AddNumberToObject(c, "noHash", noHash);
        cJSON_AddStringToObject(c, "noHashCodes", noHashCodes);
        cJSON_AddNumberToObject(c, "missingCustody", noCustody);
        cJSON_AddNumberToObject(c, "notSealed", openEv);
        cJSON_AddStringToObject(c, "openCodes", openCodes);
        cJSON_AddNumberToObject(c, "ingestedFiles", ingested);
        cJSON_AddNumberToObject(c, "extractedChars", extractedChars);
        cJSON_AddNumberToObject(c, "deviceMentionFiles", devFiles);
        cJSON_AddStringToObject(c, "note", "检查笔录需记录设备信息、提取范围、哈希与保管链");
        ASug(a, "CYBER_INSPECTION", c, a->conf);
    }
    return 1;
}

/* ===================== 9. 审讯辅助 ===================== */
static int AgInterrogation(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "审讯", "口供", "矛盾", "转写", "纪要", "笔录" };
    int mN = 0, uTotal = 0, noMinutes = 0, noUtt = 0, doubt = 0, decisions = 0;
    char ml[300] = "", noMinList[180] = "", excerpt[240] = "";
    int reports = 0;
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(title,''),COALESCE(kind,'') FROM meetings WHERE (?1='' OR case_id=?1) ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char* mid = _strdup(Txt1(st, 0));
                const char* title = Txt1(st, 1);
                int un, mn, d, dec;
                char item[64];
                un = DInt1("SELECT COUNT(*) FROM utterances WHERE meeting_id=?", mid);
                mn = DInt1("SELECT COUNT(*) FROM minutes WHERE meeting_id=?", mid);
                d = DInt1("SELECT COUNT(*) FROM utterances WHERE meeting_id=? AND (text LIKE '%没有%' OR text LIKE '%不知道%' OR text LIKE '%记不清%' OR text LIKE '%不清楚%' OR text LIKE '%不在%' OR text LIKE '%否认%')", mid);
                dec = DInt1("SELECT COUNT(*) FROM utterances WHERE meeting_id=? AND (text LIKE '%决定%' OR text LIKE '%同意%' OR text LIKE '%确定%')", mid);
                mN++;
                uTotal += un; doubt += d; decisions += dec;
                if (un == 0) noUtt++;
                if (un > 0 && mn == 0) { noMinutes++; AddCsv(noMinList, (int)sizeof(noMinList), mid); }
                _snprintf(item, sizeof(item), "%s(%d段)", title[0] ? title : mid, un);
                item[sizeof(item) - 1] = 0;
                AddCsv(ml, (int)sizeof(ml), item);
                if (!excerpt[0] && un > 0) {
                    sqlite3_stmt* st2 = NULL;
                    if (S.prepare_v2(g_db, "SELECT COALESCE(speaker,0),COALESCE(text,'') FROM utterances WHERE meeting_id=? AND (text LIKE '%没有%' OR text LIKE '%不知道%' OR text LIKE '%记不清%' OR text LIKE '%不清楚%' OR text LIKE '%不在%') ORDER BY ms ASC, rowid ASC LIMIT 1", -1, &st2, NULL) == SQLITE_OK) {
                        S.bind_text(st2, 1, mid, -1, SQLITE_TRANSIENT);
                        if (S.step(st2) == SQLITE_ROW) {
                            char txt[200];
                            ClipU8(Txt1(st2, 1), txt, sizeof(txt));
                            _snprintf(excerpt, sizeof(excerpt), "发言人%d：%s", S.column_int(st2, 0), txt);
                        }
                        S.finalize(st2);
                    }
                    if (!excerpt[0]) {
                        if (S.prepare_v2(g_db, "SELECT COALESCE(speaker,0),COALESCE(text,'') FROM utterances WHERE meeting_id=? ORDER BY ms ASC, rowid ASC LIMIT 1", -1, &st2, NULL) == SQLITE_OK) {
                            S.bind_text(st2, 1, mid, -1, SQLITE_TRANSIENT);
                            if (S.step(st2) == SQLITE_ROW) {
                                char txt[200];
                                ClipU8(Txt1(st2, 1), txt, sizeof(txt));
                                _snprintf(excerpt, sizeof(excerpt), "发言人%d：%s", S.column_int(st2, 0), txt);
                            }
                            S.finalize(st2);
                        }
                    }
                }
                free(mid);
            }
            S.finalize(st);
        }
    }
    if (HasTable("interrogation_reports")) {
        reports = DInt1("SELECT COUNT(*) FROM interrogation_reports WHERE case_id=?", a->cid);
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "会议/审讯 %d 场，转写 %d 段：%s\n", mN, uTotal, ml[0] ? ml : "无");
    AOut(a, "否认/记不清等语句 %d 条，决定/同意语句 %d 条，缺纪要会议 %d 场\n", doubt, decisions, noMinutes);
    if (noMinList[0]) AOut(a, "缺纪要会议 ID：%s\n", noMinList);
    if (excerpt[0]) AOut(a, "可疑陈述摘录：%s\n", excerpt);
    AOut(a, "已有审讯分析报告 %d 份\n", reports);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (mN == 0) AFind(a, "medium", "meetings", "本案尚无会议/审讯记录，无法开展口供分析");
    if (noUtt > 0) AFind(a, "medium", "utterances", "%d 场会议/审讯无转写内容", noUtt);
    if (noMinutes > 0) AFind(a, "medium", "minutes", "%d 场有转写的会议缺少纪要：%s", noMinutes, noMinList);
    if (doubt > 0) AFind(a, "info", "utterances", "%d 条否认/记不清类陈述需人工核对（例：%s），不得据此认定说谎", doubt, excerpt);
    if (decisions > 0) AFind(a, "info", "utterances", "检出决定/同意类语句 %d 条，需人工核对原始笔录", decisions);

    a->conf = ConfClamp(0.40 + (mN > 0 ? 0.08 : 0.0) + (uTotal > 0 ? 0.15 : 0.0) + (noMinutes == 0 && mN > 0 ? 0.08 : 0.0) + reports * 0.03 + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "meetings", mN);
        cJSON_AddNumberToObject(c, "utterances", uTotal);
        cJSON_AddNumberToObject(c, "doubtfulStatements", doubt);
        cJSON_AddNumberToObject(c, "decisions", decisions);
        cJSON_AddNumberToObject(c, "meetingsWithoutMinutes", noMinutes);
        cJSON_AddNumberToObject(c, "meetingsWithoutUtterance", noUtt);
        cJSON_AddStringToObject(c, "missingMinutesIds", noMinList);
        cJSON_AddStringToObject(c, "excerpt", excerpt);
        cJSON_AddNumberToObject(c, "analysisReports", reports);
        cJSON_AddStringToObject(c, "meetingList", ml);
        cJSON_AddStringToObject(c, "note", "矛盾分析基于客观陈述差异，不得输出说谎结论");
        ASug(a, "INTERROGATION_REVIEW", c, a->conf);
    }
    return 1;
}

/* ===================== 10. 证据审查 ===================== */
static int AgEvidence(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "证据", "缺口", "哈希", "保管链", "驳回", "补正" };
    int total = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=?", a->cid);
    int sealed = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status IN ('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", a->cid);
    int rejected = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status='REJECTED'", a->cid);
    int noHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int noCustody = DInt1("SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", a->cid);
    int stale = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status IN ('DISCOVERED','EXTRACTED') AND COALESCE(collected_at,'')<>'' AND collected_at < datetime('now','localtime','-7 days')", a->cid);
    int types = DInt1("SELECT COUNT(DISTINCT COALESCE(type,'')) FROM evidence WHERE case_id=?", a->cid);
    int custodyN = DInt1("SELECT COUNT(*) FROM evidence_custody WHERE evidence_id IN (SELECT id FROM evidence WHERE case_id=?)", a->cid);
    char hashCodes[200] = "", rejCodes[200] = "", noCusCodes[200] = "", staleCodes[200] = "";
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT code FROM evidence WHERE case_id=? AND COALESCE(hash,'')='' LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(hashCodes, (int)sizeof(hashCodes), Txt1(st, 0));
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT code FROM evidence WHERE case_id=? AND status='REJECTED' LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(rejCodes, (int)sizeof(rejCodes), Txt1(st, 0));
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT code FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id) LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(noCusCodes, (int)sizeof(noCusCodes), Txt1(st, 0));
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT code FROM evidence WHERE case_id=? AND status IN ('DISCOVERED','EXTRACTED') AND COALESCE(collected_at,'')<>'' AND collected_at < datetime('now','localtime','-7 days') LIMIT 5", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(staleCodes, (int)sizeof(staleCodes), Txt1(st, 0));
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "证据 %d 项：已封存及以后 %d，驳回 %d，未封存 %d\n", total, sealed, rejected, total - sealed - rejected);
    AOut(a, "缺哈希 %d%s%s；缺保管链 %d%s%s；超 7 日未流转 %d%s%s\n",
         noHash, hashCodes[0] ? "：" : "", hashCodes,
         noCustody, noCusCodes[0] ? "：" : "", noCusCodes,
         stale, staleCodes[0] ? "：" : "", staleCodes);
    AOut(a, "证据类型 %d 种，保管链流转记录 %d 条\n", types, custodyN);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (total == 0) AFind(a, "high", "evidence", "本案没有任何证据记录，需按证明标准补充");
    if (noHash > 0) AFind(a, "high", "evidence", "%d 项证据缺少哈希：%s", noHash, hashCodes);
    if (noCustody > 0) AFind(a, "medium", "evidence", "%d 项证据缺少保管链：%s", noCustody, noCusCodes);
    if (rejected > 0) AFind(a, "high", "evidence", "%d 项证据被驳回：%s", rejected, rejCodes);
    if (stale > 0) AFind(a, "medium", "evidence", "%d 项证据超过 7 日仍停留在发现/提取状态：%s", stale, staleCodes);
    if (total > 0 && sealed == 0) AFind(a, "medium", "evidence", "证据均未封存（status 未达 SEALED）");
    if (total > 0 && noHash == 0 && noCustody == 0) AFind(a, "info", "evidence", "证据哈希与保管链均完整（%d 项，%d 条流转）", total, custodyN);

    a->conf = ConfClamp(0.44 + (total > 0 ? 0.10 : 0.0) + (noHash == 0 && total > 0 ? 0.10 : 0.0) + (noCustody == 0 && total > 0 ? 0.06 : 0.0) + (custodyN > 0 ? 0.06 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "total", total);
        cJSON_AddNumberToObject(c, "sealed", sealed);
        cJSON_AddNumberToObject(c, "rejected", rejected);
        cJSON_AddNumberToObject(c, "noHash", noHash);
        cJSON_AddStringToObject(c, "noHashCodes", hashCodes);
        cJSON_AddNumberToObject(c, "missingCustody", noCustody);
        cJSON_AddStringToObject(c, "noCustodyCodes", noCusCodes);
        cJSON_AddNumberToObject(c, "stale", stale);
        cJSON_AddStringToObject(c, "staleCodes", staleCodes);
        cJSON_AddStringToObject(c, "rejectedCodes", rejCodes);
        cJSON_AddNumberToObject(c, "types", types);
        cJSON_AddNumberToObject(c, "custodyRecords", custodyN);
        cJSON_AddStringToObject(c, "note", "合法性问题仅提建议，不排除证据");
        ASug(a, "EVIDENCE_GAP_LIST", c, a->conf);
    }
    return 1;
}

/* ===================== 11. 资金分析 ===================== */
static int AgFinance(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "资金", "流水", "转账", "可疑", "账户" };
    int tx = DInt1("SELECT COUNT(*) FROM finance_transactions WHERE case_id=?", a->cid);
    char* sum = DStr1("SELECT COALESCE(SUM(CAST(COALESCE(amount,'0') AS REAL)),0) FROM finance_transactions WHERE case_id=?", a->cid);
    char* mx = DStr1("SELECT COALESCE(MAX(CAST(COALESCE(amount,'0') AS REAL)),0) FROM finance_transactions WHERE case_id=?", a->cid);
    int accts = 0;
    int large = DInt1("SELECT COUNT(*) FROM finance_transactions WHERE case_id=? AND CAST(COALESCE(amount,'0') AS REAL)>=50000", a->cid);
    int round = DInt1("SELECT COUNT(*) FROM finance_transactions WHERE case_id=? AND CAST(COALESCE(amount,'0') AS REAL)>0 AND CAST(CAST(COALESCE(amount,'0') AS REAL) AS INTEGER)%10000=0", a->cid);
    int night = DInt1("SELECT COUNT(*) FROM finance_transactions WHERE case_id=? AND substr(COALESCE(at,''),12,2) BETWEEN '00' AND '05' AND length(COALESCE(at,''))>=13", a->cid);
    int sourceFiles = 0;
    char topList[300] = "";
    int largeListN = 0;
    char largeItems[4][96]; const char* largeAmt[4];
    int largeN = 0;
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COUNT(*) FROM (SELECT account_from a FROM finance_transactions WHERE case_id=? AND COALESCE(account_from,'')<>'' UNION SELECT account_to FROM finance_transactions WHERE case_id=? AND COALESCE(account_to,'')<>'')", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, a->cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) accts = S.column_int(st, 0);
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(amount,'0'),COALESCE(account_from,''),COALESCE(account_to,''),COALESCE(at,'') FROM finance_transactions WHERE case_id=? ORDER BY CAST(COALESCE(amount,'0') AS REAL) DESC LIMIT 3", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[96];
                const char* amt = Txt1(st, 1);
                _snprintf(item, sizeof(item), "%s 金额%s %s→%s %s", Txt1(st, 0), amt, Txt1(st, 2), Txt1(st, 3), Txt1(st, 4));
                item[sizeof(item) - 1] = 0;
                AddCsv(topList, (int)sizeof(topList), item);
                if (largeN < 4) {
                    _snprintf(largeItems[largeN], sizeof(largeItems[largeN]), "%s", item);
                    largeAmt[largeN] = _strdup(amt);
                    largeN++;
                }
            }
            S.finalize(st);
        }
    }
    if (HasTable("ingested_files")) {
        sourceFiles = DInt1("SELECT COUNT(*) FROM ingested_files WHERE case_id=? AND (COALESCE(extracted_text,'') LIKE '%银行%' OR COALESCE(extracted_text,'') LIKE '%流水%' OR COALESCE(extracted_text,'') LIKE '%转账%' OR COALESCE(extracted_text,'') LIKE '%支付%')", a->cid);
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "资金流水 %d 笔，金额合计 %s，最大单笔 %s，涉及账户 %d 个\n", tx, sum ? sum : "0", mx ? mx : "0", accts);
    AOut(a, "大额(>=5万) %d 笔，整数(万位) %d 笔，凌晨(00-05时) %d 笔，疑似资金材料文件 %d 份\n", large, round, night, sourceFiles);
    if (topList[0]) AOut(a, "金额前三：%s\n", topList);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (tx == 0 && sourceFiles > 0) AFind(a, "high", "finance_transactions", "有 %d 份含银行/流水/转账关键词的材料，但结构化流水为 0 笔，未完成穿透", sourceFiles);
    if (tx == 0 && sourceFiles == 0) AFind(a, "low", "finance_transactions", "本案尚无资金流水与资金类材料");
    if (large > 0) AFind(a, "medium", "finance_transactions", "大额交易 %d 笔（>=5万），最大 %s：%s", large, mx ? mx : "0", topList);
    if (round > 0) AFind(a, "medium", "finance_transactions", "整数万位金额交易 %d 笔，需核实交易背景", round);
    if (night > 0) AFind(a, "medium", "finance_transactions", "凌晨 00-05 时交易 %d 笔，注意异常时段", night);

    a->conf = ConfClamp(0.35 + (tx > 0 ? 0.22 : 0.0) + (large > 0 ? 0.10 : 0.0) + sourceFiles * 0.03 + (accts > 0 ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* txs = cJSON_CreateArray();
        cJSON_AddNumberToObject(c, "count", tx);
        cJSON_AddStringToObject(c, "totalAmount", sum ? sum : "0");
        cJSON_AddStringToObject(c, "maxAmount", mx ? mx : "0");
        cJSON_AddNumberToObject(c, "accounts", accts);
        cJSON_AddNumberToObject(c, "largeCount", large);
        cJSON_AddNumberToObject(c, "roundCount", round);
        cJSON_AddNumberToObject(c, "nightCount", night);
        cJSON_AddNumberToObject(c, "sourceFiles", sourceFiles);
        cJSON_AddStringToObject(c, "topTransactions", topList);
        for (int i = 0; i < largeN; i++) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "text", largeItems[i]);
            cJSON_AddItemToArray(txs, o);
        }
        cJSON_AddItemToObject(c, "topItems", txs);
        cJSON_AddStringToObject(c, "note", "可疑规则命中仅供人工核实；系统不冻结账户");
        ASug(a, "FUND_FLOW", c, a->conf);
    }
    free(sum); free(mx);
    return 1;
}

/* ===================== 12. 涉案财物 ===================== */
static int AgProperty(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "财物", "扣押", "保管", "估价", "返还", "处置" };
    int total = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=?", a->cid);
    char* sum = DStr1("SELECT COALESCE(SUM(CAST(COALESCE(value,'0') AS REAL)),0) FROM properties WHERE case_id=?", a->cid);
    int missVal = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND (value IS NULL OR value='')", a->cid);
    int seized = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='SEIZED'", a->cid);
    int custody = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='IN_CUSTODY'", a->cid);
    int appraised = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='APPRAISED'", a->cid);
    int returned = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='RETURNED'", a->cid);
    int transferred = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='TRANSFERRED'", a->cid);
    int disposed = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status='DISPOSED'", a->cid);
    int stale = DInt1("SELECT COUNT(*) FROM properties WHERE case_id=? AND status IN ('SEIZED','IN_CUSTODY') AND COALESCE(created_at,'')<>'' AND created_at < datetime('now','localtime','-30 days')", a->cid);
    char items[320] = "", staleCodes[160] = "";
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT code,COALESCE(name,''),COALESCE(status,''),COALESCE(CAST(value AS TEXT),'') FROM properties WHERE case_id=? ORDER BY created_at DESC LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[72];
                _snprintf(item, sizeof(item), "%s/%s/%s/¥%s", Txt1(st, 0), Txt1(st, 1), Txt1(st, 2), Txt1(st, 3));
                item[sizeof(item) - 1] = 0;
                AddCsv(items, (int)sizeof(items), item);
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT code FROM properties WHERE case_id=? AND status IN ('SEIZED','IN_CUSTODY') AND COALESCE(created_at,'')<>'' AND created_at < datetime('now','localtime','-30 days') LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) AddCsv(staleCodes, (int)sizeof(staleCodes), Txt1(st, 0));
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "涉案财物 %d 件，登记价值合计 %s 元，缺价值 %d 件\n", total, sum ? sum : "0", missVal);
    AOut(a, "状态分布：扣押 %d / 保管 %d / 已估价 %d / 返还 %d / 移送 %d / 处置 %d\n", seized, custody, appraised, returned, transferred, disposed);
    if (items[0]) AOut(a, "财物明细：%s\n", items);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (total == 0) AFind(a, "low", "properties", "本案未登记涉案财物");
    if (missVal > 0) AFind(a, "medium", "properties", "%d 件财物未登记价值", missVal);
    if (stale > 0) AFind(a, "high", "properties", "%d 件财物扣押/保管超过 30 日未估价处置：%s", stale, staleCodes);
    if (seized > 0) AFind(a, "medium", "properties", "%d 件财物仍处于扣押状态，未办理入库保管", seized);
    if (total > 0 && appraised > 0 && returned + transferred + disposed == 0)
        AFind(a, "info", "properties", "%d 件已估价财物待返还/移送/处置决定", appraised);

    a->conf = ConfClamp(0.48 + (total > 0 ? 0.12 : 0.0) + (sum && atof(sum) > 0 ? 0.08 : 0.0) + (missVal == 0 && total > 0 ? 0.06 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* sc = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "total", total);
        cJSON_AddStringToObject(c, "totalValue", sum ? sum : "0");
        cJSON_AddNumberToObject(c, "missingValue", missVal);
        cJSON_AddNumberToObject(sc, "SEIZED", seized);
        cJSON_AddNumberToObject(sc, "IN_CUSTODY", custody);
        cJSON_AddNumberToObject(sc, "APPRAISED", appraised);
        cJSON_AddNumberToObject(sc, "RETURNED", returned);
        cJSON_AddNumberToObject(sc, "TRANSFERRED", transferred);
        cJSON_AddNumberToObject(sc, "DISPOSED", disposed);
        cJSON_AddItemToObject(c, "statusCounts", sc);
        cJSON_AddNumberToObject(c, "staleInCustody", stale);
        cJSON_AddStringToObject(c, "staleCodes", staleCodes);
        cJSON_AddStringToObject(c, "items", items);
        cJSON_AddStringToObject(c, "note", "到期/处置需人工审批；一物一码全生命周期留痕");
        ASug(a, "PROPERTY_STATUS", c, a->conf);
    }
    free(sum);
    return 1;
}

/* ===================== 13. 期限管理 ===================== */
static int AgDeadline(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "期限", "超期", "预警", "延期", "到期" };
    int total = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=?", a->cid);
    int open = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", a->cid);
    int overdue = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int soon24 = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at>=datetime('now','localtime') AND due_at<datetime('now','localtime','+24 hours')", a->cid);
    int soon72 = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at>=datetime('now','localtime','+24 hours') AND due_at<datetime('now','localtime','+72 hours')", a->cid);
    int noBasis = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND COALESCE(legal_basis,'')=''", a->cid);
    int measures = DInt1("SELECT COUNT(*) FROM measures WHERE case_id=?", a->cid);
    int measuresNoDl = DInt1("SELECT COUNT(*) FROM measures m WHERE m.case_id=? AND NOT EXISTS(SELECT 1 FROM deadlines d WHERE d.measure_id=m.id)", a->cid);
    char overList[300] = "", soonList[240] = "", measList[200] = "";
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,node_type,due_at,ROUND((julianday('now','localtime')-julianday(due_at))*24,1) FROM deadlines "
                "WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime') ORDER BY due_at LIMIT 5",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[96];
                _snprintf(item, sizeof(item), "%s(id=%s) 到期%s 已超%.1f小时", Txt1(st, 1), Txt1(st, 0), Txt1(st, 2), atof(Txt1(st, 3)));
                item[sizeof(item) - 1] = 0;
                AddCsv(overList, (int)sizeof(overList), item);
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT node_type,due_at,ROUND((julianday(due_at)-julianday('now','localtime'))*24,1) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at>=datetime('now','localtime') AND due_at<datetime('now','localtime','+72 hours') ORDER BY due_at LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[80];
                _snprintf(item, sizeof(item), "%s 到期%s 剩%.1fh", Txt1(st, 0), Txt1(st, 1), atof(Txt1(st, 2)));
                item[sizeof(item) - 1] = 0;
                AddCsv(soonList, (int)sizeof(soonList), item);
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,type,COALESCE(start_at,'') FROM measures WHERE case_id=? ORDER BY start_at DESC LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[72];
                _snprintf(item, sizeof(item), "%s(%s) 起%s", Txt1(st, 1), Txt1(st, 0), Txt1(st, 2));
                item[sizeof(item) - 1] = 0;
                AddCsv(measList, (int)sizeof(measList), item);
            }
            S.finalize(st);
        }
    }
    up = UpstreamFocus(a, input, kws, 5);

    AOut(a, "期限节点 %d 个：未结 %d，已完成 %d；已超期 %d，24h 内 %d，72h 内 %d\n", total, open, total - open, overdue, soon24, soon72);
    if (overList[0]) AOut(a, "超期明细：%s\n", overList);
    if (soonList[0]) AOut(a, "临期明细：%s\n", soonList);
    AOut(a, "强制措施 %d 项%s%s；缺法律依据的未结期限 %d 项；无对应期限措施 %d 项\n", measures, measList[0] ? "：" : "", measList, noBasis, measuresNoDl);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (overdue > 0) AFind(a, "high", "deadlines", "%d 项期限已超期，应拦截文书签发/移送：%s", overdue, overList);
    if (soon24 > 0) AFind(a, "high", "deadlines", "%d 项期限将在 24 小时内到期", soon24);
    if (soon72 > 0) AFind(a, "medium", "deadlines", "%d 项期限将在 72 小时内到期", soon72);
    if (measuresNoDl > 0) AFind(a, "high", "measures", "%d 项强制措施未生成期限节点（措施/期限脱节）", measuresNoDl);
    if (noBasis > 0) AFind(a, "low", "deadlines", "%d 项未结期限缺少法律依据文本", noBasis);

    a->conf = ConfClamp(0.55 + open * 0.02 + (overdue > 0 ? 0.10 : 0.0) + measures * 0.02 + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "total", total);
        cJSON_AddNumberToObject(c, "open", open);
        cJSON_AddNumberToObject(c, "overdue", overdue);
        cJSON_AddNumberToObject(c, "soon24", soon24);
        cJSON_AddNumberToObject(c, "soon72", soon72);
        cJSON_AddNumberToObject(c, "measures", measures);
        cJSON_AddNumberToObject(c, "measuresWithoutDeadline", measuresNoDl);
        cJSON_AddNumberToObject(c, "missingLegalBasis", noBasis);
        cJSON_AddStringToObject(c, "overdueItems", overList);
        cJSON_AddStringToObject(c, "soonItems", soonList);
        cJSON_AddStringToObject(c, "note", "T-72/24/12/4h 分级预警；超期应拦截签发流转");
        ASug(a, "DEADLINE_OVERVIEW", c, a->conf);
    }
    return 1;
}

/* ===================== 14. 文书审查 ===================== */
static int AgDocument(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "文书", "草稿", "退回", "审核", "签章", "六项" };
    int total = 0, draft = 0, review = 0, returned = 0, approved = 0, sealed = 0, served = 0, archived = 0, cancelled = 0;
    int sealedMissingHash = 0, shortDraft = 0;
    char items[320] = "", missingReq[160] = "";
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(status,''),COUNT(*) FROM documents WHERE case_id=? GROUP BY status", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* s = Txt1(st, 0);
                int n = S.column_int(st, 1);
                total += n;
                if (!strcmp(s, "DRAFT")) draft = n;
                else if (!strcmp(s, "REVIEW")) review = n;
                else if (!strcmp(s, "RETURNED")) returned = n;
                else if (!strcmp(s, "APPROVED")) approved = n;
                else if (!strcmp(s, "SEALED")) sealed = n;
                else if (!strcmp(s, "SERVED")) served = n;
                else if (!strcmp(s, "ARCHIVED")) archived = n;
                else if (!strcmp(s, "CANCELLED")) cancelled = n;
            }
            S.finalize(st);
        }
        if (S.prepare_v2(g_db, "SELECT id,title,status FROM documents WHERE case_id=? AND status IN ('DRAFT','REVIEW','RETURNED') ORDER BY created_at DESC LIMIT 6", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char item[96];
                _snprintf(item, sizeof(item), "%s[%s](%s)", Txt1(st, 1), Txt1(st, 2), Txt1(st, 0));
                item[sizeof(item) - 1] = 0;
                AddCsv(items, (int)sizeof(items), item);
            }
            S.finalize(st);
        }
        sealedMissingHash = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED') AND COALESCE(seal_hash,'')=''", a->cid);
        shortDraft = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='DRAFT' AND LENGTH(COALESCE(content,''))<150", a->cid);
    }
    if (ci->ok) {
        if (strcmp(ci->status, "ACCEPTED") == 0) {
            if (DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND type LIKE '%受案%'", a->cid) == 0) AddCsv(missingReq, sizeof(missingReq), "受案登记表");
        } else {
            if (DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND (type LIKE '%立案%' OR type='FILING_DECISION')", a->cid) == 0) AddCsv(missingReq, sizeof(missingReq), "立案决定书");
            if (strcmp(ci->status, "INVESTIGATING") == 0 && DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND (type LIKE '%讯问%' OR type LIKE '%询问%' OR type LIKE '%传唤%')", a->cid) == 0)
                AddCsv(missingReq, sizeof(missingReq), "讯问/询问笔录");
            if (strcmp(ci->status, "TRANSFERRED") == 0 && DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND type LIKE '%起诉意见书%'", a->cid) == 0)
                AddCsv(missingReq, sizeof(missingReq), "起诉意见书");
        }
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "文书 %d 份：草稿 %d / 待审核 %d / 退回 %d / 批准 %d / 签章 %d / 送达 %d / 归档 %d / 作废 %d\n",
         total, draft, review, returned, approved, sealed, served, archived, cancelled);
    if (items[0]) AOut(a, "在办文书：%s\n", items);
    AOut(a, "缺签章哈希 %d 份，内容过短草稿 %d 份，按案件状态(%s)缺失必需文书：%s\n",
         sealedMissingHash, shortDraft, ci->ok ? ci->status : "?", missingReq[0] ? missingReq : "无");
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (total == 0) AFind(a, "medium", "documents", "本案尚无文书");
    if (returned > 0) AFind(a, "high", "documents", "%d 份文书被退回待修改", returned);
    if (review > 0) AFind(a, "medium", "documents", "%d 份文书待法制审核", review);
    if (draft > 0) AFind(a, "low", "documents", "%d 份文书仍为草稿", draft);
    if (sealedMissingHash > 0) AFind(a, "high", "documents", "%d 份已签章文书缺少签章哈希", sealedMissingHash);
    if (shortDraft > 0) AFind(a, "medium", "documents", "%d 份草稿正文不足 150 字，要素可能不全", shortDraft);
    if (missingReq[0]) AFind(a, "high", "documents", "按案件状态 %s 缺少必需文书：%s", ci->ok ? ci->status : "?", missingReq);

    a->conf = ConfClamp(0.48 + (total > 0 ? 0.12 : 0.0) + (sealed + served + archived > 0 ? 0.08 : 0.0) + (missingReq[0] == 0 && total > 0 ? 0.06 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* sc = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "total", total);
        cJSON_AddNumberToObject(c, "drafts", draft);
        cJSON_AddNumberToObject(c, "review", review);
        cJSON_AddNumberToObject(c, "returned", returned);
        cJSON_AddNumberToObject(sc, "DRAFT", draft);
        cJSON_AddNumberToObject(sc, "REVIEW", review);
        cJSON_AddNumberToObject(sc, "RETURNED", returned);
        cJSON_AddNumberToObject(sc, "APPROVED", approved);
        cJSON_AddNumberToObject(sc, "SEALED", sealed);
        cJSON_AddNumberToObject(sc, "SERVED", served);
        cJSON_AddNumberToObject(sc, "ARCHIVED", archived);
        cJSON_AddNumberToObject(sc, "CANCELLED", cancelled);
        cJSON_AddItemToObject(c, "statusCounts", sc);
        cJSON_AddNumberToObject(c, "sealedMissingHash", sealedMissingHash);
        cJSON_AddNumberToObject(c, "shortDrafts", shortDraft);
        cJSON_AddStringToObject(c, "missingRequired", missingReq);
        cJSON_AddStringToObject(c, "items", items);
        cJSON_AddStringToObject(c, "note", "六项校验：要素/事实/法条/格式/编号/签章；AI 仅草稿不签发");
        ASug(a, "DOCUMENT_CHECK", c, a->conf);
    }
    return 1;
}

/* ===================== 15. 组卷审查 ===================== */
static int AgDossier(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "组卷", "诉讼卷", "证据卷", "工作卷", "移送", "缺件" };
    int docs = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=?", a->cid);
    int docsSealed = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", a->cid);
    int ev = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=?", a->cid);
    int evSealed = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status IN ('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", a->cid);
    int evNoHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int evRejected = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status='REJECTED'", a->cid);
    int evNoCustody = DInt1("SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", a->cid);
    int persons = DInt1("SELECT COUNT(*) FROM case_persons WHERE case_id=?", a->cid);
    int personsNoRole = DInt1("SELECT COUNT(*) FROM case_persons WHERE case_id=? AND COALESCE(role,'')=''", a->cid);
    int measures = DInt1("SELECT COUNT(*) FROM measures WHERE case_id=?", a->cid);
    int openDl = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", a->cid);
    int overdueDl = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int meetings = DInt1("SELECT COUNT(*) FROM meetings WHERE case_id=?", a->cid);
    int meetNoMin = DInt1("SELECT COUNT(*) FROM meetings m WHERE m.case_id=? AND NOT EXISTS(SELECT 1 FROM minutes mi WHERE mi.meeting_id=m.id)", a->cid);
    cJSON* missing = cJSON_CreateArray();
    int missN = 0;
    int up;

    if (docs == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("诉讼卷：无任何文书")); missN++; }
    if (docsSealed == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("诉讼卷：缺少已签章/送达文书（如起诉意见书）")); missN++; }
    if (ev == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("证据卷：尚无证据材料")); missN++; }
    else if (evSealed == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("证据卷：尚无已封存证据")); missN++; }
    if (evNoHash > 0) {
        char m[128]; _snprintf(m, sizeof(m), "证据卷：%d 项证据缺少哈希", evNoHash);
        cJSON_AddItemToArray(missing, cJSON_CreateString(m)); missN++;
    }
    if (evNoCustody > 0) {
        char m[128]; _snprintf(m, sizeof(m), "证据卷：%d 项证据缺少保管链流转", evNoCustody);
        cJSON_AddItemToArray(missing, cJSON_CreateString(m)); missN++;
    }
    if (evRejected > 0) {
        char m[128]; _snprintf(m, sizeof(m), "证据卷：%d 项证据被驳回需处理", evRejected);
        cJSON_AddItemToArray(missing, cJSON_CreateString(m)); missN++;
    }
    if (persons == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("工作卷：尚未关联涉案人员")); missN++; }
    if (measures == 0) { cJSON_AddItemToArray(missing, cJSON_CreateString("工作卷：尚未登记强制措施")); missN++; }
    if (openDl > 0) {
        char m[128]; _snprintf(m, sizeof(m), "工作卷：%d 项期限未完成（其中超期 %d）", openDl, overdueDl);
        cJSON_AddItemToArray(missing, cJSON_CreateString(m)); missN++;
    }
    if (meetNoMin > 0) {
        char m[128]; _snprintf(m, sizeof(m), "工作卷：%d 场会议/审讯缺少纪要", meetNoMin);
        cJSON_AddItemToArray(missing, cJSON_CreateString(m)); missN++;
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "三卷核对（真实数据）\n");
    AOut(a, "诉讼卷：文书 %d 份，已签章/送达/归档 %d 份\n", docs, docsSealed);
    AOut(a, "证据卷：证据 %d 项，已封存及以后 %d 项，缺哈希 %d，缺保管链 %d，驳回 %d\n", ev, evSealed, evNoHash, evNoCustody, evRejected);
    AOut(a, "工作卷：人员 %d 名（未标角色 %d），措施 %d 项，未结期限 %d（超期 %d），会议 %d 场\n",
         persons, personsNoRole, measures, openDl, overdueDl, meetings);
    AOut(a, "缺件 %d 项%s\n", missN, missN ? "：" : "");
    for (int i = 0; i < missN; i++) {
        cJSON* it = cJSON_GetArrayItem(missing, i);
        if (it && cJSON_IsString(it)) AOut(a, "  · %s\n", it->valuestring);
    }
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (docsSealed == 0) AFind(a, "high", "documents", "诉讼卷缺少已签章/送达文书（共 %d 份文书均未签章）", docs);
    if (evNoHash > 0) AFind(a, "high", "evidence", "证据卷 %d 项证据缺少哈希", evNoHash);
    if (evNoCustody > 0) AFind(a, "medium", "evidence", "证据卷 %d 项证据缺少保管链", evNoCustody);
    if (evRejected > 0) AFind(a, "medium", "evidence", "证据卷 %d 项证据被驳回，需补充或说明", evRejected);
    if (openDl > 0) AFind(a, overdueDl > 0 ? "high" : "medium", "deadlines", "工作卷 %d 项期限未完成（超期 %d）", openDl, overdueDl);
    if (persons == 0) AFind(a, "high", "case_persons", "工作卷未关联涉案人员");
    if (measures == 0) AFind(a, "medium", "measures", "工作卷未登记强制措施");
    if (meetNoMin > 0) AFind(a, "low", "minutes", "%d 场会议/审讯缺少纪要", meetNoMin);
    if (missN == 0) AFind(a, "info", "dossier", "三卷缺件核验未发现缺件（文书 %d / 证据 %d / 人员 %d）", docs, ev, persons);

    a->conf = ConfClamp(0.52 + (docsSealed > 0 ? 0.08 : 0.0) + (ev > 0 ? 0.06 : 0.0) + (evSealed > 0 ? 0.06 : 0.0) + (persons > 0 ? 0.04 : 0.0) + (missN == 0 ? 0.12 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* lit = cJSON_CreateObject();
        cJSON* evv = cJSON_CreateObject();
        cJSON* wk = cJSON_CreateObject();
        cJSON* vols = cJSON_CreateObject();
        cJSON_AddNumberToObject(lit, "documents", docs);
        cJSON_AddNumberToObject(lit, "sealed", docsSealed);
        cJSON_AddNumberToObject(evv, "evidence", ev);
        cJSON_AddNumberToObject(evv, "sealed", evSealed);
        cJSON_AddNumberToObject(evv, "noHash", evNoHash);
        cJSON_AddNumberToObject(evv, "noCustody", evNoCustody);
        cJSON_AddNumberToObject(evv, "rejected", evRejected);
        cJSON_AddNumberToObject(wk, "persons", persons);
        cJSON_AddNumberToObject(wk, "personsWithoutRole", personsNoRole);
        cJSON_AddNumberToObject(wk, "measures", measures);
        cJSON_AddNumberToObject(wk, "openDeadlines", openDl);
        cJSON_AddNumberToObject(wk, "overdueDeadlines", overdueDl);
        cJSON_AddNumberToObject(wk, "meetings", meetings);
        cJSON_AddNumberToObject(wk, "meetingsWithoutMinutes", meetNoMin);
        cJSON_AddItemToObject(vols, "litigation", lit);
        cJSON_AddItemToObject(vols, "evidence", evv);
        cJSON_AddItemToObject(vols, "work", wk);
        cJSON_AddItemToObject(c, "volumes", vols);
        cJSON_AddItemToObject(c, "missing", missing);
        cJSON_AddNumberToObject(c, "missingCount", missN);
        cJSON_AddStringToObject(c, "note", "目录/页码/装订需人工完成；移送必须人工审批");
        ASug(a, "DOSSIER_PLAN", c, a->conf);
    }
    return 1;
}

/* ===================== 16. 监督评查 ===================== */
static int AgSupervision(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "监督", "评查", "超期", "退回", "整改", "审计" };
    char audit[256] = "";
    int aok = AuditVerify(audit, (int)sizeof(audit));
    int overdue = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int returned = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='RETURNED'", a->cid);
    int rejected = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status='REJECTED'", a->cid);
    int nohash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int noCustody = DInt1("SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", a->cid);
    int cancelled = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='CANCELLED'", a->cid);
    int failedTasks = DInt1("SELECT COUNT(*) FROM agent_tasks WHERE case_id=? AND status='FAILED'", a->cid);
    int ext = 0, extNoReason = 0;
    cJSON* issues = cJSON_CreateArray();
    int issueN = 0;
    int up;

    if (HasTable("deadline_events")) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COUNT(*), SUM(CASE WHEN COALESCE(e.detail,'') LIKE '%理由%' THEN 0 ELSE 1 END) FROM deadline_events e JOIN deadlines d ON d.id=e.deadline_id WHERE d.case_id=? AND e.action='EXTENDED'", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { ext = S.column_int(st, 0); extNoReason = S.column_int(st, 1); }
            S.finalize(st);
        }
    }
    if (!aok) { cJSON_AddItemToArray(issues, cJSON_CreateString(audit)); issueN++; }
    if (overdue > 0) { char m[96]; _snprintf(m, sizeof(m), "期限超期 %d 项", overdue); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (returned > 0) { char m[96]; _snprintf(m, sizeof(m), "文书退回 %d 份", returned); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (rejected > 0) { char m[96]; _snprintf(m, sizeof(m), "证据驳回 %d 项", rejected); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (nohash > 0) { char m[96]; _snprintf(m, sizeof(m), "证据缺哈希 %d 项", nohash); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (noCustody > 0) { char m[96]; _snprintf(m, sizeof(m), "证据缺保管链 %d 项", noCustody); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (ext > 0) { char m[128]; _snprintf(m, sizeof(m), "期限延期 %d 次（缺理由记录 %d）", ext, extNoReason); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (cancelled > 0) { char m[96]; _snprintf(m, sizeof(m), "作废文书 %d 份", cancelled); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    if (failedTasks > 0) { char m[96]; _snprintf(m, sizeof(m), "Agent 任务失败 %d 个", failedTasks); cJSON_AddItemToArray(issues, cJSON_CreateString(m)); issueN++; }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "审计链：%s\n", audit);
    AOut(a, "超期期限 %d · 退回文书 %d · 驳回证据 %d · 缺哈希 %d · 缺保管链 %d\n", overdue, returned, rejected, nohash, noCustody);
    AOut(a, "期限延期 %d 次（缺理由 %d）· 作废文书 %d · Agent 失败任务 %d · 问题合计 %d 项\n", ext, extNoReason, cancelled, failedTasks, issueN);
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (!aok) AFind(a, "high", "audit", "审计链校验失败：%s", audit);
    if (overdue > 0) AFind(a, "high", "deadlines", "%d 项期限超期未处置", overdue);
    if (returned > 0) AFind(a, "medium", "documents", "%d 份文书被退回未整改", returned);
    if (rejected > 0) AFind(a, "medium", "evidence", "%d 项证据被驳回未补正", rejected);
    if (nohash > 0) AFind(a, "high", "evidence", "%d 项证据缺哈希", nohash);
    if (noCustody > 0) AFind(a, "medium", "evidence", "%d 项证据缺保管链", noCustody);
    if (extNoReason > 0) AFind(a, "medium", "deadline_events", "%d 次期限延期无理由记录", extNoReason);
    if (failedTasks > 0) AFind(a, "low", "agent_tasks", "%d 个 Agent 任务失败需重跑", failedTasks);
    if (issueN == 0) AFind(a, "info", "supervision", "未发现程序与数据质量问题（审计链完整，%s）", audit);

    a->conf = ConfClamp(0.62 + (aok ? 0.10 : 0.0) + issueN * 0.02 + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddBoolToObject(c, "auditOk", aok ? 1 : 0);
        cJSON_AddStringToObject(c, "auditMessage", audit);
        cJSON_AddNumberToObject(c, "overdue", overdue);
        cJSON_AddNumberToObject(c, "returnedDocs", returned);
        cJSON_AddNumberToObject(c, "rejectedEvidence", rejected);
        cJSON_AddNumberToObject(c, "noHash", nohash);
        cJSON_AddNumberToObject(c, "noCustody", noCustody);
        cJSON_AddNumberToObject(c, "extensions", ext);
        cJSON_AddNumberToObject(c, "extensionsWithoutReason", extNoReason);
        cJSON_AddNumberToObject(c, "cancelledDocs", cancelled);
        cJSON_AddNumberToObject(c, "failedTasks", failedTasks);
        cJSON_AddItemToObject(c, "issues", issues);
        cJSON_AddNumberToObject(c, "issueCount", issueN);
        ASug(a, "QUALITY_ASSESSMENT", c, a->conf);
    }
    return 1;
}

/* ===================== 17. 指挥辅助 ===================== */
static int AgCommand(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "指挥", "派发", "处置", "优先", "风险", "等级" };
    int open = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", a->cid);
    int overdue = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int soon24 = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at>=datetime('now','localtime') AND due_at<datetime('now','localtime','+24 hours')", a->cid);
    int nohash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int review = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='REVIEW'", a->cid);
    int rejected = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status='REJECTED'", a->cid);
    int failedTasks = DInt1("SELECT COUNT(*) FROM agent_tasks WHERE case_id=? AND status='FAILED'", a->cid);
    int persons = DInt1("SELECT COUNT(*) FROM case_persons WHERE case_id=?", a->cid);
    int risk = overdue * 30 + nohash * 15 + review * 8 + rejected * 10 + failedTasks * 5 + (ci->ok && strcmp(ci->sev, "CRITICAL") == 0 ? 20 : (ci->ok && strcmp(ci->sev, "HIGH") == 0 ? 10 : 0));
    char overList[200] = "";
    cJSON* prios = cJSON_CreateArray();
    int pn = 0;
    int up;

    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT node_type,due_at FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime') ORDER BY due_at LIMIT 4", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, a->cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) { AddCsv(overList, (int)sizeof(overList), Txt1(st, 0)); }
            S.finalize(st);
        }
    }
    if (overdue > 0) {
        cJSON* p = cJSON_CreateObject();
        char d[200]; _snprintf(d, sizeof(d), "%d 项期限超期（%s）", overdue, overList);
        cJSON_AddStringToObject(p, "key", "OVERDUE_DEADLINE"); cJSON_AddStringToObject(p, "level", "high"); cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    if (nohash > 0) {
        cJSON* p = cJSON_CreateObject();
        char d[96]; _snprintf(d, sizeof(d), "%d 项证据缺哈希，存在完整性风险", nohash);
        cJSON_AddStringToObject(p, "key", "EVIDENCE_HASH_GAP"); cJSON_AddStringToObject(p, "level", "high"); cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    if (review > 0) {
        cJSON* p = cJSON_CreateObject();
        char d[96]; _snprintf(d, sizeof(d), "%d 份文书待审核", review);
        cJSON_AddStringToObject(p, "key", "DOC_REVIEW"); cJSON_AddStringToObject(p, "level", "medium"); cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    if (rejected > 0) {
        cJSON* p = cJSON_CreateObject();
        char d[96]; _snprintf(d, sizeof(d), "%d 项证据被驳回需补正", rejected);
        cJSON_AddStringToObject(p, "key", "EVIDENCE_REJECTED"); cJSON_AddStringToObject(p, "level", "medium"); cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    if (ci->ok && (strcmp(ci->sev, "CRITICAL") == 0 || strcmp(ci->sev, "HIGH") == 0)) {
        cJSON* p = cJSON_CreateObject();
        char d[96]; _snprintf(d, sizeof(d), "案件等级 %s，需优先保障资源", ci->sev);
        cJSON_AddStringToObject(p, "key", "CASE_SEVERITY"); cJSON_AddStringToObject(p, "level", "high"); cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    if (pn == 0) {
        cJSON* p = cJSON_CreateObject();
        cJSON_AddStringToObject(p, "key", "ROUTINE");
        cJSON_AddStringToObject(p, "level", "low");
        char d[160]; _snprintf(d, sizeof(d), "未发现紧急风险；未结期限 %d（24h内 %d），涉案人员 %d", open, soon24, persons);
        cJSON_AddStringToObject(p, "detail", d);
        cJSON_AddItemToArray(prios, p); pn++;
    }
    up = UpstreamFocus(a, input, kws, 6);

    AOut(a, "案件等级：%s · 状态：%s · 风险分：%d\n", ci->ok ? ci->sev : "?", ci->ok ? ci->status : "?", risk);
    AOut(a, "未结期限 %d（超期 %d / 24h内 %d）· 缺哈希 %d · 待审核文书 %d · 驳回证据 %d · 失败任务 %d · 人员 %d\n",
         open, overdue, soon24, nohash, review, rejected, failedTasks, persons);
    for (int i = 0; i < pn; i++) {
        cJSON* p = cJSON_GetArrayItem(prios, i);
        if (p) AOut(a, "派发建议 %d：[%s] %s\n", i + 1,
            cJSON_GetObjectItem(p, "level") && cJSON_IsString(cJSON_GetObjectItem(p, "level")) ? cJSON_GetObjectItem(p, "level")->valuestring : "",
            cJSON_GetObjectItem(p, "detail") && cJSON_IsString(cJSON_GetObjectItem(p, "detail")) ? cJSON_GetObjectItem(p, "detail")->valuestring : "");
    }
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (overdue > 0) AFind(a, "high", "deadlines", "%d 项期限超期：%s", overdue, overList);
    if (nohash > 0) AFind(a, "high", "evidence", "%d 项证据缺哈希，优先补正", nohash);
    if (risk > 0 && pn == 0) AFind(a, "info", "command", "当前风险分 %d", risk);

    a->conf = ConfClamp(0.50 + pn * 0.04 + (risk > 60 ? 0.10 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON_AddStringToObject(c, "caseStatus", ci->ok ? ci->status : "");
        cJSON_AddStringToObject(c, "severity", ci->ok ? ci->sev : "");
        cJSON_AddNumberToObject(c, "riskScore", risk);
        cJSON_AddNumberToObject(c, "openDeadlines", open);
        cJSON_AddNumberToObject(c, "overdue", overdue);
        cJSON_AddNumberToObject(c, "evidenceNoHash", nohash);
        cJSON_AddNumberToObject(c, "documentsInReview", review);
        cJSON_AddItemToObject(c, "priorities", prios);
        cJSON_AddStringToObject(c, "note", "派发建议需指挥员确认，不直接指挥");
        ASug(a, "DISPATCH_SUGGESTION", c, a->conf);
    }
    return 1;
}

/* ===================== 18. 培训复盘 ===================== */
static int AgTraining(Actx* a, const CaseInfo* ci, const char* input) {
    static const char* kws[] = { "培训", "复盘", "经验", "规范", "总结" };
    int ev = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=?", a->cid);
    int evSealed = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status IN ('SEALED','SUBMITTED','TESTED','NOTIFIED','TRANSFERRED','ARCHIVED')", a->cid);
    int evNoHash = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND COALESCE(hash,'')=''", a->cid);
    int evNoCustody = DInt1("SELECT COUNT(*) FROM evidence e WHERE e.case_id=? AND NOT EXISTS(SELECT 1 FROM evidence_custody c WHERE c.evidence_id=e.id)", a->cid);
    int docs = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=?", a->cid);
    int docsSealed = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status IN ('SEALED','SERVED','ARCHIVED')", a->cid);
    int returned = DInt1("SELECT COUNT(*) FROM documents WHERE case_id=? AND status='RETURNED'", a->cid);
    int rejected = DInt1("SELECT COUNT(*) FROM evidence WHERE case_id=? AND status='REJECTED'", a->cid);
    int dlTotal = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=?", a->cid);
    int dlDone = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status='DONE'", a->cid);
    int overdue = DInt1("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", a->cid);
    int events = DInt1("SELECT COUNT(*) FROM case_events WHERE case_id=?", a->cid);
    int custodyN = DInt1("SELECT COUNT(*) FROM evidence_custody WHERE evidence_id IN (SELECT id FROM evidence WHERE case_id=?)", a->cid);
    int docEvents = DInt1("SELECT COUNT(*) FROM document_events WHERE case_id=?", a->cid);
    int score = 100;
    cJSON* strengths = cJSON_CreateArray();
    cJSON* weaknesses = cJSON_CreateArray();
    int up;

    up = UpstreamFocus(a, input, kws, 5);
    if (evNoHash > 0) { int p = evNoHash * 5 > 20 ? 20 : evNoHash * 5; score -= p; char m[96]; _snprintf(m, sizeof(m), "证据哈希缺失 %d 项", evNoHash); cJSON_AddItemToArray(weaknesses, cJSON_CreateString(m)); }
    if (evNoCustody > 0) { int p = evNoCustody * 5 > 15 ? 15 : evNoCustody * 5; score -= p; char m[96]; _snprintf(m, sizeof(m), "保管链缺失 %d 项", evNoCustody); cJSON_AddItemToArray(weaknesses, cJSON_CreateString(m)); }
    if (overdue > 0) { int p = overdue * 5 > 15 ? 15 : overdue * 5; score -= p; char m[96]; _snprintf(m, sizeof(m), "期限超期 %d 项", overdue); cJSON_AddItemToArray(weaknesses, cJSON_CreateString(m)); }
    if (returned > 0) { int p = returned * 5 > 10 ? 10 : returned * 5; score -= p; char m[96]; _snprintf(m, sizeof(m), "文书退回 %d 份", returned); cJSON_AddItemToArray(weaknesses, cJSON_CreateString(m)); }
    if (rejected > 0) { int p = rejected * 5 > 10 ? 10 : rejected * 5; score -= p; char m[96]; _snprintf(m, sizeof(m), "证据驳回 %d 项", rejected); cJSON_AddItemToArray(weaknesses, cJSON_CreateString(m)); }
    if (ev > 0 && evSealed == 0) { score -= 10; cJSON_AddItemToArray(weaknesses, cJSON_CreateString("证据均未封存")); }
    if (docs > 0 && docsSealed == 0) { score -= 10; cJSON_AddItemToArray(weaknesses, cJSON_CreateString("文书均未签章/送达")); }
    if (score < 0) score = 0;
    if (custodyN > 0) { char m[96]; _snprintf(m, sizeof(m), "保管链流转 %d 条完整留痕", custodyN); cJSON_AddItemToArray(strengths, cJSON_CreateString(m)); }
    if (evSealed > 0) { char m[96]; _snprintf(m, sizeof(m), "已封存证据 %d 项", evSealed); cJSON_AddItemToArray(strengths, cJSON_CreateString(m)); }
    if (docsSealed > 0) { char m[96]; _snprintf(m, sizeof(m), "已签章/送达文书 %d 份", docsSealed); cJSON_AddItemToArray(strengths, cJSON_CreateString(m)); }
    if (overdue == 0 && dlTotal > 0) { char m[96]; _snprintf(m, sizeof(m), "期限管理规范，%d 项已完成、无超期", dlDone); cJSON_AddItemToArray(strengths, cJSON_CreateString(m)); }
    if (events > 0) { char m[96]; _snprintf(m, sizeof(m), "案件时间线记录 %d 条", events); cJSON_AddItemToArray(strengths, cJSON_CreateString(m)); }

    AOut(a, "培训复盘评分：%d/100\n", score);
    AOut(a, "案件：%s（证据 %d / 封存 %d / 文书 %d / 签章 %d / 期限 %d / 完成 %d）\n",
         ci->ok ? ci->no : "?", ev, evSealed, docs, docsSealed, dlTotal, dlDone);
    AOut(a, "程序留痕：时间线 %d 条，保管链 %d 条，文书流转 %d 条\n", events, custodyN, docEvents);
    for (int i = 0; i < cJSON_GetArraySize(strengths); i++) {
        cJSON* it = cJSON_GetArrayItem(strengths, i);
        if (it && cJSON_IsString(it)) AOut(a, "+ %s\n", it->valuestring);
    }
    for (int i = 0; i < cJSON_GetArraySize(weaknesses); i++) {
        cJSON* it = cJSON_GetArrayItem(weaknesses, i);
        if (it && cJSON_IsString(it)) AOut(a, "- 待改进：%s\n", it->valuestring);
    }
    if (up) AOut(a, "上游提示 %d 条。\n", up);

    if (score < 80) AFind(a, "medium", "training", "复盘评分 %d，需针对薄弱环节开展培训", score);
    else AFind(a, "info", "training", "复盘评分 %d，程序留痕较规范（时间线 %d 条，流转 %d 条）", score, events, docEvents);

    a->conf = ConfClamp(0.55 + (events > 0 ? 0.08 : 0.0) + (custodyN > 0 ? 0.06 : 0.0) + (dlTotal > 0 ? 0.05 : 0.0) + (up > 0 ? 0.02 : 0.0));

    {
        cJSON* c = cJSON_CreateObject();
        cJSON* metrics = cJSON_CreateObject();
        cJSON_AddNumberToObject(c, "score", score);
        cJSON_AddItemToObject(c, "strengths", strengths);
        cJSON_AddItemToObject(c, "weaknesses", weaknesses);
        cJSON_AddNumberToObject(metrics, "evidence", ev);
        cJSON_AddNumberToObject(metrics, "evidenceSealed", evSealed);
        cJSON_AddNumberToObject(metrics, "evidenceNoHash", evNoHash);
        cJSON_AddNumberToObject(metrics, "documents", docs);
        cJSON_AddNumberToObject(metrics, "documentsSealed", docsSealed);
        cJSON_AddNumberToObject(metrics, "deadlines", dlTotal);
        cJSON_AddNumberToObject(metrics, "deadlinesDone", dlDone);
        cJSON_AddNumberToObject(metrics, "overdue", overdue);
        cJSON_AddNumberToObject(metrics, "timelineEvents", events);
        cJSON_AddNumberToObject(metrics, "custodyRecords", custodyN);
        cJSON_AddNumberToObject(metrics, "documentEvents", docEvents);
        cJSON_AddItemToObject(c, "metrics", metrics);
        cJSON_AddStringToObject(c, "note", "用于培训复盘，不评价个人绩效");
        ASug(a, "TRAINING_REPORT", c, a->conf);
    }
    return 1;
}

/* ===================== 表、任务状态、黑板 ===================== */

void AgentEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS agent_blackboard("
          "case_id TEXT, agent_code TEXT, content TEXT, updated_at TEXT, PRIMARY KEY(case_id, agent_code))", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS agent_proposals("
          "id TEXT PRIMARY KEY, case_id TEXT, tool TEXT, args TEXT, status TEXT, "
          "created_at TEXT, decided_at TEXT, result TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_agent_proposals_case ON agent_proposals(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS agent_tasks(id TEXT PRIMARY KEY, agent_code TEXT, case_id TEXT, input TEXT, "
          "status TEXT, priority TEXT, output TEXT, created_at TEXT, error TEXT)", NULL, 0);
    DbRun("ALTER TABLE agent_tasks ADD COLUMN error TEXT", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS agent_suggestions(id TEXT PRIMARY KEY, task_id TEXT, type TEXT, content TEXT, confidence TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_annotations("
          "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, "
          "x REAL, y REAL, z REAL, note TEXT, created_at TEXT, "
          "media_url TEXT, media_type TEXT, thumbnail_url TEXT, observed_at TEXT, "
          "source TEXT, status TEXT, metadata TEXT)", NULL, 0);
}

static int TaskUpdate(const char* task_id, const char* status, const char* output, const char* error) {
    int rc, ch = 0;
    if (!task_id || !task_id[0]) return 0;
    if (error) {
        const char* ps[4] = { status, output ? output : "", error, task_id };
        rc = DbRunEx("UPDATE agent_tasks SET status=?, output=?, error=? WHERE id=?", ps, 4, &ch);
    } else {
        const char* ps[3] = { status, output ? output : "", task_id };
        rc = DbRunEx("UPDATE agent_tasks SET status=?, output=?, error='' WHERE id=?", ps, 3, &ch);
    }
    if (!rc) return 0;
    return ch > 0 ? 1 : 0;
}

static int TaskEnsureRunning(const char* task_id, const char* code, const char* input, const char* cid) {
    char at[32];
    int exists;
    if (!task_id || !task_id[0]) return 0;
    exists = DInt1("SELECT COUNT(*) FROM agent_tasks WHERE id=?", task_id);
    if (exists == 0) {
        const char* ps[7];
        NowStr(at, sizeof(at));
        ps[0] = task_id; ps[1] = code; ps[2] = cid ? cid : ""; ps[3] = input ? input : "";
        ps[4] = "QUEUED"; ps[5] = "P2"; ps[6] = at;
        DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
    }
    {
        const char* ps[2] = { "RUNNING", task_id };
        int ch = 0;
        int rc = DbRunEx("UPDATE agent_tasks SET status=? WHERE id=?", ps, 2, &ch);
        return (rc && ch >= 1) ? 1 : 0;
    }
}

static void BlackboardSave(const char* cid, const char* code, const char* output, cJSON* findings, double conf) {
    char at[32];
    cJSON* o;
    char* js;
    if (!cid) cid = "";
    NowStr(at, sizeof(at));
    o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "agent", code);
    cJSON_AddStringToObject(o, "output", output ? output : "");
    cJSON_AddItemToObject(o, "findings", findings ? cJSON_Duplicate(findings, 1) : cJSON_CreateArray());
    cJSON_AddNumberToObject(o, "confidence", conf);
    cJSON_AddStringToObject(o, "updated_at", at);
    js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    if (!js) return;
    DbRun("INSERT INTO agent_blackboard(case_id,agent_code,content,updated_at) VALUES(?,?,?,?) "
          "ON CONFLICT(case_id,agent_code) DO UPDATE SET content=excluded.content, updated_at=excluded.updated_at",
          (const char*[]){ cid, code, js, at }, 4);
    free(js);
}

char* AgentBlackboardSummary(const char* case_id, int max_chars) {
    size_t cap;
    char* buf;
    sqlite3_stmt* st = NULL;
    if (max_chars <= 0) max_chars = 1200;
    cap = (size_t)max_chars + 2;
    buf = (char*)malloc(cap);
    if (!buf) return _strdup("");
    buf[0] = 0;
    if (!g_db) return buf;
    DbLock();
    AgentEnsureTables();
    if (S.prepare_v2(g_db,
            "SELECT agent_code,substr(content,1,900) FROM agent_blackboard WHERE case_id=? ORDER BY updated_at DESC LIMIT 8",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            char line[1024];
            int plen;
            _snprintf(line, sizeof(line), "【黑板·%s】", Txt1(st, 0));
            line[sizeof(line) - 1] = 0;
            plen = (int)strlen(line);
            if (plen < (int)sizeof(line) - 2) {
                ClipU8(Txt1(st, 1), line + plen, (int)sizeof(line) - plen - 1);
                strcat(line, "\n");
            }
            if (strlen(buf) + strlen(line) + 1 < cap) strcat(buf, line);
        }
        S.finalize(st);
    }
    DbUnlock();
    return buf;
}

/* ===================== RunAgent ===================== */

int RunAgent(const char* code, const char* input, const char* case_id, const char* task_id, char* out, int cap) {
    char* taskIdOwn = NULL;
    char codeBuf[32];
    char cid[160];
    CaseInfo ci;
    Actx a;
    int ok = 0;
    const char* theTid;
    int known = 0;

    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!code || !code[0]) return 0;

    DbLock();
    if (!g_db) { DbUnlock(); _snprintf(out, cap, "数据库未就绪"); return 0; }
    AgentEnsureTables();

    theTid = task_id;
    if (!theTid || !theTid[0]) {
        char nid[64];
        NewId("task", nid, sizeof(nid));
        taskIdOwn = _strdup(nid);
        theTid = taskIdOwn;
    }

    known = DInt1("SELECT COUNT(*) FROM agents WHERE code=? COLLATE NOCASE", code);
    if (known == 0) {
        char msg[160];
        _snprintf(msg, sizeof(msg), "未知 Agent 代码：%s", code);
        msg[sizeof(msg) - 1] = 0;
        TaskEnsureRunning(theTid, code, input, case_id);
        TaskUpdate(theTid, "FAILED", msg, msg);
        _snprintf(out, cap, "%s", msg);
        free(taskIdOwn);
        DbUnlock();
        return 0;
    }
    {
        char* realCode = DStr1("SELECT code FROM agents WHERE code=? COLLATE NOCASE LIMIT 1", code);
        if (realCode && realCode[0]) {
            ClipU8(realCode, codeBuf, (int)sizeof(codeBuf));
            code = codeBuf;
        }
        free(realCode);
    }

    ResolveCid(case_id, cid, (int)sizeof(cid));
    LoadCaseInfo(cid, &ci);

    memset(&a, 0, sizeof(a));
    a.out = out;
    a.cap = cap;
    a.task_id = theTid;
    a.cid = cid;
    a.has_case = ci.ok;
    a.findings = cJSON_CreateArray();
    a.conf = 0.5;

    if (!TaskEnsureRunning(theTid, code, input, cid)) {
        _snprintf(out, cap, "任务状态更新失败（task_id=%s）", theTid);
        if (a.findings) cJSON_Delete(a.findings);
        free(taskIdOwn);
        DbUnlock();
        return 0;
    }

    AOut(&a, "Agent：%s（%s）\n", AgentDisplayName(code), code);
    if (ci.ok) AOut(&a, "案件：%s %s（状态 %s / 类型 %s）\n", ci.no, ci.title, ci.status, ci.type);
    else if (cid[0]) AOut(&a, "案件：%s\n", cid);
    else AOut(&a, "未指定案件（未关联具体案件）：案件维度统计为空，仅对输入文本做真实规则分析。\n");
    /* 统一案件知识图谱与治理记忆摘要：让 Agent 感知节点关联、未解决冲突与过期事实 */
    if (cid[0]) {
        char* kgs = KgSummaryForContext(cid, 1100);
        if (kgs && kgs[0]) AOut(&a, "%s\n", kgs);
        free(kgs);
        /* 案件长期记忆快照注入（会议纪要/闻简动态/复核等自动积累，取 top 8） */
        {
            char* mctx = CareMemContextForCase(cid, 8, 1200);
            if (mctx && mctx[0]) AOut(&a, "%s\n", mctx);
            free(mctx);
        }
    }

    if (!strcmp(code, "intake")) ok = AgIntake(&a, &ci, input);
    else if (!strcmp(code, "filing")) ok = AgFiling(&a, &ci, input);
    else if (!strcmp(code, "intelligence")) ok = AgIntelligence(&a, &ci, input);
    else if (!strcmp(code, "portrait")) ok = AgPortrait(&a, &ci, input);
    else if (!strcmp(code, "scene")) ok = AgScene(&a, &ci, input);
    else if (!strcmp(code, "reconstruction")) ok = AgReconstruction(&a, &ci, input);
    else if (!strcmp(code, "video")) ok = AgVideo(&a, &ci, input);
    else if (!strcmp(code, "cyber")) ok = AgCyber(&a, &ci, input);
    else if (!strcmp(code, "interrogation")) ok = AgInterrogation(&a, &ci, input);
    else if (!strcmp(code, "evidence")) ok = AgEvidence(&a, &ci, input);
    else if (!strcmp(code, "finance")) ok = AgFinance(&a, &ci, input);
    else if (!strcmp(code, "property")) ok = AgProperty(&a, &ci, input);
    else if (!strcmp(code, "deadline")) ok = AgDeadline(&a, &ci, input);
    else if (!strcmp(code, "document")) ok = AgDocument(&a, &ci, input);
    else if (!strcmp(code, "dossier")) ok = AgDossier(&a, &ci, input);
    else if (!strcmp(code, "supervision")) ok = AgSupervision(&a, &ci, input);
    else if (!strcmp(code, "command")) ok = AgCommand(&a, &ci, input);
    else if (!strcmp(code, "training")) ok = AgTraining(&a, &ci, input);
    else {
        AOut(&a, "未知 Agent：%s\n", code);
        ok = 0;
    }

    if (ok) {
        BlackboardSave(cid, code, out, a.findings, a.conf);
        if (!TaskUpdate(theTid, "SUCCEEDED", out, NULL)) {
            AOut(&a, "\n[警告] 任务输出落库失败（task_id=%s）\n", theTid);
            ok = 0;
        } else {
            char detail[256];
            _snprintf(detail, sizeof(detail), "{\"agent\":\"%s\",\"confidence\":%.2f,\"suggestions\":%d}",
                      code, a.conf, a.sug_count);
            Audit("admin", "AGENT_RUN", "agent_task", theTid, detail);
        }
    }
    if (!ok) {
        if (out[0] == 0) _snprintf(out, cap, "Agent 执行失败：%s", code);
        if (out[0]) {
            /* 保留原错误输出并写回任务 */
        }
        TaskUpdate(theTid, "FAILED", out, out[0] ? out : "Agent 执行失败");
    }
    if (a.findings) cJSON_Delete(a.findings);
    free(taskIdOwn);
    DbUnlock();
    return ok;
}

/* ===================== 写操作提案 ===================== */

extern char* XzDataAction(const char* name, cJSON* args);

static const char* JStrL(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static const char* ToolToAction(const char* tool) {
    static const char* map[][2] = {
        { "case_transition", "case.transition" },
        { "create_case", "case.create" },
        { "create_person", "person.create" },
        { "link_person", "person.link" },
        { "create_evidence", "evidence.create" },
        { "evidence_transition", "evidence.transition" },
        { "create_measure", "measure.create" },
        { "complete_deadline", "deadline.done" },
        { "create_property", "property.create" },
        { "property_transition", "property.transition" },
        { "draft_document", "document.draft" },
        { "document_transition", "document.transition" },
        { "create_meeting", "meeting.create" },
        { "add_utterance", "meeting.addUtterance" },
        { "generate_minutes", "meeting.minutes" },
        { "generate_dossier", "case.dossier" },
        { "extend_deadline", "deadline.extend" },
        { "analyze_interrogation", "interrogation.analyze" },
        { "import_holidays", "legal.importHolidays" },
        { "update_scene_model", "scene.model.update" },
        /* 记录级改删与知识图谱写操作（语义工具 → data 动作） */
        { "update_case", "case.update" },
        { "update_evidence", "evidence.update" },
        { "delete_evidence", "evidence.delete" },
        { "update_person", "person.update" },
        { "delete_person", "person.delete" },
        { "update_property", "property.update" },
        { "delete_property", "property.delete" },
        { "update_document", "document.update" },
        { "delete_document", "document.delete" },
        { "update_meeting", "meeting.update" },
        { "delete_meeting", "meeting.delete" },
        { "delete_utterance", "utterance.delete" },
        { "update_deadline", "deadline.update" },
        { "delete_deadline", "deadline.delete" },
        { "kg_add_fact", "kg.fact" },
        { "kg_rebuild", "kg.rebuild" },
        { "kg_resolve_conflict", "kg.resolve" }
    };
    if (!tool) return NULL;
    for (int i = 0; i < (int)(sizeof(map) / sizeof(map[0])); i++)
        if (!strcmp(tool, map[i][0])) return map[i][1];
    if (strchr(tool, '.')) return tool;
    return NULL;
}

static void InferProposalCase(const char* tool, cJSON* args, char* out, int cap) {
    const char* cid;
    const char* id;
    char* r = NULL;
    out[0] = 0;
    if (!args) return;
    cid = JStrL(args, "case_id");
    if (cid[0]) { ClipU8(cid, out, cap); return; }
    id = JStrL(args, "id");
    if (!id[0]) id = JStrL(args, "meeting_id");
    if (!id[0] || !tool) return;
    if (!strcmp(tool, "case_transition") || !strcmp(tool, "generate_dossier"))
        r = DStr1("SELECT id FROM cases WHERE id=?", id);
    else if (!strcmp(tool, "evidence_transition"))
        r = DStr1("SELECT case_id FROM evidence WHERE id=?", id);
    else if (!strcmp(tool, "complete_deadline") || !strcmp(tool, "extend_deadline"))
        r = DStr1("SELECT case_id FROM deadlines WHERE id=?", id);
    else if (!strcmp(tool, "document_transition"))
        r = DStr1("SELECT case_id FROM documents WHERE id=?", id);
    else if (!strcmp(tool, "property_transition"))
        r = DStr1("SELECT case_id FROM properties WHERE id=?", id);
    else if (!strcmp(tool, "add_utterance") || !strcmp(tool, "generate_minutes") || !strcmp(tool, "analyze_interrogation"))
        r = DStr1("SELECT case_id FROM meetings WHERE id=?", id);
    else if (!strcmp(tool, "update_case"))
        r = DStr1("SELECT id FROM cases WHERE id=?", id);
    else if (!strcmp(tool, "update_evidence") || !strcmp(tool, "delete_evidence"))
        r = DStr1("SELECT case_id FROM evidence WHERE id=?", id);
    else if (!strcmp(tool, "update_document") || !strcmp(tool, "delete_document"))
        r = DStr1("SELECT case_id FROM documents WHERE id=?", id);
    else if (!strcmp(tool, "update_property") || !strcmp(tool, "delete_property"))
        r = DStr1("SELECT case_id FROM properties WHERE id=?", id);
    else if (!strcmp(tool, "update_meeting") || !strcmp(tool, "delete_meeting") || !strcmp(tool, "delete_utterance"))
        r = DStr1("SELECT case_id FROM meetings WHERE id=?", id);
    else if (!strcmp(tool, "update_deadline") || !strcmp(tool, "delete_deadline"))
        r = DStr1("SELECT case_id FROM deadlines WHERE id=?", id);
    if (r && r[0]) ClipU8(r, out, cap);
    free(r);
}

int AgentProposalCreate(const char* tool, const char* args_json, const char* case_id, char* out, int cap) {
    char id[64], at[32], cid[160];
    cJSON* args = NULL;
    int ok;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!tool || !tool[0]) { _snprintf(out, cap, "缺少工具名称"); return 0; }
    if (!ToolToAction(tool)) { _snprintf(out, cap, "不支持的写工具：%s", tool); return 0; }
    if (args_json && args_json[0]) {
        args = cJSON_Parse(args_json);
        if (!args || !cJSON_IsObject(args)) {
            if (args) cJSON_Delete(args);
            _snprintf(out, cap, "提案参数不是有效 JSON 对象");
            return 0;
        }
    }
    DbLock();
    if (!g_db) { DbUnlock(); if (args) cJSON_Delete(args); _snprintf(out, cap, "数据库未就绪"); return 0; }
    AgentEnsureTables();
    InferProposalCase(tool, args, cid, (int)sizeof(cid));
    if (!cid[0] && case_id && case_id[0]) ClipU8(case_id, cid, (int)sizeof(cid));
    NewId("prop", id, sizeof(id));
    NowStr(at, sizeof(at));
    ok = DbRun("INSERT INTO agent_proposals(id,case_id,tool,args,status,created_at,decided_at,result) VALUES(?,?,?,?,?,?,'','')",
               (const char*[]){ id, cid, tool, args_json ? args_json : "{}", "pending", at }, 6);
    if (ok) Audit("助手", "AGENT_PROPOSAL_CREATED", "agent_proposal", id, tool);
    DbUnlock();
    if (args) cJSON_Delete(args);
    if (!ok) { _snprintf(out, cap, "生成待确认提案失败"); return 0; }
    _snprintf(out, cap,
              "已生成待确认提案 id=%s，需人工确认后执行（工具=%s%s%s）。批准前不会修改任何业务数据。",
              id, tool, cid[0] ? "，案件=" : "", cid[0] ? cid : "");
    return 1;
}

char* AgentProposalsJson(const char* case_id, const char* status) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (!root || !arr) { if (root) cJSON_Delete(root); if (arr) cJSON_Delete(arr); return _strdup("{\"ok\":false,\"message\":\"内存不足\"}"); }
    DbLock();
    AgentEnsureTables();
    if (g_db && S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(tool,''),COALESCE(args,''),COALESCE(status,''),"
            "COALESCE(created_at,''),COALESCE(decided_at,''),COALESCE(result,'') FROM agent_proposals "
            "WHERE (?1='' OR case_id=?1) AND (?2='' OR status=?2) ORDER BY created_at DESC, rowid DESC LIMIT 100",
            -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, status ? status : "", -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddStringToObject(o, "id", Txt1(st, 0));
            cJSON_AddStringToObject(o, "case_id", Txt1(st, 1));
            cJSON_AddStringToObject(o, "tool", Txt1(st, 2));
            cJSON_AddStringToObject(o, "args", Txt1(st, 3));
            cJSON_AddStringToObject(o, "status", Txt1(st, 4));
            cJSON_AddStringToObject(o, "created_at", Txt1(st, 5));
            cJSON_AddStringToObject(o, "decided_at", Txt1(st, 6));
            cJSON_AddStringToObject(o, "result", Txt1(st, 7));
            cJSON_AddItemToArray(arr, o);
        }
        S.finalize(st);
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddItemToObject(root, "proposals", arr);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    }
}

/* 校验操作人：必须为 users 表中存在的 account 或 name（当前登录用户即 users 账号）。
 * 空/未提供时默认 admin（同样需存在于 users）。失败返回 0 并写 err="无效操作人"。 */
static int ValidateProposalActor(const char* actor, char* out, int cap, char* err, int ecap) {
    char buf[128] = { 0 };
    const char* src = actor ? actor : "";
    while (*src == ' ' || *src == '\t') src++;
    size_t n = strlen(src);
    while (n > 0 && (src[n - 1] == ' ' || src[n - 1] == '\t')) n--;
    if (n == 0) {
        _snprintf(buf, sizeof(buf), "admin");
    } else if (n >= sizeof(buf)) {
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "无效操作人");
        return 0;
    } else {
        memcpy(buf, src, n);
        buf[n] = 0;
    }
    for (const char* q = buf; *q; q++) {
        unsigned char c = (unsigned char)*q;
        if (c < 0x20 || c == 0x7f) {
            if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "无效操作人");
            return 0;
        }
    }
    char* hit = DbScalar("SELECT id FROM users WHERE account=? OR name=? LIMIT 1",
                         (const char*[]){ buf, buf }, 2);
    int ok = (hit && hit[0]);
    free(hit);
    if (!ok) {
        if (err && ecap > 0) _snprintf(err, (size_t)ecap, "%s", "无效操作人");
        return 0;
    }
    if (out && cap > 0) {
        _snprintf(out, (size_t)cap, "%s", buf);
        out[cap - 1] = 0;
    }
    return 1;
}

void AgentRecoverStaleProposals(void) {
    char at[32];
    if (!g_db) return;
    NowStr(at, sizeof(at));
    DbLock();
    AgentEnsureTables();
    {
        char* ids[256];
        int n = 0;
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id FROM agent_proposals WHERE status='executing' AND "
                "(decided_at IS NULL OR decided_at='' OR decided_at <= datetime('now','localtime','-10 minutes')) LIMIT 256",
                -1, &st, NULL) == SQLITE_OK) {
            while (S.step(st) == SQLITE_ROW) {
                const char* v = Txt1(st, 0);
                if (v && v[0] && n < 256) ids[n++] = _strdup(v);
            }
            S.finalize(st);
        }
        for (int i = 0; i < n; i++) {
            int ch = 0;
            int rc = DbRunEx("UPDATE agent_proposals SET status='failed', decided_at=?, result=? WHERE id=? AND status='executing'",
                             (const char*[]){ at, "启动恢复：执行超时（>10 分钟）已回滚为 failed，请重新发起", ids[i] }, 3, &ch);
            if (rc && ch > 0) {
                Audit("system", "AGENT_PROPOSAL_STALE_FAILED", "agent_proposal", ids[i], "启动恢复回滚 executing 遗留提案");
            }
            free(ids[i]);
        }
    }
    DbUnlock();
}

char* AgentProposalDecideJson(const char* id, int approve, const char* actor) {
    cJSON* root = cJSON_CreateObject();
    char* tool = NULL, *args = NULL, *caseId = NULL, *status = NULL;
    char at[32];
    char theActor[128] = { 0 };
    char ckptId[96] = "";
    int okFlag = 0;
    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    if (!id || !id[0]) {
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "message", "缺少提案 id");
        goto finish;
    }
    DbLock();
    if (!g_db) {
        DbUnlock();
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "message", "数据库未就绪");
        goto finish;
    }
    AgentEnsureTables();
    /* 操作人绑定：未知/伪造 actor 一律拒绝（确认与拒绝两条路径一致） */
    {
        char aerr[64] = { 0 };
        if (!ValidateProposalActor(actor, theActor, (int)sizeof(theActor), aerr, (int)sizeof(aerr))) {
            DbUnlock();
            cJSON_AddBoolToObject(root, "ok", 0);
            cJSON_AddStringToObject(root, "code", "E_BAD_ACTOR");
            cJSON_AddStringToObject(root, "message", "无效操作人");
            goto finish;
        }
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(tool,''),COALESCE(args,''),COALESCE(case_id,''),COALESCE(status,'') FROM agent_proposals WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                tool = _strdup(Txt1(st, 0));
                args = _strdup(Txt1(st, 1));
                caseId = _strdup(Txt1(st, 2));
                status = _strdup(Txt1(st, 3));
            }
            S.finalize(st);
        }
    }
    if (!status) {
        DbUnlock();
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "message", "提案不存在");
        goto finish;
    }
    if (strcmp(status, "pending") != 0) {
        DbUnlock();
        cJSON_AddBoolToObject(root, "ok", 0);
        cJSON_AddStringToObject(root, "code", "E_PROPOSAL_BUSY");
        cJSON_AddStringToObject(root, "message", "提案已处理或正在执行");
        goto finish;
    }
    /* 确认前校验提案关联案件真实存在 */
    if (caseId && caseId[0]) {
        char* cex = DbScalar("SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1",
                             (const char*[]){ caseId, caseId }, 2);
        int exists = (cex && cex[0]);
        free(cex);
        if (!exists) {
            DbUnlock();
            cJSON_AddBoolToObject(root, "ok", 0);
            cJSON_AddStringToObject(root, "code", "E_CASE_NOT_FOUND");
            cJSON_AddStringToObject(root, "message", "案件不存在");
            goto finish;
        }
    }
    NowStr(at, sizeof(at));
    /* 原子占位（防 TOCTOU/并发重复执行）：仅 pending -> executing 的请求可继续 */
    {
        int ch_claim = 0;
        int rc = DbRunEx("UPDATE agent_proposals SET status='executing', decided_at=? WHERE id=? AND status='pending'",
                         (const char*[]){ at, id }, 2, &ch_claim);
        if (!rc || ch_claim != 1) {
            DbUnlock();
            cJSON_AddBoolToObject(root, "ok", 0);
            cJSON_AddStringToObject(root, "code", "E_PROPOSAL_BUSY");
            cJSON_AddStringToObject(root, "message", "提案已处理或正在执行");
            goto finish;
        }
    }
    if (!approve) {
        const char* ps[3] = { at, "人工拒绝", id };
        int ch_rej = 0;
        int rc = DbRunEx("UPDATE agent_proposals SET status='rejected', decided_at=?, result=? WHERE id=? AND status='executing'",
                         ps, 3, &ch_rej);
        if (rc && ch_rej > 0) {
            Audit(theActor, "AGENT_PROPOSAL_REJECTED", "agent_proposal", id, tool ? tool : "");
            cJSON_AddBoolToObject(root, "ok", 1);
            cJSON_AddStringToObject(root, "status", "rejected");
            cJSON_AddStringToObject(root, "message", "提案已拒绝，未执行任何写操作");
        } else {
            cJSON_AddBoolToObject(root, "ok", 0);
            cJSON_AddStringToObject(root, "message", "提案状态更新失败");
        }
        DbUnlock();
        goto finish;
    }
    /* 批准：真实执行对应写操作（复用 XzDataAction 实现），并审计 */
    {
        const char* act = ToolToAction(tool);
        /* 行动账本：执行前记录目标记录 before 快照与回滚规格（不可回滚工具也留痕） */
        {
            char* ck = SystemCheckpointForProposal(id, caseId ? caseId : "", tool ? tool : "", args ? args : "{}");
            if (ck) {
                _snprintf(ckptId, sizeof(ckptId), "%s", ck);
                ckptId[sizeof(ckptId) - 1] = 0;
                free(ck);
            }
        }
        cJSON* aj = (args && args[0]) ? cJSON_Parse(args) : cJSON_CreateObject();
        char outbuf[4096];
        int execOk = 0;
        char msg[2048] = "";
        outbuf[0] = 0;
        if (!act) {
            _snprintf(msg, sizeof(msg), "不支持的提案工具：%s", tool ? tool : "");
        } else if (!aj) {
            _snprintf(msg, sizeof(msg), "提案参数不是有效 JSON");
        } else {
            /* 参数适配：与 main.c 工具到动作的字段映射保持一致 */
            if (!strcmp(tool, "add_utterance") || !strcmp(tool, "generate_minutes")) {
                const char* mid = JStrL(aj, "meeting_id");
                if (mid[0] && !JStrL(aj, "id")[0]) cJSON_AddStringToObject(aj, "id", mid);
            } else if (!strcmp(tool, "generate_dossier")) {
                const char* cid = JStrL(aj, "case_id");
                if (cid[0] && !JStrL(aj, "id")[0]) cJSON_AddStringToObject(aj, "id", cid);
            } else if (!strcmp(tool, "analyze_interrogation")) {
                const char* mid = JStrL(aj, "meeting_id");
                if (mid[0] && !JStrL(aj, "id")[0]) cJSON_AddStringToObject(aj, "id", mid);
            }
            /* 释放全局锁执行审批工具（内部可能触发 AI/视觉等外部网络调用，
             * 不得长时间持锁；XzDataAction 内部按需细粒度加锁） */
            DbUnlock();
            {
                char* js = XzDataAction(act, aj);
                if (js) {
                    cJSON* r = cJSON_Parse(js);
                    if (r) {
                        cJSON* okj = cJSON_GetObjectItem(r, "ok");
                        cJSON* mj = cJSON_GetObjectItem(r, "message");
                        execOk = okj && cJSON_IsTrue(okj);
                        if (mj && cJSON_IsString(mj) && mj->valuestring) ClipU8(mj->valuestring, msg, (int)sizeof(msg));
                        cJSON_Delete(r);
                    } else {
                        ClipU8(js, msg, (int)sizeof(msg));
                    }
                    free(js);
                } else {
                    _snprintf(msg, sizeof(msg), "写操作执行失败");
                }
            }
            DbLock();
        }
        if (aj) cJSON_Delete(aj);
        {
            /* 仅回收本请求占用的 executing 状态；失败写 result 并置 failed（不自动重试，需新建提案） */
            const char* newSt = execOk ? "approved" : "failed";
            const char* ps[4] = { newSt, at, msg[0] ? msg : (execOk ? "已执行" : "执行失败"), id };
            int ch_app = 0;
            int rc = DbRunEx("UPDATE agent_proposals SET status=?, decided_at=?, result=? WHERE id=? AND status='executing'",
                             ps, 4, &ch_app);
            if (rc && ch_app > 0) {
                Audit(theActor, execOk ? "AGENT_PROPOSAL_APPROVED" : "AGENT_PROPOSAL_FAILED", "agent_proposal", id, tool ? tool : "");
                okFlag = execOk;
                cJSON_AddBoolToObject(root, "ok", execOk ? 1 : 0);
                cJSON_AddStringToObject(root, "status", newSt);
                cJSON_AddStringToObject(root, "message", msg[0] ? msg : (execOk ? "提案已批准并执行" : "执行失败"));
                if (caseId && caseId[0]) cJSON_AddStringToObject(root, "case_id", caseId);
                if (ckptId[0]) cJSON_AddStringToObject(root, "checkpoint_id", ckptId);
            } else {
                cJSON_AddBoolToObject(root, "ok", 0);
                cJSON_AddStringToObject(root, "message", "提案状态更新失败");
            }
        }
    }
    DbUnlock();

finish:
    (void)okFlag;
    free(tool); free(args); free(caseId); free(status);
    {
        char* s = cJSON_PrintUnformatted(root);
        cJSON_Delete(root);
        return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    }
}

const char* AgentDisplayName(const char* code) {
    if (!code) return "?";
    if (!strcmp(code, "intake")) return "接处警";
    if (!strcmp(code, "filing")) return "受立案";
    if (!strcmp(code, "intelligence")) return "情报";
    if (!strcmp(code, "portrait")) return "画像";
    if (!strcmp(code, "scene")) return "勘查";
    if (!strcmp(code, "reconstruction")) return "重建";
    if (!strcmp(code, "video")) return "视频";
    if (!strcmp(code, "cyber")) return "电子数据";
    if (!strcmp(code, "interrogation")) return "审讯";
    if (!strcmp(code, "evidence")) return "证据";
    if (!strcmp(code, "finance")) return "资金";
    if (!strcmp(code, "property")) return "财物";
    if (!strcmp(code, "deadline")) return "期限";
    if (!strcmp(code, "document")) return "文书";
    if (!strcmp(code, "dossier")) return "组卷";
    if (!strcmp(code, "supervision")) return "监督";
    if (!strcmp(code, "command")) return "指挥";
    if (!strcmp(code, "training")) return "培训";
    return code;
}

