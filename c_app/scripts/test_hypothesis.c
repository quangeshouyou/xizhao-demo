/* scripts/test_hypothesis.c - 假设空间与反证分析引擎自测
 * 5 个用例：
 *   1. 明确盗窃案（撬门/财物损失/监控）→ theft 支持分高、其他弱；反证清单 covered/unmet 合理；
 *      另验证支持分随命中条目增加而升高。
 *   2. 同时存在“本人转账记录”→ fraud 假设产生真实反驳引用，正常交易假设得到支持，
 *      未覆盖项（账户实名）正确；输入假设被保留；无输入时可生成非诈骗替代解释。
 *   3. 证据不足空案件 → 生成 ≥2 假设、disclaimer 存在、covered 为空不编造。
 *   4. 非法 JSON / 顶层非对象 / 空输入 → 返回错误。
 *   5. ID 引用均来自输入；片段含真实关键词；无强制入侵痕迹 + 财物损失 → 生成侵占/内部人员替代解释。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "hypothesis.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static cJSON* AddObj(cJSON* arr) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddItemToArray(arr, o);
    return o;
}

static cJSON* NewInput(const char* case_id) {
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "case_id", case_id);
    return root;
}

static void SetCase(cJSON* root, const char* title, const char* summary, const char* occurred_at) {
    cJSON* c = cJSON_GetObjectItemCaseSensitive(root, "case");
    if (!c) {
        c = cJSON_CreateObject();
        cJSON_AddItemToObject(root, "case", c);
    }
    cJSON_AddStringToObject(c, "title", title);
    cJSON_AddStringToObject(c, "summary", summary);
    cJSON_AddStringToObject(c, "occurred_at", occurred_at);
}

static void AddEvidence(cJSON* root, const char* id, const char* code, const char* type,
                        const char* status, const char* desc, const char* collected) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "evidence");
    cJSON* e;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "evidence", arr); }
    e = AddObj(arr);
    cJSON_AddStringToObject(e, "id", id);
    cJSON_AddStringToObject(e, "code", code);
    cJSON_AddStringToObject(e, "type", type);
    cJSON_AddStringToObject(e, "status", status);
    cJSON_AddStringToObject(e, "description", desc);
    cJSON_AddStringToObject(e, "collected_at", collected);
}

static void AddDoc(cJSON* root, const char* id, const char* type, const char* title,
                   const char* status, const char* content) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "documents");
    cJSON* d;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "documents", arr); }
    d = AddObj(arr);
    cJSON_AddStringToObject(d, "id", id);
    cJSON_AddStringToObject(d, "type", type);
    cJSON_AddStringToObject(d, "title", title);
    cJSON_AddStringToObject(d, "status", status);
    cJSON_AddStringToObject(d, "content", content);
}

static void AddHypothesis(cJSON* root, const char* id, const char* text, const char* type) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "hypotheses");
    cJSON* h;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "hypotheses", arr); }
    h = AddObj(arr);
    cJSON_AddStringToObject(h, "id", id);
    cJSON_AddStringToObject(h, "text", text);
    if (type) cJSON_AddStringToObject(h, "type", type);
}

static void AddUtterance(cJSON* root, const char* id, const char* text, const char* speaker) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "utterances");
    cJSON* u;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "utterances", arr); }
    u = AddObj(arr);
    cJSON_AddStringToObject(u, "id", id);
    cJSON_AddStringToObject(u, "text", text);
    cJSON_AddStringToObject(u, "speaker", speaker);
}

static void AddEvent(cJSON* root, int seq, const char* kind, const char* detail, const char* at) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "events");
    cJSON* e;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "events", arr); }
    e = AddObj(arr);
    cJSON_AddNumberToObject(e, "seq", seq);
    cJSON_AddStringToObject(e, "kind", kind);
    cJSON_AddStringToObject(e, "detail", detail);
    cJSON_AddStringToObject(e, "at", at);
}

static void AddTimeline(cJSON* root, const char* id, const char* subject, const char* predicate,
                        const char* object, double confidence) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(root, "timeline_facts");
    cJSON* t;
    if (!arr) { arr = cJSON_CreateArray(); cJSON_AddItemToObject(root, "timeline_facts", arr); }
    t = AddObj(arr);
    cJSON_AddStringToObject(t, "id", id);
    cJSON_AddStringToObject(t, "subject", subject);
    cJSON_AddStringToObject(t, "predicate", predicate);
    cJSON_AddStringToObject(t, "object", object);
    cJSON_AddNumberToObject(t, "confidence", confidence);
}

typedef char* (*HypFn)(const char*, char**);

static cJSON* RunApi(HypFn fn, cJSON* input, char** out_err, int* out_null) {
    char* text = cJSON_PrintUnformatted(input);
    char* err = NULL;
    char* resText = fn(text, &err);
    cJSON* res = resText ? cJSON_Parse(resText) : NULL;
    free(text);
    free(resText);
    if (out_null) *out_null = (res == NULL);
    if (out_err) *out_err = err;
    else free(err);
    return res;
}

static const char* GetStr(cJSON* obj, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
}

static double GetNum(cJSON* obj, const char* key) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (v && cJSON_IsNumber(v)) ? v->valuedouble : -999.0;
}

static cJSON* FindHypById(cJSON* res, const char* id) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
    cJSON* h;
    if (!arr || !id) return NULL;
    cJSON_ArrayForEach(h, arr) {
        const char* hid = GetStr(h, "id");
        if (!hid) hid = GetStr(h, "hypothesis_id");
        if (hid && strcmp(hid, id) == 0) return h;
    }
    return NULL;
}

static cJSON* FindHypByType(cJSON* res, const char* type) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
    cJSON* h;
    if (!arr || !type) return NULL;
    cJSON_ArrayForEach(h, arr) {
        const char* ht = GetStr(h, "type");
        if (ht && strcmp(ht, type) == 0) return h;
    }
    return NULL;
}

static int HasType(cJSON* res, const char* type) {
    return FindHypByType(res, type) != NULL;
}

static int HasDisclaimer(cJSON* res) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "disclaimers");
    cJSON* it;
    const char* want = "本结果仅供侦查分析参考，不构成事实认定，须人工核实";
    if (!arr || !cJSON_IsArray(arr)) return 0;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, want) == 0) return 1;
    }
    return 0;
}

static int IdInSet(const char** ids, int n, const char* val) {
    int i;
    if (!val) return 0;
    for (i = 0; i < n; i++) if (strcmp(ids[i], val) == 0) return 1;
    return 0;
}

static int CheckInArr(cJSON* arr, const char* field, const char* checkName, const char** outEvidenceId) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return 0;
    cJSON_ArrayForEach(it, arr) {
        const char* name = GetStr(it, field);
        if (name && strcmp(name, checkName) == 0) {
            if (outEvidenceId) {
                cJSON* ids = cJSON_GetObjectItemCaseSensitive(it, "evidence_ids");
                cJSON* first = ids && cJSON_IsArray(ids) ? cJSON_GetArrayItem(ids, 0) : NULL;
                *outEvidenceId = (first && cJSON_IsString(first)) ? first->valuestring : NULL;
            }
            return 1;
        }
    }
    return 0;
}

static int StrArrHas(cJSON* arr, const char* val) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return 0;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, val) == 0) return 1;
    }
    return 0;
}

/* 校验 support_items / refute_items 的 id 与 snippet 真实性 */
static int CheckItemsAuthentic(cJSON* hyp, const char* arrKey, const char** validIds, int nValid,
                               int* outCount) {
    cJSON* arr = cJSON_GetObjectItemCaseSensitive(hyp, arrKey);
    cJSON* it;
    int count = 0;
    if (!arr || !cJSON_IsArray(arr)) return 0;
    cJSON_ArrayForEach(it, arr) {
        const char* sid = GetStr(it, "source_id");
        const char* kw = GetStr(it, "keyword");
        const char* snip = GetStr(it, "snippet");
        const char* st = GetStr(it, "source_type");
        count++;
        if (!sid || !IdInSet(validIds, nValid, sid)) return 0;
        if (!kw || !*kw) return 0;
        if (!snip || !*snip || strstr(snip, kw) == NULL) return 0;
        if (!st || !*st) return 0;
    }
    if (outCount) *outCount = count;
    return 1;
}

/* ------------------------------------------------------------------ */
/* 测试 1：明确盗窃案                                                  */
/* ------------------------------------------------------------------ */
static cJSON* BuildTheftCase(void) {
    cJSON* in = NewInput("CASE-THEFT-001");
    SetCase(in, "某小区入室盗窃案",
            "2026年5月1日凌晨，被害人住宅门锁被撬，室内现金人民币8000元及手机一部被盗，小区监控拍到嫌疑人翻窗入室。",
            "2026-05-01 02:30:00");
    AddEvidence(in, "EV-T1", "E001", "物证", "已封存", "现场提取的门锁撬痕及锁芯", "2026-05-01 08:00:00");
    AddEvidence(in, "EV-T2", "E002", "电子数据", "已封存", "小区监控录像显示嫌疑人翻窗入室", "2026-05-01 08:30:00");
    AddEvidence(in, "EV-T3", "E003", "被害人陈述", "已提取", "失主陈述：现金8000元及手机被盗", "2026-05-01 09:00:00");
    AddDoc(in, "DOC-T1", "立案决定书", "立案决定书", "已送达", "决定对某小区入室盗窃案立案侦查。");
    AddUtterance(in, "U-T1", "嫌疑人供述撬门进入房间盗窃现金和手机。", "嫌疑人");
    AddEvent(in, 1, "现场勘验", "门锁有撬压痕迹，窗户被打开", "2026-05-01 08:00:00");
    AddTimeline(in, "TF-T1", "嫌疑人", "撬门进入", "被害人住宅", 0.8);
    return in;
}

static void Test1_TheftCase(void) {
    cJSON* in = BuildTheftCase();
    cJSON* res;
    cJSON* h;
    char* err = NULL;
    const char* idsT[] = {"CASE-THEFT-001", "EV-T1", "EV-T2", "EV-T3", "DOC-T1", "U-T1", "1", "TF-T1"};
    const char* evIdsT[] = {"EV-T1", "EV-T2", "EV-T3"};
    double theftSup, otherSup, theftNet, otherNet;
    int nItems = 0;

    printf("\n[测试1] 明确盗窃案（撬门/财物损失/监控）\n");

    res = RunApi(HypothesisGenerate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Generate 成功且 err=NULL");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        CHECK(cJSON_IsArray(arr) && cJSON_GetArraySize(arr) >= 2, "无输入 hypotheses 时自动生成 >= 2 条");
        h = FindHypByType(res, "theft");
        CHECK(h != NULL, "生成盗窃假设（type=theft）");
        if (h) {
            const char* text = GetStr(h, "text");
            const char* source = GetStr(h, "source");
            const char* rationale = GetStr(h, "rationale");
            CHECK(text && strstr(text, "盗窃") != NULL, "盗窃假设文本含“盗窃”");
            CHECK(source && strcmp(source, "generated") == 0, "来源标记 source=generated");
            CHECK(rationale && strstr(rationale, "命中") != NULL, "rationale 说明真实命中关键词");
        }
        h = FindHypByType(res, "embezzlement");
        CHECK(h == NULL, "存在撬门/强行进入信号时不误生成侵占替代解释");
        CHECK(HasDisclaimer(res), "Generate 输出包含免责声明");
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisEvaluate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Evaluate 成功");
    if (res) {
        CHECK(cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(res, "ok")), "ok=true");
        CHECK(HasDisclaimer(res), "Evaluate 输出包含免责声明");
        h = FindHypByType(res, "theft");
        CHECK(h != NULL, "评估结果含 theft 假设");
        if (h) {
            theftSup = GetNum(h, "support_score");
            theftNet = GetNum(h, "net_score");
            CHECK(theftSup >= 0.6, "盗窃假设 support_score >= 0.6（强支持）");
            CHECK(strcmp(GetStr(h, "status"), "strong") == 0, "盗窃假设 status=strong");
            CHECK(GetNum(h, "support_hits") >= 4, "盗窃假设命中数 >= 4");
            CHECK(CheckItemsAuthentic(h, "support_items", idsT, 8, &nItems) && nItems > 0,
                  "support_items 的 id 均来自输入且 snippet 含真实关键词");
            CHECK(CheckItemsAuthentic(h, "refute_items", idsT, 8, NULL), "refute_items 引用同样真实");
            {
                cJSON* mc = cJSON_GetObjectItemCaseSensitive(h, "missing_checks");
                CHECK(cJSON_IsArray(mc) && StrArrHas(mc, "销赃渠道"),
                      "盗窃假设 missing_checks 含未调取的“销赃渠道”");
                CHECK(!StrArrHas(mc, "监控调取") && !StrArrHas(mc, "门锁破坏痕迹"),
                      "已有监控/门锁证据的检查项不列入 missing_checks");
            }
            {
                const char* primary = GetStr(res, "primary_hypothesis_id");
                cJSON* ranking = cJSON_GetObjectItemCaseSensitive(res, "ranking");
                CHECK(primary && strcmp(primary, GetStr(h, "id")) == 0, "primary_hypothesis_id 指向 theft");
                CHECK(cJSON_IsArray(ranking) && cJSON_GetArraySize(ranking) == 2 &&
                      strcmp(cJSON_GetArrayItem(ranking, 0)->valuestring, GetStr(h, "id")) == 0,
                      "ranking 首位为 theft 且包含全部假设");
            }
        }
        h = FindHypByType(res, "other");
        CHECK(h != NULL, "评估结果含 other/证据不足对照假设");
        if (h) {
            otherSup = GetNum(h, "support_score");
            otherNet = GetNum(h, "net_score");
            CHECK(otherSup < 0.3, "其他假设 support_score < 0.3（弱支持）");
            CHECK(strcmp(GetStr(h, "status"), "weak") == 0 && otherNet < 0.3, "其他假设 status=weak");
            CHECK(theftNet > otherNet, "theft net_score 高于 other");
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisChallengeList, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "ChallengeList 成功");
    if (res) {
        const char* eid = NULL;
        int ncov, nunmet;
        h = FindHypByType(res, "theft");
        CHECK(h != NULL, "反证清单含 theft 假设");
        if (h) {
            cJSON* cov = cJSON_GetObjectItemCaseSensitive(h, "covered_checks");
            cJSON* unmet = cJSON_GetObjectItemCaseSensitive(h, "unmet_checks");
            ncov = cJSON_IsArray(cov) ? cJSON_GetArraySize(cov) : -1;
            nunmet = cJSON_IsArray(unmet) ? cJSON_GetArraySize(unmet) : -1;
            CHECK(ncov == 3, "theft 已覆盖检查项 3 项（门锁/监控/失主）");
            CHECK(nunmet == 1 && CheckInArr(unmet, "check", "销赃渠道", NULL), "未覆盖项仅为销赃渠道");
            CHECK(CheckInArr(cov, "check", "门锁破坏痕迹", &eid) && eid && strcmp(eid, "EV-T1") == 0,
                  "门锁破坏痕迹关联真实证据 EV-T1");
            CHECK(CheckInArr(cov, "check", "监控调取", &eid) && eid && strcmp(eid, "EV-T2") == 0,
                  "监控调取关联真实证据 EV-T2");
            CHECK(CheckInArr(cov, "check", "失主陈述", &eid) && eid && strcmp(eid, "EV-T3") == 0,
                  "失主陈述关联真实证据 EV-T3");
            {
                cJSON* u = unmet && cJSON_IsArray(unmet) ? cJSON_GetArrayItem(unmet, 0) : NULL;
                const char* act = u ? GetStr(u, "suggested_action") : NULL;
                CHECK(act && *act, "unmet_checks 提供 suggested_action");
            }
            /* 不编造已覆盖证据 id */
            {
                cJSON* ci;
                int ok = 1;
                cJSON_ArrayForEach(ci, cov) {
                    cJSON* ids = cJSON_GetObjectItemCaseSensitive(ci, "evidence_ids");
                    cJSON* idv;
                    cJSON_ArrayForEach(idv, ids) {
                        if (!cJSON_IsString(idv) || !IdInSet(evIdsT, 3, idv->valuestring)) ok = 0;
                    }
                }
                CHECK(ok, "covered_checks.evidence_ids 均来自输入 evidence");
            }
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    /* 评分随命中条目变化 */
    {
        cJSON* a = NewInput("CASE-HITS-A");
        cJSON* b = NewInput("CASE-HITS-B");
        cJSON* ra;
        cJSON* rb;
        double sa = -1, sb = -1;
        SetCase(a, "", "", "");
        AddHypothesis(a, "H1", "案件系盗窃性质", "theft");
        AddEvidence(a, "EV-A1", "E1", "物证", "已封存", "被盗现金", "2026-05-01 08:00:00");
        SetCase(b, "", "", "");
        AddHypothesis(b, "H1", "案件系盗窃性质", "theft");
        AddEvidence(b, "EV-A1", "E1", "物证", "已封存", "被盗现金", "2026-05-01 08:00:00");
        AddEvidence(b, "EV-B1", "E2", "电子数据", "已封存", "监控录像显示撬门入室", "2026-05-01 08:10:00");
        AddEvidence(b, "EV-B2", "E3", "被害人陈述", "已封存", "失主陈述财物损失及手机被盗", "2026-05-01 08:20:00");
        ra = RunApi(HypothesisEvaluate, a, NULL, NULL);
        rb = RunApi(HypothesisEvaluate, b, NULL, NULL);
        if (ra && rb) {
            cJSON* ha = FindHypById(ra, "H1");
            cJSON* hb = FindHypById(rb, "H1");
            if (ha) sa = GetNum(ha, "support_score");
            if (hb) sb = GetNum(hb, "support_score");
            CHECK(sa >= 0 && sb > sa, "支持分随命中证据条目增加而升高");
            if (ha && hb) CHECK(GetNum(hb, "support_hits") > GetNum(ha, "support_hits"), "support_hits 随证据增加而增加");
        }
        if (ra) cJSON_Delete(ra);
        if (rb) cJSON_Delete(rb);
        cJSON_Delete(a);
        cJSON_Delete(b);
    }

    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 测试 2：本人转账记录 / 诈骗与正常交易假设                            */
/* ------------------------------------------------------------------ */
static cJSON* BuildFraudCase(int withHypotheses) {
    cJSON* in = NewInput("CASE-FRAUD-002");
    SetCase(in, "王某被诈骗案",
            "王某报案称被冒充客服人员诱导转账人民币3万元，银行转账记录显示系本人转账。",
            "2026-06-10 10:00:00");
    AddEvidence(in, "EV-F1", "EF01", "电子数据", "已封存",
                "银行转账记录显示系本人转账", "2026-06-10 11:00:00");
    AddEvidence(in, "EV-F2", "EF02", "电子数据", "已封存",
                "聊天记录显示对方冒充客服诱导转账", "2026-06-10 11:30:00");
    if (withHypotheses) {
        AddHypothesis(in, "H-FRAUD", "行为人冒充客服实施诈骗，骗取被害人转账资金", "fraud");
        AddHypothesis(in, "H-NORMAL", "涉案转账系本人操作、正常交易，不构成诈骗", "other");
    }
    return in;
}

static void Test2_FraudRefuteAndNormal(void) {
    cJSON* in = BuildFraudCase(1);
    cJSON* res;
    cJSON* h;
    char* err = NULL;
    const char* validIds[] = {"CASE-FRAUD-002", "EV-F1", "EV-F2", "H-FRAUD", "H-NORMAL"};
    int n;

    printf("\n[测试2] 本人转账记录 → 诈骗假设反驳 / 正常交易假设支持\n");

    res = RunApi(HypothesisGenerate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Generate 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        CHECK(cJSON_GetArraySize(arr) == 2, "输入已有 2 条假设时全部保留不额外生成");
        h = FindHypById(res, "H-FRAUD");
        CHECK(h && strcmp(GetStr(h, "source"), "input") == 0, "H-FRAUD 保留且 source=input");
        h = FindHypById(res, "H-NORMAL");
        CHECK(h && strcmp(GetStr(h, "source"), "input") == 0, "H-NORMAL 保留且 source=input");
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisEvaluate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Evaluate 成功");
    if (res) {
        h = FindHypById(res, "H-FRAUD");
        CHECK(h != NULL, "评估结果含 H-FRAUD");
        if (h) {
            CHECK(GetNum(h, "support_score") > 0.5, "诈骗假设获得较高支持分（>0.5）");
            CHECK(GetNum(h, "refute_score") > 0, "诈骗假设存在反驳分（本人转账记录）");
            CHECK(CheckItemsAuthentic(h, "refute_items", validIds, 5, &n) && n > 0,
                  "refute_items 真实引用输入 id 且片段含关键词");
            {
                cJSON* ri = cJSON_GetObjectItemCaseSensitive(h, "refute_items");
                int foundEv = 0, foundKw = 0;
                cJSON* it;
                cJSON_ArrayForEach(it, ri) {
                    const char* sid = GetStr(it, "source_id");
                    const char* kw = GetStr(it, "keyword");
                    if (sid && strcmp(sid, "EV-F1") == 0) foundEv = 1;
                    if (kw && (strstr(kw, "本人转账") || strstr(kw, "本人操作") || strstr(kw, "正常交易"))) foundKw = 1;
                }
                CHECK(foundEv && foundKw, "诈骗反驳引用 EV-F1 且命中“本人转账”词族");
            }
            CHECK(GetNum(h, "net_score") < GetNum(h, "support_score"), "net_score 已扣除反驳分");
            {
                cJSON* si = cJSON_GetObjectItemCaseSensitive(h, "support_items");
                int foundF2 = 0;
                cJSON* it;
                cJSON_ArrayForEach(it, si) {
                    const char* sid = GetStr(it, "source_id");
                    const char* sid2 = GetStr(it, "source_type");
                    if (sid && strcmp(sid, "EV-F2") == 0 && sid2 && strcmp(sid2, "evidence") == 0) foundF2 = 1;
                }
                CHECK(foundF2, "诈骗支持引用 EV-F2（聊天记录/冒充/转账）");
            }
            {
                cJSON* mc = cJSON_GetObjectItemCaseSensitive(h, "missing_checks");
                CHECK(cJSON_IsArray(mc) && StrArrHas(mc, "账户实名"), "missing_checks 含未覆盖的“账户实名”");
                CHECK(!StrArrHas(mc, "资金流向") && !StrArrHas(mc, "通信记录"),
                      "已有转账/聊天记录的检查项不列入 missing_checks");
            }
        }
        h = FindHypById(res, "H-NORMAL");
        CHECK(h != NULL, "评估结果含 H-NORMAL");
        if (h) {
            CHECK(GetNum(h, "support_score") >= 0.3, "正常交易假设获支持（>=0.3）");
            CHECK(CheckItemsAuthentic(h, "support_items", validIds, 5, &n) && n > 0,
                  "正常交易假设 support_items 引用真实输入");
            {
                cJSON* si = cJSON_GetObjectItemCaseSensitive(h, "support_items");
                int foundF1 = 0;
                cJSON* it;
                cJSON_ArrayForEach(it, si) {
                    const char* sid = GetStr(it, "source_id");
                    const char* kw = GetStr(it, "keyword");
                    if (sid && strcmp(sid, "EV-F1") == 0 && kw &&
                        (strstr(kw, "本人") || strstr(kw, "正常交易"))) foundF1 = 1;
                }
                CHECK(foundF1, "正常交易假设命中 EV-F1 的本人转账/正常交易关键词");
            }
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisChallengeList, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "ChallengeList 成功");
    if (res) {
        h = FindHypById(res, "H-FRAUD");
        CHECK(h != NULL, "反证清单含 H-FRAUD");
        if (h) {
            cJSON* cov = cJSON_GetObjectItemCaseSensitive(h, "covered_checks");
            cJSON* unmet = cJSON_GetObjectItemCaseSensitive(h, "unmet_checks");
            const char* eid = NULL;
            CHECK(CheckInArr(cov, "check", "资金流向", &eid) && eid && strcmp(eid, "EV-F1") == 0,
                  "资金流向已覆盖并关联 EV-F1");
            CHECK(CheckInArr(cov, "check", "通信记录", &eid) && eid && strcmp(eid, "EV-F2") == 0,
                  "通信记录已覆盖并关联 EV-F2");
            CHECK(CheckInArr(unmet, "check", "账户实名", NULL), "账户实名未覆盖（unmet）");
            CHECK(cJSON_GetArraySize(cov) == 2 && cJSON_GetArraySize(unmet) == 1,
                  "覆盖 2 项 / 未覆盖 1 项");
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    /* 无输入假设时：自动生成诈骗主假设 + 正常交易替代解释 */
    {
        cJSON* in2 = BuildFraudCase(0);
        cJSON* gen = RunApi(HypothesisGenerate, in2, NULL, NULL);
        CHECK(gen != NULL, "诈骗案无输入假设时 Generate 成功");
        if (gen) {
            CHECK(HasType(gen, "fraud"), "自动生成 fraud 主假设");
            CHECK(HasType(gen, "other"), "因本人转账信号生成 other/正常交易替代解释");
            {
                cJSON* oh = FindHypByType(gen, "other");
                const char* text = oh ? GetStr(oh, "text") : NULL;
                const char* rat = oh ? GetStr(oh, "rationale") : NULL;
                CHECK(text && (strstr(text, "正常交易") != NULL || strstr(text, "本人操作") != NULL),
                      "替代解释文本包含正常交易/本人操作");
                CHECK(rat && strstr(rat, "替代") != NULL, "替代解释 rationale 说明防确认偏差理由");
            }
            cJSON_Delete(gen);
        }
        cJSON_Delete(in2);
    }

    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 测试 3：证据不足空案件                                              */
/* ------------------------------------------------------------------ */
static void Test3_EmptyCase(void) {
    cJSON* in = NewInput("CASE-EMPTY");
    cJSON* res;
    char* err = NULL;

    printf("\n[测试3] 证据不足空案件\n");
    SetCase(in, "", "", "");
    {
        cJSON* arr;
        cJSON_AddItemToObject(in, "evidence", arr = cJSON_CreateArray());
        cJSON_AddItemToObject(in, "documents", arr = cJSON_CreateArray());
        cJSON_AddItemToObject(in, "utterances", arr = cJSON_CreateArray());
        cJSON_AddItemToObject(in, "events", arr = cJSON_CreateArray());
    }

    res = RunApi(HypothesisGenerate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "空案件 Generate 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        int n = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
        int i, hasInsufficient = 0;
        CHECK(n >= 2, "证据不足时生成 >= 2 条假设");
        for (i = 0; i < n; i++) {
            cJSON* h = cJSON_GetArrayItem(arr, i);
            const char* rat = GetStr(h, "rationale");
            if (rat && (strstr(rat, "证据不足") || strstr(rat, "数据不足"))) hasInsufficient = 1;
            CHECK(GetStr(h, "id") && *GetStr(h, "id") && GetStr(h, "text") && GetStr(h, "type"), "每条含 id/text/type");
        }
        CHECK(hasInsufficient, "证据不足/数据不足在 rationale 中说明");
        CHECK(HasDisclaimer(res), "Generate 含 disclaimer");
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisEvaluate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "空案件 Evaluate 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        cJSON* ranking = cJSON_GetObjectItemCaseSensitive(res, "ranking");
        int n = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
        int i;
        CHECK(n >= 2, "Evaluate 空案件输出 >= 2 条假设");
        CHECK(HasDisclaimer(res), "Evaluate 含规定 disclaimer");
        CHECK(GetStr(res, "primary_hypothesis_id") && *GetStr(res, "primary_hypothesis_id"), "primary_hypothesis_id 非空");
        CHECK(cJSON_IsArray(ranking) && cJSON_GetArraySize(ranking) == n, "ranking 覆盖全部假设");
        for (i = 0; i < n; i++) {
            cJSON* h = cJSON_GetArrayItem(arr, i);
            CHECK(GetNum(h, "support_score") == 0 && GetNum(h, "refute_score") == 0, "无证据时评分为 0（不虚高）");
            CHECK(strcmp(GetStr(h, "status"), "weak") == 0, "无证据时 status=weak");
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisChallengeList, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "空案件 ChallengeList 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        int n = cJSON_IsArray(arr) ? cJSON_GetArraySize(arr) : 0;
        int i;
        CHECK(n >= 2, "ChallengeList 空案件输出 >= 2 条假设");
        for (i = 0; i < n; i++) {
            cJSON* h = cJSON_GetArrayItem(arr, i);
            cJSON* cov = cJSON_GetObjectItemCaseSensitive(h, "covered_checks");
            cJSON* unmet = cJSON_GetObjectItemCaseSensitive(h, "unmet_checks");
            CHECK(cJSON_IsArray(cov) && cJSON_GetArraySize(cov) == 0, "无证据时 covered_checks 为空（不编造覆盖）");
            CHECK(cJSON_IsArray(unmet) && cJSON_GetArraySize(unmet) > 0, "无证据时全部检查项列入 unmet");
        }
        cJSON_Delete(res);
    }
    free(err);
    cJSON_Delete(in);
}

/* ------------------------------------------------------------------ */
/* 测试 4：非法 JSON                                                    */
/* ------------------------------------------------------------------ */
static void Test4_InvalidJson(void) {
    char* err = NULL;
    char* out;

    printf("\n[测试4] 非法输入\n");
    out = HypothesisGenerate("{\"case\": {", &err);
    CHECK(out == NULL && err != NULL && strstr(err, "JSON") != NULL, "Generate 非法 JSON → 错误含 JSON");
    free(out); free(err); err = NULL;

    out = HypothesisEvaluate("", &err);
    CHECK(out == NULL && err != NULL && strstr(err, "空") != NULL, "Evaluate 空输入 → 返回错误");
    free(out); free(err); err = NULL;

    out = HypothesisChallengeList("[1,2,3]", &err);
    CHECK(out == NULL && err != NULL && strstr(err, "对象") != NULL, "ChallengeList 顶层数组 → 错误含“对象”");
    free(out); free(err); err = NULL;

    out = HypothesisEvaluate("not-json", &err);
    CHECK(out == NULL && err != NULL, "Evaluate 非 JSON → 返回错误");
    free(out); free(err); err = NULL;
}

/* ------------------------------------------------------------------ */
/* 测试 5：替代解释 + ID 引用真实性                                    */
/* ------------------------------------------------------------------ */
static void Test5_AlternativesAndIds(void) {
    cJSON* in = NewInput("CASE-ALT-003");
    cJSON* res;
    char* err = NULL;
    const char* validIds[] = {"CASE-ALT-003", "EV-A1", "EV-A2", "EV-A3", "DOC-A1"};
    int i, n;

    printf("\n[测试5] 无强制入侵 + 财物损失 → 替代解释 / ID 引用真实性\n");
    SetCase(in, "某仓库财物损失案",
            "某仓库盘点发现货物损失，现场门锁完好，未发现撬门痕迹，监控未拍到外来人员。",
            "2026-07-01 08:00:00");
    AddEvidence(in, "EV-A1", "EA01", "书证", "已封存", "仓库盘点记录：货物短缺，财物损失约5万元", "2026-07-01 09:00:00");
    AddEvidence(in, "EV-A2", "EA02", "勘验笔录", "已封存", "门锁完好，无破坏痕迹，未发现撬门痕迹", "2026-07-01 09:10:00");
    AddEvidence(in, "EV-A3", "EA03", "证人证言", "已提取", "仓库管理员持有备用钥匙，员工出入正常", "2026-07-01 09:20:00");
    AddDoc(in, "DOC-A1", "立案决定书", "立案决定书", "已送达", "决定对某仓库财物损失事件受案核查。");

    res = RunApi(HypothesisGenerate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Generate 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        cJSON* emb;
        CHECK(cJSON_IsArray(arr) && cJSON_GetArraySize(arr) >= 2, "生成 >= 2 条竞争假设");
        CHECK(HasType(res, "theft"), "财物损失纳入盗窃假设");
        emb = FindHypByType(res, "embezzlement");
        CHECK(emb != NULL, "无强制入侵痕迹 + 财物损失 → 生成侵占/内部人员替代解释");
        if (emb) {
            const char* text = GetStr(emb, "text");
            const char* rat = GetStr(emb, "rationale");
            CHECK(text && (strstr(text, "侵占") != NULL || strstr(text, "内部人员") != NULL),
                  "替代解释文本明确侵占/内部人员方向");
            CHECK(rat && (strstr(rat, "确认偏差") != NULL || strstr(rat, "替代") != NULL),
                  "替代解释 rationale 说明反确认偏差依据");
        }
        /* 所有假设 id 唯一且非空 */
        {
            int k, ok = 1;
            for (k = 0; k < cJSON_GetArraySize(arr); k++) {
                const char* idk = GetStr(cJSON_GetArrayItem(arr, k), "id");
                int m;
                if (!idk || !*idk) { ok = 0; break; }
                for (m = k + 1; m < cJSON_GetArraySize(arr); m++) {
                    const char* idm = GetStr(cJSON_GetArrayItem(arr, m), "id");
                    if (idm && strcmp(idk, idm) == 0) ok = 0;
                }
            }
            CHECK(ok, "生成假设 id 唯一且非空");
        }
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisEvaluate, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "Evaluate 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        cJSON* h;
        int ok = 1;
        cJSON_ArrayForEach(h, arr) {
            if (!CheckItemsAuthentic(h, "support_items", validIds, 5, &n)) ok = 0;
            if (!CheckItemsAuthentic(h, "refute_items", validIds, 5, &n)) ok = 0;
            {
                cJSON* si = cJSON_GetObjectItemCaseSensitive(h, "support_items");
                cJSON* it;
                cJSON_ArrayForEach(it, si) {
                    const char* kw = GetStr(it, "keyword");
                    const char* snip = GetStr(it, "snippet");
                    const char* sid = GetStr(it, "source_id");
                    if (sid && strcmp(sid, "CASE-ALT-003") == 0) continue;
                    if (!kw || !snip || strstr(snip, kw) == NULL) ok = 0;
                }
            }
        }
        CHECK(ok, "全部 support/refute 引用的 id 来自输入且 snippet 含命中词");
        cJSON_Delete(res);
    }
    free(err); err = NULL;

    res = RunApi(HypothesisChallengeList, in, &err, NULL);
    CHECK(res != NULL && err == NULL, "ChallengeList 成功");
    if (res) {
        cJSON* arr = cJSON_GetObjectItemCaseSensitive(res, "hypotheses");
        cJSON* emb;
        cJSON_ArrayForEach(emb, arr) {
            const char* type = GetStr(emb, "type");
            if (type && strcmp(type, "embezzlement") == 0) break;
        }
        if (emb && cJSON_IsObject(emb)) {
            cJSON* cov = cJSON_GetObjectItemCaseSensitive(emb, "covered_checks");
            cJSON* unmet = cJSON_GetObjectItemCaseSensitive(emb, "unmet_checks");
            CHECK(CheckInArr(cov, "check", "内部人员排查", NULL), "侵占假设已覆盖“内部人员排查”（EV-A3 员工/钥匙）");
            CHECK(CheckInArr(cov, "check", "钥匙管理记录", NULL), "侵占假设已覆盖“钥匙管理记录”（EV-A3 钥匙）");
            CHECK(CheckInArr(cov, "check", "账目核对", NULL), "侵占假设已覆盖“账目核对”（EV-A1 盘点记录）");
            CHECK(CheckInArr(unmet, "check", "门禁记录", NULL), "侵占假设未覆盖“门禁记录”（无门禁/出入记录证据）");
        } else {
            CHECK(0, "ChallengeList 含 embezzlement 假设");
        }
        /* 校验所有 covered evidence_ids 属于输入 */
        {
            cJSON* h;
            int ok = 1;
            cJSON_ArrayForEach(h, arr) {
                cJSON* cov = cJSON_GetObjectItemCaseSensitive(h, "covered_checks");
                cJSON* co;
                cJSON_ArrayForEach(co, cov) {
                    cJSON* ids = cJSON_GetObjectItemCaseSensitive(co, "evidence_ids");
                    cJSON* idv;
                    cJSON_ArrayForEach(idv, ids) {
                        if (!cJSON_IsString(idv) || !IdInSet(validIds, 5, idv->valuestring)) ok = 0;
                    }
                }
            }
            CHECK(ok, "ChallengeList 所有 covered_checks.evidence_ids 来自输入");
        }
        cJSON_Delete(res);
    }
    free(err);
    cJSON_Delete(in);
    (void)i;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 假设空间与反证分析引擎 测试 ===\n");

    Test1_TheftCase();
    Test2_FraudRefuteAndNormal();
    Test3_EmptyCase();
    Test4_InvalidJson();
    Test5_AlternativesAndIds();

    printf("\n=== 结果：PASS %d FAIL %d ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("PASS %d FAIL 0\n", g_pass);
    return g_fail == 0 ? 0 : 1;
}
