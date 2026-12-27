/* xz_docgen.h - 犀照「大模型公安/刑侦文书草稿生成」
 *
 * 建议 HTTP 路由：POST /docgen/draft
 *   请求体：
 *     {"case_id":"可选",
 *      "doc_type":"询问笔录|讯问笔录|案件小结|工作情况汇报|受案登记表|呈请报告|其他(自定义)",
 *      "title":"可选",
 *      "material":"用户提供的素材/事实/证言/线索文本（可空）",
 *      "case_context":{"case_no":"","title":"","summary":"","facts":["..."],
 *                      "evidence":[...],"persons":[...],"clues":[...],"conflicts":[...]}（可选）}
 *   成功响应（HTTP 200，契约 JSON）：
 *     {"ok":true,"tool":"docgen_draft","doc_type":"...","title":"...","fields":{},
 *      "content_markdown":"（规范中文草稿全文，Markdown）",
 *      "placeholders":["需补充/核对处"],"reminders":["合规/填写提醒"],
 *      "disclaimer":"本文件为 AI 草稿，须由办案人员核实事实并签名/盖章后才具效力",
 *      "requires_human_review":true}
 *   失败响应：
 *     {"ok":false,"tool":"docgen_draft","code":"BAD_REQUEST|NO_INPUT|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *      "message":"中文错误说明","error":"同 message"}
 *
 * 纯输入 + 大模型：本模块不读数据库、不访问文件/网络（除 ai.c 内部的大模型 HTTP 调用）；
 * 所有生成内容均为 AI 草稿，仅作辅助，须由办案人员核实事实并签名/盖章后才具效力。
 *
 * 入口：char* XzDocDraft(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败时同时写 err（可为 NULL）。
 */
#ifndef XZ_DOCGEN_H
#define XZ_DOCGEN_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzDocDraft(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_DOCGEN_H */
