#ifndef XZ_AUDITPILOT_H
#define XZ_AUDITPILOT_H

/* 犀照 · 案卷矛盾与缺口自动巡检（只读 DB + 大模型）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /audit/pilot
 *   请求体：{"case_id":"必填（案件 id 或案号）","focus":["evidence","deadline","consistency"]}
 *           focus 可选，合法维度：evidence|document|deadline|consistency|procedure|clue；
 *           仅作为巡检关注重点提示，不裁剪真实案件数据。
 *
 * 入口：char* XzAuditPilot(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"audit_pilot", case_id,
 *    issues:[{severity:"high|medium|low", dimension:"evidence|document|deadline|consistency|procedure|clue",
 *             summary, basis, refs:["ref_id"], suggestion, priority:1}],
 *    missing_items:[{item, why, refs:[]}],
 *    suggested_todos:[{title, reason, priority:"high|medium|low"}],
 *    summary, candidate_count, requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"audit_pilot", code:"BAD_REQUEST|DB_UNAVAILABLE|CASE_NOT_FOUND|DB_EMPTY|
 *    LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR", message, error}
 *
 * 反幻觉：候选池只来自真实数据库；issues[].refs 只能引用候选池中逐字存在的 ref_id，
 *         无有效引用的 issue 被丢弃；missing_items 可为空引用；requires_human_review 恒为 true。
 * 只读：不写数据库、不读写文件/网络（除 ai.c 内的大模型 HTTP 调用）；不读取任何密钥。
 * 兼容：C99 / OHOS clang（不出现多字节字符常量）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzAuditPilot(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_AUDITPILOT_H */
