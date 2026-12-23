/* scripts/test_harness.c - Harness 模块真实 SQLite 自测
 * 覆盖：agent_todos CRUD/校验、agent_usage 真实/估算用量聚合、agent_budgets 预算检查与审计、
 *       确定性上下文压缩（保 system/最新+压缩比标注）、HMAC-SHA256 签名与时间窗、
 *       同步令牌轮换（旧令牌立即失效）、失败限流固定窗口、角色与 token 估算。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../db.h"
#include "../harness.h"
#include "../cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static const char* JS(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int JB(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return v && cJSON_IsTrue(v);
}
static double JN(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsNumber(v)) ? v->valuedouble : -999999.0;
}
static cJSON* JP(const char* s) { return s ? cJSON_Parse(s) : NULL; }

static void TestTodos(void) {
    printf("== A. agent_todos ==\n");
    {
        cJSON* req = cJSON_Parse("{\"case_id\":\"case_h_todo\",\"agent\":\"planner\",\"title\":\"提取物证清单\",\"priority\":3,\"meta\":{\"step\":1}}");
        int http = 0;
        char* r = HarnessTodoSaveJson(req, &http);
        cJSON* j = JP(r);
        cJSON* todo = j ? cJSON_GetObjectItemCaseSensitive(j, "todo") : NULL;
        char idbuf[96] = "";
        CHECK(j && JB(j, "ok") && JB(j, "created"), "save 新建任务成功");
        CHECK(todo && !strcmp(JS(todo, "title"), "提取物证清单") && !strcmp(JS(todo, "status"), "pending")
              && JN(todo, "priority") == 3, "save 字段/默认 pending 正确");
        if (todo) {
            cJSON* meta = cJSON_GetObjectItemCaseSensitive(todo, "meta");
            cJSON* stepv = meta ? cJSON_GetObjectItemCaseSensitive(meta, "step") : NULL;
            CHECK(stepv && cJSON_IsNumber(stepv) && stepv->valueint == 1, "meta.step == 1");
            snprintf(idbuf, sizeof(idbuf), "%s", JS(todo, "id"));
            CHECK(strlen(idbuf) > 4, "todo id 已生成");
        }
        cJSON_Delete(j); free(r); cJSON_Delete(req);

        if (idbuf[0]) {
            char body[512];
            _snprintf(body, sizeof(body),
                "{\"action\":\"update\",\"id\":\"%s\",\"status\":\"doing\",\"priority\":1}", idbuf);
            body[sizeof(body) - 1] = 0;
            req = cJSON_Parse(body);
            http = 0;
            r = HarnessTodoUpdateJson(req, &http);
            j = JP(r);
            todo = j ? cJSON_GetObjectItemCaseSensitive(j, "todo") : NULL;
            CHECK(j && JB(j, "ok") && todo && !strcmp(JS(todo, "status"), "doing") && JN(todo, "priority") == 1,
                  "update 状态 doing / 优先级 1");
            cJSON_Delete(j); free(r); cJSON_Delete(req);

            {
                char* lj = HarnessTodosJson("case_h_todo", "", "", "doing", 10);
                cJSON* l = JP(lj);
                cJSON* arr = l ? cJSON_GetObjectItemCaseSensitive(l, "todos") : NULL;
                cJSON* first = arr ? cJSON_GetArrayItem(arr, 0) : NULL;
                CHECK(l && JB(l, "ok") && JN(l, "count") == 1 && first && !strcmp(JS(first, "id"), idbuf),
                      "list 按 case_id+status 过滤命中");
                cJSON_Delete(l); free(lj);
            }
            {
                char body2[256];
                _snprintf(body2, sizeof(body2), "{\"action\":\"delete\",\"id\":\"%s\"}", idbuf);
                body2[sizeof(body2) - 1] = 0;
                req = cJSON_Parse(body2);
                http = 0;
                r = HarnessTodoDeleteJson(req, &http);
                j = JP(r);
                CHECK(j && JB(j, "ok") && http == 200, "delete 成功返回 200");
                cJSON_Delete(j); free(r); cJSON_Delete(req);
                req = cJSON_Parse(body2);
                http = 0;
                r = HarnessTodoDeleteJson(req, &http);
                j = JP(r);
                CHECK(http == 404 && j && !JB(j, "ok"), "重复 delete 返回 404");
                cJSON_Delete(j); free(r); cJSON_Delete(req);
            }
        }
    }
    {
        cJSON* req = cJSON_Parse("{\"action\":\"save\",\"title\":\"坏状态\",\"status\":\"bogus\"}");
        int http = 0;
        char* r = HarnessTodoSaveJson(req, &http);
        cJSON* j = JP(r);
        CHECK(http == 400 && j && !JB(j, "ok"), "非法 status 返回 400");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
    }
    {
        cJSON* req = cJSON_Parse("{\"id\":\"todo_fixed_1\",\"title\":\"固定ID任务\",\"case_id\":\"case_h_todo\"}");
        int http = 0;
        char* r = HarnessTodoSaveJson(req, &http);
        cJSON* j = JP(r);
        CHECK(j && JB(j, "ok") && JB(j, "created"), "指定 id 首次 save 创建");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        req = cJSON_Parse("{\"id\":\"todo_fixed_1\",\"title\":\"固定ID任务-改\",\"case_id\":\"case_h_todo\"}");
        r = HarnessTodoSaveJson(req, &http);
        j = JP(r);
        CHECK(j && JB(j, "ok") && !JB(j, "created") && strcmp(JS(j, "action"), "update") == 0, "同 id 重复 save 幂等更新");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        req = cJSON_Parse("{\"action\":\"delete\",\"ids\":[\"todo_fixed_1\"]}");
        http = 0;
        r = HarnessTodoDeleteJson(req, &http);
        j = JP(r);
        CHECK(j && JB(j, "ok") && JN(j, "deleted") == 1, "批量 delete ids 删除 1 条");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
    }
    DbRun("DELETE FROM agent_todos WHERE case_id='case_h_todo'", NULL, 0);
}

static void TestUsageBudget(void) {
    printf("== B. agent_usage / agent_budgets ==\n");
    DbRun("DELETE FROM agent_usage WHERE case_id IN ('case_h_use','case_h_bud')", NULL, 0);
    DbRun("DELETE FROM agent_budgets WHERE scope IN ('case_h_use','case_h_bud')", NULL, 0);
    DbRun("DELETE FROM app_settings WHERE k IN ('ai_budget_daily_tokens','ai_budget_daily_calls')", NULL, 0);
    /* 真实 usage（estimated=0）与估算 usage（estimated=1，pt=chars*2/3, ct=chars*2/3 => 20+40=60） */
    HarnessUsageRecord("case_h_use", "", "chat", "deepseek-flash", 100, 50, 150, 0, 10, 20, 80, 1, "");
    HarnessUsageRecord("case_h_use", "", "summary", "deepseek-flash", 0, 0, 0, 1, 30, 60, 40, 1, "");
    {
        char* js = HarnessUsageJson("case_h_use", "", "", "", 20);
        cJSON* j = JP(js);
        cJSON* sum = j ? cJSON_GetObjectItemCaseSensitive(j, "summary") : NULL;
        cJSON* br = j ? cJSON_GetObjectItemCaseSensitive(j, "by_role") : NULL;
        cJSON* rows = j ? cJSON_GetObjectItemCaseSensitive(j, "usage") : NULL;
        CHECK(j && JB(j, "ok"), "GET usage JSON ok");
        CHECK(sum && JN(sum, "calls") == 2 && JN(sum, "total_tokens") == 210,
              "summary calls=2 total_tokens=210（150+20+40）");
        CHECK(sum && JN(sum, "estimated_calls") == 1, "summary estimated_calls=1");
        CHECK(br && cJSON_GetArraySize(br) == 2, "by_role 按角色聚合 2 组");
        CHECK(rows && cJSON_GetArraySize(rows) == 2, "usage 明细 2 条");
        {
            int estTrue = 0, estFalse = 0;
            for (int i = 0; rows && i < cJSON_GetArraySize(rows); i++) {
                cJSON* row = cJSON_GetArrayItem(rows, i);
                if (JB(row, "estimated")) estTrue++; else estFalse++;
            }
            CHECK(estTrue == 1 && estFalse == 1, "estimated 标志忠实标记真实/估算");
        }
        {
            const char* note = JS(j, "note");
            CHECK(strstr(note, "估算") != NULL, "usage note 标注估算说明");
        }
        cJSON_Delete(j); free(js);
        js = HarnessUsageJson("case_h_use", "", "", "summary", 20);
        j = JP(js);
        sum = j ? cJSON_GetObjectItemCaseSensitive(j, "summary") : NULL;
        CHECK(sum && JN(sum, "calls") == 1 && JN(sum, "estimated_calls") == 1, "role 过滤仅剩 summary 1 次估算");
        cJSON_Delete(j); free(js);
    }
    /* 预算：案件维度 max_calls=2，已有 2 次调用 -> 拒绝 */
    {
        cJSON* req = cJSON_Parse("{\"scope\":\"case_h_use\",\"role\":\"*\",\"max_calls\":2}");
        int http = 0;
        char* r = HarnessBudgetPostJson(req, &http);
        cJSON* j = JP(r);
        CHECK(j && JB(j, "ok") && http == 200, "预算保存 max_calls=2");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        {
            char reason[220] = "";
            int allow = HarnessBudgetCheck("case_h_use", "chat", 10, reason, (int)sizeof(reason));
            CHECK(allow == 0 && strstr(reason, "daily_calls_exceeded") != NULL,
                  "2/2 次调用触发每日次数预算拒绝");
            CHECK(DbInt("SELECT COUNT(*) FROM audit_events WHERE action='AI_BUDGET_EXCEEDED' AND resource_id='case_h_use'", NULL, 0) >= 1,
                  "预算拒绝写入审计 AI_BUDGET_EXCEEDED");
        }
        {
            char* bj = HarnessBudgetsJson();
            cJSON* b = JP(bj);
            CHECK(b && strstr(bj, "case_h_use") != NULL, "GET budgets 列出预算行");
            cJSON_Delete(b); free(bj);
        }
        req = cJSON_Parse("{\"scope\":\"case_h_use\",\"role\":\"*\",\"max_calls\":5,\"max_tokens\":0}");
        r = HarnessBudgetPostJson(req, &http);
        j = JP(r);
        CHECK(j && JB(j, "ok"), "预算更新 max_calls=5");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        {
            char reason[220] = "";
            CHECK(HarnessBudgetCheck("case_h_use", "chat", 10, reason, (int)sizeof(reason)) == 1,
                  "5 次上限下允许调用");
        }
        req = cJSON_Parse("{\"scope\":\"case_h_use\",\"role\":\"*\",\"max_calls\":0,\"max_tokens\":100}");
        r = HarnessBudgetPostJson(req, &http);
        j = JP(r);
        CHECK(j && JB(j, "ok"), "预算更新 max_tokens=100");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        {
            char reason[220] = "";
            int allow = HarnessBudgetCheck("case_h_use", "chat", 10, reason, (int)sizeof(reason));
            CHECK(allow == 0 && strstr(reason, "daily_tokens_exceeded") != NULL,
                  "210+10 > 100 触发每日 token 预算拒绝");
        }
        req = cJSON_Parse("{\"action\":\"delete\",\"scope\":\"case_h_use\",\"role\":\"*\"}");
        r = HarnessBudgetPostJson(req, &http);
        j = JP(r);
        CHECK(j && JB(j, "ok"), "删除预算");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
        {
            char reason[220] = "";
            CHECK(HarnessBudgetCheck("case_h_use", "chat", 10, reason, (int)sizeof(reason)) == 1,
                  "删除预算后放行");
        }
    }
    /* app_settings 兜底预算 */
    {
        DbRun("INSERT OR REPLACE INTO app_settings(k,v) VALUES('ai_budget_daily_tokens','50')", NULL, 0);
        char reason[220] = "";
        int allow = HarnessBudgetCheck("case_h_use", "chat", 10, reason, (int)sizeof(reason));
        CHECK(allow == 0 && strstr(reason, "daily_tokens_exceeded") != NULL, "app_settings 兜底 token 预算生效");
        DbRun("DELETE FROM app_settings WHERE k='ai_budget_daily_tokens'", NULL, 0);
    }
    /* 非法 period 拒绝 */
    {
        cJSON* req = cJSON_Parse("{\"period\":\"monthly\",\"max_calls\":3}");
        int http = 0;
        char* r = HarnessBudgetPostJson(req, &http);
        cJSON* j = JP(r);
        CHECK(http == 400 && j && !JB(j, "ok"), "非法 period 返回 400");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
    }
    DbRun("DELETE FROM agent_usage WHERE case_id IN ('case_h_use','case_h_bud')", NULL, 0);
    DbRun("DELETE FROM agent_budgets WHERE scope IN ('case_h_use','case_h_bud')", NULL, 0);
}

static void TestCompress(void) {
    printf("== E. 确定性上下文压缩 ==\n");
    cJSON* arr = cJSON_CreateArray();
    char note[400] = "";
    double ratio;
    {
        cJSON* m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", "system");
        cJSON_AddStringToObject(m, "content", "SYSTEM-PROMPT-保护");
        cJSON_AddItemToArray(arr, m);
    }
    for (int i = 0; i < 20; i++) {
        cJSON* m = cJSON_CreateObject();
        char content[2048];
        _snprintf(content, sizeof(content), "OLD-%02d-", i);
        for (int k = 0; k < 60; k++) strcat(content, "历史内容片段");
        cJSON_AddStringToObject(m, "role", "user");
        cJSON_AddStringToObject(m, "content", content);
        cJSON_AddItemToArray(arr, m);
    }
    {
        cJSON* m = cJSON_CreateObject();
        cJSON_AddStringToObject(m, "role", "assistant");
        cJSON_AddStringToObject(m, "content", "LATEST-ASSISTANT-KEEP");
        cJSON_AddItemToArray(arr, m);
    }
    ratio = HarnessCompressMessages(arr, 2500, note, (int)sizeof(note));
    CHECK(ratio > 0.0 && ratio < 1.0, "压缩比在 (0,1) 之间");
    CHECK(strstr(note, "ratio=") != NULL && strstr(note, "orig_chars=") != NULL, "note 标注压缩比与原始字符数");
    {
        cJSON* first = cJSON_GetArrayItem(arr, 0);
        cJSON* last = cJSON_GetArrayItem(arr, cJSON_GetArraySize(arr) - 1);
        int sysCount = 0, noteFound = 0, clipped = 0;
        CHECK(first && !strcmp(JS(first, "role"), "system") && strstr(JS(first, "content"), "SYSTEM-PROMPT-保护") != NULL,
              "首条 system 原样保留");
        CHECK(last && strstr(JS(last, "content"), "LATEST-ASSISTANT-KEEP") != NULL, "最新消息原样保留");
        for (int i = 0; i < cJSON_GetArraySize(arr); i++) {
            cJSON* m = cJSON_GetArrayItem(arr, i);
            if (!strcmp(JS(m, "role"), "system")) {
                sysCount++;
                if (strstr(JS(m, "content"), "上下文压缩") && strstr(JS(m, "content"), "ratio=")) noteFound = 1;
            }
            if (strstr(JS(m, "content"), "已压缩")) clipped++;
        }
        CHECK(sysCount >= 2 && noteFound, "插入 system 压缩注解消息");
        CHECK(clipped > 0, "旧消息被确定性裁剪并标注 已压缩");
        CHECK(strstr(note, "compressed_chars=") != NULL, "note 包含压缩后字符数");
    }
    cJSON_Delete(arr);
}

static void TestHmac(void) {
    printf("== F1. HMAC-SHA256 签名 ==\n");
    char key[128] = "";
    CHECK(HarnessHmacEnabled() == 0, "初始状态未启用（默认禁用，无硬编码密钥）");
    {
        /* 未启用时签名辅助应返回 enabled=false 且不含签名/密钥 */
        char* sj = HarnessHmacSignJson("POST", "/agent/todos", "", "{}", 2);
        cJSON* j = JP(sj);
        CHECK(j && JB(j, "ok") && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "enabled")) && !JS(j, "signature")[0],
              "未启用时 HarnessHmacSignJson 返回 enabled=false");
        cJSON_Delete(j); free(sj);
    }
    {
        cJSON* req = cJSON_Parse("{\"action\":\"enable\"}");
        int http = 0;
        char* r = HarnessHmacManageJson(req, &http);
        cJSON* j = JP(r);
        CHECK(j && JB(j, "ok") && JB(j, "enabled") && JB(j, "generated"), "enable 生成随机密钥并启用");
        snprintf(key, sizeof(key), "%s", JS(j, "key"));
        CHECK(strlen(key) == 64, "生成的密钥为 64 位十六进制");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
    }
    CHECK(HarnessHmacEnabled() == 1, "启用后 HarnessHmacEnabled()==1");
    {
        long long now = (long long)time(NULL);
        char ts[32], canon[512], sig[65], reason[80] = "";
        const char* body = "{\"title\":\"hmac-test\"}";
        int blen = (int)strlen(body);
        _snprintf(ts, sizeof(ts), "%lld", now);
        ts[sizeof(ts) - 1] = 0;
        _snprintf(canon, sizeof(canon), "POST\n/agent/todos\n%s\n%s", ts, body);
        canon[sizeof(canon) - 1] = 0;
        CHECK(HarnessHmacHex(key, canon, sig) == 1, "HMAC-SHA256 计算成功");
        CHECK(HarnessHmacVerify("POST", "/agent/todos", ts, sig, body, blen, now, reason, (int)sizeof(reason)) == 1,
              "合法签名通过");
        CHECK(HarnessHmacVerify("POST", "/agent/todos", ts, sig, "{\"title\":\"tamper\"}", 16, now, reason, sizeof(reason)) == 0
              && strstr(reason, "signature_mismatch") != NULL, "篡改 body 拒绝");
        CHECK(HarnessHmacVerify("POST", "/other/path", ts, sig, body, blen, now, reason, sizeof(reason)) == 0,
              "篡改 path 拒绝");
        CHECK(HarnessHmacVerify("POST", "/agent/todos", ts, sig, body, blen, now + 301, reason, sizeof(reason)) == 0
              && strstr(reason, "timestamp_out_of_window") != NULL, "时间戳超出 ±300s 窗口拒绝");
        CHECK(HarnessHmacVerify("POST", "/agent/todos", ts, "", body, blen, now, reason, sizeof(reason)) == 0,
              "缺失签名拒绝");
        {
            char pfx[80];
            _snprintf(pfx, sizeof(pfx), "sha256=%s", sig);
            pfx[sizeof(pfx) - 1] = 0;
            CHECK(HarnessHmacVerify("POST", "/agent/todos", ts, pfx, body, blen, now, reason, (int)sizeof(reason)) == 1,
                  "兼容 sha256= 前缀签名");
        }
    }
    {
        char* sj = HarnessHmacStatusJson();
        cJSON* j = JP(sj);
        CHECK(j && JB(j, "ok") && JB(j, "enabled") && JB(j, "key_set") && strstr(sj, "\"key\"") == NULL,
              "status 报告启用/key_set 且不泄露密钥");
        cJSON_Delete(j); free(sj);
    }
    {
        /* 桌面 WebView 宿主签名辅助：返回 timestamp+signature，可被 HarnessHmacVerify 校验通过，
         * 且响应 JSON 中不包含密钥本身（密钥仅在 C 后端内存/DPAPI） */
        const char* body = "{\"title\":\"bridge-sign-test\"}";
        int blen = (int)strlen(body);
        char* sj = HarnessHmacSignJson("POST", "/agent/todos?x=1", "", body, blen);
        cJSON* j = JP(sj);
        const char* ts = JS(j, "timestamp");
        const char* sig = JS(j, "signature");
        char reason[80] = "";
        CHECK(j && JB(j, "ok") && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(j, "enabled")) &&
              strlen(ts) >= 10 && strlen(sig) == 64, "HarnessHmacSignJson 返回时间戳与 64hex 签名");
        CHECK(HarnessHmacVerify("POST", "/agent/todos?x=1", ts, sig, body, blen, 0, reason, (int)sizeof(reason)) == 1,
              "签名辅助输出通过 HarnessHmacVerify（含查询串路径）");
        CHECK(sj && strstr(sj, key) == NULL && strstr(sj, "\"key\"") == NULL,
              "签名辅助响应不包含密钥");
        CHECK(HarnessHmacVerify("POST", "/agent/todos?x=1", ts, sig, "{\"title\":\"tamper\"}", 16, 0, reason, (int)sizeof(reason)) == 0,
              "签名辅助生成的签名对篡改请求体拒绝");
        cJSON_Delete(j); free(sj);
    }
    {
        cJSON* req = cJSON_Parse("{\"action\":\"disable\"}");
        int http = 0;
        char* r = HarnessHmacManageJson(req, &http);
        cJSON* j = JP(r);
        CHECK(j && JB(j, "ok") && !JB(j, "enabled"), "disable 关闭 HMAC");
        cJSON_Delete(j); free(r); cJSON_Delete(req);
    }
    CHECK(HarnessHmacEnabled() == 0, "关闭后 HarnessHmacEnabled()==0");
    {
        char reason[80] = "";
        CHECK(HarnessHmacVerify("POST", "/agent/todos", "", "", "{}", 2, 0, reason, (int)sizeof(reason)) == 1,
              "未启用时放行无签名请求");
    }
}

static void TestTokenRotate(void) {
    printf("== F2. 同步令牌轮换 ==\n");
    const char* old = "oldtoken0123456789abcdef01234567";
    DbRun("INSERT INTO app_settings(k,v) VALUES('sync_token',?) ON CONFLICT(k) DO UPDATE SET v=excluded.v",
          (const char*[]){ old }, 1);
    CHECK(SyncTokenCheck(old, 0) == 1, "旧令牌初始有效");
    {
        char* js = HarnessRotateSyncTokenJson();
        cJSON* j = JP(js);
        const char* nt = JS(j, "token");
        CHECK(j && JB(j, "ok") && strlen(nt) == 32, "轮换返回新 32 hex 令牌");
        CHECK(strcmp(nt, old) != 0, "新令牌与旧令牌不同");
        CHECK(SyncTokenCheck(nt, 0) == 1, "新令牌通过 SyncTokenCheck");
        CHECK(SyncTokenCheck(old, 0) == 0, "旧令牌立即失效");
        CHECK(DbInt("SELECT COUNT(*) FROM audit_events WHERE action='SYNC_TOKEN_ROTATED'", NULL, 0) >= 1,
              "轮换写入审计 SYNC_TOKEN_ROTATED");
        cJSON_Delete(j); free(js);
    }
}

static void TestFailLimit(void) {
    printf("== F3. 失败限流 ==\n");
    const char* k = "unit:fl:key";
    CHECK(HarnessFailLimitCheck(k) == 1, "初始允许");
    CHECK(HarnessFailLimitRetryAfter(k) == 0, "未封禁时 Retry-After 为 0");
    for (int i = 0; i < 4; i++) HarnessFailLimitRecordFailure(k);
    CHECK(HarnessFailLimitCheck(k) == 1, "4 次失败仍允许");
    HarnessFailLimitRecordFailure(k);
    CHECK(HarnessFailLimitCheck(k) == 0, "第 5 次失败后进入封禁");
    {
        int ra = HarnessFailLimitRetryAfter(k);
        CHECK(ra >= 1 && ra <= 60, "封禁后 Retry-After 为 1~60 秒剩余时间");
    }
    CHECK(HarnessFailLimitCheck("unit:fl:other") == 1, "不同 key 不受影响");
    HarnessFailLimitReset(k);
    CHECK(HarnessFailLimitCheck(k) == 1, "Reset 后恢复允许");
    CHECK(HarnessFailLimitRetryAfter(k) == 0, "Reset 后 Retry-After 归零");
}

static void TestRoles(void) {
    printf("== 角色与 token 估算 ==\n");
    CHECK(HarnessRoleValid("chat") && HarnessRoleValid("vision") && HarnessRoleValid("extract")
          && HarnessRoleValid("summary") && HarnessRoleValid("embedding"), "五种角色合法");
    CHECK(!HarnessRoleValid("bogus") && !HarnessRoleValid(""), "未知/空角色非法");
    {
        int c = 0, t = 0;
        HarnessEstimateTokens("中文ab", &c, &t);
        CHECK(c == 4 && t == 3, "token 估算：4 字符 -> 3 tokens");
        HarnessEstimateTokens("", &c, &t);
        CHECK(c == 0 && t == 0, "空串 0 字符 0 tokens");
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (!DbOpen()) { printf("DbOpen failed\n"); return 2; }
    HarnessEnsureTables();
    TestTodos();
    TestUsageBudget();
    TestCompress();
    TestHmac();
    TestTokenRotate();
    TestFailLimit();
    TestRoles();
    printf("\nPASS %d, FAIL %d, SKIP 0\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
