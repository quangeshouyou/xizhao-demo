/* xz_deadlinewatch.h - 犀照「案件到期期限督办引擎」
 * 建议 HTTP：POST /deadline/watch（只读计算，不写库/不写文件；除 ai.c 外无网络访问）
 *   -> XzDeadlineWatch(req_json, err, err_cap)
 *
 * 请求 JSON（均可选）：
 *   {"case_id":"可选（案件 id 或案号；空=全部案件）",
 *    "horizon_hours":168,        // 默认 168，夹 1~8760
 *    "include_done":false,       // true 时同时列出已完成期限（alert="done"，排在最后）
 *    "use_ai":true}              // 默认 true；为 false 或模型未配置则只返回确定性清单
 *
 * 真实表（只读，已按 c_app/data/xizhao.db 实测 schema）：
 *   deadlines(id, case_id, measure_id, node_type, due_at, status, legal_basis)
 *   cases(id, case_no, title, ...)
 *   “未完成”判定：deadlines.status 大写后属于 DONE/COMPLETED/CLOSED/CANCELLED/FINISHED/VOID
 *   等完成态即视为完成（当前正式库值 PENDING/DONE）；若库中存在 done/completed_at 列亦兼容。
 *   name 取 node_type（回退 legal_basis / id），notes 取 legal_basis。
 *   全部 SQL 参数绑定；正式库只读，不修改任何数据。
 *
 * 分级算法（now 为服务端当前 UTC 时间，remaining_hours=(due-now)/3600，可为负）：
 *   due < now            -> overdue   （全部保留，越久越靠前）
 *   remaining <= 4h      -> critical
 *   remaining <= 12h     -> high
 *   remaining <= 24h     -> medium
 *   remaining <= 72h     -> low
 *   remaining > 72h 且在 horizon 内 -> normal
 *   due 无法解析          -> unknown   （保留在 items，remaining_hours=null；同时列入 unparsable）
 *   其余（未逾期且超出 horizon）计入 outside_count，不进入 items。
 *   排序：按 remaining_hours 升序（天然使逾期最久者在前），unknown 其次，done 最后。
 *
 * 空库策略：deadlines 表不存在 -> DB_UNAVAILABLE；表存在但无期限记录 -> ok:true、
 *   count=0 的空清单（summary_text 说明“暂无期限记录”），不返回 DB_EMPTY。
 * 错误码：BAD_REQUEST | DB_UNAVAILABLE | CASE_NOT_FOUND（case_id/案号不存在）。
 * AI 失败不伪造：返回 ok:true + 确定性清单 + ai_enhanced:false + ai_error（中文原因）。
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 malloc 的 JSON 字符串（调用方 free）；失败时 err 写入中文原因并返回错误 JSON。 */
char* XzDeadlineWatch(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif
