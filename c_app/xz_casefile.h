#ifndef XZ_CASEFILE_H
#define XZ_CASEFILE_H

/* 犀照 · 卷宗一键组卷 / 归档体检（真实案件数据 · 确定性组卷 · 缺项体检 · 可导出 Markdown）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /casefile/build                          （只读计算，不写 DB/文件，可 viewer 放行）
 *   请求体：
 *     {"case_id":"必填（案件 id 或案号）",
 *      "options":{"use_ai":true|false, "include_pages":true|false}}
 *     use_ai 省略时默认 true（仅在模型可用时调用）；include_pages 省略时默认 true。
 *   处理：HandleJsonComputeHttp(..., XzCaseFile, "卷宗组卷失败")，与 /brief/generate 同构。
 *
 * 入口：char* XzCaseFile(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"case_file", case_id, case_no, case_title,
 *    volumes:[{volume_no, name, items:[{order, title, doc_type, ref, date,
 *                                      pages_estimate, missing, source}], pages_total}],
 *    total_pages_estimate:N, material_count:N,
 *    missing:[{item, category, reason, priority:"high|medium|low", suggestion, refs:[ref_id]}],
 *    checklist:[{item, ok:true|false|"unknown", detail}],
 *    citations:[{ref_id, type, title, snippet}],
 *    summary, markdown, ai_enhanced:true|false, ai_error, warnings:[string],
 *    candidate_count:N, requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"case_file",
 *    code:"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    message}
 *   说明：组卷与缺项体检为确定性计算，成功时永远返回 ok:true；AI 补充为可选增强，
 *   模型未配置/调用失败/返回非法/截断重试后仍失败时 ok 仍为 true，
 *   ai_enhanced:false，ai_error 以 "LLM_UNAVAILABLE: / LLM_INVALID_JSON: / LLM_ERROR: "
 *   开头如实记录（不降级假装成功）。LLM_* 仅在 use_ai 显式开启时作为 ai_error 前缀出现，
 *   或（保留）模型返回完全不可解析时不会影响确定性结果。
 *
 * 组卷规范（纯 C 确定性，写清便于人工核对）：
 *   第一卷 诉讼文书卷（正卷）：卷宗封面、卷内目录、受案/立案文书、报案/控告/移送材料、
 *       询问笔录、讯问笔录/讯问报告、勘验检查/辨认笔录、鉴定意见、强制措施文书、
 *       起诉意见书/结案文书、其他文书。
 *   第二卷 证据材料卷：物证/书证材料（含证物条目 evidence_items）、
 *       现场勘验/照片/三维模型材料、证据清单/扣押决定及扣押清单。
 *   第三卷 视听资料与电子数据卷：视听资料、电子数据、
 *       视听资料说明/电子数据检查笔录。
 *   真实材料（source:"real"）逐条来自 SQLite 真实记录并带 ref：
 *       document:<id> / evidence:<id> / evidence_item:<id> / report:<id> / measure:<id>。
 *   缺失材料用占位条目（source:"placeholder", missing:true, ref:"", pages_estimate:0），
 *   不虚构任何文书内容/编号/日期。卷宗封面/卷内目录为自动生成占位（missing:false，
 *   页数固定按 1 页估算）。
 *   页码 pages_estimate 为估算：文书按内容 UTF-8 字节长度折算（约 800 字节/页，至少 1 页，
 *   上限 100 页），证据/证物/强制措施按 1 页，报告按 overview 长度折算；仅辅助整卷，
 *   须人工核对实际页数。options.include_pages=false 时所有 pages_estimate/pages_total/
 *   total_pages_estimate 置 0。missing 占位条目不占页数。
 *
 * 归档体检（确定性规则，不引用具体法条号，仅通用归档口径 + 案件类型专项）：
 *   检查受案登记、立案/不予立案决定、案件来源、讯问/询问材料、现场勘验检查、
 *   鉴定/认定意见、强制措施文书、证据材料、证据清单/扣押清单、视听资料说明、
 *   电子数据检查笔录、起诉意见书/结案文书、文书签章状态、办案期限节点，
 *   以及盗窃（价格认定/鉴定）/诈骗（资金流向材料）类型专项。
 *
 * AI 补充（可选）：仅向模型提供本案真实候选池（case:/document:/evidence:/evidence_item:/
 *   report:/measure:/deadline:<id>，带 type/title/snippet）与确定性缺项名称；
 *   要求模型返回严格 JSON {"missing_extra":[{"item","reason","priority","refs":[...]}],
 *   "notes":[...],"summary":"..."}。max_tokens=4096；失败或截断（解析失败）时用 8192 重试 1 次。
 *   反幻觉：missing_extra[].refs 必须逐字命中候选池（否则剔除），无有效 refs 的条目整条丢弃；
 *   与确定性命名的缺项按 item 去重；citations 由 C 侧按保留 refs 去重回填真实 type/title/snippet；
 *   notes/summary 截断后写入 markdown 与 summary；模型自带 markdown 一律忽略。
 *
 * 只读保证：仅 SELECT；不读取 app_settings/users/auth_sessions 等密钥/敏感配置表；
 * 不写 DB、不写文件（“一键组卷”返回结构化数据与 Markdown 文本，由前端导出 .md）。
 * 兼容：C99 / OHOS clang（无多字节字符常量；仅普通 UTF-8 字符串字面量；_WIN32 相关 API 不使用）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzCaseFile(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CASEFILE_H */
