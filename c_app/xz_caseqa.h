#ifndef XZ_CASEQA_H
#define XZ_CASEQA_H

/* 犀照 · 案件全知问答（只读 DB 汇总真实案件数据 + 大模型回答 + 可核对引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /ask/case
 *   请求体：{"case_id":"必填（案件 id 或案号）","question":"必填",
 *            "history":[{"role":"user|assistant","content":"..."}]可选,
 *            "limit":6}
 *   limit 可选：回答 citations 上限（缺省 6，范围 1..12）。
 *   处理：HandleJsonComputeHttp(..., XzCaseQa, "案件问答失败")，与 /search/smart、/nlu/parse 同构。
 *
 * 入口：char* XzCaseQa(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"case_qa", case_id, question, answer,
 *    citations:[{ref_id,type,title,snippet,quote}], followups:[],
 *    insufficient:bool, summary, requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"case_qa",
 *    code:"BAD_REQUEST|DB_UNAVAILABLE|CASE_NOT_FOUND|DB_EMPTY|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *
 * 反幻觉：候选池只来自真实 SQLite 中该案件的相关表（cases/evidence/documents/deadlines/
 *        scene_worlds/scene_annotations/inquiry_clues/health_issues/case_memory/
 *        memory_conflicts/case_events/persons/properties/swarm_findings/
 *        interrogation_reports）；模型返回的 citations[].ref_id 必须逐字存在于候选池，
 *        否则丢弃；type/title/snippet 由 C 侧从真实候选回填，quote 保留模型要点。
 *        不读取任何密钥/敏感配置表；不写库、不读写文件/网络（除 ai.c 内的大模型 HTTP 调用）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzCaseQa(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CASEQA_H */
