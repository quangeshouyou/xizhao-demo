#pragma once
/* 犀照·闻简实时 Agent 与现场标注后端 API。
 * 监听 0.0.0.0，默认端口 8766，全部 JSON 接口。
 * 说明：聊天/视觉/人脸均真实调用外部 AI 服务；未配置或失败时诚实返回错误，
 * 不生成任何伪造回复或本地规则结果。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 启动 HTTP 服务。port<=0 使用 8766。成功返回 1；失败返回 0 并写 err。 */
int  AgentApiStart(int port, char* err, int ecap);

/* 停止服务；可重复调用。 */
void AgentApiStop(void);

/* 1 表示正在运行。 */
int  AgentApiRunning(void);

/* 供其他模块/线程推送实时事件；写入 event_stream 成功返回 1。 */
int  AgentApiPushEvent(const char* type, const char* payload_json);

/* 自动编排：扫描近期有变动（新标注/新入库）且有证据的案件，主动跑相关 Agent；
   返回本次处理的案件数（无变动返回 0）。供主循环定时或 /agent/tick 调用。 */
int  AgentApiAutoOrchestrate(void);

/* 事件驱动：对指定案件立即执行真实自动编排（黑板+上游组装输入，落库建议/黑板）；
   成功执行返回 1，案件不存在或全部失败返回 0。供 ingest 入库、标注保存、会议同步调用。 */
int  AgentApiAutoOrchestrateCase(const char* case_id, const char* reason);


/* Agent 可观测查询（返回 malloc JSON，供 8766 路由与主进程 data_cmds 复用） */
char* AgentTasksJson(const char* case_id, int limit);
char* AgentSuggestionsJson(const char* case_id, int limit);
char* AgentBlackboardJson(const char* case_id);

/* 主动蜂群后台调度与 DAG 编排（第一阶段） */
/* DAG 编排入口：按 codes[] 创建一个 agent_runs（trigger_key 幂等），
 * 同一案件同时只允许 1 个 running run；无冲突时同步执行并返回最终状态，
 * 有冲突时入队（status=queued）由后台调度线程串行执行。
 * 返回 malloc JSON（调用方 free）；*ok_out 置 1 表示已执行/已存在完成或已入队。 */
char* RunOrchestrationDag(const char* case_in, const char* const* codes, int nc,
                          const char* reason, int budget_ms,
                          const char* trigger, const char* key_content, int* ok_out);

/* GET /agent/runs / data_cmds agent.runs：最近 run + steps 摘要 */
char* AgentRunsJson(const char* case_id, int limit);
/* POST /agent/run/cancel / data_cmds agent.run.cancel：取消 queued/running run */
char* AgentRunCancelJson(const char* run_id);
/* POST /agent/run/resume / data_cmds agent.run.resume：从中断/失败状态恢复 DAG run（幂等） */
char* AgentRunResumeJson(const char* run_id);
/* GET /agent/health：agent_health 熔断状态 */
char* AgentHealthJson(void);
/* GET /agent/patrols：最近巡检记录 */
char* AgentPatrolsJson(const char* case_id, int limit);
/* GET /agent/events/offset：事件消费位点 */
char* AgentEventOffsetJson(const char* consumer);

/* 语义工具 → 现场界面命令队列：把 AI 工具选定的界面动作（打开户型图、自动对齐、调透明、
   动态还原等）写入 agent_ui_commands；前端轮询 /agent/ui/pending 执行并 /agent/ui/ack 回执。 */
int  AgentUiEmit(const char* case_id, const char* action, const char* params_json, char* out, int cap);

#ifdef __cplusplus
}
#endif
