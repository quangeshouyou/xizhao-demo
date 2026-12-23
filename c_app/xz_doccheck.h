/* xz_doccheck.h - 犀照「文书合规校验（要素/格式/日期/占位符/用语确定性 + 可选大模型审核建议）」
 *
 * 建议 HTTP 接入（主线程 agent_api.c 挂载）：
 *   POST /doc/check   （只读计算，不写 DB、不写文件；可归入 viewer 放行的计算接口）
 *   处理参考：HandleJsonComputeHttp(cs, body, blen, XzDocCheck, "文书合规校验失败")
 *   与 POST /brief/generate、/interrog/guard 同构。
 *
 * 入口：char* XzDocCheck(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败时返回 ok:false JSON，并把中文原因写入 err（可为 NULL）。
 *
 * 请求 JSON：
 *   {
 *     "case_id": "可选（案件 id 或案号；用于校验/标题上下文与模型路由；传了但找不到 -> CASE_NOT_FOUND）",
 *     "text": "可选：文书正文（与 document_id 二选一；同时提供时正文以 text 为准）",
 *     "document_id": "可选：从 documents 表只读读取真实文书（正文/标题/类型）；不存在 -> NOT_FOUND",
 *     "doc_type": "可选：起诉意见书|询问笔录|讯问笔录|案件小结|工作汇报|立案决定书|其他；
 *                  未提供时：document_id 有真实类型则用真实类型，否则按“其他”通用文书要素校验",
 *     "options": {"use_ai": true}   // use_ai 默认 true；false 跳过全部大模型调用
 *   }
 *   - text 与 document_id 都未提供（或均为空白）-> NO_INPUT；document_id 对应正文为空且无 text -> NO_INPUT。
 *   - text（或 document 正文）长度上限 20000 字节：超出按 UTF-8 边界截断，warnings 写明“超出部分未参与校验”。
 *   - 仅对 documents / cases 做只读 SQL（SELECT）；不写库、不写文件、不读密钥表；仅通过 ai.c 访问模型。
 *
 * 确定性校验（纯 C，真实规则，不依赖模型）：
 *   A. 占位符（category "placeholder"；quote 为命中词前后约 12 个 UTF-8 字符的原文上下文，≤80 字，逐字子串）：
 *      - high：待补充 / 待填（含【待填】、（待填）） / XXX / xxx / ____（连续 4+ 下划线） / TODO / todo /
 *              ×× / {{                                   （rule: placeholder.tbd / placeholder.xxx /
 *                                                        placeholder.underscore / placeholder.todo /
 *                                                        placeholder.mask / placeholder.braces）
 *      - low ：待核实 / 待确认（提示性待人工确认，不代表错误）（rule: placeholder.pending_confirm）
 *   B. 必备要素（category "required_element"；缺失条目 quote 为空串；每条附 checks[]）：
 *      通用（其他/未指定）: 标题/首部（首行非空、≥4 字符且不以句号结尾）、当事人信息、日期、落款/签名或盖章
 *      起诉意见书: 文号/案由、犯罪嫌疑人信息、案件来源/经过、犯罪事实、证据、处理意见/法律依据、落款/签章
 *      询问笔录: 时间（有效日期+时分）、地点、询问人、记录人、被询问人、权利义务告知、核对无误签名
 *      讯问笔录: 时间（有效日期+时分）、地点、讯问人、记录人、犯罪嫌疑人、权利义务告知、核对无误签名
 *      案件小结 / 工作汇报: 基本情况、工作内容、存在问题、下一步
 *      立案决定书: 文号/案号、案件来源/立案依据、犯罪事实/嫌疑信息、法律依据说明、决定事项、落款/签章
 *      严重度：核心要素（犯罪事实、证据、处理意见/法律依据、权利义务告知、核对无误签名、决定事项、
 *      笔录“时间”）缺失为 high，其余 medium。仅做关键词/结构提示，不判断实体内容正确性。
 *   C. 日期（category "date"）：
 *      识别 YYYY-MM-DD、YYYY/M/D、YYYY.M.D、YYYY年M月D日 四种写法；校验真实日历（月 1-12、当月天数、
 *      闰年）与年份范围（1900-2100）。
 *      - 非法日期 -> high（rule: date.invalid；如月份/日期不存在、非闰年 2 月 29 日、年份越界）
 *      - 多种日期写法混用 -> low（rule: date.mixed_format；提示统一格式）
 *      - 未识别到日期不产生 issue，由对应要素 check（通用“日期”/笔录“时间”）报告缺失。
 *      checks 中始终含“日期格式”：无日期 -> ok:null；有非法日期或格式混用 -> ok:false；否则 ok:true。
 *   D. 格式/版面（category "format"，均 low，规则保守、可解释）：
 *      - format.blank_lines  连续空行（连续 2 行及以上纯空白行，忽略文末；影响版面）
 *      - format.tab_char     正文含制表符（建议使用空格）
 *      - format.repeated_punct 异常重复标点：。。，，、、；；：：！！？？，。。，、， （“……”与“——”不算）
 *      - format.long_paragraph 段落长度 > 500 字符（按 UTF-8 字符计数；最多报告 3 段）
 *      - format.long_sentence  句子（按 。！？ 粗分）长度 > 120 字符（最多报告 3 句）
 *      - format.halfwidth_punct 中文语境混入半角标点 , ; ! ? : .（两侧均为数字的时间/小数/千分位不报）
 *      统计：char_count（UTF-8 字符数）、paragraph_count（非空行数）、sentence_count（。！？ 计数；
 *      无终止符但有文本时为 1）。
 *   E. 用语确定性（category "wording"，low）：
 *      - rule: wording.vague 口语化/不确定表述：据说/听说/据称/好像/似乎/大致/差不多/也许/或许/大概/
 *        估计是/大概是/应该是吧/大概可能/可能吧；
 *        在询问笔录/讯问笔录中仅检查“大概可能/应该是吧/可能吧”（笔录陈述原文中的口语词不误报）。
 *      - rule: wording.amount_unit 同一文本“万元”与独立“元”金额单位混用（提示统一并核对数值）。
 *   F. checks（[{item, ok:true|false|null, detail}]）：
 *      必备要素各项 + “日期格式” + “占位符”（无占位符 issue 为 true，否则 false）+
 *      “文本格式”（无 format.* issue 为 true）+ “用语规范”（无 wording.* issue 为 true）。
 *
 * 大模型审核（默认开启；options.use_ai === false 跳过）：
 *   - 条件：文本非空且 AiHasDeepSeek()；调用 AiJsonSimpleRoleMax("chat", case_id, sys, user, 4096, ...)，
 *     输入：文种、标题/案件、统计、确定性 issues 摘要 + 文本（截断 ≤8000 字节，UTF-8 边界安全）。
 *   - 要求严格 JSON：{"issues":[{category:"placeholder|required_element|date|wording|format|logic|other",
 *     severity:"high|medium|low", message, quote, suggestion}], summary, overall:"pass|needs_revision|reject"}；
 *     issues 最多 15 条；不得编造法条/条文号（不确定时注明“具体条文请人工核对”）。
 *   - C 侧反幻觉：quote 必须逐字存在于输入全文（先去首尾空白），否则整条丢弃；category/severity 归一化；
 *     message 为空给占位说明；按 (category, quote) 与规则项/已采纳模型项去重；最多采纳 20 条（source:"llm"）。
 *   - 解析失败/截断/无有效内容：以 max_tokens=8192 + 压缩提示（文本 ≤3500 字节、issues≤8、更简短）
 *     重试 1 次；仍失败 -> ai_enhanced:false + ai_error（中文原因，确定性结果照常返回 ok:true），绝不假装。
 *   - 模型未配置 -> ai_enhanced:false + ai_error “大模型未配置…”。
 *   - 合并：issues 顺序为先规则项（source:"rule"）后模型项（source:"llm"），id 为 i1..iN。
 *
 * overall 计算（C 侧以确定性规则为准）：
 *   - 规则无任何 issue 且 checks 全部 ok===true -> "pass"；否则 "needs_revision"。
 *   - 若规则判 pass 而 AI 审核（ai_enhanced=true）给出了非 pass 的 overall -> 降为 "needs_revision"
 *     （AI 只能把 pass 降级为 needs_revision，不能把 needs_revision 提升为 pass）。
 *   - "reject" 为契约保留值（AI 可能返回），C 侧确定性规则不主动输出 "reject"（最终由人工决定）。
 *
 * 成功响应（HTTP 200）：
 *   {
 *     "ok": true,
 *     "tool": "doc_check",
 *     "case_id": "解析后的案件 id（或原样回显）或空串",
 *     "document_id": "请求中的 document_id 或空串",
 *     "doc_type": "规范化后的文种（起诉意见书|询问笔录|讯问笔录|案件小结|工作汇报|立案决定书|其他）",
 *     "title": "文书标题（来自 document_id 对应记录；无则空串）",
 *     "char_count": N, "paragraph_count": N, "sentence_count": N,
 *     "stats": {"high": N, "medium": N, "low": N, "total": N},
 *     "overall": "pass | needs_revision | reject",
 *     "issues": [{
 *        "id": "i1",
 *        "category": "placeholder|required_element|date|wording|format|logic|other",
 *        "severity": "high|medium|low",
 *        "message": "问题说明（中文）",
 *        "quote": "原文片段（必须来自输入文本的逐字子串；缺失要素等可为空串）",
 *        "suggestion": "修改建议（中文）",
 *        "rule": "规则 id（如 placeholder.tbd / required.evidence / date.invalid / format.tab_char /
 *                 wording.vague / llm.review）",
 *        "source": "rule" | "llm"
 *     }],
 *     "checks": [{"item": "...", "ok": true | false | null, "detail": "说明（中文）"}],
 *     "summary": "确定性总述（由 C 侧拼装，中文）",
 *     "ai_enhanced": true | false,
 *     "ai_error": "模型未增强时的中文原因（use_ai=false 或成功时为空串）",
 *     "ai_summary": "模型总体评价（ai_enhanced=true 时有值，否则空串；仅辅助，不构成法律意见）",
 *     "warnings": ["截断/文种回退/DB 未校验等提示（中文，可为空数组）"],
 *     "requires_human_review": true
 *   }
 *
 * 失败响应（ok:false, tool:"doc_check", code, message）：
 *   BAD_REQUEST      请求体为空/非法 JSON/非对象/字段类型错误（text/document_id/doc_type/case_id/options 类型不符）
 *   NO_INPUT         未提供 text 与 document_id（或均为空白）；或 document_id 对应正文为空且无 text
 *   NOT_FOUND        document_id 在 documents 表中不存在
 *   CASE_NOT_FOUND   传入了 case_id 且数据库可用，未在 cases 表中找到（id 或案号）
 *   DB_UNAVAILABLE   提供 document_id 但数据库未就绪（g_db 为空）
 *   DB_ERROR         读取 documents/cases 表失败（缺表或 SQL 准备失败）
 *   LLM_UNAVAILABLE / LLM_INVALID_JSON / LLM_ERROR
 *                    为契约保留错误码：本接口中大模型仅为增强项，失败不使整体失败，而是
 *                    ok:true + ai_enhanced:false + ai_error（确定性结果照常返回）；未来若增加强制 AI 模式可启用。
 *
 * 法律条文引用原则：不编造条文号；仅描述要素/规则并注明“具体条文请人工核对”。
 * 限制与注意：
 *   - 本模块是办案辅助提示工具，不构成法律意见，不替代法制审核/案件审核；
 *     所有结果均须由办案人员人工复核（requires_human_review 恒为 true）。
 *   - 必备要素检查基于关键词/结构启发式，可能误报（如换用同义表述）或漏报（隐晦表述），
 *     不判断实体内容、事实与法律适用是否正确。
 *   - 日期/格式/用语规则为保守阈值规则；大模型审核亦可能误判。
 *   - 文本超过 20000 字节仅校验前 20000 字节（UTF-8 边界）；大模型仅看到前 8000 字节（重试 3500 字节）。
 *   - 不写 DB、不写文件；不使用 TTS。
 *   - OHOS 兼容：C99；中文/全角标点判断均用 UTF-8 字符串比较；无多字节字符常量；
 *     除入口 XzDocCheck 外所有函数均 static；不引入新依赖（标准 C + cJSON + db + ai）。
 */
#ifndef XIZHAO_DOCCHECK_H
#define XIZHAO_DOCCHECK_H

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 malloc 的 JSON 字符串（调用方 free）；失败时 err 写入中文原因并返回错误 JSON。 */
char* XzDocCheck(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_DOCCHECK_H */
