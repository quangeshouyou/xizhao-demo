/* xz_scene.h - 鸿蒙原生现场场景对象生成（等价 scripts/auto_scene.py） */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 根据案件真实数据生成未定位现场对象（幂等去重），返回脚本 stdout 等价 JSON（调用方 free）。
 * db_path 为 NULL 时使用当前进程已打开的 g_db；否则打开该路径数据库。 */
char* XzAutoSceneRunJson(const char* case_id, const char* db_path);

#ifdef __cplusplus
}
#endif
