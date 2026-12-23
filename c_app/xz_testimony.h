/* xz_testimony.h - 犀照「言景核验」：证言 × 3D 现场物理一致性引擎
 *
 * 对外只暴露两个纯函数：
 *   XzTestimonyVerify       读取请求 JSON；若缺 scene 或 scene.objects 为空且带
 *                           case_id/world_id，则从 SQLite（scene_worlds/scene_models）
 *                           构造现场后核验。只读，不写数据库。
 *   XzTestimonyVerifyScene  纯算法入口，不访问数据库，请求必须自带 scene。
 *
 * 两者均返回 malloc 的 JSON 响应字符串（调用者 free）；参数/解析失败返回 NULL 并写 err。
 * 契约字段与 Python 插件、前端严格一致（tool = "testimony_scene_verify"）。
 */
#ifndef XZ_TESTIMONY_H
#define XZ_TESTIMONY_H

#ifdef __cplusplus
extern "C" {
#endif

char* XzTestimonyVerify(const char* req_json, char* err, int err_cap);
char* XzTestimonyVerifyScene(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_TESTIMONY_H */
