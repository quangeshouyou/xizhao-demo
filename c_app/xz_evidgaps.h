#ifndef XZ_EVIDGAPS_H
#define XZ_EVIDGAPS_H

/* 犀照 · 待补证据清单（大模型 · 真实数据 · 可核对引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /evidence/gaps                           （只读计算，不写 DB/文件，可 viewer 放行）
 *   请求体：{"case_id":"必填（案件 id 或案号）",
 *            "focus":"可选：特别关注的罪名/方向/阶段"}
 *   处理：与 /brief/generate（XzCaseBrief）同构，HandleJsonComputeHttp(..., XzEvidGaps, "...")。
 *
 * 入口：char* XzEvidGaps(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"evidence_gaps", case_id, case_type, existing_count:N,
 *    gaps:[{id,evidence_needed,category,reason,priority,basis,how_to_collect,
 *           related_refs:[ref_id]}],
 *    have:[{text,refs:[ref_id]}], have_summary, notes:[string], summary,
 *    citations:[{ref_id,type,title,snippet}],
 *    candidate_count:N, requires_human_review:true}
 *   其中 existing_count 为本案 evidence 表登记的证据条数（真实 COUNT）；
 *   gaps[i].id 形如 gap_1..gap_8（C 侧按保留顺序重编）；priority 为 high|medium|low；
 *   category 归一为：物证/书证/电子数据/证人证言/鉴定意见/勘验检查/视听资料/其他。
 * 失败返回：
 *   {ok:false, tool:"evidence_gaps",
 *    code:"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *
 * 反幻觉与规范化：
 *   - 候选池只来自真实 SQLite 中该案件的只读数据：cases / evidence /
 *     evidence_items / documents / deadlines / measures / inquiry_clues /
 *     case_memory / health_issues / memory_conflicts / case_events /
 *     scene_worlds / case_persons+persons（仅姓名/性别/标签/角色，不读证件号）/
 *     properties；每条候选有唯一 ref_id（case:/evidence:/evidence_item:/document:/
 *     deadline:/measure:/clue:/memory:/issue:/conflict:/event:/world:/person:/
 *     property:<id>）。不读取 app_settings / users / auth_sessions 等表。
 *   - 模型返回的 have[].refs 与 gaps[].related_refs 只保留候选池中逐字存在的
 *     ref_id（去重、每条最多 6 个）；citations 由 C 侧按首次出现顺序回填真实
 *     type/title/snippet。
 *   - have 条目：text 为空的丢弃；过滤后 refs 全部无效的 have 条目整条丢弃
 *     （不可追溯不保留）。
 *   - gaps 条目：evidence_needed 为空的丢弃；过滤后 related_refs 为空时仍保留
 *     （related_refs:[]），绝不编造引用；缺省字段用中性说明占位（basis 写明
 *     “请以现行法律为准”），不以模型未给出内容冒充确定结论。
 *   - 数量限制：gaps<=8、have<=8、notes<=6；单字段按 UTF-8 边界截断。
 *   - 截断重试：模型返回无法解析为 JSON 时，自动以 max_tokens=8192 + 压缩候选
 *     提示再调用 1 次；仍失败则透明返回 LLM_INVALID_JSON，绝不编造 gaps。
 *   - 失败透明：LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR，不降级规则假装成功。
 *   - 固定 requires_human_review=true：本结果仅作办案辅助，取证标准以现行法律、
 *     司法解释及办案规范为准，须办案人员逐项人工复核。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量；
 *       不使用 Windows 专属 API；除 XzEvidGaps 外所有辅助函数均为 static）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzEvidGaps(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_EVIDGAPS_H */
