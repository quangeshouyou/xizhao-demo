/* scripts/test_cite_verify.c - 确定性证据引用校验内核 自测
 * 覆盖：有效引用 supported/pass、无效 refs 标记 invalid、
 *       无 refs 但文本高重合自动抽取候选 -> weak/degrade、
 *       纯无关结论 -> unsupported/block、auto_extract 开关、
 *       strict 模式追加提示且不篡改原文、非法 JSON / 缺 claims 报错。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../cite_verify.h"
#include "../cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

#define NOTICE "\xE2\x9A\xA0 未找到可溯源证据引用，请人工核实后再采纳"

static const char* SAMPLE_JSON =
    "{"
    "\"case_id\":\"CASE-2024-001\","
    "\"evidence\":["
    "{\"id\":\"EV-1\",\"code\":\"EV-T1\",\"description\":\"嫌疑人于3月2日到案，并如实供述犯罪事实\"},"
    "{\"id\":\"EV-2\",\"code\":\"EV-T2\",\"description\":\"现场勘查提取到指纹一枚\"}"
    "],"
    "\"documents\":[{\"id\":\"D1\",\"title\":\"起诉意见书\"}],"
    "\"utterances\":[{\"id\":\"u1\",\"text\":\"嫌疑人于3月2日到案\"}],"
    "\"annotations\":["
    "{\"id\":\"A1\",\"label\":\"到案经过\",\"evidence_id\":\"EV-1\"},"
    "{\"id\":\"A2024-1\",\"label\":\"补充说明\",\"evidence_id\":\"EV-1\"}"
    "],"
    "\"claims\":["
    "{\"id\":\"c1\",\"text\":\"嫌疑人于3月2日到案\",\"refs\":[\"EV-1\",\"u1\"],\"kind\":\"fact\"},"
    "{\"id\":\"c2\",\"text\":\"嫌疑人于3月2日到案\",\"refs\":[\"EV-999\"],\"kind\":\"fact\"},"
    "{\"id\":\"c3\",\"text\":\"嫌疑人于3月2日到案\",\"kind\":\"action\"},"
    "{\"id\":\"c4\",\"text\":\"今天天气晴朗适合郊游\",\"kind\":\"general\"},"
    "{\"id\":\"c5\",\"text\":\"嫌疑人于3月2日到案\",\"refs\":[\"EV-T1\"],\"kind\":\"fact\"},"
    "{\"id\":\"c6\",\"text\":\"到案经过\",\"refs\":[\"A1\"],\"kind\":\"fact\"},"
    "{\"id\":\"c7\",\"text\":\"嫌疑人于3月2日到案\",\"auto_extract\":false,\"kind\":\"general\"}"
    "]"
    "}";

static const char* JStr(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj) return NULL;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsString(it)) return it->valuestring;
    return NULL;
}

static double JNum(cJSON* obj, const char* key) {
    cJSON* it;
    if (!obj) return -1.0;
    it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (it && cJSON_IsNumber(it)) return it->valuedouble;
    return -1.0;
}

static cJSON* FindClaim(cJSON* root, const char* id) {
    cJSON* claims = cJSON_GetObjectItemCaseSensitive(root, "claims");
    cJSON* it;
    if (!claims || !cJSON_IsArray(claims)) return NULL;
    cJSON_ArrayForEach(it, claims) {
        const char* cid = JStr(it, "id");
        if (cid && strcmp(cid, id) == 0) return it;
    }
    return NULL;
}

static int ArrHasString(cJSON* arr, const char* s) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return 0;
    cJSON_ArrayForEach(it, arr) {
        if (cJSON_IsString(it) && it->valuestring && strcmp(it->valuestring, s) == 0) return 1;
    }
    return 0;
}

static cJSON* ArrFindObj(cJSON* arr, const char* field, const char* val) {
    cJSON* it;
    if (!arr || !cJSON_IsArray(arr)) return NULL;
    cJSON_ArrayForEach(it, arr) {
        const char* v = JStr(it, field);
        if (v && strcmp(v, val) == 0) return it;
    }
    return NULL;
}

static void TestExtract(void) {
    char* err = NULL;
    char* out;
    cJSON* root;
    cJSON* cands;
    cJSON* c;

    printf("\n[1] CiteExtractRefs 引用抽取\n");

    /* 编号模式 EV-T1 -> 解析为 evidence EV-1，method=code */
    out = CiteExtractRefs(SAMPLE_JSON, "依据EV-T1，嫌疑人于3月2日到案", &err);
    CHECK(out != NULL && err == NULL, "EV-T1 抽取返回成功且无错误");
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    c = ArrFindObj(cands, "ref_id", "EV-1");
    CHECK(c != NULL && JStr(c, "ref_type") && !strcmp(JStr(c, "ref_type"), "evidence"), "EV-T1 解析为 evidence EV-1");
    CHECK(c != NULL && JStr(c, "method") && !strcmp(JStr(c, "method"), "code") && JNum(c, "score") > 0.99, "EV-T1 method=code score=1");
    cJSON_Delete(root);
    free(out);

    /* [ref:u1] 标记 */
    out = CiteExtractRefs(SAMPLE_JSON, "[ref:u1] 嫌疑人于3月2日到案", &err);
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    c = ArrFindObj(cands, "ref_id", "u1");
    CHECK(c != NULL && JStr(c, "ref_type") && !strcmp(JStr(c, "ref_type"), "utterance") &&
          JStr(c, "method") && !strcmp(JStr(c, "method"), "marker") && JNum(c, "score") > 0.99,
          "[ref:u1] -> utterance u1 marker score=1");
    cJSON_Delete(root);
    free(out);

    /* A####-### 模式 */
    out = CiteExtractRefs(SAMPLE_JSON, "参见A2024-1的标注", &err);
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    c = ArrFindObj(cands, "ref_id", "A2024-1");
    CHECK(c != NULL && JStr(c, "ref_type") && !strcmp(JStr(c, "ref_type"), "annotation") &&
          JStr(c, "method") && !strcmp(JStr(c, "method"), "code"), "A2024-1 -> annotation code 候选");
    cJSON_Delete(root);
    free(out);

    /* 文本高重合 overlap */
    out = CiteExtractRefs(SAMPLE_JSON, "嫌疑人于3月2日到案", &err);
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    c = ArrFindObj(cands, "ref_id", "EV-1");
    CHECK(c != NULL && JStr(c, "method") && !strcmp(JStr(c, "method"), "overlap") && JNum(c, "score") > 0.35,
          "文本重合 -> EV-1 overlap 候选 score>0.35");
    c = ArrFindObj(cands, "ref_id", "u1");
    CHECK(c != NULL && JStr(c, "method") && !strcmp(JStr(c, "method"), "overlap"), "文本重合 -> u1 overlap 候选");
    cJSON_Delete(root);
    free(out);

    /* 无关文本 -> 空数组（不编造） */
    out = CiteExtractRefs(SAMPLE_JSON, "今天天气晴朗适合郊游", &err);
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    CHECK(cands && cJSON_IsArray(cands) && cJSON_GetArraySize(cands) == 0, "无关文本 candidates 为空数组（不编造）");
    cJSON_Delete(root);
    free(out);

    /* 不存在编号不列为候选 */
    out = CiteExtractRefs(SAMPLE_JSON, "[ref:EV-999] #123", &err);
    root = out ? cJSON_Parse(out) : NULL;
    cands = root ? cJSON_GetObjectItemCaseSensitive(root, "candidates") : NULL;
    CHECK(cands && cJSON_IsArray(cands) && cJSON_GetArraySize(cands) == 0, "不存在的编号/标记不列为候选");
    cJSON_Delete(root);
    free(out);

    /* 非法 JSON */
    out = CiteExtractRefs("{not valid json", "x", &err);
    CHECK(out == NULL && err != NULL && strlen(err) > 0, "非法 JSON 返回 NULL 且 err_out 非空");
    free(err);
    err = NULL;
}

static void TestVerify(void) {
    char* out = CiteVerifyClaims(SAMPLE_JSON);
    cJSON* root = out ? cJSON_Parse(out) : NULL;
    cJSON* counts;
    cJSON* c1, *c2, *c3, *c4, *c5, *c6, *c7;
    cJSON* arr;

    printf("\n[2] CiteVerifyClaims 结论校验\n");
    CHECK(out != NULL && root != NULL, "校验输出为合法 JSON");
    CHECK(JNum(root, "ok") == 1, "ok=1");
    CHECK(JStr(root, "case_id") && !strcmp(JStr(root, "case_id"), "CASE-2024-001"), "case_id 透传");
    CHECK(JNum(root, "total") == 7, "total=7");
    counts = cJSON_GetObjectItemCaseSensitive(root ? root : NULL, "counts");
    CHECK(counts && JNum(counts, "supported") == 3 && JNum(counts, "weak") == 1 && JNum(counts, "unsupported") == 3,
          "counts supported=3 weak=1 unsupported=3");

    c1 = FindClaim(root, "c1");
    CHECK(c1 && !strcmp(JStr(c1, "status"), "supported") && !strcmp(JStr(c1, "action"), "pass"),
          "c1 有效引用 EV-1/u1 -> supported/pass");
    CHECK(c1 && JNum(c1, "support_score") >= 0.5 && JNum(c1, "support_score") <= 1.0, "c1 support_score 在 [0.5,1]");
    arr = c1 ? cJSON_GetObjectItemCaseSensitive(c1, "valid_refs") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 2, "c1 valid_refs 数量=2");
    arr = c1 ? cJSON_GetObjectItemCaseSensitive(c1, "invalid_refs") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "c1 invalid_refs 为空");

    c2 = FindClaim(root, "c2");
    CHECK(c2 && (!strcmp(JStr(c2, "status"), "weak") || !strcmp(JStr(c2, "status"), "unsupported")),
          "c2 无效引用 -> weak 或 unsupported");
    CHECK(c2 && (!strcmp(JStr(c2, "action"), "degrade") || !strcmp(JStr(c2, "action"), "block")),
          "c2 action -> degrade 或 block");
    arr = c2 ? cJSON_GetObjectItemCaseSensitive(c2, "invalid_refs") : NULL;
    CHECK(ArrHasString(arr, "EV-999"), "c2 invalid_refs 含 EV-999");
    arr = c2 ? cJSON_GetObjectItemCaseSensitive(c2, "valid_refs") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "c2 valid_refs 为空");
    CHECK(c2 && !strcmp(JStr(c2, "status"), "unsupported") && !strcmp(JStr(c2, "action"), "block"),
          "c2 仅无效引用且无候选 -> unsupported/block");

    c3 = FindClaim(root, "c3");
    CHECK(c3 && !strcmp(JStr(c3, "status"), "weak") && !strcmp(JStr(c3, "action"), "degrade"),
          "c3 无 refs 文本高重合自动抽取 -> weak/degrade");
    arr = c3 ? cJSON_GetObjectItemCaseSensitive(c3, "candidates") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) >= 1 && ArrFindObj(arr, "ref_id", "EV-1") != NULL, "c3 candidates 含 EV-1");
    {
        cJSON* oc = arr ? ArrFindObj(arr, "ref_id", "EV-1") : NULL;
        CHECK(oc && JStr(oc, "method") && !strcmp(JStr(oc, "method"), "overlap"), "c3 候选 method=overlap");
    }
    arr = c3 ? cJSON_GetObjectItemCaseSensitive(c3, "valid_refs") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "c3 valid_refs 为空（仅候选）");

    c4 = FindClaim(root, "c4");
    CHECK(c4 && !strcmp(JStr(c4, "status"), "unsupported") && !strcmp(JStr(c4, "action"), "block"),
          "c4 无关结论 -> unsupported/block");
    arr = c4 ? cJSON_GetObjectItemCaseSensitive(c4, "candidates") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "c4 candidates 为空");

    c5 = FindClaim(root, "c5");
    CHECK(c5 && !strcmp(JStr(c5, "status"), "supported") && !strcmp(JStr(c5, "action"), "pass"),
          "c5 通过 evidence.code EV-T1 引用 -> supported/pass");
    arr = c5 ? cJSON_GetObjectItemCaseSensitive(c5, "valid_refs") : NULL;
    {
        cJSON* vr = arr && cJSON_GetArraySize(arr) > 0 ? cJSON_GetArrayItem(arr, 0) : NULL;
        CHECK(vr && JStr(vr, "ref_id") && !strcmp(JStr(vr, "ref_id"), "EV-1") &&
              JStr(vr, "method") && !strcmp(JStr(vr, "method"), "code"),
              "c5 规范化为 EV-1 method=code");
    }

    c6 = FindClaim(root, "c6");
    CHECK(c6 && !strcmp(JStr(c6, "status"), "supported") &&
          JNum(c6, "support_score") >= 0.5, "c6 annotation 引用+标签重合 -> supported");

    c7 = FindClaim(root, "c7");
    CHECK(c7 && !strcmp(JStr(c7, "status"), "unsupported") && !strcmp(JStr(c7, "action"), "block"),
          "c7 auto_extract=false 无 refs -> unsupported/block");
    arr = c7 ? cJSON_GetObjectItemCaseSensitive(c7, "candidates") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "c7 不自动抽取 candidates 为空");

    CHECK(c1 && JStr(c1, "reason") && strlen(JStr(c1, "reason")) > 0, "reason 非空");

    cJSON_Delete(root);
    free(out);

    /* 顶层 auto_extract=false 关闭抽取 */
    {
        const char* j =
            "{\"case_id\":\"X\",\"evidence\":[{\"id\":\"EV-1\",\"description\":\"嫌疑人于3月2日到案\"}],"
            "\"auto_extract\":false,"
            "\"claims\":[{\"id\":\"x1\",\"text\":\"嫌疑人于3月2日到案\"}]}";
        out = CiteVerifyClaims(j);
        root = out ? cJSON_Parse(out) : NULL;
        c1 = FindClaim(root, "x1");
        CHECK(c1 && !strcmp(JStr(c1, "status"), "unsupported") && !strcmp(JStr(c1, "action"), "block"),
              "顶层 auto_extract=false -> unsupported/block");
        cJSON_Delete(root);
        free(out);
    }

    /* 非法 JSON / 缺 claims */
    out = CiteVerifyClaims("{broken");
    root = out ? cJSON_Parse(out) : NULL;
    CHECK(root && JNum(root, "ok") == 0 && JStr(root, "error") && strlen(JStr(root, "error")) > 0,
          "非法 JSON -> ok=0 + error");
    cJSON_Delete(root);
    free(out);

    out = CiteVerifyClaims("{\"case_id\":\"X\"}");
    root = out ? cJSON_Parse(out) : NULL;
    CHECK(root && JNum(root, "ok") == 0 && JStr(root, "error") && strlen(JStr(root, "error")) > 0,
          "缺 claims -> ok=0 + error");
    cJSON_Delete(root);
    free(out);
}

static void TestSanitize(void) {
    char* out;
    cJSON* root;
    cJSON* arr;
    const char* rwn;

    printf("\n[3] CiteSanitizeReply 回复校验包装\n");

    /* 有效 marker：verified=true，不改写原文 */
    out = CiteSanitizeReply(SAMPLE_JSON, "[ref:EV-1] 嫌疑人于3月2日到案", 1);
    root = out ? cJSON_Parse(out) : NULL;
    CHECK(root && JNum(root, "ok") == 1, "sanitize ok=1");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "verified") : NULL;
    CHECK(arr && cJSON_IsTrue(arr), "含 [ref:EV-1] -> verified=true");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "valid_refs") : NULL;
    CHECK(arr && ArrFindObj(arr, "ref_id", "EV-1") != NULL, "valid_refs 含 EV-1");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "invalid_refs") : NULL;
    CHECK(arr && cJSON_GetArraySize(arr) == 0, "invalid_refs 为空");
    rwn = JStr(root, "reply_with_notice");
    CHECK(rwn && !strcmp(rwn, "[ref:EV-1] 嫌疑人于3月2日到案"), "verified=true 回复原文不变");
    cJSON_Delete(root);
    free(out);

    /* code 引用 EV-T1 */
    out = CiteSanitizeReply(SAMPLE_JSON, "嫌疑人于3月2日到案，见EV-T1", 1);
    root = out ? cJSON_Parse(out) : NULL;
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "verified") : NULL;
    CHECK(arr && cJSON_IsTrue(arr), "含 EV-T1 编号 -> verified=true");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "valid_refs") : NULL;
    {
        cJSON* vr = arr ? ArrFindObj(arr, "ref_id", "EV-1") : NULL;
        CHECK(vr && JStr(vr, "method") && !strcmp(JStr(vr, "method"), "code"), "EV-T1 规范化为 EV-1 code");
    }
    cJSON_Delete(root);
    free(out);

    /* 无引用 strict=1：追加提示，保留原文 */
    {
        const char* reply = "嫌疑人于3月2日到案，事实清楚。";
        out = CiteSanitizeReply(SAMPLE_JSON, reply, 1);
        root = out ? cJSON_Parse(out) : NULL;
        arr = root ? cJSON_GetObjectItemCaseSensitive(root, "verified") : NULL;
        CHECK(arr && cJSON_IsFalse(arr), "无引用 -> verified=false");
        rwn = JStr(root, "reply_with_notice");
        CHECK(rwn && strstr(rwn, reply) == rwn, "原文前缀完整保留");
        CHECK(rwn && strstr(rwn, NOTICE) != NULL, "strict=1 追加真实提示");
        arr = root ? cJSON_GetObjectItemCaseSensitive(root, "warnings") : NULL;
        CHECK(arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) >= 1, "warnings 非空");
        cJSON_Delete(root);
        free(out);
    }

    /* strict=0 无引用：不追加提示 */
    {
        const char* reply = "证据确凿，建议起诉。";
        out = CiteSanitizeReply(SAMPLE_JSON, reply, 0);
        root = out ? cJSON_Parse(out) : NULL;
        arr = root ? cJSON_GetObjectItemCaseSensitive(root, "verified") : NULL;
        CHECK(arr && cJSON_IsFalse(arr), "strict=0 无引用 -> verified=false");
        rwn = JStr(root, "reply_with_notice");
        CHECK(rwn && strcmp(rwn, reply) == 0, "strict=0 不追加提示，原文不变");
        cJSON_Delete(root);
        free(out);
    }

    /* 混合有效/无效引用：严格模式下 verified 必须为 false，并追加提示保留原文 */
    out = CiteSanitizeReply(SAMPLE_JSON, "结论见[ref:EV-999]与[ref:D1]", 1);
    root = out ? cJSON_Parse(out) : NULL;
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "valid_refs") : NULL;
    CHECK(arr && ArrFindObj(arr, "ref_id", "D1") != NULL, "D1 解析为 document 有效引用");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "invalid_refs") : NULL;
    CHECK(ArrHasString(arr, "EV-999"), "EV-999 列入 invalid_refs");
    arr = root ? cJSON_GetObjectItemCaseSensitive(root, "verified") : NULL;
    CHECK(arr && cJSON_IsFalse(arr), "混合有效+无效引用 -> verified=false");
    rwn = JStr(root, "reply_with_notice");
    CHECK(rwn && strstr(rwn, "结论见[ref:EV-999]与[ref:D1]") == rwn && strstr(rwn, "人工核实") != NULL,
          "混合引用 strict=1 追加提示且保留原文");
    cJSON_Delete(root);
    free(out);

    /* 非法 JSON */
    out = CiteSanitizeReply("not-json", "abc", 1);
    root = out ? cJSON_Parse(out) : NULL;
    CHECK(root && JNum(root, "ok") == 0 && JStr(root, "error") && strlen(JStr(root, "error")) > 0,
          "sanitize 非法 JSON -> ok=0 + error");
    cJSON_Delete(root);
    free(out);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 确定性证据引用校验内核 测试 ===\n");
    TestExtract();
    TestVerify();
    TestSanitize();
    printf("\n=== 结果：PASS %d FAIL %d ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
