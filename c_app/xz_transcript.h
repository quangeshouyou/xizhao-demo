/* xz_transcript.h - 犀照「询问实时同传记录终端」模块（C99 / 双端同源）
 *
 * 功能：询问/讯问会话的实时转写字幕（语音→文字分段追加 / 手动输入）会话与分段持久化（SQLite），
 *       以及基于真实分段由大模型生成会话摘要与待核实问题（不伪造、强制人工复核）。
 *
 * 建议主线程在 agent_api.c 接入的 HTTP 路由（统一入口，请求 JSON 内含 action）：
 *   POST /transcript/action   body -> XzTranscriptAction(body, err, err_cap)
 *   （写库/删库/摘要建议要求 operator/admin，不要加入 viewer 豁免；可直接复用
 *     HandleJsonComputeHttp(cs, body, blen, XzTranscriptAction, "询问记录处理失败") 模式）
 *
 * 表（首次调用自动 CREATE TABLE IF NOT EXISTS，无需改动 db.c 的建表脚本）：
 *   inquiry_sessions(id TEXT PRIMARY KEY, case_id TEXT, title TEXT,
 *                    status TEXT DEFAULT 'open', started_at TEXT, ended_at TEXT, created_at TEXT)
 *   inquiry_segments(id INTEGER PRIMARY KEY AUTOINCREMENT, session_id TEXT, case_id TEXT,
 *                    seq INTEGER, speaker TEXT, text TEXT, ts TEXT, source TEXT, created_at TEXT)
 *   索引：ix_inquiry_segments_session_seq(session_id, seq)
 *         ix_inquiry_segments_case_created(case_id, created_at)
 *         ix_inquiry_sessions_case(case_id)
 *
 * actions（请求均为 UTF-8 JSON 对象，含 action 字段；成功响应 {ok:true,...}，失败 {ok:false,code,message}）：
 *   session.create     {action, case_id, title?, actor?}
 *     -> {ok, session:{id, case_id, title, status:"open", started_at, ended_at, created_at, segment_count:0}}
 *     case_id 必填；title 缺省“未命名会话”；id 形如 ses_<时间>_<随机hex>。
 *   segment.append     {action, session_id, case_id?, speaker?, text, source?, ts?, actor?}
 *     -> {ok, segment:{id, seq, speaker, text, ts, source}, session:{id, segment_count}}
 *     session 必须存在（否则 SESSION_NOT_FOUND）；seq = 该会话当前 max(seq)+1（锁内原子计算）；
 *     text 必填，去首尾空白后为空拒绝；超过 4000 字节拒绝（UTF-8 安全按字符边界校验，不切坏汉字）；
 *     speaker 缺省“未知”（最长 64 字节）；source 缺省 manual（如 asr / manual，最长 32 字节）；
 *     成功后调用 db.c 的 Audit() 写哈希链审计（动作 TRANSCRIPT_APPEND，resource=inquiry_segment）。
 *   session.get        {action, session_id}
 *     -> {ok, session:{id, case_id, title, status, started_at, ended_at, created_at, segment_count},
 *         segments:[{id, seq, speaker, text, ts, source}], truncated}
 *     segments 按 seq 升序，最多 2000 条；truncated=true 表示还有更多未返回。
 *   session.list       {action, case_id, limit?}
 *     -> {ok, case_id, sessions:[{id, case_id, title, status, started_at, ended_at, created_at,
 *                                 segment_count, last_ts?}], count}
 *     case_id 必填；按 created_at 降序；limit 默认 50（范围 1..200）。
 *   session.delete     {action, session_id, actor?}
 *     -> {ok, session_id, deleted, deleted_segments, deleted_session, audited, message}
 *     删除该会话的全部 segments 与 session 本身（简单按 id 删）；
 *     deleted = 删除总行数（segments + session）；成功后审计 TRANSCRIPT_DELETE（resource=inquiry_session）。
 *   session.summarize  {action, session_id, case_id?}
 *     读取该会话全部分段（纳入提示词的分段文本 ≤8000 字节，按 UTF-8 边界截断并标注 truncated），
 *     调用 AiJsonSimpleRoleMax("chat", case_id|session.case_id, system, user, 3000, out, 64KB, err, ecap)。
 *     system 要求模型只输出严格 JSON：{summary, key_points, questions_to_verify, speaker_stats}；
 *     反幻觉：只能基于给定分段，不得编造，要点可带 [#seq] 引用。
 *     C 侧规范化：speaker_stats 一律由 C 按数据库真实分段重新统计（不信任模型计数）；
 *     key_points / questions_to_verify 截断至 ≤12 条并去除空项；强制 requires_human_review:true。
 *     无分段时不调用大模型，如实返回说明性 summary 与空数组（ok:true, llm_called:false）。
 *     -> {ok, tool:"transcript_summarize", session_id, summary, key_points, questions_to_verify,
 *         speaker_stats:[{speaker, segments, chars}], segment_count, truncated, requires_human_review:true}
 *     失败透明：LLM_UNAVAILABLE（未配置/密钥不可用）| LLM_INVALID_JSON（模型返回非 JSON/缺 summary）|
 *               LLM_ERROR（调用失败等），均为 {ok:false, code, message}。
 *
 * 其它错误码：BAD_REQUEST（请求非法/缺必填字段/未知 action/空 text/超长等）|
 *             NO_INPUT（请求体为空）| DB_UNAVAILABLE（数据库未就绪）|
 *             SESSION_NOT_FOUND（会话不存在）| NOT_FOUND（写入后回读失败等）。
 * 约束：仅依赖 db.h / ai.h / cJSON；不访问文件与网络（除 ai.c 的大模型调用）；
 *       无多字节字符常量（中文均为 UTF-8 字符串字面量），兼容 OHOS clang。
 */
#ifndef XIZHAO_TRANSCRIPT_H
#define XIZHAO_TRANSCRIPT_H

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表（首次调用自动执行；也可由主线程启动时显式调用） */
void XzTranscriptEnsureTables(void);

/* 统一入口：按 req_json.action 分发 session.create / segment.append / session.get /
 * session.list / session.delete / session.summarize。
 * 返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败时仍返回 ok:false JSON，并把中文原因写入 err（可为 NULL）。 */
char* XzTranscriptAction(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_TRANSCRIPT_H */
