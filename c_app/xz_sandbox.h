/* xz_sandbox.h - 犀照「智能假设推演 / 时空沙盘」模块（双端同源）
 * 表：sandbox_scenarios / sandbox_runs（幂等创建）
 * 动作：case.sandbox.evaluate / suggest / scenarios / runs / get / save / delete /
 *       compare / export
 */
#ifndef XIZHAO_SANDBOX_H
#define XIZHAO_SANDBOX_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

char* XzSandboxAction(const char* name, cJSON* args, const char* user);
void XzSandboxEnsureTables(void);

#ifdef __cplusplus
}
#endif

#endif
