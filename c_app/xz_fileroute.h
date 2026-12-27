/* xz_fileroute.h - 犀照「证据文件智能分拣与规范命名（大模型 · 仅建议）」
 *
 * 建议 HTTP 路由：POST /files/route
 *   请求体：
 *     {"case_id":"可选",
 *      "case_no":"可选（如 A2026-00001）",
 *      "policy":"可选偏好（如：按案由与现场优先）",
 *      "files":[{"id":"可选","name":"IMG_0001.jpg","mime?":"image/jpeg","size?":12345,
 *                "text?":"OCR 或描述摘要","tags?":["现场"]}]}
 *     files 最多 80 条（超限截断并写入 notes 说明）；空 files -> code:"NO_INPUT"。
 *   成功响应（HTTP 200，契约 JSON）：
 *     {"ok":true,"tool":"file_route","count":N,
 *      "items":[{"file_id":"...","original_name":"...","category":"固定分类之一",
 *                "suggested_name":"...","tags":["..."],"evidence_type":"...",
 *                "confidence":0.8,"reason":"中文理由"}],
 *      "notes":["..."],"requires_human_review":true}
 *   失败响应：
 *     {"ok":false,"tool":"file_route","code":"BAD_REQUEST|NO_INPUT|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *      "message":"中文错误说明","error":"同 message"}
 *
 * 纯输入 + 大模型：本模块不读数据库、不访问文件/网络（除 ai.c 内部的大模型 HTTP 调用）。
 * 仅给出归档分类/规范文件名/标签/证据类型建议，不修改磁盘文件，不替代人工归档审查；
 * 未提供的日期/案号/编号一律写“待补充”，不得编造。所有结果须人工确认。
 *
 * 入口：char* XzFileRoute(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败时同时写 err（可为 NULL）。
 */
#ifndef XZ_FILEROUTE_H
#define XZ_FILEROUTE_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzFileRoute(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_FILEROUTE_H */
