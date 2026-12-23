# 卷宗六维审查报告 · 案件 A2026-00001（威海港口仓库盗窃案）

> **声明（首）：本报告仅作办案辅助，不构成法律意见、执法决定或任何实体认定依据，全部结论须人工复核。**

本报告由报告整合专家读入《A2026-00001 数据底稿》与五维 findings（程序 / 证据 / 期限与文书 / 一致性 / 七何要素）合并、去重、排序并标注跨维度关联后成稿。报告只做数据可得性与记录层面的提示，不作罪与非罪、立案/不立案、证据效力、定罪量刑、测谎、鉴定意见等任何实体结论；法条与规范依据一律待核。

- 数据时点：2026-12-21（+08:00）；数据来源：xizhao-case-api 只读 MCP 接口（list_cases / case_overview / usage / health / request GET）。
- 整合人：report-integrator（报告整合专家）。

---

## 1. 三档数据可得性标注说明

| 标注 | 含义 | 本案对应字段/对象 |
|---|---|---|
| ① 有明细可核 | 接口返回了可逐项核对的明细对象 | `case` 对象 10 字段；`evidences` 数组 4 条（每条仅 6 字段）；`events` 数组 10 条（每条仅 5 字段）；`counts` 与顶层计数 |
| ② 仅有计数/字段无明细 | 接口只返回计数或空值，未返回可核对的明细 | `counts.documents=3`；`counts.deadlines=1`；`counts.persons=0` / `person_count=0`；`annotation_count=15`；status 枚举含义；events 无 total/page 字段 |
| ③ 接口未返回（明细缺失） | 明细接口返回 HTTP 404「接口不存在」或响应无对应键，统一表述为「**接口未返回明细，无法核实**」 | 文书、期限、标注、人员、图谱、时间线、日志、单条证据详情等 14 个只读路径（底稿 §7）；`case.occurred_at` 返回空字符串（`""`）；文书—证据—事件关联字段；证据的提取人/提取方法/存放位置/保管链/鉴定等扩展字段 |

**使用约定**：
1. 「接口未返回明细，无法核实」仅表示本次只读调用未取得该字段，**不等于，也严禁解读为**「卷宗缺件」「未立案」「无嫌疑人」「未取证」。底稿对账点表明系统中可能存在相应材料（如 `counts.documents=3`），只是明细未返回。
2. ②档计数（persons=0、documents=3、deadlines=1、annotations=15）不能作为实体事实采信，只能作为「有此类记录存在/计数」的信号。
3. 凡无明细支撑的字段，一律不推测、不补写、不填空。

---

## 2. 案件基本信息（来源：底稿 §1 / §2）

`mcp_xizhao-case-api_case_overview(case_id=A2026-00001)` 返回的 `case` 对象（原样）：

| 字段 | 返回值 | 说明 |
|---|---|---|
| id | case_demo_1 | 系统内 id（与顶层 `case_id`、list_cases 一致） |
| case_no | A2026-00001 | 案件编号（三处一致） |
| type | THEFT | 原样值，未翻译 |
| title | 威海港口仓库盗窃案 | |
| status | TRANSFERRED | 原样值（接口未返回状态枚举定义与变更时间） |
| severity | HIGH | 原样值（系统严重度分级，不等同于后果要素） |
| owner | admin | 系统账户标识 |
| summary | 夜间仓库物资被盗，现场留有足迹与监控片段。 | 系统摘要原文 |
| occurred_at | 空字符串（非 null） | **接口返回空串，无案发具体时间** |
| created_at | 2026-12-08 14:08:45 | 系统建案时间 |

计数与明细对照（底稿 §2）：

| 项目 | counts / 顶层计数 | 实际返回明细条数 | 结论 |
|---|---|---|---|
| evidence | 4 / evidence_count=4 | 4 | ① 一致 |
| documents | counts.documents=3 | 0 | ② 仅计数，明细接口未返回（GET /documents → 404） |
| persons | counts.persons=0 / person_count=0 | 0（无 persons 数组） | ② 计数 0，明细接口未返回（GET /persons → 404）；**不等同于「无涉案人员」** |
| deadlines | counts.deadlines=1 | 0 | ② 仅计数，明细接口未返回（GET /deadlines → 404） |
| annotations | annotation_count=15 | 0 | ② 仅计数，明细接口未返回（GET /annotations → 404） |
| events | 无计数字段 | 10（seq 31–39 连续 9 条 + seq 133 1 条） | ① 有明细可核，但 seq 不连续、仅 5 字段 |

证据 4 条速览（底稿 §3）：
- EV-0001（ev_demo_1）：监控视频，SEALED，collected_at 2026-12-08 14:08:45，description「东门监控 22:13-22:31 片段」。
- FILE-73db487f：三维重建，DISCOVERED，collected_at 2026-12-12 13:45:57，现场三维 3DGS 点云模型（现场.ply）。
- FILE-2f86b7c0：三维重建，DISCOVERED，collected_at 2026-12-12 13:05:07，现场三维重建点云模型（3DGS）。
- FILE-30268cad：三维重建，DISCOVERED，collected_at 2026-12-12 12:48:36，现场 3DGS 三维点云模型。

事件 10 条（底稿 §5，按接口返回顺序）：seq 133（admin，组卷，「存在缺件」，2026-12-20 17:43:23）；seq 39→31（闻简，文件入库 / 现场标注，2026-12-12 12:48:36 至 13:45:57）。25 次只读调用记录、原样 JSON 与 15 项缺口清单见 `A2026-00001-数据底稿.md`。

---

## 3. 六维审查分章

各维度按 high / medium / low 列示，severity 为**该维度原判**，跨维度归并见 §5。basis 保留原文，便于回溯。五维 findings 合计 51 条（程序 10、证据 12、期限与文书 10、一致性 8、七何 11）；「无法核实/接口未返回」类条目在五维中反复出现，属同一数据缺口在不同维度下的表述，§5 已合并为 M 系列条目。

### 3.1 程序维度（procedure-reviewer）— 10 条：high 3 / medium 5 / low 2；维度 confidence 0.68

**维度小结**：可得数据只有 `case` 字段、4 条证据 6 字段与 10 条事件 5 字段；立案/受案/管辖、强制措施、讯问、告知与签收、勘验检查、搜查扣押、移送等程序性记录均**接口未返回明细，无法核实**。唯一明确指向程序手续完备性的记录是 seq 133「组卷 / 存在缺件」。不据此认定程序违法或手续缺失。

| 编号 | severity | 发现 | basis（原文） | conf |
|---|---|---|---|---|
| P-01 | high | 案件状态 TRANSFERRED，但程序性文书仅有计数无明细，无法核实移送手续、移送决定书及移送/接收签收记录 | case.status=TRANSFERRED（顶层同值）；counts.documents=3（明细接口未返回；GET /cases/case_demo_1/documents → HTTP 404「接口不存在」） | 0.70 |
| P-02 | high | 事件 seq=133 组卷记录「存在缺件」，属程序环节记录项，但缺件清单及是否补正无法核实 | events seq=133：actor=admin，kind=组卷，detail=存在缺件，at=2026-12-20 17:43:23；counts.documents=3（无明细）；counts.deadlines=1（无明细） | 0.75 |
| P-03 | high | 立案、管辖及受案程序在可得数据中无明细可核（仅见 created_at 与案件编号） | case.created_at=2026-12-08 14:08:45；case.case_no=A2026-00001；case.owner=admin；documents 明细接口未返回（仅 counts.documents=3） | 0.65 |
| P-04 | medium | 强制措施、讯问、告知与签收环节无任何明细可核（persons=0 且 persons 明细接口未返回） | counts.persons=0；person_count=0；GET /cases/case_demo_1/persons → HTTP 404；events 10 条中无讯问/传唤/拘留/告知类事件 | 0.70 |
| P-05 | medium | 现场勘验检查、搜查扣押、鉴定等取证程序的审批手续与笔录明细无法核实（证据仅 6 字段、无程序性字段） | evidences 4 条（FILE-73db487f / FILE-2f86b7c0 / FILE-30268cad 三维重建 DISCOVERED；EV-0001 监控视频 SEALED）；evidence 对象仅含 id/code/type/status/description/collected_at；GET /cases/case_demo_1/evidences/ev_demo_1 → HTTP 404 | 0.70 |
| P-06 | medium | 程序期限监督记录仅 1 条计数、无明细，期限审批与延长对程序流转节点的约束无法核实 | counts.deadlines=1；GET /cases/case_demo_1/deadlines → HTTP 404；events 无期限相关事件 | 0.60 |
| P-07 | medium | 事件时间线序号与时间顺序异常：seq 133 排在首位、seq 1–30 与 40–132 未返回，程序流转先后链条不完整 | events 数组按接口返回顺序：seq 133（2026-12-20 17:43:23）→ seq 39→31（2026-12-12 12:48:36 至 13:45:57）；seq 仅见 31–39 与 133；GET /events、/timeline、/logs 均 HTTP 404 | 0.65 |
| P-08 | medium | 案发时间 occurred_at 返回空串、标注 15 条无明细——现场勘查/标注的时间基础缺失 | case.occurred_at 空串；annotation_count=15 无明细；events seq 36/34/37 为「现场标注」（2026-12-12 13:05:10–13:45:54）；GET /cases/case_demo_1/annotations → HTTP 404 | 0.65 |
| P-09 | low | 监控视频 EV-0001 状态 SEALED，封存/密封程序记录无从核实 | ev_demo_1 / EV-0001（监控视频，SEALED，collected_at=2026-12-08 14:08:45）；evidence 对象无封存记录/密封状态说明字段；GET /evidences/ev_demo_1 → HTTP 404 | 0.60 |
| P-10 | low | 三条三维重建类证据（DISCOVERED）的取证程序性记录缺失：入库事件与证据采集时间对应关系待核 | FILE-73db487f（13:45:57，seq 38 详情为该 code，seq 37 标注 13:45:54）；FILE-2f86b7c0（13:05:07，seq 32，seq 34 标注 13:05:10）；FILE-30268cad（12:48:36，seq 31「3DGS模型入库」12:48:36）；三条 status=DISCOVERED | 0.55 |

> detail / suggestion 原文见 `A2026-00001-findings-procedure.json`。

### 3.2 证据维度（evidence-reviewer）— 12 条：high 3 / medium 5 / low 4；维度 confidence 0.72

**维度小结**：4 条证据明细（6 字段）与 counts 一致；主要缺口为保管链与提取信息、状态含义、EV-0001 原始载体与完整性校验、三维重建重复扫描/同一性、制作人与制作方法、证据间相互印证字段、非法证据排除线索材料、证明标准支撑字段。均属字段未返回，不等同卷宗缺件或未取证。

| 编号 | severity | 发现 | basis（原文） | conf |
|---|---|---|---|---|
| E-01 | high | 证据保管链（提取人/提取方法/存放位置/流转记录）字段接口未返回，无法核实 | evidences[].{id,code,type,status,description,collected_at} 仅 6 个字段（底稿§3「证据字段级缺口」）；GET /cases/case_demo_1/evidences → 404（底稿§7 缺口#8） | 0.90 |
| E-02 | high | 3 条「三维重建」证据状态均为 DISCOVERED，与 SEALED 的监控视频状态不一致，状态含义与后续处理无法核实 | evidences[].status：FILE-73db487f / FILE-2f86b7c0 / FILE-30268cad = DISCOVERED；EV-0001 = SEALED；counts.evidence=4 | 0.85 |
| E-03 | high | 监控视频 EV-0001 的原始载体、提取手续、完整性校验信息接口未返回 | EV-0001（监控视频，SEALED，description「东门监控 22:13-22:31 片段」，collected_at 2026-12-08 14:08:45）；case.summary「夜间仓库物资被盗，现场留有足迹与监控片段」 | 0.85 |
| E-04 | medium | 3 条三维重建材料疑为同场景重复扫描/重复入库，去重与同一性标识接口未返回 | FILE-30268cad（12:48:36）、FILE-2f86b7c0（13:05:07）、FILE-73db487f（13:45:57）type 均为「三维重建」，description 均为现场 3DGS 点云模型；events seq 31/33/35/39「3DGS模型入库」、seq 32/38 对应 code，seq 37/36/34「现场标注」 | 0.75 |
| E-05 | medium | 三维重建类数字资产的制作人、制作方法、原始数据来源与监管链接口未返回 | 3 条 description「本地扫描生成的3DGS点云/三维模型文件」「现场扫描生成的三维模型/3DGS点云文件」；events seq 34/36/37「现场标注」（actor=闻简） | 0.80 |
| E-06 | medium | 证据间相互印证缺少可直接比对的结构化字段，未见证据关联标识 | evidences 对象无关联字段；events 仅含 seq/actor/kind/detail/at，无 evidence_id/document_id（底稿§7 缺口#7）；case.summary「现场留有足迹与监控片段」 | 0.70 |
| E-07 | medium | 非法证据排除线索无法据现有字段评估，讯问/询问/辨认等取证合法性材料接口未返回 | persons.count=0 且明细未返回（底稿§6.2）；documents 仅 counts=3、明细未返回（底稿§4）；GET /cases/case_demo_1/persons、/documents → 404（缺口#1、#4） | 0.75 |
| E-08 | medium | 证据数量与证明标准层面：4 条证据中 3 条为同一类数字重建材料，证明力与证明标准的支撑情况接口未返回分析字段 | counts.evidence=4 与数组 4 条一致；构成：监控视频 1 条 + 三维重建 3 条；annotation_count=15、documents=3、deadlines=1 明细未返回 | 0.65 |
| E-09 | low | 证据采集时间与关键时间节点的对应关系无法核实（案发时间 occurred_at 为空）；EV-0001 采集时间恰等于案件创建时间 | case.occurred_at 空串；EV-0001=2026-12-08 14:08:45，三维重建=2026-12-12 12:48:36/13:05:07/13:45:57 | 0.60 |
| E-10 | low | 证据编号规则不统一：3 条为 FILE- 前缀、1 条为 EV- 前缀 | evidences[].code：FILE-73db487f、FILE-2f86b7c0、FILE-30268cad、EV-0001；EV-0001 的 id 为 ev_demo_1 | 0.55 |
| E-11 | low | 「存在缺件」的组卷事件与证据明细的对应关系接口未返回（仅记录，不作缺件认定） | events seq 133：admin、组卷、「存在缺件」、2026-12-20 17:43:23；counts.documents=3、deadlines=1、annotation_count=15 明细未返回 | 0.60 |
| E-12 | low | 证据字段明细仅覆盖 6 个字段，其余证据要素「接口未返回明细，无法核实」 | case_overview 响应顶层键（ok, case, counts, events, evidences, case_no, title, status, case_id, created_at, evidence_count, person_count, annotation_count）无证据扩展字段 | 0.80 |

> detail / suggestion 原文见 `A2026-00001-findings-evidence.json`。证据维度不输出有罪/无罪结论。

### 3.3 期限与文书维度（deadline-document-reviewer）— 10 条：high 4 / medium 5 / low 1；维度 confidence 0.72

**维度小结**：
- **期限**：`counts.deadlines=1`，明细接口 404；`case.occurred_at` 为空串，无起算日期。结论限定为「接口未返回明细，无法核实（需人工调取起算依据）」，**未推断超期**；延长审批不可见；组卷（seq 133）与建案（created_at）跨度仅作线索；事件缺 seq 1–30、40–132。
- **文书**：`counts.documents=3` 仅计数无明细（GET /documents 404），要素、编号、日期、签章、送达、归档均不可核；seq 133「组卷/存在缺件」为缺件线索；文书—证据—事件无关联字段；`case_no=A2026-00001` 编号一致。

| 编号 | 子维 | severity | 发现 | basis（原文） | conf |
|---|---|---|---|---|---|
| D-01 | 期限 | high | 期限起算时间缺失：case.occurred_at 为空串，无法确立任何期限的起算点 | case.occurred_at 空串；仅 created_at=2026-12-08 14:08:45 可作参考 | 0.95 |
| D-02 | 期限 | high | 期限明细接口未返回：counts.deadlines=1，但期限种类、起止日、是否超期、延长审批均不可见 | counts.deadlines == 1；case_overview 顶层键无 deadlines；GET /cases/case_demo_1/deadlines → HTTP 404 | 0.90 |
| D-03 | 期限 | high | 关键时间节点缺失：缺失事件（seq 1–30、40–132）与立案/强制措施/移送等节点接口未返回 | events 仅 10 条（seq 31–39 + 133）；seq 1–30、40–132 接口未返回；GET /events、/timeline、/logs 均 404 | 0.80 |
| D-04 | 期限 | medium | 延长/审批记录不可见：无法核实是否存在延期审批及审批效力 | counts.deadlines == 1 无明细；events 10 条中无任何延长/审批类事件；/logs、/timeline 404 | 0.70 |
| D-05 | 期限 | medium | 线索：组卷事件（2026-12-20）晚于建案（2026-12-08）12 天，跨度不构成超期结论 | events seq 133（admin，组卷，「存在缺件」，2026-12-20 17:43:23）；created_at=2026-12-08 14:08:45；status=TRANSFERRED | 0.60 |
| D-06 | 文书 | high | 文书仅有计数无明细：counts.documents=3，文书名称、文号、种类、日期、签名、送达、归档均不可见 | counts.documents == 3；case_overview 顶层键含 documents 缺失；GET /cases/case_demo_1/documents → HTTP 404 | 0.92 |
| D-07 | 文书 | medium | 组卷事件提示缺件：2026-12-20 组卷时详记「存在缺件」，缺件清单与指代文书接口未返回 | events seq 133（admin，组卷，「存在缺件」，2026-12-20 17:43:23）；counts.documents=3 无明细 | 0.65 |
| D-08 | 文书 | medium | 文书与证据/事件的关联关系缺失：无法把 3 份文书与 4 条证据、时间线节点对齐 | events 仅 seq/actor/kind/detail/at，无 document_id/evidence_id；evidences 仅 6 字段 | 0.75 |
| D-09 | 文书 | medium | 文书与期限交叉信息缺失：无期限类文书/审批文书可供核对 | counts.deadlines=1 无明细；counts.documents=3 无明细；两明细接口均 404 | 0.60 |
| D-10 | 文书 | low | 案卷编号/案号形式可核：case_no=A2026-00001 已由接口返回并一致 | case.case_no == "A2026-00001"；list_cases 一致；顶层 case_no 一致 | 0.85 |

> detail / suggestion 原文见 `A2026-00001-findings-deadline-document.json`。未编造任何法条期限数字或文书编号。

### 3.4 一致性维度（consistency-reviewer）— 8 条：high 2 / medium 3 / low 3；维度 confidence 0.72

**维度小结**：seq 断档（缺 1–30、40–132 共 123 个序号）；summary「足迹」无对应证据；TRANSFERRED 与 seq 133「组卷/存在缺件」并存且 occurred_at 空串；FILE-30268cad 无同名 code 事件；3 条三维重建 DISCOVERED；数组顺序非 seq 有序；EV-0001.collected_at = case.created_at；seq 34/37 文字重复。

| 编号 | severity | 发现 | basis（原文，摘要） | conf |
|---|---|---|---|---|
| C-01 | high | 事件 seq 断档：seq 1–30 与 40–132 共 123 个序号缺失，事件流不连续 | 出处A：events[] 中 seq 实测 = 31–39,133（共10条，31–39 连续、133 孤立）；出处B：seq 最大值 133 本身（seq 133 admin/组卷/存在缺件）及 events 序号递增语义 | 0.90 |
| C-02 | high | 案件摘要与证据明细不一致：summary 称「现场留有足迹」，但 4 条证据明细中无足迹类证据 | 出处A：case.summary「夜间仓库物资被盗，现场留有足迹与监控片段。」；出处B：evidences[] type = [三维重建,三维重建,三维重建,监控视频]，无「足迹/痕迹/物证」记录，description 中未出现「足迹」字样 | 0.75 |
| C-03 | medium | 事件「组卷/存在缺件」（seq 133）与案件状态「TRANSFERRED」并存，且 occurred_at 为空串，案发时间无法锚定时间线 | 出处A：case.status = TRANSFERRED（顶层、list_cases 同值）；出处B：seq 133 = admin/组卷/存在缺件/2026-12-20 17:43:23；case.occurred_at 空串 | 0.70 |
| C-04 | medium | 事件 seq 34–39 与证据记录缺乏显式关联字段，仅可凭 code/时间/文字推断；FILE-30268cad 无对应入库 detail 事件 | 出处A：evidences[].code 与 collected_at；出处B：events[].detail（seq 38=FILE-73db487f、seq 32=FILE-2f86b7c0；seq 39/35/33/31=3DGS模型入库；seq 37/34=现场模型参数、seq 36=现场环境），events 无 evidence_id 字段 | 0.60 |
| C-05 | medium | 证据 status 分布与案件 status TRANSFERRED 并存：3 条三维重建证据仍为 DISCOVERED，仅 1 条 SEALED | 出处A：case.status = TRANSFERRED；出处B：evidences[].status = [DISCOVERED,DISCOVERED,DISCOVERED,SEALED] | 0.60 |
| C-06 | low | events 数组返回顺序与 seq 升序不一致（seq 133 置顶，其后降序 39→31） | 出处A：数组下标顺序 = [133,39,…,31]；出处B：seq 字段升序应为 31..39,133 | 0.80 |
| C-07 | low | EV-0001.collected_at 与 case.created_at 精确到秒相同，且早于其余 3 条证据入库时间 | 出处A：ev_demo_1.collected_at = 2026-12-08 14:08:45；出处B：case.created_at = 2026-12-08 14:08:45 | 0.50 |
| C-08 | low | seq 37 与 seq 34 的 kind/detail 完全重复（「现场标注/现场模型参数」），且 annotations=15 明细未返回，标注数与事件数无法对应 | 出处A：现场标注事件 seq 37（13:45:54）、seq 36（13:30:17）、seq 34（13:05:10）；出处B：annotation_count=15，annotations 明细接口 404 | 0.50 |

> 编号与 consistency JSON `findings` 数组下标的对应：C-01→[0]、C-02→[4]、C-03→[2]、C-04→[3]、C-05→[5]、C-06→[1]、C-07→[6]、C-08→[7]。

**seq 连续性结论（consistency-reviewer）**：存在断档。实测 seq = [31,32,33,34,35,36,37,38,39,133]，31–39 连续无缺号无重复；缺口 = 1–30（30 个）+ 40–132（93 个）= 123 个；events 无 total/page 字段，断档原因（数据未生成 / 未入库 / 接口未返回）无法判断。

**一致项（15 项）**：case_no、id、title、status、created_at 三处一致；counts.evidence=evidence_count=evidences 条数=4；counts.persons=person_count=0；seq 31–39 内部连续；seq 31→39 随 seq 增大 at 单调递增（seq 133 晚于 39 且 seq 更大，一致）；usage 自洽（calls=0）；两次 case_overview（A2026-00001 / case_demo_1）逐字段一致；case.type 与 title/summary 语义方向一致（不作实体评价）。

**无法判断（不列为矛盾）**：documents=3、deadlines=1、annotations=15、persons 明细均接口未返回；occurred_at 空串真实案发时间；seq 1–30、40–132 缺失事件内容；events 与 evidences/documents 字段级关联；DISCOVERED / SEALED / TRANSFERRED / HIGH 枚举官方语义；案件状态变更时间与状态流转历史。

> 原文见 `A2026-00001-findings-consistency.json`（含 `seq_continuity`、`consistent_checks`、`cannot_determine` 全量）。

### 3.5 七何要素维度（seven-w-reviewer）— 11 条：high 5 / medium 5 / low 1；维度 confidence 0.82

**七行核查表**：①有明细可核 2 项（何事、何证）；③接口未返回 5 项（何时、何地、何人、何物、何果）。

| 要素 | 状态 | 核查要点 | basis（原文，摘要） |
|---|---|---|---|
| 何时 | ③接口未返回 | occurred_at 返回空字符串；现有时间均为系统操作/入库时间；summary「夜间」、EV-0001「22:13-22:31」仅片段性表述，不作事实认定 | case.occurred_at 空串；created_at=2026-12-08 14:08:45；events 10 条均为系统操作时间；EV-0001 description；GET /timeline、/events → 404 |
| 何地 | ③接口未返回 | case 无地点字段；地点仅见于 title「威海港口仓库」、summary「仓库」、EV-0001「东门」、三维重建「现场」，均为名称性提及；15 条标注无明细 | case 对象无地点字段；case.title/summary；EV-0001 description；evidences[0-2] 描述；annotation_count=15；GET /annotations、/locations → 404 |
| 何人 | ③接口未返回 | persons 计数 0 且明细 404，**不能据此认定案件无涉案人员**；owner=admin、actor=闻简/admin 仅为系统账户标识 | counts.persons=0、person_count=0；无 persons 数组；GET /persons → 404；case.owner=admin；events.actor 仅见 admin 与 闻简；GET /graph → 404 |
| 何事 | ①有明细可核 | 案由与事实概述有字段可核（type/title/summary 原样）；但「足迹」在 4 条证据中无对应明细，「夜间」无时间字段佐证 | case.type=THEFT；title；summary；status=TRANSFERRED；severity=HIGH；seq 133；EV-0001（SEALED） |
| 何物 | ③接口未返回 | 无法核实涉案物品（名称、种类、数量、价值/金额、特征、权属）；summary 仅概括为「物资」 | case.summary「夜间仓库物资被盗」；evidence 仅 6 字段，无物品/金额/数量字段；EV-0001 description；annotation_count=15；GET /annotations → 404 |
| 何果 | ③接口未返回 | 无法核实危害后果/损失；severity=HIGH 仅为系统分级标识 | case 无损失/后果字段；evidences 4 条均为监控视频/三维重建，无损失评估字段；counts 无相关计数 |
| 何证 | ①有明细可核 | 4 条证据明细可核（6 字段）；但无证明对象字段；3 份文书仅计数；15 条标注无明细；3 条三维重建自述为「辅助证据材料」 | evidences 4 条原样明细；counts.documents=3、deadlines=1、annotation_count=15（均无明细）；GET /documents、/annotations、/evidences、/evidences/ev_demo_1 → 404 |

| 编号 | severity | 发现 | basis（原文，摘要） | conf |
|---|---|---|---|---|
| W-01 | high | 何时：案发时间 occurred_at 为空字符串，无案发时间字段 | case.occurred_at 空串；底稿第1节；GET /cases/case_demo_1/timeline → HTTP 404 | 0.93 |
| W-02 | high | 何地：接口未返回案发地点明细，无地点字段，仅有名称性提及 | case 对象无地点/地址字段；title、summary、EV-0001「东门」；annotation_count=15；GET /annotations、/locations → 404 | 0.88 |
| W-03 | high | 何人：接口未返回人员明细，persons 计数=0 但人员接口 404，无法核实涉案人员 | counts.persons=0、person_count=0；GET /persons → HTTP 404；GET /graph → HTTP 404 | 0.87 |
| W-04 | high | 何物：接口未返回涉案物品明细（名称、种类、数量、价值/金额、特征、权属） | case.summary「夜间仓库物资被盗」；evidences 对象仅 6 字段无物品/金额字段；annotation_count=15；GET /annotations → 404 | 0.85 |
| W-05 | high | 何果：接口未返回危害后果/损失明细 | case 无损失/后果字段；evidences 4 条无损失评估字段；counts 无相关计数；severity=HIGH 仅分级标识 | 0.83 |
| W-06 | medium | 何时：摘要「夜间」与 EV-0001「22:13-22:31」仅为片段性表述，无案发时间佐证 | case.summary「夜间…」；ev_demo_1 description「东门监控 22:13-22:31 片段」；case.occurred_at 空串 | 0.80 |
| W-07 | medium | 何时：events 仅 10 条（seq 31–39、133），事件序列不连续，早期事件接口未返回 | events 10 条；GET /cases/case_demo_1/events → 404；GET /logs → 404（底稿 #11、#23） | 0.85 |
| W-08 | medium | 何事：摘要「现场留有足迹」在 4 条证据中无对应足迹类证据明细 | case.summary「…现场留有足迹与监控片段。」；evidences 4 条为 1 条监控视频 + 3 条三维重建，无足迹类证据 | 0.78 |
| W-09 | medium | 何证：证据对象仅 6 字段，无证明对象/关联要素字段，无法核实各证据对应证明哪一何 | evidences 仅 id/code/type/status/description/collected_at；GET /evidences、/evidences/ev_demo_1 → 404 | 0.82 |
| W-10 | medium | 何证：3 份文书仅有计数、明细接口未返回，文书类证明无法核实 | counts.documents=3；GET /cases/case_demo_1/documents → HTTP 404；顶层键无 documents 数组 | 0.85 |
| W-11 | low | 证据明细含 3 条三维重建且状态 DISCOVERED，仅 1 条监控视频 SEALED，证明链覆盖是否完整无明细可核 | evidences[0-2] status=DISCOVERED、type=三维重建；evidences[3] EV-0001 status=SEALED | 0.70 |

> detail / suggestion 原文见 `A2026-00001-findings-seven-w.json`。本维度未做任何要素值推测或补写。

---

## 4. 专家表述冲突与保留两说清单

同一事实在多维度中出现不同表述或不同定级时，本报告**原样保留两说与各自 basis**，不做抹平、不作裁决，统一标注「存在两说，需人工核实」。

| 编号 | 事实（同一数据点） | 说法 A（维度 / severity / 表述） | 说法 B（维度 / severity / 表述） | 其他维度表述 | 处理 |
|---|---|---|---|---|---|
| X-01 | EV-0001.collected_at = case.created_at = 2026-12-08 14:08:45 | **证据维度 E-09（low）**：无法核实证据采集时间；EV-0001 采集时间恰等于案件创建时间，是否存在系统默认值/导入时间而非实际提取时间，接口未返回字段无法核实。basis：case.occurred_at 空串；EV-0001=2026-12-08 14:08:45 | **一致性维度 C-07（low）**：可能为系统默认赋值或占位值，**不构成确定矛盾**（无第三处数据可对照），但需人工确认是否为真实提取时间的录入。basis：ev_demo_1.collected_at 与 case.created_at 同值 | 七何 W-01（high）将 occurred_at 空串列为「何时」接口未返回；程序维度未就此列条 | 存在两说，需人工核实；两说 severity 均为 low，结论方向一致（均未认定矛盾） |
| X-02 | events seq 断档（缺 1–30、40–132 共 123 个） | **一致性维度 C-01（high）**：事件流不连续，断言断档并量化缺口，断档原因无法判断。basis：seq 实测 [31..39,133] | **程序维度 P-07（medium）**：「序号与时间顺序异常……程序流转的先后链条不完整」，并注明「此为数据可得性问题，不推断程序倒置」。basis：events 返回顺序与 seq 范围 | **期限维度 D-03（high）**「关键时间节点缺失」；**七何 W-07（medium）**「事件序列不连续，早期事件接口未返回」 | 存在两说，需人工核实；跨维度汇总取最高 severity = high（C-01），各原判并列 |
| X-03 | summary「现场留有足迹」而 4 条证据无足迹类 | **一致性维度 C-02（high）**：摘要文字与结构化证据明细**存在矛盾**（摘要所述要素之一在证据明细中无对应项）。basis：summary 原文 与 evidences type 数组 | **证据维度 E-06（medium）**：「无法核实足迹是否已提取、入卷或缺失，此处仅作客观记录，**不作缺失认定**」。basis：evidences 无关联字段；events 无 evidence_id | **七何 W-08（medium）**：「摘要事实要素无明细支撑，接口未返回相关明细，无法核实」 | 存在两说，需人工核实；跨维度汇总取最高 severity = high（C-02），是否属「矛盾」由人工判断 |
| X-04 | 证据状态 DISCOVERED（3 条三维重建）与案件状态 TRANSFERRED 并存 | **证据维度 E-02（high）**：状态不一致，状态含义与后续处理无法核实；「此为状态字段差异的客观提示，**不作为缺失或违法认定**」 | **一致性维度 C-05（medium）**：status 分布与 TRANSFERRED 并存；枚举语义接口未返回，「无法判断该状态与 TRANSFERRED 是否构成实质冲突，列为需人工核实的疑点」 | **七何 W-11（low）**「证明链覆盖是否完整无明细可核」；**程序维度 P-09（low）** EV-0001 SEALED 封存记录无从核实 | 存在两说，需人工核实；跨维度汇总取最高 severity = high（E-02） |
| X-05 | seq 133「组卷 / 存在缺件」（admin，2026-12-20 17:43:23） | **程序维度 P-02（high）**：「组卷缺件为程序环节记录项」，属唯一明确指向程序手续完备性的记录，不推断缺件内容与法律后果 | **文书维度 D-07（medium）**：「已暴露的文书完整性疑点」，缺哪几份、是否已补齐均无明细；**证据维度 E-11（low）**「仅客观记录该事件的存在，**不据此认定证据缺失或卷宗缺件**」 | **一致性维度 C-03（medium）**：组卷「存在缺件」与 TRANSFERRED 并存列为疑点；七何未单独列条 | 存在两说，需人工核实；跨维度汇总取最高 severity = high（P-02） |
| X-06 | occurred_at 为空串（无案发时间） | **期限维度 D-01（high）**：期限起算时间缺失，无法确立任何期限的起算点；不推算、不臆测超期。basis：case.occurred_at 空串 | **七何维度 W-01（high）**：无案发时间字段，接口未返回明细，无法核实 | **证据维度 E-09（low）**：证据采集时间与关键时间节点对应关系无法核实；**程序维度 P-08（medium）**：程序时间节点无法核对；**一致性维度 C-03（medium）**：案发时间无法与事件时间线锚定 | 无实质冲突，定级不同；跨维度汇总取 high，注明各维度原 severity |
| X-07 | documents=3 仅计数无明细 | **文书维度 D-06（high）**：要素/编号/日期/签章/送达/归档均不可核。basis：counts.documents=3；GET /documents → 404 | **程序维度 P-01（high）**：移送手续、移送决定书、签收记录无法核实；**程序 P-03（high）**：立案/受案/管辖无明细可核；**七何 W-10（medium）**：文书类证明无法核实；**证据维度 E-07（medium）**：取证合法性材料未返回 | — | 同一事实的多维度不同侧重，合并为 M-01 |
| X-08 | deadlines=1 仅计数无明细 | **期限维度 D-02（high）**：期限种类、起止日、是否超期、延长审批不可见 | **程序维度 P-06（medium）**：期限审批与延长对程序节点的约束无法核实；**文书维度 D-09（medium）**：无期限类文书/审批文书可供核对；**期限 D-04（medium）**：延长/审批记录不可见 | — | 同一事实的多维度不同侧重，合并为 M-02 |
| X-09 | 三维重建证据制作/采集程序 | **证据维度 E-04（medium）**：疑为同场景重复扫描/重复入库，去重与同一性标识未返回；**E-05（medium）** 制作人/制作方法/原始数据来源未返回 | **程序维度 P-10（low）**：取证程序性记录缺失，入库事件与证据采集时间对应关系待核；**程序 P-05（medium）** 勘验检查/搜查扣押/鉴定审批与笔录无法核实 | **一致性维度 C-04（medium）**：仅可凭 code/时间/文字推断对应，FILE-30268cad 无同名 code 事件 | 存在表述差异，需人工核实；跨维度汇总取最高 severity = medium |
| X-10 | 文书—证据—事件关联字段缺失 | **证据维度 E-06（medium）**：证据间相互印证缺少可直接比对的结构化字段 | **文书维度 D-08（medium）**：无法把 3 份文书与 4 条证据、时间线节点对齐 | **程序 P-07（medium）**、**一致性 C-04（medium）**、**七何 W-09（medium）** 均就同一缺口从各自维度提示 | 同一事实，合并为 M-03 |
| X-11 | annotations=15 仅计数、3 条「现场标注」事件 | **一致性维度 C-08（low）**：seq 37 与 seq 34 文字重复，标注数与事件数无法对应，列为「无法判断」 | **程序维度 P-08（medium）**：标注 15 条无明细，现场勘查/标注的时间基础缺失 | **七何「何地」「何物」** 均记 annotation_count=15 无明细 | 同一事实不同侧重，合并入 M-04 |

---

## 5. 跨维度风险清单（合并去重，按 high / medium / low 归并）

归并规则：同一数据事实被多个维度提及时合并为一条；**跨维度 severity 取各维度原判之最大值**，并注明各维度原 severity 与出处编号；不简单相加。共 19 条风险（high 9 / medium 8 / low 2，另 L-03 为一致项）。「无法核实/接口未返回」是本案风险的主要形态，合并表列出各风险涵盖的原始编号；单维度特有、未被合并的条目（如 L-01、L-02、L-03、M-09）亦已在表中列明出处。

### 5.1 HIGH（跨维度最高定级为 high）

| 风险编号 | 风险项（合并后） | 涉及维度与原 severity | 合并的原始编号 | 重复次数 | 回溯底稿证据出处 |
|---|---|---|---|---|---|
| H-01 | **期限起算依据缺失**：case.occurred_at 为空串；counts.deadlines=1 无明细——期限种类、起止、是否超期、延长审批均不可核；起算点无法确立 | deadline(high), deadline(high), seven_w(high), evidence(low), procedure(medium), consistency(medium) | D-01, D-02, W-01, E-09, P-08, C-03 | 6 | case.occurred_at（空串）；counts.deadlines=1；GET /deadlines → 404（底稿 §1、§6.1、§7 缺口#2、#5） |
| H-02 | **事件时间线 seq 断档与关键节点缺失**：seq 1–30、40–132 共 123 个序号未返回；立案/强制措施/移送等节点无从还原；events 仅 10 条、仅 5 字段、无关联字段 | consistency(high), deadline(high), procedure(medium), seven_w(medium) | C-01, D-03, P-07, W-07 | 4 | events[] seq = [31..39,133]；GET /events、/timeline、/logs → 404（底稿 §5、§7 缺口#6、#10） |
| H-03 | **文书明细缺失**：counts.documents=3 仅计数；文书名称/文号/种类/日期/签章/送达/归档不可核；移送手续、立案/受案/管辖文书、文书类证明、取证合法性材料均无法核实 | document(high), procedure(high), procedure(high), seven_w(medium), evidence(medium) | D-06, P-01, P-03, W-10, E-07 | 5 | counts.documents=3；GET /documents → 404；顶层键无 documents（底稿 §2、§4、§7 缺口#1） |
| H-04 | **组卷记录「存在缺件」**（seq 133，admin，2026-12-20 17:43:23）：缺件具体项、涉及材料、是否补正、补正记录均接口未返回；与 TRANSFERRED 状态并存的疑点 | procedure(high), document(medium), consistency(medium), evidence(low) | P-02, D-07, C-03, E-11 | 4 | events seq 133（底稿 §5）；counts.documents=3、deadlines=1 无明细 |
| H-05 | **人员明细缺失，何人为 ③ 接口未返回**：counts.persons=0、person_count=0，GET /persons → 404；不能认定「无涉案人员」；强制措施、讯问、告知与签收环节无任何明细可核 | seven_w(high), procedure(medium) | W-03, P-04 | 2 | counts.persons=0；无 persons 数组；GET /persons → 404（底稿 §6.2、§7 缺口#4） |
| H-06 | **证据保管链、提取与完整性信息缺失**：4 条证据仅 6 字段；提取人/提取方法/存放位置/流转记录/鉴定/数量重量/关联人员/关联文书均未返回；EV-0001 原始载体、提取手续、完整性校验未返回 | evidence(high), evidence(high), procedure(medium, P-05 取证审批与笔录), evidence(low, E-12 字段缺口) | E-01, E-03, P-05, E-12 | 4 | evidences 对象 6 字段；GET /evidences、/evidences/ev_demo_1 → 404（底稿 §3 字段级缺口、§7 缺口#8） |
| H-07 | **证据状态 DISCOVERED ↔ SEALED ↔ TRANSFERRED 并存**：3 条三维重建证据仍为 DISCOVERED，仅 EV-0001 为 SEALED，状态含义与后续固定/封存处理无法核实 | evidence(high), consistency(medium), seven_w(low), procedure(low, P-09) | E-02, C-05, W-11, P-09 | 4 | evidences[].status；case.status；枚举说明未返回（底稿 §1、§3） |
| H-08 | **摘要「足迹」无对应证据明细**：summary 称「现场留有足迹与监控片段」，4 条证据中无足迹/痕迹类证据记录 | consistency(high), seven_w(medium), evidence(medium) | C-02, W-08, E-06 | 3 | case.summary；evidences[] type/description（底稿 §1、§3） |
| H-09 | **何地 / 何物 / 何果 接口未返回**：无地点字段（仅名称性提及）；无涉案物品名称/数量/价值/权属；无损失/后果字段（severity 仅为分级标识） | seven_w(high ×3) | W-02, W-04, W-05 | 3 | case 对象无地点/物品/后果字段；evidence 6 字段；annotation_count=15 无明细（底稿 §1、§3、§6.3） |

### 5.2 MEDIUM（跨维度最高定级为 medium）

| 风险编号 | 风险项（合并后） | 涉及维度与原 severity | 合并的原始编号 | 回溯底稿证据出处 |
|---|---|---|---|---|
| M-01 | **文书—证据—事件关联字段缺失**：events 无 evidence_id/document_id；evidences 无关联字段；FILE-30268cad 无同名 code 事件（仅凭时间/文字推断） | evidence(medium), document(medium), procedure(medium), consistency(medium), seven_w(medium) | E-06, D-08, P-07, C-04, W-09 | events 5 字段；evidences 6 字段（底稿 §3、§5 时间线备注、§7 缺口#7） |
| M-02 | **期限延长/审批及期限类文书不可见**：events 无延长审批类事件，/logs、/timeline 404；无期限类文书可供核对 | deadline(medium), document(medium), procedure(medium) | D-04, D-09, P-06 | counts.deadlines=1 无明细；events 10 条无期限事件（底稿 §5、§6.1） |
| M-03 | **三维重建证据制作/采集程序记录缺失**：疑为同场景重复扫描/重复入库，去重与同一性标识未返回；制作人/制作方法/原始数据来源/监管链未返回 | evidence(medium ×2), procedure(low) | E-04, E-05, P-10 | evidences description「本地扫描生成」「现场扫描生成」；events seq 31/32/33/34/35/36/37/38/39（底稿 §3、§5） |
| M-04 | **标注明细缺失**：annotation_count=15，明细接口 404；3 条「现场标注」事件（seq 34/36/37）中 seq 37 与 34 文字重复，标注数与事件数无法对应 | procedure(medium), consistency(low) | P-08(标注部分), C-08 | annotation_count=15；GET /annotations → 404；events seq 34/36/37（底稿 §5、§6.3） |
| M-05 | **何证：文书类证明无法核实**：3 份文书仅有计数、明细接口未返回，无法核实其名称/种类/是否属于七何要素的证明文书（与 H-03 同源，按七何维度单列） | seven_w(medium) | W-10 | 同 H-03 |
| M-06 | **证明标准支撑情况无分析字段**：4 条证据中 3 条为同一类数字重建（描述自述为「辅助证据材料」），无鉴定意见、书证、物证、证人证言等明细；无「数额/价值认定」「嫌疑人同一性认定」字段 | evidence(medium) | E-08 | counts.evidence=4；evidences[]；counts.documents=3 等无明细（底稿 §2、§3） |
| M-07 | **非法证据排除线索无法评估**：讯问/询问/辨认笔录、搜查扣押手续、取证人员与时间地点等材料接口未返回 | evidence(medium) | E-07 | persons 明细未返回；documents 明细未返回（底稿 §6.2、§4、§7 缺口#1、#4） |
| M-08 | **摘要「夜间」「22:13-22:31」仅为片段性表述**：无案发时间字段佐证，监控片段起止时间未经核实（是否覆盖案发时段、是否存在时差均无明细） | seven_w(medium) | W-06 | case.summary「夜间」；EV-0001 description；case.occurred_at 空串 |
| M-09 | **组卷与建案时间跨度线索**：seq 133（2026-12-20 17:43:23）晚于 created_at（2026-12-08 14:08:45）约 12 天；不构成超期结论 | deadline(medium) | D-05 | events seq 133；case.created_at；status=TRANSFERRED（底稿 §1、§5） |

### 5.3 LOW（仅 low 定级）

| 风险编号 | 风险项（合并后） | 涉及维度与原 severity | 合并的原始编号 | 回溯底稿证据出处 |
|---|---|---|---|---|
| L-01 | **events 数组返回顺序非 seq 有序**：seq 133 置顶，其后降序 39→31（「最新一条置顶 + 其余降序」混合排序），下游若按数组下标理解为时间先后会失真 | consistency(low) | C-06 | events 数组下标顺序 = [133,39,…,31]（底稿 §5） |
| L-02 | **证据编号规则不统一**：3 条 FILE- 前缀，1 条 EV-0001（id 为 ev_demo_1，呈示例/初始数据命名特征）；编码规则说明未返回 | evidence(low) | E-10 | evidences[].code（底稿 §3） |
| L-03 | **一致项（无需整改，供人工对照）**：case_no=A2026-00001 三处一致；id、title、status、created_at 一致；counts.evidence=4=4；persons 0=0；seq 31–39 内部连续且 at 单调；usage 自洽（calls=0）；两次 case_overview 一致 | document(low) | D-10 | 底稿 §1、§2；consistency `consistent_checks` 15 项 |

**跨维度汇总计数**（以合并后条目计）：high 9 / medium 8 / low 2 = 19 条风险，另 L-03 为一致项（供对照，非风险）。五维原始 findings 合计 51 条（high 17 / medium 23 / low 11），其中「接口未返回/无法核实」类条目跨维度反复出现，已按同一事实合并为上述 19 条；各维度原 severity 与原始编号均在表中保留。

---

## 6. 优先补正建议

按「先补数据、再核实体、后补系统」排序，建议由办案人员按下列顺序推进；每条注明来源维度，具体操作可参照各维度 JSON 的 `suggestion` 原文。

### 第一优先（解除「无法核实」的数据缺口，必须先调原件）

| 序号 | 事项 | 对应风险 | 来源维度 |
|---|---|---|---|
| 1 | 调取 `documents` 明细（3 份文书的名称/文号/种类/日期/签章/送达/归档），逐份核对与 TRANSFERRED 状态对应的移送手续、移送决定书与签收记录；另调取立案/受案/管辖类文书 | H-03 | document D-06；procedure P-01、P-03 |
| 2 | 调取 `deadlines` 明细（1 条：期限类型、起算日、届满日、状态、延长审批），并以案发时间/受案立案日期为起算依据复算；**拿到明细前不得据计数推断超期** | H-01、M-02 | deadline D-01、D-02、D-04；procedure P-06 |
| 3 | 补录或调取 `occurred_at`（受案登记、110 接处警记录、监控原始时间戳、现场勘查起止时间） | H-01 | deadline D-01；seven_w W-01；procedure P-08 |
| 4 | 调取完整事件流水（seq 1–30、40–132，含分页/total 字段）与 /timeline、/logs；补齐前不得以现有 10 条事件作为完整时间线使用 | H-02 | consistency C-01；procedure P-07；seven_w W-07 |
| 5 | 向组卷人（seq 133，actor=admin）核实「存在缺件」的缺件清单、涉及材料、是否已补正及补正记录，形成整改记录并归档 | H-04 | procedure P-02；document D-07 |
| 6 | 调取人员明细与强制措施/讯问/告知类文书（persons 接口 404）；若确未采取强制措施，取得办案人书面说明并附卷 | H-05 | seven_w W-03；procedure P-04 |
| 7 | 调阅 4 条证据的提取笔录、扣押清单、入库登记、保管链流转记录、存放位置；EV-0001 调取原始载体、提取手续、完整性校验（哈希）与封存/启封记录 | H-06、H-07 | evidence E-01、E-03；procedure P-05、P-09 |
| 8 | 核对 3 条三维重建证据的扫描对象、生成时间、文件标识与制作/采集记录，确认是否同一模型多版本或重复入库并做去重说明；调取现场勘验检查笔录与勘验图 | M-03 | evidence E-04、E-05；procedure P-10 |
| 9 | 核实「足迹」是否已提取、入卷；如未提取，复核 summary 表述是否需修正；如存在而未登记，补录入卷 | H-08 | consistency C-02；seven_w W-08；evidence E-06 |
| 10 | 调取 15 条标注的明细（内容/坐标/标注人/时间/关联证据），确认其对应地点与物品，并与 3 条标注事件的对应关系 | M-04 | procedure P-08；consistency C-08 |

### 第二优先（七何要素与证明结构）

| 序号 | 事项 | 对应风险 | 来源维度 |
|---|---|---|---|
| 11 | 调阅现场勘查笔录/现场图/现场照片及三维重建模型，确认详细地址、库区位置与「东门」监控的方位对应；补录案件地点字段 | H-09（何地） | seven_w W-02 |
| 12 | 调取扣押决定书/扣押清单、物品提取记录、价格认定结论书、权属证明，核实被盗物品名称、数量、价值、特征；核实作案工具是否提取在案 | H-09（何物） | seven_w W-04 |
| 13 | 调取价格认定结论书/被害人损失陈述/追缴发还记录，核实损失数额与追回情况；severity=HIGH 不能替代后果要素事实 | H-09（何果） | seven_w W-05 |
| 14 | 在卷内证据目录与证据来源说明中逐份载明证明对象（对应七何要素），建立证据与要素对应表；三维重建类材料注明证明目的与局限性 | M-01、M-05 | seven_w W-09、W-10；evidence E-06 |
| 15 | 调取讯问/询问笔录、辨认笔录、搜查扣押笔录、同步录音录像，逐项核查取证主体、时间地点、程序与权利保障；如发现瑕疵，另行评估其可采性 | M-07 | evidence E-07 |
| 16 | 核对证据编号（FILE- 与 EV- 两套编码）与卷内证据目录、扣押清单是否一致；统一并在台账中注明对应关系 | L-02 | evidence E-10 |

### 第三优先（系统与台账层面）

| 序号 | 事项 | 对应风险 | 来源维度 |
|---|---|---|---|
| 17 | 建议办案系统为 events 增加关联对象字段（evidence_id / document_id），以便程序化核对；证据台账补充提取人、提取方法、保管链、鉴定、数量、关联人员与关联文书字段 | M-01、H-06 | evidence E-06、E-12；document D-08 |
| 18 | 核实 events 接口排序约定（是否「置顶最新」），下游使用时间线时按 seq 或 at 显式重排，勿依赖数组下标顺序 | L-01 | consistency C-06 |
| 19 | 明确 DISCOVERED / SEALED / TRANSFERRED 等枚举的系统定义，并请办案人确认移送时证据应处状态 | H-07 | evidence E-02；consistency C-05 |
| 20 | 核实 EV-0001 的实际提取时间（collected_at 是否代表真实采集时间 / 是否为系统默认赋值）及 occurred_at 为空的原因 | X-01 | evidence E-09；consistency C-07 |

---

## 7. 数据限制与审查局限

### 7.1 数据限制（接口未返回明细，无法核实）

底稿 §7 已列出 15 项缺口，简要归并为：

| # | 缺口项 | 状态 | 已尝试接口与返回 |
|---|---|---|---|
| 1 | 文书明细（名称、文号、种类、日期、签名、送达、归档） | 仅 counts.documents=3 | case_overview 无 documents 数组；GET /cases/case_demo_1/documents → 404 |
| 2 | 期限明细（类型、起止日、是否超期、延长审批） | 仅 counts.deadlines=1 | case_overview 无 deadlines；GET /deadlines → 404 |
| 3 | 标注明细（15 条） | 仅 annotation_count=15 | case_overview 无 annotations；GET /annotations、?limit=100 → 404 |
| 4 | 人员明细（嫌疑人/被害人/证人/办案人） | counts.persons=0，无明细 | GET /persons → 404 |
| 5 | 案发时间 occurred_at | 返回空字符串 | case_overview → case.occurred_at |
| 6 | 更早事件与 seq 1–30、40–132 | 接口未返回 | /events、/timeline、/logs → 404 |
| 7 | 事件关联对象字段 | 接口未返回 | events 对象仅 seq/actor/kind/detail/at |
| 8 | 证据保管链/提取人/提取方法/存放位置/关联/鉴定 | 接口未返回 | evidences 对象仅 6 字段；/evidences/ev_demo_1 → 404 |
| 9–14 | 图谱 graph、时间线 timeline、单条案件详情 GET /cases/{id}、/overview 系列、AI 用量明细、接口文档 /openapi.json /docs | 接口未返回（用量为空 calls=0） | 均 HTTP 404「接口不存在」 |
| 15 | 顶层审计字段（updated_at、created_by 等） | 接口未返回 | case 对象仅 10 字段 |

可用接口：`list_cases`、`case_overview`、`usage`、`health`、`request GET /cases`。全部调用为只读 GET；未调用任何写操作或业务 Agent。接口连通性健康检查返回 `xizhao-agent ok`。

### 7.2 审查局限

1. **审查基于只读接口可得数据**。五维 findings 与底稿一致，均未对缺失字段做推测补写；因此本报告中大量结论形态为「接口未返回明细，无法核实（需人工到原系统调取）」，而非「存在违法」「存在缺件」等实体结论。
2. **审查范围不含实体认定**。本报告不评价罪与非罪、证明是否充分、证据是否可采、量刑情节、测谎或鉴定意见；法条与规范依据一律待核，未引用具体条文数字。
3. **枚举语义未返回**。DISCOVERED / SEALED / TRANSFERRED / HIGH 等原样值为系统取值，其官方语义接口未返回，相关判断均列为「需人工核实」。
4. **时间字段混淆风险**。events.at、created_at、collected_at 均为系统操作/入库时间，**不是案发时间**；occurred_at 为空串，不得以其他时间字段推定案发时间。
5. **各维度独立性**。五维 findings 独立生成，同一事实的表述差异（见 §4）已原样保留，未作抹平或裁决。
6. **本报告仅为办案辅助**，须由办案人员结合原始卷宗、法定程序与实体法人工复核后作出判断。

### 7.3 需人工调取材料清单

| # | 材料 | 对应维度/风险 | 说明 |
|---|---|---|---|
| 1 | 3 份文书的完整元数据与正文（documents 明细） | H-03 | 名称、文号、种类、日期、签章、送达回执、归档状态；并调取立案决定书/受案登记表/管辖依据/移送决定书/接收回执 |
| 2 | 1 条期限记录明细（deadlines） | H-01、M-02 | 期限类型、起算日、届满日、状态、延长审批表/批准记录/期限变更单 |
| 3 | 完整事件流水（seq 1–30、40–132）与 /timeline、/logs | H-02 | 含受案、立案、勘查、取证、组卷（seq 133）、移送各节点时间与操作人 |
| 4 | seq 133 组卷「存在缺件」的缺件清单与补正记录 | H-04 | 向 actor=admin 核实 |
| 5 | 人员明细（persons）与讯问/询问/辨认笔录、告知书、签收记录、同步录音录像 | H-05、M-07 | 若确未采取强制措施，取得办案人书面说明并附卷 |
| 6 | 讯问/询问笔录、搜查扣押笔录、辨认笔录 | M-07 | 核查取证主体、时间地点、程序与权利保障 |
| 7 | 4 条证据的提取笔录、扣押清单、入库登记、保管链流转记录、存放位置、鉴定材料 | H-06 | 证据台账补录交接人/时间/存放位置 |
| 8 | EV-0001 原始载体（硬盘/存储设备）编号、提取人、提取时间地点、提取方法、完整性校验值、时间戳说明、调取通知书、封存清单、封存/启封记录 | H-06、X-01 | 核对 22:13-22:31 片段与案发时段对应、有无设备时差 |
| 9 | 3 条三维重建的扫描设备、扫描人员、扫描时间地点、原始点云数据、模型制作/处理过程、文件标识/哈希、版本说明、现场勘验笔录与勘验图编号 | M-03 | 确认是否同一模型多版本/重复入库并做去重说明；制作人及制作方法说明 |
| 10 | 15 条标注明细（标注内容、坐标、标注人、时间、关联证据） | M-04 | 经现场标注功能导出；核对所指地点与物品 |
| 11 | 现场勘查笔录/现场图/现场照片/现场模型 | H-09（何地） | 确认详细地址、库区位置、与「东门」监控方位对应 |
| 12 | 扣押决定书/扣押清单、物品提取记录、价格认定结论书、权属证明 | H-09（何物、何果） | 被盗物品名称、种类、数量、价值、特征、权属；损失数额与追回情况；作案工具是否在案 |
| 13 | 被害人陈述、追缴发还记录、报案人陈述、证人证言、户籍/身份信息 | H-05、H-09 | 核实人员身份角色与损失后果 |
| 14 | 现场勘验笔录、痕迹检验鉴定文书（涉「足迹」） | H-08 | 核实足迹是否提取、入库；如未提取，复核 summary 表述 |
| 15 | 监控视频原始文件（含拍摄时间戳）与时间核对记录 | M-08、X-01 | 核对时间戳、设备时差、与报案/接警时间比对 |
| 16 | 案件状态变更记录（status_history / 移送时间）与枚举定义说明 | H-07、X-01 | 确认 TRANSFERRED 对应时间节点及组卷后有无缺件补正事件 |
| 17 | 卷内证据目录与证据—文书—事件对应关系表 | M-01 | 核对文书覆盖、证据编号与扣押清单一致性 |
| 18 | 以原始纸质/电子卷宗为准的补充核对 | 全部 | 接口未返回不等同于原卷宗不存在相应材料 |

---

**声明（尾）：本报告仅作办案辅助，不构成法律意见、执法决定或任何实体认定依据，全部结论须人工复核。**

> 本报告全部发现均可回溯至《A2026-00001 数据底稿》及五维 findings 原始记录（`A2026-00001-findings-{procedure,evidence,deadline-document,consistency,seven-w}.json`）；未引入五维 findings 与底稿之外的新事实。凡数据缺失处，一律表述为「接口未返回明细，无法核实」，未作「卷宗缺件」「未立案」「无嫌疑人」等任何实体认定。
