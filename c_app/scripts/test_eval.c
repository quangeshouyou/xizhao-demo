/* scripts/test_eval.c - 评测与回放平台 v1 自测
 * 覆盖：
 *   1. EvalRunSuite 跑完整黄金集（fixture 数量与文件系统一致、全部通过、指标非空且正确）
 *   2. 报告 JSON 结构校验（id/mode/seed/generated_at/total/passed/failed/skipped/metrics/cases）
 *   3. 重复运行确定性（统计/指标/用例状态一致）
 *   4. EvalReportLoad 正常/非法路径/非法 JSON
 *   5. EvalDefaultGoldenDir / EvalFixtureReviewInput
 *   6. 失败/跳过用例与指标（reviewRecall=1、reviewFalsePositive=1、无数据指标为 null）
 *   7. EvalHooks 注入覆盖（mode=hooks；score/review_rules 由回调提供）
 */
#define _CRT_SECURE_NO_WARNINGS
#include "eval.h"
#include "cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static void JoinPathA(char* out, size_t cap, const char* a, const char* b) {
    snprintf(out, cap, "%s\\%s", a, b);
}

static void MakeDirsA(const char* path) {
    char buf[2048];
    size_t n, i;
    if (!path || !*path) return;
    snprintf(buf, sizeof(buf), "%s", path);
    n = strlen(buf);
    for (i = 0; i < n; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            if (i > 0 && buf[i - 1] != ':') {
                char save = buf[i];
                buf[i] = 0;
                CreateDirectoryA(buf, NULL);
                buf[i] = save;
            }
        }
    }
    CreateDirectoryA(buf, NULL);
}

static void RemoveTreeA(const char* path) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof(pat), "%s\\*", path);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[2048];
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(child, sizeof(child), "%s\\%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTreeA(child);
            else DeleteFileA(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
}

static int WriteFileA(const char* path, const char* data, size_t len) {
    FILE* f;
    char dir[2048];
    char* slash;
    snprintf(dir, sizeof(dir), "%s", path);
    slash = strrchr(dir, '\\');
    if (!slash) slash = strrchr(dir, '/');
    if (slash) { *slash = 0; MakeDirsA(dir); }
    f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

static char* ReadFileA(const char* path) {
    FILE* f = fopen(path, "rb");
    long n;
    char* b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    b = (char*)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    fclose(f);
    return b;
}

static void CountFixturesRec(const char* dir, int* count) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof(pat), "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        char child[2048];
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        snprintf(child, sizeof(child), "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) CountFixturesRec(child, count);
        else if (_stricmp(fd.cFileName, "fixture.json") == 0) (*count)++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
}

static cJSON* FindCase(cJSON* cases, const char* id) {
    cJSON* c;
    cJSON_ArrayForEach(c, cases) {
        cJSON* v = cJSON_GetObjectItemCaseSensitive(c, "id");
        if (v && cJSON_IsString(v) && strcmp(v->valuestring, id) == 0) return c;
    }
    return NULL;
}

static int GetNumField(cJSON* obj, const char* key, double* out) {
    cJSON* v = obj ? cJSON_GetObjectItemCaseSensitive(obj, key) : NULL;
    if (!v || !cJSON_IsNumber(v)) return 0;
    if (out) *out = v->valuedouble;
    return 1;
}

static cJSON* ParseReport(const char* txt) {
    cJSON* root;
    if (!txt) return NULL;
    root = cJSON_Parse(txt);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static int JsonEqual(cJSON* a, cJSON* b) {
    char* sa;
    char* sb;
    int eq;
    if (!a || !b) return a == b;
    sa = cJSON_PrintUnformatted(a);
    sb = cJSON_PrintUnformatted(b);
    eq = sa && sb && strcmp(sa, sb) == 0;
    cJSON_free(sa);
    cJSON_free(sb);
    return eq;
}

static int HookRun(void* ctx, const char* fixture_json, const char* expected_json,
                   char** result_json_out, char** err_out) {
    (void)ctx;
    (void)expected_json;
    if (result_json_out) *result_json_out = NULL;
    if (err_out) *err_out = NULL;
    if (!fixture_json || !strstr(fixture_json, "A2026-060")) {
        if (err_out) *err_out = _strdup("hook: unsupported fixture");
        return -1;
    }
    if (result_json_out) {
        *result_json_out = _strdup(
            "{\"score\":88,\"review_rules\":[{\"rule_id\":\"HOOK_INJECTED_RULE\","
            "\"severity\":\"info\",\"entities\":[\"A2026-060\"]}]}");
    }
    return 0;
}

int main(int argc, char** argv) {
    const char* golden_dir = (argc > 1 && argv[1][0]) ? argv[1] : "eval/golden";
    char temp_root[1024];
    char out_file[1200], out_file2[1200], fail_out[1200], hook_out[1200];
    char golden_fixture[1200];
    int fs_count = 0;
    char* report = NULL;
    cJSON* root = NULL;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 评测与回放平台 v1 测试 ===\n");

    GetTempPathA(sizeof(temp_root), temp_root);
    strncat(temp_root, "xizhao_eval_test", sizeof(temp_root) - strlen(temp_root) - 1);
    RemoveTreeA(temp_root);
    MakeDirsA(temp_root);
    JoinPathA(out_file, sizeof(out_file), temp_root, "report_suite.json");
    JoinPathA(out_file2, sizeof(out_file2), temp_root, "report_suite2.json");
    JoinPathA(fail_out, sizeof(fail_out), temp_root, "report_fail.json");
    JoinPathA(hook_out, sizeof(hook_out), temp_root, "report_hook.json");
    JoinPathA(golden_fixture, sizeof(golden_fixture), golden_dir,
              "evidence\\A2026-010\\fixture.json");

    /* ---------- 1. 跑完整黄金集 ---------- */
    printf("\n[1] EvalRunSuite 完整黄金集\n");
    CountFixturesRec(golden_dir, &fs_count);
    printf("  文件系统 fixture.json 数量: %d\n", fs_count);
    CHECK(fs_count >= 30, "黄金集 fixture 数 >= 30");

    report = EvalRunSuite(golden_dir, out_file, NULL, NULL);
    CHECK(report != NULL, "EvalRunSuite 返回报告字符串");
    root = ParseReport(report);
    CHECK(root != NULL, "报告是合法 JSON 对象");
    if (!root) { printf("PASS %d FAIL %d\n", g_pass, g_fail); return 1; }

    {
        double total = 0, passed = 0, failed = 0, skipped = 0;
        cJSON* cases;
        cJSON* v;
        CHECK(cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(root, "id"))) &&
              strncmp(v->valuestring, "eval-", 5) == 0, "报告 id 以 eval- 开头");
        CHECK(cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(root, "mode"))) &&
              strcmp(v->valuestring, "builtin") == 0, "无 hook 时 mode=builtin");
        CHECK(GetNumField(root, "seed", NULL), "报告包含 seed");
        CHECK(cJSON_IsString((v = cJSON_GetObjectItemCaseSensitive(root, "generated_at"))) &&
              strlen(v->valuestring) >= 19, "报告包含 generated_at");
        CHECK(GetNumField(root, "total", &total), "报告包含 total");
        CHECK(GetNumField(root, "passed", &passed), "报告包含 passed");
        CHECK(GetNumField(root, "failed", &failed), "报告包含 failed");
        CHECK(GetNumField(root, "skipped", &skipped), "报告包含 skipped");
        CHECK((int)total == fs_count, "total 与文件系统实际用例数一致");
        CHECK((int)skipped == 0, "skipped == 0");
        CHECK((int)failed == 0, "failed == 0");
        CHECK((int)passed == fs_count, "passed == total");

        cases = cJSON_GetObjectItemCaseSensitive(root, "cases");
        CHECK(cases && cJSON_IsArray(cases) && cJSON_GetArraySize(cases) == (int)total,
              "cases 数组长度等于 total");
        if (cases && cJSON_IsArray(cases)) {
            int all_pass = 1;
            int struct_ok = 1;
            int checks_sum = 0;
            cJSON* c;
            cJSON_ArrayForEach(c, cases) {
                cJSON* st = cJSON_GetObjectItemCaseSensitive(c, "status");
                cJSON* ide = cJSON_GetObjectItemCaseSensitive(c, "id");
                cJSON* ce = cJSON_GetObjectItemCaseSensitive(c, "category");
                cJSON* chk = cJSON_GetObjectItemCaseSensitive(c, "checks");
                cJSON* fnd = cJSON_GetObjectItemCaseSensitive(c, "findings");
                if (!st || !cJSON_IsString(st) || strcmp(st->valuestring, "pass") != 0) {
                    all_pass = 0;
                    if (ide && cJSON_IsString(ide)) {
                        cJSON* ff;
                        printf("    FAIL CASE %s status=%s\n", ide->valuestring,
                               (st && cJSON_IsString(st)) ? st->valuestring : "?");
                        if (fnd && cJSON_IsArray(fnd)) cJSON_ArrayForEach(ff, fnd) {
                            cJSON* fchk = cJSON_GetObjectItemCaseSensitive(ff, "check");
                            cJSON* fexp = cJSON_GetObjectItemCaseSensitive(ff, "expected");
                            cJSON* fact = cJSON_GetObjectItemCaseSensitive(ff, "actual");
                            cJSON* fdet = cJSON_GetObjectItemCaseSensitive(ff, "detail");
                            printf("      - %s | exp=%s | act=%s | %s\n",
                                   (fchk && cJSON_IsString(fchk)) ? fchk->valuestring : "",
                                   (fexp && cJSON_IsString(fexp)) ? fexp->valuestring : "",
                                   (fact && cJSON_IsString(fact)) ? fact->valuestring : "",
                                   (fdet && cJSON_IsString(fdet)) ? fdet->valuestring : "");
                        }
                    }
                }
                if (!ide || !cJSON_IsString(ide) || !ce || !cJSON_IsString(ce) ||
                    !chk || !cJSON_IsNumber(chk) || !fnd || !cJSON_IsArray(fnd)) struct_ok = 0;
                if (chk && cJSON_IsNumber(chk)) checks_sum += (int)chk->valuedouble;
                if (chk && cJSON_IsNumber(chk) && chk->valuedouble <= 0) struct_ok = 0;
                if (fnd && cJSON_IsArray(fnd) && cJSON_GetArraySize(fnd) != 0) struct_ok = 0;
            }
            CHECK(all_pass, "全部用例 status=pass");
            CHECK(struct_ok, "每个用例含 id/category/status/checks/findings 且 checks>0");
            {
                double total_checks = 0;
                cJSON* counts = cJSON_GetObjectItemCaseSensitive(root, "counts");
                CHECK(GetNumField(counts, "checks", &total_checks) && (int)total_checks == checks_sum,
                      "counts.checks 等于各用例 checks 之和");
            }
            CHECK(FindCase(cases, "A2026-001") != NULL, "包含程序干净基线用例 A2026-001");
            CHECK(FindCase(cases, "A2026-010") != NULL, "包含证据缺哈希用例 A2026-010");
            CHECK(FindCase(cases, "A2026-020") != NULL, "包含期限超期用例 A2026-020");
            CHECK(FindCase(cases, "A2026-030") != NULL, "包含文书缺件用例 A2026-030");
            CHECK(FindCase(cases, "A2026-040") != NULL, "包含待办无责任人用例 A2026-040");
            CHECK(FindCase(cases, "A2026-050") != NULL, "包含七何要素缺失用例 A2026-050");
            CHECK(FindCase(cases, "A2026-060") != NULL, "包含质控正例 A2026-060");
            CHECK(FindCase(cases, "A2026-065") != NULL, "包含质控误报例 A2026-065");
            CHECK(FindCase(cases, "A2026-070") != NULL, "包含提案状态期望 A2026-070");
        }
    }

    /* ---------- 2. 指标校验 ---------- */
    printf("\n[2] 指标计算\n");
    {
        cJSON* metrics = cJSON_GetObjectItemCaseSensitive(root, "metrics");
        cJSON* counts = cJSON_GetObjectItemCaseSensitive(root, "counts");
        double v;
        CHECK(metrics && cJSON_IsObject(metrics), "报告包含 metrics 对象");
        CHECK(GetNumField(metrics, "reviewRecall", &v) && v == 1.0, "reviewRecall == 1");
        CHECK(GetNumField(metrics, "reviewFalsePositive", &v) && v == 0.0, "reviewFalsePositive == 0");
        CHECK(GetNumField(metrics, "caseScoreInRange", &v) && v == 1.0, "caseScoreInRange == 1");
        CHECK(GetNumField(metrics, "proposalExpectation", &v) && v == 1.0, "proposalExpectation == 1");
        CHECK(GetNumField(metrics, "qcRuleMatch", &v) && v == 1.0, "qcRuleMatch == 1");
        CHECK(GetNumField(metrics, "qcFalsePositive", &v) && v == 0.0, "qcFalsePositive == 0");
        CHECK(GetNumField(metrics, "agentFindingMatch", &v) && v == 1.0, "agentFindingMatch == 1");
        CHECK(GetNumField(metrics, "passRate", &v) && v == 1.0, "passRate == 1");
        CHECK(GetNumField(counts, "reviewRulesExpected", &v) && v >= 20, "reviewRulesExpected 非空且真实");
        CHECK(GetNumField(counts, "forbiddenRulesChecked", &v) && v >= 20, "forbiddenRulesChecked 非空且真实");
        CHECK(GetNumField(counts, "caseScoreExpected", &v) && v >= 8, "caseScoreExpected 非空且真实");
        CHECK(GetNumField(counts, "qcAlertsExpected", &v) && v == 5, "qcAlertsExpected == 5");
        CHECK(GetNumField(counts, "qcForbiddenChecked", &v) && v >= 10, "qcForbiddenChecked 真实");
        CHECK(GetNumField(counts, "proposalExpectations", &v) && v == 3, "proposalExpectations == 3");
        CHECK(GetNumField(counts, "agentFindingsExpected", &v) && v >= 6, "agentFindingsExpected >= 6");
    }

    /* ---------- 3. 报告文件与 EvalReportLoad ---------- */
    printf("\n[3] 报告文件与 EvalReportLoad\n");
    {
        char* loaded = EvalReportLoad(out_file);
        cJSON* lroot;
        CHECK(loaded != NULL, "EvalReportLoad 读取生成的报告文件");
        lroot = ParseReport(loaded);
        CHECK(lroot != NULL, "加载的报告文本为合法 JSON");
        CHECK(lroot && JsonEqual(lroot, root), "加载的报告与 EvalRunSuite 返回内容一致");
        if (lroot) cJSON_Delete(lroot);
        EvalFree(loaded);
        CHECK(EvalReportLoad("Z:\\no\\such\\report.json") == NULL, "EvalReportLoad 无效路径返回 NULL");
        {
            char badpath[1200];
            JoinPathA(badpath, sizeof(badpath), temp_root, "bad_report.json");
            WriteFileA(badpath, "{not json", 9);
            CHECK(EvalReportLoad(badpath) == NULL, "EvalReportLoad 非法 JSON 返回 NULL");
        }
    }

    /* ---------- 4. 确定性（重复运行） ---------- */
    printf("\n[4] 重复运行确定性\n");
    {
        char* report2 = EvalRunSuite(golden_dir, out_file2, NULL, NULL);
        cJSON* root2 = ParseReport(report2);
        CHECK(report2 != NULL && root2 != NULL, "第二次运行成功");
        if (root2) {
            cJSON* m1 = cJSON_GetObjectItemCaseSensitive(root, "metrics");
            cJSON* m2 = cJSON_GetObjectItemCaseSensitive(root2, "metrics");
            cJSON* c1 = cJSON_GetObjectItemCaseSensitive(root, "cases");
            cJSON* c2 = cJSON_GetObjectItemCaseSensitive(root2, "cases");
            double t1 = 0, t2 = 0;
            int cases_same = 1;
            CHECK(JsonEqual(m1, m2), "两次运行 metrics 完全一致");
            GetNumField(root, "passed", &t1);
            GetNumField(root2, "passed", &t2);
            CHECK((int)t1 == (int)t2, "两次运行 passed 一致");
            if (c1 && c2 && cJSON_IsArray(c1) && cJSON_IsArray(c2) && cJSON_GetArraySize(c1) == cJSON_GetArraySize(c2)) {
                int i, n = cJSON_GetArraySize(c1);
                for (i = 0; i < n; i++) {
                    cJSON* a = cJSON_GetArrayItem(c1, i);
                    cJSON* b = cJSON_GetArrayItem(c2, i);
                    cJSON* sa = cJSON_GetObjectItemCaseSensitive(a, "status");
                    cJSON* sb = cJSON_GetObjectItemCaseSensitive(b, "status");
                    cJSON* ia = cJSON_GetObjectItemCaseSensitive(a, "id");
                    cJSON* ib = cJSON_GetObjectItemCaseSensitive(b, "id");
                    if (!sa || !sb || !ia || !ib || strcmp(sa->valuestring, sb->valuestring) != 0 ||
                        strcmp(ia->valuestring, ib->valuestring) != 0) cases_same = 0;
                }
            } else cases_same = 0;
            CHECK(cases_same, "两次运行 case 顺序与 status 完全一致");
            cJSON_Delete(root2);
        }
        EvalFree(report2);
    }

    /* ---------- 5. 辅助 API ---------- */
    printf("\n[5] EvalDefaultGoldenDir / EvalFixtureReviewInput\n");
    {
        char* gd = EvalDefaultGoldenDir();
        CHECK(gd != NULL && (strstr(gd, "eval\\golden") != NULL || strstr(gd, "eval/golden") != NULL),
              "EvalDefaultGoldenDir 指向 eval/golden");
        EvalFree(gd);
        {
            char* ftxt = ReadFileA(golden_fixture);
            char* rin;
            cJSON* rroot;
            CHECK(ftxt != NULL, "读取样例 fixture.json");
            rin = ftxt ? EvalFixtureReviewInput(ftxt) : NULL;
            CHECK(rin != NULL, "EvalFixtureReviewInput 返回审查输入 JSON");
            rroot = ParseReport(rin);
            CHECK(rroot != NULL, "审查输入 JSON 合法");
            if (rroot) {
                cJSON* co = cJSON_GetObjectItemCaseSensitive(rroot, "case");
                cJSON* ev = cJSON_GetObjectItemCaseSensitive(rroot, "evidences");
                cJSON* idv = co ? cJSON_GetObjectItemCaseSensitive(co, "id") : NULL;
                CHECK(idv && cJSON_IsString(idv) && strcmp(idv->valuestring, "A2026-010") == 0,
                      "审查输入 case.id 正确");
                CHECK(ev && cJSON_IsArray(ev) && cJSON_GetArraySize(ev) == 1, "审查输入 evidences 映射正确");
                cJSON_Delete(rroot);
            }
            EvalFree(rin);
            free(ftxt);
        }
        {
            char* errin = EvalFixtureReviewInput("{bad");
            CHECK(errin == NULL, "EvalFixtureReviewInput 非法 JSON 返回 NULL");
        }
    }

    /* ---------- 6. 失败 + 跳过用例与指标 ---------- */
    printf("\n[6] 失败/跳过用例与指标\n");
    {
        char fail_dir[1200], case1[1200], case2[1200], path[1400];
        char* ftxt = ReadFileA(golden_fixture);
        const char* exp1 =
            "{\"case_id\":\"A2026-010\",\"category\":\"evidence\",\"expect\":{"
            "\"review_rules\":[{\"rule_id\":\"EVID_MISSING_HASH\"}],"
            "\"forbidden_rules\":[\"EVID_MISSING_HASH\"],\"case_score_min\":50}}";
        const char* fix2 =
            "{\"schema\":\"xizhao-fixture-1\",\"case_id\":\"A2026-999\",\"category\":\"evidence\","
            "\"tables\":{\"cases\":[]},\"inputs\":{\"agent_codes\":[],\"qc_rules\":false,\"meeting_id\":null}}";
        char* rep;
        cJSON* rroot;
        JoinPathA(fail_dir, sizeof(fail_dir), temp_root, "failsuite");
        JoinPathA(case1, sizeof(case1), fail_dir, "evidence\\A2026-010");
        JoinPathA(case2, sizeof(case2), fail_dir, "evidence\\A2026-999");
        MakeDirsA(case1);
        MakeDirsA(case2);
        JoinPathA(path, sizeof(path), case1, "fixture.json");
        WriteFileA(path, ftxt ? ftxt : "", strlen(ftxt ? ftxt : ""));
        JoinPathA(path, sizeof(path), case1, "expected.json");
        WriteFileA(path, exp1, strlen(exp1));
        JoinPathA(path, sizeof(path), case2, "fixture.json");
        WriteFileA(path, fix2, strlen(fix2));
        free(ftxt);

        rep = EvalRunSuite(fail_dir, fail_out, NULL, NULL);
        rroot = ParseReport(rep);
        CHECK(rroot != NULL, "失败用例集报告合法");
        if (rroot) {
            double v;
            CHECK(GetNumField(rroot, "total", &v) && (int)v == 2, "失败用例集 total == 2");
            CHECK(GetNumField(rroot, "passed", &v) && (int)v == 0, "失败用例集 passed == 0");
            CHECK(GetNumField(rroot, "failed", &v) && (int)v == 1, "失败用例集 failed == 1");
            CHECK(GetNumField(rroot, "skipped", &v) && (int)v == 1, "缺 expected.json 用例计入 skipped == 1");
            {
                cJSON* metrics = cJSON_GetObjectItemCaseSensitive(rroot, "metrics");
                cJSON* cases = cJSON_GetObjectItemCaseSensitive(rroot, "cases");
                CHECK(GetNumField(metrics, "reviewRecall", &v) && v == 1.0, "失败集 reviewRecall == 1（规则命中）");
                CHECK(GetNumField(metrics, "reviewFalsePositive", &v) && v == 1.0,
                      "失败集 reviewFalsePositive == 1（命中禁止规则）");
                CHECK(GetNumField(metrics, "caseScoreInRange", &v) && v == 1.0, "失败集 caseScoreInRange == 1");
                CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(metrics, "qcRuleMatch")),
                      "无 qc 期望时 qcRuleMatch 为 null");
                CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(metrics, "proposalExpectation")),
                      "无提案期望时 proposalExpectation 为 null");
                CHECK(cJSON_IsNull(cJSON_GetObjectItemCaseSensitive(metrics, "agentFindingMatch")),
                      "无 agent 期望时 agentFindingMatch 为 null");
                if (cases && cJSON_IsArray(cases)) {
                    cJSON* c1 = FindCase(cases, "A2026-010");
                    cJSON* c2 = FindCase(cases, "A2026-999");
                    cJSON* st1 = c1 ? cJSON_GetObjectItemCaseSensitive(c1, "status") : NULL;
                    cJSON* st2 = c2 ? cJSON_GetObjectItemCaseSensitive(c2, "status") : NULL;
                    cJSON* f1 = c1 ? cJSON_GetObjectItemCaseSensitive(c1, "findings") : NULL;
                    CHECK(st1 && cJSON_IsString(st1) && strcmp(st1->valuestring, "fail") == 0,
                          "预期失败用例 status=fail");
                    CHECK(st2 && cJSON_IsString(st2) && strcmp(st2->valuestring, "skipped") == 0,
                          "缺 expected.json 用例 status=skipped");
                    CHECK(f1 && cJSON_IsArray(f1) && cJSON_GetArraySize(f1) >= 1,
                          "失败用例 findings 非空");
                    if (f1 && cJSON_IsArray(f1) && cJSON_GetArraySize(f1) >= 1) {
                        cJSON* f = cJSON_GetArrayItem(f1, 0);
                        cJSON* chk = cJSON_GetObjectItemCaseSensitive(f, "check");
                        CHECK(chk && cJSON_IsString(chk) &&
                              strncmp(chk->valuestring, "forbidden_rule:", 15) == 0,
                              "findings[0].check 为 forbidden_rule 命中");
                    }
                }
            }
            cJSON_Delete(rroot);
        }
        EvalFree(rep);
    }

    /* ---------- 7. EvalHooks 注入 ---------- */
    printf("\n[7] EvalHooks 注入覆盖\n");
    {
        char hook_dir[1200], cdir[1200], path[1400];
        const char* exp_hook =
            "{\"case_id\":\"A2026-060\",\"category\":\"qc\",\"expect\":{"
            "\"review_rules\":[{\"rule_id\":\"HOOK_INJECTED_RULE\",\"severity\":\"info\",\"entity_id\":\"A2026-060\"}],"
            "\"case_score_min\":80,\"case_score_max\":90}}";
        /* 使用 A2026-060 fixture 内容，但改 case_id/category 会触发一致性检查；
           因此直接用 A2026-060 黄金 fixture 文件内容（其 case_id 为 A2026-060）。 */
        char gfix2[1200];
        char* ftxt2;
        EvalHooks hooks;
        char* rep;
        cJSON* rroot;
        JoinPathA(gfix2, sizeof(gfix2), golden_dir, "qc\\A2026-060\\fixture.json");
        ftxt2 = ReadFileA(gfix2);
        JoinPathA(hook_dir, sizeof(hook_dir), temp_root, "hooksuite");
        JoinPathA(cdir, sizeof(cdir), hook_dir, "qc\\A2026-060");
        MakeDirsA(cdir);
        JoinPathA(path, sizeof(path), cdir, "fixture.json");
        WriteFileA(path, ftxt2 ? ftxt2 : "", strlen(ftxt2 ? ftxt2 : ""));
        JoinPathA(path, sizeof(path), cdir, "expected.json");
        WriteFileA(path, exp_hook, strlen(exp_hook));
        free(ftxt2);

        memset(&hooks, 0, sizeof(hooks));
        hooks.version = EVAL_HOOKS_VERSION;
        hooks.run_case = HookRun;
        rep = EvalRunSuite(hook_dir, hook_out, &hooks, NULL);
        rroot = ParseReport(rep);
        CHECK(rroot != NULL, "hook 用例集报告合法");
        if (rroot) {
            double v;
            cJSON* mode = cJSON_GetObjectItemCaseSensitive(rroot, "mode");
            cJSON* metrics = cJSON_GetObjectItemCaseSensitive(rroot, "metrics");
            CHECK(GetNumField(rroot, "total", &v) && (int)v == 1, "hook 集 total == 1");
            CHECK(GetNumField(rroot, "passed", &v) && (int)v == 1, "hook 集 passed == 1");
            CHECK(GetNumField(rroot, "failed", &v) && (int)v == 0, "hook 集 failed == 0");
            CHECK(mode && cJSON_IsString(mode) && strcmp(mode->valuestring, "hooks") == 0,
                  "hook 覆盖时 mode=hooks");
            CHECK(GetNumField(metrics, "reviewRecall", &v) && v == 1.0,
                  "hook 集 reviewRecall == 1（来自注入规则）");
            CHECK(GetNumField(metrics, "caseScoreInRange", &v) && v == 1.0,
                  "hook 集 caseScoreInRange == 1（来自注入评分 88）");
            cJSON_Delete(rroot);
        }
        EvalFree(rep);
    }

    /* ---------- 8. 默认报告输出路径（out_file=NULL） ---------- */
    printf("\n[8] 默认报告输出路径\n");
    {
        char def_dir[1200], def_golden[1400], def_case[1500], path[1700];
        char gfix3[1200], gexp3[1200];
        char* ftxt;
        char* etxt;
        char* repdef;
        cJSON* rroot;
        JoinPathA(def_dir, sizeof(def_dir), temp_root, "defsuite");
        JoinPathA(def_golden, sizeof(def_golden), def_dir, "golden");
        JoinPathA(def_case, sizeof(def_case), def_golden, "evidence\\A2026-010");
        JoinPathA(gfix3, sizeof(gfix3), golden_dir, "evidence\\A2026-010\\fixture.json");
        JoinPathA(gexp3, sizeof(gexp3), golden_dir, "evidence\\A2026-010\\expected.json");
        ftxt = ReadFileA(gfix3);
        etxt = ReadFileA(gexp3);
        CHECK(ftxt != NULL && etxt != NULL, "读取默认路径测试夹具");
        MakeDirsA(def_case);
        JoinPathA(path, sizeof(path), def_case, "fixture.json");
        WriteFileA(path, ftxt ? ftxt : "", strlen(ftxt ? ftxt : ""));
        JoinPathA(path, sizeof(path), def_case, "expected.json");
        WriteFileA(path, etxt ? etxt : "", strlen(etxt ? etxt : ""));
        free(ftxt);
        free(etxt);
        repdef = EvalRunSuite(def_golden, NULL, NULL, NULL);
        CHECK(repdef != NULL, "out_file=NULL 时 EvalRunSuite 成功");
        {
            char pat[1500];
            WIN32_FIND_DATAA fd;
            HANDLE h;
            snprintf(pat, sizeof(pat), "%s\\report_*.json", def_dir);
            h = FindFirstFileA(pat, &fd);
            CHECK(h != INVALID_HANDLE_VALUE, "默认在 golden 上级目录生成 report_<timestamp>.json");
            if (h != INVALID_HANDLE_VALUE) {
                char rpath[1700];
                JoinPathA(rpath, sizeof(rpath), def_dir, fd.cFileName);
                FindClose(h);
                {
                    char* loaded = EvalReportLoad(rpath);
                    rroot = ParseReport(loaded);
                    CHECK(rroot != NULL, "默认生成的报告可被 EvalReportLoad 读取");
                    if (rroot) {
                        double v;
                        CHECK(GetNumField(rroot, "total", &v) && (int)v == 1, "默认报告 total == 1");
                        cJSON_Delete(rroot);
                    }
                    EvalFree(loaded);
                }
            }
        }
        EvalFree(repdef);
    }

    if (root) cJSON_Delete(root);
    EvalFree(report);
    RemoveTreeA(temp_root);

    printf("\n=== 结果：PASS %d FAIL %d ===\n", g_pass, g_fail);
    if (g_fail == 0) printf("PASS %d FAIL 0\n", g_pass);
    return g_fail == 0 ? 0 : 1;
}
