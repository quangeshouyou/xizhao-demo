#ifndef XZ_MOCKTRIAL_H
#define XZ_MOCKTRIAL_H

/* 犀照 · 审查预演 / 质证沙盘（大模型模拟检方/辩方/法官视角 · 真实案件数据 · 反幻觉引用）
 *
 * 合规边界：仅用于审查/质证演练、证据薄弱点发现与补强建议；不输出定罪/量刑结论；
 *           所有输出均为 AI 辅助模拟意见，必须由办案人员逐条人工复核
 *           （requires_human_review=true，并附带固定 disclaimer）。
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /mocktrial/run                          （只读计算，不写 DB/文件；仅调 ai.c 现有大模型接口）
 *   处理：HandleJsonComputeHttp(..., XzMockTrial, "审查预演失败")，与 /brief/generate 同构。
 *   路由权限建议：只读计算，可对 viewer 放行。
 *
 * 入口：char* XzMockTrial(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败同样返回错误 JSON 并写 err。
 *
 * 请求 JSON：
 *   {
 *     "case_id": "必填（案件 id 或案号）",
 *     "focus":   "可选：关注焦点，如 证据合法性/主观故意/金额认定/程序合规（<=360 字节）",
 *     "options": { "max_tokens": 8192 }   // 可选，夹 1024~16384；阶段1默认 8192，阶段2默认 4096，
 *                                         // 截断/解析失败重试时统一使用 8192 + 压缩候选/条数
 *   }
 *
 * 成功响应（ok:true，tool:"mocktrial"）：
 *   {
 *     "ok": true, "tool": "mocktrial",
 *     "case_id": "规范化后的真实案件 id",
 *     "focus": "回显关注焦点（未提供时为空串）",
 *     "prosecutor": {
 *       "arguments": [ { "point": "举证要点", "refs": ["候选ref_id"], "strength": "strong|medium|weak" } ],
 *       "weak_points": [ "控方证据/程序薄弱点" ]
 *     },
 *     "defense": {
 *       "challenges": [ { "point": "质证意见", "refs": ["候选ref_id"],
 *                         "basis": "质证依据（可为空串）", "strength": "strong|medium|weak" } ],
 *       "admissions": [ "辩方认可的事实" ]
 *     },
 *     "judge": {
 *       "issues": [ "争议焦点" ],
 *       "findings": [ { "text": "事实/程序状态归纳（非裁判结论）", "refs": ["候选ref_id"] } ],
 *       "suggestions": [ "需补充查明或完善事项" ]
 *     },
 *     "weaknesses": [ { "issue": "证据/程序薄弱点", "why_weak": "为何薄弱",
 *                       "how_to_strengthen": "补强建议",
 *                       "priority": "high|medium|low", "refs": ["候选ref_id"] } ],
 *     "summary": "审查预演总结（阶段2失败时为空串，不编造）",
 *     "citations": [ { "ref_id": "...", "type": "...", "title": "...", "snippet": "..." } ],
 *     "candidate_count": N,
 *     "ai_enhanced": true|false,        // true=阶段1与阶段2均来自真实大模型
 *     "ai_error": "阶段2失败原因（ai_enhanced=true 时为空串）",
 *     "requires_human_review": true,
 *     "disclaimer": "本预演为 AI 辅助审查演练，不构成法律意见/定罪量刑结论"
 *   }
 *
 * 失败响应（ok:false，tool:"mocktrial"）：
 *   { "ok": false, "tool": "mocktrial", "code": "...", "message": "..." }
 *   错误码：
 *     BAD_REQUEST      请求体非合法 JSON 对象 / 缺少 case_id 或为空
 *     NO_INPUT         请求体为空
 *     DB_UNAVAILABLE   g_db 未就绪 / 内存不足无法构建候选池
 *     DB_ERROR         数据库结构缺失（无 cases 表）或案件主查询准备失败
 *     CASE_NOT_FOUND   案件不存在（case_id/案号均未匹配）或案件库为空
 *     LLM_UNAVAILABLE  未配置 DeepSeek/大模型（AiHasDeepSeek 为假或返回“未配置”）
 *     LLM_INVALID_JSON 阶段1两次尝试（完整/压缩提示）均未返回有效三视角 JSON
 *     LLM_ERROR        调用大模型失败（网络/HTTP/超时等）或结果序列化失败
 *   说明：阶段1成功而阶段2（薄弱点与补强）失败时，仍返回 ok:true：保留阶段1真实结果，
 *         weaknesses=[]、summary=""、ai_enhanced=false、ai_error 说明阶段2失败原因，
 *         不编造任何薄弱点或总结（与蜂群专案组裁决层失败策略一致）。
 *
 * 设计说明（真实数据 + 反幻觉 + 透明失败）：
 *   1) 只读扫描真实 SQLite 中该案件的相关表（DbLock + S.prepare_v2；绝不写库）：
 *      cases / evidence / deadlines / health_issues / memory_conflicts / documents /
 *      case_events / interrogation_reports / inquiry_clues（按 PRAGMA 自适应取列）/
 *      inquiry_sessions + inquiry_segments / interrogation_qc_alerts / kg_conflicts /
 *      case_persons+persons（仅姓名/性别/角色/标签，不读证件号）/ properties /
 *      scene_worlds / case_memory / review_corrections。
 *      每候选有唯一 ref_id：case:/evidence:/deadline:/issue:/conflict:/document:/event:
 *      /report:/clue:/session:/segment:/qc:/kgconflict:/person:/property:/world:/memory:
 *      /review:<id|seq>；摘要按 UTF-8 边界截断；上限 140 条 / 成本模型 13980 字节
 *      （实际候选 JSON 约 <=14000 字节）。
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) 阶段1（三视角）：一次 AiJsonSimpleRoleMax("chat", case_id, ...) 让模型同时输出
 *      prosecutor（检方举证+薄弱点）、defense（辩方质证+认可事实）、judge（争议焦点+
 *      归纳+建议）；阶段2（薄弱点与补强）：把规范化后的阶段1结果 + 真实候选交大模型
 *      输出 weaknesses + summary。解析失败/截断时以压缩提示（更少候选/更短摘要/更少条数、
 *      max_tokens=8192）重试一次；阶段1仍失败 -> ok:false（LLM_INVALID_JSON/LLM_UNAVAILABLE/
 *      LLM_ERROR）；阶段2仍失败 -> 保留阶段1真实结果并 ai_enhanced:false + ai_error。
 *   3) 反幻觉：模型返回的所有 refs 必须逐字命中候选池（C 侧过滤并去重），不存在的 ref
 *      一律剔除；条目在没有有效 ref 时保留文本但 refs 置为空数组（不编造引用，不整条丢弃）；
 *      citations 由 C 侧按最终保留引用的首次出现顺序回填真实 type/title/snippet（来自真实
 *      候选，不信任模型文本）。
 *   4) 结论字段护栏：只采纳白名单字段；模型若输出 verdict/sentence/guilt/conviction/
 *      量刑/定罪等结论类字段一律忽略，不进入响应；响应中不定义任何定罪量刑字段。
 *      strength 归一化为 strong|medium|weak（缺失/非法时保守记为 weak）；
 *      priority 归一化为 high|medium|low（缺失/非法时记为 medium）。
 *   5) 截断：arguments/weak_points/challenges/admissions/issues/findings/suggestions 各<=5，
 *      weaknesses<=6，每条 refs<=8；summary<=560 字节。
 *   6) 固定 requires_human_review=true 与固定 disclaimer。
 *
 * 限制：不写库、不读写文件、不发起除 ai.c 之外任何网络请求；模型输出均为 AI 辅助模拟
 *       意见，须办案人员逐条复核；候选池较小或案件数据缺失时如实反映，不补造事实。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）；
 *       除 XzMockTrial 外所有函数/辅助均为 static；不依赖 Windows-only API。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzMockTrial(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_MOCKTRIAL_H */
