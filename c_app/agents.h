#pragma once

/* 蜂群 Agent：18 个业务 Agent 的真实数据库分析与共享黑板/写操作提案接口。 */

/* 运行一个 Agent 任务：读取数据库真实案件上下文做规则分析，写 agent_suggestions /
 * agent_blackboard，并在 task_id 存在时更新 agent_tasks（QUEUED/RUNNING/SUCCEEDED/FAILED）。
 * 返回 1 表示执行成功。 */
int RunAgent(const char* code, const char* input, const char* case_id, const char* task_id, char* out, int cap);
const char* AgentDisplayName(const char* code);

/* 幂等创建 Agent 相关表：agent_blackboard / agent_proposals / agent_tasks.error */
void AgentEnsureTables(void);

/* 启动恢复：把卡在 executing 超过 10 分钟的遗留提案标记为 failed 并写审计 */
void AgentRecoverStaleProposals(void);

/* 写操作提案：AI 工具调用中的写工具不直接执行，先生成待人工确认提案 */
int  AgentProposalCreate(const char* tool, const char* args_json, const char* case_id, char* out, int cap);
/* 列出提案（case_id/status 可为空串表示不过滤），返回 malloc 的 JSON */
char* AgentProposalsJson(const char* case_id, const char* status);
/* 确认/拒绝提案；approve=1 时真实执行对应写操作。返回 malloc 的 JSON */
char* AgentProposalDecideJson(const char* id, int approve, const char* actor);

/* 读取案件黑板摘要（malloc 文本，最多约 max_chars 字节），供编排/对话上下文使用 */
char* AgentBlackboardSummary(const char* case_id, int max_chars);
