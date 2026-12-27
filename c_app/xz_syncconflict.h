#ifndef XZ_SYNCCONFLICT_H
#define XZ_SYNCCONFLICT_H

/* 犀照 · 跨端同步冲突中心（真实同步相关表检测 / 人工解决 / 审计落链）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 在 switch(route) 中挂载；本模块不修改任何路由文件）：
 *   POST /sync/conflicts   （只读计算；viewer 只读账号可放行） -> XzSyncConflicts
 *   POST /sync/resolve     （写操作；仅 operator/admin，不得对 viewer 放行） -> XzSyncResolve
 *   调用方式与既有创新模块一致：HandleJsonComputeHttp(cs, body, blen, XzSyncConflicts, "同步冲突检测失败")
 *                              HandleJsonComputeHttp(cs, body, blen, XzSyncResolve, "同步冲突解决失败")
 *
 * ============================ 入口 ============================
 * 1) char* XzSyncConflicts(const char* req_json, char* err, int err_cap);
 *    只读；不创建/不修改任何表（除非不存在 sync_conflict_resolutions 时跳过已解决叠加）。
 *    请求 JSON（所有字段可选；空请求按 {} 处理）：
 *      {
 *        "case_id": "可选：限定案件 id",
 *        "source":  "可选：all|mobile_captures|wenjian_steps|kg_conflicts|memory_conflicts|digest",
 *        "status":  "可选：all|open|resolved（默认 all）",
 *        "limit":   50   （默认 50，范围 1..200）
 *      }
 *    source 兼容别名（也接受内部单数名）：mobile_capture / wenjian_step / kg_conflict / memory_conflict。
 *    成功返回（malloc 字符串，调用方 free）：
 *      {
 *        ok: true, tool: "sync_conflicts",
 *        conflicts: [{
 *          id: "sc_<sha256(source|table|业务键) 前 20 hex>"（跨次调用稳定，用于 /sync/resolve）,
 *          source: "memory_conflict|kg_conflict|mobile_capture|wenjian_step|digest",
 *          table: "真实表名",
 *          record_ref: "真实行标识（主键/业务键/会话键/案件 id）",
 *          case_id, kind, title, summary,
 *          local: "本地值/最新值摘要", remote: "远端/另一版本值摘要",
 *          fields: ["差异字段名"], severity: "high|medium|low",
 *          status: "open|resolved", created_at, evidence_count: N,
 *          resolution: "local|remote|merged|ignore|\"\"", merged_value, resolved_by, resolved_at, note
 *        }],
 *        counts: { by_source:{...}, by_severity:{high,medium,low}, open, resolved },
 *        total: N（当前筛选条件下的冲突总数，截断前）,
 *        returned: M（本次返回条数）, truncated: bool,
 *        filters: {case_id, source, status, limit},
 *        summary: "中文综述（基于真实统计）",
 *        warnings: ["缺表/案件不存在等真实告警"],
 *        generated_at: "YYYY-MM-DD HH:MM:SS",
 *        requires_human_review: true
 *      }
 *    失败返回（由外层同构错误对象）：
 *      { ok:false, tool:"sync_conflicts", code:"BAD_REQUEST|DB_UNAVAILABLE|DB_ERROR", message, error }
 *
 * 2) char* XzSyncResolve(const char* req_json, char* err, int err_cap);
 *    写操作；请求 JSON：
 *      {
 *        "id": "必填：/sync/conflicts 返回的冲突 id",
 *        "resolution": "必填：local|remote|merged|ignore",
 *        "merged_value": "可选：resolution=merged 时的合并值",
 *        "actor": "可选，默认 system",
 *        "note": "可选"
 *      }
 *    行为：
 *      - 校验参数后，在 DbLock 内真实重新执行与 /sync/conflicts 相同的检测，按 id 定位冲突；
 *        找不到（含已被真实数据消除且无解决记录） -> NOT_FOUND。
 *      - BEGIN IMMEDIATE 事务内执行：
 *          * memory_conflict：UPDATE memory_conflicts SET status='resolved', resolution=?, resolved_by=?, resolved_at=?
 *              WHERE id=record_ref。写入 resolution 列的值映射：
 *              local->keep_a，remote->keep_b，merged->merged_value（为空则 keep_merged），ignore->ignored。
 *              （不修改 memory_facts：事实保留/废止策略仍由 xz_memory 模块负责，避免越权改写业务语义）
 *          * kg_conflict：UPDATE kg_conflicts SET status='resolved', resolved_at=? WHERE id=record_ref。
 *              （不修改 kg_facts：仅关闭冲突记录，事实取舍仍由 kg 模块负责）
 *          * mobile_capture / wenjian_step / digest：这些来源没有可安全改写的冲突状态列，
 *              不修改业务表（applied.table_changed=false, applied.strategy="record_only"），仅记录解决决议。
 *          * UPSERT sync_conflict_resolutions（自建表，CREATE TABLE IF NOT EXISTS，自动创建）；
 *            重复解决同一 id 视为更新决议（返回 previous_resolution）。
 *          * Audit(actor, "SYNC_CONFLICT_RESOLVE", "sync_conflict_resolutions", <rowid>, detail)
 *            写入 audit_events 哈希链（在当前事务内加入，不单独提交）。
 *          * 任一环节失败整体 ROLLBACK 并返回 DB_ERROR，绝不假装成功。
 *        COMMIT 成功后返回：
 *      {
 *        ok:true, tool:"sync_resolve", id, resolution, resolved:true,
 *        source, table, record_ref, case_id, actor, resolved_at, merged_value, note,
 *        previous_resolution: ""|"之前的值",
 *        applied: {
 *          table_changed: true|false,
 *          strategy: "update_business_status"|"record_only",
 *          business_table: "memory_conflicts|kg_conflicts|\"\"",
 *          business_row: record_ref,
 *          business_resolution: "写入业务状态列的文本（未改表时为空）",
 *          resolution_row: <sync_conflict_resolutions.rowid 整数>,
 *          merged_value: "写入解决记录的合并值"
 *        },
 *        audit: true,
 *        message: "中文结果说明"
 *      }
 *    失败返回：
 *      { ok:false, tool:"sync_resolve", code:"BAD_REQUEST|NOT_FOUND|UNSUPPORTED|DB_UNAVAILABLE|DB_ERROR", message, error }
 *      - BAD_REQUEST：JSON 解析失败/非对象/缺 id/缺 resolution/参数非法
 *      - UNSUPPORTED：resolution 不是 local|remote|merged|ignore
 *      - NOT_FOUND：id 在真实检测中不存在且无解决记录
 *      - DB_UNAVAILABLE：g_db 未打开
 *      - DB_ERROR：开启事务/写业务表/写解决记录/写审计/提交任一失败（已回滚）
 *
 * ============================ 冲突检测来源与判定规则 ============================
 * 所有来源均基于真实 schema（缺表时跳过并写入 warnings，不伪造数据）：
 *  1) memory_conflict（表 memory_conflicts，真实列 id/case_id/key/field/value_a/value_b/item_a/item_b/status/
 *     resolution/resolved_by/created_at/resolved_at）
 *     - 行状态 status 为空/open/pending -> status=open；否则 resolved。
 *     - kind=unresolved_conflict；local=value_a，remote=value_b；fields=[value_a,value_b]；severity=high。
 *  2) kg_conflict（表 kg_conflicts，列 id/case_id/subject/predicate/old_object/new_object/status/created_at/resolved_at）
 *     - 行状态为空/pending/open -> open；否则 resolved。
 *     - kind=unresolved_conflict；local=old_object，remote=new_object；fields=[old_object,new_object]；severity=high。
 *  3) mobile_capture（表 mobile_captures）
 *     - 按 (COALESCE(case_id,''), 业务键 COALESCE(NULLIF(title,''),NULLIF(evidence_code,''),'(untitled)')) 分组；
 *       组内行数>1 且 COUNT(DISTINCT sha256)>1（同名采集项内容哈希不一致）-> duplicate_diff（severity=medium）。
 *     - local=最新一条（created_at,id 倒序）的 sha256/size/来源摘要；remote=首个不同 sha256 的另一版本摘要。
 *     - record_ref=组内前若干 capture id 以逗号连接；evidence_count=组内行数。
 *  4) wenjian_step（表 wenjian_steps，配合 cases / event_stream）
 *     a) orphan_case_ref：case_id（或 linked_case_id）非空但 cases 表无对应案件，按案件 id 分组；
 *        severity=medium，kind=orphan_case_ref，evidence_count=组内行数。（仅 cases 表存在时检测）
 *     b) status_conflict：同 session_id + feature + step 同时存在 status='failed' 与 status='ok' 记录；
 *        severity=medium，local=失败记录数，remote=成功记录数，evidence_count=组内行数。
 *     c) status_conflict（会话未闭合）：feature in (meeting,voice,scan3d) 且有 step='started'，
 *        但同 session_id+feature 无 status='ok' 的终态记录（stopped/finished/scan_stopped）；
 *        severity=low，evidence_count=started 记录数。
 *  5) digest（表 case_wenjian_digest_state，配合 wenjian_steps / event_stream）
 *     a) 游标不一致：last_rowid>0 且 wenjian_steps 中不存在 rowid=last_rowid 且 linked_case_id=case_id 的行；
 *        kind=digest_mismatch，fields=[last_rowid]，severity=medium。
 *     b) 计数不一致：digest_count>0 且 event_stream 中 type='wenjian.digest' 且 payload 包含
 *        "case_id":"<case_id>" 的事件条数 != digest_count；
 *        kind=digest_mismatch，fields=[digest_count]，severity=low。（仅 event_stream 表存在时检测）
 *
 * 已解决叠加：
 *   - 自建表 sync_conflict_resolutions（主键 conflict_id）存在时，读取全部解决记录：
 *     * 命中当前检测到的冲突 id -> 标记 status=resolved，并叠加 resolution/merged_value/actor/note/resolved_at；
 *     * 未命中（底层真实数据已变化）-> 仍作为 status=resolved 的历史解决条目保留输出（title/summary 来自解决记录）。
 *   - memory_conflicts/kg_conflicts 自身状态列已是 resolved 的行也按 resolved 输出。
 *
 * 排序与限制：
 *   - 排序：open 在前 -> severity(high>medium>low) -> created_at 倒序 -> id 字典序（确定性）。
 *   - limit 仅截断输出数组；counts/total 统计基于筛选后的完整集合。
 *
 * ============================ 解决记录表结构（运行时 CREATE TABLE IF NOT EXISTS） ============================
 *   sync_conflict_resolutions(
 *     conflict_id TEXT PRIMARY KEY, source TEXT, table_name TEXT, record_ref TEXT, case_id TEXT,
 *     kind TEXT, title TEXT, summary TEXT, local_value TEXT, remote_value TEXT, severity TEXT,
 *     resolution TEXT, merged_value TEXT, actor TEXT, note TEXT,
 *     resolved_at TEXT, created_at TEXT, updated_at TEXT
 *   )
 *
 * ============================ 限制与注意 ============================
 * - 只读入口 XzSyncConflicts 绝不写库、不创建表；写库只发生在 XzSyncResolve。
 * - 不读取 app_settings / users / auth_sessions 等密钥与敏感配置表。
 * - 不发送网络请求、不读写文件；仅依赖 db.h（SQLite 连接/Audit/Sha256Hex/NowStr）+ cJSON。
 * - 冲突 id 由 source|table|业务键 的 SHA-256 前缀生成，业务键稳定则跨次调用稳定；
 *   若底层业务键变化（如 capture 组标题被修改），旧 id 不再检出，需重新检测后解决。
 * - mobile_capture/wenjian_step/digest 的解决仅保存在解决记录表，不改写业务表；
 *   若真实数据继续变化产生新的冲突键，会出现新的 open 冲突，属预期行为。
 * - 本模块不做自动裁决：所有解决动作必须由人工调用 /sync/resolve 触发并落审计。
 * - C99 兼容 OHOS clang：不出现多字节字符常量；所有中文均为 UTF-8 字符串字面量；
 *   不使用 Windows-only API；两个入口以外所有辅助函数均为 static。
 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzSyncConflicts(const char* req_json, char* err, int err_cap);
char* XzSyncResolve(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_SYNCCONFLICT_H */
