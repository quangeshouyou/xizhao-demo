# Workflow：卷宗六维审查（读取真实数据 → 五维并行审查 → 汇总报告）

## Overview

```mermaid
graph TD
    A[Leader 接收用户请求] --> B{Step 0 依赖预检<br/>xizhao-case-api MCP 工具}
    B -- 缺失/不可用 --> B1[报告缺失项<br/>用户决定继续或改用脱敏文本]
    B -- 可用 --> C[coordinator: 解析案件编号与审查范围]
    C --> D[case-data-reader: 调用 MCP 读取真实数据<br/>输出逐字段《数据底稿》]
    D --> G{底稿是否可用?}
    G -- 案件不存在/无数据 --> G1[列出候选案件并停止]
    G -- 可用 --> P1[procedure-reviewer]
    G -- 可用 --> P2[evidence-reviewer]
    G -- 可用 --> P3[deadline-document-reviewer]
    G -- 可用 --> P4[consistency-reviewer]
    G -- 可用 --> P5[seven-w-reviewer]
    P1 --> I[coordinator: 合并去重 / 置信度校准 / 冲突标注]
    P2 --> I
    P3 --> I
    P4 --> I
    P5 --> I
    I --> R[输出《卷宗六维审查报告》]
    R --> OPT{用户明确批准写入待办?}
    OPT -- 是 --> T[mcp_xizhao-case-api_add_todo 写入办案待办]
    OPT -- 否 --> OUT[Leader 返回结果]
    T --> OUT
```

## Detailed Steps

### 步骤 0：依赖预检
- **执行者**: coordinator
- **输入**: [dependencies.yaml](dependencies.yaml)
- **输出**: 依赖检查结果（可用/缺失项），并交由用户决定是否继续
- **方式**: 串行
- **质量门控**: 若 `xizhao-case-api` 的 MCP 工具不可用（例如未在 `config.yaml` 的 `mcp.servers` 配置），向用户报告缺失项并暂停；用户可改由自行提供脱敏卷宗文本继续。

### 步骤 1：接收与范围确认
- **执行者**: coordinator
- **输入**: 用户请求（案件编号如 `A2026-00001`，可选审查范围/输出要求）
- **输出**: 案件编号 + 审查范围（默认六维全开）+ 统一口径（仅作办案辅助、须人工复核）
- **方式**: 串行
- **质量门控**: 无案件编号时向用户确认（可先调用 `list_cases` 列出候选）。

### 步骤 2：真实数据读取
- **执行者**: case-data-reader
- **输入**: 案件编号；MCP 工具 `list_cases / case_overview / usage / health / request(GET)`
- **输出**: 《案件 {case_no} 全量真实数据底稿》（逐字段、调用记录总览、数据缺口清单）
- **方式**: 串行
- **质量门控**: 底稿必须显式标注“接口未返回”的字段/接口名；不得脑补；案件不存在时停止并列出候选。

### 步骤 3：五维并行审查
- **执行者**: procedure-reviewer / evidence-reviewer / deadline-document-reviewer / consistency-reviewer / seven-w-reviewer（并行、相互隔离）
- **输入**: 数据底稿（各角色可只读复核 `case_overview` / `request(GET)`）
- **输出**: 各维度 findings JSON（含 severity / basis / suggestion / confidence / human_review_required）
- **方式**: 并行
- **质量门控**: 某维度失败或超时，其余维度继续，coordinator 在报告中标注该维度缺失；每条 findings 的 basis 必须可回溯底稿。

### 步骤 4：合并去重与置信度校准
- **执行者**: coordinator
- **输入**: 五维 findings + 底稿
- **输出**: 去重后的跨维度风险清单（高/中/低）、专家冲突标注（两说来源）、`unverifiable` 降级项
- **方式**: 串行
- **质量门控**: 不得引入专家输出之外的新事实；不得自行抹平专家冲突。

### 步骤 5：Final：输出《卷宗六维审查报告》
- **执行者**: coordinator → Leader
- **输入**: 整合结果
- **输出**: 最终 Markdown 报告（声明 / 数据可得性标注 / 案件基本信息 / 六维分章 / 风险清单 / 补正建议 / 限制与局限）
- **方式**: 串行
- **质量门控**: 开头与结尾都必须有“仅作办案辅助，不构成法律意见，须人工复核”声明；写待办仅在用户明确批准后执行。

## Acceptance Criteria

- 五维审查专家全部返回结构化 findings（或明确标注某一维度缺失及原因）
- 每条发现都有可回溯的 `basis`（字段 / 事件 seq / 证据 code / counts）；不可回溯的标记为 `unverifiable`
- 报告未把“接口未返回明细”写成“卷宗缺件 / 未立案 / 无嫌疑人”等实体结论
- 专家表述冲突被保留并标注两说来源
- 报告包含完整免责声明，且不包含定罪/量刑/测谎/鉴定结论
- 未在用户未批准时执行写操作（add_todo 等）
