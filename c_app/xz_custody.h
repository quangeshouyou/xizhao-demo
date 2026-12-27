/* xz_custody.h - 犀照「证据保管链 / 哈希链可视化审计」模块（C99 / 只读 SQLite + cJSON）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /custody/audit
 *   请求体：{"case_id":"必填（案件 id 或案号）","evidence_id":"可选：只看单条证据"}
 *
 * 入口：char* XzCustodyAudit(const char* req_json, char* err, int err_cap);
 * 成功返回（malloc 字符串，调用方 free）：
 *   {ok:true, tool:"custody_audit", case_id, evidence_id?,
 *    summary:{evidence_count, with_hash, missing_hash, missing_source, missing_time,
 *             no_custody_count, custody_records, audit_event_count, audit_total_events,
 *             chain_ok:true|false|null, anomalies_count},
 *    items:[{evidence:{id,name,code,type,status,hash,hash_present,source,collected_at,description},
 *            checks:{hash_present, source_present, time_present, audit_event_count,
 *                    custody_record_count, custody_chain_ok},
 *            anomalies:[{type, detail}],
 *            timeline:[{seq, ts, actor, action, target, detail, hash_prefix, prev_hash_prefix}],
 *            timeline_total, timeline_truncated,
 *            custody_records:[{id, action, from_party, to_party, at, verify_ok,
 *                              hash_prefix, prev_hash_prefix}],
 *            custody_total, custody_truncated }],
 *    global_anomalies:[{type, detail}],
 *    notes:[...], requires_human_review:true}
 * 失败返回：
 *   {ok:false, tool:"custody_audit", code:"BAD_REQUEST|DB_UNAVAILABLE|CASE_NOT_FOUND|DB_EMPTY",
 *    message}，同时把原因写入 err。
 *
 * 数据全部来自本地库真实记录（只读）：evidence / evidence_custody / audit_events / cases。
 * 不写库、不写文件、不访问网络；不编造任何哈希或事件。
 * 兼容：C99 / OHOS clang（不出现多字节字符常量）。 */

#ifndef XIZHAO_CUSTODY_H
#define XIZHAO_CUSTODY_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzCustodyAudit(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CUSTODY_H */
