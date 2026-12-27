/* scripts/test_agents_security.c - 提案确认安全加固自测（真实 SQLite + 桩 XzDataAction）
 * 覆盖：actor 校验（未知操作人拒绝）、原子占位（重复确认/并发仅一次执行）、
 *       案件存在性校验、拒绝路径 actor 校验、失败落 failed 状态。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../db.h"
#include "../agents.h"
#include "../cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static volatile LONG g_calls = 0;
static volatile LONG g_execOk = 1;
static volatile LONG g_delayMs = 0;

char* KgSummaryForContext(const char* case_id, int max_chars) {
    (void)case_id; (void)max_chars;
    return _strdup("");
}

char* XzDataAction(const char* name, cJSON* args) {
    (void)name; (void)args;
    InterlockedIncrement(&g_calls);
    LONG d = g_delayMs;
    if (d > 0) Sleep((DWORD)d);
    return _strdup(InterlockedCompareExchange(&g_execOk, 0, 0) ? "{\"ok\":true,\"message\":\"executed\"}"
                                                               : "{\"ok\":false,\"message\":\"boom\"}");
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}
static int JBool(cJSON* o, const char* k) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return it && cJSON_IsTrue(it);
}

static void InsertProposal(const char* id, const char* caseId, const char* tool, const char* args) {
    const char* ps[7] = { id, caseId, tool, args, "pending", "2026-01-01 00:00:00", "" };
    DbRun("INSERT OR REPLACE INTO agent_proposals(id,case_id,tool,args,status,created_at,decided_at,result) "
          "VALUES(?,?,?,?,?,?,?,'')", ps, 7);
}

static char* StatusOf(const char* id) {
    return DbScalar("SELECT COALESCE(status,'') FROM agent_proposals WHERE id=?", (const char*[]){ id }, 1);
}

typedef struct { const char* id; const char* actor; int ok; } RaceArg;
static DWORD WINAPI RaceThread(LPVOID p) {
    RaceArg* a = (RaceArg*)p;
    char* r = AgentProposalDecideJson(a->id, 1, a->actor);
    cJSON* j = cJSON_Parse(r);
    a->ok = j && JBool(j, "ok");
    cJSON_Delete(j);
    free(r);
    return 0;
}

int main(void) {
    if (!DbOpen()) { printf("DbOpen failed\n"); return 2; }
    DbRun("INSERT OR REPLACE INTO users(id,account,name,salt,hash,roles) VALUES('u1','alice','爱丽丝','','','USER')", NULL, 0);
    DbRun("INSERT OR REPLACE INTO cases(id,case_no,title,status) VALUES('c1','C1','案件','ACCEPTED')", NULL, 0);
    AgentEnsureTables();

    printf("== invalid actor ==\n");
    InsertProposal("p_badactor", "c1", "case_transition", "{\"id\":\"c1\"}");
    {
        char* r = AgentProposalDecideJson("p_badactor", 1, "hacker");
        cJSON* j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "message"), "无效操作人"), "未知 actor 拒绝并返回 无效操作人");
        CHECK(g_calls == 0, "无效操作人不触发执行");
        cJSON_Delete(j); free(r);
        r = AgentProposalDecideJson("p_badactor", 0, "hacker");
        j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "message"), "无效操作人"), "拒绝路径同样校验 actor");
        cJSON_Delete(j); free(r);
        char* stt = StatusOf("p_badactor");
        CHECK(stt && !strcmp(stt, "pending"), "无效操作人请求后提案仍为 pending");
        free(stt);
    }

    printf("== valid actor approve once ==\n");
    {
        char* r = AgentProposalDecideJson("p_badactor", 1, "alice");
        cJSON* j = cJSON_Parse(r);
        CHECK(j && JBool(j, "ok") && !strcmp(JStr(j, "status"), "approved"), "合法操作人（account 匹配）确认成功");
        cJSON_Delete(j); free(r);
        CHECK(g_calls == 1, "写操作执行一次");
        r = AgentProposalDecideJson("p_badactor", 1, "alice");
        j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "message"), "提案已处理或正在执行"), "重复确认返回已处理或正在执行");
        cJSON_Delete(j); free(r);
        CHECK(g_calls == 1, "重复确认不重复执行");
        char* stt = StatusOf("p_badactor");
        CHECK(stt && !strcmp(stt, "approved"), "状态为 approved");
        free(stt);
        /* 审计 actor 使用校验后的值 */
        char* act = DbScalar("SELECT COALESCE(actor,'') FROM audit_events WHERE action='AGENT_PROPOSAL_APPROVED' AND resource_id='p_badactor' ORDER BY seq DESC LIMIT 1", NULL, 0);
        CHECK(act && !strcmp(act, "alice"), "审计 actor 写入校验后的操作人");
        free(act);
    }

    printf("== actor by name / reject path ==\n");
    InsertProposal("p_reject", "c1", "case_transition", "{\"id\":\"c1\"}");
    {
        char* r = AgentProposalDecideJson("p_reject", 0, "爱丽丝");
        cJSON* j = cJSON_Parse(r);
        CHECK(j && JBool(j, "ok") && !strcmp(JStr(j, "status"), "rejected"), "name 匹配合法，拒绝成功");
        cJSON_Delete(j); free(r);
        char* stt = StatusOf("p_reject");
        CHECK(stt && !strcmp(stt, "rejected"), "状态为 rejected");
        free(stt);
    }

    printf("== case existence ==\n");
    InsertProposal("p_nocase", "no_such_case", "case_transition", "{\"id\":\"no_such_case\"}");
    {
        LONG before = g_calls;
        char* r = AgentProposalDecideJson("p_nocase", 1, "alice");
        cJSON* j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "message"), "案件不存在"), "提案关联案件不存在时拒绝确认");
        cJSON_Delete(j); free(r);
        CHECK(g_calls == before, "案件不存在不执行写操作");
        char* stt = StatusOf("p_nocase");
        CHECK(stt && !strcmp(stt, "pending"), "案件不存在时提案保持 pending");
        free(stt);
    }

    printf("== failed status ==\n");
    InsertProposal("p_fail", "c1", "case_transition", "{\"id\":\"c1\"}");
    {
        InterlockedExchange(&g_execOk, 0);
        char* r = AgentProposalDecideJson("p_fail", 1, "alice");
        cJSON* j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "status"), "failed"), "执行失败 status=failed");
        CHECK(j && !strcmp(JStr(j, "message"), "boom"), "失败 result 写入错误消息");
        cJSON_Delete(j); free(r);
        char* res = DbScalar("SELECT COALESCE(result,'') FROM agent_proposals WHERE id='p_fail'", NULL, 0);
        CHECK(res && !strcmp(res, "boom"), "DB result 记录失败原因");
        free(res);
        r = AgentProposalDecideJson("p_fail", 1, "alice");
        j = cJSON_Parse(r);
        CHECK(j && !JBool(j, "ok") && !strcmp(JStr(j, "message"), "提案已处理或正在执行"), "failed 不可自动重试（需新建提案）");
        cJSON_Delete(j); free(r);
        InterlockedExchange(&g_execOk, 1);
    }

    printf("== concurrency atomic claim ==\n");
    InsertProposal("p_race", "c1", "case_transition", "{\"id\":\"c1\"}");
    {
        LONG before = g_calls;
        InterlockedExchange(&g_delayMs, 80);
        RaceArg args[6];
        HANDLE th[6];
        for (int i = 0; i < 6; i++) {
            args[i].id = "p_race";
            args[i].actor = "alice";
            args[i].ok = 0;
            th[i] = CreateThread(NULL, 0, RaceThread, &args[i], 0, NULL);
        }
        WaitForMultipleObjects(6, th, TRUE, 10000);
        int wins = 0;
        for (int i = 0; i < 6; i++) { if (args[i].ok) wins++; CloseHandle(th[i]); }
        CHECK(wins == 1, "并发 6 个确认请求仅 1 个成功");
        CHECK(g_calls == before + 1, "并发下写操作仅执行一次");
        InterlockedExchange(&g_delayMs, 0);
        char* stt = StatusOf("p_race");
        CHECK(stt && !strcmp(stt, "approved"), "并发后状态为 approved");
        free(stt);
    }

    DbClose();
    printf("\nSUMMARY pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
