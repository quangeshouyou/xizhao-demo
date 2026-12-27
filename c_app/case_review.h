/* case_review.h - 犀照「案件卷宗六维审查引擎」核心库
 *
 * 纯 C 自包含模块（Windows / MSVC，C99 及以上），输入为 JSON 文本，
 * 不直接访问 SQLite / 网络；调用方负责从数据库或 HTTP 组装输入 JSON。
 *
 * 输入 JSON 约定：
 * {
 *   "case":       {id, case_no, type, title, status, summary, occurred_at, owner},
 *   "evidences":  [{id, code, type, status, hash, description, collected_at, custody?[]}],
 *   "documents":  [{id, type, title, status, content, created_at}],
 *   "deadlines":  [{id, node_type, due_at, status, legal_basis}],
 *   "measures":   [{id, type, status, start_at}],
 *   "persons":    [{id, name, role}],
 *   "meetings":   [{id, title, meeting_id, minutes_overview, actions:[{description,ownerName,dueText}]}],
 *   "utterances": [{meeting_id, text}]
 * }
 *
 * 输出 JSON：
 * {
 *   "ok": true, "case_id": "...", "score": 0..100,
 *   "dimensions": [
 *     {"key","name","score","findings":[
 *        {"rule_id","severity","title","detail","evidence_ids?","document_ids?",
 *         "deadline_ids?","case_id?","meeting_ids?","measure_ids?","suggestion"}
 *     ]}
 *   ],
 *   "summary": "...", "stats": {...}
 * }
 *
 * API 约定：
 *   - CaseReviewRun 成功返回 0，result_json_out 为 malloc 的 UTF-8 JSON；
 *     失败返回 -1，err_out 为 malloc 的错误说明（输入非法 JSON / 顶层非对象等）。
 *   - CaseReviewDimsJson 返回 malloc 的维度元数据 JSON（调用方释放）。
 *   - 所有由本模块返回的堆指针均可由 CaseReviewFree（即 free）释放。
 */
#ifndef XIZHAO_CASE_REVIEW_H
#define XIZHAO_CASE_REVIEW_H

#ifdef __cplusplus
extern "C" {
#endif

/* 运行六维审查。input_json 为 UTF-8 JSON 文本。
 * 成功返回 0 且 *result_json_out 为非空 JSON；失败返回 -1 且 *err_out 非空。 */
int CaseReviewRun(const char* input_json, char** result_json_out, char** err_out);

/* 返回六个审查维度的元数据 JSON 数组字符串（malloc，调用方释放）。 */
char* CaseReviewDimsJson(void);

/* 释放本模块返回的任意堆内存。 */
void CaseReviewFree(void* p);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CASE_REVIEW_H */
