# 犀照 · 刑侦全流程 AI 办案中枢（xizhao）

> openJiuwen 智能体创新大赛复赛（DEMO 阶段）源码仓库 · 参赛团队：**犀照_刑侦全流程AI办案中枢** · 设备互联赛道
> 仓库地址：https://github.com/quangeshouyou/xizhao-demo
> GitCode（AtomGit）镜像：https://atomgit.com/xiangdanglan/xizhao-demo

犀照是一套**本地优先、全链路留痕**的刑侦办案 AI 中枢，由三端 + openJiuwen 生态适配层组成：

| 端 | 说明 | 目录 |
| --- | --- | --- |
| **犀照（Windows 桌面端）** | 纯 C/Win32 后端（静态内置 SQLite，8765–8768 四服务）+ WebView2 前端；现场 3D/3DGS 高斯泼溅浏览、自动制图、3D 户型图与区域匹配、动态现场还原、统一语义智能层、全流程案件办理（案件/证据/人员/财物/文书/期限/会议审讯/卷宗审查/合规导出/知识图谱/审计链/装备控制/抓捕采集等） | `c_app/` |
| **犀照（鸿蒙电脑版）** | 与 Windows 版同源后端 C 代码 + 兼容层，原生 NAPI 启动四服务、ArkWeb 加载同一套前端 UI，HAP 安装即用 | `xizhao_hm/` |
| **闻简（鸿蒙手机端）** | 现场采集：豆包实时语音、会议转写与纪要、3DGS 端侧扫描/实时预览、现场照相/草图/任务卡/标尺/物证微距、音轨提取转写，可双端同步 | `wenjian/`（原 `entry` 工程） |
| **openJiuwen 生态** | 6 类标准生态资产（2 Skill / SwarmSkill / 2 Plugin / Connector / Expert / Expert Team）+ 适配桥 `xizhao_bridge.py` + **openJiuwen agent-core 真实接入** `openjiuwen_xizhao_demo.py`（`openjiuwen==0.1.23` ReActAgent 注册 7 工具 + 六维审查，实测 2.3s / 100.5s）+ **JiuwenSwarm 集群模式真实接入**（`workswarm==0.2.10`，官方代码仓 github.com/openJiuwen-ai/jiuwenswarm：7 成员 / 7 任务 100% / MCP 19 次调用 / 报告 67.4 KB） | `ecosystem/`、`integrations/`、`生态资产贡献/` |

## 2026-12-27 / 2026-12-28 最新更新（源码可验证）

- **三端全功能审查修复（12-27）**：Windows 后端与前端、鸿蒙电脑版、闻简四工程并行修复约 150 个文件中的真实缺陷；回归 20 项 / 1202 断言全部通过；语义全量接入（43 个分析/研判模块、intent.c 84→138 条、agent.orchestrate 多 Agent 协同、一句话多能力顺序组合）；闻简手语 3D 全屏 + 31 词整词模板 + 26 字母指语 + 8202 词拼音索引；UI 对比度与截断修复。
- **开箱即用（12-28）**：登录页预填演示账号；安装包预置完整测试案件（A2026-00001 威海港口仓库盗窃案：人员/证据/文书/期限/财物/会议/3DGS 现场/空间标注/入库文件/案件记忆/知识图谱/审计哈希链）；数据库路径首次启动自动迁移（`XzMigrateLegacyPaths`）；公开源码仓库不含种子库与密钥。
- **主动研判与 Agent 调度按需化（12-28）**：`proactive_brain.c` 实质态势指纹（排除时间等漂移项）、首次仅建基线、同标题 24h 去重、冷却 / 每小时 / 每日上限；`presence.c` 每设备 `push_engine_state` 指纹；`xz_omni.c` / `xz_brain.c` / `xz_swarm.c` 自动简报与定时巡检默认关闭；`agent_api.c` 事件仅唤醒主动研判（`ProactiveBrainKick`），`main.c` 不再每 5400 tick 自动编排；桌面端去掉 60 秒主动收件箱定时轮询。
- **闻简应急信号定位（12-28）**：修复 BLE / 星闪扫描报错；整页白色主题统一；`SignalLocatePage.ets` 新增 Canvas 实时定位雷达（北向上 / 首向上切换，无磁力计机型自动降级「首向上·手动」并支持 ±15° 调整；点选信号 / 目标 / 台站查看详情与相对我方 ARPA；原始信号可设为目标并上报定位）；多机协同 `targetAuto` 自动选目标（求解后回填）。
- **闻简「更多」合并（12-28）**：`MoreHubPage.ets` 将 12 项入口合并为 7 项 4 组（手语与无障碍 / 智能助手 / 现场工具 / 同步与冲突），新增 4 个矢量图标 `ic_hub_*.svg`。
- **桌面端修复（12-28）**：标题栏拖拽不再吞按钮点击（警用装备入口可正常打开）；`ui/innov_sigloc.js` 定位面板浅色主题统一；入口 `index.html?v=74`、`app.js?v=33`。
- **文档与视频**：`docs/开发文档_7.0.2.pdf`（72 页，含第 16 篇 2026-12-28 最新更新）、`docs/产品使用说明书_7.0.2.pdf`（86 页）；`presentation/defense.pptx`（25 页）；`video/` 介绍片 2026-12-28 重制 v2（8:18 / 19 章 / 1080p，去重并按自然叙事重排，手语章改用闻简真机 3D 数字人实拍）。

## 2026-12-24 最新更新（源码与 Agentic Hub 可验证）

> 以下增量在公开源码仓库（GitHub / AtomGit）与 openJiuwen Agentic Hub 均可直接验证；竞赛包最后一次上传时间为 2026-12-22 01:51，12-23/12-24 的源码与生态增量以本仓库为准。

- **应急无线信号定位 v2（双端）**：`/sigloc/*` 9 接口，多采样中值滤波 + MAD/Huber + 留一 RANSAC 剔除异常、墙体衰减反推 + 网格贝叶斯融合（先验/后验/多峰/有效粒子）、硬件测距融合、指纹库自动采集/匹配、多目标候选评分与历史关联、连续扫描跟踪与轨迹、ARPA CPA/TCPA 避碰、生命探测/热成像 → 信号定位融合（`life_sensor_fusion`）、自适应扫描与连续模式、轨迹报告导出；配套 Skill `emergency-signal-localization`（v1.1.0）与 Plugin `signal-localization-kit`（v1.1.0，23 项自测通过）。
- **警用装备智能中枢（21 类装备，双端）**：`/equip/*` 16 接口：21 类装备目录、登记/遥测/动作白名单校验、自然语言语义调度（大模型规划 1~6 步 + C 侧白名单校验）、规则蜂群任务（搜救/搜捕/布控/巡逻/取证/`case_full` 刑侦全流程 13 步）、健康巡检、告警事件；真实协议 HTTP 直连 / TCP 行协议 / RTSP OPTIONS+DESCRIBE 解析 SDP / queue 拉取回执 + 明确标记的 `sim` 虚拟仿真；执行结果自动联动信号定位融合、案件证据（SHA-256 + 保管链）、线索时间线、复核待办；闻简 PDA 已登记为可控装备执行扫描/定位/Panic 指令。配套 Skill `police-equipment-orchestration` 与 Plugin `equipment-swarm-kit`（19 项自测通过）。
- **openJiuwen 生态资产（Agentic Hub 账号 quangeshouyou）**：**28 项已全部审核上线**（Skill 9 / SwarmSkill 4 / Plugin 12 / Connector 1 / Expert 1 / Expert Team 1，含 2026-12-25 通过审核的 `emergency-signal-localization` v1.1.0、`signal-localization-kit` v1.1.0、`police-equipment-orchestration`、`equipment-swarm-kit`），完整清单与链接见 `ecosystem/ecosystem_report.md`。
- **社区贡献（openJiuwen-ai 三仓库）**：累计 **15 Issue + 14 PR = 29 条**；2026-12-24 新增 8 条真实代码 Issue + 9 个真实代码 PR（skillhub #397/#399/#401/#403/#405/#407、agent-core #4393/#4395、jiuwenswarm #17054），覆盖 YAML 重复键/类型提示/frontmatter 围栏校验、UTF-8 BOM 兼容、Skill `display_name` 保留、Windows stdio MCP / ACP 子进程 UTF-8 等真实问题，均附单元测试。
- **验证**：skillhub CLI 测试 107 项通过；信号定位/装备中枢/后端回归测试全通过；公开仓库已同步 12-24 最新源码、生态报告与新资产。

## 核心能力（7.0.2）

- **统一语义智能层（语音与文字完全同源）**：所有输入（豆包 Seeduplex 全双工语音、聊天文字、现场 3D 语音/输入框、手势）统一走 `xzSemanticAsk` → 83 条意图能力目录（导航/设置/现场3D/户型匹配/透明/动态还原/视角/标注/会议/期限/合规/图谱/抓捕/装备/系统/智能体/取证/导出/扫描）→ 未命中进入 DeepSeek 工具调用（业务全量记录级查改删 + `data_action` 通用后端动作 + `ui_scene_action` 界面操控 + `get_settings/set_setting`）；写操作一律生成待人工确认提案，经批准后执行并入审计链与检查点。
- **主动智能**：在打开 3D、户型保存、自动对齐、保存匹配、保存标注等节点推送界面上下文到 `/agent/assist/context`，返回下一步建议（规则兜底 + 大模型增强），顶部智能建议条可点击播报。
- **现场 3D / 3DGS**：PLY/3DGS 解析、EWA 高斯泼溅渲染（原生 WebGL1，无外部库）、自动制图（平面图/热力图/区域示意图）、量测/剖面/多模型对齐、嫌疑人再现投射、环境还原、导出视图/正射图；**空间证据链**支持物证与 3D 坐标双向绑定（点物证飞抵高亮、点锚点弹证据卡、AI 推荐落位并留痕）。
- **3D 户型图与区域匹配**：上传户型图底图（压缩随户型入库）、两点标定比例尺、画墙/画房间/DXF 导入/扫描平面图导入、原生 WebGL 3D 白模、墙体/地板透明度、聚焦房间局部透明；PCA+四向+细搜自动对齐 3DGS，俯视叠加手动微调（可反复相对微调），每房间面积/扫描点覆盖率/标注自动归属/照片归属，匹配结果入库。
- **动态现场还原**：按推演脚本回放嫌疑人轨迹/碰撞/袭击/血迹/证物掉落事件，可播放/暂停/时间轴/保存到案件；支持卷宗→3D 现场 AI 自动还原（假设分支/对话改脚本/事件时间轴/无密钥规则降级）。
- **办案全流程**：案件/证据/人员/财物/文书/期限/会议审讯 CRUD、卷宗六维审查与批量 OCR（AI 智能补正闭环：一键生成补正草稿/待办→人工确认落库→自动复审对比）、假设空间、引用校验、合规导出（PDF/A、OFD、推理链 PDF/OFD、卷宗打包、哈希清单）、知识图谱、SHA-256 审计链、18 类业务 Agent 编排、抓捕采集（captures）、在场上报/推送、无人机机器狗设备网关、电子取证解析（APK/PCAP/EVTX/移动备份/UFDR）、声纹分析、3DGS 重建任务。
- **言景核验（证言 × 3D 现场物理一致性引擎，原创）**：把证人陈述/闻简笔录转写解析为空间断言（所处位置、看到/没看到、目标位置、距离），与 3DGS 现场对象/锚点做视线遮挡（slab 线段求交、15 点目标采样、可见比例）、距离与位置几何核验，支持多证言互核冲突检测，输出一致/存疑/矛盾/待核实与补证建议（`c_app/xz_testimony.c` + `POST /testimony/verify` + 案件详情「智能研判 → 言景核验」；纯 Python 同源插件 `testimony-scene-verifier`）。
- **警用装备智能中枢（21 类装备 · 语义调度 · 蜂群任务 · 装备联动）**：`c_app/xz_equip.c` + `/equip/*`（catalog/register/list/status/telemetry/command/commands/ack/remove/health/events/mission/missions/nl/seed_demo/linkage）。内置 21 类装备目录：PDA/警务通、5G 执法记录仪、布控球、无人机、机器狗、无人船/感知艇、生命探测仪、热成像、AR 眼镜/头盔、电子脚环、肩灯信标、PDT/PoC 对讲、智能警车、移动指挥车、毒品/爆炸物检测仪、酒精检测、身份证/指纹采集、手机取证、UWB 基站、视图库/情指行网关、自定义；真实设备支持 **HTTP 直连**（POST `{endpoint}/command`，解析响应并同步在线/电量/坐标/状态）、**TCP 行协议直连**（`host:port` 发送一行 JSON 并读取响应，适配串口服务器/RS485 网关/工业设备/警务通 Socket）、**RTSP 真实探测**（`stream_probe` 执行 OPTIONS+DESCRIBE 并解析 SDP 音视频轨道）、与 **离线指令队列**（设备 GET `/equip/commands` 拉取、POST `/equip/ack` 回执；GB28181/ONVIF/PDT/BLE/USB/SDK 等经网关适配），`sim` 虚拟仿真设备明确标记 `simulated` 仅用于演示/培训；闻简手机端已登记为可控 `pda` 装备，可被犀照蜂群任务/语义调度下发 `signal_scan`/`report_location`/`panic` 指令并自动回执。**大模型语义调度**（`/equip/nl`）：理解自然语言/语音意图→规划 1~6 步多设备动作→C 侧严格校验设备/动作白名单与参数白名单→真实执行并返回 `command_id` 可追溯；**蜂群任务**（搜救/搜捕/布控/巡逻/取证/刑侦全流程 `case_full`）按类别自动匹配同案在线装备协同执行；**装备联动（刑侦全流程落库）**：生命探测/热成像检测点自动写入 `sigloc` 并尝试融合求解；抓拍/图传、检测结果、电子数据自动生成案件证据（SHA-256 哈希 + 保管链）、证件读取/检测点生成线索时间线、自动生成复核待办；装备 `SOS/ALARM/PANIC` 遥测自动产生告警事件与高优待办；**健康巡检**：离线/低电量/指令积压生成事件与处置建议；案件详情「智能研判 → 警用装备智能中枢」卡片、顶栏装备入口与 `case.equip.nl` 全双工语音直达命令；后端真实自测（HTTP 直连模拟设备、队列拉取/回执、语义调度、蜂群任务与联动）全部通过。
- **实测数据（2026-12-20）**：后端统一回归 20 项 / 1202 断言 PASS；openJiuwen agent-core 0.1.23 真实运行（案件总览 2.3s ReAct 2 轮；六维审查 100.5s ReAct 3 轮 → 6 条高风险发现）；**JiuwenSwarm（`workswarm==0.2.10`）集群模式真实运行**（TeamLeader 自动组建 7 名成员、7 任务 7/7 完成约 8 分钟、真实 MCP `xizhao-case-api` 调用 19 次、产出六维审查报告 67.4 KB / 534 行）；生态资产自测 97 + 适配桥 11 项通过；审计哈希链校验 OK（1873 条）。
- **鸿蒙兼容层**：Win32/WinHTTP/BCrypt/DPAPI 等向 OHOS 映射，C 代码同源编译，Python 脚本能力在鸿蒙端全部 C 重写（OCR/入库解析/取证插件/声纹/PDF 渲染等）。

## 仓库结构

```
c_app/                 Windows 桌面端：C 后端源码、ui/ 前端、scripts/ 运行时脚本、installer/ NSIS 脚本
xizhao_hm/             鸿蒙电脑版犀照工程（ArkTS + C++/NAPI + 兼容层，复用 c_app 后端 C 源码）
wenjian/               闻简鸿蒙手机工程（entry 工程：ets + cpp + 资源）
docs/                  技术方案、系统架构、部署说明、开发文档（PDF+MD 分章）、产品使用说明
ecosystem/             6 类 openJiuwen 生态资产（contributions/，含 hub-packs/ Hub 原生包）+ 生态使用与贡献报告 + 适配桥
integrations/openjiuwen/  openJiuwen 适配桥（xizhao_bridge.py / openjiuwen_xizhao_demo.py / tools_schema.json）+ evidence/ 真实运行证据（含 JiuwenSwarm 集群模式报告/五维文件/日志/UI 截图）
生态资产贡献/          生态资产独立工作副本（发布到 Agentic Hub 用，含 hub-packs/）
presentation/          答辩 PPT（defense.pptx/pdf）与构建脚本
LICENSE / NOTICE       Apache-2.0
SUBMIT_GITHUB.md       GitHub 仓库创建/推送与竞赛链接回填的完整流程
```

> 说明：安装包、演示材料等大体积二进制产物不随源码入库，见竞赛提交包；本仓库为可构建的完整源码。

## openJiuwen Agentic Hub 生态资产（28 项已全部通过审核上线）

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Skill | legal-deadline-cn 中国刑事办案期限计算 | https://agentichub.openjiuwen.com/skills/822e827f573349c19a216465acc08d25 |
| Skill | hash-chain-audit 哈希链审计与留痕 | https://agentichub.openjiuwen.com/skills/3c4ae8a51ec74f209108ca4a5dc420f4 |
| SwarmSkill | dossier-six-dim-review 刑侦卷宗六维审查 | https://agentichub.openjiuwen.com/skills/dfaa97958fe248efb76cdd0bc0356368 |
| Plugin | digital-forensics-kit 数字取证基础工具包 | https://agentichub.openjiuwen.com/assets/4fc1bd245107453587b57c5e2d4f08bc |
| Plugin | meeting-audio-transcribe-kit 会议音轨提取与转写工具包 | https://agentichub.openjiuwen.com/assets/1f6d15a648c649a99080174d7d756453 |
| Connector（agent-mcp） | xizhao-case-api 犀照刑侦办案 API 连接器 | https://agentichub.openjiuwen.com/assets/9667120640f14d18b1a7b4d569c67af1 |
| Expert（agent-template） | legal-case-reviewer 刑侦卷宗法制审核专家 | https://agentichub.openjiuwen.com/assets/b537c1a80edf497187b7a13917921b29 |
| Expert Team（agent-group） | case-six-dim-team 刑侦卷宗六维审查专家团 | https://agentichub.openjiuwen.com/assets/fc6c1c28f6ba4fdb83479f28c792bb38 |

**第二批自研插件/技能（2026-12-23 提交，已通过审核并上线）**

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Plugin | photo3d-recon-kit 照片/视频 3DGS 重建工具包 | https://agentichub.openjiuwen.com/assets/a6877d011d56494f8c7a996b869d58bb |
| Plugin | scene-semantic-kit 3D 场景语义操控工具包 | https://agentichub.openjiuwen.com/assets/35d2a89e78a34551a13f69b1a3d6c574 |
| Plugin | surveil-video-analysis-kit 监控视频线索分析工具包 | https://agentichub.openjiuwen.com/assets/2faaa3296b034196a92e44b55fd59b4e |
| Plugin | case-memory-kit 案件长期记忆与检索工具包 | https://agentichub.openjiuwen.com/assets/7d55bbc8527340c09ad6bc9d7ec3970e |
| Plugin | case-insight-kit 案件健康度与串并研判工具包 | https://agentichub.openjiuwen.com/assets/8cdd28a318e641a1b9bc50d7bd3e5cf4 |
| Skill | photo3d-scene-reconstruction 多角度照片/视频 3D 场景重建 | https://agentichub.openjiuwen.com/skills/8faf1c0c29a94cc98f1553ad8178db77 |
| Skill | surveillance-video-investigation 监控视频线索研判 | https://agentichub.openjiuwen.com/skills/cd4770d43e904870979436c04901e5bf |
| SwarmSkill | case-swarm-investigation 案件蜂群深度研判 | https://agentichub.openjiuwen.com/skills/8b4c3f01d9d141bfa6e4e8e2462e7cb5 |

**第三批原创自研（2026-12-23 提交，已通过审核并上线）**

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Plugin | testimony-scene-verifier 言景核验：证言×3D现场物理一致性引擎 | https://agentichub.openjiuwen.com/assets/30dfbfee4d734e6796ef900062963724 |
| Skill | testimony-scene-examination 言景核验（证言×3D现场） | https://agentichub.openjiuwen.com/skills/bb032e21116a4a98a8c658aea8509140 |

**第四批精炼原创（2026-12-24 提交，已通过审核并上线）**

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Skill | sign-language-3d-avatar 手语 3D 数字人（句子级手语译写与演示） | https://agentichub.openjiuwen.com/skills/00d6c79dfc5b42d99d1d0bba34fbeb86 |
| Plugin | sign-language-3d-kit 手语 3D 数字人工具包（gloss 校验/拼音指语/词典校验） | https://agentichub.openjiuwen.com/assets/b701ac5b9555400198c0cfddd978d52b |
| SwarmSkill | case-role-debate 蜂群专案组（多角色协同研判裁决） | https://agentichub.openjiuwen.com/skills/fda6be33880d4074818be4a15aacb789 |
| Skill | case-autopilot-orchestration Auto-Pilot 跨模块编排（只读能力规划与执行） | https://agentichub.openjiuwen.com/skills/50c27261cbed47d7bfe852791d89cb80 |
| Plugin | spacetime-reachability-kit 时空可达性核验工具包 | https://agentichub.openjiuwen.com/assets/1db000b7d0964e1b8dace79ab345b578 |

**第五批原创（2026-12-24 提交，2026-12-25 审核通过上线）**

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Skill | emergency-signal-localization 应急无线信号定位（星闪/蓝牙/Wi-Fi 多机交叉 · 生命探测 · ARPA 预测） | https://agentichub.openjiuwen.com/skills/19532d875b404935af52cae785b82de9 |
| Plugin | signal-localization-kit 应急无线信号定位工具包（RSSI 测距/多站交叉 · 指纹 kNN · ARPA 预测 · 稳健融合跟踪） | https://agentichub.openjiuwen.com/assets/2eacbf0010134b808b4e5182a7298d7a |

> 2026-12-24 升级 v1.1.0（2026-12-25 审核通过上线）：多次采样时域中值抗离群、RANSAC/Huber 稳健剔除、墙体/障碍衰减迭代补偿、网格贝叶斯融合与连续跟踪、硬件测距（WiFi RTT/UWB/星闪）、边走边采自动指纹建库、自动目标评分、闻简自适应扫描/连续扫描跟踪/定位轨迹报告导出；配套工具 `fusion_tracker.py`，自测 23 PASS。

**第六批原创（2026-12-24 提交，2026-12-25 审核通过上线）**

| 类型 | 资产 | 资产链接 |
| --- | --- | --- |
| Skill | police-equipment-orchestration 警用装备智能调度（21 类装备 · 语义控制 · 蜂群任务 · 全流程联动） | https://agentichub.openjiuwen.com/skills/a2ae33725bad4bea9cb354ae088ad2d4 |
| Plugin | equipment-swarm-kit 警用装备智能中枢工具包（21 类目录 · 白名单规划 · 仿真 · 健康巡检 · 全流程联动，19 PASS） | https://agentichub.openjiuwen.com/assets/8eb6e6c1303b42a5a7962db4fee838ac |

Connector / Expert / Expert Team 的 Hub 原生包位于 `ecosystem/contributions/hub-packs/`（根级 `manifest.json` + `mcp.json` / `persona/` / `agents/`）。

### 社区 Issue / PR（openJiuwen-ai/skillhub，2026-12-20 已提交）

- Issue [#366](https://github.com/openJiuwen-ai/skillhub/issues/366) CLI Windows 路径/版本号约束与发布前预检说明建议
- Issue [#367](https://github.com/openJiuwen-ai/skillhub/issues/367) SKILL.md / plugin.yaml 模板与预检增加 YAML 字符串加引号提醒与校验
- Issue [#368](https://github.com/openJiuwen-ai/skillhub/issues/368) Connector 资产标准化 manifest actions 表与 --self-test 离线自测约定
- Issue [#369](https://github.com/openJiuwen-ai/skillhub/issues/369) 发布校验与文档提示：SwarmSkill roles[].id 必填、外层/内层版本一致、网页端选整个目录
- PR [#370](https://github.com/openJiuwen-ai/skillhub/pull/370) docs(zh): 补充 YAML 字符串引号规范、Windows 发布示例与发布前自检清单
- PR [#371](https://github.com/openJiuwen-ai/skillhub/pull/371) docs(zh): 补充 Expert / Expert Team 资产模板与统一交接 Schema 约定
- Issue [#388](https://github.com/openJiuwen-ai/skillhub/issues/388)（GitCode [#342](https://atomgit.com/openJiuwen/skillhub/issues/342)）插件 `tools[]` 两种声明方式说明与发布前校验：多工具脚本插件 `file`/`entry` 缺失应至少提示
- PR [#389](https://github.com/openJiuwen-ai/skillhub/pull/389)（GitCode [!394](https://atomgit.com/openJiuwen/skillhub/merge_requests/394)）docs(zh): Agent 资产文档补充插件 `tools[]` 两种声明方式与多工具插件发布前自检清单
- Issue [#393](https://github.com/openJiuwen-ai/skillhub/issues/393) POST /api/v1/plugins 提交 Skill/SwarmSkill 时 display_name 回显为 asset_name（插件类型正常）
- PR [#394](https://github.com/openJiuwen-ai/skillhub/pull/394) docs(zh): 新增「资产发布自检清单」（Skill/SwarmSkill/插件打包布局、自测与提交校验）

### 社区 Issue / PR（JiuwenSwarm 官方仓库 openJiuwen-ai/jiuwenswarm，2026-12-20 已提交）

- Issue [#16396](https://github.com/openJiuwen-ai/jiuwenswarm/issues/16396) [Windows] stdio MCP 子进程默认 GBK 输出导致连接失败（UnicodeDecodeError → mcp server add failed），建议文档补充 UTF-8 环境变量与示例
- PR [#16397](https://github.com/openJiuwen-ai/jiuwenswarm/pull/16397) docs(mcp): 补充 Windows stdio UTF-8 编码说明并新增纯标准库 MCP 示例 `examples/mcp_xizhao_case_api`（中英文文档 + 4 个示例文件，license/cla 已通过）

### 真实代码 Issue / PR（2026-12-24 新增，8 Issue + 9 PR，均含修复/功能代码与单元测试）

- **skillhub（CLI / 后端）**
  - PR [#397](https://github.com/openJiuwen-ai/skillhub/pull/397) fix(publish): Skill 发布保留 `display_name`（表单 > frontmatter > name，Fixes [#393](https://github.com/openJiuwen-ai/skillhub/issues/393)）
  - Issue [#398](https://github.com/openJiuwen-ai/skillhub/issues/398) / PR [#399](https://github.com/openJiuwen-ai/skillhub/pull/399) plugin.yaml / SKILL.md frontmatter 重复 YAML 键不再静默覆盖（报错含重复键与行号，`<<` 合并兼容）
  - Issue [#400](https://github.com/openJiuwen-ai/skillhub/issues/400) / PR [#401](https://github.com/openJiuwen-ai/skillhub/pull/401) manifest.json / mcp.json / plugin.yaml 接受 UTF-8 BOM（Windows 编辑器）
  - Issue [#402](https://github.com/openJiuwen-ai/skillhub/issues/402) / PR [#403](https://github.com/openJiuwen-ai/skillhub/pull/403) validate() 对 YAML 标量类型不匹配（version: 1.0、author: 12345、tags: demo）给出类型与可复制加引号示例
  - Issue [#404](https://github.com/openJiuwen-ai/skillhub/issues/404) / PR [#405](https://github.com/openJiuwen-ai/skillhub/pull/405) 导入 `load_json_object_file` 接受 UTF-8 BOM
  - Issue [#406](https://github.com/openJiuwen-ai/skillhub/issues/406) / PR [#407](https://github.com/openJiuwen-ai/skillhub/pull/407) SKILL.md frontmatter 围栏严格解析，与服务端校验一致
- **agent-core（MCP stdio / extension）**
  - Issue [#4392](https://github.com/openJiuwen-ai/agent-core/issues/4392) / PR [#4393](https://github.com/openJiuwen-ai/agent-core/pull/4393) StdioClient 透传 `encoding`、Windows 默认 `replace` 并注入 `PYTHONIOENCODING` / `PYTHONUTF8`
  - Issue [#4394](https://github.com/openJiuwen-ai/agent-core/issues/4394) / PR [#4395](https://github.com/openJiuwen-ai/agent-core/pull/4395) `load_manifest` / `load_mcp_config` 接受 UTF-8 BOM
- **jiuwenswarm（ACP）**
  - Issue [#17053](https://github.com/openJiuwen-ai/jiuwenswarm/issues/17053) / PR [#17054](https://github.com/openJiuwen-ai/jiuwenswarm/pull/17054) Windows ACP 子进程默认启用 Python UTF-8 模式（profile env 可覆盖）

### GitCode（AtomGit 主仓）镜像（2026-12-20 已同步，账号 xiangdanglan）

- **openJiuwen/skillhub**：Issue [#336](https://atomgit.com/openJiuwen/skillhub/issues/336) · [#337](https://atomgit.com/openJiuwen/skillhub/issues/337) · [#338](https://atomgit.com/openJiuwen/skillhub/issues/338) · [#339](https://atomgit.com/openJiuwen/skillhub/issues/339)；PR [!383](https://atomgit.com/openJiuwen/skillhub/merge_requests/383) · [!384](https://atomgit.com/openJiuwen/skillhub/merge_requests/384)（对应 GitHub #366–#369、#370/#371）
- **openJiuwen/jiuwenswarm**：Issue [#8672](https://atomgit.com/openJiuwen/jiuwenswarm/issues/8672)；PR [!12900](https://atomgit.com/openJiuwen/jiuwenswarm/merge_requests/12900)（对应 GitHub #16396、#16397）
- 以上 GitCode PR 均 open、mergeable；fork 为 `xiangdanglan/skillhub`、`xiangdanglan/jiuwenswarm`。


### openJiuwen agent-core 真实接入（2026-12-20 实测）

- `integrations/openjiuwen/openjiuwen_xizhao_demo.py` 使用 openJiuwen 官方 SDK `openjiuwen==0.1.23` 的 `ReActAgent` + `LocalFunction/ToolCard` + `Runner.run_agent` 注册 7 个犀照工具与 `xizhao_six_dim_review`，连本机犀照 8766 真实运行：
  - 案件总览：ReAct 2 轮 2.3s（自动并发调用 `xizhao_list_cases`、`xizhao_case_overview`）
  - 卷宗六维审查：ReAct 3 轮 100.5s（`xizhao_six_dim_review` 六角色 → 自动复核总览 → 汇总 6 条高风险发现）
- 日志、结果文本、输出图与六维报告见 `integrations/openjiuwen/evidence/`（同步于 `ecosystem/integration/openjiuwen/evidence/`）。

### JiuwenSwarm 集群模式真实接入（2026-12-20 实测）

- `workswarm==0.2.10`（JiuwenSwarm 官方运行时，官方代码仓 <https://github.com/openJiuwen-ai/jiuwenswarm>）`jiuwenswarm-start all` 启动 Web UI（http://localhost:5173）；`config.yaml` 的 `mcp.servers` 以 stdio 挂载 `xizhao-case-api` → `ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py` → 真实犀照 8766 后端（修复 Windows 管道 GBK → UTF-8 编码问题）。
- Web UI 集群模式（deepseek-chat，完全访问权限）输入六维审查指令：TeamLeader 自动组建 7 名成员、拆 7 个任务（底稿 → 五维并行 → 汇总），**7/7 完成、进度 100%，约 8 分钟**；日志 `Executing tool` 共 234 次，其中真实 MCP `xizhao-case-api` 调用 **19 次**；产出 7 份 Markdown，最终《卷宗六维审查报告-A2026-00001.md》**67.4 KB / 534 行**。
- 证据见 `integrations/openjiuwen/evidence/jiuwenswarm_*`（报告、五维文件、底稿、运行日志、UI 截图、汇总）。
- **JiuwenSwarm 原生 SwarmSkill（团队技能）**：把同一流程按 JiuwenSwarm `docs/zh/SwarmSkills.md` 规范做成 `ecosystem/contributions/swarm-skills/dossier-six-dim-review-swarm/`（`SKILL.md` + 7 角色 `roles/` + `workflow.md` + `bind.md` + `dependencies.yaml`，`kind: swarm-skill`）；官方 `validate_swarmskill.py` → PASS 0 error 0 warning；安装到 `~/.jiuwenswarm/agent/workspace/skills/` 后在 Web UI 集群模式真实运行：**7/7 任务 100%（约 7.5 分钟）**，`skill_tool` 16 次、`Executing tool` 191 次、`mcp_xizhao-case-api_*` 39 次，产出《卷宗六维审查报告》**55.5 KB / 349 行**；证据 `integrations/openjiuwen/evidence/jiuwenswarm_swarmskill_*`。

## 环境要求与构建运行

### 1. Windows 桌面犀照（`c_app/`）
- 环境：Windows 10/11 x64；Visual Studio 2022（MSVC 14.41）C 工具链 + Windows SDK 10.0.22621；WebView2 Runtime；NuGet `Microsoft.Web.WebView2 1.0.3240.44`（`build.bat` 中 `WV=` 路径按本机修改）。
- 构建：`cd c_app && build.bat`（脚本内 MSVC/SDK 路径按本机调整；先结束运行中的 XizhaoC.exe）→ 生成 `XizhaoC.exe`。
- 运行：`./XizhaoC.exe`；后端端口：8765 同步 / 8766 Agent API / 8767 文件入库 / 8768 声纹；数据在 `c_app/data/xizhao.db`（首次启动自动建库）。
- 运行时脚本依赖 Python 3（`c_app/scripts/`，入库解析/取证插件/声纹/OCR 等；随交付包内置裁剪版 Python，源码运行用系统 Python 即可）。

### 2. 鸿蒙电脑版犀照（`xizhao_hm/`）
- 环境：DevEco Studio（HarmonyOS SDK，2in1/tablet，API 26）；在 `xizhao_hm/` 目录执行
  `hvigorw assembleHap --mode module -p product=default -p buildMode=debug --no-daemon`
- 签名：在 DevEco 中登录华为开发者账号并开启自动签名（`build-profile.json5` 的 signingConfigs 已在本仓库清空）；产物在 `entry/build/default/outputs/default/entry-default-signed.hap`。
- 安装：`hdc install -r entry-default-signed.hap`（鸿蒙电脑/2in1）。

### 3. 闻简鸿蒙手机端（`wenjian/`）
- 同为 DevEco 工程（bundle `com.meetingmaster.agent`），在 `wenjian/` 内 `hvigorw assembleHap`；手机端在「设置 → 同步与令牌（犀照连接）」填写犀照地址（8766）与令牌即可双端协同。

### 4. 配置（密钥不入库）
- **竞赛交付包内的安装物（Windows 安装包 / 犀照鸿蒙电脑 HAP / 闻简 HAP）已预置审核用 API Key 与同步令牌，解包安装即用、无需手动设置。**
- 本仓库**不包含任何真实 API Key/令牌/设备签名材料**；`c_app/ai_defaults.h` 预置键已清空、`wenjian` 默认审核 Key 已清空、`build-profile.json5` 签名配置已移除；从源码运行时，首次启动后在犀照「设置」填写 DeepSeek（`ds_key/ds_base/ds_model`）、豆包语音（AppID / API Key，Seeduplex 全双工 + 实时 ASR）、同步令牌，闻简端在设置页填同样的同步令牌。
- 支持的设置项均可用自然语言修改：「把 DeepSeek 模型换成 …」「把豆包 AppID 设成 …」。

## 测试与自测

```bash
# 桌面后端回归（20 项 / 1202 断言，须先关闭运行中的 XizhaoC.exe）
cd c_app && python scripts/run_all_tests.py

# openJiuwen 生态资产与适配桥（合计 108 项断言）
python 生态资产贡献/skills/legal-deadline-cn/scripts/test_legal_deadline.py      # 23
python 生态资产贡献/skills/hash-chain-audit/scripts/test_hash_chain.py          # 17
python 生态资产贡献/plugins/digital-forensics-kit/digital-forensics-kit/tests/test_kit.py   # 24
python 生态资产贡献/plugins/meeting-audio-transcribe-kit/meeting-audio-transcribe-kit/tests/test_kit.py  # 19
python 生态资产贡献/connectors/xizhao-case-api/test_connector.py                # 14
python integrations/openjiuwen/xizhao_bridge.py --self-test                     # 11
# openJiuwen agent-core 真实接入（可选，需 Python 3.11+ 与 pip install openjiuwen；DEEPSEEK_API_KEY 用环境变量）
# python integrations/openjiuwen/openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> --user admin --password Admin@123456 --case-id A2026-00001 --mode overview
```

## 安全与合规

- 本地优先：数据仅存本机 SQLite；SHA-256 审计链留痕；写操作 AI 工具走「提案 → 人工确认 → 执行（含检查点/回滚）」。
- AI 结论不做有罪/说谎判定；敏感操作需人工确认；所有演示数据为模拟/脱敏数据。
- 本仓库不含真实案件数据、密钥、令牌、签名证书；如需示例数据可在界面中新建或参考 `docs/deployment.md` 第 6 节。

## 文档

- `docs/technical_solution.md` 核心技术方案 ｜ `docs/architecture.md` 系统架构 ｜ `docs/deployment.md` 部署与运行
- `docs/开发文档_7.0.2.pdf`（分章 MD 见 `docs/开发文档分章/`）｜ `docs/产品使用说明书_7.0.2.pdf`
- `ecosystem/ecosystem_report.md` 生态使用与贡献说明 ｜ `presentation/defense.pdf` 答辩材料

## 许可证

Apache License 2.0（见 `LICENSE` 与 `NOTICE`）。
