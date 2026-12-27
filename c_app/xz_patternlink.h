#ifndef XZ_PATTERN_LINK_H
#define XZ_PATTERN_LINK_H

/* 犀照 · 跨案相似手法 / 人·物特征碰撞（只读 DB + 大模型研判，仅办案辅助，须人工复核）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /pattern/link
 *   请求体：{"case_id":"可选：聚焦案件（id 或案号，保证包含并偏置）","limit":8}
 *   处理：HandleJsonComputeHttp(..., XzPatternLink, "跨案手法碰撞失败")，与 /search/smart 同构。
 *
 * 入口：char* XzPatternLink(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"pattern_link", case_count:N,
 *    pairs:[{a_case_id,a_case_no,a_case_title,b_case_id,b_case_no,b_case_title,
 *            score, shared_features:[], differences:[], reason}],
 *    summary, notes:[], requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"pattern_link",
 *    code:"BAD_REQUEST|DB_UNAVAILABLE|DB_EMPTY|NO_CANDIDATES|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message, error}
 *   其中候选案件 <2 时返回 NO_CANDIDATES（不调用模型）：message="库内案件不足 2 个，无法跨案碰撞"。
 *
 * 反幻觉：候选案件只来自真实数据库（只读，最多 20 案，摘要总量 <= 10000 字符，不读密钥表）；
 *         模型返回的 pairs 只保留 a/b 案件 id 均逐字存在于候选案件且 a!=b 的对，
 *         对称去重（a/b 按 id 字典序规范化，同一对只保留一次，取较高分），
 *         案号/标题一律由 C 侧从真实候选回填，模型不得编造案号/姓名/电话/证据。
 * 只读：不写数据库、不写文件（除 ai.c 内的大模型 HTTP 调用）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzPatternLink(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_PATTERN_LINK_H */
