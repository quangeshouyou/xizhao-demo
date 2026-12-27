#pragma once
/* 犀照 · 智能体执行流与上下文记忆（双端共享）
 * 由 data_cmds.inc 的 XzDataAction 末尾分派调用 XzAgentflowAction；未命中返回 NULL。
 * 能力：assist.ctx.* / assist.turn / assist.plan.* / assist.suggest.* / assist.voice.turn 等。 */
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 malloc 的 UTF-8 JSON；未命中动作返回 NULL（交给后续分发）。 */
char* XzAgentflowAction(const char* name, cJSON* args, const char* user);

#ifdef __cplusplus
}
#endif
