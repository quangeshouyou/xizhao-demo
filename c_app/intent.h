#pragma once
/* 犀照 · 语义意图解析（能力目录 + LLM 意图解析 + 本地规则 fallback）
 * 纯语义解析层：只返回建议命令/参数，不执行任何 UI/系统命令；前端负责权限校验与确认后执行。 */
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 返回能力目录 JSON（malloc，调用方 free）：
 * {"ok":true,"version":"1.0","categories":[...],"commands":[...]} */
char* IntentCapabilitiesJson(void);

/* 解析意图：req 为已解析的请求 JSON 对象。
 * 返回 malloc JSON；*status 为建议 HTTP 状态码（200/400/429）。
 * actor 用于审计；rate_key 用于频率限制（同 token/IP 或 ui:用户，每分钟 30 次）。 */
char* IntentResolveJson(cJSON* req, const char* actor, const char* rate_key, int* status);

/* 便捷：直接解析原始 JSON 请求体（非法 JSON 返回 400 JSON）。 */
char* IntentResolveBody(const char* body, int blen, const char* actor, const char* rate_key, int* status);

/* 能力目录查询（供主动推送引擎等复用白名单校验） */
/* 目录中存在 commandId 返回 1，否则 0。 */
int   IntentCatalogHas(const char* commandId);
/* 返回 malloc 的逗号分隔 commandId 列表（调用方 free）。 */
char* IntentCatalogIdsCsv(void);
/* 按目录 params schema 校验并重建 params（未知字段/非法参数丢弃；必填缺失返回 0）。
 * 通过时 *outParams 为 malloc 的 cJSON 对象（调用方 cJSON_Delete），失败为 NULL。 */
int   IntentCatalogValidateParams(const char* commandId, cJSON* params, cJSON** outParams);

#ifdef __cplusplus
}
#endif
