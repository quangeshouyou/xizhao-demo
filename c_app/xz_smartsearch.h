#ifndef XZ_SMARTSEARCH_H
#define XZ_SMARTSEARCH_H

/* 犀照 · 全流程智能语义检索与相似案推荐（只读 DB + 大模型筛选/重排）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /search/smart
 *   请求体：{"query":"自然语言查询","limit":10,"case_id":"可选：检索范围偏置/当前案件"}
 *   处理：HandleJsonComputeHttp(..., XzSmartSearch, "智能检索失败")，与 /nlu/parse 同构。
 *
 * 入口：char* XzSmartSearch(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"smart_search", query, candidate_count,
 *    interpretation, filters:{keywords,case_ids,types},
 *    results:[{ref_id,type,case_id,case_title,title,snippet,score,reason}],
 *    related_cases:[{case_id,title,reason,score}],
 *    summary, clarifications:[], requires_human_review:false}
 * 失败返回：
 *   {ok:false, tool:"smart_search", code:"BAD_REQUEST|DB_UNAVAILABLE|DB_EMPTY|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message, error}
 *
 * 反幻觉：候选池只来自真实数据库；模型返回的 results[].ref_id 必须逐字存在于候选池，
 *         related_cases[].case_id 必须存在于候选条目涉及的真实案件；输出元信息由 C 侧回填。
 * 只读：不写数据库、不读写文件/网络（除 ai.c 内的大模型 HTTP 调用）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzSmartSearch(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_SMARTSEARCH_H */
