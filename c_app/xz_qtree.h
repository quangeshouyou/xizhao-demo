/* xz_qtree.h - 犀照「大模型案件追问树」
 *
 * 建议 HTTP 路由：POST /qtree/build
 *   请求体：{"case_id":"可选","topic":"必填：追问主题",
 *            "context":"可选：背景/已有问答/矛盾/线索文本",
 *            "depth":2,"max_nodes":12}
 *     depth：追问层数 1-3（默认 2，超出夹取；root 为第 1 层）
 *     max_nodes：节点总数上限 3-30（默认 12，超出夹取）
 *   响应体：成功为
 *     {"ok":true,"tool":"question_tree","topic":"...","tree":{
 *        "question":"...","purpose":"...","basis":"...","evidence":[],"children":[...]},
 *      "node_count":N,"max_depth":M,"truncated":bool,"summary":"...",
 *      "requires_human_review":true}
 *   失败为 {"ok":false,"tool":"question_tree","code":...,"message":...}，
 *   code = NO_INPUT / BAD_REQUEST / LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR。
 *
 * 纯输入 + 大模型：不读数据库、不访问文件/网络（仅由 ai.c 发起大模型调用）。
 * 仅作办案思路辅助，不构成事实认定或法律意见；所有内容须人工审核。
 *
 * 入口：char* XzQuestionTree(const char* req_json, char* err, int err_cap);
 *   成功/失败均返回 malloc 的 JSON 字符串（调用者 free），失败时同时写 err。
 */
#ifndef XZ_QTREE_H
#define XZ_QTREE_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzQuestionTree(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_QTREE_H */
