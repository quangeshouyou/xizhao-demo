/* xz_proactive.h - 犀照「案件主动助手」（真实 DB 主动提醒扫描 + 已读确认，C99 / 双端同源）
 *
 * 入口 1（只读）：char* XzProactiveScan(const char* req_json, char* err, int err_cap);
 *   建议 HTTP 路由：POST /proactive/scan（只读 DB，可加入 viewer 只读豁免）。
 * 入口 2（写操作）：char* XzProactiveAck(const char* req_json, char* err, int err_cap);
 *   建议 HTTP 路由：POST /proactive/ack（写 proactive_acks + audit_events；
 *   ★ 写操作，主线程绝不要加入 viewer 只读豁免，建议 operator/admin）。
 *
 * 真实表结构（以 c_app/data/xizhao.db 只读核对，缺表/缺列安全跳过并记 warnings）：
 *   cases(id, case_no, title, ...)
 *   deadlines(id, case_id, measure_id, node_type, due_at, status, legal_basis)
 *   agent_todos(id, case_id, run_id, agent, title, status, priority, created_at, updated_at, meta_json)
 *       - 真实 status 取值：pending / doing / done；priority 为整数（1 最高），真实取值 1/2/3。
 *   memory_conflicts(id, case_id, key, field, value_a, value_b, ..., status, resolution, ..., created_at, resolved_at)
 *       - 真实 status 取值：open（已解决为 resolved/closed 等，见下）。
 *   kg_conflicts(id, case_id, subject, predicate, old_object, new_object, status, created_at, resolved_at)
 *   evidence(id, case_id, code, type, status, source, hash, description, collected_at)
 *       - 真实 status 取值：SEALED / DISCOVERED。
 *   evidence_custody(id, evidence_id, action, ...)
 *   documents(id, case_id, type, title, status, content, version, seal_hash, created_at)
 *       - 真实 status 取值：DRAFT / SEALED / SERVED。
 *   recon_jobs(id, provider_job_id, case_id, status, result_json, error, created_at, updated_at)
 *   case_memory(id, case_id, kind, title, content, source, ref_id, importance, tags, created_at,
 *               updated_at, access_count, meta_json)
 *   audit_events(seq, actor, action, resource, resource_id, at, prev_hash, hash, detail)
 *   proactive_acks 为本模块自建表（Ack 时 CREATE TABLE IF NOT EXISTS；Scan 只读，不建表）：
 *     proactive_acks(ack_id TEXT PRIMARY KEY, item_id TEXT, item_kind TEXT, case_id TEXT,
 *                    actor TEXT, note TEXT, acked_at TEXT, created_at TEXT)
 *     ack_id = item_id（同一条提醒重复确认执行 UPSERT：更新 actor/note/acked_at，保留原 created_at）。
 *
 * ============ 入口 1：POST /proactive/scan（只读） ============
 * 请求 JSON：
 *   {"case_id":"可选：案件 id 或案号；限定单案件；空/缺省=全部案件",
 *    "limit":50,                           // 可选，返回条数上限，默认 50，夹 1~500
 *    "options":{"horizon_hours":72,        // 可选，期限临期范围（小时），默认 72，夹 1~8760
 *               "todo_timeout_hours":24,   // 可选，待办超时阈值（小时），默认 24，夹 1~720
 *               "include_acked":false}}    // 可选，默认 false：过滤掉已确认（acked=true）条目
 *   兼容：horizon_hours / todo_timeout_hours 也可直接放在根对象（options 内优先）。
 *
 * 确定性检测规则（全部只读真实 DB，不调用大模型、不访问网络）：
 *   1) kind=deadline  source=deadlines  ref/id="deadline:<id>"
 *      deadlines.status 不属于完成态（DONE/COMPLETED/COMPLETE/FINISHED/CLOSED/CANCELLED/CANCELED/
 *      VOID/ARCHIVED/已办结/已完成/已取消/已作废/办结/完成；另兼容 done/completed_at 列）。
 *      due_at 按 UTC 解析（与库内时间存储约定一致）；到期时间不可解析的未完成项跳过并计入 warnings。
 *      分级（复用 xz_deadlinewatch 规则并映射为统一 severity）：
 *        due < now                         -> severity=critical（已逾期 overdue）
 *        剩余 <= 4h                        -> severity=critical
 *        剩余 <= 12h                       -> severity=high
 *        剩余 <= 24h                       -> severity=medium
 *        剩余 <= horizon_hours             -> severity=low
 *        其余（未逾期且超出 horizon）        -> 不提醒
 *      created_at 取真实 due_at。
 *   2) kind=todo  source=agent_todos  ref/id="todo:<id>"
 *      未办结状态（pending/doing/running/open/in_progress/todo/active/processing/queued；
 *      非完成态且非空也按未办结处理）且满足以下任一条件才提醒：
 *        priority <= 1（高优先级），或 自 created_at 起已历时 >= todo_timeout_hours。
 *      严重度：priority<=1 且超时>=3 倍阈值 -> critical；priority<=1 -> high；
 *              其它超时 -> medium。created_at 取真实 created_at。
 *   3) kind=conflict source=memory_conflicts  ref/id="conflict:memory:<id>"
 *      kind=conflict source=kg_conflicts      ref/id="conflict:kg:<id>"
 *      status 未解决（不区分大小写等于 resolved/closed/dismissed/ignored/done/invalid/duplicate/
 *      cancelled/canceled 或 已解决/已关闭/已处理 视为已解决；其余如 open/unresolved/pending/空
 *      视为未解决）；severity=medium；created_at 取真实 created_at。
 *   4) kind=evidence source=evidence  ref/id="evidence:<id>"
 *      每条证据合并检测以下问题（同一证据只出一条，severity 取最高）：
 *        - hash 为空                        -> 缺少哈希      severity=high
 *        - 无 evidence_custody 记录         -> 无保管链记录  severity=high
 *          （evidence_custody 表缺失时跳过该项并记 warning，不误报）
 *        - source 为空                      -> 缺少来源      severity=medium
 *        - status 非封存态（SEALED/ARCHIVED/STORED/封存/已封存；真实库 SEALED/DISCOVERED）
 *                                           -> 未封存        severity=medium
 *      无任何问题不提醒；created_at 取真实 collected_at。
 *   5) kind=document source=documents  ref/id="document:<id>"
 *      status 为草稿（大写 DRAFT / 草稿）；severity=medium；created_at 取真实 created_at。
 *   6) kind=recon source=recon_jobs  ref/id="recon:<id>"
 *      status 为失败类（failed/error/errored/failed_retry/cancelled/canceled/timeout/aborted/异常）
 *      或 error 文本非空 -> severity=high；
 *      status 为 running/pending/queued/processing 且 updated_at/created_at 距今 > 24h -> severity=medium。
 *      created_at 取真实 created_at。
 *   7) kind=other source=case_memory  ref/id="other:memory:<id>"
 *      case_memory.importance >= 0.8 且 COALESCE(access_count,0)=0（高价值但从未被查阅）
 *      -> severity=medium；缺 access_count 列时跳过并记 warning。
 *
 * 条目统一字段：
 *   {"id":"稳定唯一 id（=ref，kind:主键，跨次扫描稳定）",
 *    "kind":"deadline|todo|conflict|evidence|document|recon|other",
 *    "severity":"critical|high|medium|low",
 *    "title":"中文标题","detail":"中文说明（含真实来源值与时间）",
 *    "case_id":"...","case_no":"...","case_title":"...",
 *    "source":"真实表名","ref":"deadline:<id> 等",
 *    "suggested_action":"建议行动（仅建议，需人工核实）",
 *    "created_at":"来源记录的真实时间（库内 UTC 文本）",
 *    "acked":true|false,
 *    "acked_at":"仅 acked=true 时给出","acked_by":"仅 acked=true 时给出"}
 *   已读状态来自 proactive_acks 只读查询：不修改任何业务表。
 *   options.include_acked=false（默认）时，items 不包含 acked=true 条目；
 *   include_acked=true 时包含并在条目中标注 acked=true。
 *   排序：severity（critical>high>medium>low）→ kind 固定序 → created_at 升序 → id。
 *
 * 成功响应：
 *   {"ok":true,"tool":"proactive_scan","case_id":"限定案件时回填真实 case_id，否则空串",
 *    "items":[...],
 *    "counts":{"by_kind":{"deadline":N,...,"other":N},   // 始终含 7 个 kind 键（无则 0）
 *              "by_severity":{"critical":N,"high":N,"medium":N,"low":N},
 *              "total":N,      // = 本次返回 items 条数（受 limit 截断后）
 *              "acked":N},     // 检测到的全部条目中已确认（acked）的条数（含被过滤的）
 *    "total":N,               // = items 长度
 *    "summary":"中文综述","warnings":["..."],
 *    "generated_at":"YYYY-MM-DD HH:MM:SS（服务端本地时间）",
 *    "requires_human_review":true}
 *   无提醒时 items=[] 真实返回（ok:true）。
 * 失败响应：
 *   {"ok":false,"tool":"proactive_scan","code":"BAD_REQUEST|NOT_FOUND|DB_UNAVAILABLE|DB_ERROR",
 *    "message":"中文说明","error":"同 message"}，同时写 err（可为 NULL）。
 *
 * ============ 入口 2：POST /proactive/ack（写操作） ============
 * 请求 JSON：
 *   {"id":"必填：scan 返回的 item id（即 ref）",
 *    "actor":"可选，审计经办人，默认 system（也接受 user）",
 *    "note":"可选，确认备注（<=300 字节 UTF-8 截断）"}
 * 行为：
 *   1) 校验 id 非空；重新执行与 Scan 相同的只读规则（含已确认条目，limit=上限）确认该 id
 *      存在于当前可检测条目中；找不到 -> NOT_FOUND（避免确认任意字符串）。
 *   2) 同一事务（BEGIN IMMEDIATE）内：CREATE TABLE IF NOT EXISTS proactive_acks；
 *      UPSERT proactive_acks（ack_id=item_id；含 kind/case_id 取自当前条目）；
 *      同一事务内调用 Audit(actor, "PROACTIVE_ACK", "proactive_acks", <rowid>, detail)。
 *      任一步失败（含审计失败）整体 ROLLBACK -> DB_ERROR，不假装成功。
 *   3) 已读确认仅记录“已知悉”，不修改被提醒的业务表，也不代表问题已实际处置。
 * 成功响应：
 *   {"ok":true,"tool":"proactive_ack","id":"...","acked":true,"kind":"...","case_id":"...",
 *    "actor":"...","note":"...","acked_at":"YYYY-MM-DD HH:MM:SS","audit":true,
 *    "message":"中文说明"}
 * 失败响应：
 *   {"ok":false,"tool":"proactive_ack","code":"BAD_REQUEST|NOT_FOUND|DB_UNAVAILABLE|DB_ERROR",
 *    "message":"...","error":"同 message"}（已确认写入的事务全部回滚）。
 *
 * 限制：
 *   - Scan 只读、无网络、无大模型；仅基于上表确定性规则，规则覆盖不到的案件风险不会出现。
 *   - 已读状态仅记录确认，不代替实际处置；所有提醒均 requires_human_review=true。
 *   - 缺表/缺列跳过并写入 warnings；缺 cases 表时案号/案名为空。
 *   - 无多字节字符常量（中文均为 UTF-8 字符串字面量），兼容 OHOS clang；除两个入口外均为 static。
 */
#ifndef XIZHAO_PROACTIVE_H
#define XIZHAO_PROACTIVE_H

#ifdef __cplusplus
extern "C" {
#endif

/* 只读扫描主动提醒：返回 malloc 的 JSON 字符串（调用方 free）；失败写 err 并返回错误 JSON。 */
char* XzProactiveScan(const char* req_json, char* err, int err_cap);

/* 确认（已读）一条提醒：真实写入 proactive_acks + 审计；返回 malloc 的 JSON 字符串。 */
char* XzProactiveAck(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_PROACTIVE_H */
