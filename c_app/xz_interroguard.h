/* xz_interroguard.h - 犀照「讯问合规实时护航」
 *
 * 建议 HTTP 接入（主线程 agent_api.c 挂载）：
 *   POST /interrog/guard   （只读计算，不写 DB、不写文件；可归入 viewer 放行的计算接口）
 *   处理参考：HandleJsonComputeHttp(cs, body, blen, XzInterrogGuard, "讯问合规检查失败")
 *   与 POST /deadline/watch、/brief/generate 同构。
 *
 * 入口：char* XzInterrogGuard(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败时返回 ok:false JSON，并把中文原因写入 err（可为 NULL）。
 *
 * 请求 JSON（字段均可选，但至少提供文本/转写/结构化信息之一，否则 NO_INPUT）：
 *   {
 *     "case_id": "可选（案件 id 或案号；用于读取案件上下文与模型路由；不传也可仅基于 text 检查）",
 *     "text": "可选：讯问/询问文本（可包含多段/说话人标记；若同时提供 transcript_id 以 text 为准）",
 *     "transcript_id": "可选：询问会话 id（inquiry_sessions.id）；text 为空时从 inquiry_segments 读取分段并拼接",
 *     "start_at": "可选：开始时间（YYYY-MM-DD HH:MM[:SS] / ISO8601 / 数字时间戳等）",
 *     "end_at": "可选：结束时间（同上；两者均可解析且 end>=start 时计算 duration_minutes）",
 *     "participants": {"interrogators": 2, "recorders": 1},
 *     "suspect": {"minor": false, "is_detained": false, "guardian_present": null},
 *     "rights_notified": true,
 *     "options": {"use_ai": true, "time_warn_hours": 8, "time_limit_hours": 12}
 *   }
 *   - 说明：transcript_id 模式若未传 start_at/end_at/case_id，则回退读取会话的 started_at/ended_at/case_id。
 *   - suspect.guardian_present 为可选扩展字段：minor=true 时若显式提供 true/false 则据以判定
 *     “法定代理人/合适成年人到场”，未提供则列入 checklist 待核实项（ok:null）。
 *   - options.time_warn_hours 默认 8、time_limit_hours 默认 12（夹取 1..48，且 limit>=warn）。
 *   - 仅读取 cases / inquiry_sessions / inquiry_segments（只读 SQL）；不写库、不读写文件、不读密钥表。
 *
 * 确定性规则（真实命中，不依赖模型）：
 *   1) 时长：start_at/end_at 可解析 -> duration_minutes（四舍五入整数分钟）；
 *      超过 time_limit_hours -> high 风险 fatigue 违规；超过 time_warn_hours -> medium；
 *      无法解析则 duration_minutes=null（不臆断）。在押（is_detained）时说明中追加提讯/还押/休息提示。
 *   2) 人员：participants.interrogators < 2 -> high 违规（讯问时侦查人员不得少于二人）；缺失 -> checklist 待核实。
 *   3) 权利告知：rights_notified === false -> high 违规；缺失 -> checklist 待核实。
 *   4) 未成年人：suspect.minor === true -> 检查法定代理人/合适成年人到场（true 通过 / false 违规 / 未提供待核实）。
 *   5) 文本规则初筛（仅在 text 或转写文本非空时）：威胁恐吓(threat)、承诺利益/引诱(inducement)、
 *      欺骗/指供诱供(trickery)、逼供/指供(coercion)、疲劳审讯提示(fatigue)、辱骂/单人讯问描述(other)。
 *      每条命中 quote 为输入文本的逐字子串（命中词及前后各约 12 个 UTF-8 字符上下文，未改写）。
 *   6) 大模型语义检查（use_ai=true 且文本非空且模型已配置时调用
 *      AiJsonSimpleRoleMax("chat", case_id, sys, user, 4096, ...)）：输入文本截断至 <=7000 字节
 *      （UTF-8 边界安全）并附规则初筛命中；模型必须返回严格 JSON
 *      {violations:[{category,quote,risk,explanation,suggestion,basis}], summary, overall_risk}；
 *      C 侧校验：category/risk 归一化；quote 必须逐字存在于输入全文，否则丢弃；最多采纳 20 条。
 *      合并确定性规则结果（source:"rule"）与模型结果（source:"llm"），按 quote/说明去重。
 *   7) 模型失败时如实标记 ai_enhanced:false + ai_error（中文原因），保留全部规则结果，绝不伪造 LLM 结论。
 *
 * 成功响应（HTTP 200）：
 *   {
 *     "ok": true,
 *     "tool": "interrog_guard",
 *     "case_id": "解析后的 case_id 或空串",
 *     "duration_minutes": 780 | null,
 *     "risk_level": "low" | "medium" | "high",
 *     "violations": [{
 *        "id": "v1",
 *        "category": "threat|inducement|trickery|coercion|fatigue|other",
 *        "risk": "high|medium|low",
 *        "quote": "原文片段（规则/模型命中，已校验；程序性违规可为空串）",
 *        "explanation": "为什么违规 / 风险说明（中文）",
 *        "basis": "法律/规则依据或说明；不确定条文号时注明“具体条文请人工核对”",
 *        "suggestion": "合规改进建议（中文）",
 *        "source": "rule" | "llm"
 *     }],
 *     "checklist": [{"item": "讯问时长|侦查人员人数|权利告知|未成年人特别程序|讯问文本合规",
 *                    "ok": true | false | null, "detail": "说明（中文）"}],
 *     "summary": "确定性总述（中文，由 C 侧拼装）",
 *     "ai_enhanced": true | false,
 *     "ai_error": "模型未增强时的中文原因（成功或 use_ai=false 时为空串）",
 *     "llm_summary": "模型总述（ai_enhanced=true 时有值，否则空串）",
 *     "requires_human_review": true
 *   }
 *   - risk_level = 所有 violations 的最高风险与模型 overall_risk 的较大者；无任何风险时为 "low"。
 *   - checklist[].ok：true=通过，false=不通过/违规，null=信息不足待人工核实。
 *
 * 失败响应（ok:false, tool:"interrog_guard", code, message）：
 *   BAD_REQUEST       请求体为空/非法 JSON/字段类型错误（如 text 非字符串、participants 非对象、interrogators 非数字）
 *   NO_INPUT          未提供 text/transcript_id 且无任何结构化输入（start/end/participants/suspect/rights_notified）
 *   CASE_NOT_FOUND    提供了 case_id 且数据库可用时，未在 cases 表中找到（id 或案号）
 *   TRANSCRIPT_NOT_FOUND  transcript_id 对应的询问会话不存在
 *   DB_UNAVAILABLE    提供了 transcript_id 但数据库未就绪或缺少 inquiry_* 表
 *
 * 法律条文引用原则：不编造条文号；结构性规则仅引用规则描述并标注“具体条文请人工核对”
 *   （12 小时讯问时限口径与 legal_rules.c 中“传唤/拘传 12 小时”一致，但仍提示核对）。
 * 限制与注意：
 *   - 本模块是办案辅助提示工具，不替代法制审核/案件审核，不构成法律意见；
 *     所有结果均须由办案人员人工复核（requires_human_review 恒为 true）。
 *   - 文本规则为关键词初筛，可能漏报口语化/方言/变相表达，也可能误报（如转述、否定句）；
 *     大模型语义检查亦可能误判，二者均不具证据法效力。
 *   - 大模型输入被截断至 7000 字节；超出部分不参与语义检查（规则初筛仍扫描全文）。
 *   - 不写 DB、不写文件；仅通过 ai.c 访问模型（可选）。不使用 TTS。
 *   - OHOS 兼容：C99；中文标点判断均用 UTF-8 字符串比较；无多字节字符常量；
 *     除入口外所有辅助函数均 static；不引入新依赖。
 */
#ifndef XIZHAO_INTERROGUARD_H
#define XIZHAO_INTERROGUARD_H

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 malloc 的 JSON 字符串（调用方 free）；失败时 err 写入中文原因并返回错误 JSON。 */
char* XzInterrogGuard(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_INTERROGUARD_H */
