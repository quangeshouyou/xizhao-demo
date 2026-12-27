/* xz_eventingest.h - 犀照「监控/多模态事件 → 案件事件时间线入库桥接」模块（C99 / 双端同源）
 *
 * 功能：接收监控分析 / 多模态等外部事件 JSON，校验、归一化后写入数据库 case_events 表，
 *       支持去重（同 case_id 下相同 dedup_key 或相同 ts+title）与哈希链审计（db.c Audit()），
 *       写入后可被案件时间线（xz_timeline）自动汇总展示。
 *
 * 真实表结构（以 c_app/data/xizhao.db 为准，只读核对）：
 *   case_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT,
 *               kind TEXT, detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)
 *   - 列映射：kind <- title（时间线把它作为事件标题展示）；
 *             detail <- 地点/描述 + 归集元信息标记（编号/类型/来源/置信度/标识=去重键）；
 *             at <- 归一化时间 "YYYY-MM-DD HH:MM:SS"（与库内既有 at 格式一致）；
 *             actor <- source（事件来源）；seq 为自增主键；prev_hash/hash 按该案件上一条续接，
 *             哈希规范与 agent_api.c / sync_server.c 一致：sha256(prev|case_id|kind|detail|at)。
 *   本模块不新建/不修改任何表；不访问文件/网络。
 *
 * 建议主线程接入 agent_api.c 的 HTTP 路由（JSON 请求/响应，可复用 HandleJsonComputeHttp 模式）：
 *   POST /events/ingest   body -> XzEventIngest(body, err, ...)
 *   ★ 写操作：会真实写入 case_events 与 audit_events，主线程绝不要加入 viewer 只读豁免
 *     （建议要求 operator/admin 权限）。
 *
 * 请求：
 *   {"case_id":"必填",
 *    "source":"可选，默认 手动/外部事件",
 *    "actor":"可选，审计经办人，默认 system（也接受 user）",
 *    "events":[{"ts":"YYYY-MM-DD HH:MM:SS | ISO8601 | Unix 时间戳（秒/毫秒）| 缺省当前时刻",
 *               "type":"surveil|monitor|manual|scene|clue|other（非白名单归一为 other）",
 *               "title":"必填",
 *               "description":"可选",
 *               "place":"可选",
 *               "confidence":0.0-1.0（可选，自动 clamp）,
 *               "dedup_key":"可选"}]   （最多 50 条，超出截断并写入 warnings）}
 *
 * 成功响应（HTTP 200）：
 *   {"ok":true,"tool":"event_ingest","case_id":"...","received":N,"inserted":N,
 *    "deduped":N,"skipped":N,
 *    "items":[{"id":"seq字符串","ts":"...","type":"...","title":"...",
 *              "status":"inserted|deduped|skipped","reason":"仅 skipped 时给出"}],
 *    "audited":true,"warnings":[],"requires_human_review":true,"message":"..."}
 *   说明：items[].id 为 case_events.seq（真实自增主键字符串）；ts 为归一化后写入 at 的值，
 *         入参缺省时间时取当前时刻（本地时间格式，与库内既有 at 一致）。
 *   部分项失败（非法 ts / 空 title / 写入失败）不影响其它项，如实计入 skipped 与 reason。
 *
 * 失败响应：
 *   {"ok":false,"tool":"event_ingest","code":"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|DB_UNAVAILABLE|DB_ERROR",
 *    "message":"中文说明","error":"同 message"}，同时写 err（可为 NULL）。
 *   可能原因：请求空 -> NO_INPUT；JSON 非法/缺 case_id -> BAD_REQUEST；
 *             cases 表无此 case_id -> CASE_NOT_FOUND；g_db 为空 -> DB_UNAVAILABLE；
 *             case_events 表缺失/结构不符 -> DB_ERROR。
 *
 * 审计：每条真实插入的事件调用 db.c Audit(actor, "CASE_EVENT_INGEST", "case_events", seq, detail)，
 *       detail 含 case/seq/标题/时间/类型/来源/去重标识；去重命中与跳过项不重复审计。
 *
 * 入口：char* XzEventIngest(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 JSON 字符串（调用方 free）；失败时同时写 err。
 *   无多字节字符常量（中文均为 UTF-8 字符串字面量），兼容 OHOS clang。
 */
#ifndef XIZHAO_EVENTINGEST_H
#define XIZHAO_EVENTINGEST_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzEventIngest(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_EVENTINGEST_H */
