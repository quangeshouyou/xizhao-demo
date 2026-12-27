/* xz_host.h - 犀照「宿主电脑感知与操控」模块（Windows 桌面实现，双端契约见 research_lab/host_contract.md）
 *
 * 由 data_cmds.inc 的 XzDataAction 末尾分发调用 XzHostActionEx；
 * agent_api.c 的 /host/action 路由直接传入会话角色。
 * 能力：host.sense/snapshot 感知、host.act 单步操控、host.plan 蜂群规划、
 *       host.run / host.task.* 任务队列与确认/取消/历史/重放、host.watch.* 主动监控、
 *       host.audit / host.export / host.shot / host.config / host.estop。
 * 所有返回值均为 malloc 的 UTF-8 JSON；未命中动作名返回 NULL。
 */
#ifndef XIZHAO_HOST_H
#define XIZHAO_HOST_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 宿主执行回调（可注入）：注册后 XzHostActionEx 优先把 host.* 转交该回调执行，返回 malloc 的 UTF-8 JSON；
 * 回调返回 NULL 时回退本模块内置实现。桌面端不注册（行为不变）；鸿蒙端由 NAPI 初始化注册 ArkTS HostBridge 桥。 */
typedef char* (*XzHostDispatchFn)(const char* name, cJSON* args, const char* user, const char* role);
void XzHostSetDispatch(XzHostDispatchFn fn);

/* 动作分发；未命中（非 host.*）返回 NULL。user 为账号，role 为 admin/operator/viewer。 */
char* XzHostActionEx(const char* name, cJSON* args, const char* user, const char* role);

/* 幂等建表 + 启动监控/调度线程 + 恢复遗留任务状态（可重复调用） */
void XzHostEnsureInit(void);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_HOST_H */
