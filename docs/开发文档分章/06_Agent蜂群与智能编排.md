# 06 Agent 蜂群与智能编排

## 6.1 总览

犀照的智能能力由 **18 个业务 Agent**、**一个编排器**、**知识图谱**、**案件记忆/反思/护栏**、**统一语义入口**和 **Harness 治理层**共同构成，配套**提案人工确认**与**检查点回滚**，保证"AI 只辅助、人工做决定"。核心表：`agents`、`agent_tasks`、`agent_suggestions`、`agent_blackboard`、`agent_proposals`、`agent_runs`、`agent_run_steps`、`agent_health`、`patrol_state`、`agent_event_offsets`、`agent_checkpoints`、`event_stream`。

### 6.1.1 18 个业务 Agent（`db.c` 种子定义，`agents.c` 执行）

| 代码 | 名称 | 职责 |
|---|---|---|
| `intake` | 接处警 Agent | 警情结构、重复合并、分级 |
| `filing` | 受立案 Agent | 罪名/管辖候选、文书草稿 |
| `intelligence` | 情报 Agent | 关系图、轨迹、串并 |
| `portrait` | 画像 Agent | 特征槽位、候选 |
| `scene` | 勘查 Agent | 清单、物证提取建议 |
| `reconstruction` | 重建 Agent | 3DGS 任务与证据卡片 |
| `video` | 视频 Agent | 结构化检索、轨迹 |
| `cyber` | 电子数据 Agent | 数据摘要、检查笔录 |
| `interrogation` | 审讯 Agent | 矛盾点、追问建议 |
| `evidence` | 证据 Agent | 缺口、合法性、补正 |
| `finance` | 资金 Agent | 穿透、可疑交易 |
| `property` | 财物 Agent | 到期、处置建议 |
| `deadline` | 期限 Agent | 节点、预警、拦截 |
| `document` | 文书 Agent | 草稿、六项校验 |
| `dossier` | 组卷 Agent | 三卷、缺件、移送 |
| `supervision` | 监督 Agent | 评查、整改 |
| `command` | 指挥 Agent | 派发、资源建议 |
| `training` | 培训 Agent | 复盘、训练计划 |

## 6.2 执行模型（`agents.c` + `agent_api.c`）

### 6.2.1 单 Agent 执行 `RunAgent`

1. 输入组装：案件上下文（案件/人员/证据/期限/文书摘要）、黑板上其他 Agent 的结论（`agent_blackboard` 最近 8 条）与触发原因。
2. 模型调用：读取 AI 配置（DeepSeek 等）与角色模型路由（`AiRoleModelsJson`），进行上下文压缩（`HarnessCompressMessages`，保留 system 与最近消息，旧消息确定性裁剪并写入 `[上下文压缩]` 备注）。
3. 结果落库：`agent_tasks`（任务状态/输出/错误）、`agent_suggestions`（建议/置信度）、`agent_blackboard`（结论摘要，`ON CONFLICT(case_id,agent_code) DO UPDATE`）。
4. 用量记账：`HarnessUsageRecord` 写入 `agent_usage`（prompt/completion/total tokens、是否估算、耗时、成功与否）。
5. 健康与熔断：`HealthRecord` 写 `agent_health`（连续失败计数、`open_until` 熔断窗口、最后错误）；预算守卫 `StepAdmission` 检查 `agent_budget` 窗口配额。
6. 写操作不直接执行：以 `agent_proposals` 提案的形式产出（`tool` + `args` + `status='pending'`），等待 `/agent/proposal/confirm` 人工确认；确认前由 `SystemCheckpointForProposal` 记录检查点。

### 6.2.2 编排与 DAG（R_ORCH / R_TICK / R_AGENT_RUN）

- 触发：`POST /agent/orchestrate`（事件/用户触发编排）、`POST /agent/tick`（周期巡检）、`POST /agent/run`（指定 Agent 运行）、`POST /agent/run/cancel`（取消）。
- 运行记录：`agent_runs`（`run_id/case_id/trigger/trigger_key/status/budget_ms/deadline_at/agent_codes/reason`）、`agent_run_steps`（`run_id/step_key/agent_code/status/attempt/checkpoint/input_summary/output_summary/error`）。
- 步骤状态机：`running` → `ok`/`failed`/`skipped`；每步记录检查点，用于 `POST /agent/run/resume` 断点续跑（从首次未完成步骤恢复）。
- 上游结果传递：`AppendUpstream` 将前序 Agent 输出拼入后继 Agent 输入（DAG 依赖）。
- 取消/超时：`budget_ms`/`deadline_at` 到期即终止未开始步骤；`POST /agent/run/cancel` 人工取消。
- 巡检（patrols）：`patrol_state`（`patrol_type/case_id/dedupe_key/due_at/status/last_run_at`）保证同一巡检项不重复触发；`GET /agent/patrols` 查询。
- 事件消费器偏移：`agent_event_offsets`（`consumer/seq/updated_at`）记录各消费者在 `event_stream` 的读取位置，`GET /agent/events/offset` 查询 / 设置。
- `GET /agent/health`：返回各 Agent 健康与熔断状态。
- `GET /agent/runs`、`GET /agent/run`：查询运行与步骤详情。

### 6.2.3 事件流

- `event_stream(seq,type,payload,created_at)` 为自增事件流；写事件入口 `AgentApiPushEvent`（由步骤入库、Agent 运行、提案确认等写入）。
- 读取：`GET /agent/events?since=<seq>&limit=`（轮询，返回 `last_seq`），`GET /agent/events/stream`（SSE/长轮询：按 `since` 持续推送新事件，事件 `end` 带 `last_seq`；并发连接受 `g_stream_conns` 限制，最长等待受 deadline 约束，每 80ms 轮询一次）。

### 6.2.4 统一语义入口、记录级语义工具与界面指令队列

- **统一入口 `xzSemanticAsk(text, source)`**（`ui/command_bus.js`）：豆包全双工语音、聊天框文字、现场 3D 语音/文字与手势描述均走同一入口，拥有相同工具权限与确认流程。
- **两段式语义路由**：
  1. **结构化指令总线**：先调 `XZCmd.resolve(text, source)` → 后端 `intent.resolve`。后端在服务端固定的能力目录（`intent.c` `g_cmds`，共 83 条：导航 / 设置 / 现场 3D / 语音 / 权限 / 系统与智能体 / 导出 / 扫描及其他业务分组）内让 DeepSeek 选择 `commandId` 与参数，经严格白名单与 `ParamTypeOk` 类型校验（string/boolean/object/array/number/integer）、权限校验、高危确认与本地规则兜底；模型不可用时 `mode=fallback`，不伪造 LLM 成功。
  2. **未命中转 DeepSeek 工具调用**：进入后端对话（带全部工具与前端实时界面上下文 `__xzUiContext`），由模型自主调用工具完成业务与界面操作，回答语音/文字统一。
- **DeepSeek 工具集（记录级与通用动作）**：
  - 业务记录 CRUD：案件、证据、人员、财物、文书、会议、期限的查询/更新/删除（`update_*` / `delete_*` / `get_*`），以及 `delete_utterance`。
  - 知识图谱：`kg_add_fact`、`kg_rebuild`、`kg_resolve_conflict` 等。
  - 通用后端动作：`data_action(action, args)` 按前缀分发 `capture.*`（抓捕采集）、`presence.*`（在场上报）、`push.*`（推送）、`wenjian.*`（闻简）、`forensics.*`（取证）、`compliance.*`（合规）、`system.*`（系统）、`agent.*`（智能体）等既有后端动作；未知动作据实返回失败，不伪造成功。
  - 界面操控与设置：`ui_scene_action` 将动作写入 `agent_ui_commands` 队列；`get_settings` / `set_setting` 读写设置。
  - 现场 3D 专项：`save_floorplan` / `get_floorplan` / `list_floorplans` / `delete_floorplan` / `save_floorplan_match` / `get_floorplan_match`、标注增改删、`reenact_play` 等。
- **界面指令队列**：`ui_scene_action` 写入 `agent_ui_commands`；前端轮询 `GET /agent/ui/pending` 执行并 `POST /agent/ui/ack` 回执（`pending → delivered → done/failed`），动作覆盖户型图、自动对齐、区域匹配、透明度/聚焦房间、视角、标注、动态还原等。
- **安全边界**：写操作（新建/更新/删除/状态流转）先生成待确认提案，明确告知用户“已生成提案，请确认后执行”，用户确认后调用 `list_proposals` / `confirm_proposal` 完成；只读工具与界面工具直接生效。
- **健壮性**：`ai.c` 对对话历史做 UTF-8 清洗（`Utf8CleanDup`），非法字节不会导致 DeepSeek 整包请求被拒；`intent.c` `ParamTypeOk` 支持 `object/array` 参数。

## 6.3 提案与检查点回滚

| 表/接口 | 说明 |
|---|---|
| `agent_proposals` | `id/case_id/tool/args/status/created_at/decided_at/result`；`GET /agent/proposals` 列表，`POST /agent/proposal/confirm` 确认（批准执行或拒绝） |
| `agent_checkpoints` | `id/run_id/step_key/scope/target_table/target_id/before_json/undo_spec/created_at`；`GET /agent/checkpoints` 查询（按 run_id） |
| 回滚 | `POST /agent/rollback`（`system_api.c SystemAgentRollbackJson`）：按检查点恢复目标表记录（admin 角色）；`audit_repairs` 记录审计修复操作 |
| 宿主动作白名单 | 主机桥对提案确认、回滚等动作做角色校验（admin only：`agent.rollback`） |

## 6.4 知识图谱（`kg.c`）

| 表 | 字段要点 |
|---|---|
| `kg_nodes` | `id/case_id/type/label/subtitle/ref_id/metadata/created_at/updated_at` |
| `kg_edges` | `id/case_id/src/dst/type/label/confidence/source/created_at` |
| `kg_facts` | `id/case_id/subject/predicate/object/confidence/source/valid_from/valid_until/verified_at/status/created_at/updated_at` |
| `kg_conflicts` | `id/case_id/subject/predicate/old_object/new_object/old_fact_id/new_fact_id/status/created_at/resolved_at` |

- 接口：`GET /kg/graph`（图）、`GET /kg/search`（检索）、`POST /kg/rebuild`（从案件数据重建）、`POST /kg/fact`（新增/更新事实）、`GET /kg/facts`、`GET /kg/conflicts`、`POST /kg/revalidate`（重验过期/低置信事实，产生冲突）、`POST /kg/conflict/resolve`（人工消解：保留旧/采信新）。
- 事实带时间有效区间（`valid_from/valid_until`）与置信度/来源；冲突需人工裁决，裁决结果写回事实状态。
- 与下游联动：KG 事实可作为 Agent 输入、审查引用（`cite_verify.c`）以及闻简时间线来源。
- 语义工具：DeepSeek 可通过 `kg_add_fact`、`kg_rebuild`、`kg_resolve_conflict` 等工具补充事实、重建图谱与人工裁决冲突（写操作先生成待确认提案）。

## 6.5 案件长期记忆（`care_mem.c`）

- 表 `case_memory`：`id/case_id/kind(fact|lead|experience|…)/title/content/source('manual'等)/ref_id/importance(0..1)/tags/created_at/updated_at/access_count/meta_json`。
- 接口：`GET/POST /agent/memory`（检索/新增/更新/删除；动作名 `agent.memory*`）。检索按重要度、访问计数与关键词；每次读取累加 `access_count`。
- 写入来源：人工沉淀、闻简步骤摘要、反思结论、Agent 巡检发现。
- 作用：为 Agent 提供跨会话的"案件常识"（人物关系、办案注意事项、既往线索），减少重复推理与遗忘。

## 6.6 反思复核（`care_reflect.c`，Reflexion）

- 表 `agent_reflections`：`id/case_id/question/draft/iterations_json/final/llm/created_at/updated_at`。
- 接口：`POST /agent/reflect`（对一个案件问题执行多轮"起草—评审—修订"得到最终答案）、`GET /agent/reflections`（历史）。
- 每轮迭代记录在 `iterations_json`，最终答案 `final` 与所用模型 `llm` 一并保存，便于追责复核。
- 适用场景：审讯矛盾复核、证据链完整性复核、串并案假设复审。

## 6.7 办案护栏（`care_guard.c`）

- 表 `agent_guard_rules`：`rule_key/enabled/severity(default 'flag')/description/updated_at`。
- 接口：`POST /agent/guard/check`（传入待检内容/动作，返回命中规则与严重级）、`GET/POST /agent/guard/rules`（规则列表/开关与说明更新）。
- 触发点：闻简步骤入库（如长时间无采集进展、关键步骤缺失）、Agent 提案确认前、审查/导出前；命中后写入事件流/建议，需人工研判。
- 内置原则：仅提示不阻断（或按 severity 分级），不替办案人员下结论。

## 6.8 Harness 治理层（`harness.c`）

Harness 是独立于业务 Agent 的运行时治理层，所有能力通过 8766 路由暴露。章节划分对应源码注释：

| 能力 | 表 | 接口 | 要点 |
|---|---|---|---|
| A. Plan/Todo | `agent_todos` | `GET/POST /agent/todos` | 待办 CRUD、状态更新（双端联动） |
| B. 用量与预算 | `agent_usage`、`agent_budgets` | `GET /agent/usage`、`GET/POST /agent/budgets` | 按案件/角色/模型统计 token；预算按 `(scope,role,period)` 配置 `max_tokens/max_calls`，超限拦截 |
| C. 角色模型路由 | `app_settings`（`role_models`） | `/config/ai` 返回 `role_models` | 按 Agent 角色选择模型（`AiRoleModelsJson`） |
| D. 事件流消费 | `agent_event_offsets` | `GET /agent/events/offset` | 消费器偏移持久化 |
| E. 上下文压缩 | — | 在 `RunAgent` 调用链内部 | `HarnessCompressMessages`：保留 system 与最近消息，旧消息确定性裁剪；返回 `ratio` 与备注 |
| F① HMAC 签名 | `app_settings`（`hmac_enabled`、`hmac_key_enc`） | `GET/POST /system/hmac` | DPAPI 加密密钥；默认禁用；启用后对 POST 写接口校签（`X-Xz-Timestamp`+`X-Xz-Signature`）；WebView 宿主桥 `sync.sign` 提供签名；错误码 `E_HMAC_INVALID` |
| F② 令牌轮换 | `app_settings`（`sync_token`） | `POST /system/token/rotate` | 生成新随机令牌，旧令牌立即失效（admin） |
| F③ 失败限流 | 内存计数 | 认证失败/意图解析/HMAC 失败路径 | 同来源连续失败 5 次进入固定窗口，返回 429（`HarnessFailLimitCheck/RecordFailure/Reset`） |

> 设计约束：Harness 不持有 `DbLock` 跨越任何网络调用；HMAC 密钥仅以 DPAPI 密文形式落库。

## 6.9 主动推送引擎（`presence.c`）

- `PresenceStart()` 启动后台评估循环；`PresenceEnqueueEvaluate(device_id)` 异步入队；`PushEngineEvaluate(device_id)` 执行评估：
  1. 读取 `device_presence`（页/活动/案件）与最近步骤/待办/事件；
  2. 生成候选推送（LLM 或规则），写 `push_engine_log(mode, should_push, confidence, reason)`；
  3. 通过 `device_push_state` 指纹与 `last_push_at` 去重节流（`dedupe_key`）；
  4. 写入 `device_pushes`（`kind/title/body/ref_json/suggested_commands_json/priority/mode/reasoning/deliver_after`）。
- 闻简拉取后在 `PushHintBar` 展示；推送可带建议指令（导航/操作）。
- **节点级主动建议**：`POST /agent/assist/context`（`HandleAssistContext`）接收前端界面快照（面板、是否有模型/户型、墙数/房间数、是否已对齐/已保存、标注数等）；规则兜底针对打开 3D / 打开户型 / 自动对齐 / 保存匹配 / 保存标注等节点给出下一步提示（如未标定比例、未建房间、未保存匹配），再由 `AiAssistHint` 结合上下文调用 DeepSeek 增强，模型不可用时返回规则文本。该建议与全局主动研判大脑（`proactive_brain.c`）互补，不替用户执行写操作。

## 6.10 人机协同原则在 Agent 层的落实

1. **只给建议，不越权写**：Agent 输出为建议/任务/提案，写操作需 confirm。
2. **可回滚**：提案执行前检查点，run 可回滚、可续跑、可取消。
3. **有预算、有熔断**：token 预算 + 失败熔断（`agent_health`）+ 运行超时，避免失控。
4. **可追溯**：每次调用记录模型/用量/错误/耗时；提案与回滚进入审计链。
5. **不编造**：闻简摘要失败时退化为真实数据规则聚合；KG 事实带来源与置信度；冲突必须人工裁决。
