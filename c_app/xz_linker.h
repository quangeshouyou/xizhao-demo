/* xz_linker.h - 犀照「跨案件串并/并案发现」模块（双端同源）
 * 表：link_scans / link_candidates（幂等创建）
 * 动作：case.link.scan / candidates / list / get / confirm / reject / reopen /
 *       merge_task / report / delete
 */
#ifndef XIZHAO_LINKER_H
#define XIZHAO_LINKER_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

char* XzLinkAction(const char* name, cJSON* args, const char* user);
void XzLinkEnsureTables(void);
/* 扫描并落库：case_in 为空则全量；返回 malloc JSON（scan_id,candidates_count,...） */
char* XzLinkScanJson(const char* case_in, const char* actor, const char* trigger);

#ifdef __cplusplus
}
#endif

#endif
