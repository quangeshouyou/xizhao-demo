/* scripts/test_webfix_regress.c - 关键修复点回归测试（纯模块，无完整服务依赖）
 *
 * 覆盖：
 *   1. compliance.c 本地链式时间戳：追加/校验/篡改检测真实执行；HMAC 密钥与链分离
 *      （链文件无 key 字段，独立 tsa_chain.key 存在且为 DPAPI 加密格式，校验报告含 key_source）。
 *   2. eval.c 黄金集：total 与文件系统 fixture.json 数量一致、passed==total；
 *      两次运行结果 JSON 的 metrics 与 cases 状态序列逐项一致（确定性）。
 *   3. kg.c / qc_rules.c 关键修复点静态文本检查（明确标注 STATIC，单独计数，
 *      不混入功能断言 PASS 计数，避免虚高）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "compliance.h"
#include "eval.h"
#include "cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0, g_skip = 0;
static int g_static_pass = 0, g_static_fail = 0, g_static_skip = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

#define SKIP(msg) do { \
    g_skip++; printf("  [SKIP] %s\n", msg); \
} while (0)

#define SCHECK(cond, msg) do { \
    if (cond) { g_static_pass++; printf("  [STATIC PASS] %s\n", msg); } \
    else { g_static_fail++; printf("  [STATIC FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

#define SSKIP(msg) do { \
    g_static_skip++; printf("  [STATIC SKIP] %s\n", msg); \
} while (0)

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

static int WriteFileA(const char* path, const void* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

static char* ReadFileAllocA(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    long n;
    char* b;
    if (outLen) *outLen = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    b = (char*)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    if (outLen) *outLen = (size_t)n;
    fclose(f);
    return b;
}

static void JoinPathA(char* out, size_t cap, const char* a, const char* b) {
    snprintf(out, cap, "%s\\%s", a, b);
}

/* 递归统计 fixture.json 数量（与 eval.c 的扫描规则一致：仅按文件名） */
static int CountFixturesRec(const char* dir) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int count = 0;
    snprintf(pat, sizeof(pat), "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    do {
        char child[2048];
        if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
        snprintf(child, sizeof(child), "%s\\%s", dir, fd.cFileName);
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            count += CountFixturesRec(child);
        } else if (_stricmp(fd.cFileName, "fixture.json") == 0) {
            count++;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return count;
}

/* ---------------- 1. 时间戳链 ---------------- */
static void TestTimestampChain(const char* tmpDir) {
    char chain[1200], repJsonPath[1200], tampered[1200];
    char hashA[65], hashB[65];
    char* resp = NULL;
    char* report = NULL;
    char* raw = NULL;
    size_t rawLen = 0;
    cJSON* root = NULL;
    cJSON* recs = NULL;
    int rc, i;

    printf("\n[1] compliance.c 本地链式时间戳\n");
    JoinPathA(chain, sizeof(chain), tmpDir, "tsa_chain.json");
    /* 注意：compliance.c 用 getenv() 读取路径，必须同步 CRT 环境（_putenv_s），
     * 仅 SetEnvironmentVariableA 不会更新 CRT 缓存的 environ。 */
    _putenv_s("XIZHAO_TSA_CHAIN", chain);

    memset(hashA, 'a', 64); hashA[64] = 0;
    memset(hashB, 'b', 64); hashB[64] = 0;

    rc = TimeStampRequest(hashA, &resp);
    CHECK(rc == 0 && resp != NULL, "首次 TimeStampRequest 成功");
    if (resp) {
        cJSON* r = cJSON_Parse(resp);
        cJSON* seq = r ? cJSON_GetObjectItemCaseSensitive(r, "seq") : NULL;
        cJSON* rh = r ? cJSON_GetObjectItemCaseSensitive(r, "record_hash") : NULL;
        CHECK(r != NULL && seq && cJSON_IsNumber(seq) && (int)seq->valuedouble == 1,
              "响应 seq == 1");
        CHECK(rh && cJSON_IsString(rh) && strlen(rh->valuestring) == 64,
              "响应含 64 位十六进制 record_hash");
        if (r) cJSON_Delete(r);
        free(resp);
        resp = NULL;
    }

    rc = TimeStampVerifyChain(chain, &report);
    CHECK(rc == 0 && report != NULL, "首次追加后 TimeStampVerifyChain 返回完整(0)");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        cJSON* ok = rj ? cJSON_GetObjectItemCaseSensitive(rj, "ok") : NULL;
        cJSON* chk = rj ? cJSON_GetObjectItemCaseSensitive(rj, "checked") : NULL;
        CHECK(ok && cJSON_IsTrue(ok), "校验报告 ok=true");
        CHECK(chk && cJSON_IsNumber(chk) && (int)chk->valuedouble == 1, "校验报告 checked==1");
        if (rj) cJSON_Delete(rj);
        free(report);
        report = NULL;
    }

    raw = ReadFileAllocA(chain, &rawLen);
    CHECK(raw != NULL && rawLen > 0, "时间戳链文件已生成");
    root = raw ? cJSON_Parse(raw) : NULL;
    recs = root ? cJSON_GetObjectItemCaseSensitive(root, "records") : NULL;
    CHECK(root && cJSON_IsObject(root) && recs && cJSON_IsArray(recs) &&
          cJSON_GetArraySize(recs) == 1, "链文件 JSON 含 1 条 records");

    /* 篡改检测：复制链文件并翻转 record_hash 中一个十六进制字符 */
    if (raw) {
        char* copy = (char*)malloc(rawLen + 1);
        if (copy) {
            memcpy(copy, raw, rawLen + 1);
            {
                /* cJSON_Print 格式化输出为 "record_hash":\t"..."，需跳过空白再定位引号 */
                const char* tag = "\"record_hash\"";
                char* p = strstr(copy, tag);
                int changed = 0;
                if (p) {
                    char* q = p + strlen(tag);
                    while (*q && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
                    if (*q == ':') q++;
                    while (*q && (*q == ' ' || *q == '\t' || *q == '\r' || *q == '\n')) q++;
                    if (*q == '"') {
                        q++;
                        if (q[3] == '0') q[3] = '1';
                        else if (q[3]) q[3] = '0';
                        changed = 1;
                    }
                }
                CHECK(changed, "成功构造篡改副本（翻转 record_hash 十六进制字符）");
            }
            JoinPathA(tampered, sizeof(tampered), tmpDir, "tsa_chain_tampered.json");
            WriteFileA(tampered, copy, rawLen);
            free(copy);
            report = NULL;
            rc = TimeStampVerifyChain(tampered, &report);
            CHECK(rc == 1, "篡改 record_hash 后 TimeStampVerifyChain 返回断裂/篡改(1)");
            if (report) {
                cJSON* tj = cJSON_Parse(report);
                cJSON* ok = tj ? cJSON_GetObjectItemCaseSensitive(tj, "ok") : NULL;
                CHECK(ok && cJSON_IsFalse(ok), "篡改后校验报告 ok=false");
                if (tj) cJSON_Delete(tj);
                free(report);
                report = NULL;
            }
        }
    }

    rc = TimeStampRequest(hashB, &resp);
    CHECK(rc == 0 && resp != NULL, "追加第二条 TimeStampRequest 成功");
    if (resp) {
        cJSON* r = cJSON_Parse(resp);
        cJSON* seq = r ? cJSON_GetObjectItemCaseSensitive(r, "seq") : NULL;
        CHECK(r && seq && cJSON_IsNumber(seq) && (int)seq->valuedouble == 2,
              "第二条响应 seq == 2");
        if (r) cJSON_Delete(r);
        free(resp);
        resp = NULL;
    }
    rc = TimeStampVerifyChain(chain, &report);
    CHECK(rc == 0, "两条记录后链仍完整(0)");
    if (report) { free(report); report = NULL; }

    /* 密钥分离判定：链 JSON 不得内嵌 key，独立密钥文件必须存在且为 DPAPI 加密格式 */
    {
        int keyInChain = 0;
        char keyPath[1200];
        char* raw2 = ReadFileAllocA(chain, &rawLen);
        cJSON* root2 = raw2 ? cJSON_Parse(raw2) : NULL;
        JoinPathA(keyPath, sizeof(keyPath), tmpDir, "tsa_chain.key");
        CHECK(root2 != NULL, "读取最终时间戳链文件用于密钥分离判定");
        if (root2) {
            if (cJSON_GetObjectItemCaseSensitive(root2, "key") != NULL) keyInChain = 1;
            if (raw2 && strstr(raw2, "\"key\"") != NULL) keyInChain = 1;
            CHECK(!keyInChain, "时间戳链文件不再内嵌 HMAC 密钥（无 key 字段）");
            {
                const char* keyId = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root2, "key_id"));
                CHECK(keyId && !strcmp(keyId, "local-chain-v1"), "链文件仅记录 key_id=local-chain-v1");
            }
        }
        {
            size_t keyRawLen = 0;
            char* keyRaw = ReadFileAllocA(keyPath, &keyRawLen);
            CHECK(keyRaw != NULL && keyRawLen >= 16, "独立密钥文件 tsa_chain.key 已生成");
            CHECK(keyRaw != NULL && keyRawLen >= 16 && memcmp(keyRaw, "XZTSKEY1", 8) == 0 &&
                  (unsigned char)keyRaw[9] == 1, "独立密钥文件为 DPAPI 加密格式（magic + protection=1）");
            free(keyRaw);
        }
        /* 校验报告应包含 key_source 且指向独立密钥 */
        report = NULL;
        rc = TimeStampVerifyChain(chain, &report);
        if (rc == 0 && report) {
            cJSON* vj = cJSON_Parse(report);
            const char* ks = vj ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vj, "key_source")) : NULL;
            CHECK(ks && (!strcmp(ks, "keyfile-dpapi") || !strcmp(ks, "keyfile-plaintext") ||
                         !strcmp(ks, "chain-migrated")), "校验报告含 key_source 且指向独立密钥");
            if (vj) cJSON_Delete(vj);
        } else {
            CHECK(0, "密钥分离后 TimeStampVerifyChain 返回完整(0)并含报告");
        }
        free(report); report = NULL;
        if (root2) cJSON_Delete(root2);
        free(raw2);
    }

    if (root) cJSON_Delete(root);
    free(raw);
    _putenv_s("XIZHAO_TSA_CHAIN", "");
    (void)i;
}

/* ---------------- 2. eval 黄金集确定性与一致性 ---------------- */
static void TestEvalGolden(const char* tmpDir) {
    const char* golden = "eval\\golden";
    char rep1Path[1200], rep2Path[1200];
    int fsCount = 0;
    char* r1 = NULL;
    char* r2 = NULL;
    cJSON* j1 = NULL;
    cJSON* j2 = NULL;

    printf("\n[2] eval.c 黄金集一致性/确定性\n");
    fsCount = CountFixturesRec(golden);
    printf("  文件系统 fixture.json 数量: %d\n", fsCount);
    CHECK(fsCount > 0, "golden 目录存在 fixture.json");

    JoinPathA(rep1Path, sizeof(rep1Path), tmpDir, "eval_rep1.json");
    JoinPathA(rep2Path, sizeof(rep2Path), tmpDir, "eval_rep2.json");
    r1 = EvalRunSuite(golden, rep1Path, NULL, NULL);
    r2 = EvalRunSuite(golden, rep2Path, NULL, NULL);
    CHECK(r1 != NULL && r2 != NULL, "两次 EvalRunSuite 均返回报告");
    j1 = r1 ? cJSON_Parse(r1) : NULL;
    j2 = r2 ? cJSON_Parse(r2) : NULL;
    CHECK(j1 != NULL && j2 != NULL, "两份报告均为合法 JSON");

    if (j1 && j2) {
        cJSON* total = cJSON_GetObjectItemCaseSensitive(j1, "total");
        cJSON* passed = cJSON_GetObjectItemCaseSensitive(j1, "passed");
        cJSON* failed = cJSON_GetObjectItemCaseSensitive(j1, "failed");
        double totalV = (total && cJSON_IsNumber(total)) ? total->valuedouble : -1;
        double passedV = (passed && cJSON_IsNumber(passed)) ? passed->valuedouble : -1;
        double failedV = (failed && cJSON_IsNumber(failed)) ? failed->valuedouble : -1;
        printf("  total=%d passed=%d failed=%d fs=%d\n",
               (int)totalV, (int)passedV, (int)failedV, fsCount);
        CHECK((int)totalV == fsCount, "报告 total 与文件系统 fixture 数量一致");
        CHECK((int)passedV == (int)totalV, "报告 passed == total");
        CHECK((int)failedV == 0, "报告 failed == 0");

        /* metrics 一致性（序列化为紧凑 JSON 比较） */
        {
            cJSON* m1 = cJSON_GetObjectItemCaseSensitive(j1, "metrics");
            cJSON* m2 = cJSON_GetObjectItemCaseSensitive(j2, "metrics");
            char* s1 = m1 ? cJSON_PrintUnformatted(m1) : NULL;
            char* s2 = m2 ? cJSON_PrintUnformatted(m2) : NULL;
            CHECK(m1 && m2 && cJSON_IsObject(m1) && cJSON_IsObject(m2) &&
                  s1 && s2 && strcmp(s1, s2) == 0, "两次运行 metrics JSON 完全一致");
            free(s1);
            free(s2);
        }
        /* counts 一致性 */
        {
            cJSON* c1 = cJSON_GetObjectItemCaseSensitive(j1, "counts");
            cJSON* c2 = cJSON_GetObjectItemCaseSensitive(j2, "counts");
            char* s1 = c1 ? cJSON_PrintUnformatted(c1) : NULL;
            char* s2 = c2 ? cJSON_PrintUnformatted(c2) : NULL;
            CHECK(c1 && c2 && s1 && s2 && strcmp(s1, s2) == 0, "两次运行 counts JSON 完全一致");
            free(s1);
            free(s2);
        }
        /* cases 状态序列一致性 */
        {
            cJSON* cs1 = cJSON_GetObjectItemCaseSensitive(j1, "cases");
            cJSON* cs2 = cJSON_GetObjectItemCaseSensitive(j2, "cases");
            int n1 = (cs1 && cJSON_IsArray(cs1)) ? cJSON_GetArraySize(cs1) : -1;
            int n2 = (cs2 && cJSON_IsArray(cs2)) ? cJSON_GetArraySize(cs2) : -1;
            int sameSeq = (n1 >= 0 && n1 == n2);
            int allPass = (n1 > 0);
            int k;
            CHECK(n1 == fsCount && n2 == fsCount, "两次 cases 数组长度均等于 total");
            for (k = 0; sameSeq && k < n1; k++) {
                cJSON* a = cJSON_GetArrayItem(cs1, k);
                cJSON* b = cJSON_GetArrayItem(cs2, k);
                cJSON* aid = a ? cJSON_GetObjectItemCaseSensitive(a, "id") : NULL;
                cJSON* bid = b ? cJSON_GetObjectItemCaseSensitive(b, "id") : NULL;
                cJSON* ast = a ? cJSON_GetObjectItemCaseSensitive(a, "status") : NULL;
                cJSON* bst = b ? cJSON_GetObjectItemCaseSensitive(b, "status") : NULL;
                if (!aid || !bid || !ast || !bst || !cJSON_IsString(aid) || !cJSON_IsString(bid) ||
                    !cJSON_IsString(ast) || !cJSON_IsString(bst) ||
                    strcmp(aid->valuestring, bid->valuestring) != 0 ||
                    strcmp(ast->valuestring, bst->valuestring) != 0) {
                    sameSeq = 0;
                }
                if (ast && cJSON_IsString(ast) && strcmp(ast->valuestring, "pass") != 0) allPass = 0;
            }
            CHECK(sameSeq, "两次运行 cases 的 id/status 状态序列逐项一致（确定性）");
            CHECK(allPass, "所有 cases 状态均为 pass");
        }
    }

    if (j1) cJSON_Delete(j1);
    if (j2) cJSON_Delete(j2);
    EvalFree(r1);
    EvalFree(r2);
}

/* ---------------- 3. kg.c / qc_rules.c 静态文本检查 ---------------- */
static void StaticCheckText(const char* path, const char* needles[], int n,
                            const char* label, int allowSkip) {
    size_t len = 0;
    char* src = ReadFileAllocA(path, &len);
    if (!src) {
        if (allowSkip) SSKIP(label);
        else SCHECK(0, label);
        printf("       - 原因：无法读取 %s\n", path);
        return;
    }
    {
        int i, all = 1;
        for (i = 0; i < n; i++) {
            if (!strstr(src, needles[i])) { all = 0; break; }
        }
        if (all) SCHECK(1, label);
        else if (allowSkip) SSKIP(label);
        else SCHECK(0, label);
    }
    free(src);
}

static void TestStaticChecks(void) {
    const char* kgNeedCoalesce[] = { "COALESCE(" };
    const char* kgNeedBegin[] = { "BEGIN IMMEDIATE" };
    const char* kgNeedValid[] = { "valid_until<" };
    const char* kgNeedValidAlt[] = { "valid_until <" };
    const char* qcNeedCoalesce[] = { "COALESCE(" };
    const char* autoNeed[] = { "sqlite3_get_autocommit" };
    char* s;
    size_t len = 0;

    printf("\n[3] kg.c / qc_rules.c 关键修复点静态文本检查（STATIC，不计入功能 PASS）\n");

    StaticCheckText("kg.c", kgNeedBegin, 1, "kg.c 存在 BEGIN IMMEDIATE 事务保护", 0);
    StaticCheckText("kg.c", kgNeedCoalesce, 1, "kg.c 查询使用 COALESCE 处理 NULL", 0);

    s = ReadFileAllocA("kg.c", &len);
    if (s) {
        int hasValid = (strstr(s, "valid_until<") != NULL) || (strstr(s, "valid_until <") != NULL);
        SCHECK(hasValid, "kg.c 存在 valid_until 过期判定（valid_until < ...）");
        free(s);
    } else {
        SCHECK(0, "kg.c 存在 valid_until 过期判定（valid_until < ...）");
    }
    StaticCheckText("qc_rules.c", qcNeedCoalesce, 1, "qc_rules.c 查询使用 COALESCE 处理 NULL", 0);

    /* sqlite3_get_autocommit：另一 agent 可能尚未落地，缺失则标记 SKIP（不算失败） */
    {
        const char* files[] = { "kg.c", "qc_rules.c", "db.c" };
        int i, found = 0;
        for (i = 0; i < 3 && !found; i++) {
            s = ReadFileAllocA(files[i], &len);
            if (s) {
                if (strstr(s, autoNeed[0])) found = 1;
                free(s);
            }
        }
        if (found) SCHECK(1, "kg.c/qc_rules.c/db.c 存在 sqlite3_get_autocommit 事务状态保护");
        else SSKIP("sqlite3_get_autocommit 尚未出现在 kg.c/qc_rules.c/db.c（相关修复尚未落地或采用其他保护方式）");
    }
    (void)kgNeedValid;
    (void)kgNeedValidAlt;
}

int main(void) {
    char tmpDir[1200];
    char baseTemp[MAX_PATH];
    DWORD n;
    char* prevChain = NULL;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 关键修复回归测试（时间戳链/eval 确定性/静态检查） ===\n");

    /* 保存原有 XIZHAO_TSA_CHAIN（CRT 环境）以便结束后恢复 */
    {
        const char* old = getenv("XIZHAO_TSA_CHAIN");
        if (old && *old) prevChain = _strdup(old);
    }

    n = GetTempPathA(sizeof(baseTemp), baseTemp);
    if (n == 0 || n >= sizeof(baseTemp)) strcpy(baseTemp, ".");
    snprintf(tmpDir, sizeof(tmpDir), "%sxizhao_webfix_%lu", baseTemp,
             (unsigned long)GetCurrentProcessId());
    RemoveTreeA(tmpDir);
    MakeDirsA(tmpDir);
    printf("临时目录：%s\n", tmpDir);

    TestTimestampChain(tmpDir);
    TestEvalGolden(tmpDir);
    TestStaticChecks();

    _putenv_s("XIZHAO_TSA_CHAIN", prevChain ? prevChain : "");
    free(prevChain);
    RemoveTreeA(tmpDir);

    printf("\n=== 结果：PASS %d FAIL %d SKIP %d ===\n", g_pass, g_fail, g_skip);
    printf("静态检查（不计入功能 PASS）：STATIC PASS %d FAIL %d SKIP %d\n",
           g_static_pass, g_static_fail, g_static_skip);
    printf("PASS %d FAIL %d SKIP %d\n", g_pass, g_fail, g_skip);
    return (g_fail == 0 && g_static_fail == 0) ? 0 : 1;
}
