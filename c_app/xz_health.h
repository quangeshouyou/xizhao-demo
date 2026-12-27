/* xz_health.h - 犀照「案件健康度体检」模块（双端同源）
 * 表：health_snapshots / health_issues（幂等创建）
 * 动作：case.health.compute / report / get / history / issues / todo / ignore /
 *       reopen / export / delete
 */
#ifndef XIZHAO_HEALTH_H
#define XIZHAO_HEALTH_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 动作分发（未命中返回 NULL，返回 malloc JSON） */
char* XzHealthAction(const char* name, cJSON* args, const char* user);
/* 幂等建表 */
void XzHealthEnsureTables(void);
/* 计算案件健康度；persist=1 时写快照/问题清单；返回 malloc JSON（调用方 free） */
char* XzHealthComputeJson(const char* case_id, const char* actor, int persist);

#ifdef __cplusplus
}
#endif

#endif
