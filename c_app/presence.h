/* presence.h - 闻简态势接收 + LLM 语义推理驱动的智能主动推送引擎
 *
 * 与 agent_api.c 的 8766 HTTP 路由
 *   POST /presence/update
 *   GET  /devices/presence
 *   GET  /presence/push?device_id=&since=
 *   POST /presence/push/ack
 *   GET  /presence/pushes?device_id=&case_id=&status=&kind=&limit=
 *   POST /push/send
 * 以及 data_cmds.inc 的 presence.list / push.list / push.send / push.ack 动作
 * 共用同一套实现。
 *
 * 所有 *Json 函数返回 malloc 分配的 JSON 字符串（调用方 free），
 * 需要时通过 *http_status 返回建议的 HTTP 状态码。
 * 后台线程（PresenceStart/PresenceStop）处理存在性触发队列、离线扫描与低频重估；
 * LLM 调用全程不持有 DbLock。
 */
#ifndef XIZHAO_PRESENCE_H
#define XIZHAO_PRESENCE_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表（device_presence / device_pushes / device_push_state / push_engine_log）。 */
void PresenceEnsureTables(void);

/* 启动/停止后台评估线程（随 AgentApiStart/Stop 调用，可重复安全调用）。 */
int  PresenceStart(void);
void PresenceStop(void);

/* 将设备加入评估队列（去抖；非阻塞，HTTP 请求线程可安全调用）。 */
void PresenceEnqueueEvaluate(const char* device_id);

/* POST /presence/update：校验/安全化字段 → UPSERT device_presence → 按需触发异步评估。 */
char* PresenceUpdateJson(cJSON* req, int* http_status);

/* GET /devices/presence 与动作 presence.list：实时按 last_seen_at 30s 判定在线。 */
char* PresenceDevicesJson(void);

/* GET /presence/push?device_id=&since= ：仅返回 pending/delivered 且 deliver_after<=now 的推送；
 * 返回时将 pending 标为 delivered 并写 delivered_at。 */
char* PresencePullJson(const char* device_id, const char* since, int* http_status);

/* POST /presence/push/ack 与动作 push.ack：
 * req = {device_id?, ids:[...], action:'read'|'dismissed'}；
 * require_device=1 时 device_id 必填并校验推送归属。 */
char* PresenceAckJson(cJSON* req, int require_device, int* http_status);

/* GET /presence/pushes 与动作 push.list：默认最近 100 条，可按 device/case/status/kind 过滤。 */
char* PresencePushesJson(const char* device_id, const char* case_id,
                         const char* status, const char* kind,
                         int limit, int* http_status);

/* POST /push/send 与动作 push.send：
 * req = {device_id, title, body, kind?, ref?, priority?, case_id?}。 */
char* PresencePushSendJson(cJSON* req, int* http_status);

/* 同步执行一次评估（后台线程使用；测试/诊断也可直接调用；不持有外部锁）。 */
void PushEngineEvaluate(const char* device_id);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_PRESENCE_H */
