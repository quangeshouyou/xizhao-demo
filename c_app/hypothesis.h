/* hypothesis.h - 犀照「假设空间与反证分析引擎」核心库
 *
 * 纯 C 自包含模块（Windows / MSVC，C99 及以上），输入为 JSON 文本，
 * 不直接访问 SQLite / 网络；调用方负责从数据库或 HTTP 组装输入 JSON。
 * 目标：防止确认偏差 —— 多竞争假设生成、证据支持/反驳评分、反证质疑清单。
 *
 * 输入 JSON 约定：
 * {
 *   "case_id": "CASE-001",
 *   "case": { "title": "...", "summary": "...", "occurred_at": "..." },
 *   "hypotheses": [
 *     { "id": "H1", "text": "...", "type": "theft|fraud|homicide|accident|other|..." }
 *   ],
 *   "evidence": [
 *     { "id": "EV-1", "code": "E001", "type": "物证", "status": "已封存",
 *       "description": "...", "collected_at": "..." }
 *   ],
 *   "documents": [ { "id": "...", "type": "...", "title": "...", "status": "...", "content": "..." } ],
 *   "utterances": [ { "id": "...", "text": "...", "speaker": "..." } ],
 *   "events": [ { "seq": 1, "kind": "...", "detail": "...", "at": "..." } ],
 *   "timeline_facts": [ { "id": "...", "subject": "...", "predicate": "...", "object": "...", "confidence": 0.8 } ]
 * }
 *
 * 输出：
 *   HypothesisGenerate       -> {ok, case_id, hypotheses:[{id,text,type,source,rationale}], disclaimers}
 *   HypothesisEvaluate       -> {ok, case_id, hypotheses:[{id,text,type,source,support_score,refute_score,
 *                                net_score,status,support_items,refute_items,missing_checks}],
 *                                primary_hypothesis_id, ranking, disclaimers}
 *   HypothesisChallengeList  -> {ok, case_id, hypotheses:[{hypothesis_id,text,type,
 *                                covered_checks:[{check,evidence_ids}],
 *                                unmet_checks:[{check,suggested_action}]}], disclaimers}
 *
 * API 约定：
 *   - 均接收 UTF-8 JSON 文本；成功返回 malloc 的结果 JSON 字符串，
 *     并令 *err_out（若非 NULL）为 NULL；失败返回 NULL 且 *err_out 为 malloc 错误说明。
 *   - 所有由本模块返回的堆指针均可由 HypothesisFree（即 free）释放。
 */
#ifndef XIZHAO_HYPOTHESIS_H
#define XIZHAO_HYPOTHESIS_H

#ifdef __cplusplus
extern "C" {
#endif

/* 生成竞争假设（输入 hypotheses 为空或不足 2 条时基于真实输入数据自动生成）。 */
char* HypothesisGenerate(const char* input_json, char** err_out);

/* 对每个假设做证据支持/反驳评分并排序（hypotheses 为空时先自动生成）。 */
char* HypothesisEvaluate(const char* input_json, char** err_out);

/* 对每个假设输出“已覆盖”与“应核查但未见”的反证质疑清单。 */
char* HypothesisChallengeList(const char* input_json, char** err_out);

/* 释放本模块返回的任意堆内存。 */
void HypothesisFree(void* p);

/* 模块版本字符串。 */
const char* HypothesisVersion(void);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_HYPOTHESIS_H */
