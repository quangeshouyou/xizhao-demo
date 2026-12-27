# hub-packs · Agentic Hub 原生包（agent-template / agent-mcp / agent-group）

本目录是已提交 openJiuwen Agentic Hub 的 3 个「原生包」形态资产（根级 `manifest.json` 声明 `package_type`），
与上层的 `experts/`、`connectors/`、`expert-teams/` 源目录内容一致（均为 2026-12-27/28 提交的最新版本），仅按 Hub 原生包格式整理：

| 目录 | Hub 类型（package_type） | 资产名 | 资产链接 |
| --- | --- | --- | --- |
| `legal-case-reviewer/` | `agent_template` | legal-case-reviewer | https://agentichub.openjiuwen.com/assets/b537c1a80edf497187b7a13917921b29 |
| `xizhao-case-api/` | `mcp`（agent-mcp） | xizhao-case-api | https://agentichub.openjiuwen.com/assets/9667120640f14d18b1a7b4d569c67af1 |
| `case-six-dim-team/` | `agent_group` | case-six-dim-team | https://agentichub.openjiuwen.com/assets/fc6c1c28f6ba4fdb83479f28c792bb38 |

说明：
- `legal-case-reviewer`：`manifest.json` + `persona/legal-case-reviewer.md`（Expert 单专家，带 `human_review_required` 护栏）。
- `xizhao-case-api`：`manifest.json` + `mcp.json` + `connector_mcp.py`（MCP stdio 服务器，10 个工具）+ `connector.py` + `token-schema.json`（`fields[]` 表单：同步令牌 / 后端地址），无任何真实密钥。
- `case-six-dim-team`：`manifest.json` + `agents/leader` + 6 名领域专家 `agents/*/persona.md` + `skills/dossier-six-dim-review/SKILL.md`。
- 其余 5 项（2 Skill / 1 SwarmSkill / 2 Plugin）以市场外层（`plugin.yaml` + 内层目录）形式提交，源目录为上层 `skills/`、`swarm-skills/`、`plugins/`。

发布状态（截至 2026-12-29）：28 项资产全部处于上线状态（新版本 19 项已通过、9 项审核中，0 被拒；其中本目录 3 个原生产品 `legal-case-reviewer` 新版本 1.0.1 已通过，`xizhao-case-api` 1.0.1 与 `case-six-dim-team` 1.0.1 审核中，旧版本持续可用）；资产链接与审核记录见 `../../ecosystem_report.md`。
