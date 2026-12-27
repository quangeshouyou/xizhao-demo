/* system_api.h - 桌面端系统能力（第 18-21 轮）
 *
 *  - 串并案/时空/资金分析接入：从 SQLite 组装 linkage.c 约定输入并返回分析结果/简报
 *  - 系统信息 / 自诊断 / 备份 / 恢复 / 备份列表
 *  - Agent 行动账本（agent_checkpoints）：提案执行前快照、查询与受控回滚
 *
 * 所有 *Json 返回 malloc 分配的 JSON 字符串（调用方 free），HTTP 状态通过 *http_status 返回。
 * 与 8766 HTTP 路由及 data_cmds.inc 的 action 共用同一实现。
 */
#ifndef XIZHAO_SYSTEM_API_H
#define XIZHAO_SYSTEM_API_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* POST /linkage/analyze 与 action linkage.analyze：
 * req 可选 {case_ids?:[], config?:{...}}；返回 LinkageAnalyze 结果（附加 notes/input_counts）。 */
char* SystemLinkageAnalyzeJson(cJSON* req, int* http_status);

/* action linkage.summary（及 POST /linkage/summary）：
 * 返回 {ok, summary, stats?, notes, input_counts}。 */
char* SystemLinkageSummaryJson(cJSON* req, int* http_status);

/* GET /system/info 与 action system.info */
char* SystemInfoJson(void);

/* GET /system/health 与 action system.health */
char* SystemHealthJson(void);

/* POST /system/backup 与 action system.backup：req 可选 {out_path?} */
char* SystemBackupJson(cJSON* req, int* http_status);

/* POST /system/restore 与 action system.restore：req = {path, confirm:true} */
char* SystemRestoreJson(cJSON* req, int* http_status);

/* GET /system/backups 与 action system.backups：列出 data\exports 下备份文件 */
char* SystemBackupsJson(void);

/* POST /system/audit/repair 与 action system.audit.repair：req = {confirm:true}
 * 在事务内按 seq 升序重新链接 audit_events 的 prev_hash/hash（保留原 seq，
 * 仅更新不一致行），修复记录写入 audit_repairs 独立表；返回前后 AuditVerify 结果。 */
char* SystemAuditRepairJson(cJSON* req, int* http_status);

/* ---- Agent 行动账本 / 检查点 ---- */
void  SystemCheckpointEnsureTables(void);

/* 在提案批准执行写操作前调用：按工具/参数记录目标行快照与 undo_spec。
 * 返回 malloc 的 checkpoint id；失败返回 NULL。 */
char* SystemCheckpointForProposal(const char* proposal_id, const char* case_id,
                                  const char* tool, const char* args_json);

/* GET /agent/checkpoints 与 action agent.checkpoints：按 run_id（提案 id）过滤或列出最近记录 */
char* SystemAgentCheckpointsJson(const char* run_id, int limit);

/* POST /agent/rollback 与 action agent.rollback：req = {checkpoint_id, confirm:true} */
char* SystemAgentRollbackJson(cJSON* req, int* http_status);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_SYSTEM_API_H */
