/* 犀照 7.0.1 审核用预置配置（首次启动自动写入 app_settings；已在设置中保存过的值不会被覆盖）
 * 公开源码仓库版本：所有预置 Key/令牌已清空，首次启动后请在「设置」中填写自己的 DeepSeek / 豆包 配置。 */
#ifndef XZ_AI_DEFAULTS_H
#define XZ_AI_DEFAULTS_H

#define XZ_DEF_DS_BASE          "https://api.deepseek.com"
#define XZ_DEF_DS_MODEL         "deepseek-flash"
#define XZ_DEF_DS_KEY           ""
#define XZ_DEF_DOUBAO_APPID     ""
#define XZ_DEF_DOUBAO_API_KEY   ""
#define XZ_DEF_DOUBAO_TTS_VOICE "zh_female_zhixingnvsheng_mars_bigtts"
#define XZ_DEF_DOUBAO_TTS_RES   "seed-tts-2.0"
#define XZ_DEF_DOUBAO_TTS3_VOICE "multi_female_wenroushunv_v3_uranus_bigtts"
#define XZ_DEF_DOUBAO_TTS2_VOICE "zh_female_wenroushunv_uranus_bigtts"
#define XZ_DEF_DOUBAO_TTS_URL   "https://openspeech.bytedance.com/api/v1/tts"
#define XZ_DEF_DOUBAO_TTS_CLUSTER "volcano_tts"
#define XZ_DEF_DOUBAO_ASR_RES   "volc.bigasr.auc_turbo"
#define XZ_DEF_VISION_BASE      "https://api.deepseek.com"
#define XZ_DEF_VISION_MODEL     "deepseek-flash"
#define XZ_DEF_SYNC_TOKEN       ""

#endif
