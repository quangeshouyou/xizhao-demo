/* xz_brain.h - 犀照「自主侦查大脑」模块（双端同源）
 * 表：brain_state / brain_plans / brain_decisions / brain_actions / brain_briefs
 * 动作：case.brain.status / tick / run / plan / brief / briefs / decisions / get /
 *       actions / action.confirm / action.reject / action.rollback / settings /
 *       settings.save / pause / resume / export / delete
 * 钩子：XzBrainOnAction 由 data_cmds.inc 在业务动作入口调用，标记案件脏位触发自主循环。
 */
#ifndef XIZHAO_BRAIN_H
#define XIZHAO_BRAIN_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

char* XzBrainAction(const char* name, cJSON* args, const char* user);
void XzBrainEnsureInit(void);
/* 业务动作触发钩子：解析 case_id 并标记待评估（不阻塞业务） */
void XzBrainOnAction(const char* action_name, cJSON* args);

#ifdef __cplusplus
}
#endif

#endif
