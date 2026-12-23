#ifndef XZ_CASEBRIEF_H
#define XZ_CASEBRIEF_H

/* 犀照 · 案件一页纸简报（大模型 · 真实数据 · 可核对引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /brief/generate                          （只读计算，不写 DB/文件）
 *   请求体：{"case_id":"必填（案件 id 或案号）","focus":"可选（如 汇报/研判重点）"}
 *   处理：HandleJsonComputeHttp(..., XzCaseBrief, "案件简报生成失败")，与 /ask/case 同构。
 *
 * 入口：char* XzCaseBrief(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"case_brief", case_id, title, overview,
 *    key_points:[{text,refs:[ref_id]}], risks:[{text,refs:[ref_id]}],
 *    pending:[{text,refs:[ref_id]}], next_steps:[string], summary,
 *    citations:[{ref_id,type,title,snippet}], markdown,
 *    candidate_count:N, requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"case_brief",
 *    code:"BAD_REQUEST|NO_INPUT|DB_UNAVAILABLE|DB_EMPTY|CASE_NOT_FOUND|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *
 * 反幻觉：候选池只来自真实 SQLite 中该案件的相关表（cases/evidence/documents/
 *        deadlines/inquiry_clues/case_persons+persons/properties/scene_worlds/
 *        health_issues/case_memory/memory_conflicts）；每条候选有唯一 ref_id
 *        （case:<id>, evidence:<id>, document:<id>, deadline:<id>, clue:<id>,
 *        person:<id>, property:<id>, world:<id>, issue:<id>, memory:<id>, conflict:<id>）。
 *        模型返回的 refs[].ref_id 必须逐字存在于候选池，否则剔除；无有效 refs 的
 *        key_points/risks/pending 条目整条丢弃（不可追溯不保留）；
 *        citations 由 C 侧按保留条目的 refs 去重回填真实 type/title/snippet；
 *        markdown 由 C 侧根据结构化字段拼出（不信任模型自带的 markdown）。
 *        不读取任何密钥/敏感配置表（app_settings/users/auth_sessions 等）；不写库、不读写文件。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzCaseBrief(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CASEBRIEF_H */
