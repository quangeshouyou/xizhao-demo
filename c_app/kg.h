#pragma once
/* 犀照·统一案件知识图谱与治理记忆（kg_nodes / kg_edges / kg_facts / kg_conflicts）。
 * 所有函数内部自行使用 DbLock/DbUnlock（CRITICAL_SECTION 递归安全），
 * 可在已持有全局 DB 锁的调用方（main/data_cmds、Agent 链）中直接调用。
 * 返回 malloc 的 JSON 字符串由调用方 free。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表 + 索引。 */
void KgEnsureTables(void);

/* 按案件重建图谱（幂等：先删本案节点/边再按真实业务表抽取），
 * *json_out 返回标准 JSON {ok, case_id, nodes:[...], edges:[...], stats, ...}。
 * 成功返回 1；案件不存在或失败返回 0（*json_out 仍为可解析的 JSON）。 */
int  KgRebuildCase(const char* case_id, char** json_out);

/* 治理记忆：写入/更新一条事实（带冲突检测与 TTL 续期）。
 * ttl_days<=0 使用环境变量 KG_FACT_TTL_DAYS 或默认 90 天。
 * 返回 malloc JSON {ok,status,fact_id,...}。 */
int  KgFactUpsert(const char* case_id, const char* subject, const char* predicate,
                  const char* object, double confidence, const char* source,
                  int ttl_days, char** json_out);

/* 案件图谱（节点/边/统计/冲突与事实计数）。无数据时自动 rebuild。 */
char* KgGraphJson(const char* case_id);
/* 按 label/type 模糊查节点及其相邻边。 */
char* KgSearchJson(const char* case_id, const char* q);
/* 冲突列表（case_id 可为空串表示全部案件）。 */
char* KgConflictsJson(const char* case_id);
/* 事实列表（case_id 可为空串表示全部；status 可为空串不过滤）。 */
char* KgFactsJson(const char* case_id, const char* status);
/* 重新校验事实有效期：过期或超过 TTL 未验证的 active 事实标记为 expired；返回报告 JSON。 */
char* KgRevalidateCase(const char* case_id);
/* 处理冲突：choose='old' 保留旧事实（新事实 superseded），choose='new' 采纳新事实（旧事实 superseded）。 */
char* KgConflictResolveJson(const char* conflict_id, const char* choose);

/* 供 /agent/chat 与 RunAgent 案件上下文使用的治理摘要文本（malloc）。 */
char* KgSummaryForContext(const char* case_id, int max_chars);

#ifdef __cplusplus
}
#endif
