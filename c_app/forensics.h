#pragma once
/* 犀照·电子取证解析插件网关。
 * 插件目录 plugins/<id>/manifest.json + <id>_parser.py（标准库 Python）。
 * 统一协议: job.json -> python <script> --job <job> --out <out.ndjson>
 * NDJSON 行 record: meta / entity / link / summary / error
 * 所有返回 JSON 字符串均由调用方 free()。函数内部自行加 DB 锁。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表: parser_plugins / ingestion_plugins_jobs / parser_entities / parser_entity_links */
void ForensicsEnsureTables(void);

/* 扫描 exe 目录下 plugins/ 的 manifest.json 并刷新 parser_plugins 表。
 * 成功返回已安装插件数量；失败返回 0 并写 err。 */
int  ForensicsScanPlugins(char* err, int ecap);

/* 解析入口：evidence_id（ingested_files.id 或 evidence.id 经 hash 反查）或本地 path 二选一。
 * case_id 必填（id 或 case_no）；plugin_id 为空时按扩展名/魔数自动匹配。
 * 同步创建并执行任务，返回 1 表示任务成功，0 表示失败；
 * *result_json 始终返回可解析 JSON（含 ok/job_id/status/summary/error）。 */
int  ForensicsParse(const char* evidence_id, const char* path, const char* case_id,
                    const char* plugin_id, const char* options_json, char** result_json);

/* 查询单个任务 JSON。 */
char* ForensicsJobJson(const char* job_id);
/* 列出任务 JSON（case_id 可为空过滤，limit 默认 20，最大 200）。 */
char* ForensicsJobsJson(const char* case_id, int limit);
/* 分页查询解析实体 JSON（case_id/type 可为空过滤，limit 默认 50 最大 500）。 */
char* ForensicsEntitiesJson(const char* case_id, const char* type, int limit, int offset);
/* 已安装插件列表 JSON（内部会刷新扫描）。 */
char* ForensicsPluginsJson(void);

#ifdef __cplusplus
}
#endif
