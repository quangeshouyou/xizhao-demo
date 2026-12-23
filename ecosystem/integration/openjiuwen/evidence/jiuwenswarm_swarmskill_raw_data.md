# 案件 A2026-00001 全量真实数据底稿

> 数据来源：xizhao-case-api（MCP 只读接口）。本底稿仅做数据读取与留档，不含任何案件评价或结论。
> **声明：本底稿仅作办案辅助，须人工复核。**
> 记录时间：2026-12-21（团队时区 +08:00）
> 读取人：case-data-reader（案件数据读取专员）

---

## 0. 调用记录总览表

| # | 工具名 | 参数 | 调用时间 | 结果 |
|---|---|---|---|---|
| 1 | mcp_xizhao-case-api_list_cases | `{"limit": 50}` | 2026-12-21 21:35 | 成功：返回 4 条案件，含 `A2026-00001`，系统内 id `case_demo_1`，title「威海港口仓库盗窃案」，status TRANSFERRED |
| 2 | mcp_xizhao-case-api_case_overview | `{"case_id": "A2026-00001"}` | 2026-12-21 21:35 | 成功：返回 case / counts / events(10) / evidences(4) / annotation_count=15 等 |
| 3 | mcp_xizhao-case-api_usage | `{"case_id": "A2026-00001"}` | 2026-12-21 21:35 | 成功：空用量（calls=0），by_role/by_model/usage 均为空数组 |
| 4 | mcp_xizhao-case-api_health | `{}` | 2026-12-21 21:35 | 成功：`{"raw": "xizhao-agent ok"}` |
| 5 | mcp_xizhao-case-api_request | `GET /cases/A2026-00001` | 2026-12-21 21:35 | HTTP 404：`{"ok":false,"message":"接口不存在"}` |
| 6 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 7 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/documents` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 8 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/annotations` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 9 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/deadlines` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 10 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/evidences` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 11 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/events` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 12 | mcp_xizhao-case-api_request | `GET /openapi.json` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 13 | mcp_xizhao-case-api_request | `GET /docs` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 14 | mcp_xizhao-case-api_request | `GET /cases` | 2026-12-21 21:35 | 成功：返回 4 条案件（与 list_cases 一致） |
| 15 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/overview` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 16 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/graph` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 17 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/timeline` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 18 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/persons` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 19 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/evidences/ev_demo_1` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 20 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/ai-usage` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 21 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/overview/detail` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 22 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/overview?detail=true` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 23 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/logs` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 24 | mcp_xizhao-case-api_request | `GET /cases/case_demo_1/annotations?limit=100` | 2026-12-21 21:35 | HTTP 404：接口不存在 |
| 25 | mcp_xizhao-case-api_case_overview | `{"case_id": "case_demo_1"}` | 2026-12-21 21:35 | 成功：与 #2 返回完全一致（按系统内 id 复核） |

> 未调用任何写操作工具（add_todo 等）或业务 Agent（agent_run / reflect / agent_chat / login）。
> 所有 `request` 调用均为 `method=GET` 只读。

---

## 1. 案件基本信息（case 对象逐字段）

来源：`mcp_xizhao-case-api_case_overview(case_id=A2026-00001)` 的 `case` 对象（原样 JSON）：

```json
{
  "id": "case_demo_1",
  "case_no": "A2026-00001",
  "type": "THEFT",
  "title": "威海港口仓库盗窃案",
  "status": "TRANSFERRED",
  "severity": "HIGH",
  "owner": "admin",
  "summary": "夜间仓库物资被盗，现场留有足迹与监控片段。",
  "occurred_at": "",
  "created_at": "2026-12-08 14:08:45"
}
```

逐字段说明：

| 字段 | 返回值 | 备注 |
|---|---|---|
| id | case_demo_1 | 系统内 id |
| case_no | A2026-00001 | 案件编号 |
| type | THEFT | 案件类型（原样值，未翻译） |
| title | 威海港口仓库盗窃案 | |
| status | TRANSFERRED | 原样值，未翻译 |
| severity | HIGH | 原样值 |
| owner | admin | |
| summary | 夜间仓库物资被盗，现场留有足迹与监控片段。 | 系统摘要原文 |
| occurred_at | ""（空字符串） | 接口返回为空串，非 null；无具体案发时间 |
| created_at | 2026-12-08 14:08:45 | |

顶层同名字段（case_overview 顶层）原样：

```json
{
  "case_no": "A2026-00001",
  "title": "威海港口仓库盗窃案",
  "status": "TRANSFERRED",
  "case_id": "case_demo_1",
  "created_at": "2026-12-08 14:08:45",
  "evidence_count": 4,
  "person_count": 0,
  "annotation_count": 15
}
```

### list_cases 中该案件的原样条目

```json
{"id": "case_demo_1", "case_no": "A2026-00001", "title": "威海港口仓库盗窃案", "status": "TRANSFERRED"}
```

（list_cases 其余 3 条为其他案件：A2026-00002 端到端演练案件 2026 / A2026-00003 审查验证案件 2026 / A2026-00004 智能语义测试案件89413，不在本底稿范围。）

---

## 2. counts 与顶层计数

`counts` 对象（原样）：

```json
{"evidence": 4, "documents": 3, "persons": 0, "deadlines": 1}
```

顶层计数（原样）：

| 字段 | 值 |
|---|---|
| evidence_count | 4 |
| person_count | 0 |
| annotation_count | 15 |

计数 vs 实际返回明细对照：

| 项目 | 计数 | 本次接口实际返回的明细条数 | 说明 |
|---|---|---|---|
| evidence | 4 | 4 | 一致（`evidences` 数组 4 条） |
| documents | 3 | 0 | counts.documents=3，但 overview **未返回 documents 明细数组**；`GET /cases/case_demo_1/documents` 404 |
| persons | 0 | 0 | 一致（person_count=0；无 persons 数组返回） |
| deadlines | 1 | 0 | counts.deadlines=1，但 overview **未返回 deadlines 明细**；`GET /cases/case_demo_1/deadlines` 404 |
| annotations | annotation_count=15 | 0 | annotation_count=15，但 overview **未返回 annotations 明细**；`GET .../annotations` 404 |
| events | 无计数 | 10（seq 31–39 连续 9 条 + seq 133 1 条） | counts 中无 events 字段；overview 返回 10 条 events |

---

## 3. 证据明细（evidences，共 4 条，原样 JSON）

来源：`case_overview` 的 `evidences` 数组。

```json
[
  {
    "id": "ev_6b1cdf9584446e9810509a02",
    "code": "FILE-73db487f",
    "type": "三维重建",
    "status": "DISCOVERED",
    "description": "现场三维3DGS点云模型（现场.ply）：本地扫描生成的3DGS点云/三维模型文件，用于现场空间与痕迹的立体还原，可作为现场勘查的辅助证据材料。",
    "collected_at": "2026-12-12 13:45:57"
  },
  {
    "id": "ev_6b1cd603096a9bcc3f56f494",
    "code": "FILE-2f86b7c0",
    "type": "三维重建",
    "status": "DISCOVERED",
    "description": "现场三维重建点云模型（3DGS）：本地扫描生成的三维模型/3DGS点云文件，用于现场空间还原与展示。",
    "collected_at": "2026-12-12 13:05:07"
  },
  {
    "id": "ev_6b1cd22405ad197e2b023f52",
    "code": "FILE-30268cad",
    "type": "三维重建",
    "status": "DISCOVERED",
    "description": "现场3DGS三维点云模型：现场扫描生成的三维模型/3DGS点云文件，属于现场勘验或重建类数字资产，可用于现场空间展示与分析。",
    "collected_at": "2026-12-12 12:48:36"
  },
  {
    "id": "ev_demo_1",
    "code": "EV-0001",
    "type": "监控视频",
    "status": "SEALED",
    "description": "东门监控 22:13-22:31 片段",
    "collected_at": "2026-12-08 14:08:45"
  }
]
```

逐条表格：

| # | id | code | type | status | collected_at | description |
|---|---|---|---|---|---|---|
| 1 | ev_6b1cdf9584446e9810509a02 | FILE-73db487f | 三维重建 | DISCOVERED | 2026-12-12 13:45:57 | 现场三维3DGS点云模型（现场.ply）：本地扫描生成的3DGS点云/三维模型文件，用于现场空间与痕迹的立体还原，可作为现场勘查的辅助证据材料。 |
| 2 | ev_6b1cd603096a9bcc3f56f494 | FILE-2f86b7c0 | 三维重建 | DISCOVERED | 2026-12-12 13:05:07 | 现场三维重建点云模型（3DGS）：本地扫描生成的三维模型/3DGS点云文件，用于现场空间还原与展示。 |
| 3 | ev_6b1cd22405ad197e2b023f52 | FILE-30268cad | 三维重建 | DISCOVERED | 2026-12-12 12:48:36 | 现场3DGS三维点云模型：现场扫描生成的三维模型/3DGS点云文件，属于现场勘验或重建类数字资产，可用于现场空间展示与分析。 |
| 4 | ev_demo_1 | EV-0001 | 监控视频 | SEALED | 2026-12-08 14:08:45 | 东门监控 22:13-22:31 片段 |

**证据字段级缺口**（overview 返回的证据对象仅含以下 6 个字段）：id / code / type / status / description / collected_at。
以下常见字段**接口未返回**：存放位置、提取人、提取方法、保管链/流转记录、密封状态说明、数量/重量、鉴定情况、关联人员、关联文书、备注。

---

## 4. 文书明细（documents）

- `counts.documents = 3`（来自 `case_overview` → `counts`）。
- `case_overview` 响应中**未返回 documents 明细数组**（响应顶层键仅有：ok, case, counts, events, evidences, case_no, title, status, case_id, created_at, evidence_count, person_count, annotation_count）。
- 尝试的只读接口：`GET /cases/case_demo_1/documents` → HTTP 404 `{"ok":false,"message":"接口不存在"}`；`GET /cases/A2026-00001` → 404；`GET /cases/case_demo_1` → 404。
- **结论：文书明细接口未返回**（仅知数量 3，文书名称/编号/种类/日期/签名/文号/送达/归档等字段均「接口未返回」）。

---

## 5. 事件 / 时间线明细（events，共 10 条，原样 JSON）

来源：`case_overview` 的 `events` 数组（按接口返回顺序）。

```json
[
  {"seq": 133, "actor": "admin", "kind": "组卷", "detail": "存在缺件", "at": "2026-12-20 17:43:23"},
  {"seq": 39, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:45:57"},
  {"seq": 38, "actor": "闻简", "kind": "文件入库", "detail": "FILE-73db487f", "at": "2026-12-12 13:45:57"},
  {"seq": 37, "actor": "闻简", "kind": "现场标注", "detail": "现场模型参数", "at": "2026-12-12 13:45:54"},
  {"seq": 36, "actor": "闻简", "kind": "现场标注", "detail": "现场环境", "at": "2026-12-12 13:30:17"},
  {"seq": 35, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:05:57"},
  {"seq": 34, "actor": "闻简", "kind": "现场标注", "detail": "现场模型参数", "at": "2026-12-12 13:05:10"},
  {"seq": 33, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:05:07"},
  {"seq": 32, "actor": "闻简", "kind": "文件入库", "detail": "FILE-2f86b7c0", "at": "2026-12-12 13:05:07"},
  {"seq": 31, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 12:48:36"}
]
```

表格：

| seq | actor | kind | detail | at |
|---|---|---|---|---|
| 133 | admin | 组卷 | 存在缺件 | 2026-12-20 17:43:23 |
| 39 | 闻简 | 文件入库 | 3DGS模型入库 | 2026-12-12 13:45:57 |
| 38 | 闻简 | 文件入库 | FILE-73db487f | 2026-12-12 13:45:57 |
| 37 | 闻简 | 现场标注 | 现场模型参数 | 2026-12-12 13:45:54 |
| 36 | 闻简 | 现场标注 | 现场环境 | 2026-12-12 13:30:17 |
| 35 | 闻简 | 文件入库 | 3DGS模型入库 | 2026-12-12 13:05:57 |
| 34 | 闻简 | 现场标注 | 现场模型参数 | 2026-12-12 13:05:10 |
| 33 | 闻简 | 文件入库 | 3DGS模型入库 | 2026-12-12 13:05:07 |
| 32 | 闻简 | 文件入库 | FILE-2f86b7c0 | 2026-12-12 13:05:07 |
| 31 | 闻简 | 文件入库 | 3DGS模型入库 | 2026-12-12 12:48:36 |

时间线备注（仅客观记录）：
- 接口返回顺序并非按 `at` 严格排序：seq 133（2026-12-20）排在首位，其后 seq 39→31 为 2026-12-12 当日 12:48:36 至 13:45:57。
- seq 仅见 31–39 与 133；seq 1–30、40–132 本次接口未返回。
- events 数组仅含 5 个字段（seq / actor / kind / detail / at），无事件 ID、无关联对象字段（如关联 evidence_id / document_id）→「接口未返回」。

---

## 6. 期限 / 人员 / 标注 / 用量

### 6.1 期限（deadlines）
- `counts.deadlines = 1`（`case_overview` → `counts`）。
- `case_overview` **未返回 deadlines 明细**；`GET /cases/case_demo_1/deadlines` → HTTP 404 接口不存在。
- 期限类型、起止日期、是否超期、延长审批等字段：**接口未返回**（仅有数量 1）。

### 6.2 人员（persons）
- `counts.persons = 0`；顶层 `person_count = 0`。
- `case_overview` 未返回 persons 数组；`GET /cases/case_demo_1/persons` → HTTP 404。
- 涉案人员 / 嫌疑人 / 被害人 / 证人 / 办案人 明细：**接口未返回**（计数为 0）。

### 6.3 标注（annotations）
- `annotation_count = 15`（`case_overview` 顶层）。
- `case_overview` **未返回 annotations 明细数组**；`GET /cases/case_demo_1/annotations` 与 `?limit=100` 均 → HTTP 404 接口不存在。
- 标注的坐标/内容/标注人/时间/关联证据等字段：**接口未返回**（仅有数量 15）。
- 相关线索：events 中有 3 条 kind=「现场标注」事件（seq 37「现场模型参数」、seq 36「现场环境」、seq 34「现场模型参数」），金额/内容明细仍「接口未返回」。

### 6.4 用量（usage）
来源：`mcp_xizhao-case-api_usage(case_id=A2026-00001)` 原样：

```json
{
  "by_role": [],
  "by_model": [],
  "usage": [],
  "ok": true,
  "filters": {"case_id": "A2026-00001", "from": "", "to": "", "role": ""},
  "summary": {
    "calls": 0, "ok_calls": 0, "failed_calls": 0,
    "prompt_tokens": 0, "completion_tokens": 0, "total_tokens": 0,
    "estimated_calls": 0, "duration_ms": 0, "chars_in": 0, "chars_out": 0
  },
  "note": "token 用量优先取服务商响应 usage（estimated=false）；服务商未返回时为按字符数的估算（estimated=true，tokens≈chars*2/3），仅用于预算参考"
}
```

- 用量为空：calls=0，by_role / by_model / usage 均为空数组（当前无 AI 调用记录）。
- `GET /cases/case_demo_1/ai-usage` → HTTP 404 接口不存在。

### 6.5 服务健康（health）
- `mcp_xizhao-case-api_health({})` → `{"raw": "xizhao-agent ok"}`。

### 6.6 图谱 / 时间线 / 其他只读接口核对
尝试均为 HTTP 404「接口不存在」：`/cases/case_demo_1/graph`、`/cases/case_demo_1/timeline`、`/cases/case_demo_1/logs`、`/cases/case_demo_1/overview`、`/cases/case_demo_1/overview/detail`、`/cases/case_demo_1/evidences`、`/cases/case_demo_1/evidences/ev_demo_1`、`/cases/case_demo_1/events`、`/openapi.json`、`/docs`。
→ 图谱、时间线等明细：**接口未返回**。

---

## 7. 数据缺口清单（显式列出「接口未返回」字段与所调用接口）

| # | 缺口项 | 状态 | 所调用接口名 / 路径 | 返回 |
|---|---|---|---|---|
| 1 | 文书明细（documents 数组：文书名称、文号、种类、制作日期、签名、送达、归档等） | 仅 counts.documents=3，明细「接口未返回」 | `mcp_xizhao-case-api_case_overview`（响应无 documents 数组）；`mcp_xizhao-case-api_request GET /cases/case_demo_1/documents` | overview 未含该数组；request 返回 HTTP 404 接口不存在 |
| 2 | 期限明细（deadlines 数组：期限类型、起止日、是否超期、延长审批等） | 仅 counts.deadlines=1，明细「接口未返回」 | `case_overview`；`request GET /cases/case_demo_1/deadlines` | overview 未含该数组；404 |
| 3 | 标注明细（annotations 数组：15 条的标注内容/坐标/标注人/时间/关联对象） | 仅 annotation_count=15，明细「接口未返回」 | `case_overview`；`request GET /cases/case_demo_1/annotations`（含 `limit=100`） | overview 未含该数组；404 |
| 4 | 人员明细（persons：嫌疑人/被害人/证人/办案人等） | counts.persons=0、person_count=0，明细「接口未返回」 | `case_overview`；`request GET /cases/case_demo_1/persons` | overview 未含该数组；404 |
| 5 | 案发时间 occurred_at | 接口返回空字符串 `""` | `case_overview` → `case.occurred_at` | `""` |
| 6 | events 之外的事件/更早 seq（seq 1–30、40–132） | 「接口未返回」 | `case_overview`（events 仅 10 条） | 404（/events、/timeline、/logs） |
| 7 | 事件的关联对象（evidence_id / document_id 等） | 「接口未返回」 | `case_overview` → events 对象字段 | 对象仅 seq/actor/kind/detail/at |
| 8 | 证据的保管链/提取人/提取方法/存放位置/关联人员/关联文书/鉴定 | 「接口未返回」 | `case_overview` → evidences 对象字段；`request GET /cases/case_demo_1/evidences/ev_demo_1` | 对象仅 6 字段；404 |
| 9 | 案件图谱（graph） | 「接口未返回」 | `request GET /cases/case_demo_1/graph` | 404 接口不存在 |
| 10 | 案件时间线接口（timeline） | 「接口未返回」 | `request GET /cases/case_demo_1/timeline` | 404 接口不存在 |
| 11 | 案件单条详情接口（GET /cases/{id}） | 「接口未返回」 | `request GET /cases/A2026-00001`、`GET /cases/case_demo_1` | 404 接口不存在 |
| 12 | 案件总览的 REST 路径（/overview） | 「接口未返回」 | `request GET /cases/case_demo_1/overview`、`/overview/detail`、`?detail=true` | 404 接口不存在 |
| 13 | AI 用量明细 | 用量为空（calls=0，by_role/by_model/usage 为空数组） | `mcp_xizhao-case-api_usage`；`request GET /cases/case_demo_1/ai-usage` | 空数组；404 |
| 14 | 接口文档（/openapi.json、/docs） | 「接口未返回」 | `request GET /openapi.json`、`GET /docs` | 404 接口不存在 |
| 15 | 顶层审计字段（如 updated_at、created_by 等） | 「接口未返回」 | `case_overview` → case 对象 | 仅含 id/case_no/type/title/status/severity/owner/summary/occurred_at/created_at |

### 接口连通性小结
- 可用：`list_cases`、`case_overview`、`usage`、`health`、`request GET /cases`。
- 其余尝试的 `request GET` 明细路径均返回 HTTP 404「接口不存在」；本底稿中所有「接口未返回」均指本次只读调用未获得该字段，未做任何推测填补。

---

## 附：case_overview 响应顶层键（用于确认明细缺口）

`ok, case, counts, events, evidences, case_no, title, status, case_id, created_at, evidence_count, person_count, annotation_count`

（响应中**不存在** documents / deadlines / persons / annotations / graph / timeline 等明细键。）

---

**声明：本底稿仅为案件真实数据的读取留档，不含评价与结论；仅作办案辅助，须人工复核。**
