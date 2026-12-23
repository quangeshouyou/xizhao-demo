#ifndef XZ_AUTOPILOT_H
#define XZ_AUTOPILOT_H

/* 犀照 · Auto-Pilot 跨模块编排（一句话 -> 大模型规划多步 -> 真实调用只读后端能力 -> 汇总报告 + 审计）
 * C99 / 双端同源（Windows 桌面端与鸿蒙电脑版复用同一份 C 源码）；无多字节字符常量；不引入新依赖。
 *
 * 建议 HTTP 接入（主线程 agent_api.c 自行挂载，本模块不修改任何路由文件）：
 *   POST /autopilot/plan  -> XzAutopilotPlan（只读：不写库/不写文件，可对 viewer 放行；
 *                                            仅经既有 ai.c 调用已配置的大模型）
 *   POST /autopilot/run   -> XzAutopilotRun （★写操作：在 audit_events 写入 AUTOPILOT_RUN 审计记录，
 *                                            绝不要对 viewer 放行，建议 operator/admin）
 *
 * 设计原则：
 *   - Auto-Pilot 只编排「只读」能力，不执行任何写入类操作（不调用 memory.ingest / clues.add /
 *     sync.resolve / proactive.ack 等写接口）。
 *   - 每一步都是真实调用既有 C 模块入口并解析其真实 JSON 返回；失败如实标 error 并继续后续步骤，
 *     绝不伪造结果、绝不降级假装成功。
 *   - 汇总报告由大模型基于各步骤真实摘要生成；模型不可用/失败时由 C 侧拼装客观报告，
 *     并如实标记 ai_summary_used=false + ai_error，不编造。
 *   - 所有结果 requires_human_review=true，仅作办案辅助，须办案人员人工复核。
 *
 * ======================== Capability 白名单（锁定，不可扩展于请求） ========================
 *   名称                C 入口函数        可用 args（顶层，args 之外字段一律丢弃）       耗时特征
 *   deadline_watch      XzDeadlineWatch   horizon_hours(num) include_done(bool)       确定性 + 可选 LLM
 *                                          use_ai(bool；false 更快)                      (use_ai 默认 true)
 *   recon_qa            XzReconQa         options{use_ai(bool) include_fragments(bool)} 0s（use_ai 默认 false）
 *   proactive_scan      XzProactiveScan   limit(num)                                    0s（纯确定性）
 *                                          options{horizon_hours(num)
 *                                                  todo_timeout_hours(num)
 *                                                  include_acked(bool)}
 *   mem_search          XzMemSearch       q(str) kind(str) source(str) limit(num)       0s（纯 SQL）
 *   clues_list          XzCluesList       limit(num) offset(num) modality(str) kind(str) 0s（纯 SQL）
 *                                          q(str) order(str) since(str) until(str)
 *                                          session_id(str)
 *   case_audit          XzCaseAudit       options{use_ai(bool)}                         确定性 + LLM(~7s)
 *   case_file           XzCaseFile        options{use_ai(bool) include_pages(bool)}     确定性 + LLM(~6s)
 *   evidence_gaps       XzEvidGaps        focus(str)                                    LLM
 *   case_brief          XzCaseBrief       focus(str)                                    LLM
 *   actions_suggest     XzActionSuggest   limit(num)                                    LLM
 *   - 每个 capability 的 args 均由 C 侧按上表白名单过滤（类型不符丢弃）：bool 键仅接受 bool 或 0/1 数字，
 *     num 键仅接受数字，str 键仅接受字符串并按 UTF-8 边界截断。
 *   - case_id 由 C 侧强制填入本次案件（请求带 case_id 时覆盖模型给的任意值）；请求未带 case_id 时
 *     保留步骤 args 中合法的字符串 case_id（用于直接传 steps 的场景）。
 *   - capability 名称大小写不敏感（统一转小写匹配）；非法名称整步丢弃并记 warning。
 *
 * ======================== 入口 1（只读）：XzAutopilotPlan ========================
 * char* XzAutopilotPlan(const char* req_json, char* err, int err_cap);
 * 请求 JSON：
 *   {"text":"必填：用户一句话（中文，非空白，超过 500 字节按 UTF-8 边界截断并记 warning）",
 *    "case_id":"可选：案件 id 或案号（最长 128 字节）",
 *    "options":{"max_steps":3}}   // 可选，1..4，缺省 3（越界夹取）
 * 行为：
 *   1) 空/空白请求体 -> NO_INPUT；非法 JSON/非对象/text 类型错误/options 类型错误 -> BAD_REQUEST。
 *   2) 用真实大模型 AiJsonSimpleRoleMax("chat", case_id, sys, user, 4096, out, 64KB, ...) 规划；
 *      system prompt 列出上表白名单 capability（名称 + 中文说明 + 可用 args）与严格 JSON 输出格式：
 *        {"steps":[{"capability":"deadline_watch","label":"期限督办","args":{...},"reason":"..."}],
 *         "summary":"一句话计划说明"}
 *   3) C 侧校验：非法 capability 丢弃并记 warning；steps 截断到 max_steps；args 白名单过滤；强制 case_id。
 *   4) 若返回无法解析为 JSON 对象或 steps 不是数组（截断/格式不符），以 max_tokens=8192 + 更严格提示重试 1 次；
 *      仍失败如实返回 LLM_INVALID_JSON。未配置模型 -> LLM_UNAVAILABLE；调用失败 -> LLM_ERROR。
 *   5) 合法解析但过滤后 steps 为空 -> ok:false、code=NO_STEPS（message 说明）。
 * 输出（成功，UTF-8 JSON，malloc，调用方 free）：
 *   {"ok":true,"tool":"autopilot_plan","text":"...","case_id":"...",
 *    "steps":[{"step":1,"capability":"deadline_watch","label":"期限督办",
 *              "args":{"case_id":"...","use_ai":false},"reason":"..."}],
 *    "summary":"一句话计划说明",
 *    "allowed_capabilities":["deadline_watch","recon_qa",...],
 *    "warnings":["..."],"requires_human_review":true}
 * 失败返回（同样 malloc，调用方 free；err 写入中文原因）：
 *   {"ok":false,"tool":"autopilot_plan","code":"NO_INPUT|BAD_REQUEST|NO_STEPS|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR","message":"中文说明"}
 *
 * ======================== 入口 2（执行 + 审计）：XzAutopilotRun ========================
 * char* XzAutopilotRun(const char* req_json, char* err, int err_cap);
 * 请求 JSON：
 *   {"text":"可选：用户一句话（未传 steps 时必填，用于先规划）",
 *    "case_id":"可选：案件 id 或案号（最长 128 字节）",
 *    "steps":[可选：直接传 plan 返回的 steps：[{"capability":"...","args":{...},"label":"..."}]；
 *             缺省/为空数组时内部先调用规划（真实大模型）],
 *    "actor":"可选，默认 system（审计经办人，最长 64 字节）",
 *    "options":{"max_steps":3,"use_llm_summary":true}}
 *     - options.use_llm_summary 缺省 true；仅接受 bool（或 0/1 数字）。
 * 行为：
 *   1) 空/空白请求体 -> NO_INPUT；非法 JSON/类型错误 -> BAD_REQUEST；g_db 为空 -> DB_UNAVAILABLE（审计必需）。
 *   2) 未传 steps（或 steps 为空数组）：用 text 走真实规划（同入口 1 的校验与重试）；空 text -> NO_INPUT；
 *      规划过滤后无步骤 -> NO_STEPS。直接传 steps 时同样做白名单校验/args 过滤/强制 case_id/截断，
 *      非法 capability 丢弃并记 warning，过滤后为空 -> NO_STEPS。
 *   3) 顺序执行每个 step（steps<=4）：按白名单映射直接调用对应真实 C 函数，args 序列化为 JSON 字符串；
 *      调用前后计时（毫秒）；解析其返回 JSON 的 ok 字段。记录每步：
 *        {step, capability, label, args, status:"ok|error", elapsed_ms,
 *         result_excerpt:"摘要片段（UTF-8 边界截断，<=300 字节）", result_keys:["顶层字段名"...],
 *         error_code:"失败时模块 code 或 NO_RESULT/INVALID_RESULT", citations:[{ref_id,type,title,snippet}]}
 *      - 失败步骤如实标 error（error_code 取模块返回的 code；返回非 JSON 时 INVALID_RESULT；
 *        返回 NULL 时 NO_RESULT），并继续执行后续步骤，不中断。
 *      - 无 citations 字段的结果 citations=[]；有则取前 5 条真实引用。
 *   4) overall：全部 ok -> "ok"；部分 ok -> "partial"；全部 error -> "error"。
 *   5) 汇总报告：options.use_llm_summary=true 且至少 1 步成功时，把各步骤真实摘要/字段名/引用
 *      （总输入控制 <=10000 字节）交大模型 AiJsonSimpleRoleMax("chat", case_id, sys, user, 4096, ...)：
 *      要求严格 JSON {"report":"综合报告","highlights":["..."],"next_actions":["..."]}，report 中文分要点、
 *      引用步骤编号/能力名、不编造未返回内容、失败步骤如实说明。解析失败/截断以 max_tokens=8192 重试 1 次；
 *      仍失败（或未配置模型/调用失败/无成功步骤/use_llm_summary=false）则 C 侧拼装客观 report
 *      （逐步骤状态+真实摘要），ai_summary_used=false，ai_error 写明原因（LLM_UNAVAILABLE/LLM_INVALID_JSON/LLM_ERROR）。
 *      highlights/next_actions 仅取模型真实返回（最多 6 条、每条 UTF-8 截断 300 字节），回退时为空数组，绝不编造。
 *   6) 写审计：Audit(actor, "AUTOPILOT_RUN", "autopilot", case_id或"global", detail) 真实写入 audit_events
 *      （哈希链）；detail 为 JSON 文本（含 text 摘要、step 能力/状态/耗时列表、overall、ai_summary_used 等，
 *      总长受控 <1500 字节）。若 Audit 失败：整体结果不回滚（各步骤已真实执行），audited=false 并追加 warning。
 *   7) 输出（成功，malloc，调用方 free）：
 *   {"ok":true,"tool":"autopilot_run","text":"...","case_id":"...",
 *    "steps":[{step,capability,label,args,status,elapsed_ms,result_excerpt,result_keys,error_code,citations}],
 *    "overall":"ok|partial|error","report":"...","highlights":["..."],"next_actions":["..."],
 *    "ai_summary_used":true|false,"ai_error":"","audited":true|false,
 *    "warnings":["..."],"requires_human_review":true}
 * 失败返回（执行前校验失败才返回 ok:false）：
 *   {"ok":false,"tool":"autopilot_run","code":"NO_INPUT|BAD_REQUEST|NO_STEPS|DB_UNAVAILABLE|
 *          LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR","message":"中文说明"}
 *
 * ======================== 限制说明 ========================
 *   - 只编排只读能力；不执行写入类操作；不调用本模块自身（无递归）。
 *   - steps 数量 1..4（max_steps 夹取），单步耗时由被调用模块自身决定（LLM 类能力可能需要数秒）。
 *   - 被调用模块各自加 DbLock/DbUnlock，本模块按顺序逐个调用，不嵌套持有全局锁。
 *   - 不读取/不打印 API Key；不读取 app_settings/users/auth_sessions 等敏感表。
 *   - 不访问网络（除 ai.c 内大模型 HTTP 调用）。
 *   - 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量；
 *     Windows 专属 API 均以 #ifdef _WIN32 保护；除两个入口外所有辅助函数均为 static）。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 入口 1（只读规划）：返回 malloc 的 JSON 字符串（调用方 free）；失败返回 ok:false JSON 并写 err。 */
char* XzAutopilotPlan(const char* req_json, char* err, int err_cap);

/* 入口 2（执行 + 审计）：返回 malloc 的 JSON 字符串（调用方 free）；失败返回 ok:false JSON 并写 err。 */
char* XzAutopilotRun(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_AUTOPILOT_H */
