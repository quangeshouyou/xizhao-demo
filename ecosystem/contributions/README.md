# 犀照 · 刑侦全流程 AI 办案中枢 —— openJiuwen 生态资产（28 项，2026-12-28 最新版）

> 参赛团队：犀照_刑侦全流程AI办案中枢（xizhao-team）　|　适用赛事：openJiuwen 复赛 · 生态资产贡献
> 本目录为已发布到 **openJiuwen Agentic Hub** 的 28 项生态资产源码副本（与最新提交版本一致）：
> **Skill × 9、SwarmSkill × 4、Plugin（tools 运行时）× 12、Connector × 1、Expert × 1、Expert Team × 1**，覆盖官方全部六类。
> 全部为纯 Python 标准库实现或结构化规范（SwarmSkill / Expert / Expert Team），可离线运行、可本地自测。
> 资产链接、审核状态与社区 Issue/PR（累计 29 条）见 `../ecosystem_report.md`。

许可证：**Apache-2.0**（各资产元数据已标注 `license: "Apache-2.0"`；本目录随附 `LICENSE` 与 `NOTICE`）。

## 一、28 项资产总览（含 2026-12-27/28 提交的最新版本号）

### Skill（9）

| 资产名 | 版本 | 用途 | 目录 |
| --- | --- | --- | --- |
| `case-autopilot-orchestration` | 1.0.1 | Auto-Pilot：一句话→规划 1~4 步只读能力→真实执行→汇总报告（禁止写操作） | `skills/case-autopilot-orchestration/` |
| `emergency-signal-localization` | 1.1.1（Hub 已过审版本 1.1.4） | 应急无线信号定位（星闪 / 蓝牙 / Wi-Fi）：RSSI→距离、双机圆交会 / 多站定位、ARPA | `skills/emergency-signal-localization/` |
| `hash-chain-audit` | 1.0.1 | append-only SHA-256 哈希链留痕与校验（append / verify / export） | `skills/hash-chain-audit/` |
| `legal-deadline-cn` | 1.0.1 | 中国刑事办案期限计算与 T-72h/T-24h/T-12h/T-4h 分级预警 | `skills/legal-deadline-cn/` |
| `photo3d-scene-reconstruction` | 1.0.1 | 现场照片 3DGS 重建流程（多视角拍摄 → 重建 → 校验） | `skills/photo3d-scene-reconstruction/` |
| `police-equipment-orchestration` | 1.0.1 | 21 类警用装备智能调度（规划 / 蜂群任务 / 回执 / 联动） | `skills/police-equipment-orchestration/` |
| `sign-language-3d-avatar` | 1.1.0 | 手语 3D 数字人：中文→手语 gloss→逐词手语演示 + 指语回退 | `skills/sign-language-3d-avatar/` |
| `surveillance-video-investigation` | 1.0.1 | 监控视频调查分析（人员 / 车辆 / 行为事件 / 跨镜串联） | `skills/surveillance-video-investigation/` |
| `testimony-scene-examination` | 1.0.1 | 言景核验：证人证言 × 3D 现场物理一致性核验 | `skills/testimony-scene-examination/` |

### SwarmSkill（4）

| 资产名 | 版本 | 用途 | 目录 |
| --- | --- | --- | --- |
| `case-role-debate` | 1.0.1 | 蜂群专案组：6 角色独立研判 + 主持裁决（争议 / 共识 / 待核实 / 下一步） | `swarm-skills/case-role-debate/` |
| `case-swarm-investigation` | 1.0.1 | 蜂群专案侦查多角色协作流程 | `swarm-skills/case-swarm-investigation/` |
| `dossier-six-dim-review` | 1.0.1 | 卷宗六维审查多智能体协作（程序 / 证据 / 期限 / 文书 / 一致性 / 七何要素） | `swarm-skills/dossier-six-dim-review/` |
| `dossier-six-dim-review-swarm` | 1.0.1 | 卷宗六维审查蜂群版（多角色并行 + Lead 合并校准） | `swarm-skills/dossier-six-dim-review-swarm/` |

### Plugin（tools 运行时，12）

| 资产名 | 版本 | 用途 | 目录 |
| --- | --- | --- | --- |
| `case-insight-kit` | 1.0.1 | 案件健康度评分 + 跨案串并 + 假设排序工具包 | `plugins/case-insight-kit/` |
| `case-memory-kit` | 1.0.1 | 案件长期记忆索引 / 检索 / 冲突裁决工具包 | `plugins/case-memory-kit/` |
| `digital-forensics-kit` | 1.0.1 | 数字取证基础工具包（file_hash / pcap_summary / archive_inventory / timestamp_convert） | `plugins/digital-forensics-kit/` |
| `equipment-swarm-kit` | 1.0.1 | 警用装备中枢工具包（catalog / plan / sim / linkage / health） | `plugins/equipment-swarm-kit/` |
| `meeting-audio-transcribe-kit` | 1.0.1 | 会议音轨提取 + 转写管线工具包 | `plugins/meeting-audio-transcribe-kit/` |
| `photo3d-recon-kit` | 1.0.1 | 照片 3DGS 重建工具包 | `plugins/photo3d-recon-kit/` |
| `scene-semantic-kit` | 1.0.1 | 现场 3D 语义智能工具包（语义标注 / 区域 / 场景理解） | `plugins/scene-semantic-kit/` |
| `sign-language-3d-kit` | 1.1.0 | 手语 3D 数字人工具包（validate_gloss / fingerspell / dict_validate） | `plugins/sign-language-3d-kit/` |
| `signal-localization-kit` | 1.1.1 | 应急信号定位工具包（rssi_localize / 指纹 / ARPA 等） | `plugins/signal-localization-kit/` |
| `spacetime-reachability-kit` | 1.0.1 | 时空可达性核验工具包（时间/位置解析、速度阈值、同现检测） | `plugins/spacetime-reachability-kit/` |
| `surveil-video-analysis-kit` | 1.0.1 | 监控视频分析工具包 | `plugins/surveil-video-analysis-kit/` |
| `testimony-scene-verifier` | 1.0.1 | 言景核验工具包（证言断言 × 3D 现场遮挡/距离/位置核验） | `plugins/testimony-scene-verifier/` |

### Connector / Expert / Expert Team（3）

| 资产名 | 类型 | 版本 | 用途 | 目录 |
| --- | --- | --- | --- | --- |
| `xizhao-case-api` | Connector（mcp） | 1.0.1 | 封装犀照本机 8766 API（健康/登录/案件/对话/Agent/复核/待办/用量 + 通用 request） | `connectors/xizhao-case-api/` |
| `legal-case-reviewer` | Expert（agent_template） | 1.0.1 | 刑侦卷宗法制审核专家（六维审阅，输出结构化问题清单与建议） | `experts/legal-case-reviewer/` |
| `case-six-dim-team` | Expert Team（agent_group） | 1.0.1 | 法制科长 Lead + 6 名领域专家并行审查、统一交接 Schema、合并校准 | `expert-teams/case-six-dim-team/` |

`hub-packs/` 为 3 个 Hub 原生包（`legal-case-reviewer` / `xizhao-case-api` / `case-six-dim-team`）的按 Hub 原生格式整理的副本，内容与对应源目录一致（见 `hub-packs/README.md`）。

## 二、目录约定

- Skill：`skills/<name>/SKILL.md`（+ scripts/ references/ tests/）
- SwarmSkill：`swarm-skills/<name>/SKILL.md`（frontmatter 声明角色与流程）
- Plugin：外层 `plugins/<name>/plugin.yaml`（Hub 市场元数据）+ 内层 `plugins/<name>/<name>/manifest.json` + `tools/` + `tests/`
- Connector：`connectors/<name>/`（`connector.yaml` + `manifest.json` + `connector.py` + `token-schema.json`）
- Expert：`experts/<name>/`（`expert.yaml` + `manifest.json` + `EXPERT.md` + `examples/`）
- Expert Team：`expert-teams/<name>/`（`team.yaml` + `manifest.json` + `TEAM.md` + `members/` + `examples/`）

## 三、本地自测与运行

- 各 Plugin 目录内 `tests/test_kit.py`、各 Skill `scripts/test_*.py`、Connector `test_connector.py` 均可直接运行（`python tests/test_kit.py`），全部离线通过。
- 适配桥与 openJiuwen 真实运行示例见 `../integration/openjiuwen/`（`xizhao_bridge.py --self-test` 11 项通过；`openjiuwen_xizhao_demo.py` ReActAgent 真实运行；JiuwenSwarm 集群模式 7 成员 / 7 任务）。

## 四、发布状态（截至 2026-12-29）

- Agentic Hub 28 项资产全部处于上线状态；2026-12-27/28 提交的新版本中 **19 项已通过审核生效**（`case-autopilot-orchestration`、`case-role-debate`、`case-swarm-investigation`、`dossier-six-dim-review`、`dossier-six-dim-review-swarm`、`emergency-signal-localization` 1.1.4、`equipment-swarm-kit`、`hash-chain-audit`、`legal-case-reviewer`、`legal-deadline-cn`、`meeting-audio-transcribe-kit`、`photo3d-recon-kit`、`photo3d-scene-reconstruction`、`police-equipment-orchestration`、`scene-semantic-kit`、`sign-language-3d-avatar`、`sign-language-3d-kit`、`surveillance-video-investigation`、`testimony-scene-examination`），**9 项审核中**（`case-insight-kit`、`case-memory-kit`、`case-six-dim-team`、`digital-forensics-kit`、`signal-localization-kit` 1.1.1、`spacetime-reachability-kit`、`surveil-video-analysis-kit`、`testimony-scene-verifier`、`xizhao-case-api`），0 项被拒，旧版本保持可用。
- 完整链接、审核记录与社区贡献（29 条 Issue/PR）见 `../ecosystem_report.md`。
