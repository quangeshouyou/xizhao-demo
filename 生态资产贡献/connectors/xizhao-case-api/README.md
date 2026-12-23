# xizhao-case-api —— 犀照刑侦办案 API 连接器（Connector）

> 类型：Connector（标准连接器）　|　版本：1.0.0　|　许可证：Apache-2.0　|　依赖：Python ≥ 3.9 标准库

把**犀照刑侦办案中枢**的本机 REST 服务（8766 主 API）包装为 openJiuwen 生态统一调用的**连接器**：
任意 Agent / WorkSwarm 只需配置地址与令牌，即可读取案件、发起业务对话、运行 18 个业务 Agent、
执行 AI 深度复核与写入办案待办。同时它也是“**任意本地 REST 业务系统 → openJiuwen Connector**”的
可复用模板（替换动作映射即可接入案件管理、工单、CRM、OA 等系统）。

## 1. 解决什么问题（通用性）

- 业务系统多为本机/内网 REST 服务，Agent 侧需要一个**统一、可自描述、可测试**的连接层；
- 鉴权、错误归一、超时、JSON 解析、动作分发、离线自测若每个项目各写一遍，成本高且不一致；
- 本连接器给出最小可用范式：`connector.yaml` + `manifest.json`（动作表）+ 单文件 `connector.py`
  （标准库 HTTP、双令牌头、`invoke(action, **kwargs)` 分发）+ `test_connector.py`（内置 mock 服务器自测）。

## 2. 配置（connector.yaml / 环境变量）

| 配置项 | 环境变量 | 默认值 | 说明 |
|---|---|---|---|
| `base_url` | `XIZHAO_BASE_URL` | `http://127.0.0.1:8766` | 犀照 8766 主 API（Windows/鸿蒙电脑同端口同 API） |
| `sync_token` | `XIZHAO_SYNC_TOKEN` | — | 犀照「设置 → 安全 · 同步令牌」中的 32 位 `X-Sync-Token` |
| `auth_token` | `XIZHAO_AUTH_TOKEN` | —（可先 `login()` 获取） | 登录后令牌 `X-Auth-Token` |
| `timeout` | — | `30` 秒 | 单次请求超时 |

## 3. 动作表（与 manifest.json 一致）

| 动作 | HTTP | 路径 | 说明 |
|---|---|---|---|
| `health` | GET | `/ping` | 健康检查（免鉴权） |
| `login` | POST | `/auth/login` | 登录并缓存 `X-Auth-Token` |
| `list_cases` | GET | `/cases?limit=` | 案件列表 |
| `case_overview` | GET | `/case/overview?case_id=` | 案件总览（人员/证据/文书/期限计数） |
| `agent_chat` | POST | `/agent/chat` | 智能助手对话（可带 `case_id`） |
| `agent_run` | POST | `/agent/run` | 运行指定业务 Agent |
| `reflect` | POST | `/agent/reflect` | 案件 AI 深度复核 |
| `add_todo` | POST | `/agent/todos` | 新增办案待办（同步闻简端） |
| `usage` | GET | `/agent/usage?case_id=` | 案件 Agent 用量 |
| `request` | 任意 | 任意 | 通用 REST 兜底（未封装接口可通过它调用） |

## 4. 使用示例

### Python（在 openJiuwen Agent / WorkSwarm 中）

```python
from connector import XizhaoCaseConnector

c = XizhaoCaseConnector("http://127.0.0.1:8766", sync_token="<X-Sync-Token>")
c.login("admin", "<password>")

print(c.health())
print(c.list_cases(limit=5))
print(c.case_overview("A2026-00001"))
print(c.agent_chat("梳理证据缺口并给出补查建议", case_id="A2026-00001"))
print(c.add_todo("A2026-00001", "补查涉案转账流水", priority="high"))

# 连接器运行时统一分发（action 名见 action_names()）
c.invoke("case_overview", case_id="A2026-00001")
```

### 命令行

```bash
export XIZHAO_SYNC_TOKEN="<X-Sync-Token>"
python connector.py --base http://127.0.0.1:8766 --user admin --password <password> \
    --action cases --limit 5
python connector.py --action overview --case A2026-00001
```

### 离线自测（无需真实服务）

```bash
python test_connector.py
# 期望输出：OK 14 assertions passed
```

## 5. 移植到其他 REST 系统（复用方法）

1. 复制目录并改 `connector.yaml` / `manifest.json` 的 `name`、`actions`；
2. 修改 `connector.py` 中 6–9 个业务方法内的路径与请求体；
3. 保留 `_headers / request / invoke / action_names` 与 mock 自测结构，即可得到同一规范的连接器。

## 6. 目录

```
xizhao-case-api/
├── connector.yaml      # 连接器元数据与配置 Schema
├── manifest.json       # 机器可读清单（package_type: connector + actions）
├── connector.py        # 连接器实现（标准库；含 --self-test）
├── test_connector.py   # 自测入口
└── README.md
```
