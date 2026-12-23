# 犀照 · 刑侦全流程 AI 办案中枢 —— openJiuwen 生态资产贡献

> 参赛团队：犀照_刑侦全流程AI办案中枢（xizhao-team）　|　适用赛事：openJiuwen 复赛 · 生态资产贡献
> 本目录覆盖官方鼓励的**全部生态贡献方向**：Skill × 2、SwarmSkill × 1、Plugin（tools 运行时）× 2、Connector × 1、Expert × 1、Expert Team × 1，以及 4 条 Issue + 2 条文档 PR（已提交 openJiuwen-ai/skillhub #366–#369、#370–#371，见文末）与 1 条 Issue + 1 个示例/文档 PR（openJiuwen-ai/jiuwenswarm #16396、#16397）；全部为纯 Python 标准库实现或结构化规范（SwarmSkill / Expert / Expert Team），可离线运行、可本地自测、可直接发布到 openJiuwen Agentic Hub。

建议开源许可证：**Apache-2.0**（各资产 frontmatter / plugin.yaml 已标注 `license: "Apache-2.0"`；本目录已随附 `LICENSE`（Apache License 2.0 全文）与 `NOTICE`）。

## 一、资产总览

| 资产名 | 类型 | 用途 | 复用价值 | 目录 |
| --- | --- | --- | --- | --- |
| `legal-deadline-cn` | Skill | 中国刑事办案期限计算（传唤/拘传、继续盘问、刑事拘留、审查批捕、侦查羁押、取保候审、监视居住、行政拘留），输出节点截止时间、剩余小时与 T-72h/T-24h/T-12h/T-4h 分级预警 | 任何涉刑报案卷管理、期限督办、法制审核类智能体可直接复用；纯标准库 CLI + 可 import 模块 | `skills/legal-deadline-cn/` |
| `hash-chain-audit` | Skill | append-only SHA-256 哈希链留痕与校验（append / verify / export），JSONL 存储，可定位篡改/删除/插入位置 | 关键操作日志、证据流转、文书生成的防篡改审计；适用于任何需要操作留痕的司法/政务智能体 | `skills/hash-chain-audit/` |
| `dossier-six-dim-review` | SwarmSkill | 刑侦卷宗六维审查多智能体协作流程（程序/证据/期限/文书/一致性/七何要素 6 个专家角色，Leader 合并去重与置信度校准） | 可直接被 Swarm 编排器加载的多角色协作模板，含完整审查清单、输出 Schema、置信度规则与护栏 | `swarm-skills/dossier-six-dim-review/` |
| `digital-forensics-kit` | Plugin（tools 运行时） | 数字取证基础工具包：`file_hash`、`pcap_summary`、`archive_inventory`、`timestamp_convert` 四个工具 | 统一 JSON 输出、独立 CLI + 可 import；刑侦电子数据初筛、证据固定、APK/流量/时间线分析的通用底座 | `plugins/digital-forensics-kit/` |
| `meeting-audio-transcribe-kit` | Plugin（tools 运行时） | 会议音轨提取与转写工具包：`extract_audio_wav`（音频/视频→16kHz 单声道 WAV）、`transcribe_wav`（调用犀照后端 /voice/asr 豆包 ASR）、`meeting_audio_transcribe`（抽轨+转写管线） | 会议录音/讯问录像/现场视频一键转写为会议转写文本的通用底座；源自犀照桌面端与闻简 HarmonyOS 端已落地的音轨提取转写能力 | `plugins/meeting-audio-transcribe-kit/` |
| `xizhao-case-api` | Connector | 标准 REST 连接器：封装犀照本机 8766 主 API 的 9 个标准动作（健康检查/登录/案件列表/案件总览/助手对话/业务 Agent 运行/AI 深度复核/办案待办/用量）+ 通用 `request` 兜底，双令牌鉴权（X-Sync-Token / X-Auth-Token）、错误归一、`invoke(action,**kw)` 分发 | 任意本地/内网 REST 业务系统接入 openJiuwen 的连接层模板；复制目录改动作映射即可复用 | `connectors/xizhao-case-api/` |
| `legal-case-reviewer` | Expert | 刑侦卷宗法制审核专家：六维（程序/证据/期限/文书/一致性/七何要素）审阅卷宗摘要，输出结构化问题清单（依据/严重度/建议/置信度）与摘要；声明依赖 Skill/Connector，带 `human_review_required` 护栏 | 法治审核/合规审查/文档质检类专家可直接加载或作为模板更换领域 | `experts/legal-case-reviewer/` |
| `case-six-dim-team` | Expert Team | 法制科长 Lead + 6 名领域专家（程序/证据/期限/文书/一致性/七何要素）并行审查、统一交接 Schema、 Lead 合并去重与置信度校准、输出报告与待办建议；与 SwarmSkill `dossier-six-dim-review` 角色一致 | 多专家协作审查团队模板（替换成员角色即可迁移到合规/风控/质量评审） | `expert-teams/case-six-dim-team/` |
| `sign-language-3d-avatar` | Skill | 手语 3D 数字人：中文按通用手语语序转写 gloss，驱动 3D 数字人逐词手语（36 词动作 + 指语回退），支持双向沟通与词典校验 | 无障碍/手语翻译/数字人演示类 Agent 通用流程技能 | `skills/sign-language-3d-avatar/` |
| `sign-language-3d-kit` | Plugin（tools 运行时） | `validate_gloss` / `fingerspell` / `dict_validate` 三个离线校验工具（`test_kit.py` 18 PASS） | 手语 gloss / 指语 / 词典导入校验通用工具 | `plugins/sign-language-3d-kit/` |
| `case-role-debate` | SwarmSkill | 蜂群专案组：6 角色独立研判 + 主持裁决（争议/共识/待核实/下一步），强反幻觉引用 | 多角色辩论/研判/审查类协作模板 | `swarm-skills/case-role-debate/` |
| `case-autopilot-orchestration` | Skill | Auto-Pilot：一句话→规划 1~4 步只读能力→真实执行→汇总报告+审计；禁止写操作 | 多能力系统“一句话编排”通用技能 | `skills/case-autopilot-orchestration/` |
| `spacetime-reachability-kit` | Plugin（tools 运行时） | 时空可达性核验（时间/位置解析、速度阈值判定、同现检测；`test_kit.py` 8 PASS） | 轨迹核验/监控串联/时间线分析通用算法工具 | `plugins/spacetime-reachability-kit/` |
| `emergency-signal-localization` | Skill | 应急无线信号定位全流程：扫描上报→多机交叉/指纹/生命探测融合→方位/距离/高差/速度/ARPA→雷达与语义交互（`/sigloc/nl`） | 搜救、消防、室内定位、人员/设备搜寻类 Agent 通用技能 | `skills/emergency-signal-localization/` |
| `signal-localization-kit` | Plugin（tools 运行时） | `rssi_localize` / `fingerprint_match` / `arpa_cpa` / `fusion_tracker` 四个离线算法工具（`test_kit.py` 23 PASS） | RSSI 测距/多站定位/指纹 kNN/CPA-TCPA/稳健融合跟踪通用算法底座 | `plugins/signal-localization-kit/` |
| `police-equipment-orchestration` | Skill | 警用装备智能调度：21 类装备目录/语义指令/白名单校验/蜂群任务/健康巡检/信号定位与证据线索待办联动 | 警用、应急、多设备智能体通用调度技能 | `skills/police-equipment-orchestration/` |
| `equipment-swarm-kit` | Plugin（tools 运行时） | `equip_catalog` / `equip_plan` / `equip_sim` / `equip_linkage` / `equip_health` 五个离线工具（`test_kit.py` 19 PASS） | 多设备智能体规划/白名单/仿真/健康/联动草稿通用底座 | `plugins/equipment-swarm-kit/` |

## 二、各资产简介与入口

### 1. legal-deadline-cn（Skill）

一句话：按《刑事诉讼法》《人民警察法》《治安管理处罚法》等规定，把“措施 + 起算时间”换算成各节点截止时间与分级预警。

- 入口：`skills/legal-deadline-cn/SKILL.md`
- 代码：`skills/legal-deadline-cn/scripts/deadline.py`（CLI + `compute(measure, start_datetime, **opts)`）
- 规则依据：`skills/legal-deadline-cn/references/legal_rules.md`
- 示例：`python scripts/deadline.py --measure criminal_detention --start 2026-12-10T09:00:00 --extend 4 --now 2026-12-19T10:00:00`
- 自测：`python scripts/test_deadline.py` → 23 项断言通过

### 2. hash-chain-audit（Skill）

一句话：为关键操作日志写入 append-only SHA-256 哈希链（JSONL），一键校验并导出可追溯审计报告。

- 入口：`skills/hash-chain-audit/SKILL.md`
- 代码：`skills/hash-chain-audit/scripts/hash_chain.py`
- 子命令：`append` / `verify`（出错退出码 1，给出断裂 seq 与期望/实际哈希）/ `export --out report.json`
- 自测：`python scripts/test_hash_chain.py` → 17 项断言通过（含 payload/action/删行/插行/非法 JSON 篡改检测）

### 3. dossier-six-dim-review（SwarmSkill）

一句话：六类审查专家角色并行审查刑侦卷宗，Leader 合并去重、校准置信度，输出统一 JSON 报告 + Markdown 摘要。

- 入口：`swarm-skills/dossier-six-dim-review/SKILL.md`（frontmatter 含 6 个 `roles`）
- 流程与维度：`swarm-skills/dossier-six-dim-review/references/workflow.md`
- 角色：`procedure-reviewer`、`evidence-reviewer`、`deadline-reviewer`、`document-reviewer`、`consistency-reviewer`、`seven-w-reviewer`
- 以 Markdown 流程规范为主，无运行时代码；输出固定 `human_review_required: true` 护栏

### 4. digital-forensics-kit（Plugin，tools 运行时）

一句话：面向刑侦数字取证的 4 个标准库工具，每个工具均可独立 CLI（`--input ... --output-json ...`）并支持 import。

- 插件元数据：`plugins/digital-forensics-kit/plugin.yaml`（`runtime.type: tools`、`metadata.author: "xizhao-team"`、`compatibility.python: ">=3.9"`）
- 内层清单：`plugins/digital-forensics-kit/digital-forensics-kit/manifest.json`（`package_type: plugin`、`id/version` 与 plugin.yaml 一致、`skills: []`、`rails: []`、`mcps: []`）
- 工具目录：`plugins/digital-forensics-kit/digital-forensics-kit/tools/`
  - `file_hash.py`：SHA-256 / MD5 / 大小 / 修改时间
  - `pcap_summary.py`：经典 PCAP（微秒/纳秒、大小端、Ethernet II/Raw IP/Linux SLL、IPv4 TCP/UDP/ICMP 及基础 IPv6/ARP），`--make-sample` 生成示例 pcap，PCAPNG 明确报错提示
  - `archive_inventory.py`：ZIP/APK 只读清单（条目大小/压缩方式/CRC32/SHA-256），识别 `.so`（含 ABI）、`.dex`、`AndroidManifest.xml`、`META-INF` 签名文件
  - `timestamp_convert.py`：unix 秒/毫秒、Windows FILETIME、Chrome/WebKit、OLE 日期、ISO 时间互转
- 自测：`python plugins/digital-forensics-kit/digital-forensics-kit/tests/test_kit.py` → 24 项断言通过

> 目录约定：外层 `plugins/digital-forensics-kit/plugin.yaml` + 内层目录 `plugins/digital-forensics-kit/digital-forensics-kit/`（目录名必须等于 plugin.yaml 的 `name`），工具代码、manifest 与测试均在内层目录。

### 4b. meeting-audio-transcribe-kit（Plugin，tools 运行时）

一句话：会议录音/现场视频音轨提取 + 语音识别转写的 3 个标准库工具，对应犀照桌面端「会议/审讯 → 会议音轨提取（支持音频/视频）→ 提取转写」与闻简 HarmonyOS 端原生音轨提取（extractWav 解码 PCM WAV 直喂 ASR）的成熟链路。

- 插件元数据：`plugins/meeting-audio-transcribe-kit/plugin.yaml`（`runtime.type: tools`、`metadata.author: "xizhao-team"`、`compatibility.python: ">=3.9"`）
- 内层清单：`plugins/meeting-audio-transcribe-kit/meeting-audio-transcribe-kit/manifest.json`（`package_type: plugin`、3 个工具声明）
- 工具：`extract_audio_wav`（WAV 输入纯 Python 标准库解析混单声道重采样；视频/压缩音频经 ffmpeg：FFMPEG_PATH → imageio_ffmpeg → PATH）、`transcribe_wav`（POST /voice/asr，需 X-Sync-Token）、`meeting_audio_transcribe`（一键管线，输出 text/chars/duration/engine）
- 自测：`python plugins/meeting-audio-transcribe-kit/meeting-audio-transcribe-kit/tests/test_kit.py` → 19 项断言通过（含本地 mock /voice/asr 握手校验）

### 5. xizhao-case-api（Connector）

一句话：把犀照本机 REST 服务（8766 主 API）标准化为 openJiuwen 连接器，配置 `base_url + sync_token` 即可在任意 Agent 中读写案件业务能力。

- 元数据：`connectors/xizhao-case-api/connector.yaml`（`kind: connector` + `config` / `capabilities`）
- 机器清单：`connectors/xizhao-case-api/manifest.json`（`package_type: connector` + 9 个标准动作 + `config_schema`）
- 实现：`connectors/xizhao-case-api/connector.py`（`XizhaoCaseConnector`：`health/login/list_cases/case_overview/agent_chat/agent_run/reflect/add_todo/usage/request/invoke`，纯 Python 标准库）
- 离线自测：`python connectors/xizhao-case-api/test_connector.py` → `OK 14 assertions passed`（内置 mock HTTP 服务，验证双令牌头、401 鉴权失败、各动作路径/参数/响应解析与 `invoke` 分发）
- 复用：复制目录修改 `connector.yaml/manifest.json` 动作表与 `connector.py` 中业务方法路径，即可接入任意 REST 系统。

### 6. legal-case-reviewer（Expert）

一句话：刑侦卷宗法制审核辅助专家（单专家六维全审），输出结构化问题清单，强调“不定罪、不测谎、不编造法条、人工复核”。

- 元数据/清单：`experts/legal-case-reviewer/expert.yaml`、`manifest.json`（`package_type: expert`，含 `input_schema` / `output_schema` / `rails`）
- 角色定义：`experts/legal-case-reviewer/EXPERT.md`（frontmatter `kind: expert` + 能力范围、硬约束、工作流程、输入输出示例、依赖 Skill/Connector）
- 示例：`examples/input.json`、`examples/output.json`（模拟脱敏案件 A2026-00001 的完整输入输出）

### 7. case-six-dim-team（Expert Team）

一句话：1 名法制科长 Lead + 6 名领域专家（程序/证据/期限/文书/一致性/七何要素）并行审查并合并校准的协作专家团。

- 元数据/清单：`expert-teams/case-six-dim-team/team.yaml`、`manifest.json`（`package_type: expert-team`，含 leader/members/role_file/protocol/related_assets）
- 团队说明：`expert-teams/case-six-dim-team/TEAM.md`（分工表、协作协议、统一交接 Schema、合并与置信度规则、护栏）
- 成员角色（7 份）：`members/lead-legal-chief.md` 与 `members/{procedure,evidence,deadline,document,consistency,seven-w}-reviewer.md`
- 示例：`examples/handoff_example.json`（专家交接示例）、`examples/final_report_example.md`（Lead 合并后的审查报告示例）
- 与 SwarmSkill `dossier-six-dim-review` 角色定义一致，可直接配合 WorkSwarm/JiuwenSwarm 或犀照适配桥 `run_six_dim_review` 使用。

### 目录树

```
生态资产贡献/
├── README.md
├── issue_pr草稿.md
├── skills/
│   ├── legal-deadline-cn/
│   │   ├── SKILL.md
│   │   ├── references/
│   │   │   └── legal_rules.md
│   │   └── scripts/
│   │       ├── deadline.py
│   │       └── test_deadline.py
│   └── hash-chain-audit/
│       ├── SKILL.md
│       └── scripts/
│           ├── hash_chain.py
│           └── test_hash_chain.py
├── swarm-skills/
│   └── dossier-six-dim-review/
│       ├── SKILL.md
│       └── references/
│           └── workflow.md
└── plugins/
    └── digital-forensics-kit/
        ├── plugin.yaml
        └── digital-forensics-kit/
            ├── manifest.json
            ├── tools/
            │   ├── file_hash.py
            │   ├── pcap_summary.py
            │   ├── archive_inventory.py
            │   └── timestamp_convert.py
            └── tests/
                └── test_kit.py
├── connectors/
│   └── xizhao-case-api/
│       ├── connector.yaml
│       ├── manifest.json
│       ├── connector.py
│       ├── test_connector.py
│       └── README.md
├── experts/
│   └── legal-case-reviewer/
│       ├── expert.yaml
│       ├── manifest.json
│       ├── EXPERT.md
│       └── examples/
│           ├── input.json
│           └── output.json
└── expert-teams/
    └── case-six-dim-team/
        ├── team.yaml
        ├── manifest.json
        ├── TEAM.md
        ├── members/
        │   ├── lead-legal-chief.md
        │   ├── procedure-reviewer.md
        │   ├── evidence-reviewer.md
        │   ├── deadline-reviewer.md
        │   ├── document-reviewer.md
        │   ├── consistency-reviewer.md
        │   └── seven-w-reviewer.md
        └── examples/
            ├── handoff_example.json
            └── final_report_example.md
```

### 9. 第四批精炼原创（2026-12-24 提交 Agentic Hub，已通过审核并上线）

| 资产 | 类型 | 链接 |
| --- | --- | --- |
| `sign-language-3d-avatar` 手语 3D 数字人（句子级手语译写与演示） | Skill | https://agentichub.openjiuwen.com/skills/00d6c79dfc5b42d99d1d0bba34fbeb86 |
| `sign-language-3d-kit` 手语 3D 数字人工具包 | Plugin | https://agentichub.openjiuwen.com/assets/b701ac5b9555400198c0cfddd978d52b |
| `case-role-debate` 蜂群专案组（多角色协同研判裁决） | SwarmSkill | https://agentichub.openjiuwen.com/skills/fda6be33880d4074818be4a15aacb789 |
| `case-autopilot-orchestration` Auto-Pilot 跨模块编排 | Skill | https://agentichub.openjiuwen.com/skills/50c27261cbed47d7bfe852791d89cb80 |
| `spacetime-reachability-kit` 时空可达性核验工具包 | Plugin | https://agentichub.openjiuwen.com/assets/1db000b7d0964e1b8dace79ab345b578 |

本地自测：`plugins/sign-language-3d-kit/sign-language-3d-kit/tests/test_kit.py` 18 PASS；`plugins/spacetime-reachability-kit/spacetime-reachability-kit/tests/test_kit.py` 8 PASS。
### 10. 第五批原创（2026-12-24 提交 Agentic Hub，2026-12-25 审核通过上线）

| 资产 | 类型 | 链接 |
| --- | --- | --- |
| `emergency-signal-localization` 应急无线信号定位（星闪/蓝牙/Wi-Fi 多机交叉 · 生命探测 · ARPA 预测） | Skill | https://agentichub.openjiuwen.com/skills/19532d875b404935af52cae785b82de9 |
| `signal-localization-kit` 应急无线信号定位工具包（RSSI 测距/多站交叉 · 指纹 kNN · ARPA 预测） | Plugin | https://agentichub.openjiuwen.com/assets/2eacbf0010134b808b4e5182a7298d7a |

本地自测：`plugins/signal-localization-kit/signal-localization-kit/tests/test_kit.py` 23 PASS（RSSI 双站/镜像歧义/多站 WLS/锚点校准/异常输入、指纹 kNN 命中/拒判、ARPA 速度/CPA/TCPA/风险、fusion_tracker 多采样中值/离群剔除/墙体补偿/硬件测距/先验融合、manifest 校验）。

**v1.1.0 升级（2026-12-24 提交，2026-12-25 审核通过上线）**：`emergency-signal-localization` 与 `signal-localization-kit` 同步升级——后端新增时域中值多采样、RANSAC/Huber 稳健剔除、墙体/障碍衰减迭代（`/sigloc/barrier(s)`）、网格贝叶斯融合与连续跟踪轨迹、硬件测距（`ranges`，WiFi RTT/UWB/星闪）、边走边采自动指纹（`auto_fp`）、目标候选评分与历史关联、语义指令扩展（barriers/fingerprints/anchors）；犀照雷达新增墙体/轨迹/剔除台站与报告导出，命令总线支持全双工语音直达求解（`XzSigLoc.voiceSolve`）；闻简新增自适应扫描时长、连续扫描跟踪与自动指纹开关；备用包安装器已更新为最新 HAP 并安装至手机与鸿蒙电脑。



### 11. 第六批原创（2026-12-24 提交 Agentic Hub，2026-12-25 审核通过上线）

| 资产 | 类型 | 链接 |
| --- | --- | --- |
| `police-equipment-orchestration` 警用装备智能调度（21 类装备 · 语义控制 · 蜂群任务 · 全流程联动） | Skill | https://agentichub.openjiuwen.com/skills/a2ae33725bad4bea9cb354ae088ad2d4 |
| `equipment-swarm-kit` 警用装备智能中枢工具包（21 类目录 · 白名单规划 · 仿真 · 健康巡检 · 全流程联动） | Plugin | https://agentichub.openjiuwen.com/assets/8eb6e6c1303b42a5a7962db4fee838ac |

本地自测：`plugins/equipment-swarm-kit/equipment-swarm-kit/tests/test_kit.py` 19 PASS（21 类目录/动作白名单、蜂群规划设备选择与缺装备跳过、显式步骤参数净化、虚拟仿真与白名单拒绝、结果→生命点/证据/线索/待办联动草稿、健康巡检离线/低电量/指令积压/告警、manifest 校验）；与犀照 `c_app/xz_equip.c` 的 `/equip/*` 接口契约一致，真实后端 v2/v3 回归全部通过。

## 三、本地测试命令（Windows / git-bash）

```bash
cd "E:/yixiang/犀照_完整交付/openJiuwen复赛提交/生态资产贡献"

# 1) 期限计算（23 项）
PYTHONIOENCODING=utf-8 python skills/legal-deadline-cn/scripts/test_deadline.py

# 2) 哈希链审计（17 项）
PYTHONIOENCODING=utf-8 python skills/hash-chain-audit/scripts/test_hash_chain.py

# 3) 数字取证工具包（24 项）
PYTHONIOENCODING=utf-8 python plugins/digital-forensics-kit/digital-forensics-kit/tests/test_kit.py

# 3b) 会议音轨提取与转写工具包（19 项）
PYTHONIOENCODING=utf-8 python plugins/meeting-audio-transcribe-kit/meeting-audio-transcribe-kit/tests/test_kit.py

# 4) 刑侦办案 API 连接器（14 项，内置 mock HTTP 服务）
PYTHONIOENCODING=utf-8 python connectors/xizhao-case-api/test_connector.py

# 5) 生态适配桥自测（11 项）
PYTHONIOENCODING=utf-8 python ../integration/openjiuwen/xizhao_bridge.py --self-test
```

建议在 Windows 终端设置 `PYTHONIOENCODING=utf-8`（或 `chcp 65001`），避免中文输出编码问题。

## 四、发布到 openJiuwen Agentic Hub 的步骤

> 以下操作以官方最新文档/页面为准；如 CLI 子命令名称有差异，以 `skillhub --help` 显示为准。

### 发布前通用检查清单

1. **目录**：Skill 以文件夹为单位（根目录含 `SKILL.md`）；SwarmSkill 同理（`kind: swarm-skill`）；Plugin 使用外层 `plugin.yaml` + 同名内层目录（含 `manifest.json`）。
2. **版本号**：统一使用 `x.y.z` 三段式（如 `1.0.0`），SKILL.md 的 `version` 与 plugin.yaml / manifest.json 中的版本必须一致。
3. **YAML 字符串加引号**：含中文、冒号、`>`、`*`、纯数字或版本样式的字段一律加双引号，例如 `version: "1.0.0"`、`compatibility: { python: ">=3.9" }`、`metadata: { author: "xizhao-team" }`；避免 `author: 12345`、`version: 1.0` 被 YAML 解析为数字，或 `description` 含 `:` 导致解析失败。
4. **Windows 路径**：在 git-bash 中使用正斜杠或加引号（如 `"E:/yixiang/.../legal-deadline-cn"`），避免中文/空格路径被截断；在 PowerShell 中路径含空格或中文时同样需要引号。
5. **许可证**：发布前按 Apache-2.0 附带 LICENSE；在 Hub 页面的许可证字段选择 Apache-2.0。
6. **脱敏**：示例数据不得包含真实个人信息；期限计算技能须保留免责声明与“以现行法律法规为准”的提示。

### 方式 A：网页端发布（推荐用于 Skill / SwarmSkill）

1. 登录 openJiuwen Agentic Hub，进入“发布 / 贡献 → Skill（技能）”页面（SwarmSkill 选择对应的 Swarm/多智能体技能分类）。
2. 选择“从本地文件夹发布”，**直接选择整个资产文件夹**（例如 `skills/legal-deadline-cn`），不要只选 `SKILL.md` 单个文件（脚本与 `references/` 需要随目录一起上传）。
3. 核对/填写表单：名称（小写连字符，如 `legal-deadline-cn`）、显示名（中文）、版本号按 `主.次.修订` 填写（如 `1.0.0`）、标签、许可证（Apache-2.0）、简介与使用说明。
4. 提交前确认 Hub 解析出的 frontmatter 各字段类型正确（version 为字符串、tags 为数组、SwarmSkill 的 roles 为含 name/description 的列表）；如页面提示 YAML 解析错误，回到文件给对应字段加引号。
5. 提交审核，审核通过后记录资产链接并回填到团队材料索引。

### 方式 B：CLI 发布（适合批量与 CI）

1. 安装并登录官方 `skillhub` CLI（以官方仓库说明为准），确认 `skillhub --version` 可用。
2. 在 git-bash 中进入资产目录或从上级目录指定路径（Windows 注意使用引号包裹含中文的路径，建议使用正斜杠）：
   ```bash
   cd "E:/yixiang/犀照_完整交付/openJiuwen复赛提交/生态资产贡献/skills/legal-deadline-cn"
   skillhub --help            # 查看当前版本支持的发布子命令与参数
   # 示例（具体子命令以 --help 为准）：
   # skillhub publish . --version 1.0.0
   ```
3. 发布前可先用 CLI 的校验/试运行能力（如有 `validate` / `--dry-run`）检查 `SKILL.md` 的 frontmatter 与版本号格式。
4. Plugin（`digital-forensics-kit`）按 Hub 的插件发布入口上传 `plugins/digital-forensics-kit` 外层目录（包含 `plugin.yaml` 与同名内层目录），确保内层 `manifest.json` 的 `version` 与 `plugin.yaml` 完全一致；如 CLI 不直接支持 Plugin 上传，则在网页端选择插件类型按同一目录结构上传。
5. 发布完成后，将各资产的 Hub 链接回填到本 README 的“发布记录”表与团队提交索引。

### 发布记录（openJiuwen Agentic Hub，2026-12-21 已通过审核，全部发布上线）

| 资产 | 类型 | Hub 资产链接 | 版本 | 日期 |
| --- | --- | --- | --- | --- |
| `legal-deadline-cn` | Skill | https://agentichub.openjiuwen.com/skills/822e827f573349c19a216465acc08d25 | 1.0.0 | 2026-12-20 |
| `hash-chain-audit` | Skill | https://agentichub.openjiuwen.com/skills/3c4ae8a51ec74f209108ca4a5dc420f4 | 1.0.0 | 2026-12-20 |
| `dossier-six-dim-review` | SwarmSkill | https://agentichub.openjiuwen.com/skills/dfaa97958fe248efb76cdd0bc0356368 | 1.0.0 | 2026-12-20 |
| `digital-forensics-kit` | Plugin | https://agentichub.openjiuwen.com/assets/4fc1bd245107453587b57c5e2d4f08bc | 1.0.0 | 2026-12-20 |
| `meeting-audio-transcribe-kit` | Plugin | https://agentichub.openjiuwen.com/assets/1f6d15a648c649a99080174d7d756453 | 1.0.0 | 2026-12-20 |
| `xizhao-case-api` | Connector | https://agentichub.openjiuwen.com/assets/9667120640f14d18b1a7b4d569c67af1 | 1.0.0 | 2026-12-20 |
| `legal-case-reviewer` | Expert | https://agentichub.openjiuwen.com/assets/b537c1a80edf497187b7a13917921b29 | 1.0.0 | 2026-12-20 |
| `case-six-dim-team` | Expert Team | https://agentichub.openjiuwen.com/assets/fc6c1c28f6ba4fdb83479f28c792bb38 | 1.0.0 | 2026-12-20 |



## 五、合规声明

- `legal-deadline-cn` 输出仅为办案期限辅助参考，不构成法律意见；法条序号与内容以现行有效法律法规为准，使用前须人工复核。
- `dossier-six-dim-review` 仅为卷宗质量评查辅助流程，AI 输出不替代司法人员判断，全部结论须人工复核；不得虚构法条与证据，引用必须可回溯。
- `digital-forensics-kit` 与 `hash-chain-audit` 仅提供技术性数据摘要与完整性校验能力，不构成电子数据鉴定意见；高对抗场景建议对外部锚定链尾哈希或委托具备资质的鉴定机构。
- `legal-case-reviewer` 与 `case-six-dim-team` 输出为辅助审核意见，固定包含 `human_review_required: true`，不构成定性/定罪结论，须由法制民警与办案人员人工复核。
- `xizhao-case-api` 仅作为标准化连接层，令牌通过配置/环境变量注入，示例中不含真实密钥；离线自测使用本地 mock 服务。

## 社区 Issue / PR（openJiuwen-ai/skillhub 与 openJiuwen-ai/jiuwenswarm，2026-12-20 已提交）

| 类型 | 内容 | 链接 |
| --- | --- | --- |
| Issue #366 | skillhub/agentichub CLI 在 Windows 下的路径写法、版本号约束与发布前预检说明 | https://github.com/openJiuwen-ai/skillhub/issues/366 |
| Issue #367 | SKILL.md / plugin.yaml 模板与发布前预检增加 YAML 字符串加引号提醒与校验 | https://github.com/openJiuwen-ai/skillhub/issues/367 |
| PR #370 | docs(zh): 补充 YAML 字符串引号规范、Windows 发布示例与发布前自检清单 | https://github.com/openJiuwen-ai/skillhub/pull/370 |
| Issue #368 | Connector 资产标准化 manifest actions 表与 --self-test 离线自测约定 | https://github.com/openJiuwen-ai/skillhub/issues/368 |
| PR #371 | docs(zh): 补充 Expert / Expert Team 资产模板与统一交接 Schema 约定 | https://github.com/openJiuwen-ai/skillhub/pull/371 |
| Issue #369 | 资产发布校验与文档提示：SwarmSkill roles[].id 必填、外层/内层版本一致、网页端选择整个目录 | https://github.com/openJiuwen-ai/skillhub/issues/369 |
| Issue #16396 | （openJiuwen-ai/jiuwenswarm）[Windows] stdio MCP 子进程默认 GBK 输出导致连接失败（UnicodeDecodeError → mcp server add failed），建议文档补充 UTF-8 环境变量与示例 | https://github.com/openJiuwen-ai/jiuwenswarm/issues/16396 |
| PR #16397 | （openJiuwen-ai/jiuwenswarm）docs(mcp): 补充 Windows stdio UTF-8 编码说明并新增纯标准库 MCP 示例 examples/mcp_xizhao_case_api（CLA 已通过） | https://github.com/openJiuwen-ai/jiuwenswarm/pull/16397 |
| Issue #388 | 插件（agent-plugin）tools[] 两种声明方式与发布前校验 | https://github.com/openJiuwen-ai/skillhub/issues/388 |
| PR #389 | docs(zh): Agent 资产文档补充插件 tools[] 两种声明方式与多工具插件发布前自检清单 | https://github.com/openJiuwen-ai/skillhub/pull/389 |
| Issue #393 | POST /api/v1/plugins 提交 Skill/SwarmSkill 时 display_name 回显为 asset_name | https://github.com/openJiuwen-ai/skillhub/issues/393 |
| PR #394 | docs(zh): 新增「资产发布自检清单」（打包布局/自测/提交校验） | https://github.com/openJiuwen-ai/skillhub/pull/394 |

### 真实代码 Issue / PR（2026-12-24，8 Issue + 9 PR，非文档，均含代码与单测）

| 类型 | 内容 | 链接 |
| --- | --- | --- |
| PR #397 | （skillhub）fix(publish): Skill 发布保留 display_name（Fixes #393） | https://github.com/openJiuwen-ai/skillhub/pull/397 |
| Issue #398 / PR #399 | （skillhub）plugin.yaml / SKILL.md frontmatter 重复 YAML 键拒绝并给行号 | https://github.com/openJiuwen-ai/skillhub/pull/399 |
| Issue #400 / PR #401 | （skillhub）manifest.json / mcp.json / plugin.yaml 接受 UTF-8 BOM | https://github.com/openJiuwen-ai/skillhub/pull/401 |
| Issue #402 / PR #403 | （skillhub）validate() YAML 标量类型不匹配提示与加引号示例 | https://github.com/openJiuwen-ai/skillhub/pull/403 |
| Issue #404 / PR #405 | （skillhub）导入 JSON 接受 UTF-8 BOM | https://github.com/openJiuwen-ai/skillhub/pull/405 |
| Issue #406 / PR #407 | （skillhub）SKILL.md frontmatter 围栏严格解析与服务端一致 | https://github.com/openJiuwen-ai/skillhub/pull/407 |
| Issue #4392 / PR #4393 | （agent-core）StdioClient encoding 透传 + Windows UTF-8 默认 | https://github.com/openJiuwen-ai/agent-core/pull/4393 |
| Issue #4394 / PR #4395 | （agent-core）manifest.json / mcp.json 接受 UTF-8 BOM | https://github.com/openJiuwen-ai/agent-core/pull/4395 |
| Issue #17053 / PR #17054 | （jiuwenswarm）Windows ACP 子进程默认 Python UTF-8（profile env 可覆盖） | https://github.com/openJiuwen-ai/jiuwenswarm/pull/17054 |

### GitCode（AtomGit 主仓）镜像（2026-12-20 已同步，账号 xiangdanglan）

- openJiuwen/skillhub：Issue #336–#339（https://atomgit.com/openJiuwen/skillhub/issues/336 等，对应 GitHub #366–#369）；PR !383（https://atomgit.com/openJiuwen/skillhub/merge_requests/383，对应 #370）、PR !384（https://atomgit.com/openJiuwen/skillhub/merge_requests/384，对应 #371）
- openJiuwen/jiuwenswarm：Issue #8672（https://atomgit.com/openJiuwen/jiuwenswarm/issues/8672，对应 #16396）；PR !12900（https://atomgit.com/openJiuwen/jiuwenswarm/merge_requests/12900，对应 #16397）
