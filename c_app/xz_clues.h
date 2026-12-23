/* xz_clues.h - 犀照「多模态询问线索时间线持久化」模块（C99 / 双端同源）
 *
 * 功能：把多模态理解 / 手势 / 表情 / 唇语 / 语音等产生的询问线索按案件落库（SQLite），
 *       支持去重（同 case_id + clue_uid）、哈希链审计、按条件列出与精确清理。
 *
 * 表（首次调用自动 CREATE TABLE IF NOT EXISTS，无需改动 db.c 的建表脚本）：
 *   inquiry_clues(id INTEGER PRIMARY KEY AUTOINCREMENT,
 *                 clue_uid TEXT, case_id TEXT, session_id TEXT, ts TEXT,
 *                 modality TEXT, kind TEXT, label TEXT, confidence REAL,
 *                 source TEXT, payload TEXT, created_at TEXT)
 *   索引：ix_inquiry_clues_case_ts(case_id, ts)
 *         ux_inquiry_clues_uid(case_id, clue_uid)（唯一，用于 clue_uid 去重）
 *
 * 建议主线程在 agent_api.c 接入的 HTTP 路由（请求/响应均为 UTF-8 JSON）：
 *   POST /clues/add    body -> XzCluesAdd(body, err, ...)    （写库，建议要求 operator/admin）
 *   POST /clues/list   body -> XzCluesList(body, err, ...)   （只读，可对 viewer 放行）
 *   POST /clues/clear  body -> XzCluesClear(body, err, ...)  （删库，建议要求 operator/admin）
 *   三者可直接复用 HandleJsonComputeHttp(cs, body, blen, XzCluesXxx, "...失败") 模式；
 *   注意 viewer 只读账号默认拒绝 POST，/clues/add 与 /clues/clear 不要加入 viewer 豁免。
 *
 * 函数契约：
 *   XzCluesAdd(req_json, err, err_cap)
 *     请求：{case_id, session_id?, ts?, modality, kind, label, confidence?, source?, payload?,
 *            clue_uid?, actor?}
 *     - case_id 必填（非空，去首尾空白，最长 128 字节）；
 *     - modality 合法集：speech|sign|gesture|lip|face|text|manual（大小写不敏感，其他如实拒绝）；
 *     - kind 任意短字符串（缺省 "note"，最长 64 字节）；label 必填，最长 256 字节按 UTF-8 边界截断；
 *     - confidence 缺省 0.5，超出 [0,1] 自动 clamp；
 *     - payload 可为对象/数组/字符串，统一存为合法 JSON 文本（字符串若不合法 JSON 则包装为 JSON 字符串），
 *       序列化后上限 4096 字节，超出如实拒绝；
 *     - ts 缺省当前 UTC ISO（YYYY-MM-DDTHH:MM:SSZ）；created_at 同样为 UTC ISO；
 *     - clue_uid 可选：若给定且 (case_id, clue_uid) 已存在则去重返回已有记录（dedup=true）不重复插入；
 *       未给定则自动生成 clue_<时间>_<随机>。
 *     响应：{ok:true, clue:{id, clue_uid, case_id, session_id, ts, modality, kind, label,
 *                         confidence, source, payload, created_at}, dedup:false, audited:true,
 *            message}；失败：{ok:false, message} 并写 err。
 *
 *   XzCluesList(req_json, err, err_cap)
 *     请求：{case_id, limit?, modality?, kind?, since?, until?, session_id?, q?, order?, offset?}
 *     - 按 ts 升序（order="desc" 可降序），同 ts 按 id 升序；
 *     - limit 默认 200，范围 1..1000；since/until 为 ts 闭区间字符串比较（ISO 字符串可直接比较）；
 *     - q 为关键词，对 label/kind/source/payload 做 LIKE 模糊匹配；
 *     响应：{ok:true, case_id, clues:[...], count}
 *
 *   XzCluesClear(req_json, err, err_cap)
 *     请求：{case_id, id?|clue_uid?|session_id?|modality?|kind?, actor?}
 *     - 必须指定 case_id，且必须至少给出 id / clue_uid / session_id / modality / kind 之一；
 *       无任何过滤时如实拒绝，防止误删整个案件的线索；
 *     - 精确删除指定条件（多条件之间为 AND）；
 *     响应：{ok:true, case_id, deleted:N, filter:{...}, audited:bool, message}
 *
 *   失败时函数仍返回 malloc 的 ok:false JSON（调用方 free），同时把中文原因写入 err（可为 NULL）。
 *   审计：add（非去重）与 clear（实际删除 >0）会调用 db.c 的 Audit() 写入哈希链审计记录
 *         （动作 CLUE_ADD / CLUE_CLEAR，resource=inquiry_clue）。
 */
#ifndef XIZHAO_CLUES_H
#define XIZHAO_CLUES_H

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表（首次调用自动执行；也可由主线程启动时显式调用） */
void XzCluesEnsureTables(void);

/* 新增线索（去重 + 审计）。返回 malloc JSON，调用方 free */
char* XzCluesAdd(const char* req_json, char* err, int err_cap);

/* 列出线索（过滤/排序/分页）。返回 malloc JSON，调用方 free */
char* XzCluesList(const char* req_json, char* err, int err_cap);

/* 精确清理线索（拒绝无过滤全清）。返回 malloc JSON，调用方 free */
char* XzCluesClear(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CLUES_H */
