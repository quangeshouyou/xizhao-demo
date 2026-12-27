#pragma once
/* 犀照·闻简声纹与多模态身份候选后端。
 * 监听 0.0.0.0，默认端口 8768，JSON 接口（音频为 WAV base64）。
 * 声纹注册/比对与说话人分离均由 scripts/voice_analyze.py 真实计算；
 * AI/人脸/视觉调用失败或未配置时如实返回 unavailable，绝不伪造。
 * 所有相似度仅为候选，需人工确认，不构成同一性鉴定结论。 */

#ifdef __cplusplus
extern "C" {
#endif

/* 启动服务。port<=0 使用 8768。成功返回 1；失败返回 0 并写 err。 */
int  VoiceIdentityApiStart(int port, char* err, int ecap);

/* 停止服务；可重复调用。 */
void VoiceIdentityApiStop(void);

/* 1 表示正在运行。 */
int  VoiceIdentityApiRunning(void);

#ifdef __cplusplus
}
#endif
