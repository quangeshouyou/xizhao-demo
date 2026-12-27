# case-role-debate 工作流与交接说明

1. **协调者**调用 `xizhao-case-api` 的 case_overview / request（只读）拉取案件真实数据，生成候选池（含 ref_id）。
2. 将候选池分别提交给 6 个角色（investigator / forensic / trace-examiner / legal-reviewer / prosecutor-view / defense-view）；每个角色按角色提示词独立输出 `stance / points(refs) / concerns / confidence`。
3. 协调者做**裁决**：归并同主题观点 → `disputes`（含各方立场与 refs）、`consensus`、`to_verify`、`next_steps`、`summary`。
4. **引用校验**：所有 refs 逐字比对候选池 `ref_id`；剔除编造引用；回填 `citations`（type/title/snippet）。
5. **输出与复核**：把结果返回给请求方；`requires_human_review: true`；需要写入待办时由人工确认后调用写接口（本技能默认不写库）。

## 交接字段

| 字段 | 说明 |
|---|---|
| roles[].role | 角色中文名 |
| roles[].points[].text / refs | 观点文本与真实引用 |
| roles[].concerns | 该角色的质疑/风险 |
| disputes[].topic / positions / refs | 争议点、各方立场、支持引用 |
| consensus / to_verify / next_steps | 共识 / 待核实 / 下一步建议 |
| citations | 真实候选 ref 的元数据（C 侧回填） |
