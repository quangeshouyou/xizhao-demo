#pragma once
/* xz_omni.h - 犀照「全能自主中枢」（双端同源：Windows 桌面 / 鸿蒙电脑）
 *
 * 统一事件总线 + 统一案件全景上下文 + 全能语义路由器（意图/实体/权限/风险/工具规划）
 * + 跨模块自动编排（含蜂群专家协作/并行接力/共享工作记忆/冲突裁决/验证）
 * + 自主主动触发预计算简报与去重推送 + 一问全知问答 + 全程审计/时间线/撤销。
 *
 * 表（幂等建立）：omni_events / omni_context / omni_intents / omni_runs / omni_tasks /
 *                 omni_shared_memory / omni_experts / omni_settings / omni_briefs
 * 动作统一前缀 omni.*，由 data_cmds.inc 的 XzDataAction 末尾分发到 XzOmniAction。
 */
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 动作分发：未命中（非 omni.*）返回 NULL；返回 malloc 的 UTF-8 JSON。 */
char* XzOmniAction(const char* name, cJSON* args, const char* user);

/* 幂等建表 + 设置默认值 + 启动主动预计算后台线程（可重复安全调用）。 */
void XzOmniEnsureInit(void);

/* 业务动作事件钩子：由 XzDataAction 在分发前调用，把相关写入/对话/页面/宿主/照片/
 * 监控/记忆/蜂群/大脑等动作统一记录到 omni_events（统一指纹/类型/案件/载荷/时间/操作者）。
 * 对 omni.* 自身跳过，避免递归。 */
void XzOmniOnAction(const char* action_name, cJSON* args, const char* user);

/* 供其他模块主动发布事件（可选）：type 如 evidence.created，source 为模块名。 */
void XzOmniPublish(const char* type, const char* category, const char* case_id,
                   const char* actor, const char* source, const char* ref_id,
                   cJSON* payload);

#ifdef __cplusplus
}
#endif
