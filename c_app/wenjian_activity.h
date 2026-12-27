/* wenjian_activity.h - 闻简全步骤接收 / 智能关联 / 汇总（8766 HTTP 接口共用实现）
 *
 * 路由：
 *   POST /wenjian/steps        批量/单条上报步骤（最多 200 条/批，step_id 幂等去重）
 *   GET  /wenjian/steps        按 case_id/device_id/feature/limit/unassigned 查询
 *   GET  /wenjian/summary      案件步骤汇总（优先 LLM，失败/未配置时规则聚合）
 *   POST /wenjian/steps/link   手动把步骤关联到案件
 *
 * 所有 *Json 返回 malloc 的 JSON 字符串（调用方 free），并通过 http_status 返回建议状态码。
 * 所有 SQLite 操作走 DbLock/DbRun 系列；LLM 调用绝不持有 DbLock。
 */
#ifndef XIZHAO_WENJIAN_ACTIVITY_H
#define XIZHAO_WENJIAN_ACTIVITY_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表：wenjian_steps 及索引 (case_id,created_at)/(device_id,created_at)/feature。 */
void WenjianEnsureTables(void);

/* POST /wenjian/steps：请求体 {"steps":[...]} 或单个步骤对象/数组。
 * 返回 {"ok":true,"accepted":N,"duplicates":M,"linked":K}。 */
char* WenjianStepsPostJson(cJSON* req, int* http_status);

/* GET /wenjian/steps?case_id=&device_id=&feature=&limit=&unassigned=1
 * 返回 {"ok":true,"steps":[...],"total":N}。 */
char* WenjianStepsListJson(const char* case_id, const char* device_id, const char* feature,
                           int limit, int unassigned, int* http_status);

/* GET /wenjian/summary?case_id=&limit=
 * 返回 {"ok":true,"case_id":"...","total":N,"features":[...],"steps":[...],
 *       "summary_text":"...","generated_at":"...","llm":true/false}。 */
char* WenjianSummaryJson(const char* case_id, int limit, int* http_status);

/* POST /wenjian/steps/link  body {"step_ids":[...],"case_id":"..."}
 * 校验案件存在后批量关联并返回 {"ok":true,"linked":N}。 */
char* WenjianStepsLinkJson(cJSON* req, int* http_status);

/* 供 presence.c 构建态势快照文本：追加该设备最近 max_steps 条步骤摘要（内部自行加锁，不调用 LLM）。 */
void WenjianRecentStepsText(const char* device_id, const char* case_id, char* out, int cap, int max_steps);

/* GET /case/wenjian-timeline?case_id=&limit=
 * 返回该案按时间倒序合并的闻简步骤（type=step）与整理摘要（type=digest，来自 case_memory
 * source=wenjian kind=summary）。步骤关联案件后会对高价值步骤做节流聚合（每案 60s 一次）。 */
char* WenjianTimelineJson(const char* case_in, int limit, int* http_status);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_WENJIAN_ACTIVITY_H */
