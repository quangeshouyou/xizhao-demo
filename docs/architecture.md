# 系统架构设计

> 犀照 · 刑侦全流程 AI 办案中枢 v7.0.2（Windows + 鸿蒙电脑双后端） × 闻简 v1.0.2（HarmonyOS） × openJiuwen 生态适配桥

## 1. 设计目标

1. **一次采集，三级增强**：现场以闻简（HarmonyOS 手机）完成第一视角采集与端侧 3DGS 重建；回所后在犀照（Windows 桌面 / 鸿蒙电脑 2in1）完成汇聚、图谱化、深度审查与文书产出；多 Agent 以 Leader + Teammates 方式协作推理。
2. **本地优先、可审计、可回滚**：业务数据默认仅存本机 SQLite（86 张业务表）与 `data` 目录；关键写操作需人工确认/提案；全部关键操作进入 SHA-256 审计哈希链。
3. **双后端同源同构**：Windows 版与鸿蒙电脑版共用同一套 C 后端源码、同一套 `ui/` 前端资源、同端口（8765–8768）、同 API（161 条路由）、同 X-Sync-Token / HMAC 鉴权；闻简无需区分版本，可连接任一版本。
4. **AI 仅辅助、人机边界清晰**：Agent 只做建议、起草、提醒、审查发现；签发权与处置权始终在人；不输出定罪/测谎/情绪识别结论。
5. **可接入 openJiuwen 生态**：将犀照能力以标准 Function-Calling 工具 / Skill / SwarmSkill / 插件形态开放，多角色流程可在 openJiuwen agent-core / JiuwenSwarm（WorkSwarm）中编排与复用。
6. **语义与空间智能**：现场 3D 提供户型图编辑、户型 ↔ 3DGS 区域匹配、原生 WebGL 白模与动态现场还原；统一语义入口 `xzSemanticAsk` 把语音、文字、手势与界面操控合到同一套能力目录（83 条意图），并提供节点级主动建议与记录级全量语义工具。

## 2. 总体架构

### 2.1 架构图

```
┌──────────────────────────────────────────────────────────────────────────────────────────┐
│                              设备互联：一次采集，三级增强                                    │
│                                                                                          │
│  ┌────────────────────────┐   局域网 HTTP/WS   ┌──────────────────────────────────────┐  │
│  │ 闻简（HarmonyOS 手机）   │◄──── 8766/8767 ───►│ 犀照 · 办案主机（双后端，同源同构）       │  │
│  │  · 会议转写/纪要/复核    │   X-Sync-Token    │  ┌──────────────────┐ ┌────────────┐ │  │
│  │  · 17 现场采集工具       │                   │  │ Windows 版        │ │ 鸿蒙电脑版  │ │  │
│  │  · 端侧 3DGS 重建/标注   │                   │  │ WebView2 + C 宿主 │ │ ArkTS +    │ │  │
│  │  · 语义语音/手势/主动感知 │                   │  │ XizhaoC.exe      │ │ ArkWeb +   │ │  │
│  │  · 离线加密队列          │                   │  │ 内嵌 Python 脚本  │ │ NDK 原生   │ │  │
│  │  · 闻简 Agent 页直连     │                   │  │                  │ │ libxizhao  │ │  │
│  └───────────┬────────────┘                   │  └──────────────────┘ └────────────┘ │  │
│              │ Android/HarmonyOS               │        同一套 ui/ · 同一套 C 后端源码    │  │
│              │                                 │  ┌──────────────────────────────────┐ │  │
│              │                                 │  │ 本机 4 服务（161 条 API 路由）      │ │  │
│              │                                 │  │ 8765 同步(2) · 8766 主 API(134)   │ │  │
│              │                                 │  │ 8767 入库·取证·扫描(19) · 8768 语音| │ │  │
│              │                                 │  └───────────────┬──────────────────┘ │  │
│              │                                 │  ┌───────────────▼──────────────────┐ │  │
│              │                                 │  │ 业务能力层（C 模块）               │ │  │
│              │                                 │  │ 18 业务 Agent · 编排/Harness · KG │ │  │
│              │                                 │  │ 卷宗六维审查 · 串并案 · 3D 场景    │ │  │
│              │                                 │  │ 取证 5 插件 · OCR · 入库解析 ·     │ │  │
│              │                                 │  │ 声纹 · 合规导出 · RBAC/HMAC/审计   │ │  │
│              │                                 │  └───────────────┬──────────────────┘ │  │
│              │                                 │  ┌───────────────▼──────────────────┐ │  │
│              │                                 │  │ 数据层：SQLite 86 表 · data/ 文件  │ │  │
│              │                                 │  └──────────────────────────────────┘ │  │
│              │                                 └──────────────▲───────────────────────┘  │
│              │                                                │ HTTP 127.0.0.1:8766      │
│              │                                 ┌──────────────┴───────────────────────┐  │
│              │                                 │ openJiuwen 生态适配桥（xizhao_bridge） │  │
│              │                                 │ · 7 个 Function-Calling 工具          │  │
│              │                                 │ · Leader + 6 角色卷宗六维审查          │  │
│              │                                 │ · agent-core/JiuwenSwarm 注册钩子     │  │
│              │                                 └──────────────────────────────────────┘  │
└──────────────────────────────────────────────────────────────────────────────────────────┘
```

> 边界说明（如实标注）：初赛方案中的华为 AI 眼镜第一视角感知层，因官方 SDK 尚未公开，以闻简手机相机 / `FirstPersonSource` 等价替代；端侧 3DGS 重建、端侧加密队列、跨端步骤同步均已落地；系统同时提供警用无人机/机器狗设备网关（`/device/*`）与智能主动研判、户型图/区域匹配、语义智能层、节点级主动建议与动态现场还原；空间关系三元组与物证 6D 轨迹仍为扩展方向（见第 9 章规划）。

### 2.2 分层说明

| 分层 | 组成 | 关键实现 |
|---|---|---|
| 现场与感知层（闻简） | 会议、现场采集中心、三维重建、闻简 Agent 页 | ArkTS + NAPI；4 组 17 工具；端侧 3DGS 扫描输出 PLY 点云；空间标注；统一全双工语音（Seeduplex，600ms 静音判停、barge-in 打断）；离线加密队列与失败退避（1.5s→15s） |
| 接入层 | 犀照 UI（同一套 `ui/` 资源）+ 宿主桥 | Windows：WebView2 加载 `https://app.local`，`window.chrome.webview.postMessage` 宿主桥；鸿蒙电脑：ArkTS Stage + ArkWeb，`onInterceptRequest` 映射 rawfile，`javaScriptProxy` + NAPI 双向通道，`xz_host_shim.js` 兼容宿主桥并注入 X-Sync-Token；统一语义入口 `xzSemanticAsk` 连接语音 / 文字 / 手势 / 界面指令 |
| 服务层 | 4 个本机回环/局域网 HTTP 服务 | 8765 同步（2 路由：`/ping`、`/recon/sync`）；8766 主 API（134 路由：案件/人员/证据/文书/期限/财物/Agent/KG/审查/户型匹配/语义工具/推送/系统/RBAC/审计/合规）；8767 入库·取证·扫描（19 路由）；8768 语音身份（6 路由）；四端口合计 161 路由 |
| 能力层 | 纯 C 业务模块（静态链接） | 18 Agent + Harness（待办、用量预算、上下文压缩、提案确认、检查点回滚、HMAC、令牌轮换、限流、智能主动研判）；KG 与卷宗六维审查；串并案/假设空间；现场 3D（PCA + ICP、户型图、户型 ↔ 3DGS 区域匹配、WebGL 白模、动态现场还原）；语义智能层（`intent.resolve` 83 条能力目录 + DeepSeek 工具调用 + `agent_ui_commands` 队列 + `/agent/assist/context` 节点级主动建议）；警用无人机/机器狗设备网关；取证插件 APK/EVTX/PCAP/UFDR/移动取证；OCR/入库解析/自动场景/声纹（Windows 内嵌 Python、鸿蒙电脑版原生 C 重写）；合规导出 OFD/PDF-A/时间戳/卷宗包 |
| 数据层 | SQLite（86 张业务表）+ `data/` | `data/xizhao.db`；包含 `scene_floorplans`、`scene_floorplan_matches`、`agent_ui_commands`；证据与采集文件、3D 模型、备份、审计哈希链；鸿蒙电脑版位于应用沙箱 `filesDir/xizhao` |
| 生态适配层 | `ecosystem/integration/openjiuwen/` | `XizhaoClient` + `XizhaoToolkit`（7 工具）+ `run_six_dim_review`（6 角色）+ `register_to_openjiuwen` 钩子；与 Agentic Hub 生态资产（Skill×2 / SwarmSkill / Plugin / Connector / Expert / Expert Team）配套 |

### 2.3 双后端架构（Windows 版 vs 鸿蒙电脑版）

| 维度 | Windows 版 | 鸿蒙电脑版（2in1） |
|---|---|---|
| 界面 | WebView2 加载 `ui/`（`https://app.local`） | ArkTS 壳 + ArkWeb 加载同一套 rawfile `ui/` |
| 宿主桥 | `window.chrome.webview` + `XzHandleCommand` 白名单 | `javaScriptProxy xzNative` + NAPI 双向通道 + 16ms 结果泵 |
| 后端 | C 宿主进程 `XizhaoC.exe`（单进程多线程） | NDK 交叉编译 `libxizhao.so`（arm64-v8a / x86_64），与 Windows 同一套 C 后端源码 |
| 系统能力 | Win32 / Winsock / WinHTTP / BCrypt / DPAPI | POSIX + 兼容层；HTTP/WebSocket 经 `@ohos.net.http` / `@ohos.net.webSocket`；SHA-256/HMAC/PBKDF2 与 DPAPI 等价加密为原生 C |
| 脚本化能力 | 内嵌 Python（OCR / 入库解析 / 取证插件 / 声纹） | 同功能**原生 C 重写**（`xz_ocr` / `xz_ingest` / `xz_scene` / `xz_fx_*` / `xz_voice`），不依赖 Python 运行时 |
| 交付 | 自包含安装包 `犀照Setup-7.0.2-x64.exe` | 犀照 HAP（2in1，约 83MB，`7.0.2_signed`） |

## 3. 多 Agent 协作流程

### 3.1 Agent 分工

- **18 个业务 Agent**：接处警、受立案、情报、画像、勘查、重建、视频、电子数据、审讯、证据、资金、财物、期限、文书、组卷、监督、指挥、培训。
- **编排与治理（Harness）**：提案中心（写操作需人工确认/原子占位）→ 编排 DAG（可取消、熔断）→ 检查点回滚 → 断点续跑 → 用量/预算守护 → 约 2 分钟一次的智能主动研判大脑（案件/证据/期限/提案/KG/质控/设备遥测/闻简活动/在座感知快照指纹去重，无变化不调用大模型；带安静时段、冷却、每小时上限等行动闸门）→ 案件记忆与反思双环（`/agent/reflect`）。
- **卷宗六维审查（Leader + 6 角色）**：

| 角色 | 职责 |
|---|---|
| procedure-reviewer 程序审查专家 | 受立案、强制措施、告知、回避、律师会见等程序节点合法性 |
| evidence-reviewer 证据审查专家 | 证据来源、提取固定、封存送检、告知、链条完整性；非法证据与瑕疵补正方向 |
| deadline-reviewer 期限审查专家 | 传唤/拘留/逮捕/羁押/办案期限节点与超期风险、剩余时间与预警级别 |
| document-reviewer 文书审查专家 | 文书要素完整性、编号连续性、事实一致性与签章送达 |
| consistency-reviewer 一致性审查专家 | 人内/人际/供证矛盾与时空、轨迹冲突，区分真实冲突与表达差异 |
| seven-w-reviewer 七何要素审查专家 | 何时/何地/何人/何事/如何/为何/何果七何要素完备性 |

协作流程：Leader 获取案件总览 → 把六维任务分发给 6 个角色并并行调用犀照 `/agent/chat`（每角色独立 `session_id`，确保视角隔离）→ 汇总 findings（严重度/依据/建议/置信度）→ 输出《卷宗六维审查报告》→ 高优先级项写入 `/agent/todos`（同步到闻简端待办）→ 人工复核确认。

## 4. 上下文与记忆

- **案件记忆**：随案件长期保存的事实/偏好/摘要/反思条目（`/agent/memory` 检索与新增），供 Agent 检索复用，形成“经验沉淀”。
- **反思双环**：执行后自动评估 → 失败复盘（Reflexion）→ 反思结果写回案件记忆；`/agent/reflect` 支持多轮 AI 深度复核并生成反思记录。
- **会话与上下文工程**：`/agent/chat` 按 `case_id` + `session_id` 组织对话；Harness 做上下文压缩与用量预算控制，保证长会话稳定。
- **六维审查角色隔离**：每个角色使用独立 session，避免相互污染；Leader 汇总时仅合并结构化发现。

### 4.1 统一语义智能层与节点级主动建议

- **统一入口 `xzSemanticAsk(text, source)`**：豆包全双工语音、聊天框文字、现场 3D 语音/文字、手势描述同源调用，权限与能力一致。
- **两段路由**：先走结构化指令总线 `intent.resolve`（服务端固定 83 条能力目录：导航 / 设置 / 现场 3D / 户型匹配 / 透明 / 动态还原 / 视角 / 标注 / 会议审讯 / 期限 / 合规 / 知识图谱 / 抓捕 / 装备 / 系统 / 智能体 / 取证 / 导出 / 扫描等；权限校验 + 高危确认 + 本地规则兜底）；未命中再交给 DeepSeek 工具调用。
- **DeepSeek 工具集**：业务 CRUD（案件/证据/人员/财物/文书/会议/期限、`delete_utterance`）、知识图谱（`kg_add_fact` / `kg_rebuild` / `kg_resolve_conflict`）、通用后端动作 `data_action`（`capture.*` / `presence.*` / `push.*` / `wenjian.*` / `forensics.*` / `compliance.*` / `system.*` / `agent.*`）、界面操控 `ui_scene_action`、设置读写 `get_settings` / `set_setting`、户型与匹配读写、标注增改删、`reenact_play` 等。**写操作继续走“提案 + 人工确认”**，只读与界面工具直接生效。
- **界面指令队列 `agent_ui_commands`**：`ui_scene_action` 写队列，前端轮询 `GET /agent/ui/pending` 执行并 `POST /agent/ui/ack` 回执（`pending → delivered → done/failed`）。
- **节点级主动建议**：`POST /agent/assist/context` 在打开现场 3D、打开/保存户型、自动对齐、保存匹配/标注等节点上报界面状态快照，后端返回“规则兜底 + DeepSeek 增强”的下一步建议，顶部建议条展示并可点击播报。
- **动态现场还原**：按推演脚本 `{duration, actors:[{name,color,path:[[x,z],...],t0,t1}], events:[{t,type,pos:[x,z],label}]}` 回放嫌疑人轨迹与 `collision` / `strike` / `blood` / `drop` / `trace` 事件（0~1 场景归一化坐标）；支持播放/暂停、时间轴拖动、清除，可保存为案件标注（`scene_annotations`，`kind=other`、`label=动态还原`）并再次载入。

## 5. 多模态设计

| 模态 | 采集 | 处理 |
|---|---|---|
| 文本/卷宗 | 闻简文档连拍（多页合并 PDF）、文件入库、PDF/DOCX/PPTX/XLSX | OCR 逐页识别、入库解析、自动场景、`/ingest/*` |
| 图像/空间 | 闻简现场照相（组照引导 + 水印 + 质量分析）、物证微距、多角度照片、端侧 3DGS 扫描 | 桌面端多角度拼接、3DGS/点云重建查看、现场 3D 场景（PCA + ICP 协同扫描 + 空间标注）；户型图（底图压缩入库 / 两点标定 / DXF 与自动制图导入）、WebGL 白模叠加 3DGS、PCA + 占据栅格贴合度的户型区域匹配、动态现场还原 |
| 音频/语音 | 闻简会议录音、环境声（30s WAV）、执法记录仪（60s 分段）、语音/手势指令 | 豆包流式转写、纪要生成、声纹分析（MFCC/聚类/比对）、语音身份 8768 服务；全双工 Seeduplex 3.0（600ms 判停、barge-in）经 `xzSemanticAsk` 与文字/界面同源 |
| 语义/界面 | 语音、聊天文字、现场 3D 输入、手势描述、界面状态快照 | 83 条能力目录 `intent.resolve` → DeepSeek 工具调用；写操作提案确认；`agent_ui_commands` 队列驱动界面；`/agent/assist/context` 节点级主动建议 |
| 视频 | 闻简视频采集（≤200MB）、执法记录仪分段 | 归档入库、会议/审讯回放、关键帧引用 |
| 结构化数据 | 案件/人员/证据/文书/期限/财物/审计/KG/户型匹配/界面指令表 | SQLite 86 表 + 知识图谱 + 冲突账本 |
| 电子数据 | 取证文件（APK / EVTX / PCAP / UFDR / 移动备份） | 5 类取证插件解析为 NDJSON 事件流 + 证据入库 |

## 6. 接口设计

- 传输：本机回环 / 局域网 HTTP（JSON），统一头 `X-Sync-Token`（宿主与闻简）、`X-Auth-Token` / `Authorization: Bearer`（登录会话）、可选 `X-Xz-Timestamp` + `X-Xz-Signature`（HMAC 签名）。
- CORS：统一附加，允许 `Content-Type, X-Sync-Token, X-Auth-Token, X-Xz-Timestamp, X-Xz-Signature`。
- 限流：错误令牌连续 5 次触发 429 + `Retry-After`，正确令牌保存后立即恢复；闻简轮询失败自动退避（1.5s→15s）。
- 核心接口（节选）：

| 端口 | 方法与路径 | 用途 |
|---|---|---|
| 8766 | `GET /ping` | 连通性探测（免令牌，限流期间仍 200） |
| 8766 | `POST /auth/login` | 登录，返回会话令牌与角色（admin/operator/viewer） |
| 8766 | `GET /cases`、`GET /case/overview` | 案件列表、案件总览 |
| 8766 | `POST /agent/chat` | 智能助手对话 `{message, case_id, session_id, channel}` |
| 8766 | `POST /agent/run`、`POST /agent/run/cancel`、`POST /agent/run/resume` | 运行/取消/断点续跑业务 Agent |
| 8766 | `GET/POST /agent/todos` | 办案待办（同步闻简端） |
| 8766 | `POST /agent/reflect`、`GET /agent/reflections` | 反思复核与历史 |
| 8766 | `POST /agent/assist/context` | 节点级主动建议（规则兜底 + DeepSeek 增强） |
| 8766 | `POST /agent/ui/emit`、`GET /agent/ui/pending`、`POST /agent/ui/ack` | 语义界面指令队列（`pending → delivered → done/failed`） |
| 8766 | `/scene/floorplan`、`/scene/floorplans`、`/scene/floorplan/get`、`/scene/floorplan/delete` | 现场 3D 户型图读写 |
| 8766 | `/scene/match`、`/scene/matches` | 户型 ↔ 3DGS 区域匹配保存/查询 |
| 8766 | `GET /agent/usage`、`GET/POST /agent/budgets` | 用量与预算 |
| 8766 | `GET/POST /agent/memory` | 案件记忆 |
| 8766 | `GET/POST /wenjian/steps` | 闻简步骤上报与查询 |
| 8766 | `GET /agent/events?since=N` | 增量事件拉取（闻简每 1 秒轮询） |
| 8766 | `GET /system/info`、`GET /system/health` | 版本/路径/健康检查 |
| 8767 | `/ingest/*`、`/forensics/*`、`/scan/*`、`/media` | 入库、取证插件、扫描、媒体文件 |
| 8768 | 语音分析 / 声纹档案 / 身份假设 | 声纹特征与比对 |
| 8765 | `/ping`、`/recon/sync` | 3D 重建任务同步 |

完整 161 条路由见交付开发文档《08_API接口手册》（8766 主 API 134 条，四端口 8765–8768 合计 161 条）。

## 7. 项目结构

| 工程 | 路径（开发机） | 技术栈 | 关键入口 |
|---|---|---|---|
| 犀照 Windows 版（含全部后端 C 源） | `E:\yixiang\c_app` | C（MSVC `/MT`）+ SQLite 合并源码 + WebView2（`webui.cpp`）+ 内嵌/裁剪 Python | `main.c`（Win32 宿主 + 4 服务启动）、`ui/index.html` + `ui/app.js`、`xizhao_actions.c` |
| 犀照鸿蒙电脑版（2in1） | `E:\yixiang\xizhao_hm` | ArkTS Stage + ArkWeb + NDK 原生 `libxizhao.so`（43 个同源 C 文件 + compat 层 + ohos 原生能力） | `entry/src/main/ets/pages/Index.ets`、`cpp/napi_init.cpp`、`cpp/hm_main.c`、`cpp/CMakeLists.txt` |
| 闻简（HarmonyOS 手机） | `E:\yixiang\entry` | HarmonyOS ArkTS + NAPI | `entry/src/main/ets/entryability/EntryAbility.ets`、`pages/Index.ets` |
| openJiuwen 适配桥 | `ecosystem/integration/openjiuwen/` | Python 3.9+ 标准库 | `xizhao_bridge.py`、`tools_schema.json` |
| 生态资产（Agentic Hub 格式） | `ecosystem/contributions/` | SKILL.md / SwarmSkill / plugin.yaml + manifest.json + 纯 Python 工具 | 见 `ecosystem/ecosystem_report.md` |

## 8. openJiuwen 框架的使用位置

| 位置 | 使用方式 |
|---|---|
| 任务编排（Leader + Teammates） | `xizhao_bridge.py::run_six_dim_review` 以 openJiuwen/JiuwenSwarm 的多角色协作模式编排卷宗六维审查：Leader 汇总、6 个 Teammate 分工调用犀照 `/agent/chat`；角色与提示词定义与 Agentic Hub SwarmSkill `dossier-six-dim-review` 保持一致 |
| 工具接入（agent-core Function Calling） | `tools_schema.json` 定义 7 个工具（`xizhao_list_cases` / `xizhao_case_overview` / `xizhao_agent_chat` / `xizhao_agent_run` / `xizhao_reflect` / `xizhao_add_todo` / `xizhao_usage`）；`XizhaoToolkit.call()` 为执行器；`register_to_openjiuwen(agent)` 在存在 `register_tool/add_tool` 的 Agent 对象上批量注册 |
| 生态资产复用 | 六维审查 SwarmSkill、法定期限计算 Skill、哈希链审计 Skill、数字取证工具包 Plugin 均可在 WorkSwarm / agent-core 中直接复用，也可被其他项目独立调用 |
| 反馈闭环 | 六维审查发现通过 `xizhao_add_todo` 写入犀照办案待办（`/agent/todos`），同步到闻简端，由办案人员人工确认与处置，形成“生态调用 → 业务闭环 → 人工复核”的完整链路 |

> **真实运行验证（2026-12-20）**：已用 openJiuwen 官方 SDK `openjiuwen==0.1.23` 的 `ReActAgent` + `LocalFunction/ToolCard` + `Runner.run_agent` 真实注册并运行 7 个犀照工具与 `xizhao_six_dim_review`（`ecosystem/integration/openjiuwen/openjiuwen_xizhao_demo.py`）：案件总览 ReAct 2 轮 2.3s（自动并发调用 `xizhao_list_cases`、`xizhao_case_overview`）；卷宗六维审查 ReAct 3 轮 100.5s（调用六维工具 → 自动复核总览 → 汇总 6 条高风险发现）。日志与输出见 `ecosystem/integration/openjiuwen/evidence/`，说明见 `ecosystem/ecosystem_report.md` 1.4 节。
> **JiuwenSwarm（WorkSwarm 0.2.10，官方代码仓 github.com/openJiuwen-ai/jiuwenswarm）集群模式真实运行（2026-12-20）**：`jiuwenswarm-start all` 启动 AgentServer 18092 / WebChannel 19000 / Gateway 19001 / Web UI 5173，`config.yaml` 以 stdio MCP 挂载 `xizhao-case-api`（`connector_mcp.py`）连真实犀照 8766；Web UI 集群模式（deepseek-chat）由 TeamLeader 自动组建 7 名成员（数据读取 + 五维审查 + 汇总）并拆 7 个任务，**7/7 完成、进度 100%（约 8 分钟）**，日志 234 次工具执行、其中真实 MCP `xizhao-case-api` 调用 19 次，产出 7 份 Markdown，最终《卷宗六维审查报告-A2026-00001.md》67.4 KB / 534 行。证据：`ecosystem/integration/openjiuwen/evidence/jiuwenswarm_*`。
