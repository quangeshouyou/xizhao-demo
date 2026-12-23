#pragma once

/* 豆包实时语音识别（Realtime ASR）流式客户端接口。
 * 协议：wss://openspeech.bytedance.com/api/v3/speech-to-text/realtime
 * 音频：PCM 16kHz / 16bit / mono / 小端。 */

typedef void (*AsrRtCallback)(const char* text, int is_final, void* user);

/* 启动一个流式识别会话；成功 1。api_key 可为 NULL（回退环境/调用方另传） */
int AsrRtStart(const char* api_key, const char* model, int silence_ms,
               AsrRtCallback cb, void* user, char* err, int ecap);
/* 追加 PCM：16k/16bit/mono 小端；成功 1 */
int AsrRtAppend(const void* pcm, int bytes, char* err, int ecap);
/* 停止并清理会话（可重复调用） */
void AsrRtStop(void);
