/* care_mem.h - 犀照案件长期记忆库（case_memory）
 *
 * - 表 case_memory：case_id/kind/title/content/source/ref_id/importance/tags/...
 * - 检索：启动时探测 SQLite 是否支持 FTS5，支持则建 FTS5 虚表+触发器同步，
 *   否则回退 LIKE + 相关度排序（当前 build.bat 未定义 SQLITE_ENABLE_FTS5，默认 LIKE）。
 * - 自动积累：按 (case_id, source, ref_id) 去重更新，供会议纪要 / 闻简聚合 / 复核等来源写入。
 * - 检索注入：CareMemContextForCase 返回注入提示的文本块（内部自行加锁）。
 * 所有 *Json 返回 malloc 字符串，调用方 free；LLM 调用绝不持有 DbLock。
 */
#pragma once
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

void CareMemEnsureTables(void);

/* GET /agent/memory?case_id=&q=&kind=&limit= */
char* CareMemListJson(const char* case_in, const char* q, const char* kind, int limit, int* http_status);
/* POST /agent/memory：action=save(默认)/update/delete/list */
char* CareMemPostJson(cJSON* req, int* http_status);

/* 内部写入（带 source+ref_id 去重更新）。case_id 支持案件 id 或案号。
 * 成功返回 1 并可选输出 memory id；失败返回 0。 */
int CareMemSave(const char* case_id, const char* kind, const char* title, const char* content,
                const char* source, const char* ref_id, double importance,
                const char* tags, const char* meta_json, char* out_id, int out_cap);

/* 案件 top 记忆上下文文本（malloc）。无记忆返回空串。会累加命中记忆 access_count。 */
char* CareMemContextForCase(const char* case_id, int max_items, int max_chars);

/* 当前 SQLite 是否启用 FTS5（1 支持 / 0 回退 LIKE），供能力展示/测试。 */
int CareMemFtsAvailable(void);

#ifdef __cplusplus
}
#endif
