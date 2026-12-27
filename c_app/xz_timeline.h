#ifndef XZ_TIMELINE_H
#define XZ_TIMELINE_H

/* 犀照 · 案件时间线自动重建引擎（只读汇总真实案件时间记录 + 统一解析排序 + 可选大模型增强）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /timeline/build
 *   请求体：{"case_id":"必填（案件 id 或案号）","use_ai":true,"max_items":200}
 *     - use_ai 可选：缺省 true（仅显式 false / 0 / "false" 时关闭大模型增强）；
 *     - max_items 可选：缺省 200，范围 1..300（超过 300 按 300 处理）。
 *   处理：HandleJsonComputeHttp(..., XzTimelineBuild, "时间线重建失败")，与 /ask/case 同构。
 *
 * 入口：char* XzTimelineBuild(const char* req_json, char* err, int err_cap);
 *
 * 只读汇总的真实数据源（均按 case_id 参数绑定，表/列缺失时安全跳过）：
 *   cases(created_at / occurred_at)          -> case
 *   evidence(collected_at)                   -> evidence
 *   documents(created_at)                    -> document
 *   deadlines(due_at) / deadline_events(at)  -> deadline / event
 *   document_events(at)                      -> event
 *   inquiry_clues(ts|created_at，PRAGMA 自适应) -> clue
 *   scene_annotations(observed_at|created_at) -> annotation
 *   case_events(at)                          -> event
 *   case_memory(created_at) / memory_items(observed_at|created_at) -> memory
 *   meetings(created_at) / minutes(created_at) -> meeting
 *   interrogation_reports / capture_sessions / surveil_events / measures(start_at) -> other
 *   每源按最近 N 条（LIMIT）读取，总量 <= max_items；超出时保留较新的条目。
 *   不读取 app_settings / users / auth_sessions 等密钥/敏感配置表；不写库、不写文件。
 *
 * 时间解析：支持 YYYY-MM-DD、YYYY-MM-DD HH:MM[:SS]、YYYY-MM-DDTHH:MM[:SS][Z]、
 *   YYYY/MM/DD[ ...]、YYYY年MM月DD日[ HH:MM[:SS]]、数字 unix 时间戳（秒/毫秒/微秒，按数值大小判断）。
 *   统一规范为 "YYYY-MM-DD HH:MM:SS"（UTC 口径，无时区字符串按字面字段换算），
 *   ts_sort 为 epoch 秒整数；解析失败的条目放入 undated 且 ts 保留原值，不丢弃。
 *   排序：ts 升序，同 ts 按 ref_id / source_type / title 字典序稳定排序。
 *
 * 可选大模型增强：仅当 use_ai 不为 false 且 AiHasDeepSeek() 为真时，把紧凑时间线
 *   （ts/source_type/title/ref_id/截断 detail）作为 user JSON 调用
 *   AiJsonSimpleRoleMax("chat", case_id, system, user, 2600, out, 64KB, ...)。
 *   条目较多时按时间均匀抽样（先 80 条）；若模型未返回合法 JSON，再依次以 40/20 条重试，
 *   仍失败则如实返回 ai_error（不伪造）。system 要求严格 JSON：
 *   {summary, phases:[{label,start,end}], anomalies:[{ts,description,refs}],
 *   key_moments:[{ts,text,refs}]}。C 侧校验：
 *     - refs 仅保留逐字存在于本次时间线 items 的 ref_id（去重、最多 6 个），
 *       anomalies/key_moments 若没有任何有效真实引用整条丢弃（防止编造事件）；
 *     - ts 必须能解析且与时间线中某项 ts 一致，否则写 "待核实"；
 *     - 截断数量 phases<=6 / anomalies<=8 / key_moments<=10，并按时间升序重排。
 *   AI 失败/未配置模型/返回非法 JSON：不伪造 AI 结果，返回 ok:true + 基础时间线 +
 *   ai_enhanced:false + ai:null + ai_error:"中文原因"。
 *   注：use_ai=false 时不调用模型，ai_enhanced:false、ai:null、ai_error 为空串。
 *
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"timeline_build", case_id, count:N（items+undated 总数）,
 *    count_dated, count_undated,
 *    items:[{ts, ts_sort, source_type, title, detail, ref_id, created_at}],
 *    undated:[{ts(原值), source_type, title, detail, ref_id, created_at}],
 *    counts_by_source:{source_type:数量(含 undated)}（各项之和等于 count）,
 *    time_range:{start, end}（仅 items 的最早/最晚 ts；无 items 时为 null）,
 *    ai_enhanced:bool, ai:{summary,phases,anomalies,key_moments} 或 null,
 *    ai_error:"..."（无错误时为空串）, requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"timeline_build",
 *    code:"BAD_REQUEST|DB_UNAVAILABLE|CASE_NOT_FOUND|DB_EMPTY|NO_DATA", message}
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzTimelineBuild(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_TIMELINE_H */
