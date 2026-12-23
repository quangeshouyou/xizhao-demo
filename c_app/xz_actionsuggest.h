#ifndef XZ_ACTIONSUGGEST_H
#define XZ_ACTIONSUGGEST_H

/* 犀照 · 全流程智能工作台「今日行动建议」
 * （只读汇总库内案件全景：期限/待办/巡检问题/询问线索/案件状态 + 已配置大模型排序 + 真实依据 ref）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /actions/suggest
 *   请求体：{"case_id":"可选（案件 id 或案号，用于聚焦偏置）","limit":10}
 *   limit 可选：top_actions 上限（缺省 8，范围 1..15）。
 *   处理：HandleJsonComputeHttp(..., XzActionSuggest, "今日行动建议生成失败")，与 /ask/case、/audit/pilot 同构。
 *
 * 入口：char* XzActionSuggest(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"action_suggest", date:"YYYY-MM-DD", candidate_count:N,
 *    counts:{deadline:n,todo:n,issue:n,clue:n,case:n},
 *    top_actions:[{priority:1,title,reason,category,urgency,refs:[ref_id...]}],
 *    summary, notes:[...], requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"action_suggest",
 *    code:"BAD_REQUEST|DB_UNAVAILABLE|DB_EMPTY|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *
 * 反幻觉：候选池只来自真实 SQLite（cases / deadlines / agent_todos / health_issues /
 *        inquiry_clues 若存在；绝不读取 app_settings / users / auth_sessions 等密钥/敏感表）；
 *        模型 top_actions[].refs 只保留逐字存在于候选池的 ref_id（去重，编造引用丢弃；
 *        某条无有效 refs 则整条丢弃，绝不保留不可追溯建议）。不写库、不写文件、不降级规则假装成功。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzActionSuggest(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_ACTIONSUGGEST_H */
