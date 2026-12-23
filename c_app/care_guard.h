/* care_guard.h - 刑侦办案护栏（Guardrails）
 *
 * 规则（agent_guard_rules 可启停/调级）：
 *   prompt_injection      提示词注入（忽略以上指令/导出系统提示词等）
 *   secret_leak           敏感凭据泄漏（X-Sync-Token / sk- / password= / Bearer 等）
 *   harmful_request       明显违法伤害类请求（制爆/制毒/杀人/买枪等请求式语句）
 *   unsupported_assertion 输出无据断言/虚假确定语气（flag 提醒人工复核，仅 output）
 *   pii                   PII 检测（手机号/身份证/银行卡），可选脱敏
 *
 * 端点：
 *   POST /agent/guard/check  {text, direction:'input'|'output', redact?}
 *   GET/POST /agent/guard/rules
 */
#pragma once
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

void CareGuardEnsureTables(void);

/* POST /agent/guard/check */
char* CareGuardCheckJson(cJSON* req, int* http_status);
/* GET /agent/guard/rules */
char* CareGuardRulesJson(void);
/* POST /agent/guard/rules {rule_key, enabled?, severity?, description?} */
char* CareGuardRulesPostJson(cJSON* req, int* http_status);

/* 核心评估：返回 malloc JSON {ok:true, action:"allow|flag|block", findings:[...], redacted_text?}
 * *action_out: 0=allow 1=flag 2=block（可为 NULL） */
char* CareGuardEvaluateJson(const char* text, const char* direction, int redact, int* action_out);

#ifdef __cplusplus
}
#endif
