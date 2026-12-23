/* trace_export.h - 犀照「智能体推理链/审计追踪入卷导出」模块
 *
 * 输入：调用方从 agent_tasks / agent_proposals / agent_suggestions /
 *       agent_blackboard / case_events / audit_events 组装好的 JSON 文本：
 * {
 *   "case": {"id","case_no","title"},
 *   "generated_at": "...",
 *   "tasks":       [{"id","agent_code","status","input_summary","output","created_at"}],
 *   "proposals":   [{"id","tool","args","status","created_at","decided_at","result","actor"?}],
 *   "suggestions": [{"id","task_id","type","content","confidence"}],
 *   "events":      [{"seq","actor","kind","detail","at"}]
 * }
 * 各数组可为空或缺失（容错处理）。
 *
 * 约定：
 *   - 返回的字符串均由 malloc 分配，调用方使用 free() 释放。
 *   - err_out 若非 NULL，失败时返回可读错误（malloc，调用方 free）；
 *     成功时置 NULL。
 *   - 所有输出均为输入数据的真实映射，不添加输入中不存在的事实。
 */
#ifndef XIZHAO_TRACE_EXPORT_H
#define XIZHAO_TRACE_EXPORT_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 单条任务输出正文的最大保留字符数（UTF-8 字符），超出后截断并标注截断长度，
 * 同时尽量保留含关键词的关键行。 */
#define TRACE_OUTPUT_MAX_CHARS 800

/* Manifest 哈希规范化规则（用于独立复核）：
 *   canonical_json = 输入 JSON 经 cJSON 解析后 cJSON_PrintUnformatted 的紧凑文本
 *   markdown       = TraceBuildMarkdown(input_json, NULL, NULL) 的默认标题报告
 *   sha256         = SHA-256( canonical_json + "\n---\n" + markdown )
 * 输出小写十六进制。 */
#define TRACE_MANIFEST_HASH_RULE "sha256(canonical_json + \"\\n---\\n\" + markdown)"

/* 生成中文“智能体推理与处置追踪报告”Markdown。
 * title 为 NULL 或空时使用默认标题“智能体推理与处置追踪报告”。
 * 失败返回 NULL 并在 err_out 给出原因。 */
char* TraceBuildMarkdown(const char* input_json, const char* title, char** err_out);

/* 导出带推理链的 OFD（GB/T 33190）文件。
 * 标题为“案件推理链与处置追踪-<case_no>”，正文为报告 Markdown。
 * 成功返回 0；失败返回非 0 并在 err_out 给出真实错误（含底层 OfdExport 错误）。 */
int TraceExportOfd(const char* input_json, const char* out_path, char** err_out);

/* 导出带推理链的中文 PDF/A-1b 风格 PDF 文件。
 * 标题为“案件推理链与处置追踪-<case_no>”，正文为报告 Markdown。
 * 成功返回 0；失败返回非 0 并在 err_out 给出真实错误（含底层 PdfAExport 错误）。 */
int TraceExportPdfA(const char* input_json, const char* out_path, char** err_out);

/* 计算报告 JSON + Markdown 的 SHA-256，返回 JSON 字符串：
 * {
 *   "sha256": "<64 位小写 hex>",
 *   "generated_at": "<输入 generated_at>",
 *   "case_id": "<输入 case.id>",
 *   "sections": {"tasks": N, "proposals": N, "suggestions": N, "events": N}
 * }
 * 哈希规范化规则见 TRACE_MANIFEST_HASH_RULE。
 * 输入非法返回 NULL。调用方 free() 释放。 */
char* TraceBuildManifest(const char* input_json);

/* 释放本模块返回的堆内存（free 的包装）。 */
void TraceFree(void* p);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_TRACE_EXPORT_H */
