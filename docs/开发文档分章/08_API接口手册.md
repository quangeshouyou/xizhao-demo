# 08 API 接口手册

> 所有接口为 HTTP/1.1 JSON（部分为二进制/SSE）。基址 `http://127.0.0.1:<port>`。本文档按 **4 个端口**分组，共 **161 条**（8766：134，8767：19，8768：6，8765：2）。方法、路径、鉴权与角色限制均从源码路由表（`RouteOf/RouteIsPost/RouteAdminOnly`）核实。

## 8.0 通用约定

### 8.0.1 请求头与鉴权

| 头 | 说明 |
|---|---|
| `X-Sync-Token` | 服务令牌（`app_settings.sync_token`）。WebView 宿主/闻简携带，全权限 |
| `X-Auth-Token` 或 `Authorization: Bearer <token>` | 用户会话令牌（`POST /auth/login` 获得），按 `admin/operator/viewer` 执行 RBAC |
| `X-Xz-Timestamp`、`X-Xz-Signature` | 可选 HMAC 签名（仅开启 HMAC 后的 POST 接口需要） |
| `Content-Type: application/json` | POST 请求体 |
| `Content-Length` | POST 必须携带（缺失 411）；请求体 ≤ 32MB（超限 413）；支持 `Expect: 100-continue` |
| `Origin` | 浏览器请求校验来源（`OriginGuardCheck`）；桌面 WebView origin 为 `https://app.local`；无 Origin 视为非浏览器客户端 |

### 8.0.2 通用响应与错误码

- 成功：`200` + JSON（多数含 `"ok": true`）；错误：`{ "ok": false, "code": "E_...", "message": "中文说明" }`。
- 常见错误：`401` 令牌校验失败（`"令牌校验失败"`）；`403` RBAC 拒绝（`E_RBAC_FORBIDDEN`）或来源被拒（`E_ORIGIN_FORBIDDEN`）；`429` 认证/签名/意图失败次数过多；`404` 接口不存在；`405` 方法不允许；`408` 读取超时；`411` 缺 Content-Length；`413` 请求体过大；`400` 参数/JSON 非法。
- 除 `GET /ping` 外**所有端口所有接口**均需令牌（回环不豁免）。
- CORS：`Access-Control-Allow-Origin` 等统一附加；允许头含 `Content-Type, X-Sync-Token, X-Auth-Token, X-Xz-Timestamp, X-Xz-Signature`。

### 8.0.3 RBAC 规则（仅会话令牌模式）

- `viewer`：拒绝 POST/PUT/DELETE（`/auth/login`、`/auth/logout`、`/auth/password` 除外），拒绝用户管理。
- `operator`：禁止 `[admin]` 标注的接口以及 `POST /system/hmac`。
- `admin`：全部。

### 8.0.4 双方法接口

以下接口同时支持 GET 与 POST（源码 `method_ok` 特判）：`/wenjian/steps`、`/agent/todos`、`/agent/budgets`、`/system/hmac`、`/config/ai`、`/auth/approvals`、`/agent/memory`、`/agent/guard/rules`。

### 8.0.5 HMAC 签名

当 `harness.c HarnessHmacEnabled()!=0` 时，所有 POST 请求需带 `X-Xz-Timestamp` 与 `X-Xz-Signature`；签名输入为 `method + 规范化路径(含 query) + timestamp + body`（HMAC-SHA256，密钥 DPAPI 解密），校验失败 401，连续失败 429。WebView 宿主桥提供 `system.hmac`、`sync.sign` 辅助签名。

---

## 8.1 端口 8766 —— 主 API（agent_api.c，134 条）

### 8.1.1 基础与能力（4 条）

| 方法 | 路径 | 说明 | 参数/响应要点 |
|---|---|---|---|
| GET | `/ping` | 健康探针（唯一免令牌） | 文本 `xizhao-agent ok` |
| GET | `/capabilities` | 能力目录 | 返回 `intent.c IntentCapabilitiesJson`：40 条桌面命令 + `harness{endpoints,actions}` + `care{endpoints,actions}` 扩展列表 |
| POST | `/intent/resolve` | 语义意图解析（受频率限制） | 请求 `text` 等；响应 `intent/command_ids/mode/confidence`；写 `intent_logs` |
| GET | `/time` | 服务器时间（闻简时间同步） | epoch/ISO 时间 |

### 8.1.2 案件与会议（6 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/cases` | 案件列表（支持 limit） | `limit` |
| GET | `/case/overview` | 案件总览（人员/证据/文书/期限计数） | `case_id` |
| GET | `/meetings` | 会议列表 | `case_id` |
| POST | `/meeting/sync` | 同步闻简会议/转写/纪要 | 会议 JSON（meetings/utterances/minutes） |
| POST | `/agent/chat` | 智能助手对话 | `{message, case_id, session_id, channel}`；写 `chat_messages` |
| GET | `/config/ai` / POST | AI 配置读写 | GET 返回模型/密钥（浏览器仅掩码，无 Origin 客户端可明文）；POST 保存面板配置；返回 `role_models` |

### 8.1.3 证据、场景与三维（13 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/evidence/list` | 证据列表 | `case_id`、`limit` |
| POST | `/evidence/item` | 新增/保存证据模型项 | `case_id, kind, label, model_path, thumb_path, note, metadata` |
| GET | `/evidence/items` | 证据项列表 | `case_id` |
| GET | `/evidence/detail` | 证据详情 | `id` |
| GET | `/scene/models` | 场景模型列表 | `case_id` |
| POST | `/scene/model_upload` | 模型整体上传（放宽 120s） | 二进制/表单 |
| POST | `/scene/model_begin` | 分块上传开始 | `case_id, name, size, ...` |
| POST | `/scene/model_chunk` | 上传分块（放宽 120s） | `upload_id, index, data` |
| POST | `/scene/model_finish` | 分块上传完成（合并、落库 `scene_models`） | `upload_id, ...` |
| GET | `/scene/model_file` | 下载模型文件 | `id` |
| POST | `/scene/annotation` | 新建场景标注 | `case_id, kind, label, x, y, z, note, evidence_id, media_url, ...` |
| POST | `/scene/annotation/update` | 更新标注 | `id, ...` |
| GET | `/scene/annotations` | 标注列表 | `case_id` |

### 8.1.4 视觉、语音与审讯质检（7 条）

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/vision/analyze` | 视觉分析（写 `evidence_analysis`） |
| POST | `/face/analyze` | 人脸分析（标注置信度，不输出身份结论） |
| POST | `/voice/asr` | 语音转写 |
| POST | `/voice/tts` | 语音合成 |
| POST | `/voice/turn` | 一轮语音对话（ASR→AI→TTS） |
| POST | `/interrogation/qc/reeval` | 按案件重跑会议质检（`QcRunMeeting`），写 `interrogation_qc_alerts`；返回 `meetings_processed/alerts_rerun` |
| GET | `/interrogation/qc/alerts` | 质检告警查询 | `case_id`、`meeting_id`、`severity` 等 |

### 8.1.5 Agent 蜂群与编排（26 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| POST | `/agent/orchestrate` | 触发编排（DAG） | `case_id`、触发信息 |
| GET | `/agent/tick` | 周期巡检 | `case_id` 等 |
| GET | `/agent/tasks` | 任务列表 | `case_id`、`agent_code`、`status` |
| GET | `/agent/suggestions` | 建议列表 | `case_id`、`task_id` |
| GET | `/agent/blackboard` | 黑板内容 | `case_id` |
| GET | `/agent/proposals` | 提案列表 | `case_id`、`status` |
| POST | `/agent/proposal/confirm` | 确认/拒绝提案（执行前存检查点） | `id`、`decision/approve`、`note` |
| GET | `/agent/runs` | 运行列表 | `case_id`、`limit` |
| POST | `/agent/run` | 运行指定 Agent | `agent_code`、`case_id`、`input` |
| POST | `/agent/run/cancel` | 取消运行 | `run_id` |
| POST | `/agent/run/resume` | 断点续跑 | `run_id` |
| GET | `/agent/health` | Agent 健康/熔断 | — |
| GET | `/agent/patrols` | 巡检项 | `case_id` |
| GET | `/agent/events` | 事件流轮询 | `since`、`limit` |
| GET | `/agent/events/stream` | 事件流 SSE/长轮询 | `since`、`limit`、`sse=1` |
| GET | `/agent/events/offset` | 消费器偏移查询/设置 | `consumer`、`seq` |
| GET | `/agent/checkpoints` | 检查点查询 | `run_id`、`limit` |
| POST | `/agent/rollback` [admin] | 按检查点回滚 | `checkpoint_id`/`run_id` |
| GET/POST | `/agent/todos` | 办案待办（列表 / 新增·更新·完成） | `case_id`、`id`、`title`、`status`、`priority` |
| GET | `/agent/usage` | 用量统计 | `case_id`、`from`、`to`、`role`、`model` |
| GET/POST | `/agent/budgets` | 预算查询/设置 | `scope`、`role`、`period`、`max_tokens`、`max_calls` |
| GET/POST | `/agent/memory` | 案件记忆（检索/新增/更新/删除） | `case_id`、`q`、`kind`、`title`、`content`、`importance`、`tags`、`op` |
| POST | `/agent/reflect` | 反思复核（多轮） | `case_id`、`question`、`rounds` |
| GET | `/agent/reflections` | 反思历史 | `case_id`、`limit` |
| POST | `/agent/guard/check` | 护栏检查 | `case_id`、待检内容/动作 |
| GET/POST | `/agent/guard/rules` | 护栏规则查看/更新 | `rule_key`、`enabled`、`severity`、`description` |

### 8.1.6 知识图谱（8 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/kg/graph` | 图谱（节点+边） | `case_id`、`limit` |
| GET | `/kg/search` | 图谱检索 | `case_id`、`q` |
| POST | `/kg/rebuild` | 从案件数据重建 | `case_id` |
| POST | `/kg/fact` | 新增/更新事实 | `case_id, subject, predicate, object, confidence, source` |
| GET | `/kg/facts` | 事实列表 | `case_id`、`subject`、`status` |
| GET | `/kg/conflicts` | 冲突列表 | `case_id`、`status` |
| POST | `/kg/revalidate` | 再验证（产生冲突） | `case_id` |
| POST | `/kg/conflict/resolve` | 冲突消解 | `id`、`choice`（保留旧/采信新）、`note` |

### 8.1.7 现场采集平台（21 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| POST | `/capture/save` | 闻简采集回传（放宽 120s） | `case_id, kind, title, mime, data/base64 或 multipart, meta, sha256` |
| GET | `/captures` | 采集列表 | `case_id`(必填)、`kind`、`limit`(≤200) |
| GET | `/capture/image` | 读取采集图像（二进制） | `id` |
| POST | `/capture/session/create` | 创建采集会话 | `case_id, title, created_by` |
| GET | `/capture/sessions` | 会话列表 | `case_id` |
| GET | `/capture/session` | 会话详情 | `id` |
| POST | `/capture/session/close` | 关闭会话 | `id` |
| GET | `/capture/timeline` | 采集时间线 | `case_id`、`limit` |
| GET | `/capture/templates` | 组照模板/检查表 | `case_id` |
| POST | `/capture/template/save` | 保存模板 | `case_id, name, items_json` |
| GET | `/capture/review` | 采集复核列表 | `case_id`、`status` |
| POST | `/capture/review/confirm` | 复核确认 | `id`/`case_id`、`decision`、`note` |
| POST | `/capture/seal/verify` | 封签核对 | `case_id, scanned[]` |
| GET | `/capture/seal/checks` | 核对记录 | `case_id` |
| GET | `/capture/tasks` | 采集任务列表 | `case_id`、`status`、`limit` |
| POST | `/capture/task/save` | 新建/保存任务 | `case_id, title, description, priority, capture_type, due_at` |
| POST | `/capture/task/status` | 更新任务状态 | `id, status` |
| POST | `/capture/task/delete` | 删除任务 | `id` |
| POST | `/capture/dossier` | 生成采集卷宗 | `case_id, session_id` 等 |
| POST | `/capture/export-package` | 导出采集包 | `case_id`、选项 |
| POST | `/capture/package/verify` | 校验导出包 | `path`/`package_id` |

### 8.1.8 双端协同：态势、推送、闻简步骤（10 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| POST | `/presence/update` | 闻简上报态势 | `device_id, device_name, app, page, activity, case_id, case_title, meeting_id, evidence_ref, detail, session_id` |
| GET | `/devices/presence` | 设备态势列表 | — |
| GET | `/presence/push` | 拉取推送（`HandlePresencePushPull`，别名拉取入口） | `device_id`、`since` |
| GET | `/presence/pushes` | 推送列表查询（桌面查看历史） | `device_id`、`case_id`、`status`、`limit` |
| POST | `/push/send` | 桌面创建并发送推送（手动/引擎 `PresencePushSendJson`） | `device_id, kind, title, body, ref, suggested_commands, priority` |
| POST | `/presence/push/ack` | 推送回执 | `id`/`device_id`、`status`（delivered/read） |
| GET/POST | `/wenjian/steps` | 闻简步骤查询 / 批量上报（≤200 条） | 步骤数组（`step_id, device_id, feature, step, status, detail, refs, case_id/case_title`） |
| POST | `/wenjian/steps/link` | 手动关联步骤到案件 | `step_ids[]`、`case_id` |
| GET | `/wenjian/summary` | 闻简活动摘要（LLM 优先，失败规则聚合） | `case_id`、`limit` |
| GET | `/case/wenjian-timeline` | 双端统一时间线 | `case_id`、`limit` |

### 8.1.9 关联分析（2 条）

| 方法 | 路径 | 说明 |
|---|---|---|
| POST | `/linkage/analyze` | 串并案/时空/资金关联分析（`linkage.c`） |
| POST | `/linkage/summary` | 关联结论汇总 |

### 8.1.10 系统管理（8 条）

| 方法 | 路径 | 说明 | 权限 |
|---|---|---|---|
| GET | `/system/info` | 版本、路径、数据目录 | 登录 |
| GET | `/system/health` | 端口、表计数、审计链状态（`services: sync 8765, agent 8766, ingest 8767, voice 8768`） | 登录 |
| POST | `/system/backup` | 创建备份 | admin |
| GET | `/system/backups` | 备份列表 | 登录 |
| POST | `/system/restore` | 从备份恢复 | admin |
| POST | `/system/audit/repair` | 审计链修复（写 `audit_repairs`） | admin |
| POST | `/system/token/rotate` | 轮换 `sync_token`（旧令牌失效） | admin |
| GET/POST | `/system/hmac` | 查询 HMAC 状态 / 启用或停用并设置密钥 | GET 登录；POST admin |

### 8.1.11 认证与审批（8 条）

| 方法 | 路径 | 说明 | 权限 |
|---|---|---|---|
| POST | `/auth/login` | 登录，返回会话令牌与角色（失败计限流：连续 5 次 429） | 免令牌 |
| POST | `/auth/logout` | 登出（删除 `auth_sessions`） | 会话/服务令牌 |
| GET | `/auth/me` | 当前身份（`auth_mode/account/role`） | 登录 |
| POST | `/auth/password` | 修改自己密码（或 admin 重置） | 登录 |
| GET | `/auth/users` | 用户列表 | admin |
| POST | `/auth/users/save` | 新增/更新用户（角色/密码/显示名） | admin |
| POST | `/auth/users/delete` | 删除用户 | admin |
| GET | `/auth/approvals` | 审批列表（`case_id`、`status`） | 登录 |
| POST | `/auth/approvals` | 发起审批 / 审批（批准/驳回，`review_note`） | 登录（写） |

### 8.1.12 示例

```http
POST /auth/login HTTP/1.1
Host: 127.0.0.1:8766
Content-Type: application/json
Content-Length: 51

{"account":"admin","password":"Admin@123456"}
```

```json
{ "ok": true, "token": "…", "role": "admin", "name": "管理员", "expires_at": "…" }
```

```http
POST /presence/update HTTP/1.1
Host: 127.0.0.1:8766
X-Sync-Token: <sync_token>
Content-Type: application/json
Content-Length: 180

{"device_id":"hw-001","device_name":"闻简Mate","app":"wenjian","page":"scan","activity":"capturing","case_id":"CASE-001","case_title":"某盗窃案","detail":{"tool":"photo"}}
```

```json
{ "ok": true }
```

```http
POST /wenjian/steps HTTP/1.1
Host: 127.0.0.1:8766
X-Sync-Token: <sync_token>
Content-Type: application/json

{"steps":[{"step_id":"s-001","device_id":"hw-001","feature":"capture","step":"打开相机","status":"done","case_title":"某盗窃案","detail":{"scene":"现场"},"refs":{"captureId":"cap-1"}}]}
```

```json
{ "ok": true, "accepted": 1, "linked": 1 }
```

---

## 8.2 端口 8767 —— 入库 / 取证 / 协同扫描（ingest_api.c，19 条）

鉴权：除 `GET /ping` 外需 `X-Sync-Token` 或用户会话令牌；Origin 守卫启用。

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/ping` | 探针（免令牌） | — |
| POST | `/ingest/file` | 原始字节文件入库（分类、摘要、抽取文本） | `case_id`、`name`（query）、文件体 |
| GET | `/ingest/file` | 下载/读取入库文件 | `id` |
| GET | `/ingest/list` | 入库文件列表 | `case_id`、`limit` |
| GET | `/media` | 读取媒体（按 path/id） | `path`/`id`（path_guard 防护） |
| GET | `/forensics/plugins` | 取证插件清单（扫描 `plugins/*/manifest.json`） | — |
| POST | `/forensics/parse` | 提交取证解析任务（调用 Python 插件） | `case_id, evidence_id, plugin_id, input_path, options` |
| GET | `/forensics/jobs` | 解析任务列表 | `case_id`、`limit` |
| GET | `/forensics/job` | 解析任务详情（结果/错误/实体数） | `id` |
| GET | `/forensics/entities` | 解析实体与关联 | `job_id`、`case_id`、`type`、`limit` |
| POST | `/scan/session/create` | 创建协同扫描会话（生成 `join_code`） | `case_id, title, device_id, name` |
| POST | `/scan/session/join` | 加入会话（校验加入码，返回参与者令牌） | `join_code, device_id, name, caps` |
| POST | `/scan/session/heartbeat` | 参与方心跳与进度 | `session_id, device_id, token, progress` |
| GET | `/scan/session/status` | 会话状态（参与者/片段/合并版本） | `session_id` / `join_code` |
| GET | `/scan/sessions` | 会话列表 | `case_id` |
| POST | `/scan/session/merge` | 触发融合合并（PCA+ICP） | `session_id, token` |
| POST | `/scan/session/close` | 关闭会话 | `session_id` |
| POST | `/scan/fragment_begin` | 分片上传开始（声明 kind/name/bytes/chunks） | `session_id, device_id, token, seq, kind, name, bytes, sha256, chunk_size, chunks_total` |
| POST | `/scan/chunk` | 上传分片 | `fragment_id, index, data` |
| POST | `/scan/fragment_finish` | 分片上传完成（校验 sha256，落 `scan_fragments`） | `fragment_id, sha256` |

> 注明：上表为 20 行，其中 `/scan/session/status` 与合并等在源码同属扫描路由组；以 19 条唯一路径为准（`/scan/session/create|join|heartbeat|status|merge|close`、`/scan/sessions`、`/scan/chunk`、`/scan/fragment_begin|finish`、`/forensics/parse|jobs|job|entities|plugins`、`/ingest/file`、`/ingest/list`、`/media`、`/ping`）。

## 8.3 端口 8768 —— 语音身份（voice_identity_api.c，6 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/ping` | 探针（免令牌） | — |
| POST | `/voice/enroll` | 声纹建档（需知情同意 `consent=1`） | `person_id, case_id, name, audio/media, consent, source_sha256` |
| POST | `/voice/analyze` | 语音分析（转写/特征/相似度线索，标注置信度） | `case_id, media_id` 或音频 |
| POST | `/identity/analyze` | 身份假设分析（写 `identity_hypotheses`，仅线索） | `case_id, person_id` 或声纹比对参数 |
| GET | `/voice/profiles` | 声纹档案列表 | `case_id`、`person_id` |
| GET | `/voice/analyses` | 语音分析记录 | `case_id`、`media_id` |

> 声纹仅作线索辅助，不构成鉴定意见；结果需人工复核。

## 8.4 端口 8765 —— 同步服务（sync_server.c，2 条）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| GET | `/ping` | 探针（免令牌） | — |
| POST | `/recon/sync` | 3D 重建任务同步（查询/回填 `recon_jobs` 状态与结果） | `case_id`/`job_id`、`status`、`result` |

## 8.5 端点统计核对

| 端口 | 唯一路径数 | 来源 |
|---|---|---|
| 8766 | 134 | `agent_api.c RouteOf()` |
| 8767 | 19 | `ingest_api.c` 路由判断 |
| 8768 | 6 | `voice_identity_api.c RouteOf()` |
| 8765 | 2 | `sync_server.c` 判断 |
| 合计 | **161** | — |

## 8.6 现场 3D 户型、区域匹配与语义协同接口（8766，X-Sync-Token 鉴权）

| 方法 | 路径 | 说明 | 关键参数 |
|---|---|---|---|
| POST | `/scene/floorplan` | 保存户型（新建/更新） | `id`（可选）, `case_id, name, source_type, data`（户型 JSON） |
| GET | `/scene/floorplans` | 案件户型列表 | `case_id` |
| GET | `/scene/floorplan/get` | 读取单个户型 | `id` |
| POST | `/scene/floorplan/delete` | 删除户型（同时删除关联匹配） | `id` |
| POST | `/scene/match` | 保存户型↔3DGS 区域匹配结果（按 case_id+floorplan_id+model_id 更新或新建） | `case_id, floorplan_id, model_id, data` |
| GET | `/scene/matches` | 查询匹配结果列表 | `case_id`，可选 `floorplan_id, model_id` |
| POST | `/agent/ui/emit` | 下发界面执行指令（写入 `agent_ui_commands`） | `action, case_id, params` |
| GET | `/agent/ui/pending` | 前端拉取待执行指令（返回后置为 delivered） | `case_id`、`after_seq` |
| POST | `/agent/ui/ack` | 界面指令执行回执 | `id, ok, result` |
| POST | `/agent/assist/context` | 节点级主动建议（规则兜底 + DeepSeek 增强） | `context`（界面状态快照：`event, panel, has_model, case_has_model, walls, rooms, aligned, match_saved, floorplan_saved, has_floorplan, annotations`） |

> 说明：`intent.resolve` 能力目录（`GET /intent/capabilities`）共 83 条；`ParamTypeOk` 支持 `object/array` 参数。


## 8.7 2026.12 新增动作（WebView 消息桥 `action` → `XzDataAction`，非新增 HTTP 路由）

以下动作经既有消息桥 `bridge.call('action', name, JSON.stringify(args))` 或 AI 工具链进入 `XzDataAction`（`data_cmds.inc` 末尾依次分发至 `xz_innov_*.c`）；鉴权与 RBAC 沿用既有桥接机制，写操作记审计。

| 动作 | 参数 | 说明 |
|---|---|---|
| `scene.reenact.generate` | `{case_id, mode:generate|refine|branch, instruction?, base_script?, branch?:{name,hypothesis}}` | 卷宗 → 3D 推演脚本（AI 或规则降级）；返回 `{ok, script:{duration,actors,events,summary,provenance,branch?}, summary, ai_used}` |
| `evidence.context` | `{evidence_id, case_id?}` | 卷宗证据 + 空间锚点 + 照片数量 + 关联文书/时间线 |
| `scene.anchor.recommend` | `{case_id, evidence_id?, description?, label?, use_ai?}` | AI/规则推荐物证落位候选（不写库） |
| `scene.anchor.save` | `{case_id, evidence_id, x, y, z, label?, note?, kind?, confidence?, source?, metadata?, model_id?}` | 幂等落位（复用未落位行/更新/新建），写标注 + case_events + 审计 |
| `scene.anchor.delete` | `{id?|evidence_id?, case_id?, force?}` | 删除证据锚点（默认仅限空间证据链创建的锚点） |
| `scene.anchor.evidence_list` | `{case_id, q?}` | 本案物证清单与落位状态 |
| `case.review.correct.plan` | `{case_id}` | 六维审查 → 生成可编辑补正动作（文书草稿/待办/证据补采/期限督办），写 `review_corrections(proposed)` |
| `case.review.correct.list` | `{case_id?, limit?}` | 补正历史记录 |
| `case.review.correct.confirm` | `{id, actions?, actor?}` | 事务确认写库：`documents`(DRAFT) + `agent_todos`，记录 confirmed |
| `case.review.correct.verify` | `{id}` | 自动重跑六维审查，输出前后评分变化与 resolved/persisting/new_issue |
