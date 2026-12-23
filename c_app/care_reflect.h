/* care_reflect.h - Reflexion 办案深度复核
 *
 * POST /agent/reflect {case_id?, question, draft?, max_iters?, save_memory?}
 *   - 输入先过护栏（block 拒绝）；调用 summary 角色模型做 critique + revised 迭代（默认 2 轮，上限 4）
 *   - 每轮修订稿过护栏（block 拒绝，flag 记录并提示人工复核）
 *   - 存表 agent_reflections；可选写入 case_memory(kind=summary, source=reflect, ref_id=反思 id)
 *   - LLM 未配置/失败时返回 ok:false + llm:false + error，绝不伪造 revised
 * GET /agent/reflections?case_id=&limit=
 */
#pragma once
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

void CareReflectEnsureTables(void);
char* CareReflectPostJson(cJSON* req, int* http_status);
char* CareReflectListJson(const char* case_in, int limit, int* http_status);

#ifdef __cplusplus
}
#endif
