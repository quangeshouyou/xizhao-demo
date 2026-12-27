/* scripts/test_case_review.c - 案件卷宗六维审查引擎自测
 * 5 个场景：
 *   1. 完整合规卷宗 → 高分、无 critical
 *   2. 缺哈希 + 未封存即移送
 *   3. 超期 / 临期 / 完成无依据 / 重复期限节点
 *   4. 已移送无起诉意见书 + 立案/不予立案并存
 *   5. 七何要素缺失文本 + 会议待办无责任人/期限
 * 另测：非法 JSON / 顶层非对象 / 空输入 / 无数据（数据不足 finding，不假满分）、
 *       维度元数据 JSON、finding 实体 id 关联。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "case_review.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static void FmtUtc(char* buf, size_t cap, time_t t) {
    struct tm* tm = gmtime(&t);
    strftime(buf, cap, "%Y-%m-%d %H:%M:%S", tm);
}

static cJSON* AddObj(cJSON* arr) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddItemToArray(arr, o);
    return o;
}

static cJSON* NewInput(void) {
    cJSON* root = cJSON_CreateObject();
    return root;
}

static void AddEvidence(cJSON* root, const char* id, const char* code, const char* status,
                        const char* hash, const char* desc, const char* collected) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "evidences");
    cJSON* e;
    if (!arr) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(root, "evidences", arr);
    }
    e = AddObj(arr);
    cJSON_AddStringToObject(e, "id", id);
    cJSON_AddStringToObject(e, "code", code ? code : "");
    cJSON_AddStringToObject(e, "type", "物证");
    cJSON_AddStringToObject(e, "status", status);
    cJSON_AddStringToObject(e, "hash", hash);
    cJSON_AddStringToObject(e, "description", desc);
    cJSON_AddStringToObject(e, "collected_at", collected);
}

static void AddDoc(cJSON* root, const char* id, const char* type, const char* title,
                   const char* status, const char* content, const char* created) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "documents");
    cJSON* d;
    if (!arr) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(root, "documents", arr);
    }
    d = AddObj(arr);
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddStringToObject(d, "type", type);
    cJSON_AddStringToObject(d, "title", title);
    cJSON_AddStringToObject(d, "status", status);
    cJSON_AddStringToObject(d, "content", content);
    cJSON_AddStringToObject(d, "created_at", created);
}

static void AddDeadline(cJSON* root, const char* id, const char* node_type,
                        const char* due_at, const char* status, const char* basis) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "deadlines");
    cJSON* d;
    if (!arr) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(root, "deadlines", arr);
    }
    d = AddObj(arr);
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddStringToObject(d, "node_type", node_type);
    cJSON_AddStringToObject(d, "due_at", due_at);
    cJSON_AddStringToObject(d, "status", status);
    cJSON_AddStringToObject(d, "legal_basis", basis);
}

static void AddPerson(cJSON* root, const char* id, const char* name, const char* role) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "persons");
    cJSON* p;
    if (!arr) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(root, "persons", arr);
    }
    p = AddObj(arr);
    cJSON_AddStringToObject(p, "id", id);
    cJSON_AddStringToObject(p, "name", name);
    cJSON_AddStringToObject(p, "role", role);
}

static void AddMeasure(cJSON* root, const char* id, const char* type, const char* status, const char* start) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "measures");
    cJSON* m;
    if (!arr) {
        arr = cJSON_CreateArray();
        cJSON_AddItemToObject(root, "measures", arr);
    }
    m = AddObj(arr);
    cJSON_AddStringToObject(m, "id", id);
    cJSON_AddStringToObject(m, "type", type);
    cJSON_AddStringToObject(m, "status", status);
    cJSON_AddStringToObject(m, "start_at", start);
}

static void SetCase(cJSON* root, const char* id, const char* case_no, const char* type,
                    const char* title, const char* status, const char* summary, const char* occurred_at) {
    cJSON* c = cJSON_GetObjectItemCaseSensitive(root, "case");
    if (!c) {
        c = cJSON_CreateObject();
        cJSON_AddItemToObject(root, "case", c);
    }
    cJSON_AddStringToObject(c, "id", id);
    cJSON_AddStringToObject(c, "case_no", case_no);
    cJSON_AddStringToObject(c, "type", type);
    cJSON_AddStringToObject(c, "title", title);
    cJSON_AddStringToObject(c, "status", status);
    cJSON_AddStringToObject(c, "summary", summary);
    cJSON_AddStringToObject(c, "occurred_at", occurred_at);
    cJSON_AddStringToObject(c, "owner", "李警官");
}

static int FindFindingIn(cJSON* res, const char* rule, const char* detail_substr,
                         const char* idkey, const char* idval, cJSON** out) {
    cJSON* dims = cJSON_GetObjectItemCaseSensitive(res, "dimensions");
    cJSON* dim;
    if (!dims) return 0;
    cJSON_ArrayForEach(dim, dims) {
        cJSON* fs = cJSON_GetObjectItemCaseSensitive(dim, "findings");
        cJSON* f;
        cJSON_ArrayForEach(f, fs) {
            cJSON* r = cJSON_GetObjectItemCaseSensitive(f, "rule_id");
            if (!r || !cJSON_IsString(r) || strcmp(r->valuestring, rule) != 0) continue;
            if (detail_substr && *detail_substr) {
                cJSON* det = cJSON_GetObjectItemCaseSensitive(f, "detail");
                if (!det || !cJSON_IsString(det) || !strstr(det->valuestring, detail_substr)) continue;
            }
            if (idkey && idval) {
                cJSON* idv = cJSON_GetObjectItemCaseSensitive(f, idkey);
                int hit = 0;
                if (idv && cJSON_IsString(idv)) hit = strcmp(idv->valuestring, idval) == 0;
                else if (idv && cJSON_IsArray(idv)) {
                    cJSON* it;
                    cJSON_ArrayForEach(it, idv) {
                        if (cJSON_IsString(it) && strcmp(it->valuestring, idval) == 0) { hit = 1; break; }
                    }
                }
                if (!hit) continue;
            }
            if (out) *out = f;
            return 1;
        }
    }
    return 0;
}

static int HasFinding(cJSON* res, const char* rule, const char* detail_substr,
                      const char* idkey, const char* idval) {
    return FindFindingIn(res, rule, detail_substr, idkey, idval, NULL);
}

static int CountSeverity(cJSON* res, const char* sev) {
    int n = 0;
    cJSON* dims = cJSON_GetObjectItemCaseSensitive(res, "dimensions");
    cJSON* dim;
    cJSON_ArrayForEach(dim, dims) {
        cJSON* fs = cJSON_GetObjectItemCaseSensitive(dim, "findings");
        cJSON* f;
        cJSON_ArrayForEach(f, fs) {
            cJSON* s = cJSON_GetObjectItemCaseSensitive(f, "severity");
            if (s && cJSON_IsString(s) && strcmp(s->valuestring, sev) == 0) n++;
        }
    }
    return n;
}

static int GetScore(cJSON* res) {
    cJSON* s = cJSON_GetObjectItemCaseSensitive(res, "score");
    return (s && cJSON_IsNumber(s)) ? s->valueint : -1;
}

/* 运行输入的 cJSON 对象，返回解析后的结果对象（调用方 cJSON_Delete） */
static int RunInput(cJSON* input, cJSON** out_res, char** out_err) {
    char* text = cJSON_PrintUnformatted(input);
    char* resText = NULL;
    char* err = NULL;
    int rc = CaseReviewRun(text, &resText, &err);
    free(text);
    if (out_res) *out_res = resText ? cJSON_Parse(resText) : NULL;
    if (out_err) *out_err = err;
    else CaseReviewFree(err);
    CaseReviewFree(resText);
    return rc;
}

static const char* H64 =
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

/* ------------------------------------------------------------------ */
/* 场景 1：完整合规卷宗                                                */
/* ------------------------------------------------------------------ */
static void TestScenario1(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    cJSON* mt;
    cJSON* actions;
    cJSON* act;
    cJSON* utts;
    cJSON* u;
    char due[64];
    int rc;

    printf("\n[场景1] 完整合规卷宗\n");
    SetCase(in, "CASE-001", "XZ2024001", "刑事案件", "张三盗窃案", "已移送审查起诉",
            "2024年5月1日凌晨，犯罪嫌疑人张三在北京市朝阳区某小区停车场，利用事先配制的钥匙撬开轿车车门，"
            "盗窃车内现金人民币5000元及手机一部，因图财起意实施上述行为。",
            "2024-05-01 08:00:00");
    AddEvidence(in, "EV-001", "E001", "已封存", H64, "现场提取的轿车车门锁芯及钥匙", "2024-05-01 10:00:00");
    AddEvidence(in, "EV-002", "E002", "已封存", H64, "停车场监控录像光盘", "2024-05-01 10:30:00");
    {
        cJSON* evs = cJSON_GetObjectItemCaseSensitive(in, "evidences");
        cJSON* e0 = cJSON_GetArrayItem(evs, 0);
        cJSON* cust = cJSON_CreateArray();
        cJSON* c1 = cJSON_CreateObject();
        cJSON* c2 = cJSON_CreateObject();
        cJSON_AddStringToObject(c1, "time", "2024-05-01 10:00:00");
        cJSON_AddStringToObject(c1, "status", "现场提取");
        cJSON_AddStringToObject(c2, "time", "2024-05-01 11:00:00");
        cJSON_AddStringToObject(c2, "status", "封存入库");
        cJSON_AddItemToArray(cust, c1);
        cJSON_AddItemToArray(cust, c2);
        cJSON_AddItemToObject(e0, "custody", cust);
    }
    AddDoc(in, "DOC-001", "立案决定书", "立案决定书", "已送达",
           "经审查，决定对张三盗窃案立案侦查。（已签章）", "2024-05-01 12:00:00");
    AddDoc(in, "DOC-002", "起诉意见书", "起诉意见书", "已签发",
           "犯罪嫌疑人张三涉嫌盗窃罪，犯罪事实清楚，证据确实充分，现将本案移送审查起诉。", "2024-05-20 09:00:00");
    AddDoc(in, "DOC-003", "证据目录", "证据目录", "已制作",
           "1. E001 轿车车门锁芯及钥匙；2. E002 停车场监控录像光盘。", "2024-05-20 09:30:00");
    FmtUtc(due, sizeof(due), time(NULL) + 7 * 86400);
    AddDeadline(in, "DL-001", "拘留", due, "进行中", "《中华人民共和国刑事诉讼法》第八十二条");
    AddMeasure(in, "M-001", "拘留", "已执行", "2024-05-01 14:00:00");
    AddPerson(in, "P-001", "张三", "犯罪嫌疑人");
    AddPerson(in, "P-002", "李四", "证人");
    {
        cJSON* mts = cJSON_CreateArray();
        mt = AddObj(mts);
        cJSON_AddStringToObject(mt, "id", "MT-001");
        cJSON_AddStringToObject(mt, "title", "案情分析会");
        cJSON_AddStringToObject(mt, "meeting_id", "MT20240501");
        cJSON_AddStringToObject(mt, "minutes_overview", "会议决定：补充调取监控录像，核实作案工具来源。");
        actions = cJSON_CreateArray();
        act = AddObj(actions);
        cJSON_AddStringToObject(act, "description", "补充调取监控录像");
        cJSON_AddStringToObject(act, "ownerName", "王警官");
        cJSON_AddStringToObject(act, "dueText", "2024-06-01前");
        cJSON_AddItemToObject(mt, "actions", actions);
        cJSON_AddItemToObject(in, "meetings", mts);
    }
    {
        utts = cJSON_CreateArray();
        u = AddObj(utts);
        cJSON_AddStringToObject(u, "meeting_id", "MT20240501");
        cJSON_AddStringToObject(u, "text", "犯罪嫌疑人张三承认于2024年5月1日凌晨在停车场利用钥匙撬车门盗窃现金和手机。");
        cJSON_AddItemToObject(in, "utterances", utts);
    }

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "合规卷宗运行成功并返回合法 JSON");
    if (res) {
        CHECK(GetScore(res) >= 90, "合规卷宗综合评分 >= 90（高分）");
        CHECK(CountSeverity(res, "critical") == 0, "合规卷宗无 critical finding");
        CHECK(CountSeverity(res, "warning") == 0, "合规卷宗无 warning finding（各规则无漏报/误报）");
        CHECK(!HasFinding(res, "PROC_MOVED_NO_OPINION", NULL, NULL, NULL), "已移送且已有起诉意见书 -> 不误报缺件");
        CHECK(!HasFinding(res, "EVID_MISSING_HASH", NULL, NULL, NULL), "证据哈希齐全 -> 不误报缺哈希");
        CHECK(!HasFinding(res, "FACT_MISSING_WHEN", NULL, NULL, NULL) &&
              !HasFinding(res, "FACT_MISSING_HOW", NULL, NULL, NULL) &&
              !HasFinding(res, "FACT_MISSING_WHY", NULL, NULL, NULL), "七何要素完整 -> 不误报要素缺失");
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 场景 2：缺哈希 + 未封存即移送                                       */
/* ------------------------------------------------------------------ */
static void TestScenario2(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    char due[64];
    int rc;

    printf("\n[场景2] 缺哈希 + 未封存即移送\n");
    SetCase(in, "CASE-002", "XZ2024002", "刑事案件", "李四诈骗案", "已移送审查起诉",
            "2024年6月1日，犯罪嫌疑人李四在上海市某区以网络投资名义诈骗被害人王某人民币3万元。",
            "2024-06-01 09:00:00");
    AddEvidence(in, "EV-201", "E101", "待封存", "", "作案使用的手机", "2024-06-01 11:00:00");
    AddDoc(in, "DOC-201", "立案决定书", "立案决定书", "已送达", "决定对李四诈骗案立案侦查（盖章）。", "2024-06-01 10:00:00");
    AddDoc(in, "DOC-202", "起诉意见书", "起诉意见书", "已签发", "现将李四诈骗案移送审查起诉。", "2024-06-10 09:00:00");
    AddDoc(in, "DOC-203", "证据目录", "证据目录", "已制作", "E101 作案使用的手机。", "2024-06-10 09:30:00");
    FmtUtc(due, sizeof(due), time(NULL) + 5 * 86400);
    AddDeadline(in, "DL-201", "拘留", due, "进行中", "《刑事诉讼法》第八十二条");
    AddPerson(in, "P-201", "李四", "犯罪嫌疑人");
    AddPerson(in, "P-202", "王某", "被害人");
    AddPerson(in, "P-203", "赵某", "证人");

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "场景2 运行成功");
    if (res) {
        CHECK(HasFinding(res, "EVID_MISSING_HASH", NULL, "evidence_ids", "EV-201"),
              "命中缺哈希 EVID_MISSING_HASH 且 evidence_ids 关联 EV-201");
        CHECK(HasFinding(res, "EVID_TRANSFER_UNSEALED", NULL, "evidence_ids", "EV-201"),
              "命中未封存移送 EVID_TRANSFER_UNSEALED 且关联 EV-201");
        {
            cJSON* f = NULL;
            CHECK(FindFindingIn(res, "EVID_MISSING_HASH", NULL, "evidence_ids", "EV-201", &f) &&
                  f && cJSON_GetObjectItemCaseSensitive(f, "severity") &&
                  strcmp(cJSON_GetObjectItemCaseSensitive(f, "severity")->valuestring, "critical") == 0,
                  "缺哈希严重级别为 critical");
        }
        CHECK(GetScore(res) < 95, "存在严重证据问题使评分下降（< 95）");
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 场景 3：超期、临期、完成无依据、重复节点                             */
/* ------------------------------------------------------------------ */
static void TestScenario3(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    time_t now = time(NULL);
    char d_over[64], d_24[64], d_72[64], d_done[64], d_dup[64];
    int rc;

    printf("\n[场景3] 超期期限 + 临近超期 + 完成无依据 + 重复节点\n");
    SetCase(in, "CASE-003", "XZ2024003", "刑事案件", "王五故意伤害案", "侦查中",
            "2024年7月1日晚，犯罪嫌疑人王五在成都市某区夜市因纠纷持棍殴打被害人，致其受伤，"
            "案发后被当场控制，作案工具木棍已提取，因泄愤实施伤害行为。",
            "2024-07-01 08:00:00");
    AddEvidence(in, "EV-301", "E301", "已封存", H64, "作案工具木棍一根", "2024-07-01 10:00:00");
    AddDoc(in, "DOC-301", "立案决定书", "立案决定书", "已送达", "决定对王五故意伤害案立案侦查（已签章）。", "2024-07-01 12:00:00");
    AddDoc(in, "DOC-302", "证据目录", "证据目录", "已制作", "E301 作案工具木棍一根。", "2024-07-01 13:00:00");
    FmtUtc(d_over, sizeof(d_over), now - 2 * 86400);
    FmtUtc(d_24, sizeof(d_24), now + 10 * 3600);
    FmtUtc(d_72, sizeof(d_72), now + 48 * 3600);
    FmtUtc(d_done, sizeof(d_done), now - 5 * 86400);
    FmtUtc(d_dup, sizeof(d_dup), now + 30 * 86400);
    AddDeadline(in, "DL-301", "拘留", d_over, "进行中", "《刑事诉讼法》第八十二条");
    AddDeadline(in, "DL-302", "逮捕", d_24, "进行中", "《刑事诉讼法》第九十一条");
    AddDeadline(in, "DL-303", "侦查羁押", d_72, "进行中", "");
    AddDeadline(in, "DL-304", "移送审查起诉", d_done, "已完成", "");
    AddDeadline(in, "DL-305", "拘留", d_dup, "进行中", "《刑事诉讼法》第八十二条");
    AddMeasure(in, "M-301", "拘留", "执行中", "2024-07-01 14:00:00");
    AddPerson(in, "P-301", "王五", "犯罪嫌疑人");

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "场景3 运行成功");
    if (res) {
        CHECK(HasFinding(res, "DL_OVERDUE", NULL, "deadline_ids", "DL-301"),
              "命中超期 DL_OVERDUE 且 deadline_ids 关联 DL-301");
        CHECK(HasFinding(res, "DL_NEAR_24H", NULL, "deadline_ids", "DL-302"),
              "命中 24h 内临期 DL_NEAR_24H 且关联 DL-302");
        CHECK(HasFinding(res, "DL_NEAR_72H", NULL, "deadline_ids", "DL-303"),
              "命中 72h 内临期 DL_NEAR_72H 且关联 DL-303");
        CHECK(HasFinding(res, "DL_NO_LEGAL_BASIS", NULL, "deadline_ids", "DL-303"),
              "命中缺少法律依据 DL_NO_LEGAL_BASIS 且关联 DL-303");
        CHECK(HasFinding(res, "DL_DONE_NO_BASIS", NULL, "deadline_ids", "DL-304"),
              "命中已完成无依据 DL_DONE_NO_BASIS 且关联 DL-304");
        CHECK(!HasFinding(res, "DL_OVERDUE", NULL, "deadline_ids", "DL-304"),
              "已完成节点即使 due_at 已过也不报超期");
        CHECK(HasFinding(res, "DL_DUPLICATE_NODE", "拘留", "deadline_ids", "DL-301") &&
              HasFinding(res, "DL_DUPLICATE_NODE", "拘留", "deadline_ids", "DL-305"),
              "重复期限节点 DL_DUPLICATE_NODE 同时关联 DL-301 与 DL-305");
        CHECK(CountSeverity(res, "critical") >= 1, "超期节点产生 critical finding");
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 场景 4：已移送无起诉意见书 + 立案/不予立案并存                      */
/* ------------------------------------------------------------------ */
static void TestScenario4(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    char due[64];
    int rc;

    printf("\n[场景4] 已移送无起诉意见书 + 立案/不予立案并存\n");
    SetCase(in, "CASE-004", "XZ2024004", "刑事案件", "赵六盗窃案", "已移送审查起诉",
            "2024年8月1日，犯罪嫌疑人赵六在广州市某区盗窃手机一部。",
            "2024-08-01 09:00:00");
    AddEvidence(in, "EV-401", "E401", "已封存", H64, "被盗手机一部", "2024-08-01 12:00:00");
    AddDoc(in, "DOC-401", "立案决定书", "立案决定书", "已立案", "决定对赵六盗窃案立案侦查（盖章）。", "2024-08-01 10:00:00");
    AddDoc(in, "DOC-402", "立案决定书", "不予立案决定书", "不予立案", "经审查，决定不予立案。", "2024-08-01 11:00:00");
    FmtUtc(due, sizeof(due), time(NULL) + 6 * 86400);
    AddDeadline(in, "DL-401", "拘留", due, "进行中", "《刑事诉讼法》第八十二条");
    AddPerson(in, "P-401", "赵六", "犯罪嫌疑人");

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "场景4 运行成功");
    if (res) {
        cJSON* f = NULL;
        CHECK(FindFindingIn(res, "PROC_MOVED_NO_OPINION", NULL, "case_id", "CASE-004", &f),
              "命中已移送无起诉意见书 PROC_MOVED_NO_OPINION 且关联 case_id CASE-004");
        CHECK(HasFinding(res, "DOC_REQUIRED_MISSING", "起诉意见书", "case_id", "CASE-004"),
              "命中必需文书缺件（起诉意见书）");
        CHECK(FindFindingIn(res, "PROC_DOC_STATUS_CONFLICT", NULL, "document_ids", "DOC-401", &f) &&
              FindFindingIn(res, "PROC_DOC_STATUS_CONFLICT", NULL, "document_ids", "DOC-402", &f),
              "命中文书状态矛盾 PROC_DOC_STATUS_CONFLICT 且同时关联 DOC-401、DOC-402");
        CHECK(CountSeverity(res, "critical") >= 2, "场景4 至少产生 2 条 critical");
        CHECK(GetScore(res) < 85, "场景4 综合评分明显下降（< 85）");
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 场景 5：七何要素缺失 + 会议待办无责任人/期限                        */
/* ------------------------------------------------------------------ */
static void TestScenario5(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    cJSON* mts;
    cJSON* mt;
    cJSON* actions;
    cJSON* act;
    char due[64];
    int rc;

    printf("\n[场景5] 事实要素缺失文本 + 会议待办无责任人\n");
    SetCase(in, "CASE-005", "XZ2024005", "刑事案件", "钱七盗窃案", "侦查中",
            "钱七在小区盗窃。", "2024-09-01 08:00:00");
    AddEvidence(in, "EV-501", "E501", "已封存", H64, "被盗手机一部", "2024-09-01 12:00:00");
    AddDoc(in, "DOC-501", "立案决定书", "立案决定书", "已签发", "决定对钱七盗窃案立案侦查（盖章）。", "2024-09-01 10:00:00");
    AddDoc(in, "DOC-502", "证据目录", "证据目录", "已制作", "E501 相关证据材料。", "2024-09-01 11:00:00");
    FmtUtc(due, sizeof(due), time(NULL) + 6 * 86400);
    AddDeadline(in, "DL-501", "拘留", due, "进行中", "《刑事诉讼法》第八十二条");
    AddPerson(in, "P-501", "钱七", "犯罪嫌疑人");
    mts = cJSON_CreateArray();
    mt = AddObj(mts);
    cJSON_AddStringToObject(mt, "id", "MT-501");
    cJSON_AddStringToObject(mt, "title", "案情研讨会");
    cJSON_AddStringToObject(mt, "meeting_id", "MT20240901");
    cJSON_AddStringToObject(mt, "minutes_overview", "会议讨论了案件下一步侦查方向。");
    actions = cJSON_CreateArray();
    act = AddObj(actions);
    cJSON_AddStringToObject(act, "description", "补充调取监控录像");
    cJSON_AddStringToObject(act, "ownerName", "");
    cJSON_AddStringToObject(act, "dueText", "");
    cJSON_AddItemToObject(mt, "actions", actions);
    cJSON_AddItemToObject(in, "meetings", mts);

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "场景5 运行成功");
    if (res) {
        CHECK(HasFinding(res, "FACT_MISSING_WHEN", NULL, "case_id", "CASE-005"), "缺失事实要素：何时");
        CHECK(HasFinding(res, "FACT_MISSING_HOW", NULL, "case_id", "CASE-005"), "缺失事实要素：如何");
        CHECK(HasFinding(res, "FACT_MISSING_WHY", NULL, "case_id", "CASE-005"), "缺失事实要素：为何");
        CHECK(HasFinding(res, "FACT_MISSING_OBJECT", NULL, "case_id", "CASE-005"), "缺失事实要素：何物");
        CHECK(!HasFinding(res, "FACT_MISSING_WHERE", NULL, NULL, NULL), "文本含“小区” -> 不误报缺失何地");
        CHECK(!HasFinding(res, "FACT_MISSING_WHO", NULL, NULL, NULL), "文本含人员姓名“钱七” -> 不误报缺失何人");
        CHECK(!HasFinding(res, "FACT_MISSING_WHAT", NULL, NULL, NULL), "文本含“盗窃” -> 不误报缺失何事");
        CHECK(HasFinding(res, "CONS_ACTION_NO_OWNER", NULL, "meeting_ids", "MT-501"),
              "命中会议待办无责任人 CONS_ACTION_NO_OWNER 且关联 meeting_ids MT-501");
        CHECK(HasFinding(res, "CONS_ACTION_NO_DUE", NULL, "meeting_ids", "MT-501"),
              "命中会议待办无期限 CONS_ACTION_NO_DUE 且关联 MT-501");
        CHECK(HasFinding(res, "CONS_ACTION_INCONSISTENT", NULL, "meeting_ids", "MT-501"),
              "命中待办未在纪要中体现 CONS_ACTION_INCONSISTENT 且关联 MT-501");
        {
            cJSON* stats = cJSON_GetObjectItemCaseSensitive(res, "stats");
            cJSON* cov = stats ? cJSON_GetObjectItemCaseSensitive(stats, "fact_elements_covered") : NULL;
            CHECK(cov && cJSON_IsNumber(cov) && cov->valueint == 3,
                  "事实要素覆盖度统计 = 3/7（何地/何人/何事）");
        }
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 非法输入 / 无数据 / 元数据                                          */
/* ------------------------------------------------------------------ */
static void TestErrorsAndEdgeCases(void) {
    char* resText = NULL;
    char* err = NULL;
    int rc;
    cJSON* res;
    char* dimsJson;

    printf("\n[边界] 非法 JSON / 无数据 / 维度元数据\n");

    rc = CaseReviewRun("{\"case\": {", &resText, &err);
    CHECK(rc != 0 && resText == NULL && err != NULL && strstr(err, "JSON") != NULL,
          "非法 JSON -> 返回错误且 err 说明 JSON 解析失败");
    CaseReviewFree(err);
    err = NULL;

    rc = CaseReviewRun("[1,2,3]", &resText, &err);
    CHECK(rc != 0 && resText == NULL && err != NULL && strstr(err, "对象") != NULL,
          "顶层为数组 -> 返回错误（顶层必须为 JSON 对象）");
    CaseReviewFree(err);
    err = NULL;

    rc = CaseReviewRun("", &resText, &err);
    CHECK(rc != 0 && resText == NULL && err != NULL, "空输入 -> 返回错误");
    CaseReviewFree(err);
    err = NULL;

    rc = CaseReviewRun("{}", &resText, &err);
    CHECK(rc == 0 && resText != NULL, "空对象 {} 仍返回结构化结果（可审查但数据不足）");
    res = resText ? cJSON_Parse(resText) : NULL;
    if (res) {
        int i, dinf = 0;
        cJSON* dims = cJSON_GetObjectItemCaseSensitive(res, "dimensions");
        cJSON* dim;
        int score = GetScore(res);
        CHECK(score >= 0 && score <= 60, "无数据时综合评分较低（<= 60，不假满分）");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "ok")), "ok 字段为 true");
        cJSON_ArrayForEach(dim, dims) {
            cJSON* fs = cJSON_GetObjectItemCaseSensitive(dim, "findings");
            cJSON* f;
            int has = 0;
            cJSON_ArrayForEach(f, fs) {
                cJSON* r = cJSON_GetObjectItemCaseSensitive(f, "rule_id");
                if (r && cJSON_IsString(r) && strstr(r->valuestring, "DATA_INSUFFICIENT")) has = 1;
            }
            if (has) dinf++;
        }
        CHECK(dinf == 6, "六个维度均输出 DATA_INSUFFICIENT 数据不足 finding");
        (void)i;
        cJSON_Delete(res);
    }
    CaseReviewFree(resText);
    resText = NULL;

    dimsJson = CaseReviewDimsJson();
    CHECK(dimsJson != NULL, "CaseReviewDimsJson 返回非空 JSON");
    if (dimsJson) {
        cJSON* arr = cJSON_Parse(dimsJson);
        CHECK(arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) == 6, "维度元数据为 6 个维度的数组");
        if (arr) cJSON_Delete(arr);
        CaseReviewFree(dimsJson);
    }
}

/* ------------------------------------------------------------------ */
/* 场景 6：多页 pages + finding 页面级定位（locations）                 */
/* ------------------------------------------------------------------ */
static void TestPageLocations(void) {
    cJSON* in = NewInput();
    cJSON* res = NULL;
    cJSON* docs;
    cJSON* doc;
    cJSON* pages;
    cJSON* pg;
    cJSON* f = NULL;
    cJSON* locs;
    cJSON* loc;
    char filler[3100];
    int rc;

    printf("\n[场景6] 多页文书页面级定位\n");
    memset(filler, 'x', 3000);
    filler[3000] = 0;

    SetCase(in, "CASE-P1", "XZ2024006", "刑事案件", "页面定位测试案", "侦查中",
            "案件概要：正在侦查中。", "2024-05-01 08:00:00");
    AddEvidence(in, "EV-P1", "E001", "已封存", H64, "现场物证", "2024-05-01 10:00:00");
    AddPerson(in, "P-P1", "张三", "犯罪嫌疑人");

    docs = cJSON_CreateArray();
    cJSON_AddItemToObject(in, "documents", docs);
    doc = cJSON_CreateObject();
    cJSON_AddStringToObject(doc, "id", "DOC-P1");
    cJSON_AddStringToObject(doc, "type", "情况说明");
    cJSON_AddStringToObject(doc, "title", "情况说明");
    cJSON_AddStringToObject(doc, "status", "已制作");
    cJSON_AddStringToObject(doc, "content", "");
    cJSON_AddStringToObject(doc, "created_at", "2024-05-02 10:00:00");
    pages = cJSON_CreateArray();
    pg = cJSON_CreateObject();
    cJSON_AddNumberToObject(pg, "page_no", 1);
    cJSON_AddStringToObject(pg, "text", filler);
    cJSON_AddItemToArray(pages, pg);
    pg = cJSON_CreateObject();
    cJSON_AddNumberToObject(pg, "page_no", 2);
    cJSON_AddStringToObject(pg, "text",
        "经核实，本案被害人陈述与证据 E999 记载不一致，需补充说明。");
    cJSON_AddItemToArray(pages, pg);
    cJSON_AddItemToObject(doc, "pages", pages);
    cJSON_AddItemToArray(docs, doc);

    rc = RunInput(in, &res, NULL);
    CHECK(rc == 0 && res != NULL, "多页文书审查运行成功");
    if (res) {
        int all_have_locs = 1;
        cJSON* dims = cJSON_GetObjectItemCaseSensitive(res, "dimensions");
        cJSON* dim;
        cJSON_ArrayForEach(dim, dims) {
            cJSON* fs = cJSON_GetObjectItemCaseSensitive(dim, "findings");
            cJSON* ff;
            cJSON_ArrayForEach(ff, fs) {
                cJSON* ls = cJSON_GetObjectItemCaseSensitive(ff, "locations");
                if (!ls || !cJSON_IsArray(ls)) all_have_locs = 0;
            }
        }
        CHECK(all_have_locs, "所有 finding 均带 locations 数组");

        if (FindFindingIn(res, "CONS_EVID_CODE_REF_UNKNOWN", "E999", NULL, NULL, &f)) {
            locs = cJSON_GetObjectItemCaseSensitive(f, "locations");
            loc = locs ? cJSON_GetArrayItem(locs, 0) : NULL;
            CHECK(loc && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(loc, "page_no")) &&
                  cJSON_GetObjectItemCaseSensitive(loc, "page_no")->valueint == 2 &&
                  cJSON_GetObjectItemCaseSensitive(loc, "document_id") &&
                  strcmp(cJSON_GetObjectItemCaseSensitive(loc, "document_id")->valuestring, "DOC-P1") == 0,
                  "第 2 页引用的未知证据编号 E999 定位到 page_no=2 / DOC-P1");
        } else {
            CHECK(0, "第 2 页引用的未知证据编号 E999 定位到 page_no=2 / DOC-P1");
        }

        if (FindFindingIn(res, "CONS_ROLE_NO_VICTIM", NULL, NULL, NULL, &f)) {
            locs = cJSON_GetObjectItemCaseSensitive(f, "locations");
            loc = locs ? cJSON_GetArrayItem(locs, 0) : NULL;
            CHECK(loc && cJSON_IsNumber(cJSON_GetObjectItemCaseSensitive(loc, "page_no")) &&
                  cJSON_GetObjectItemCaseSensitive(loc, "page_no")->valueint == 2,
                  "第 2 页“被害人”提及定位到 page_no=2（动态拼接无 2048 截断）");
        } else {
            CHECK(0, "第 2 页“被害人”提及定位到 page_no=2（动态拼接无 2048 截断）");
        }

        if (FindFindingIn(res, "DOC_REQUIRED_MISSING", NULL, NULL, NULL, &f)) {
            locs = cJSON_GetObjectItemCaseSensitive(f, "locations");
            loc = locs ? cJSON_GetArrayItem(locs, 0) : NULL;
            CHECK(loc && cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(loc, "page_no")) &&
                  cJSON_GetObjectItemCaseSensitive(loc, "locator") &&
                  strcmp(cJSON_GetObjectItemCaseSensitive(loc, "locator")->valuestring, "document") == 0,
                  "缺件类规则 page_no=null 且 locator=document");
        } else {
            CHECK(0, "缺件类规则 page_no=null 且 locator=document");
        }
        cJSON_Delete(res);
    }
    cJSON_Delete(in);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 案件卷宗六维审查引擎 测试 ===\n");

    TestScenario1();
    TestScenario2();
    TestScenario3();
    TestScenario4();
    TestScenario5();
    TestErrorsAndEdgeCases();
    TestPageLocations();

    printf("\n=== 结果：PASS %d FAIL %d ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("PASS %d FAIL 0\n", g_pass);
    return g_fail == 0 ? 0 : 1;
}
