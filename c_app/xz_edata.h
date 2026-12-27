#ifndef XZ_EDATA_H
#define XZ_EDATA_H

/* 犀照 · 多源电子数据解析（话单/账单/聊天记录/行踪等文本 -> 归一记录 + 确定性统计 + 大模型可疑点分析）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /edata/analyze                            （纯只读计算，不写 DB / 不写文件，可对 viewer 放行）
 *   处理：HandleJsonComputeHttp(..., XzEdataAnalyze, "电子数据分析失败")，与 /brief/generate 同构。
 *
 * 入口：char* XzEdataAnalyze(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败返回 {ok:false,...} 并写 err。
 *
 * ======================= 请求 =======================
 * {
 *   "case_id": "可选；若提供且 DB 可用，则只读校验案件存在（找不到 -> CASE_NOT_FOUND），
 *               用于标题上下文与用量归属；允许不传",
 *   "source":  "可选；来源说明（如 话单/银行流水/聊天记录/行踪），参与记录类型推断与回显",
 *   "format":  "可选；auto|csv|json|text（缺省 auto，按每个内容块自动识别）；其它值 -> BAD_REQUEST",
 *   "content": "可选；直接粘贴的文本内容（与 files 至少一项非空）",
 *   "files":   [{"name":"话单.csv","content":"..."}, ...]   （可选；每项 content 缺省/空则跳过并告警）",
 *   "options": {"large_amount": 5000}   （可选；大额阈值，数值 > 0，缺省 5000）"
 * }
 * 空请求体 -> NO_INPUT；非 JSON 对象 / 字段类型错误 -> BAD_REQUEST；
 * content 与 files 均无有效内容 -> NO_INPUT；解析后 0 条记录 -> NO_INPUT。
 *
 * ======================= 响应 =======================
 * {
 *   "ok": true, "tool": "edata_analyze", "case_id": "...", "source": "...",
 *   "parsed_count": N,          // 归一记录数（<=200）
 *   "unparsed_count": N,        // 解析失败行/元素总数（unparsed 数组最多列 50 条）
 *   "warnings": ["..."],        // 截断/回退等真实告警
 *   "unparsed": [{"file":"...","line":N,"reason":"...","text":"原始片段<=80字节"}],
 *   "record_types": {"call":N,"sms":N,"transaction":N,"chat":N,"location":N,"other":N},
 *   "stats": {
 *     "time_range": {"from":"YYYY-MM-DD HH:MM:SS 或空","to":"..."},   // 仅基于可归一时间的记录
 *     "subjects": ["去重后的人物/号码/账户，最多 100 个"],
 *     "subject_count": N,        // 真实去重总数
 *     "call_count": N, "call_duration_total": 秒,
 *     "transaction_count": N, "transaction_total": X,
 *     "in_total": X, "out_total": X,     // 仅按记录 direction(in/out) 汇总
 *     "large_count": N,          // type=transaction 且 amount > large_threshold 的笔数
 *     "night_count": N,          // 可归一且有明确时刻、hour 在 [22,23] 或 [0,5] 的记录数
 *     "large_threshold": 5000
 *   },
 *   "records_preview": [ 前 50 条 Record ],
 *   "suspicious": [{
 *     "type":"...", "subjects":["..."], "description":"...",
 *     "record_ids":["r1","r2"],   // 仅保留记录池中逐字存在的 id（去重）；无有效 id 则为 []
 *     "risk":"high|medium|low", "suggestion":"..."
 *   }],
 *   "persons": [{"name":"...","role":"嫌疑人|同伙|关联人|未知","summary":"..."}],
 *   "summary": "一句话总体判断",
 *   "citations": [{"ref_id":"record:r1","type":"call|sms|transaction|chat|location|other",
 *                  "title":"原始摘要前60字节","snippet":"原始摘要<=120字节"}],
 *   "ai_enhanced": true, "ai_error": "",
 *   "candidate_count": N,       // = parsed_count
 *   "requires_human_review": true
 * }
 *
 * Record（records_preview 元素）：
 *   {"id":"r1","type":"call|sms|transaction|chat|location|other",
 *    "time":"YYYY-MM-DD HH:MM:SS 或原文（<=30字节）",
 *    "from":"...","to":"...",
 *    "amount": 数值 或 null,
 *    "direction":"in|out|",          // 仅交易方向可识别时非空
 *    "duration": 秒数 或 null,       // 仅通话/含时长记录
 *    "content":"...<=300字节", "raw":"原文片段<=300字节"}
 *
 * 错误响应：{ok:false, tool:"edata_analyze", code, message}
 * 错误码：
 *   BAD_REQUEST        请求体非 JSON 对象 / format 非法 / files 非数组 / content 非字符串 / case_id 非字符串
 *   NO_INPUT           空请求体、无 content/files、或解析后没有任何记录
 *   CASE_NOT_FOUND     传入 case_id 且 DB 可用但 cases 中未找到（既非 id 也非案号）
 *   LLM_UNAVAILABLE    未配置 DeepSeek API Key（或密钥损坏）
 *   LLM_INVALID_JSON   重试 1 次后模型返回仍非合法 JSON 对象，或对象中无任何可用字段
 *   LLM_ERROR          大模型调用失败（网络/上游错误/内存不足）
 * 说明：DB 未打开且未传 case_id 时仍可完成解析与大模型分析；传入 case_id 但 DB 未就绪时跳过案件校验。
 *       ai_enhanced/ai_error 字段保留用于前端兼容；当前策略下任何大模型失败均按上述 LLM_* 透明返回，
 *       成功时 ai_enhanced=true、ai_error=""。
 *
 * ======================= 解析规则（纯 C，宽松，不依赖大模型） =======================
 * 1) 自动识别（format=auto，逐内容块）：
 *    - 去掉 UTF-8 BOM 后首字符为 '[' 或 '{' -> 按 JSON 解析；失败则告警并回退为按行文本解析。
 *    - 否则取首个非空行：统计 ',' / '\t' / ';'（忽略引号内），取最多者作为分隔符；该行表头能被列映射
 *      识别出至少 1 个已知列且列数 >= 2 -> CSV；否则按纯文本行解析。
 * 2) CSV 列映射（表头不区分大小写，中文关键词优先于英文）：
 *    时间列：时间/日期/time/date/timestamp/ts/at
 *    去列(FROM)：主叫/付款/发起/本方/from/sender/caller/src
 *    来列(TO)：对方/被叫/收款/对手/to/target/receiver/callee/dst
 *    金额：金额/发生额/交易额/数额/amount/money/value
 *    类型：类型/类别/业务/type/kind
 *    方向：方向/收支/借贷/debit/credit
 *    时长：时长/duration（表头含“分”或 min 按分钟，否则按秒）
 *    内容：内容/摘要/描述/备注/说明/正文/description/summary/content/remark/message/msg/note
 *    地点：地点/位置/地址/place/location/address
 *    身份：号码/账号/账户/卡号/姓名/用户/机主/name/account/phone/mobile（无 FROM 列时映射到 FROM，否则 TO）
 *    支持双引号字段、转义 ""；行字段数与表头不一致 -> 该行入 unparsed；空行跳过。
 *    每列先到先得；重复同类列忽略后续列。
 * 3) JSON：数组元素，或对象的 records/data/items/list/messages 数组（或对象本身即单条记录）。
 *    字段别名：time/timestamp/ts/date/datetime/交易时间/时间/日期/通话时间/发生时间/at；
 *    from/sender/caller/source/from_no/from_name/主叫/付款方/付款人/号码/账号/姓名/name/account/phone；
 *    to/receiver/callee/target/to_no/to_name/被叫/收款方/收款人/对方/对方号码/对方账号；
 *    amount/money/value/金额/交易金额/发生额/数额；type/kind/类型/业务类型/交易类型；
 *    content/text/message/msg/description/summary/remark/note/摘要/内容/备注/说明/描述；
 *    location/place/address/地点/位置/地址；duration/duration_sec/duration_min/时长/通话时长；
 *    direction/dir/收支/方向/借贷。
 *    非对象元素：字符串按文本行解析；其它/空对象 -> unparsed。
 * 4) 纯文本行：宽松抽取
 *    - 时间：YYYY-MM-DD / YYYY/M/D / YYYY.M.D / YYYY年M月D日，可选 时:分(:秒) 或 时/空格+T 后的 HH:MM(:SS)，
 *      归一为 "YYYY-MM-DD HH:MM:SS"（仅日期时时刻记 00:00:00 且 hour 未知，不计夜间）；识别不到保留原文。
 *    - 号码：11 位手机号（1[3-9]xxxxxxxxx）；姓名：2~4 个汉字的连续汉字段（按关键词切分并排除停用词）；
 *      按出现顺序取前两个不同身份分别填 from / to。
 *    - 金额：货币符号后的数字、数字+元/块、或 转账/汇款/金额/支付/消费/收款/收入/支出/转入/转出/付款 后的数字
 *      （支持千分位逗号与小数，支持负号）。
 *    - 时长：数字+小时/分钟/分/秒（如“5分钟”“1小时20分”“90秒”）。
 *    - 内容：首个非时间冒号（：或 :）之后的文本，否则整行。
 * 5) 记录类型（type）判定优先级：
 *    显式 type 列/字段关键词（通话/主叫/被叫/电话/call -> call；短信/彩信/sms -> sms；
 *    转账/交易/消费/支付/收款/付款/转入/转出/收入/支出/入账/出账/汇款/流水/transaction -> transaction；
 *    消息/聊天/微信/QQ/chat -> chat；行踪/定位/位置/轨迹/地点/location -> location）
 *    -> 来源/文件名提示（话单/通话 -> call；银行/流水/账单/交易 -> transaction；聊天/微信 -> chat；行踪/轨迹/定位 -> location）
 *    -> 正文关键词 -> 形如“姓名: 文本”的聊天行 -> 有金额=transaction / 有时长=call -> other（保留原文）。
 * 6) 方向：显式方向列/字段或文本中的 收入/转入/入账/收到/到账/贷/credit -> in；
 *    支出/转出/出账/支付/消费/付款/转给/提现/借/debit -> out；金额为负时记 out 并取绝对值。
 * 7) 限制：记录上限 200 条（超出截断并告警，unparsed/告警不计截断部分）；unparsed 最多输出 50 条；
 *    warnings 最多 30 条；单行/单字段超长按 UTF-8 边界截断并告警。纯文本仅抽取规则可识别字段，不做语义理解。
 *
 * ======================= 大模型分析（真实调用，失败透明） =======================
 * 调用 AiJsonSimpleRoleMax("chat", case_id, system, user, max_tokens, out, 64KB, ...)。
 * user 为 JSON：包含 case_id/case_title/source、stats 摘要与归一记录（每次调用总输入 <= 12000 字节，
 * 超出按记录顺序截断并在 prompt 中标注 records_truncated/truncation_note；重试时压缩为 <= 6000 字节）。
 * 模型需返回严格 JSON：{"suspicious":[{type,subjects,description,record_ids,risk,suggestion}],
 *                        "persons":[{name,role,summary}],"summary":"..."}。
 * 反幻觉（C 侧强制执行）：
 *   - suspicious[].record_ids 逐字匹配真实记录 id（r1..rN），匹配失败/重复的剔除；不编造记录；
 *   - 无有效 record_ids 的 suspicious 条目保留文字但 record_ids 置为 []（引用不足不丢弃文字，便于人工核查）；
 *   - citations 由 C 侧按有效 record_ids 首次出现顺序回填，type/title/snippet 取自真实记录
 *     （title=原始摘要前 60 字节，snippet=<=120 字节；摘要优先 content，空则 raw，再空则由字段拼接）；
 *   - risk 归一为 high/medium/low（缺省 medium）；persons[].role 归一为 嫌疑人/同伙/关联人/未知；
 *   - suspicious <= 10、persons <= 10、每条 suspicious subjects <= 8、record_ids <= 8；
 *   - 模型返回无法解析为 JSON 时，自动以 max_tokens=8192 + 压缩记录重试 1 次；仍失败 -> LLM_INVALID_JSON；
 *   - requires_human_review 固定 true；不做任何定罪/量刑/测谎结论。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量，中文标点判断一律用 UTF-8 字符串 strstr/strcmp；
 *       仅使用标准 C + 项目 cJSON / db 只读接口 / ai.h）。除 XzEdataAnalyze 外全部辅助函数 static。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzEdataAnalyze(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_EDATA_H */
