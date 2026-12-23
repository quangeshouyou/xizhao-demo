# 案件 A2026-00001 全量真实数据底稿（原始返回逐字段留档）

> 用途：卷宗六维审查的基础数据底稿。**仅作办案辅助，不构成法律意见，须人工复核。**
> 约束：本文件逐字保留 xizhao-case-api 工具实际返回的字段名与字段值（含原始 JSON 片段），未做改写、概述或推测。接口未返回 / 报错的，显式标注「接口未返回」并保留接口名。

- 案件编号：A2026-00001（威海港口仓库盗窃案）
- 系统内案件 ID：`case_demo_1`
- 数据读取人：case-data-reader（案件数据读取专员）
- 读取时间：2026-12-20 20:58 ~ 20:59（+08:00）

---

## 0. 调用记录总览（实际调用的每个接口名与调用时间）

| # | 工具名 | 完整参数 | 调用时间 | 结果（原样） |
|---|---|---|---|---|
| 1 | `mcp_xizhao-case-api_list_cases` | `{"limit": 50}` | 2026-12-20 20:58:42 | `ok=true`，返回 4 条 cases |
| 2 | `mcp_xizhao-case-api_case_overview` | `{"case_id": "A2026-00001"}` | 2026-12-20 20:58:42 | `ok=true`（核心数据来源，见 §2） |
| 3 | `mcp_xizhao-case-api_usage` | `{"case_id": "A2026-00001"}` | 2026-12-20 20:58:42 | `ok=true`，usage 为空数组（见 §3） |
| 4 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 5 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/evidences` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 6 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/documents` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 7 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/deadlines` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 8 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/timeline` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 9 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/graph` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 10 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/overview` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 11 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/doc` | 2026-12-20 20:58:44 | HTTP 404 接口不存在 |
| 12 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/evidence` | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |
| 13 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/annotation` | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |
| 14 | `mcp_xizhao-case-api_health` | `{}` | 2026-12-20 20:58:52 | `{"raw": "xizhao-agent ok"}` |
| 15 | `mcp_xizhao-case-api_request` | `GET /openapi.json` | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |
| 16 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/doc/list` | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |
| 17 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/docs` | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |
| 18 | `mcp_xizhao-case-api_request` | `GET /cases` params `{"limit": 20}` | 2026-12-20 20:58:52 | `ok=true`，与 #1 一致 |
| 19 | `mcp_xizhao-case-api_request` | `GET /cases/case_demo_1/graph`（重复一次） | 2026-12-20 20:58:52 | HTTP 404 接口不存在 |

**404 原文**（所有 404 返回格式一致，示例）：
```
{"result": "错误：HTTP 404 GET /cases/case_demo_1: {\"ok\":false,\"message\":\"接口不存在\"}"}
```

> 说明：本套 xizhao-case-api MCP 已注册工具为 `case_overview`、`list_cases`、`usage`、`health`、`agent_run`、`request`、`login`、`add_todo`。除 `case_overview` 外无按案件子资源读取的专用工具；`request` 兜底尝试的 REST 路径均返回 HTTP 404「接口不存在」。**404 为访问路径不存在，不代表该案件无对应数据。**

---

## 1. list_cases 原始返回（来源工具：`mcp_xizhao-case-api_list_cases`，调用时间 2026-12-20 20:58:42，参数 `{"limit": 50}`）

```json
{"ok": true, "cases": [
  {"id": "case_6b26904c1a74be7117faa8d0", "case_no": "A2026-00004", "title": "智能语义测试案件89413", "status": "ACCEPTED"},
  {"id": "case_6b17dce7e3e2e8a6319c0895", "case_no": "A2026-00003", "title": "审查验证案件 2026", "status": "TRANSFERRED"},
  {"id": "case_6b17a638e6c4acd4acdd0656", "case_no": "A2026-00002", "title": "端到端演练案件 2026", "status": "TRANSFERRED"},
  {"id": "case_demo_1", "case_no": "A2026-00001", "title": "威海港口仓库盗窃案", "status": "TRANSFERRED"}
]}
```

本案（A2026-00001）在该接口中的条目字段与值：

| 字段名 | 原始值 |
|---|---|
| id | `case_demo_1` |
| case_no | `A2026-00001` |
| title | `威海港口仓库盗窃案` |
| status | `TRANSFERRED` |

---

## 2. case_overview 原始返回（来源工具：`mcp_xizhao-case-api_case_overview`，调用时间 2026-12-20 20:58:42，参数 `{"case_id": "A2026-00001"}`）

### 2.1 原始返回 JSON（原样照录，未改写）

```json
{"ok": true, "case": {"id": "case_demo_1", "case_no": "A2026-00001", "type": "THEFT", "title": "威海港口仓库盗窃案", "status": "TRANSFERRED", "severity": "HIGH", "owner": "admin", "summary": "夜间仓库物资被盗，现场留有足迹与监控片段。", "occurred_at": "", "created_at": "2026-12-08 14:08:45"}, "counts": {"evidence": 4, "documents": 3, "persons": 0, "deadlines": 1}, "events": [{"seq": 133, "actor": "admin", "kind": "组卷", "detail": "存在缺件", "at": "2026-12-20 17:43:23"}, {"seq": 39, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:45:57"}, {"seq": 38, "actor": "闻简", "kind": "文件入库", "detail": "FILE-73db487f", "at": "2026-12-12 13:45:57"}, {"seq": 37, "actor": "闻简", "kind": "现场标注", "detail": "现场模型参数", "at": "2026-12-12 13:45:54"}, {"seq": 36, "actor": "闻简", "kind": "现场标注", "detail": "现场环境", "at": "2026-12-12 13:30:17"}, {"seq": 35, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:05:57"}, {"seq": 34, "actor": "闻简", "kind": "现场标注", "detail": "现场模型参数", "at": "2026-12-12 13:05:10"}, {"seq": 33, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 13:05:07"}, {"seq": 32, "actor": "闻简", "kind": "文件入库", "detail": "FILE-2f86b7c0", "at": "2026-12-12 13:05:07"}, {"seq": 31, "actor": "闻简", "kind": "文件入库", "detail": "3DGS模型入库", "at": "2026-12-12 12:48:36"}], "evidences": [{"id": "ev_6b1cdf9584446e9810509a02", "code": "FILE-73db487f", "type": "三维重建", "status": "DISCOVERED", "description": "现场三维3DGS点云模型（现场.ply）：本地扫描生成的3DGS点云/三维模型文件，用于现场空间与痕迹的立体还原，可作为现场勘查的辅助证据材料。", "collected_at": "2026-12-12 13:45:57"}, {"id": "ev_6b1cd603096a9bcc3f56f494", "code": "FILE-2f86b7c0", "type": "三维重建", "status": "DISCOVERED", "description": "现场三维重建点云模型（3DGS）：本地扫描生成的三维模型/3DGS点云文件，用于现场空间还原与展示。", "collected_at": "2026-12-12 13:05:07"}, {"id": "ev_6b1cd22405ad197e2b023f52", "code": "FILE-30268cad", "type": "三维重建", "status": "DISCOVERED", "description": "现场3DGS三维点云模型：现场扫描生成的三维模型/3DGS点云文件，属于现场勘验或重建类数字资产，可用于现场空间展示与分析。", "collected_at": "2026-12-12 12:48:36"}, {"id": "ev_demo_1", "code": "EV-0001", "type": "监控视频", "status": "SEALED", "description": "东门监控 22:13-22:31 片段", "collected_at": "2026-12-08 14:08:45"}], "case_no": "A2026-00001", "title": "威海港口仓库盗窃案", "status": "TRANSFERRED", "case_id": "case_demo_1", "created_at": "2026-12-08 14:08:45", "evidence_count": 4, "person_count": 0, "annotation_count": 15}
```

### 2.2 `case` 对象逐字段（字段名 → 原始值）

| 字段名 | 原始值 |
|---|---|
| id | `case_demo_1` |
| case_no | `A2026-00001` |
| type | `THEFT` |
| title | `威海港口仓库盗窃案` |
| status | `TRANSFERRED` |
| severity | `HIGH` |
| owner | `admin` |
| summary | `夜间仓库物资被盗，现场留有足迹与监控片段。` |
| **occurred_at** | `""`（空字符串，**接口未返回有效值**） |
| created_at | `2026-12-08 14:08:45` |

### 2.3 `counts` 对象逐字段

| 字段名 | 原始值 |
|---|---|
| evidence | 4 |
| documents | 3 |
| persons | 0 |
| deadlines | 1 |

### 2.4 顶层其它字段（原样）

| 字段名 | 原始值 |
|---|---|
| case_no | `A2026-00001` |
| title | `威海港口仓库盗窃案` |
| status | `TRANSFERRED` |
| case_id | `case_demo_1` |
| created_at | `2026-12-08 14:08:45` |
| evidence_count | 4 |
| person_count | 0 |
| annotation_count | 15 |

### 2.5 `events` 数组逐条（seq / actor / kind / detail / at，原样，接口返回顺序）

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

> 客观记录（不作推断）：`events` 仅返回 10 条；`seq` 最小 31、最大 133 且不连续（133 之后直接跳到 39，39→31 连续）；事件总条数字段接口未返回。

### 2.6 `evidences` 数组逐条（原样字段名与值）

| id | code | type | status | collected_at | description |
|---|---|---|---|---|---|
| `ev_6b1cdf9584446e9810509a02` | FILE-73db487f | 三维重建 | DISCOVERED | 2026-12-12 13:45:57 | 现场三维3DGS点云模型（现场.ply）：本地扫描生成的3DGS点云/三维模型文件，用于现场空间与痕迹的立体还原，可作为现场勘查的辅助证据材料。 |
| `ev_6b1cd603096a9bcc3f56f494` | FILE-2f86b7c0 | 三维重建 | DISCOVERED | 2026-12-12 13:05:07 | 现场三维重建点云模型（3DGS）：本地扫描生成的三维模型/3DGS点云文件，用于现场空间还原与展示。 |
| `ev_6b1cd22405ad197e2b023f52` | FILE-30268cad | 三维重建 | DISCOVERED | 2026-12-12 12:48:36 | 现场3DGS三维点云模型：现场扫描生成的三维模型/3DGS点云文件，属于现场勘验或重建类数字资产，可用于现场空间展示与分析。 |
| `ev_demo_1` | EV-0001 | 监控视频 | SEALED | 2026-12-08 14:08:45 | 东门监控 22:13-22:31 片段 |

> 证据条目原样字段名共 6 个：`id`、`code`、`type`、`status`、`description`、`collected_at`。其中 1 条为「监控视频 / SEALED」，3 条为「三维重建 / DISCOVERED」。`counts.evidence = 4` 与 evidences 条数一致。

### 2.7 case_overview 中「接口未返回」的子域（显式标注，保留接口名）

| 子域 / 字段 | 状态 | 标注（接口名 + 说明） |
|---|---|---|
| 文书明细（documents 数组 / 文书名称 / 文书编号 / 文书要素 / 形成时间 / 制作人） | **接口未返回** | `case_overview` 仅返回 `counts.documents = 3`，**无 documents 数组或任何文书条目字段**；`mcp_xizhao-case-api_request` 的 `GET /cases/case_demo_1/documents`、`/doc`、`/doc/list`、`/docs` 均 404「接口不存在」 |
| 期限明细（期限名称 / 期限类型 / 起算日 / 届满日 / 剩余天数） | **接口未返回** | `case_overview` 仅返回 `counts.deadlines = 1`，**无 deadline 条目字段**；`GET /cases/case_demo_1/deadlines` 404 |
| 人员（嫌疑人 / 受害人 / 证人 / 办案人 / 承办人） | **接口未返回** | `case_overview` 的 `counts.persons = 0`、`person_count = 0`，**无任何人员字段**；`list_cases` 亦无人员字段 |
| 立案时间（filed_at / 立案时间） | **接口未返回** | `case_overview` 无该字段；`occurred_at` 为空字符串 `""` |
| 办案单位 / 承办人 | **接口未返回** | `case_overview` 与 `list_cases` 均无该字段；`owner = "admin"` 为系统账号名，非承办人字段 |
| 图谱关系（graph / nodes / edges） | **接口未返回** | `case_overview` 无 graph 字段；`GET /cases/case_demo_1/graph` 404 |
| 现场标注明细（15 条） | **接口未返回** | `case_overview` 仅 `annotation_count = 15`；`GET /cases/case_demo_1/annotation` 404 |
| 事件总数 / 完整时间线 | **接口未返回** | `case_overview.events` 仅 10 条且 seq 不连续，无总数字段；`GET /cases/case_demo_1/timeline` 404 |

---

## 3. usage 原始返回（来源工具：`mcp_xizhao-case-api_usage`，调用时间 2026-12-20 20:58:42，参数 `{"case_id": "A2026-00001"}`）

```json
{"by_role": [], "by_model": [], "usage": [], "ok": true, "filters": {"case_id": "A2026-00001", "from": "", "to": "", "role": ""}, "summary": {"calls": 0, "ok_calls": 0, "failed_calls": 0, "prompt_tokens": 0, "completion_tokens": 0, "total_tokens": 0, "estimated_calls": 0, "duration_ms": 0, "chars_in": 0, "chars_out": 0}, "note": "token 用量优先取服务商响应 usage（estimated=false）；服务商未返回时为按字符数的估算（estimated=true，tokens≈chars*2/3），仅用于预算参考"}
```

> 该案 AI 用量为空（`calls = 0`，`usage` 为空数组）。

---

## 4. health 原始返回（来源工具：`mcp_xizhao-case-api_health`，调用时间 2026-12-20 20:58:52，参数 `{}`）

```json
{"raw": "xizhao-agent ok"}
```

---

## 5. 关键数据齐全性客观说明（逐项列出，不作推断）

| 数据项 | 状态 | 出处（接口名 + 字段名） |
|---|---|---|
| 案件编号 case_no | ✅ 已取得：`A2026-00001` | `case_overview.case.case_no`；`list_cases` 条目 `.case_no` |
| 案由 title | ✅ 已取得：`威海港口仓库盗窃案` | `case_overview.case.title` |
| 案件类型 type | ✅ 已取得：`THEFT` | `case_overview.case.type` |
| 案件状态 status | ✅ 已取得：`TRANSFERRED` | `case_overview.case.status` |
| 严重度 severity | ✅ 已取得：`HIGH` | `case_overview.case.severity` |
| 摘要 summary | ✅ 已取得 | `case_overview.case.summary` |
| 创建时间 created_at | ✅ 已取得：`2026-12-08 14:08:45` | `case_overview.case.created_at` |
| 发生时间 occurred_at | ⚠️ 接口未返回有效值（空字符串 `""`） | `case_overview.case.occurred_at` |
| owner | ✅ 已取得：`admin`（系统账号名） | `case_overview.case.owner` |
| 证据清单（4 条） | ✅ 已取得 | `case_overview.evidences` |
| 时间线事件（10 条） | ⚠️ 部分取得（seq 不连续、总数接口未返回） | `case_overview.events` |
| 文书明细（3 份） | ❌ 接口未返回（仅 `counts.documents = 3`） | `case_overview.counts.documents` |
| 期限明细（1 条） | ❌ 接口未返回（仅 `counts.deadlines = 1`） | `case_overview.counts.deadlines` |
| 人员信息 | ❌ 接口未返回（`persons = 0`） | `case_overview.counts.persons` |
| 立案时间 | ❌ 接口未返回 | — |
| 嫌疑人 / 受害人 / 办案单位 / 承办人 | ❌ 接口未返回 | — |
| 图谱关系 | ❌ 接口未返回（接口 404） | `GET /cases/case_demo_1/graph` |
| 现场标注明细（15 条） | ❌ 接口未返回（仅 `annotation_count = 15`） | `case_overview.annotation_count` |
| AI 用量 | ✅ 已取得（为空，`calls = 0`） | `usage` |

**读取受限说明（客观）**：
1. 本套已注册 MCP 工具为：`case_overview`、`list_cases`、`usage`、`health`、`agent_run`、`request`、`login`、`add_todo`；其中仅 `case_overview` 返回案件子域数据。
2. 通过 `request` 兜底尝试的 15 条 REST 路径全部返回 HTTP 404「接口不存在」——属访问路径不存在，**不能据此认定案件无该数据**。
3. 所有「接口未返回」均为接口真实未返回，未做任何推测、补全或用常识填充。
4. 本次未调用 `agent_run`（业务 Agent 可能产生生成类输出，非原始读取数据），如需文书/期限/人员/立案时间/图谱明细，建议由具备对应接口权限的通道另行读取，或由 Leader 决定是否调用业务 Agent。

---

*本底稿由 case-data-reader 于 2026-12-20 20:58~20:59 通过 xizhao-case-api 实际调用逐字段生成；仅作办案辅助，须人工复核。*
