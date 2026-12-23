/* ocr_review.h - 犀照「卷宗批量解析/OCR + 六维审查任务流水线（页面级定位）」
 *
 * 表：
 *   case_review_jobs(id, case_id, status, stage, total_docs, done_docs,
 *                    total_pages, done_pages, result_json, error,
 *                    created_at, started_at, finished_at)
 *   case_review_pages(job_id, doc_ref, doc_name, page_no, text, method, conf, created_at)
 *
 * 同步 MVP：OcrReviewRun 在一个调用内完成 解析(parsing) -> 审查(review) -> done/failed。
 * 返回的 JSON 字符串均为 malloc（可由 CaseReviewFree/free 释放）。
 */
#ifndef XIZHAO_OCR_REVIEW_H
#define XIZHAO_OCR_REVIEW_H

#ifdef __cplusplus
extern "C" {
#endif

/* 运行批量解析 + 六维审查。成功返回 0 且 *result_json_out 为含 job_id/pages/findings 的 JSON；
 * 失败返回 -1 且 *result_json_out 仍尽量给出 {ok:false,job_id,status,error} 错误 JSON。 */
int OcrReviewRun(const char* case_id, char** result_json_out);

/* 查询任务状态：{ok, job:{id,case_id,status,stage,total_docs,done_docs,total_pages,done_pages,
 * error,created_at,started_at,finished_at}} */
char* OcrReviewStatus(const char* job_id);

/* 获取任务审查结果（result_json 原样返回；未完成返回状态与 job 信息） */
char* OcrReviewResult(const char* job_id);

/* 取消任务：queued 可取消；同步 MVP 下已结束任务返回现状。
 * 返回 {ok, job_id, status, message} */
char* OcrReviewCancel(const char* job_id);

/* 建表（幂等，可单独调用） */
void OcrReviewEnsureTables(void);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_OCR_REVIEW_H */
