#pragma once
/* harness.h - 犀照桌面端 Harness 能力扩展
 *
 *  - A. Plan/Todo 任务清单：agent_todos 表 + 列表/保存/更新/删除
 *  - B. 用量与预算：agent_usage / agent_budgets 表 + 统一预算检查 + 聚合查询
 *  - C. 模型角色路由辅助（角色校验、token 估算）
 *  - E. 确定性上下文压缩（保留 system 与最新消息，标注压缩比）
 *  - F① 可选 HMAC-SHA256 请求签名（未配置密钥时禁用，绝不内置默认密钥）
 *  - F② 同步令牌轮换（写入 app_settings.sync_token，旧令牌立即失效）
 *  - F③ 敏感接口失败限流（内存固定窗口 + 封禁退避）
 *
 * 所有 *Json 返回 malloc 分配 JSON，调用方 free；http 状态通过 *http_status 返回。
 * DB 操作统一走 db.h 的 DbLock/DbRun/DbScalar（内部已加锁，不跨网络调用持锁）。
 */
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表（agent_todos / agent_usage / agent_budgets） */
void HarnessEnsureTables(void);

/* ---- A. Plan/Todo ---- */
char* HarnessTodosJson(const char* case_id, const char* run_id, const char* agent,
                       const char* status, int limit);
/* POST /agent/todos 分发：action=save(默认)/update/delete/list */
char* HarnessTodoPostJson(cJSON* req, int* http_status);
char* HarnessTodoSaveJson(cJSON* req, int* http_status);
char* HarnessTodoUpdateJson(cJSON* req, int* http_status);
char* HarnessTodoDeleteJson(cJSON* req, int* http_status);

/* ---- B. 用量与预算 ---- */
/* 记录一次 LLM 调用：服务端返回 usage 时 estimated=0，否则由字符数估算并 estimated=1 */
void HarnessUsageRecord(const char* case_id, const char* agent, const char* role, const char* model,
                        int prompt_tokens, int completion_tokens, int total_tokens, int estimated,
                        int chars_in, int chars_out, int duration_ms, int ok, const char* error);
/* 统一预算检查：允许返回 1；超限返回 0 并写 reason 与审计 AI_BUDGET_EXCEEDED。
 * 内部短暂加锁，严禁在持 DbLock 期间调用 LLM 前后长时间占用。 */
int  HarnessBudgetCheck(const char* case_id, const char* role, int est_tokens,
                        char* reason, int rcap);
/* GET /agent/usage?case_id=&from=&to=&role=&limit= */
char* HarnessUsageJson(const char* case_id, const char* from, const char* to,
                       const char* role, int limit);
/* GET /agent/budgets */
char* HarnessBudgetsJson(void);
/* POST /agent/budgets：{scope?,role?,period,max_tokens?,max_calls?,action?} */
char* HarnessBudgetPostJson(cJSON* req, int* http_status);

/* ---- C. 角色与 token 估算辅助 ---- */
int  HarnessRoleValid(const char* role);
/* 统计 UTF-8 字符数并给出确定性 token 估算（chars*2/3，仅供预算与估算标注） */
void HarnessEstimateTokens(const char* s, int* chars_out, int* tokens_out);

/* ---- E. 确定性上下文压缩 ---- */
/* 对 cJSON 消息数组就地压缩：保留全部 system 与最近 2 条消息；旧消息 UTF-8 安全
 * 裁剪为首 280 + "…" + 尾 120 字符；插入 system 注解标明压缩比。返回压缩比 (<=1)。 */
double HarnessCompressMessages(cJSON* messages, int max_chars, char* note, int ncap);

/* ---- F① HMAC 请求签名（可选，默认禁用） ---- */
/* 返回 1 已启用且密钥有效；0 未启用；-1 已启用但密钥缺失/损坏（应拒绝） */
int  HarnessHmacEnabled(void);
/* 校验签名：1 通过（含未启用）；0 拒绝（reason 说明原因）。
 * 规范串：METHOD + "\n" + PATH_AND_QUERY + "\n" + TIMESTAMP_HEADER + "\n" + BODY */
int  HarnessHmacVerify(const char* method, const char* path_query, const char* ts, const char* sig,
                       const char* body, int blen, long long now_epoch, char* reason, int rcap);
/* 桌面 WebView 宿主消息桥签名辅助：密钥始终只在本进程内存/DPAPI 内使用，绝不返回给 JS，
 * 仅返回本次时间戳与签名（供 JS 请求封装附加 X-Xz-Timestamp / X-Xz-Signature）。
 * timestamp 为空或非法时取当前 UTC 秒；body 为实际发送的原始请求体字节。
 * 返回 malloc JSON：{ok, enabled, timestamp, signature}；未启用/配置异常时 enabled 分别 false/true。 */
char* HarnessHmacSignJson(const char* method, const char* path_query, const char* timestamp,
                          const char* body, int blen);
/* POST /system/hmac：action=enable|disable|rotate|status */
char* HarnessHmacManageJson(cJSON* req, int* http_status);
/* GET /system/hmac */
char* HarnessHmacStatusJson(void);
/* 供测试/内部使用：HMAC-SHA256 十六进制（key 取字符串字节） */
int  HarnessHmacHex(const char* key, const char* data, char out[65]);

/* ---- F② 同步令牌轮换 ---- */
char* HarnessRotateSyncTokenJson(void);

/* ---- F③ 失败限流（固定窗口 60s，连续失败 5 次后封禁至窗口结束） ---- */
int  HarnessFailLimitCheck(const char* key);          /* 1 允许 / 0 已封禁 */
int  HarnessFailLimitRetryAfter(const char* key);     /* 封禁剩余秒数（向上取整）；未封禁返回 0 */
void HarnessFailLimitRecordFailure(const char* key);
void HarnessFailLimitReset(const char* key);

#ifdef __cplusplus
}
#endif
