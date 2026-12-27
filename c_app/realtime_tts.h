#pragma once

/* 使用豆包端到端实时语音模型朗读指定文本，返回 "WAV:<base64>" */
int AiTtsRealtime(const char* api_key, const char* voice, const char* text,
                  char* out, int cap, char* err, int ecap);
