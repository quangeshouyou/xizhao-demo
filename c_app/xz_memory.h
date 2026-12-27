#pragma once
/* 犀照 · 长期记忆 + 全类型案件知识库（xz_memory.c）
 * 双端同源：Windows 桌面端与鸿蒙电脑版编译同一份 C 源码。
 * 动作统一由 data_cmds.inc 的 XzDataAction 分派到 XzMemoryAction（前缀 memory.*）。
 * 表：memory_items / memory_chunks / memory_postings / memory_entities / memory_links /
 *     memory_sessions / memory_summary / memory_pins / memory_versions / memory_facts /
 *     memory_conflicts / memory_state / memory_search_log / memory_embeddings（幂等创建）。 */
#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表 + 索引（可重复调用）。 */
void XzMemoryEnsureTables(void);

/* 动作分发：name 以 memory. 开头时处理并返回 malloc JSON，否则返回 NULL。 */
char* XzMemoryAction(const char* name, cJSON* args, const char* user);

/* 业务动作写入后的增量触发：解析 args 中的案件，把该案件标记为待同步（不清空已有记忆）。 */
void XzMemoryOnAction(const char* action_name, cJSON* args);

/* 供智能助手 / 智能体使用的记忆上下文文本（malloc，调用方 free）：
 * 自动确保案件已抽取，做混合检索并返回带 [mem:item_id] 引用标记的上下文；失败返回空串。 */
char* XzMemoryContextText(const char* case_id, const char* query, int max_chars);

/* 显式同步一个案件（返回 malloc 的同步报告 JSON）。 */
char* XzMemorySyncCase(const char* case_id, const char* actor);

/* 外部（如文件入库服务）新增素材后调用：标记案件待同步。 */
void XzMemoryNoteSourceChanged(const char* case_id);

#ifdef __cplusplus
}
#endif
