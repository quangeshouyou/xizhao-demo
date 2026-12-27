#ifndef XZ_CONTRADICT_H
#define XZ_CONTRADICT_H

/* 犀照 · 口供/陈述矛盾矩阵（大模型 · 真实数据 · 原文可核对引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /testimony/contradict                    （只读计算，不写 DB/文件，可 viewer 放行）
 *   处理：HandleJsonComputeHttp(cs, body, blen, XzContradict, "陈述矛盾比对失败")，与 /ask/case 同构。
 *
 * 入口：char* XzContradict(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败同样返回 ok:false JSON 并写 err（可为 NULL）。
 *
 * 请求（UTF-8 JSON 对象）：
 *   {
 *     "case_id": "必填（案件 id 或案号）",
 *     "source_types": ["可选：transcript|interview|document|clue|event|statement|manual|none|all"],
 *     "limit": 40,                       // 可选，候选来源上限 1..64，默认 40
 *     "options": {                       // 可选
 *       "max_source_bytes": 1500,        // 每条来源正文截断字节数 200..4500，默认 1500
 *       "max_facts": 12                  // 事实点上限 1..20，默认 12
 *     },
 *     "statements": [                    // 可选：手动输入的多份陈述（无笔录时比对/测试）
 *       {"id": "s1", "speaker": "张三", "text": "陈述原文", "time": "2026-12-20 21:00"}
 *     ]
 *   }
 *   - source_types 省略或含 "all" 时读取全部 DB 来源；含 "none" 时不读 DB 来源；
 *     含 "statement"/"manual" 表示只使用请求内 statements。
 *   - 请求内 statements 只要非空，总会并入候选池（与 DB 来源可同时使用）。
 *   - 若 DB 候选为空且提供了 statements，则仅用手动陈述继续（不因案件不在库中而失败）。
 *
 * 真实来源（只读 SQLite，按真实 schema；不读取 app_settings/users/auth_sessions 等敏感表）：
 *   transcript:<session_id>  inquiry_sessions + inquiry_segments（询问实时转写：说话人+原文拼接）
 *   interview:<meeting_id>   meetings + utterances（讯问/会议发言转写）
 *   document:<id>            documents.content（文书/笔录/情况说明等正文）
 *   clue:<id>                inquiry_clues（线索陈述性 payload，列自适应）
 *   event:<seq>              case_events（仅陈述性事件：kind/detail 含陈述/口供/讯问/询问/笔录/证言/
 *                            说明/供述/辩解/目击/举报/报警/报案 等关键词）
 *   statement:<id>           请求内手动 statements
 *   每条候选截断到 max_source_bytes，总候选正文预算 16000 字节（超出后停止追加）。
 *
 * 大模型：AiJsonSimpleRoleMax("chat", case_id, sys, user, max_tokens, out, 64KB, ...)。
 *   第 1 次 max_tokens=4096；若返回无法解析或全部事实点被反幻觉校验丢弃，
 *   自动用更紧凑的提示（更短正文/事实点上限）与 max_tokens=8192 重试 1 次。
 *   user prompt 仅含 {"case_id","sources":[{source_id,type,title,time,text}]}。
 *
 * 反幻觉（C 侧强制校验）：
 *   - 模型返回的每个 statement.source_id 必须逐字命中候选池；
 *   - 每个 quote 必须是对应来源 text 中逐字连续出现的原文（strstr 命中），否则该说法丢弃；
 *   - 整个事实点若没有任何有效说法则整条丢弃；status 非法归为 unclear；
 *     有效说法仅 1 条时 consistent/contradiction 降级为 single_source；
 *     非 contradiction 的 severity 归为 low；
 *   - refs 只保留候选池中逐字存在的 source_id（去重，最多 8 个），为空时以有效说法的 source_id 补齐；
 *   - citations 由 C 侧按保留事实点/说法的顺序去重回填真实 type/title/snippet；
 *   - requires_human_review 固定 true；不写库、不读写文件。
 *
 * 成功响应：
 *   {
 *     "ok": true, "tool": "testimony_contradict", "case_id": "...",
 *     "source_count": N,          // 参与比对的候选来源数（= candidate_count）
 *     "statement_count": N,       // 保留事实点中的有效说法总数
 *     "fact_count": N,            // 保留的事实点数
 *     "contradictions": [ Fact ], // status=contradiction
 *     "consistents": [ Fact ],    // status=consistent
 *     "singles": [ Fact ],        // status=single_source 或 unclear
 *     "summary": "...",
 *     "citations": [ {"ref_id","type","title","snippet"} ],
 *     "candidate_count": N,
 *     "requires_human_review": true
 *   }
 *   Fact = {"topic","statements":[{"source_id","quote","value"}],
 *           "status":"consistent|contradiction|single_source|unclear",
 *           "severity":"high|medium|low","explanation","refs":[source_id]}
 *
 * 失败响应（ok:false，tool=testimony_contradict，code 如下）：
 *   NO_INPUT          请求体为空
 *   BAD_REQUEST       请求非合法 JSON 对象 / 缺 case_id / source_types/limit/options/statements 格式非法
 *   DB_UNAVAILABLE    数据库未就绪且未提供 statements
 *   DB_ERROR          案件表查询异常
 *   CASE_NOT_FOUND    案件不存在且未提供 statements
 *   NO_INPUT          候选池为空（无任何本案来源且未提供 statements）
 *   LLM_UNAVAILABLE   未配置大模型/DeepSeek（或密钥不可用）
 *   LLM_INVALID_JSON  模型返回非 JSON / 重试后仍无有效事实点（全部被原文/来源校验丢弃）
 *   LLM_ERROR         大模型调用失败（网络/额度和预算等）
 *
 * 限制：本工具只辅助发现各来源陈述之间的表面矛盾并给出可核对原文摘录，
 *       不判断真伪、不作定罪/量刑/测谎结论，不替代办案人员核对原始笔录；
 *       截断可能导致遗漏长文后半段；DB 来源按时间倒序优先纳入预算，超出预算的来源不参与比对。
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）；仅依赖 db.h/cJSON.h/ai.h。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzContradict(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CONTRADICT_H */
