#ifndef XZ_SWARMPANEL_H
#define XZ_SWARMPANEL_H

/* 犀照 · 蜂群专案组（多角色协同研判裁决 · 真实数据 · 大模型两阶段 · 反幻觉引用）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /swarm/debate                          （只读计算，不写 DB/文件；仅调 ai.c 现有大模型接口）
 *   处理：HandleJsonComputeHttp(..., XzSwarmDebate, "专案组研判失败")，与 /brief/generate 同构。
 *   路由权限建议：只读，可对 viewer 放行。
 *
 * 入口：char* XzSwarmDebate(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败也返回错误 JSON 并写 err。
 *
 * 请求 JSON：
 *   {
 *     "case_id": "必填（案件 id 或案号）",
 *     "question": "可选：本次争议主题/研判问题（<=360 字节；留空使用默认研判主题）",
 *     "roles": ["可选角色名列表"],   // 显式提供时有效角色数须 2~6 个（>6 截断取前 6 个，
 *                                    // <2 返回 BAD_REQUEST）；省略/空数组使用默认 6 角色：
 *                                    // 侦查员 / 法医 / 痕检技术员 / 法制审核 / 检察官视角 / 辩护律师视角
 *     "options": { "max_tokens": 8192 }  // 可选，夹 1024~16384；默认角色层 8192、裁决层 4096
 *   }
 *
 * 成功响应（ok:true，tool:"swarm_debate"）：
 *   {
 *     "ok": true, "tool": "swarm_debate",
 *     "case_id": "规范化后的真实案件 id",
 *     "question": "本次研判问题（留空时回填默认主题）",
 *     "roles": [
 *       { "role": "...", "stance": "总体立场",
 *         "points": [ { "text": "观点", "refs": ["候选ref_id"] } ],
 *         "concerns": ["质疑/风险"],
 *         "confidence": "high|medium|low" }
 *     ],
 *     "disputes": [ { "topic": "争议点",
 *                     "positions": [ { "role": "...", "view": "..." } ],
 *                     "refs": ["候选ref_id"] } ],
 *     "consensus": ["共识"],
 *     "to_verify": ["待核实"],
 *     "next_steps": ["下一步建议"],
 *     "citations": [ { "ref_id": "...", "type": "...", "title": "...", "snippet": "..." } ],
 *     "candidate_count": N,
 *     "summary": "一句话裁决综述（裁决层失败时为空串，不编造）",
 *     "ai_enhanced": true|false,       // true=角色层与裁决层均来自真实大模型
 *     "adjudication_ok": true|false,   // false=裁决层失败，仅保留角色层真实输出
 *     "ai_error": "裁决层失败原因（adjudication_ok=true 时为空串）",
 *     "requires_human_review": true
 *   }
 *
 * 失败响应（ok:false，tool:"swarm_debate"）：
 *   { "ok": false, "tool": "swarm_debate", "code": "...", "message": "..." }
 *   错误码：
 *     BAD_REQUEST      请求体非 JSON 对象 / 缺少 case_id / roles 非法（<2 个有效角色）
 *     NO_INPUT         请求体为空
 *     DB_UNAVAILABLE   g_db 未就绪 / 内存不足无法构建候选池
 *     DB_EMPTY         数据库无 cases 表或没有任何案件
 *     DB_ERROR         案件主表查询准备失败等数据库错误
 *     CASE_NOT_FOUND   案件不存在（case_id/案号均未匹配）
 *     LLM_UNAVAILABLE  未配置 DeepSeek/大模型（AiHasDeepSeek 为假或返回“未配置”）
 *     LLM_INVALID_JSON 大模型两次尝试（完整/压缩提示）均未返回含有效角色研判的 JSON
 *     LLM_ERROR        调用大模型失败（网络/HTTP/超时等）或结果序列化失败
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
 *      /review:<id|seq>；摘要按 UTF-8 边界截断；上限 140 条 / 14000 字节预算。
 *      绝不读取 app_settings / users / auth_sessions 等密钥/敏感配置表。
 *   2) 第一阶段（角色层）：一次 AiJsonSimpleRoleMax("chat", case_id, ...) 调用让模型
 *      分别按 roles 输出每个角色的 stance/points(带 refs)/concerns/confidence；严格 JSON。
 *      若解析失败或为空，自动以压缩提示（更少候选/更短摘要/更少条目）重试一次。
 *   3) 第二阶段（裁决层）：把规范化后的各角色研判 + 真实候选交大模型输出 disputes /
 *      consensus / to_verify / next_steps / summary；解析失败同样压缩重试一次。
 *      角色层失败 -> ok:false（LLM_UNAVAILABLE/LLM_INVALID_JSON/LLM_ERROR）。
 *      角色层成功而裁决层失败 -> ok:true 保留真实角色输出，disputes/consensus/to_verify/
 *      next_steps 为空数组、summary 为空串、adjudication_ok:false、ai_enhanced:false、
 *      ai_error 说明原因；不编造任何观点、裁决或摘要。
 *   4) 反幻觉：模型返回的所有 refs 必须逐字命中候选池（C 侧过滤并去重），不存在的 ref
 *      一律剔除；观点（points）过滤后若没有任何有效 ref，则保留该观点文本但 refs 置为
 *      空数组（不编造引用）；disputes 同样只保留有效 refs。citations 由 C 侧按最终保留
 *      引用的首次出现顺序回填真实 type/title/snippet（来自真实候选，不信任模型文本）。
 *   5) 截断：roles<=6、每角色 points<=6（每条 text<=300 字节，refs<=8）、concerns<=6
 *      （>=60 字节）；disputes<=6（topic<=200 字节，positions<=6）、consensus/to_verify/
 *      next_steps<=8、summary<=560 字节。confidence 归一化为 high|medium|low（缺失/非法
 *      时保守记为 low）。
 *   6) 固定 requires_human_review=true；仅作办案辅助，不作定罪/量刑结论。
 *
 * 限制：不写库、不读写文件、不发起除 ai.c 之外任何网络请求；模型输出内容均为 AI 辅助
 *       意见，须办案人员逐条复核；候选池较小或案件数据缺失时如实反映，不补造事实。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）；
 *       除 XzSwarmDebate 外所有函数/辅助均为 static；不依赖 Windows-only API。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzSwarmDebate(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_SWARMPANEL_H */
