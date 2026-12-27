#pragma once
#include <windows.h>

void AiInit(void);
int  AiHasDeepSeek(void);
int  AiHasDoubaoAsr(void);
int  AiHasDoubaoTts(void);

/* 统一对话：文字与语音都走这里（同一套工具、同一套能力） */
int  AiTurn(const char* text, char* out, int cap, char* err, int ecap);
/* 带案件上下文与会话隔离的对话：history 仅按 case_id+channel(+session) 过滤 */
int  AiTurnCase(const char* text, const char* extra_context,
                const char* case_id, const char* channel, const char* session_id,
                char* out, int cap, char* err, int ecap);
/* 主动智能助手：根据界面状态上下文给出一两句主动建议；未配置模型或失败时返回 fallback。 */
int  AiAssistHint(const char* ctx_json, const char* fallback, char* out, int cap);
/* 带界面上下文的统一对话（文字/语音通用） */
int  AiTurnWithUi(const char* text, const char* ui_ctx, char* out, int cap, char* err, int ecap);
/* 清洗模型偶发泄漏的思考过程/元叙述文本（供各模块复用） */
void AiSanitizeMeta(char* s);

/* 语音链路：ASR -> AiTurn -> TTS */
int  AiVoiceTurn(const char* wav_b64, char* transcript, int tcap,
                 char* reply, int rcap, char* audio_b64, int acap,
                 char* err, int ecap);

int  AiTts(const char* text, char* audio_b64, int cap, char* err, int ecap);
int  AiAsr(const char* wav_b64, char* out, int cap, char* err, int ecap);
int  AiAsrWavFile(const char* path, char* out, int cap, char* err, int ecap);
int  AiChatSimple(const char* system, const char* user, char* out, int cap, char* err, int ecap);
/* 低温度 JSON 专用只读 helper：system + 原始 user，复用同一套 HTTP/配置/密钥保护 */
int  AiJsonSimple(const char* system, const char* user, char* out, int cap, char* err, int ecap);
/* 长 JSON 输出：允许调用方指定 max_tokens（监控视频事件聚合/关联推理等） */
int  AiJsonSimpleMax(const char* system, const char* user, int max_tokens, char* out, int cap, char* err, int ecap);

/* 模型角色路由（chat/vision/extract/summary/embedding）：
 * 读取 app_settings.ai_model_<role>，未配置时回退默认模型 ds_model。返回 1 表示命中角色覆写。 */
int  AiModelForRole(const char* role, char* out, int cap);
/* 角色模型解析结果 JSON（含 default 与 overrides，不含密钥） */
char* AiRoleModelsJson(void);
/* 带角色与案件 id 的调用包装：按角色选模型并记入 agent_usage 用量/预算统计 */
int  AiChatSimpleRole(const char* role, const char* case_id, const char* system, const char* user,
                      char* out, int cap, char* err, int ecap);
int  AiJsonSimpleRole(const char* role, const char* case_id, const char* system, const char* user,
                      char* out, int cap, char* err, int ecap);
int  AiJsonSimpleRoleMax(const char* role, const char* case_id, const char* system, const char* user,
                         int max_tokens, char* out, int cap, char* err, int ecap);

/* 统一会话记忆（文字/语音共享） */
void  AiChatLog(const char* role, const char* content, const char* channel);
void  AiChatLogScoped(const char* role, const char* content, const char* channel,
                      const char* case_id, const char* session_id);
char* AiChatHistoryJson(int limit);
char* AiChatHistoryJsonScoped(int limit, const char* case_id, const char* channel, const char* session_id);

/* 设置 */
char* AiSettingsJson(void);              /* malloc'd JSON */
int   AiSetSetting(const char* key, const char* value);
int   AiGetSetting(const char* key, char* out, int cap);
int   AiGetSecret(const char* key, char* out, int cap);
