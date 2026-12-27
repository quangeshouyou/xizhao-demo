#pragma once
/* xz_portrait.h - 犀照「模拟画像室」（嫌疑人 / 物证物体 / 车辆交通工具 / 现场瞬间还原）
 *
 * 自研能力（应用层整合创新）：
 *   - 目击者口述/笔录/证言 → 大模型抽取结构化特征（ai_features，反编造：仅从文本抽取，缺失留空）
 *   - 本地分层矢量拼图（全量细节特征库）：嫌疑人五官/发型/衣着/饰品、物证物体、车辆/交通工具（模板+参数）
 *   - 现场瞬间还原拼图：环境模板（地点/时段/天气/光线/地面）+ 多个人物/车辆/物证实体（角色/动作/朝向/位置）
 *   - AI 精修（ai_refine）：以本地拼图 PNG 为参考图 → 图像模型真实图生图（支持参考图的模型，默认 Seedream 4.0），
 *     保持拼图关键特征一致并精修为写实照片质感；接口不接受参考图时如实回退纯文字提示词并标注 refine_mode
 *   - 现场还原图（scene_recon）：结构化现场信息 + 口述 + 现场拼图 + 事后补拍照片 → 编译详细提示词（可选大模型润色）
 *     → 图像模型生成多人/多物/多车/环境写实还原图；无图像 Key 时仍返回编译好的完整提示词（need_key=1，如实报错）
 *   - 可选 AI 写实出图（ai_image：OpenAI 兼容图像生成 API，需配置 portrait_img_key，标注 AI 仅辅助）
 *   - 保存入库（portrait_sketches，含 PNG base64、特征 JSON、SHA-256），可存入案件证据（evidence + 保管链首条 + 审计）
 *   - 写入案件时间线（case_events 哈希链）与审计日志（不记录图片/密钥明文）
 *   - 语义理解/主动编排：作为 portrait.* 语义动作接入（data_cmds / intent.c / xz_module_actions / 工具白名单）
 *
 * HTTP 接入（agent_api.c，/portrait/ 前缀，GET/POST 均允许，令牌校验同其他接口）：
 *   POST /portrait/save        {id?, case_id(或案号), target_type=suspect|vehicle|evidence|object|scene, name, features:{}, note, png_b64, source=desktop|wenjian, ai_generated, as_evidence, by}
 *   GET  /portrait/list        ?case_id=&target_type=&limit=&with_png=1
 *   GET  /portrait/get         ?id=
 *   POST /portrait/delete      {id}
 *   POST /portrait/ai_features {text, target_type, case_id?}   （DeepSeek；scene 输出结构化现场 JSON）
 *   POST /portrait/ai_image    {case_id?, target_type, name, description, features, size?}（需配置 portrait_img_key）
 *   POST /portrait/ai_refine   {case_id?, target_type, name, description, features, png_b64, size?}（拼图→写实精修，需图像 Key；优先图生图，失败如实回退并标注）
 *   POST /portrait/scene_recon {case_id?, title, description, features/scene 字段, entities:[...], environment, png_b64?, photos:[dataurl...], size?, polish?}
 *   POST /portrait/config      {key?, model?, base?, edit_model?}（或 GET 查看 has_key/model/base/edit_model）
 */
#ifdef __cplusplus
extern "C" {
#endif
char* XzPortraitAction(const char* action, const char* req_json, char* err, int err_cap);
#ifdef __cplusplus
}
#endif
