/* xz_voice.h - 鸿蒙原生声纹分析（等价 c_app/scripts/voice_analyze.py） */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 运行声纹分析，返回与 voice_analyze.py stdout 一致的 JSON 字符串（调用方 free）。
 *   mode          : "enroll" 或 "analyze"（大小写不敏感）
 *   wav_path      : UTF-8 路径，16-bit PCM WAV
 *   profiles_path : UTF-8 路径，analyze 模式下的档案 JSON（enroll 可为 NULL）
 * 失败时同样返回 {"ok":false,"error":"..."} 形式的合法 JSON，不返回 NULL。 */
char* XzVoiceRunJson(const char* mode, const char* wav_path, const char* profiles_path);

#ifdef __cplusplus
}
#endif
