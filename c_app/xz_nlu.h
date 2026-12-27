#ifndef XZ_NLU_H
#define XZ_NLU_H

/* 犀照 · 大模型语义理解编排器（不再使用本地意图词典/关键词规则）
 * 流程：请求 JSON（text/context/commands） -> 组织 system+user 提示词 ->
 *       调用已配置大模型（AiJsonSimpleRole，role="chat"） -> 解析/规范化模型返回的严格 JSON ->
 *       输出 malloc JSON 字符串（调用方 free）。
 * 失败透明：模型未配置/调用失败/返回非法 JSON 时返回 {"ok":false,"tool":"nlu_parse","code":...,"message":...}，
 *           绝不退回规则词典假装成功。err 可为 NULL。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzNluParse(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_NLU_H */
