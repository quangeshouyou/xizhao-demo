/* xz_linker.c - 犀照「跨案件串并 / 并案发现」模块（桌面/鸿蒙双端同源）
 *
 * 思路：从每起案件的真实业务表（案件/人员/证据/文书/事件/会议纪要/笔录/现场标注/长期记忆/
 * 监控结构化/资金流水/财物/入库材料）中抽取可比对的特征信号：
 *   身份证号、手机号、银行卡/资金账户、车牌、人员姓名、地点/场所、证据哈希、金额、作案手法关键词、
 *   记忆实体等；对案件两两比对，计算加权得分与置信度，生成带真实引用（案件/证据/标注/记忆 ID）
 *   的并案候选建议，支持人工确认/驳回/恢复、发起并案分析任务、导出报告、删除。
 * 全部输出基于真实数据；无 AI 依赖；阈值与权重公开可解释。
 *
 * 表：link_scans / link_candidates（幂等创建）
 * 动作：case.link.scan / candidates / list / get / confirm / reject / reopen / merge_task / report / delete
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
#include "xz_linker.h"

#define LK_MAX_SIG 260

typedef struct LkSig {
    char type[16];
    char norm[120];
    char raw[128];
    char ref[128];
    char kind[24];
    char ref2[128];
    char kind2[24];
    int weight;
} LkSig;

typedef struct LkCaseCtx {
    char id[96];
    char case_no[64];
    char title[200];
    char type[48];
    char status[32];
    char summary[600];
    char occurred_at[40];
    LkSig* sigs;
    int nsig;
} LkCaseCtx;

static void LkEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS link_scans("
          "id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', scope TEXT DEFAULT 'all', trigger TEXT DEFAULT '', "
          "status TEXT DEFAULT 'done', cases_scanned INTEGER DEFAULT 0, pairs_checked INTEGER DEFAULT 0, "
          "candidates INTEGER DEFAULT 0, summary_json TEXT DEFAULT '{}', created_by TEXT DEFAULT '', "
          "created_at TEXT DEFAULT '', finished_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_link_scans_case ON link_scans(case_id, created_at)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS link_candidates("
          "id TEXT PRIMARY KEY, scan_id TEXT DEFAULT '', pair_key TEXT UNIQUE, case_a TEXT, case_b TEXT, "
          "score REAL DEFAULT 0, confidence REAL DEFAULT 0, reasons_json TEXT DEFAULT '[]', shared_json TEXT DEFAULT '[]', "
          "refs_json TEXT DEFAULT '[]', summary TEXT DEFAULT '', status TEXT DEFAULT 'pending', note TEXT DEFAULT '', "
          "reviewed_by TEXT DEFAULT '', reviewed_at TEXT DEFAULT '', task_id TEXT DEFAULT '', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_link_cand_a ON link_candidates(case_a, status)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_link_cand_b ON link_candidates(case_b, status)", NULL, 0);
}
void XzLinkEnsureTables(void) { LkEnsureTables(); }

/* ================= 特征信号 ================= */

static void LkAddSig(LkCaseCtx* c, const char* type, const char* rawIn, const char* ref, const char* kind, int weight) {
    char raw[128], norm[120];
    int i;
    const char* p;
    int n = 0;
    int digitsType;
    if (!c || !type || !rawIn) return;
    XuClipUtf8(raw, sizeof(raw), rawIn, 120);
    /* 去首尾空白 */
    p = raw;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p == 0) return;
    {
        char tmp[128];
        XuCopy(tmp, sizeof(tmp), p);
        {
            int l = (int)strlen(tmp);
            while (l > 0 && (tmp[l - 1] == ' ' || tmp[l - 1] == '\t' || tmp[l - 1] == '\r' || tmp[l - 1] == '\n')) tmp[--l] = 0;
        }
        XuCopy(raw, sizeof(raw), tmp);
        if (!raw[0]) return;
    }
    digitsType = (!strcmp(type, "phone") || !strcmp(type, "id_no") || !strcmp(type, "bank") || !strcmp(type, "plate") ||
                  !strcmp(type, "account") || !strcmp(type, "amount") || !strcmp(type, "evhash"));
    for (p = raw; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (digitsType) {
            if (ch < 0x80 && isalnum(ch)) {
                if (n < (int)sizeof(norm) - 1) norm[n++] = (char)toupper(ch);
            } else if (!strcmp(type, "plate") && ch >= 0x80) {
                if (n < (int)sizeof(norm) - 1) norm[n++] = (char)ch;
            }
        } else {
            if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n' || ch == '-' || ch == '_') continue;
            if (ch < 0x80) {
                if (n < (int)sizeof(norm) - 1) norm[n++] = (char)tolower(ch);
            } else {
                if (n < (int)sizeof(norm) - 4) norm[n++] = (char)ch;
            }
        }
    }
    norm[n] = 0;
    if (!norm[0]) return;
    if (!digitsType && (int)strlen(norm) < 2) return;
    if (!strcmp(type, "phone") && strlen(norm) != 11) return;
    if (!strcmp(type, "id_no") && strlen(norm) != 18) return;
    if (!strcmp(type, "plate") && (strlen(norm) < 5 || strlen(norm) > 10)) return;
    if (!strcmp(type, "evhash") && strlen(norm) < 8) return;
    if (!strcmp(type, "account") && strlen(norm) < 6) return;
    for (i = 0; i < c->nsig; i++) {
        if (!strcmp(c->sigs[i].type, type) && !strcmp(c->sigs[i].norm, norm)) {
            if (ref && ref[0] && strcmp(c->sigs[i].ref, ref) != 0 && !c->sigs[i].ref2[0]) {
                XuCopy(c->sigs[i].ref2, sizeof(c->sigs[i].ref2), ref);
                XuCopy(c->sigs[i].kind2, sizeof(c->sigs[i].kind2), kind ? kind : "");
            }
            return;
        }
    }
    if (c->nsig >= LK_MAX_SIG) return;
    {
        LkSig* s = &c->sigs[c->nsig++];
        XuCopy(s->type, sizeof(s->type), type);
        XuCopy(s->norm, sizeof(s->norm), norm);
        XuCopy(s->raw, sizeof(s->raw), raw);
        XuCopy(s->ref, sizeof(s->ref), ref ? ref : "");
        XuCopy(s->kind, sizeof(s->kind), kind ? kind : "");
        s->ref2[0] = 0;
        s->kind2[0] = 0;
        s->weight = weight;
    }
}

/* 省份汉字（UTF-8，3 字节） */
static const char* LK_PROVS[] = {
    "京", "沪", "津", "渝", "冀", "豫", "云", "辽", "黑", "湘", "皖", "鲁", "新", "苏", "浙",
    "赣", "鄂", "桂", "甘", "晋", "蒙", "陕", "吉", "闽", "贵", "粤", "青", "藏", "川", "宁", "琼"
};
static const char* LK_METHODS[] = {
    "夜间", "凌晨", "撬锁", "撬门", "翻窗", "爬窗", "破坏监控", "断电", "尾随", "冒充", "套牌", "面包车",
    "电动车", "现金", "转账", "洗钱", "刷单", "虚假投资", "杀猪盘", "内应", "熟人", "戴手套", "口罩",
    "头盔", "毒物", "纵火", "爆炸", "麻醉", "迷药", "钓鱼", "木马", "盗刷", "克隆", "伪造",
    "合同诈骗", "冒充公检法", "养老诈骗", "婚恋", "虚拟币", "跑分", "两卡", "租车", "预谋", "踩点",
    "反侦查", "入室", "技术开锁", "盗窃", "货车", "货运"
};

/* 从一段文本抽取电话/证件/银行卡/金额/车牌/手法关键词 */
static void LkExtractText(LkCaseCtx* c, const char* text, const char* ref, const char* kind) {
    const char* p;
    int i;
    if (!c || !text || !text[0]) return;
    p = text;
    while (*p) {
        unsigned char ch = (unsigned char)*p;
        if (ch >= '0' && ch <= '9') {
            const char* start = p;
            int len = 0;
            char buf[40];
            while (*p >= '0' && *p <= '9') {
                if (len < 36) buf[len++] = *p;
                p++;
            }
            buf[len] = 0;
            if (len == 11 && buf[0] == '1' && buf[1] >= '3' && buf[1] <= '9') {
                LkAddSig(c, "phone", buf, ref, kind, 32);
            } else if (len == 18) {
                LkAddSig(c, "id_no", buf, ref, kind, 40);
            } else if (len >= 15 && len <= 19) {
                LkAddSig(c, "bank", buf, ref, kind, 30);
            } else if (len >= 4 && len <= 9) {
                const char* q = p;
                while (*q == ' ') q++;
                if ((unsigned char)q[0] == 0xE4 && (unsigned char)q[1] == 0xB8 && (unsigned char)q[2] == 0x87) {
                    /* 万 */
                    char nb[48];
                    snprintf(nb, sizeof(nb), "%sW", buf);
                    LkAddSig(c, "amount", nb, ref, kind, 10);
                } else if ((unsigned char)q[0] == 0xE5 && (unsigned char)q[1] == 0x85 && (unsigned char)q[2] == 0x83) {
                    LkAddSig(c, "amount", buf, ref, kind, 10);
                }
            }
            (void)start;
            continue;
        }
        if (ch < 0x80) {
            p++;
        } else {
            /* 车牌：省份汉字（3 字节 UTF-8）+ 大写字母 + 4~6 位字母数字 */
            int pi;
            int matchedProv = 0;
            for (pi = 0; pi < (int)(sizeof(LK_PROVS) / sizeof(LK_PROVS[0])); pi++) {
                if (!strncmp(p, LK_PROVS[pi], 3)) {
                    const char* q = p + 3;
                    if (*q >= 'A' && *q <= 'Z') {
                        const char* r = q + 1;
                        int cnt = 0;
                        char tail[10];
                        while (((*r >= 'A' && *r <= 'Z') || (*r >= '0' && *r <= '9')) && cnt < 8) { tail[cnt++] = *r; r++; }
                        if (cnt >= 4 && cnt <= 6) {
                            char plate[40];
                            tail[cnt] = 0;
                            snprintf(plate, sizeof(plate), "%s%c%s", LK_PROVS[pi], *q, tail);
                            LkAddSig(c, "plate", plate, ref, kind, 30);
                            matchedProv = 1;
                        }
                    }
                    break;
                }
            }
            if (matchedProv) p += 3;
            else p++;
        }
    }
    for (i = 0; i < (int)(sizeof(LK_METHODS) / sizeof(LK_METHODS[0])); i++) {
        if (strstr(text, LK_METHODS[i])) LkAddSig(c, "method", LK_METHODS[i], ref, kind, 10);
    }
}

static void LkAddText(LkCaseCtx* c, XuBuf* corpus, const char* text, const char* ref, const char* kind) {
    if (!text || !text[0]) return;
    if (corpus) { XuBufAdd(corpus, " | "); XuBufAdd(corpus, text); }
    LkExtractText(c, text, ref, kind);
}

static void LkMapEntityType(const char* t, const char* name, const char* ref, LkCaseCtx* c) {
    if (!name || !name[0]) return;
    if (!t) t = "";
    if (strstr(t, "person") || strstr(t, "suspect") || strstr(t, "人员") || strstr(t, "嫌疑人") || strstr(t, "姓名"))
        LkAddSig(c, "person", name, ref, "memory_entity", 26);
    else if (strstr(t, "location") || strstr(t, "address") || strstr(t, "place") || strstr(t, "地点") || strstr(t, "地址") || strstr(t, "场所") || strstr(t, "区域"))
        LkAddSig(c, "place", name, ref, "memory_entity", 18);
    else if (strstr(t, "vehicle") || strstr(t, "车辆"))
        LkAddSig(c, "vehicle", name, ref, "memory_entity", 20);
    else if (strstr(t, "phone") || strstr(t, "tel") || strstr(t, "电话"))
        LkAddSig(c, "phone", name, ref, "memory_entity", 32);
    else if (strstr(t, "org") || strstr(t, "机构") || strstr(t, "公司") || strstr(t, "organization"))
        LkAddSig(c, "entity", name, ref, "memory_entity", 12);
    else
        LkAddSig(c, "entity", name, ref, "memory_entity", 8);
}

static int LkTableHas(const char* table) {
    int ok;
    DbLock();
    ok = XuHasTableLocked(table);
    DbUnlock();
    return ok;
}

static void LkLoadCase(LkCaseCtx* c, cJSON* row) {
    XuBuf corpus;
    cJSON* arr;
    cJSON* r;
    const char* cid;
    XuBufInit(&corpus);
    XuCopy(c->id, sizeof(c->id), XuJStr(row, "id"));
    XuCopy(c->case_no, sizeof(c->case_no), XuJStr(row, "case_no"));
    XuCopy(c->title, sizeof(c->title), XuJStr(row, "title"));
    XuCopy(c->type, sizeof(c->type), XuJStr(row, "type"));
    XuCopy(c->status, sizeof(c->status), XuJStr(row, "status"));
    XuCopy(c->summary, sizeof(c->summary), XuJStr(row, "summary"));
    XuCopy(c->occurred_at, sizeof(c->occurred_at), XuJStr(row, "occurred_at"));
    cid = c->id;
    LkAddText(c, &corpus, c->summary, cid, "case");
    LkAddText(c, &corpus, c->title, cid, "case");

    arr = XuQ("SELECT p.id id,COALESCE(p.name,'') name,COALESCE(p.tags,'') tags FROM case_persons cp JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=?", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* pid = XuJStr(r, "id");
        const char* nm = XuJStr(r, "name");
        LkAddSig(c, "person", nm, pid, "person", 28);
        LkAddText(c, &corpus, nm, pid, "person");
        LkAddText(c, &corpus, XuJStr(r, "tags"), pid, "person");
    }
    cJSON_Delete(arr);

    arr = XuQ("SELECT id,COALESCE(code,'') code,COALESCE(type,'') type,COALESCE(description,'') description,COALESCE(source,'') source,COALESCE(hash,'') hash FROM evidence WHERE case_id=? ORDER BY rowid LIMIT 120", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* eid = XuJStr(r, "id");
        const char* h = XuJStr(r, "hash");
        const char* src = XuJStr(r, "source");
        if (h[0]) LkAddSig(c, "evhash", h, eid, "evidence", 45);
        LkAddText(c, &corpus, XuJStr(r, "description"), eid, "evidence");
        LkAddText(c, &corpus, XuJStr(r, "type"), eid, "evidence");
        if (src[0] && strlen(src) >= 6) LkAddSig(c, "place", src, eid, "evidence", 14);
        LkAddText(c, &corpus, src, eid, "evidence");
    }
    cJSON_Delete(arr);

    arr = XuQ("SELECT id,COALESCE(type,'') type,COALESCE(title,'') title,substr(COALESCE(content,''),1,1200) content FROM documents WHERE case_id=? ORDER BY rowid LIMIT 30", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* did = XuJStr(r, "id");
        LkAddText(c, &corpus, XuJStr(r, "title"), did, "document");
        LkAddText(c, &corpus, XuJStr(r, "content"), did, "document");
    }
    cJSON_Delete(arr);

    arr = XuQ("SELECT COALESCE(kind,'') kind,COALESCE(detail,'') detail FROM case_events WHERE case_id=? ORDER BY seq LIMIT 150", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        char evRef[96], k[64];
        snprintf(k, sizeof(k), "%s", XuJStr(r, "kind"));
        snprintf(evRef, sizeof(evRef), "event:%s", k);
        LkAddText(c, &corpus, XuJStr(r, "detail"), evRef, "case_event");
    }
    cJSON_Delete(arr);

    arr = XuQ("SELECT m.id id,COALESCE(m.title,'') title,COALESCE(mi.overview,'') overview,COALESCE(mi.topics,'') topics,COALESCE(mi.decisions,'') decisions,COALESCE(mi.actions,'') actions FROM meetings m LEFT JOIN minutes mi ON mi.meeting_id=m.id WHERE m.case_id=? LIMIT 20", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* mid = XuJStr(r, "id");
        LkAddText(c, &corpus, XuJStr(r, "title"), mid, "meeting");
        LkAddText(c, &corpus, XuJStr(r, "overview"), mid, "minutes");
        LkAddText(c, &corpus, XuJStr(r, "topics"), mid, "minutes");
        LkAddText(c, &corpus, XuJStr(r, "decisions"), mid, "minutes");
        LkAddText(c, &corpus, XuJStr(r, "actions"), mid, "minutes");
    }
    cJSON_Delete(arr);
    arr = XuQ("SELECT u.id id,COALESCE(u.text,'') text FROM utterances u JOIN meetings m ON m.id=u.meeting_id WHERE m.case_id=? LIMIT 200", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) LkAddText(c, &corpus, XuJStr(r, "text"), XuJStr(r, "id"), "utterance");
    cJSON_Delete(arr);

    arr = XuQ("SELECT id,COALESCE(kind,'') kind,COALESCE(label,'') label,COALESCE(note,'') note,COALESCE(metadata,'') metadata,COALESCE(observed_at,'') observed_at FROM scene_annotations WHERE case_id=? ORDER BY rowid LIMIT 120", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* aid = XuJStr(r, "id");
        const char* lbl = XuJStr(r, "label");
        LkAddText(c, &corpus, lbl, aid, "annotation");
        LkAddText(c, &corpus, XuJStr(r, "note"), aid, "annotation");
        LkAddText(c, &corpus, XuJStr(r, "metadata"), aid, "annotation");
        if (lbl[0] && strlen(lbl) >= 6) LkAddSig(c, "place", lbl, aid, "annotation", 15);
    }
    cJSON_Delete(arr);

    if (LkTableHas("memory_items")) {
        arr = XuQ("SELECT id,COALESCE(title,'') title,COALESCE(summary,'') summary,substr(COALESCE(content,''),1,1000) content,COALESCE(entities,'') entities FROM memory_items WHERE case_id=? AND COALESCE(status,'active')='active' ORDER BY rowid DESC LIMIT 80", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* mid = XuJStr(r, "id");
            LkAddText(c, &corpus, XuJStr(r, "title"), mid, "memory_item");
            LkAddText(c, &corpus, XuJStr(r, "summary"), mid, "memory_item");
            LkAddText(c, &corpus, XuJStr(r, "content"), mid, "memory_item");
            {
                const char* ej = XuJStr(r, "entities");
                if (ej[0] == '[') {
                    cJSON* ea = cJSON_Parse(ej);
                    cJSON* e;
                    if (ea) {
                        cJSON_ArrayForEach(e, ea) {
                            const char* en = XuJStr(e, "name");
                            const char* et = XuJStr(e, "type");
                            if (en[0]) LkMapEntityType(et, en, mid, c);
                        }
                        cJSON_Delete(ea);
                    }
                }
            }
        }
        cJSON_Delete(arr);
    }
    if (LkTableHas("memory_entities")) {
        arr = XuQ("SELECT id,COALESCE(type,'') type,COALESCE(name,'') name FROM memory_entities WHERE case_id=? ORDER BY importance DESC, count DESC LIMIT 120", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* en = XuJStr(r, "name");
            LkAddText(c, &corpus, en, XuJStr(r, "id"), "memory_entity");
            LkMapEntityType(XuJStr(r, "type"), en, XuJStr(r, "id"), c);
        }
        cJSON_Delete(arr);
    }
    if (LkTableHas("memory_facts")) {
        arr = XuQ("SELECT id,COALESCE(key,'') key,COALESCE(value,'') value FROM memory_facts WHERE case_id=? AND COALESCE(status,'active')='active' LIMIT 120", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* k = XuJStr(r, "key");
            const char* v = XuJStr(r, "value");
            const char* fid = XuJStr(r, "id");
            LkAddText(c, &corpus, v, fid, "memory_fact");
            if (strstr(k, "电话") || strstr(k, "手机") || strstr(k, "phone")) LkAddSig(c, "phone", v, fid, "memory_fact", 32);
            else if (strstr(k, "身份证") || strstr(k, "证件")) LkAddSig(c, "id_no", v, fid, "memory_fact", 40);
            else if (strstr(k, "车牌")) LkAddSig(c, "plate", v, fid, "memory_fact", 30);
            else if (strstr(k, "账号") || strstr(k, "账户")) LkAddSig(c, "account", v, fid, "memory_fact", 34);
            else if (strstr(k, "地址") || strstr(k, "地点") || strstr(k, "place") || strstr(k, "address")) LkAddSig(c, "place", v, fid, "memory_fact", 18);
        }
        cJSON_Delete(arr);
    }
    if (LkTableHas("surveil_analyses")) {
        arr = XuQ("SELECT id,COALESCE(summary,'') summary,COALESCE(keywords,'') keywords,COALESCE(scene_type,'') scene_type FROM surveil_analyses WHERE case_id=? LIMIT 20", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* sid = XuJStr(r, "id");
            LkAddText(c, &corpus, XuJStr(r, "summary"), sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "keywords"), sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "scene_type"), sid, "surveillance");
        }
        cJSON_Delete(arr);
    }
    if (LkTableHas("surveil_events")) {
        arr = XuQ("SELECT id,COALESCE(description,'') description,COALESCE(location,'') location,COALESCE(actions,'') actions,COALESCE(visible_text,'') visible_text,COALESCE(persons_json,'') persons_json,COALESCE(vehicles_json,'') vehicles_json FROM surveil_events WHERE case_id=? LIMIT 80", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* sid = XuJStr(r, "id");
            const char* loc = XuJStr(r, "location");
            LkAddText(c, &corpus, XuJStr(r, "description"), sid, "surveillance");
            LkAddText(c, &corpus, loc, sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "actions"), sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "visible_text"), sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "persons_json"), sid, "surveillance");
            LkAddText(c, &corpus, XuJStr(r, "vehicles_json"), sid, "surveillance");
            if (loc[0] && strlen(loc) >= 4) LkAddSig(c, "place", loc, sid, "surveillance", 22);
        }
        cJSON_Delete(arr);
    }
    if (LkTableHas("surveil_plates")) {
        arr = XuQ("SELECT id,COALESCE(plate_no,'') plate_no FROM surveil_plates WHERE case_id=? LIMIT 80", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) if (XuJStr(r, "plate_no")[0]) LkAddSig(c, "plate", XuJStr(r, "plate_no"), XuJStr(r, "id"), "surveillance", 30);
        cJSON_Delete(arr);
    }
    if (LkTableHas("finance_transactions")) {
        arr = XuQ("SELECT id,COALESCE(account_from,'') account_from,COALESCE(account_to,'') account_to,COALESCE(amount,'') amount FROM finance_transactions WHERE case_id=? LIMIT 60", cid, NULL, NULL, 0);
        cJSON_ArrayForEach(r, arr) {
            const char* fid = XuJStr(r, "id");
            if (XuJStr(r, "account_from")[0]) LkAddSig(c, "account", XuJStr(r, "account_from"), fid, "finance", 34);
            if (XuJStr(r, "account_to")[0]) LkAddSig(c, "account", XuJStr(r, "account_to"), fid, "finance", 34);
            if (XuJStr(r, "amount")[0]) LkAddSig(c, "amount", XuJStr(r, "amount"), fid, "finance", 10);
        }
        cJSON_Delete(arr);
    }
    arr = XuQ("SELECT id,COALESCE(name,'') name,COALESCE(value,'') value FROM properties WHERE case_id=? LIMIT 30", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* pid = XuJStr(r, "id");
        if (XuJStr(r, "value")[0]) LkAddSig(c, "amount", XuJStr(r, "value"), pid, "property", 10);
        LkAddText(c, &corpus, XuJStr(r, "name"), pid, "property");
    }
    cJSON_Delete(arr);
    arr = XuQ("SELECT id,COALESCE(name,'') name,COALESCE(title,'') title,COALESCE(summary,'') summary,substr(COALESCE(extracted_text,''),1,600) text FROM ingested_files WHERE case_id=? LIMIT 30", cid, NULL, NULL, 0);
    cJSON_ArrayForEach(r, arr) {
        const char* iid = XuJStr(r, "id");
        LkAddText(c, &corpus, XuJStr(r, "title"), iid, "ingest");
        LkAddText(c, &corpus, XuJStr(r, "summary"), iid, "ingest");
        LkAddText(c, &corpus, XuJStr(r, "text"), iid, "ingest");
    }
    cJSON_Delete(arr);

    /* 全库人员姓名在案件全文中的出现（跨案同名人员） */
    {
        cJSON* gp = XuQ("SELECT id,COALESCE(name,'') name FROM persons LIMIT 500", NULL, NULL, NULL, 0);
        cJSON* g;
        cJSON_ArrayForEach(g, gp) {
            const char* nm = XuJStr(g, "name");
            if (nm[0] && strlen(nm) >= 6 && corpus.p && strstr(corpus.p, nm)) {
                LkAddSig(c, "person", nm, XuJStr(g, "id"), "person", 28);
            }
        }
        cJSON_Delete(gp);
    }
    XuBufFree(&corpus);
}

/* ================= 两两比对 ================= */

static const char* LkTypeLabel(const char* type) {
    if (!strcmp(type, "id_no")) return "身份证号";
    if (!strcmp(type, "phone")) return "电话";
    if (!strcmp(type, "bank")) return "银行卡号";
    if (!strcmp(type, "account")) return "资金账户";
    if (!strcmp(type, "plate")) return "车牌";
    if (!strcmp(type, "person")) return "关联人员";
    if (!strcmp(type, "place")) return "地点/场所";
    if (!strcmp(type, "evhash")) return "证据哈希";
    if (!strcmp(type, "method")) return "作案手法";
    if (!strcmp(type, "amount")) return "涉案金额";
    if (!strcmp(type, "vehicle")) return "车辆特征";
    if (!strcmp(type, "entity")) return "实体特征";
    return type;
}

static void LkAddRef(cJSON* refs, const char* case_id, const LkSig* s, int second) {
    const char* refid = second ? s->ref2 : s->ref;
    const char* kind = second ? s->kind2 : s->kind;
    cJSON* o;
    int i;
    if (!refid || !refid[0]) return;
    for (i = 0; i < cJSON_GetArraySize(refs); i++) {
        cJSON* e = cJSON_GetArrayItem(refs, i);
        if (!strcmp(XuJStr(e, "case_id"), case_id) && !strcmp(XuJStr(e, "id"), refid)) return;
    }
    o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "case_id", case_id);
    cJSON_AddStringToObject(o, "id", refid);
    cJSON_AddStringToObject(o, "kind", kind ? kind : "");
    cJSON_AddStringToObject(o, "value", s->raw);
    cJSON_AddItemToArray(refs, o);
}

/* 生成并入库候选；返回候选数组（已含 id/status） */
static cJSON* LkComputeCandidates(const char* scanId, LkCaseCtx* contexts, int nc, const char* focusId,
                                  int* pairsOut, cJSON** candObjsOut, const char* at) {
    cJSON* out = cJSON_CreateArray();
    int i, j;
    int pairs = 0;
    for (i = 0; i < nc; i++) {
        for (j = i + 1; j < nc; j++) {
            LkCaseCtx* A = &contexts[i];
            LkCaseCtx* B = &contexts[j];
            double score = 0;
            int methodMatches = 0;
            cJSON* shared = NULL;
            cJSON* reasons = NULL;
            cJSON* refs = NULL;
            int a, b;
            char pairKey[260];
            char idA[96], idB[96];
            double conf;
            if (focusId && focusId[0] && strcmp(focusId, A->id) && strcmp(focusId, B->id)) continue;
            pairs++;
            shared = cJSON_CreateArray();
            refs = cJSON_CreateArray();
            for (a = 0; a < A->nsig; a++) {
                for (b = 0; b < B->nsig; b++) {
                    if (strcmp(A->sigs[a].type, B->sigs[b].type)) continue;
                    if (strcmp(A->sigs[a].norm, B->sigs[b].norm)) continue;
                    if (!strcmp(A->sigs[a].type, "method")) {
                        methodMatches++;
                        {
                            cJSON* sh = cJSON_CreateObject();
                            cJSON_AddStringToObject(sh, "type", "method");
                            cJSON_AddStringToObject(sh, "label", "作案手法");
                            cJSON_AddStringToObject(sh, "value", A->sigs[a].raw);
                            cJSON_AddNumberToObject(sh, "weight", 0);
                            cJSON_AddItemToArray(shared, sh);
                        }
                    } else {
                        cJSON* sh = cJSON_CreateObject();
                        score += A->sigs[a].weight;
                        cJSON_AddStringToObject(sh, "type", A->sigs[a].type);
                        cJSON_AddStringToObject(sh, "label", LkTypeLabel(A->sigs[a].type));
                        cJSON_AddStringToObject(sh, "value", A->sigs[a].raw);
                        cJSON_AddNumberToObject(sh, "weight", A->sigs[a].weight);
                        cJSON_AddItemToArray(shared, sh);
                        LkAddRef(refs, A->id, &A->sigs[a], 0);
                        LkAddRef(refs, A->id, &A->sigs[a], 1);
                        LkAddRef(refs, B->id, &B->sigs[b], 0);
                        LkAddRef(refs, B->id, &B->sigs[b], 1);
                    }
                    break; /* 同值只匹配一次 */
                }
            }
            if (methodMatches >= 2) {
                score += (methodMatches > 5 ? 5 : methodMatches) * 10;
            } else if (methodMatches == 1) {
                /* 单一手法词不足以支撑并案 */
            }
            if (score < 18) {
                cJSON_Delete(shared);
                cJSON_Delete(refs);
                continue;
            }
            if (score > 100) score = 100;
            conf = 1.0 - exp(-score / 38.0);
            if (conf > 0.98) conf = 0.98;
            conf = floor(conf * 100.0 + 0.5) / 100.0;

            reasons = cJSON_CreateArray();
            {
                cJSON* sh;
                char line[160];
                cJSON_ArrayForEach(sh, shared) {
                    if (!strcmp(XuJStr(sh, "type"), "method")) continue;
                    if (!strcmp(XuJStr(sh, "type"), "person")) snprintf(line, sizeof(line), "关联同一人员：%s（+%d）", XuJStr(sh, "value"), (int)XuJNum(sh, "weight", 0));
                    else if (!strcmp(XuJStr(sh, "type"), "place")) snprintf(line, sizeof(line), "同一地点/场所：%s（+%d）", XuJStr(sh, "value"), (int)XuJNum(sh, "weight", 0));
                    else if (!strcmp(XuJStr(sh, "type"), "evhash")) snprintf(line, sizeof(line), "相同证据哈希：%.12s…（+%d）", XuJStr(sh, "value"), (int)XuJNum(sh, "weight", 0));
                    else snprintf(line, sizeof(line), "共享%s：%s（+%d）", XuJStr(sh, "label"), XuJStr(sh, "value"), (int)XuJNum(sh, "weight", 0));
                    cJSON_AddItemToArray(reasons, cJSON_CreateString(line));
                }
                if (methodMatches >= 2) {
                    snprintf(line, sizeof(line), "相似作案手法 %d 项重合（+%d）", methodMatches, (methodMatches > 5 ? 5 : methodMatches) * 10);
                    cJSON_AddItemToArray(reasons, cJSON_CreateString(line));
                }
            }
            if (strcmp(A->id, B->id) < 0) { XuCopy(idA, sizeof(idA), A->id); XuCopy(idB, sizeof(idB), B->id); }
            else { XuCopy(idA, sizeof(idA), B->id); XuCopy(idB, sizeof(idB), A->id); }
            snprintf(pairKey, sizeof(pairKey), "%s|%s", idA, idB);
            {
                char* shj = cJSON_PrintUnformatted(shared);
                char* rj = cJSON_PrintUnformatted(reasons);
                char* rf = cJSON_PrintUnformatted(refs);
                char summary[500], scb[24], cfb[24];
                char* existingId;
                char* existingStatus;
                char candId[64];
                snprintf(scb, sizeof(scb), "%.1f", score);
                snprintf(cfb, sizeof(cfb), "%.2f", conf);
                snprintf(summary, sizeof(summary), "案件「%s」与「%s」存在 %d 项共享特征，加权得分 %.1f，置信度 %.0f%%。主要依据：%s",
                         A->title, B->title, cJSON_GetArraySize(shared), score, conf * 100,
                         cJSON_GetArraySize(reasons) > 0 && cJSON_IsString(cJSON_GetArrayItem(reasons, 0)) ? cJSON_GetArrayItem(reasons, 0)->valuestring : "见依据列表");
                XuClipUtf8(summary, sizeof(summary), summary, 460);
                existingId = DbScalar2("SELECT id FROM link_candidates WHERE pair_key=?", pairKey, NULL);
                existingStatus = DbScalar2("SELECT COALESCE(status,'pending') FROM link_candidates WHERE pair_key=?", pairKey, NULL);
                if (existingId && existingId[0]) {
                    XuCopy(candId, sizeof(candId), existingId);
                    DbRun("UPDATE link_candidates SET scan_id=?,case_a=?,case_b=?,score=?,confidence=?,reasons_json=?,shared_json=?,refs_json=?,summary=?,updated_at=? WHERE id=?",
                          (const char*[]){ scanId, idA, idB, scb, cfb, rj ? rj : "[]", shj ? shj : "[]", rf ? rf : "[]", summary, at, candId }, 11);
                } else {
                    NewId("lkc", candId, sizeof(candId));
                    DbRun("INSERT INTO link_candidates(id,scan_id,pair_key,case_a,case_b,score,confidence,reasons_json,shared_json,refs_json,summary,status,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?, 'pending',?,?)",
                          (const char*[]){ candId, scanId, pairKey, idA, idB, scb, cfb, rj ? rj : "[]", shj ? shj : "[]", rf ? rf : "[]", summary, at, at }, 13);
                }
                {
                    cJSON* co = cJSON_CreateObject();
                    cJSON* row;
                    cJSON_AddStringToObject(co, "id", candId);
                    cJSON_AddStringToObject(co, "scan_id", scanId);
                    cJSON_AddStringToObject(co, "case_a", idA);
                    cJSON_AddStringToObject(co, "case_b", idB);
                    cJSON_AddStringToObject(co, "case_a_title", strcmp(idA, A->id) == 0 ? A->title : B->title);
                    cJSON_AddStringToObject(co, "case_b_title", strcmp(idB, A->id) == 0 ? A->title : B->title);
                    cJSON_AddNumberToObject(co, "score", score);
                    cJSON_AddNumberToObject(co, "confidence", conf);
                    cJSON_AddItemToObject(co, "reasons", cJSON_Duplicate(reasons, 1));
                    cJSON_AddItemToObject(co, "shared", cJSON_Duplicate(shared, 1));
                    cJSON_AddItemToObject(co, "refs", cJSON_Duplicate(refs, 1));
                    cJSON_AddStringToObject(co, "summary", summary);
                    if (existingStatus && existingStatus[0]) cJSON_AddStringToObject(co, "status", existingStatus);
                    else cJSON_AddStringToObject(co, "status", "pending");
                    cJSON_AddStringToObject(co, "updated_at", at);
                    row = XuQ1("SELECT COALESCE(note,'') note,COALESCE(task_id,'') task_id,COALESCE(reviewed_by,'') reviewed_by,COALESCE(reviewed_at,'') reviewed_at FROM link_candidates WHERE id=?", candId, NULL, NULL);
                    if (row) {
                        cJSON_AddStringToObject(co, "note", XuJStr(row, "note"));
                        cJSON_AddStringToObject(co, "task_id", XuJStr(row, "task_id"));
                        cJSON_AddStringToObject(co, "reviewed_by", XuJStr(row, "reviewed_by"));
                        cJSON_AddStringToObject(co, "reviewed_at", XuJStr(row, "reviewed_at"));
                        cJSON_Delete(row);
                    }
                    cJSON_AddItemToArray(out, co);
                }
                if (shj) free(shj);
                if (rj) free(rj);
                if (rf) free(rf);
                free(existingId);
                free(existingStatus);
            }
            cJSON_Delete(shared);
            cJSON_Delete(reasons);
            cJSON_Delete(refs);
        }
    }
    *pairsOut = pairs;
    *candObjsOut = out;
    return out;
}

char* XzLinkScanJson(const char* case_in, const char* actor, const char* trigger) {
    char* focusId = NULL;
    cJSON* caseRows;
    LkCaseCtx* contexts = NULL;
    int nc = 0, i;
    int pairs = 0;
    cJSON* cands = NULL;
    char scanId[64], at[32], scope[16] = "all";
    char* u = (char*)((actor && actor[0]) ? actor : "admin");
    double start = (double)GetTickCount();
    if (!g_db) return XuFail("数据库未就绪");
    LkEnsureTables();
    if (case_in && case_in[0]) {
        focusId = XuResolveCaseId(case_in);
        if (!focusId) return XuFail("案件不存在");
        XuCopy(scope, sizeof(scope), "case");
    }
    caseRows = XuQ("SELECT id,COALESCE(case_no,'') case_no,COALESCE(title,'') title,COALESCE(type,'') type,COALESCE(status,'') status,COALESCE(summary,'') summary,COALESCE(occurred_at,'') occurred_at FROM cases ORDER BY created_at LIMIT 200", NULL, NULL, NULL, 0);
    nc = cJSON_GetArraySize(caseRows);
    if (nc < 2) {
        cJSON_Delete(caseRows);
        if (focusId) free(focusId);
        return XuFail("案件数量不足 2 起，无法进行跨案件串并");
    }
    contexts = (LkCaseCtx*)calloc((size_t)nc, sizeof(LkCaseCtx));
    if (!contexts) {
        cJSON_Delete(caseRows);
        if (focusId) free(focusId);
        return XuFail("内存不足");
    }
    for (i = 0; i < nc; i++) {
        cJSON* row = cJSON_GetArrayItem(caseRows, i);
        contexts[i].sigs = (LkSig*)calloc(LK_MAX_SIG, sizeof(LkSig));
        contexts[i].nsig = 0;
        if (contexts[i].sigs) LkLoadCase(&contexts[i], row);
    }
    NowStr(at, sizeof(at));
    NewId("lks", scanId, sizeof(scanId));
    cands = LkComputeCandidates(scanId, contexts, nc, focusId, &pairs, &cands, at);
    {
        char sumJson[512];
        cJSON* sumO = cJSON_CreateObject();
        char* sj;
        cJSON_AddNumberToObject(sumO, "pairs_checked", pairs);
        cJSON_AddNumberToObject(sumO, "cases_scanned", nc);
        cJSON_AddStringToObject(sumO, "scope", scope);
        cJSON_AddStringToObject(sumO, "trigger", trigger ? trigger : "manual");
        sj = cJSON_PrintUnformatted(sumO);
        XuCopy(sumJson, sizeof(sumJson), sj ? sj : "{}");
        if (sj) free(sj);
        cJSON_Delete(sumO);
        {
            char ncb[16], pcb[16], ccb[16];
            snprintf(ncb, sizeof(ncb), "%d", nc);
            snprintf(pcb, sizeof(pcb), "%d", pairs);
            snprintf(ccb, sizeof(ccb), "%d", cJSON_GetArraySize(cands));
            DbRun("INSERT INTO link_scans(id,case_id,scope,trigger,status,cases_scanned,pairs_checked,candidates,summary_json,created_by,created_at,finished_at) VALUES(?,?,?,?, 'done',?,?,?,?,?,?,?)",
                  (const char*[]){ scanId, focusId ? focusId : "", scope, trigger ? trigger : "manual", ncb, pcb, ccb, sumJson, u, at, at }, 11);
        }
    }
    Audit(u, "LINK_SCAN", "case", focusId ? focusId : "", scanId);
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "scan_id", scanId);
        cJSON_AddStringToObject(o, "scope", scope);
        cJSON_AddStringToObject(o, "focus_case_id", focusId ? focusId : "");
        cJSON_AddStringToObject(o, "trigger", trigger ? trigger : "manual");
        cJSON_AddNumberToObject(o, "cases_scanned", nc);
        cJSON_AddNumberToObject(o, "pairs_checked", pairs);
        cJSON_AddNumberToObject(o, "candidates_count", cJSON_GetArraySize(cands));
        cJSON_AddItemToObject(o, "candidates", cands);
        cJSON_AddNumberToObject(o, "elapsed_ms", (double)GetTickCount() - start);
        cJSON_AddStringToObject(o, "method_note", "加权规则：身份证40/证据哈希45/资金账户34/电话32/银行卡30/车牌30/人员28/地点14-22/手法每项10(需≥2项,封顶50)/金额8-12；置信度=1-exp(-score/38)，阈值 score≥18");
        cJSON_AddStringToObject(o, "created_at", at);
        for (i = 0; i < nc; i++) free(contexts[i].sigs);
        free(contexts);
        cJSON_Delete(caseRows);
        if (focusId) free(focusId);
        return XuPrint(o);
    }
}

/* ================= 列表/详情 JSON ================= */

static const char* LK_SELECT =
    "SELECT c.*,COALESCE((SELECT title FROM cases WHERE id=c.case_a),'') title_a,"
    "COALESCE((SELECT case_no FROM cases WHERE id=c.case_a),'') no_a,"
    "COALESCE((SELECT title FROM cases WHERE id=c.case_b),'') title_b,"
    "COALESCE((SELECT case_no FROM cases WHERE id=c.case_b),'') no_b FROM link_candidates c";

static cJSON* LCandJson(cJSON* r) {
    cJSON* o = cJSON_CreateObject();
    cJSON* reasons = NULL;
    cJSON* shared = NULL;
    cJSON* refs = NULL;
    {
        const char* s;
        s = XuJStr(r, "reasons_json"); reasons = s[0] ? cJSON_Parse(s) : NULL;
        s = XuJStr(r, "shared_json"); shared = s[0] ? cJSON_Parse(s) : NULL;
        s = XuJStr(r, "refs_json"); refs = s[0] ? cJSON_Parse(s) : NULL;
    }
    cJSON_AddStringToObject(o, "id", XuJStr(r, "id"));
    cJSON_AddStringToObject(o, "scan_id", XuJStr(r, "scan_id"));
    cJSON_AddStringToObject(o, "pair_key", XuJStr(r, "pair_key"));
    cJSON_AddStringToObject(o, "case_a", XuJStr(r, "case_a"));
    cJSON_AddStringToObject(o, "case_b", XuJStr(r, "case_b"));
    if (cJSON_HasObjectItem(r, "title_a") || cJSON_HasObjectItem(r, "title_b")) {
        cJSON_AddStringToObject(o, "case_a_title", XuJStr(r, "title_a"));
        cJSON_AddStringToObject(o, "case_b_title", XuJStr(r, "title_b"));
        cJSON_AddStringToObject(o, "case_a_no", XuJStr(r, "no_a"));
        cJSON_AddStringToObject(o, "case_b_no", XuJStr(r, "no_b"));
    }
    cJSON_AddNumberToObject(o, "score", atof(XuJStr(r, "score")));
    cJSON_AddNumberToObject(o, "confidence", atof(XuJStr(r, "confidence")));
    if (!reasons || !cJSON_IsArray(reasons)) { if (reasons) cJSON_Delete(reasons); reasons = cJSON_CreateArray(); }
    if (!shared || !cJSON_IsArray(shared)) { if (shared) cJSON_Delete(shared); shared = cJSON_CreateArray(); }
    if (!refs || !cJSON_IsArray(refs)) { if (refs) cJSON_Delete(refs); refs = cJSON_CreateArray(); }
    cJSON_AddItemToObject(o, "reasons", reasons);
    cJSON_AddItemToObject(o, "shared", shared);
    cJSON_AddItemToObject(o, "refs", refs);
    cJSON_AddStringToObject(o, "summary", XuJStr(r, "summary"));
    cJSON_AddStringToObject(o, "status", XuJStr(r, "status"));
    cJSON_AddStringToObject(o, "note", XuJStr(r, "note"));
    cJSON_AddStringToObject(o, "reviewed_by", XuJStr(r, "reviewed_by"));
    cJSON_AddStringToObject(o, "reviewed_at", XuJStr(r, "reviewed_at"));
    cJSON_AddStringToObject(o, "task_id", XuJStr(r, "task_id"));
    cJSON_AddStringToObject(o, "created_at", XuJStr(r, "created_at"));
    cJSON_AddStringToObject(o, "updated_at", XuJStr(r, "updated_at"));
    return o;
}

static cJSON* LCandById(const char* id) {
    char sql[1200];
    cJSON* row;
    cJSON* o;
    snprintf(sql, sizeof(sql), "%s WHERE c.id=?", LK_SELECT);
    row = XuQ1(sql, id, NULL, NULL);
    if (!row) return NULL;
    o = LCandJson(row);
    cJSON_Delete(row);
    return o;
}

static void LK_CaseEventBoth(const char* a, const char* b, const char* actor, const char* kind, const char* detail) {
    XuCaseEvent(a, actor, kind, detail);
    if (b && b[0] && strcmp(a, b)) XuCaseEvent(b, actor, kind, detail);
}

/* ================= 导出报告 ================= */

static char* LK_Report(cJSON* args, const char* user) {
    const char* cidIn = XuJStr(args, "candidate_id");
    const char* caseIn = XuJStr(args, "case_id");
    const char* scanIn = XuJStr(args, "scan_id");
    char fn[128], stamp[32], at[32], absPath[512] = "", relPath[256] = "", hash[65] = "";
    XuBuf b;
    time_t tt; struct tm tmv;
    char* cid = NULL;
    cJSON* rows = NULL;
    char sql[1400];
    NowStr(at, sizeof(at));
    tt = time(NULL); localtime_s(&tmv, &tt);
    strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
    snprintf(fn, sizeof(fn), "link_%s.md", stamp);
    if (cidIn[0]) {
        snprintf(sql, sizeof(sql), "%s WHERE c.id=?", LK_SELECT);
        rows = XuQ(sql, cidIn, NULL, NULL, 0);
    } else if (scanIn[0]) {
        snprintf(sql, sizeof(sql), "%s WHERE c.scan_id=? ORDER BY c.score DESC", LK_SELECT);
        rows = XuQ(sql, scanIn, NULL, NULL, 0);
    } else if (caseIn[0]) {
        cid = XuResolveCaseId(caseIn);
        if (!cid) return XuFail("案件不存在");
        snprintf(sql, sizeof(sql), "%s WHERE (c.case_a=? OR c.case_b=?) ORDER BY c.score DESC", LK_SELECT);
        rows = XuQ(sql, cid, cid, NULL, 0);
    } else {
        snprintf(sql, sizeof(sql), "%s ORDER BY c.updated_at DESC, c.score DESC LIMIT 100", LK_SELECT);
        rows = XuQ(sql, NULL, NULL, NULL, 0);
    }
    if (!rows || cJSON_GetArraySize(rows) == 0) {
        if (rows) cJSON_Delete(rows);
        if (cid) free(cid);
        return XuFail("没有可导出的并案候选（请先执行串并扫描）");
    }
    XuBufInit(&b);
    XuBufAddF(&b, "# 跨案件串并候选报告\n\n- 生成时间：%s\n- 候选数量：%d\n- 依据：人员 / 电话 / 身份证号 / 银行卡 / 资金账户 / 车牌 / 地点 / 证据哈希 / 涉案金额 / 作案手法关键词 / 记忆实体（真实业务表）\n\n",
              at, cJSON_GetArraySize(rows));
    {
        cJSON* r;
        int n = 0;
        cJSON_ArrayForEach(r, rows) {
            cJSON* cj = LCandJson(r);
            cJSON* refs;
            cJSON* rf;
            n++;
            XuBufAddF(&b, "## %d. %s（%s） ↔ %s（%s）\n\n", n,
                      XuJStr(cj, "case_a_title"), XuJStr(cj, "case_a_no"),
                      XuJStr(cj, "case_b_title"), XuJStr(cj, "case_b_no"));
            XuBufAddF(&b, "- 候选ID：`%s`\n- 加权得分：%.1f / 100\n- 置信度：%.0f%%\n- 状态：%s\n- 摘要：%s\n\n",
                      XuJStr(cj, "id"), XuJNum(cj, "score", 0), XuJNum(cj, "confidence", 0) * 100,
                      XuJStr(cj, "status"), XuJStr(cj, "summary"));
            XuBufAdd(&b, "**共享依据**\n\n");
            {
                cJSON* rs = cJSON_GetObjectItemCaseSensitive(cj, "reasons");
                cJSON* it;
                cJSON_ArrayForEach(it, rs) if (cJSON_IsString(it)) XuBufAddF(&b, "- %s\n", it->valuestring);
            }
            XuBufAdd(&b, "\n**证据链引用**\n\n");
            refs = cJSON_GetObjectItemCaseSensitive(cj, "refs");
            cJSON_ArrayForEach(rf, refs) {
                XuBufAddF(&b, "- 案件 `%s` · %s `%s` · 特征值：%s\n", XuJStr(rf, "case_id"), XuJStr(rf, "kind"),
                          XuJStr(rf, "id"), XuJStr(rf, "value"));
            }
            XuBufAdd(&b, "\n");
            if (XuJStr(cj, "note")[0]) XuBufAddF(&b, "- 人工备注：%s\n\n", XuJStr(cj, "note"));
            cJSON_Delete(cj);
        }
    }
    XuBufAdd(&b, "---\n本报告由犀照跨案件串并引擎基于本机真实数据自动生成，候选仅为侦查线索，是否并案需办案人员依法审核决定。\n");
    Sha256Hex(b.p ? b.p : "", hash);
    XuWriteExport("link", fn, b.p ? b.p : "", absPath, sizeof(absPath), relPath, sizeof(relPath));
    Audit((user && user[0]) ? user : "admin", "LINK_EXPORT", "case", cid ? cid : "", fn);
    {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "format", "md");
        cJSON_AddStringToObject(o, "filename", fn);
        cJSON_AddStringToObject(o, "path", relPath);
        cJSON_AddStringToObject(o, "abs_path", absPath);
        cJSON_AddStringToObject(o, "sha256", hash);
        cJSON_AddStringToObject(o, "content", b.p ? b.p : "");
        cJSON_AddNumberToObject(o, "candidates", rows ? cJSON_GetArraySize(rows) : 0);
        if (cid) free(cid);
        if (rows) cJSON_Delete(rows);
        XuBufFree(&b);
        return XuPrint(o);
    }
}

/* ================= 动作分发 ================= */

char* XzLinkAction(const char* name, cJSON* args, const char* user) {
    const char* u = (user && user[0]) ? user : "admin";
    if (!name || strncmp(name, "case.link.", 10) != 0) return NULL;
    if (!g_db) return XuFail("数据库未就绪");
    LkEnsureTables();
    if (!strcmp(name, "case.link.scan") || !strcmp(name, "case.link.run")) {
        const char* cin = XuJStr(args, "case_id");
        const char* trg = XuJStr(args, "trigger");
        return XzLinkScanJson(cin[0] ? cin : NULL, u, trg[0] ? trg : "manual");
    }
    if (!strcmp(name, "case.link.candidates") || !strcmp(name, "case.link.list")) {
        const char* cin = XuJStr(args, "case_id");
        const char* stt = XuJStr(args, "status");
        int limit = XuJInt(args, "limit", 50);
        char* cid = NULL;
        cJSON* rows;
        cJSON* arr = cJSON_CreateArray();
        cJSON* r;
        char sql[1600];
        const char* p1 = NULL, *p2 = NULL, *p3 = NULL;
        if (limit < 1) limit = 1;
        if (limit > 200) limit = 200;
        snprintf(sql, sizeof(sql), "%s WHERE 1=1", LK_SELECT);
        if (!strcmp(name, "case.link.candidates") && cin[0]) {
            cid = XuResolveCaseId(cin);
            if (!cid) return XuFail("案件不存在");
            strncat(sql, " AND (c.case_a=? OR c.case_b=?)", sizeof(sql) - strlen(sql) - 1);
            p1 = cid; p2 = cid;
            if (stt[0]) { strncat(sql, " AND c.status=?", sizeof(sql) - strlen(sql) - 1); p3 = stt; }
        } else if (stt[0]) {
            strncat(sql, " AND c.status=?", sizeof(sql) - strlen(sql) - 1);
            p1 = stt;
        }
        strncat(sql, " ORDER BY CASE c.status WHEN 'pending' THEN 0 WHEN 'confirmed' THEN 1 ELSE 2 END, c.score DESC, c.updated_at DESC LIMIT ", sizeof(sql) - strlen(sql) - 1);
        {
            char lb[16];
            snprintf(lb, sizeof(lb), "%d", limit);
            strncat(sql, lb, sizeof(sql) - strlen(sql) - 1);
        }
        rows = XuQ(sql, p1, p2, p3, 0);
        cJSON_ArrayForEach(r, rows) cJSON_AddItemToArray(arr, LCandJson(r));
        cJSON_Delete(rows);
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddItemToObject(o, "candidates", arr);
            if (cid) { cJSON_AddStringToObject(o, "case_id", cid); free(cid); }
            cJSON_AddNumberToObject(o, "count", cJSON_GetArraySize(arr));
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.link.get")) {
        const char* id = XuJStr(args, "candidate_id");
        cJSON* cand;
        cJSON* o;
        if (!id[0]) id = XuJStr(args, "id");
        if (!id[0]) return XuFail("缺少 candidate_id");
        cand = LCandById(id);
        if (!cand) return XuFail("并案候选不存在");
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddItemToObject(o, "candidate", cand);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.link.scans")) {
        int limit = XuJInt(args, "limit", 20);
        cJSON* rows;
        cJSON* o;
        if (limit < 1) limit = 1;
        if (limit > 100) limit = 100;
        {
            char sql[300];
            snprintf(sql, sizeof(sql), "SELECT * FROM link_scans ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
            rows = XuQ(sql, NULL, NULL, NULL, 0);
        }
        o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddItemToObject(o, "scans", rows);
        return XuPrint(o);
    }
    if (!strcmp(name, "case.link.confirm") || !strcmp(name, "case.link.reject") || !strcmp(name, "case.link.reopen")) {
        const char* id = XuJStr(args, "candidate_id");
        const char* note = XuJStr(args, "note");
        const char* newStt = !strcmp(name, "case.link.confirm") ? "confirmed" : (!strcmp(name, "case.link.reject") ? "rejected" : "pending");
        char at[32];
        cJSON* row;
        char ca[96] = "", cb[96] = "";
        if (!id[0]) id = XuJStr(args, "id");
        if (!id[0]) return XuFail("缺少 candidate_id");
        row = XuQ1("SELECT id,COALESCE(case_a,'') case_a,COALESCE(case_b,'') case_b FROM link_candidates WHERE id=?", id, NULL, NULL);
        if (!row) return XuFail("并案候选不存在");
        XuCopy(ca, sizeof(ca), XuJStr(row, "case_a"));
        XuCopy(cb, sizeof(cb), XuJStr(row, "case_b"));
        cJSON_Delete(row);
        NowStr(at, sizeof(at));
        if (!strcmp(name, "case.link.reopen")) {
            DbRun("UPDATE link_candidates SET status='pending',note='',reviewed_by='',reviewed_at='',updated_at=? WHERE id=?", (const char*[]){ at, id }, 2);
        } else {
            DbRun("UPDATE link_candidates SET status=?,note=?,reviewed_by=?,reviewed_at=?,updated_at=? WHERE id=?",
                  (const char*[]){ newStt, note, u, at, at, id }, 6);
        }
        Audit(u, !strcmp(name, "case.link.confirm") ? "LINK_CONFIRMED" : (!strcmp(name, "case.link.reject") ? "LINK_REJECTED" : "LINK_REOPENED"), "link_candidate", id, note);
        if (strcmp(newStt, "pending")) {
            char detail[300], kind[64];
            snprintf(kind, sizeof(kind), "%s", !strcmp(newStt, "confirmed") ? "并案线索确认" : "并案线索驳回");
            snprintf(detail, sizeof(detail), "候选 %s：%s", id, note[0] ? note : (!strcmp(newStt, "confirmed") ? "人工确认存在串并关联" : "人工驳回串并关联"));
            LK_CaseEventBoth(ca, cb, u, kind, detail);
        }
        {
            cJSON* cand = LCandById(id);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "message", !strcmp(newStt, "confirmed") ? "已确认并案线索" : (!strcmp(newStt, "rejected") ? "已驳回并案线索" : "已恢复为待审核"));
            if (cand) cJSON_AddItemToObject(o, "candidate", cand);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.link.merge_task")) {
        const char* id = XuJStr(args, "candidate_id");
        cJSON* cand;
        char taskId[64], at[32], input[1500];
        const char* ca;
        const char* cb;
        int exists;
        if (!id[0]) id = XuJStr(args, "id");
        if (!id[0]) return XuFail("缺少 candidate_id");
        cand = LCandById(id);
        if (!cand) return XuFail("并案候选不存在");
        ca = XuJStr(cand, "case_a");
        cb = XuJStr(cand, "case_b");
        exists = DbInt("SELECT COUNT(*) FROM agent_tasks WHERE id=?", (const char*[]){ XuJStr(cand, "task_id") }, 1);
        if (XuJStr(cand, "task_id")[0] && exists > 0) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "task_id", XuJStr(cand, "task_id"));
            cJSON_AddStringToObject(o, "message", "该候选已发起过并案分析任务");
            cJSON_AddItemToObject(o, "candidate", cand);
            return XuPrint(o);
        }
        NowStr(at, sizeof(at));
        NewId("task", taskId, sizeof(taskId));
        {
            char* sj = cJSON_PrintUnformatted(cand);
            snprintf(input, sizeof(input), "{\"type\":\"case_link_merge\",\"candidate_id\":\"%s\",\"case_a\":\"%s\",\"case_b\":\"%s\",\"score\":%.1f,\"detail\":%s}",
                     id, ca, cb, cJSON_GetObjectItemCaseSensitive(cand, "score") ? cJSON_GetObjectItemCaseSensitive(cand, "score")->valuedouble : 0.0,
                     sj ? (strlen(sj) > 700 ? "{}" : sj) : "{}");
            if (sj) free(sj);
        }
        if (!DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)",
                   (const char*[]){ taskId, "intelligence", ca, input, "PENDING", "P1", at }, 7)) {
            cJSON_Delete(cand);
            return XuFail("并案分析任务登记失败");
        }
        DbRun("UPDATE link_candidates SET task_id=?,updated_at=? WHERE id=?", (const char*[]){ taskId, at, id }, 3);
        Audit(u, "LINK_MERGE_TASK", "link_candidate", id, taskId);
        LK_CaseEventBoth(ca, cb, u, "发起并案分析任务", id);
        cJSON_Delete(cand);
        {
            cJSON* fresh = LCandById(id);
            cJSON* o = cJSON_CreateObject();
            cJSON_AddBoolToObject(o, "ok", 1);
            cJSON_AddStringToObject(o, "task_id", taskId);
            cJSON_AddStringToObject(o, "message", "已登记并案分析任务（情报 Agent 队列）");
            if (fresh) cJSON_AddItemToObject(o, "candidate", fresh);
            return XuPrint(o);
        }
    }
    if (!strcmp(name, "case.link.report") || !strcmp(name, "case.link.export")) return LK_Report(args, u);
    if (!strcmp(name, "case.link.delete")) {
        const char* cidIn = XuJStr(args, "candidate_id");
        const char* sidIn = XuJStr(args, "scan_id");
        int ch = 0;
        if (cidIn[0]) {
            if (!DbRunEx("DELETE FROM link_candidates WHERE id=?", (const char*[]){ cidIn }, 1, &ch) || ch <= 0) return XuFail("候选不存在或删除失败");
            Audit(u, "LINK_CANDIDATE_DELETED", "link_candidate", cidIn, "");
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "candidate_id", cidIn);
                cJSON_AddStringToObject(o, "message", "并案候选已删除");
                return XuPrint(o);
            }
        }
        if (sidIn[0]) {
            DbRun("DELETE FROM link_candidates WHERE scan_id=?", (const char*[]){ sidIn }, 1);
            if (!DbRunEx("DELETE FROM link_scans WHERE id=?", (const char*[]){ sidIn }, 1, &ch) || ch <= 0) return XuFail("扫描记录不存在或删除失败");
            Audit(u, "LINK_SCAN_DELETED", "link_scan", sidIn, "");
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "scan_id", sidIn);
                cJSON_AddStringToObject(o, "message", "扫描记录及其候选已删除");
                return XuPrint(o);
            }
        }
        return XuFail("缺少 candidate_id 或 scan_id");
    }
    return NULL;
}
