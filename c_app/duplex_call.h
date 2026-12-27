#pragma once

/* 豆包 Seeduplex 全双工实时通话模块接口。
 * 协议：wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue
 * 输入：PCM 16kHz / 16bit / mono；输出：PCM s16le 24kHz / 16bit / mono。 */

#define DUPLEX_NONE 0
#define DUPLEX_USER_TEXT 1      /* 用户语音转写（is_final 标志） */
#define DUPLEX_ASSISTANT_TEXT 2 /* 助手文本（is_final 标志） */
#define DUPLEX_AUDIO 3          /* 助手音频 PCM 16bit 24k mono，data/len 有效 */
#define DUPLEX_ERROR 4
#define DUPLEX_TOOL_CALL 5     /* 模型请求工具调用：text 为 JSON 数组 [{call_id,name,arguments}] */

typedef struct {
    int type;
    int is_final;
    char text[4096];
    unsigned char* data;  /* DUPLEX_AUDIO 时为 malloc 的 PCM，调用方 free */
    int len;
} DuplexEvent;

/* 建立会话并启动接收线程；成功返回 1，失败返回 0 并写入 err */
int  DuplexStart(const char* api_key, const char* voice, const char* instructions, char* err, int ecap);
/* 追加麦克风 PCM（16k/16bit/mono 小端）；成功返回 1 */
int  DuplexAppend(const void* pcm, int bytes, char* err, int ecap);
/* 取一个事件；返回 1=有事件，0=暂无，-1=会话已结束 */
int  DuplexPoll(DuplexEvent* ev);
/* 发送文本让模型朗读（用于把 DeepSeek 的答复交给实时语音） */
int  DuplexCommitText(const char* text, char* err, int ecap);
/* 结束本轮用户音频并请求模型回复（服务端未自动响应时使用） */
int  DuplexCommitAudio(char* err, int ecap);
int  DuplexRequestResponse(char* err, int ecap);
/* 回传工具调用结果（conversation.item.create, role=tool） */
int  DuplexToolResult(const char* call_id, const char* result, char* err, int ecap);
/* 取消当前模型回复（用户打断播报时调用，对应 response.cancel） */
int  DuplexCancelResponse(char* err, int ecap);
/* 停止并清理会话，可重复调用 */
void DuplexStop(void);
