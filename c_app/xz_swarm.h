/* xz_swarm.h - 犀照「蜂群智能主动全路径案件分析推演」模块
 *
 * 由 data_cmds.inc 的 XzDataAction 末尾分发调用 XzSwarmAction(name,args,user)；
 * 未命中动作名一律返回 NULL。所有返回值均为 malloc 的 UTF-8 JSON 字符串。
 * 双端（Windows 桌面 / 鸿蒙电脑 PC）共享同一份 C 实现与前端 innov_swarm.js。
 */
#ifndef XIZHAO_SWARM_H
#define XIZHAO_SWARM_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 分发 case.swarm.* 动作；未命中返回 NULL */
char* XzSwarmAction(const char* name, cJSON* args, const char* user);

/* 惰性初始化（幂等建表 + 启动主动巡检线程）；可在任意数据动作入口安全调用 */
void XzSwarmEnsureInit(void);

#ifdef __cplusplus
}
#endif

#endif
