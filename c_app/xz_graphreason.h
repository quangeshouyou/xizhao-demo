#ifndef XZ_GRAPHREASON_H
#define XZ_GRAPHREASON_H

/* 犀照 · 关系/资金图谱推理（真实人员/关联/财产/账户/事件图 + 大模型团伙结构/中心节点/异常闭环推理）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /graph/reason                            （只读计算，不写 DB/文件，可按 viewer 放行）
 *   处理：HandleJsonComputeHttp(..., XzGraphReason, "图谱推理失败")，与 /case_qa 同构。
 *
 * 入口：char* XzGraphReason(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"graph_reason", case_id,
 *    node_count, edge_count,
 *    clusters:[{name, members:[node_id], evidence, confidence:"high|medium|low"}],
 *    central_nodes:[{id, reason}],
 *    paths:[{from, to, steps:[node_id], relation_chain, significance}],
 *    anomalies:[{description, nodes:[node_id], edges:[{from,to}],
 *                risk:"high|medium|low", suggestion}],
 *    summary,
 *    nodes_preview:[{id,label,type,detail} 最多 50 条],
 *    edges_preview:[{from,to,relation,detail,weight} 最多 80 条],
 *    citations:[{ref_id:"node:<id>",type,title,snippet}],
 *    candidate_count:N(=node_count+edge_count), manual_mode:true|false,
 *    max_rounds:N, ai_enhanced:true, ai_error:"", warnings:[string],
 *    requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"graph_reason",
 *    code:"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *
 * 请求体：
 *   {"case_id":"可选；提供时按 id 或案号只读查询真实库（案件必须存在）。
 *               省略 case_id 时进入纯手动模式：仅用请求内 nodes/edges，不访问 DB。",
 *    "nodes":[{"id":"n1","label":"张三","type":"person|phone|account|property|place|other",
 *              "detail":"..."}],
 *    "edges":[{"from":"n1","to":"n2","relation":"通话|转账|同行|亲属|共犯|持有|其他",
 *              "detail":"...","weight":1}],
 *    "options":{"max_rounds":1}}
 *   规则：
 *   - case_id 为空且既无有效 nodes 也无有效 edges -> BAD_REQUEST；
 *   - 手动节点 id 若已带已知前缀（case:/person:/evidence:/property:/account:/phone:/
 *     place:/event:/kg:/clue:/actor:/manual:）则原样使用，否则规范化为 "manual:<id>"；
 *     手动边的 from/to 按原始 id 或规范化 id 解析，端点不存在则丢弃该边；
 *   - DB 节点 id：case:<id>、person:<id>、property:<id>、evidence:<id>、account:<账户>、
 *     event:<seq>、actor:<name>、clue:<id>、kg:<kn_id>（kg 节点若 ref_id 可映射到既有
 *     实体则复用对应规范 id）；节点 type 严格属于 person|phone|account|property|place|other；
 *   - 每个节点/边上限：<=80 节点 / <=160 边（超出截断并在 warnings 说明）；去重；
 *   - 未提供任何节点（手动与 DB 都没有）-> NO_INPUT；
 *   - case_id 提供时：DB 未就绪 -> DB_UNAVAILABLE；数据库结构错误/查询失败 -> DB_ERROR；
 *     案件不存在 -> CASE_NOT_FOUND。
 *
 * 反幻觉：
 *   - 大模型返回的 clusters[].members、central_nodes[].id、paths[].steps、
 *     anomalies[].nodes、anomalies[].edges[].from/to 必须逐字命中候选节点/边集合
 *     （C 侧过滤；伪造节点 id 丢弃；不存在的边丢弃；路径相邻步必须存在候选边）；
 *     clusters 成员过滤后为空则丢弃整个 cluster；anomalies 节点与边均过滤后为空则丢弃；
 *   - 每条保留结果的 citations 由 C 侧按真实候选回填
 *     {ref_id:"node:<id>",type,title,snippet}；顶层 citations 为所有保留条目的并集去重；
 *   - 大模型输出解析失败/无有效结构化内容：压缩清单 + max_tokens=8192 重试 1 次；
 *     仍失败透明返回 LLM_INVALID_JSON。
 *
 * 限制：关系/资金图谱推理仅为辅助线索（团伙结构、中心节点、异常闭环等为模型推断），
 *       不替代核查，不构成定罪/量刑结论，必须人工复核；不读取 app_settings/users/
 *       auth_sessions 等敏感表，不写库、不读写文件；不出现多字节字符常量（OHOS clang 兼容）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzGraphReason(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_GRAPHREASON_H */
