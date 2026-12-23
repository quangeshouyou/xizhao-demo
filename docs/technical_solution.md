# 核心技术方案

> 适用版本：犀照 v7.0.2（Windows + 鸿蒙电脑 2in1 双后端）× 闻简 v1.0.2（HarmonyOS）× openJiuwen 适配桥

## 1. 方案概述

「犀照」是一套**本地优先、双后端同源、多 Agent 协作**的刑侦全流程 AI 办案中枢。方案围绕初赛创意「一次采集，三级增强」落地为可运行的真实系统：

1. **一级 · 现场采集与端侧重建**：闻简（HarmonyOS 手机）完成会议转写、4 组 17 个现场采集工具、端侧 3DGS 三维重建与空间标注；离线加密队列保证断网可用。
2. **二级 · 双后端汇聚**：犀照提供 **Windows 版 + 鸿蒙电脑（2in1）版** 双后端（同一套 C 后端源码、同一套前端 UI、同端口 8765–8768、同 API 与令牌），汇聚案件、证据、文书、图谱与现场 3D 场景。
3. **三级 · 多 Agent 深度推理**：18 个业务 Agent 蜂群 + 编排器（DAG/提案确认/检查点回滚/用量预算）+ 知识图谱 + 卷宗六维审查；通过 openJiuwen 生态适配桥把能力以标准工具与 SwarmSkill 形态接入 agent-core / JiuwenSwarm 编排。
4. **空间与语义智能**：现场 3D 户型图与 3D 白模、户型 ↔ 3DGS 区域匹配、统一语义智能层（83 条能力目录 + DeepSeek 工具调用）、节点级主动建议、动态现场还原（含卷宗 → 3D 现场 AI 自动还原与假设分支）、空间证据链双向锚定、卷宗 AI 智能补正闭环与记录级全量语义工具；同时具备全双工语音、智能主动研判大脑与警用无人机/机器狗设备网关。

系统全部业务在终端本地完成（SQLite 86 张业务表 + `data/` 目录，四端口 161 条 API 路由），AI 能力通过可配置的大模型 API（DeepSeek 文字模型、豆包语音）提供，密钥本机加密保存。

## 2. 核心模块与关键技术实现

### 2.1 闻简（HarmonyOS 手机端）

- **实时会议与纪要**：豆包流式 ASR 实时转写字幕；一键生成纪要与思维图；导出 Word / PPT / PDF / Markdown；**14 条审讯质控规则**实时提示程序瑕疵与讯问风险；「AI 深度复核」调用犀照 `/agent/reflect` 生成复核记录与反思记忆。连接配置收敛到「设置 → 同步与令牌（犀照连接）」一处，8765/8767/8768 端口按主机自动推导。
- **现场采集中心（4 组 17 工具）**：影像与三维（三维扫描、现场照相、视频采集、多角度照片、物证微距）；识别与文档（文档连拍合并 PDF、证件/车牌/文书识别、条形码/证物标签）；笔录与测量（手绘草图、标尺测量、证据交接、辨认列队、任务卡）；录音与辅助（环境声 30s WAV、执法记录仪 60s 分段、现场检查表、环境信息 GPS/朝向）。
- **端侧 3DGS 重建**：手机端侧完成高斯泼溅重建（PLY 点云），不依赖云端；支持三维重建页旋转/缩放查看与现场空间标注。
- **同步与连接**：`设置 → 同步与令牌（犀照 Agent）` + `更多 → 闻简 → 直连配置`（Agent `:8766`、入库 `:8767`）；步骤防抖上报 `/wenjian/steps`，事件每 1 秒增量拉取 `/agent/events?since=N`，失败自动退避 1.5s→15s；令牌错误 401、限流 429 按 `Retry-After` 处理。
- **离线加密队列**：断网时采集件与步骤进入加密队列，恢复网络后按序回传。

### 2.2 犀照双后端（Windows 版 + 鸿蒙电脑版）

- **统一后端源码**：Windows 版为 C 宿主进程 `XizhaoC.exe`（单进程多线程）；鸿蒙电脑版用 OHOS NDK 将同一套 43 个 C 后端源文件（含 `xizhao_actions.c` 宿主命令层）交叉编译为 `libxizhao.so`（arm64-v8a / x86_64），`hm_main.c` 依次打开数据库、初始化 AI、恢复未完成提案并拉起 8765–8768 四个服务。
- **统一前端资源**：Windows 用 WebView2 加载 `ui/`（`https://app.local`）；鸿蒙电脑版由 ArkTS Stage 壳 + ArkWeb 的 `onInterceptRequest` 映射 `rawfile/ui` 到同一虚拟域名；`xz_host_shim.js` 在文档开始时注入 `window.chrome.webview` 兼容垫片并自动附加 `X-Sync-Token`；宿主桥由 `javaScriptProxy xzNative` + NAPI 双向通道 + 16ms 结果泵实现。界面提供浅色分组设置页、本地人脸检测/在座感知、全屏/Dock 避让与 3D 数字人；`ui/scene3d.js` 提供户型图/区域匹配面板，`ui/command_bus.js` 提供语义入口 `xzSemanticAsk`。
- **界面与交互模块**：
  - `scene3d.js`：户型图面板（图纸编辑 / 区域匹配两个页签）、原生 WebGL 1.0 墙体/地板白模、户型 ↔ 3DGS 俯视叠加匹配、动态现场还原播放器；
  - `command_bus.js`：统一语义入口 `xzSemanticAsk(text, source)`、`agent_ui_commands` 队列轮询与回执、节点级主动建议触发；
  - `voice.js` / `app.js` / `index.html`：豆包全双工语音、聊天框、现场 3D 与手势同源接入语义层；顶栏智能建议条呈现。
- **Win32 → OHOS 兼容层**：`compat/` 提供 pthread 版临界区/线程/事件、宽字符 UTF-8↔UTF-32、`_snwprintf` 格式化、文件 API、`GetAdaptersAddresses` 等；`win_crypto.c` 原生 C 实现 SHA-256 / HMAC / PBKDF2 / Base64 与 DPAPI 等价加密；`http_bridge.c` 将 WinHTTP / WebSocket 调用转为 ArkTS 侧 `@ohos.net.http` / `@ohos.net.webSocket` 任务并回填结果；`web_bridge.c` 将页面导航/脚本执行映射到 ArkWeb。
- **脚本能力原生 C 重写（鸿蒙电脑版，不依赖 Python）**：
  - OCR 逐页识别（`xz_ocr`：版面分析/表格/多引擎回退/GB18030/内置 PDF 解码与图像预处理）
  - 入库解析（`xz_ingest`）与自动场景（`xz_scene`）
  - 5 类取证插件（`xz_fx_dispatch` → `apk` / `evtx` / `pcap` / `ufdr` / `mobile`）
  - 声纹分析（`xz_voice`：WAV 读取/重采样/FFT/MFCC/层次聚类/轮廓系数）
  - 基础库：`xz_zlib`（DEFLATE）、`xz_zip`、`xz_xml`、`xz_image`、`xz_pdf`、`xz_gb18030`
  - 一致性验证：取证插件统一测试 68 PASS / 0 FAIL、60/60 NDJSON 与 Python 实现字节级一致；OCR/入库/自动场景 JSON 输出一致；声纹 embedding 与相似度零差异或浮点误差内。

### 2.3 办案业务内核

- **案件全景工作区**：案件/人员/证据/文书/期限/财物；时间线、知识图谱、三维现场重建、闻简动态、Agent 任务清单、Agent 用量、案件记忆、AI 复核记录、移动采集、卷宗工作台、卷宗六维审查、假设空间、AI 结论引用校验、合规导出。
- **知识图谱**：节点/关系/事实/冲突账本（`kg_nodes/kg_edges/kg_facts/kg_conflicts`），支持提交/裁决/冲突管理；事实与证据编号可回溯。
- **卷宗六维审查**：程序、证据、期限、文书、一致性、七何要素；输出评分、瑕疵与补正建议、引用来源；支持竞争假设与反证分析。 2026-12-21 起支持 **AI 智能补正闭环**：`case.review.correct.plan` 一键生成可编辑的补正文书草稿 / 补采清单 / 待办（AI 润色 + 模板降级），`confirm` 在事务内经人工确认写入 `documents`（DRAFT）/ `agent_todos` 并写审计与案件时间线，`verify` 自动重新审查并对比前后评分及已解决 / 仍存在 / 新增问题（`review_corrections` 表持久化闭环记录）。
- **串并案**：时空/资金/关系/ MO 特征多维度关联，输出串并建议与关联案件图谱；线索进入证据链前必须人工核实。
- **现场 3D 场景**：协同扫描（多设备点云 PCA 主轴估计 + ICP 配准）、空间标注、自动制图、手势/语音控制、环境还原；提供户型图（底图压缩入库、两点标定、画墙 / 矩形房间、DXF 与自动制图导入）、WebGL 白模叠加 3DGS（墙体/地板透明度、聚焦房间）、户型 ↔ 3DGS 区域匹配（PCA 主轴 + 四向 90° + ±40° 细搜 + 占据栅格贴合度；手动微调；房间面积 / 覆盖率 / 标注与照片归属；入库重载）与动态现场还原（轨迹 + `collision`/`strike`/`blood`/`drop`/`trace` 事件，可保存为案件标注）。
- **语义智能层**：统一入口 `xzSemanticAsk`；先走 `intent.resolve` 83 条固定能力目录（权限校验 + 高危确认 + 本地规则兜底），未命中交 DeepSeek 工具调用；工具覆盖案件/证据/人员/财物/文书/会议/期限的查改删（含 `delete_utterance`）、知识图谱 `kg_*`、通用后端动作 `data_action`、界面操控 `ui_scene_action`、设置 `get_settings`/`set_setting`、户型与匹配读写、标注增改删、`reenact_play` 等；写操作仍走提案 + 人工确认，界面/只读直接生效；`ui_scene_action` 经 `agent_ui_commands` 队列由前端轮询执行并回执。
- **节点级主动建议**：`POST /agent/assist/context` 接收打开现场 3D、打开/保存户型、自动对齐、保存匹配/标注等节点的界面状态快照，返回规则兜底 + DeepSeek 增强的下一步建议；顶部建议条展示并可点击播报。
- **警用装备网关**：`/device/*` 支持警用无人机/机器狗注册、遥测（在线/电量/GPS/高度/速度/相机）、指令队列与回执、警用装备面板及语音语义控制；现场三维语音标注证物/痕迹。
- **电子取证与识别**：5 类取证插件（APK/EVTX/PCAP/UFDR/移动取证）解析，OCR 逐页识别、入库解析、自动场景、声纹分析。
- **合规导出**：OFD / PDF-A、可信时间戳、双摘要（SHA-256 / SM3）哈希清单、卷宗包、推理链 PDF/OFD。
- **安全治理**：RBAC 三角色（admin / operator / viewer）、X-Sync-Token / X-Auth-Token、HMAC 请求签名、令牌轮换、失败限流（5 次→429）、审计哈希链（追加写 + 链式 SHA-256，`/system` 一键校验与修复）；AI 治理三原则（只做辅助、写操作不静默、不越界出具鉴定/情绪结论）。

### 2.4 现场 3D 户型图、区域匹配与动态还原

- **户型图编辑**：上传户型图底图（最长边 1400px，压缩为 JPEG dataURL 随户型 JSON 入库）；两点标定比例尺，换算并显示米/像素；画墙（默认墙厚 0.24 m、墙高 2.8 m）、画矩形房间、拖动/改名/删除；DXF 导入支持 `LINE` / `LWPOLYLINE` / `POLYLINE`（含 `VERTEX`）并按所选单位换算为米；可从自动制图平面图导入封闭房间（依赖模型已标定比例）。
- **原生 WebGL 白模**：不依赖 three.js，以 WebGL 1.0 绘制墙体盒体与房间地板三角面，按匹配变换叠加到 3DGS 扫描；墙体 / 地板透明度滑杆（默认约 62% / 26%，下限 3%）；「聚焦房间」隐藏其余房间地板。
- **户型 ↔ 3DGS 区域匹配**：扫描点云采样估计平面质心与主轴（2×2 协方差 PCA）→ 四向 90° 评分择优 → 最优朝向 ±40°（步长 5°）细搜 → 扫描点占据栅格与墙线贴合度评分；支持俯视叠加下拖拽、滚轮、滑杆手动微调与重置；逐房间显示面积、扫描点覆盖率、自动归属标注（标注坐标落入多边形）及案件照片勾选归属；按 `case_id + floorplan_id + model_id` 存入 `scene_floorplan_matches`，可重新载入。
- **动态现场还原**：推演脚本 `{duration, actors:[{name,color,path:[[x,z],...],t0,t1}], events:[{t,type,pos:[x,z],label}]}`，坐标采用 0~1 场景归一化坐标；事件类型 `collision` / `strike` / `blood` / `drop` / `trace`；支持播放/暂停、时间轴拖动、清除；可保存为案件标注（`kind=other`、`label=动态还原`）并再次载入；可由 `reenact_play` 工具触发。

- **卷宗 → 3D 现场 AI 自动还原（2026-12-21）**：动作 `scene.reenact.generate`（`data_cmds.inc` → `xz_innov_reenact.c`）读取 `cases` / `evidence` / `documents` / `utterances` / `meetings` / 现场标注坐标（`scene_annotations`，过滤未落位行）/ `scene_models` 尺寸，经 `AiChatSimpleRole("extract", …)` 生成紧凑 JSON 推演脚本：`duration` 8~20s、actors≤4（每人 path≤5 点）、events≤8，坐标严格 0~1 并优先使用现场标注 `[x,z]`；支持 `mode=generate|refine|branch`（对话式改脚本 / 假设分支 `branch:{name,hypothesis}`），输出 `summary` 与 `provenance` 逐条证据溯源；未配置 DeepSeek 或解析失败时确定性降级为本地规则推演。前端 `ui/innov_reenact.js` 在动态还原面板注入「AI 自动还原 / 对话改脚本 / 假设分支」、分支信息条与可点击事件时间轴（点击跳转 `#s3DynTime`）。
- **空间证据链双向锚定（2026-12-21）**：动作 `evidence.context`、`scene.anchor.recommend`、`scene.anchor.save`、`scene.anchor.evidence_list`（`xz_innov_anchor.c`）把卷宗 `evidence` 与 `scene_annotations`（`evidence_id` + 0~1 归一化坐标 + metadata）双向绑定：优先复用/更新 `auto_scene` 未落位行，事务内写入 `scene_annotations` 与 `case_events`，并写审计 `SCENE_ANCHOR_SAVE`；`scene.anchor.recommend` 基于同案标注/关键词规则并可由 DeepSeek 推荐最多 3 个候选坐标（含置信度与理由，失败自动降级）。前端 `ui/innov_anchor.js` 在卷宗证据详情注入「空间证据链」卡片、在现场 3D 注入悬浮面板：点证据 → 镜头飞抵并脉动高亮，点 3D 锚点或证据卡 → 展示物证信息 / 照片数量 / 关联文书 / 时间线，并支持「点选画面落位」直接取样模型表面坐标。

### 2.5 统一语义智能层、主动建议与全量语义工具

- **统一入口 `xzSemanticAsk(text, source)`**：豆包全双工语音、聊天框文字、现场 3D 语音/文字、手势描述同源调用；权限与能力一致。
- **两段路由**：先走结构化指令总线 `intent.resolve`（`intent.c` 的 `g_cmds` 固定 83 条能力目录，覆盖导航 / 系统设置 / 现场 3D / 户型匹配 / 透明 / 动态还原 / 视角 / 标注 / 会议审讯 / 期限 / 合规 / 知识图谱 / 抓捕 / 装备 / 系统 / 智能体 / 取证 / 导出 / 扫描等）；输出经白名单与参数类型校验（支持 `object` / `array`），并叠加权限校验、高危确认与离线规则兜底；未命中再交由 DeepSeek 工具调用（带全部工具与实时界面上下文 `__xzUiContext`）。
- **记录级全量语义工具**：`update_*` / `delete_*` 覆盖案件、证据、人员、财物、文书、会议、期限；`delete_utterance`；知识图谱 `kg_add_fact` / `kg_rebuild` / `kg_resolve_conflict`；通用 `data_action(action, args)` 按前缀分发 `capture.*` / `presence.*` / `push.*` / `wenjian.*` / `forensics.*` / `compliance.*` / `system.*` / `agent.*`；设置读写 `get_settings` / `set_setting`；户型与匹配读写、标注增改删、`reenact_play`。
- **安全边界**：新建 / 更新 / 删除 / 状态流转等写操作先生成待确认提案，用户确认后经 `list_proposals` / `confirm_proposal` 执行；只读与界面类工具直接生效。
- **界面指令队列**：`ui_scene_action` → `agent_ui_commands`（`pending → delivered → done/failed`），前端轮询 `GET /agent/ui/pending` 执行并 `POST /agent/ui/ack` 回执；覆盖打开/保存户型、自动对齐、区域匹配、透明度、聚焦房间、视角、标注、动态还原播放/暂停/清除/载入等。
- **节点级主动建议**：`POST /agent/assist/context` 基于界面状态快照先给规则兜底建议（例如“有 3D 模型但无户型图 → 上传图纸并标定比例”“已有墙体但无房间 → 画矩形房间并命名”“已自动对齐但未保存 → 检查后保存匹配”），再由 DeepSeek 增强；模型不可用时返回规则文本，顶部建议条可点击播报。
- **健壮性**：`ai.c` 的 `Utf8CleanDup` / UTF-8 清洗在构造请求前修复对话历史与外部输入中的非法 UTF-8，避免 DeepSeek 整包被拒；`intent.c` 的 `ParamTypeOk` 支持 `object` 与 `array`。

### 2.6 openJiuwen 生态适配桥（`xizhao_bridge.py`）

- **XizhaoClient**：标准库 `urllib` HTTP 客户端，封装 `/ping`、`/auth/login`、`/cases`、`/case/overview`、`/agent/chat`、`/agent/run`、`/agent/reflect`、`/agent/todos`、`/agent/usage`，自动注入 `X-Sync-Token` / `X-Auth-Token`。
- **XizhaoToolkit**：7 个 Function-Calling 工具（JSON Schema 见 `tools_schema.json`），`call(name, arguments)` 统一调度。
- **run_six_dim_review**：Leader + 6 角色 Teammates 协作流程，逐角色构造“职责 + 只输出结构化发现 + 不得虚构材料/法条 + 材料不足要说明”的提示词，调用 `/agent/chat`（独立 session），Leader 汇总为 Markdown 报告；可选 `--write-todos` 把发现写入办案待办。
- **register_to_openjiuwen(agent)**：对提供 `register_tool` / `add_tool` 的 openJiuwen Agent 对象批量注册工具；未安装 SDK 时安全返回 False。
- **自测**：内置 ThreadingHTTPServer mock 犀照服务，`--self-test` 11 项检查全部通过（ping/登录/列表/总览/工具调用与令牌头/待办/6 角色/报告/钩子）。

### 2.7 本地演示数据与示例案件

内置演示案件 A2026-00001「威海港口仓库盗窃案」（示例数据，脱敏/模拟）、A2026-00002「端到端演练案件 2026」、A2026-00003「审查验证案件 2026」，用于快速体验全流程。

## 3. Agent 任务执行及协作机制

### 3.1 执行流程

```
用户输入（闻简语音/文字 或 犀照工作台/Agent 入口）
   │
   ▼
智能助手 / 编排器：意图识别 → 生成执行计划（DAG 任务图）
   │  写操作先进入「提案中心」，人工确认后原子占位
   ▼
Agent 执行：调用工具（本地业务接口 / 知识图谱 / 检索 / 模型）
   │  每步记录：任务状态、用量 token、检查点（可回滚）
   ▼
结果校验：AI 结论引用校验（引用须可回溯）+ 护栏规则（禁止越界结论）
   │
   ▼
输出与沉淀：结构化结果返回界面；失败进入反思双环；可用经验写入案件记忆
   │
   ▼
人工复核与处置：办案待办（同步闻简端）→ 办案人员确认 → 进入卷宗/文书
```

- **提案确认与回滚**：所有写操作（新建、修改、删除、状态流转）生成提案，人工确认前不落库；检查点支持回滚；DAG 支持取消与熔断；断点续跑（`/agent/run/resume`）。
- **智能主动研判**：约 2 分钟一次按态势快照（案件/证据/期限/提案/KG/质控/设备遥测/闻简活动/桌面在座感知）由 DeepSeek 自主决策（安静/提醒/推送闻简/触发编排/只读设备动作），带安静时段、免打扰、去重、冷却与每小时上限等硬闸门；无变化时不调用大模型。另有节点级主动建议（`/agent/assist/context`），在现场 3D / 户型 / 对齐 / 匹配 / 标注节点给出下一步提示。
- **用量预算**：`/agent/usage`、`/agent/budgets` 统计调用次数、成功失败、tokens 与预算状态。
- **案件记忆**：`/agent/memory` 长期保存事实/偏好/摘要/反思，供检索复用。

### 3.2 协作机制

- **多 Agent 蜂群**：18 个业务 Agent 共享案件上下文与知识图谱，通过编排器 DAG 分工，跨 Agent 以 JSON 结构交接；写操作经由提案中心统一人工确认。
- **openJiuwen 多角色协作**：六维审查 `run_six_dim_review` 采用 Leader + Teammates 模式：
  - Leader：读取 `case_overview`，按六维角色分派任务，汇总并生成报告与待办；
  - Teammates：6 个独立角色（procedure / evidence / deadline / document / consistency / seven-w），每个角色独立会话，仅输出结构化审查发现；
  - 汇总规则：按维度归类、标注严重度（高/中/低）与置信度、去重，报告末尾固定附“人工复核与处置建议”与免责声明。
- **与初赛“WorkSwarm Leader + Teammates 集群”的对应**：该流程与初赛规划的多角色编排一致，并配套发布 Agentic Hub SwarmSkill `dossier-six-dim-review` 以便社区复用。

## 4. 多模态交互实现

| 能力 | 实现 |
|---|---|
| 语音实时转写/字幕 | 闻简端豆包流式 ASR（WebSocket），实时字幕上屏、可回溯原话 |
| 语音语义指令 | 豆包 Seeduplex 3.0 全双工（600ms 判停、barge-in 打断）；语音、文字、现场 3D 与手势统一经 `xzSemanticAsk` 调用 83 条能力目录，未命中交 DeepSeek 工具调用；语音与文字共享同一套工具与权限 |
| 手势 / 摄像头主动能力 | 闻简手势控制与摄像头主动感知（现场页）；本地人脸检测与在座感知 |
| 现场照相与组照引导 | 方位照 → 概貌照 → 中心照 → 细目照 引导；水印 + 质量分析；EXIF/GPS 默认剥离（隐私） |
| 端侧 3DGS / 现场 3D | 闻简端侧 3DGS 扫描；犀照 3DGS/点云场景、协同扫描 PCA + ICP、空间标注；户型图 / WebGL 白模叠加 / 户型 ↔ 3DGS 区域匹配 / 动态现场还原 |
| 文档与图像识别 | OCR 逐页、表格、证件/车牌/文书识别、条形码/证物标签、手绘草图、标尺测量；视觉/人脸分析统一复用 DeepSeek 配置 |
| 声纹分析 | 8768 语音身份服务：声纹特征提取（MFCC）、聚类、比对报告 |
| 电子数据解析 | APK / EVTX / PCAP / UFDR / 移动取证 5 类插件 NDJSON 事件流 |

## 5. 个性化与会话管理

- **角色与权限个性化**：admin / operator / viewer 三类角色控制可见与可写范围（越权 403 并写审计）。
- **会话管理**：`/agent/chat` 以 `case_id` + `session_id` 组织上下文；`chat_messages` 持久化；智能助手根据当前案件与角色给出差异化回答。
- **用户偏好与历史**：案件记忆（事实/偏好/摘要/反思）跨会话保留；智能助手历史消息区可回溯；反思历史 `/agent/reflections` 可查看多轮复核。
- **个性化输出**：文书模板按文书类型与辖区格式匹配；期限规则按强制措施类型配置；权限策略可按案件类型（未成年人/敏感案件）单独配置。

## 6. openJiuwen 框架及生态能力使用说明

- **agent-core / Function Calling**：`tools_schema.json` 提供 7 个工具的标准 JSON Schema（名称、描述、参数），任何兼容 openJiuwen agent-core 工具注册机制的 Agent 都可以直接加载；`XizhaoToolkit.call` 作为执行器；`register_to_openjiuwen` 提供注册适配。
- **JiuwenSwarm / WorkSwarm 多角色编排**：`run_six_dim_review` 实现 Leader–Teammates 协作（6 角色），并已用 **workswarm 0.2.10（JiuwenSwarm 官方运行时，官方代码仓 github.com/openJiuwen-ai/jiuwenswarm）集群模式**真实运行（TeamLeader + 7 Teammates、7 任务看板 7/7 完成、真实 MCP `xizhao-case-api` 调用 19 次、产出《卷宗六维审查报告》67.4 KB）；角色定义与 SwarmSkill `dossier-six-dim-review` 一致，便于在社区复现与复用。
- **Agentic Hub 生态资产**：覆盖官方 6 类——Skill `legal-deadline-cn`、Skill `hash-chain-audit`、SwarmSkill `dossier-six-dim-review`、Plugin `digital-forensics-kit`、Connector `xizhao-case-api`、Expert `legal-case-reviewer`、Expert Team `case-six-dim-team`（详见 `ecosystem/ecosystem_report.md`）。
- **真实运行验证（openjiuwen 0.1.23，2026-12-20）**：`openjiuwen_xizhao_demo.py` 使用官方 `ReActAgent` + `LocalFunction/ToolCard` + `Runner.run_agent`，把 7 个工具 + `xizhao_six_dim_review` 注册进 openJiuwen agent-core 运行时并连真实犀照 8766 后端运行：案件总览 2.3s（ReAct 2 轮，并发调用 `xizhao_list_cases` + `xizhao_case_overview`）；卷宗六维审查 100.5s（ReAct 3 轮：六维工具 → 自动调 `xizhao_case_overview` 复核 → 汇总 6 条高风险发现）。证据：`ecosystem/integration/openjiuwen/evidence/`（`run_*.log`、`*_result.txt`、`openjiuwen_*.png`、`swarm_review_A2026-00001.md`）。
- **场景边界与降级**：未安装 openjiuwen 运行环境时，适配桥可独立运行（自测使用 mock 服务），也可与任意支持 Function Calling 的模型编排器配合；所有 AI 输出仍受犀照护栏与人工复核约束。

## 7. 关键创新点与技术特色

1. **设备互联全链路（一次采集，三级增强）**：闻简（手机）→ 端侧 3DGS → 犀照双后端 → Agent 蜂群；步骤/采集/模型/待办跨端实时同步，断网可用。
2. **双后端同源同构**：Windows 与鸿蒙电脑版共用同一套 C 后端源码与同一套前端资源；鸿蒙电脑版把原本依赖 Python 的 OCR/入库解析/5 类取证插件/声纹分析全部原生 C 重写，无 Python 运行时依赖。
3. **多 Agent 协作与 Harness 治理**：18 Agent + 提案确认 + 检查点回滚 + 反思双环 + 护栏 + 智能主动研判 + 用量预算，写操作可回退、可审计。
4. **卷宗六维审查多角色协作**：把办案程序/证据/期限/文书/一致性/七何要素拆成 6 个专家角色并行审查，Leader 汇总为结构化报告并转办案待办；审查后支持 **AI 智能补正闭环**（六维审查 → 可编辑补正文书草稿 / 补采清单 / 待办 → 人工确认落库 → 自动复审并对比前后评分及已解决 / 仍存在 / 新增问题，`case.review.correct.*` + `review_corrections` 表）。
5. **现场 3D + 证据链**：PCA + ICP 协同扫描、空间标注与证据编号回溯；户型图米制白模、PCA + 占据栅格的户型 ↔ 3DGS 区域匹配与动态现场还原；**卷宗 → 3D 现场 AI 自动还原**（卷宗 / 证据 / 口供 / 现场标注一键生成时空推演脚本，支持假设分支与对话改脚本）；**空间证据链** 实现 3D 现场 ↔ 卷宗证据双向锚定（点证据镜头飞抵高亮、点锚点弹出证据卡、AI 推荐落位、点选画面落位）；证据保管链与审计哈希链串联。
6. **统一语义智能层**：语音、文字、手势与界面同源；83 条固定能力目录 + DeepSeek 工具调用双层路由；写操作提案确认；界面指令队列与节点级主动建议，让“说一句话”可安全跨到业务库与 3D 界面。
7. **安全与合规内建**：RBAC/HMAC/令牌轮换/限流退避/审计链；AI 仅辅助、人工复核、不输出定罪/测谎/情绪结论。

## 8. 执行可靠性

- **测试基线**：Windows 版 20 项统一测试、1202 条功能断言全部通过；取证插件 68 PASS/0 FAIL、NDJSON 60/60 与 Python 字节一致；鸿蒙电脑版与 Windows 同源后端、HAP 构建成功（已签名，约 83MB）；生态资产测试：法定期限 23 PASS、哈希链审计 17 PASS、取证工具包 24 PASS、连接器 14 PASS；openJiuwen 适配桥自测 11 PASS。
- **健壮性**：`ai.c` 构造请求前清洗对话历史与外部输入中的非法 UTF-8（不切断多字节字符），避免 DeepSeek 整包被拒；`intent.c` 的 `ParamTypeOk` 支持 `object` / `array` 参数校验。
- **故障恢复**：检查点回滚、断点续跑、DAG 取消与熔断、备份恢复（系统维护）、审计链修复、令牌轮换；鸿蒙电脑版未完成提案启动时自动恢复（`AgentRecoverStaleProposals`）。
- **网络与限流**：闻简轮询失败自动退避；错误令牌限流 429 并支持正确令牌立即恢复；`/ping` 免令牌可用于探活。
- **数据可靠性**：SQLite 本地事务；关键写操作审计哈希链；导出文件带双摘要哈希清单。
- **稳定性**：演示环境可连续稳定运行 ≥30 分钟，支持多位评委轮流体验（本地安装、无需公网依赖模型以外的外部服务）。

## 9. 当前实现范围、已知限制及后续规划

### 9.1 当前实现范围

- 闻简：会议转写/纪要/深度复核/质控导出；4 组 17 工具；端侧 3DGS 与空间标注；豆包全双工语音、统一语义指令与手势/摄像头主动能力；离线队列；统一连接配置与待办同步。
- 犀照：Windows 版与鸿蒙电脑版双后端全部业务模块（案件/人员/证据/文书/期限/财物/Agent 编排/会议审讯/审计/设置/现场 3D）；18 Agent；KG 与六维审查；串并案；取证 5 插件；OCR/入库解析/声纹；合规导出；安全治理；智能主动研判与警用装备网关；户型图/区域匹配/WebGL 白模、统一语义智能层、节点级主动建议、动态现场还原（含卷宗 → 3D 现场 AI 自动还原 / 对话改脚本 / 假设分支）、空间证据链双向锚定、卷宗 AI 智能补正闭环（`review_corrections` 表）与记录级全量语义工具。四端口 161 条路由、86 张业务表，其中包含 `scene_floorplans`、`scene_floorplan_matches`、`agent_ui_commands` 等表。
- openJiuwen：适配桥（7 工具 + 6 角色六维审查）+ 6 类生态资产（2 Skill / SwarmSkill / Plugin / Connector / Expert / Expert Team）+ issue/PR 草稿。

### 9.2 已知限制

- 华为 AI 眼镜官方 SDK 尚未公开，第一视角感知层以闻简手机相机 + `FirstPersonSource` 抽象等价替代（与初赛声明一致）；空间关系三元组与物证 6D 轨迹仍为后续规划，动态现场还原以脚本回放形式实现，不作为定量鉴定或过程模拟结论。
- 户型图区域匹配依赖扫描点云质量、户型底图标定比例与房间多边形绘制；自动对齐评分与房间覆盖率为辅助参考，需人工微调与复核；未在真机完成实测的环节以“已实现、待现场验证”为准。
- 端侧 3DGS 重建受手机性能与拍摄质量限制；已标注“本地重建，不联网”，模型精度为参考区间，不作为定量证据。
- 鸿蒙电脑版：ZIP 仅支持 stored / deflate，XML 以 UTF-8 为主，PDF 文本抽取为内置原生实现（个别极端版式与 Windows 版 Python 库存在细微差异）；16ms 结果泵带来百毫秒级回传延迟；窗口控制由 HarmonyOS 系统提供。
- 演示数据为脱敏/模拟数据；AI 调用依赖用户自备 API Key 与网络。
- 生态资产 8 项已通过审核并发布上线 Agentic Hub（资产链接已回填）；社区 4 条 Issue（#366–#369）与 2 条文档 PR（#370、#371）已提交 `openJiuwen-ai/skillhub`（等待维护者评审；合入/审核通过后的终态链接可后续补充）。另向 JiuwenSwarm 官方仓库 `openJiuwen-ai/jiuwenswarm` 提交 1 条 Issue（#16396）与 1 个示例/文档 PR（#16397，CLA 已通过）；以上贡献均已同步 GitCode 主仓镜像（skillhub Issue #336–#339 / PR !383 !384；jiuwenswarm Issue #8672 / PR !12900）。

### 9.3 后续规划

- 扩展设备互联：接入官方眼镜/穿戴 SDK 后落地第一视角流式感知与事件门控；补全空间关系三元组与 6D 轨迹，并增强动态现场还原的轨迹编辑与推演脚本生成。
- 深化 openJiuwen 生态：将更多通用能力（如入库解析、取证插件、六维审查）沉淀为 Agentic Hub 资产；跟进已提交 5 Issue / 3 PR 的评审合入并持续贡献。
- 模型与评测：模型路由与预算策略、评测回放与黄金集；更多取证插件与卷宗模板；行业化规则库。
- 持续保持本地优先与人工复核原则，所有增强能力可回退、可审计。

### 9.4 实测数据与可复现验证（2026-12-20）

| 实测项 | 结果 | 复现/证据路径 |
|---|---|---|
| 后端统一回归 | **20 项测试 / 1202 条断言全部 PASS**（`python c_app/scripts/run_all_tests.py`） | `c_app/scripts/` |
| 生态资产自测 | 97 项 PASS（法定期限 23 + 哈希链 17 + 取证 24 + 会议音轨 19 + 连接器 14）+ 适配桥 11 项 = **108 项** | `ecosystem/contributions/`、`ecosystem/integration/openjiuwen/xizhao_bridge.py --self-test` |
| openJiuwen agent-core 真实运行 | `openjiuwen==0.1.23` ReActAgent：案件总览 **2.3s**（ReAct 2 轮，自动并发调用 `xizhao_list_cases` + `xizhao_case_overview`）；卷宗六维审查 **100.5s**（ReAct 3 轮：六维工具 → 自动调总览复核 → 汇总 6 条最高风险发现） | `ecosystem/integration/openjiuwen/evidence/`（`run_*.log`、`*_result.txt`、`openjiuwen_*.png`、`swarm_review_A2026-00001.md`） |
| JiuwenSwarm 集群模式真实运行 | `workswarm==0.2.10`（官方代码仓 github.com/openJiuwen-ai/jiuwenswarm）Web UI 集群模式（deepseek-chat）：TeamLeader 自动组建 **7 名成员**、拆 **7 个任务**（底稿 → 五维并行 → 汇总），**7/7 完成、进度 100%，约 8 分钟**；日志 `Executing tool` 234 次，其中真实 MCP `xizhao-case-api` 调用 **19 次**；产出 7 份 Markdown，最终《卷宗六维审查报告》**67.4 KB / 534 行** | `ecosystem/integration/openjiuwen/evidence/jiuwenswarm_*`（报告、五维文件、底稿、运行日志、UI 截图、汇总） |
| JiuwenSwarm 原生 SwarmSkill 真实运行 | 按官方 SwarmSkill 规范沉淀 `dossier-six-dim-review-swarm`（7 角色；`validate_swarmskill.py` PASS 0 error / 0 warning）；Web UI 集群模式真实运行 **7/7 任务 100%（约 7.5 分钟）**，`skill_tool` 16 次、`tool_call`(MCP) 39 次、`Executing tool` 191 次，产出《卷宗六维审查报告》**55.5 KB / 349 行** | `ecosystem/integration/openjiuwen/evidence/jiuwenswarm_swarmskill_*`、`ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/` |
| 智能助手真实问答（DeepSeek 工具调用） | “向领导汇报取证进展”约 8–15s 输出 ~500 字结构化汇报；“侦查研判意见”约 10–16s 输出并指出当前最缺材料 | 真实操作演示 `demo/demo_real_run.mp4`（0:41、1:00） |
| 写操作人工确认 | 提案“生成组卷材料 · A2026-00001”批准执行 → 生成《组卷材料 · A2026-00001》草稿（诉讼卷文书 2 份 / 证据卷 4 项）并入审计链 | `demo/demo_real_run.mp4`（1:23）、`c_app` Agent 编排/审计 |
| 审计哈希链校验 | 界面“校验哈希链”返回 **OK 哈希链完整（1873 条）** | `demo/demo_real_run.mp4`（2:41）、`c_app` 审计模块 |
| 真实操作演示视频 | **3:04.0 / 1920×1080 / 25fps / 27MB**：登录 → 案件 → AI 汇报/研判 → 提案审批 → 现场 3D/自动制图/户型匹配/动态还原 → 会议回传 → 审计链 | `demo/demo_real_run.mp4` |
| 现场 3D 与卷宗智能增强实测（2026-12-21） | 卷宗→3D：真实 DeepSeek **4.4s** 生成 16s 脚本（2 主体 / 5 事件 + 逐条证据溯源），假设分支与对话改脚本通过；空间证据链：AI 推荐 **3.1s**，落位写入 / 镜头飞行 / 高亮环 / 证据卡 / 卷宗详情挂载全链路通过；AI 补正闭环：17 项问题 → 确认写库 → 自动复审对比（评分变化 + 已解决 / 仍存在 / 新增） | `c_app/xz_innov_*.c`、`ui/innov_*.js`、截图 `innov_shots/` |
| openJiuwen 生态 | 6 类资产 8 项已通过审核并发布上线 Agentic Hub；4 条 Issue（#366–#369）+ 2 条文档 PR（#370、#371）已提交 `openJiuwen-ai/skillhub`；另向 `openJiuwen-ai/jiuwenswarm` 提交 1 Issue（#16396）+ 1 示例/文档 PR（#16397）；GitCode 主仓镜像：skillhub #336–#339 / !383 !384、jiuwenswarm #8672 / !12900 | `ecosystem/ecosystem_report.md` 1.4 / 2.1 / 2.2 |

> 说明：以上耗时为 2026-12-20 在本机（Windows 11，演示案件库）的真实测得值，受网络与模型负载影响会有波动；所有 AI 输出仅作辅助，须人工复核。
