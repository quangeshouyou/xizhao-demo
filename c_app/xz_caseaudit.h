#ifndef XZ_CASEAUDIT_H
#define XZ_CASEAUDIT_H

/* 犀照 · 案件终检报告（确定性终检清单 + 大模型总结/整改建议 + 反幻觉引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何已有文件）：
 *   POST /casefile/audit    （只读计算，可由 viewer 放行；不写 DB、不写文件、不访问网络，
 *                            仅 options.use_ai=true 时经既有 ai.c 调用已配置的大模型）
 *   请求体：{"case_id":"必填（案件 id 或案号）","options":{"use_ai":true|false}}
 *     - options 可省略；options.use_ai 缺省为 true；仅接受布尔值或 0/1。
 *     - options.use_ai=false 时完全跳过模型调用（不要求模型已配置）。
 *
 * 入口：char* XzCaseAudit(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败返回 ok:false JSON 并写 err。
 *
 * 成功响应（字段顺序固定）：
 * {
 *   "ok":true, "tool":"case_audit", "case_id":"真实案件 id", "case_no":"", "case_title":"",
 *   "generated_at":"YYYY-MM-DD HH:MM:SS",
 *   "stats":{"ok":N,"warn":N,"fail":N,"unknown":N,"total":N,"score":N},
 *   "sections":[
 *     {"dimension":"证据完整性|证据保管链|法定期限|冲突矛盾|文书|时间线|讯问质量|线索待办|现场重建|其他",
 *      "status":"ok|warn|fail|unknown", "summary":"...",
 *      "checks":[{"item":"...","status":"ok|warn|fail|unknown","detail":"...","refs":["..."]}]}
 *   ],
 *   "missing_tables":["..."], "warnings":["..."],
 *   "ai_summary":"...", "top_risks":[{"risk":"...","severity":"high|medium|low","refs":["..."]}],
 *   "recommendations":[{"action":"...","priority":"high|medium|low","refs":["..."]}],
 *   "notes":["..."],
 *   "citations":[{"ref_id":"...","type":"...","title":"...","snippet":"..."}],
 *   "candidate_count":N, "ai_enhanced":true|false,
 *   "ai_error":"", "ai_error_code":"",
 *   "markdown":"...", "requires_human_review":true
 * }
 *
 * 失败返回：
 *   {"ok":false,"tool":"case_audit","code":"...","message":"..."} 并写 err。
 *   顶层错误码：
 *     NO_INPUT            请求体为空
 *     BAD_REQUEST         非法 JSON、缺少/空 case_id、options 或 use_ai 类型非法
 *     CASE_NOT_FOUND      cases 表无匹配 id/案号（含空库）
 *     DB_UNAVAILABLE      g_db 未就绪或内存不足
 *     DB_ERROR            cases 表缺失或基础查询失败
 *   模型错误码（确定性终检照常成功返回，不使顶层 ok 变 false）：
 *     LLM_UNAVAILABLE     未配置模型（或调用时明确返回未配置）
 *     LLM_INVALID_JSON    首次与一次重试后仍无法解析/无有效内容
 *     LLM_ERROR           模型调用失败（网络/HTTP/其他）
 *   上述 LLM_* 会写入 ai_error_code，同时 ai_enhanced=false、ai_error 为中文说明；
 *   sections/stats/missing_tables/warnings/markdown 等确定性结果保持完整，顶层 ok=true。
 *
 * 确定性判定（纯 C + 只读 SQLite，SQL 全部参数绑定；只用表真实存在的列，缺表跳过）：
 *   1) 证据完整性 evidence：证据数=0 -> fail；缺 hash -> fail；缺 source/description/
 *      collected_at -> warn；status 非 SEALED（并兼容“封存/已封存”）-> warn。
 *   2) 证据保管链 evidence + evidence_custody：
 *      - 每条证据按 rowid 升序重算 SHA-256，canonical 与 xz_custody 一致：
 *          prev_hash|evidence_id|action|from_party|to_party|at（初始 prev_hash=GENESIS）
 *        任一行 hash/prev_hash 缺失或不符 -> fail；全部通过 -> ok；无记录 -> unknown。
 *      - 无保管记录的证据：部分缺失 -> warn；全部缺失 -> fail；仅当证据表/保管表存在才核查。
 *   3) 法定期限 deadlines：未完成状态=非 DONE/COMPLETED/CLOSED/FINISHED/CANCELLED；
 *      按本机当前本地时间与 due_at（YYYY-MM-DD[ T]HH:MM[:SS]）比较：
 *      已过期 -> fail；未来 24 小时内到期 -> warn；未完成但 due_at 空/不可解析 -> warn；
 *      无期限记录 -> warn；全部完成/关闭 -> ok。
 *   4) 冲突矛盾 memory_conflicts + kg_conflicts（可选表）：
 *      未解决状态=非 RESOLVED/CLOSED/DISMISSED/IGNORED/REJECTED（空状态按未解决）；
 *      任一表存在未解决记录 -> warn；无未解决 -> ok；表缺失 -> unknown 并记 missing_tables。
 *   5) 文书 documents：文书数=0 -> fail；未发现“立案决定书/不予立案通知书” -> fail；
 *      立案类文书均为 DRAFT -> warn；未发现标题/类型含“受案”的文书 -> warn（沿用现有
 *      核心文书清单口径，不引用/编造任何法条）；案件状态为 TRANSFERRED/CLOSED 时，
 *      “起诉意见书”与“不予立案通知书/不起诉”均缺失 -> warn，存在但均草稿 -> warn；
 *      存在 DRAFT -> warn；内容为空 -> warn；状态为空或不在可识别集合
 *      （DRAFT/SEALED/SERVED/APPROVED/ARCHIVED/SIGNED/FINAL/PUBLISHED/REVOKED/
 *       CANCELLED/VOID）-> warn。仅按真实 documents 行统计，不推断法律规范条文号。
 *   6) 时间线 case_events：事件数=0 -> fail；at 缺失 -> warn（缺失超过 50% -> fail）；
 *      哈希链逐行重算并比对 prev_hash/hash（case_events.seq 为全局自增，不按本案序号连续性判定）。canonical 兼容代码库中
 *      两种真实写法：
 *        A（主规范）prev_hash|case_id|kind|detail|at
 *        B（取证插件旧规范）prev_hash|case_id|actor|kind|detail
 *      任一匹配且 prev_hash 衔接前一条已存 hash 视为该行通过；断链/缺失 -> fail；
 *      无事件 -> unknown。detail 原样参与哈希，不做裁剪。
 *   7) 讯问质量 interrogation_qc_alerts + interrogation_reports（可选表）：
 *      告警未处理状态=非 RESOLVED/CLOSED/DISMISSED/IGNORED/ACKED/HANDLED；
 *      未处理告警>0 -> warn；告警表存在且 0 条 -> ok；报告表存在但 0 条 -> warn。
 *   8) 线索待办 inquiry_clues + agent_todos（可选表）：
 *      inquiry_clues 若存在 status 列则按其判断未处理，否则该表无处理状态列，全部按待处理计；
 *      未处理线索>0 -> warn。agent_todos 未完成状态=非 DONE/COMPLETED/CANCELLED/CLOSED；
 *      未完成待办>0 -> warn。0 条 -> ok。
 *   9) 现场重建 recon_jobs + scene_models（可选表）：
 *      recon_jobs 有 failed/error/canceled -> warn；有非成功/失败/取消的进行中状态 -> warn；
 *      scene_models 0 条 -> warn；model_path 缺失 -> warn；全部正常 -> ok。
 *  10) 其他：案件基础字段 case_no/title/status 缺失 -> fail；occurred_at 缺失 -> warn；
 *      health_issues 未关闭（非 RESOLVED/IGNORED/CLOSED，含 open/converted）>0 -> warn。
 *
 *   section.status = 该分区 checks 中最严重状态（fail > warn > unknown > ok）；
 *   stats 按所有检查项逐项计数；total 为检查项总数；
 *   score = round(100 * stats.ok / stats.total)（四舍五入取整，total=0 时为 0）。
 *   score 仅表示“确定性检查项中 status=ok 的比例”，不是案件质量、法律评价或定罪量刑依据。
 *
 * 候选池与反幻觉：
 *   - 候选池只来自本案真实行（case/evidence/custody/document/deadline/conflict/kg_conflict/
 *     event/alert/report/clue/todo/recon/scene_model/issue），ref_id 前缀分别为
 *     case:/evidence:/custody:/document:/deadline:/conflict:/kgconflict:/event:/alert:/
 *     report:/clue:/todo:/recon:/model:/issue:<真实 id 或 seq>。
 *   - 模型返回 refs 必须逐字命中候选池；C 侧过滤、去重，无有效 refs 的 top_risks /
 *     recommendations 条目整条丢弃；citations 由 C 侧按保留条目 refs 顺序回填真实
 *     type/title/snippet；markdown 由 C 侧拼装，不信任模型返回的 markdown。
 *   - 首次调用 max_tokens=4096；返回为空、非 JSON、无有效内容视为截断/解析失败，
 *     使用压缩提示（精简检查+候选）并以 max_tokens=8192 重试 1 次；仍失败则
 *     ai_enhanced=false + ai_error_code=LLM_INVALID_JSON，确定性结果照常返回。
 *   - 若模型返回中包含编造 refs 或被丢弃条目，会在 warnings 中如实记录数量。
 *
 * 限制与安全：
 *   - 只读查询 cases/evidence/evidence_custody/documents/deadlines/memory_conflicts/
 *     kg_conflicts/case_events/interrogation_qc_alerts/interrogation_reports/inquiry_clues/
 *     agent_todos/recon_jobs/scene_models/health_issues；不读取 app_settings/users/
 *     auth_sessions 等配置或凭据表（模型配置仅由 ai.c 内部读取）。
 *   - 缺表/缺列/查询失败不会崩溃：跳过并写入 missing_tables/warnings，对应检查为 unknown。
 *   - 候选池上限 240 条 / 预算 40000 字节；超出时发出 warning；检查项 refs 最多 12 个。
 *   - 全模块除入口 XzCaseAudit 外均为 static；C99；无多字节字符常量；无 Windows-only
 *     API（时间使用标准 time/localtime；不出现 _stricmp/_snprintf 等）。
 *   - 终检报告为办案辅助，固定 requires_human_review=true，须人工逐项复核，不得直接
 *     作为法律结论；大模型输出可能不准确，引用可由 ref_id 回库核对。
 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzCaseAudit(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CASEAUDIT_H */
