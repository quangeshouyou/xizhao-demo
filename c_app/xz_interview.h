/* xz_interview.h - 犀照「大模型询问/讯问提纲生成」
 *
 * 建议 HTTP 路由：POST /interview/outline
 *   请求体：{"case_id":"可选","goal":"...","focus":["时间线","监控"],
 *            "case_context":{"title":"...","summary":"...","evidence":[...],
 *                            "statements":[...],"conflicts":[...],"clues":[...],"extra":"..."}}
 *   响应体：契约 JSON（见下）；失败时为 {"ok":false,"tool":"interview_outline","code":...,"message":...}。
 *
 * 纯输入 + 大模型：不读数据库、不访问文件/网络（仅由 ai.c 发起大模型调用）。
 * 仅作询问/讯问思路辅助，不构成事实认定或法律意见；所有内容须人工审核。
 *
 * 入口：char* XzInterviewOutline(const char* req_json, char* err, int err_cap);
 *   成功返回 malloc 的 JSON 字符串（调用者 free）：
 *     {"ok":true,"tool":"interview_outline","outline":{
 *        "objectives":[...],
 *        "questions":[{"seq":1,"question":"...","purpose":"...","basis":"...",
 *                      "followups":[...],"evidence":[...],"caution":"..."}],
 *        "verification_items":[...],"legal_reminders":[...],"summary":"..."},
 *      "requires_human_review":true}
 *   失败返回 malloc 的 JSON（调用者 free）并写 err：
 *     code = NO_INPUT / BAD_REQUEST / LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR
 */
#ifndef XZ_INTERVIEW_H
#define XZ_INTERVIEW_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzInterviewOutline(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_INTERVIEW_H */
