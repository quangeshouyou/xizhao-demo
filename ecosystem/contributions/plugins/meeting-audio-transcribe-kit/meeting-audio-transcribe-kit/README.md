# meeting-audio-transcribe-kit（会议音轨提取与转写工具包）

openJiuwen Agentic Hub Plugin（`runtime.type: tools`）。把犀照桌面端「会议/审讯 → 会议音轨提取（支持音频/视频）」
与闻简 HarmonyOS 端原生音轨提取（`extractWav` 解码 PCM WAV 直喂 ASR）的成熟能力沉淀为可复用工具。

## 工具

| 工具 | 入口 | 说明 |
| --- | --- | --- |
| `extract_audio_wav` | `tools/extract_audio.py` | 音频/视频 → 16kHz 单声道 16-bit PCM WAV。WAV 纯标准库（解析 PCM16/float32、混单声道、线性重采样）；视频/压缩音频用 ffmpeg（`FFMPEG_PATH` → `imageio_ffmpeg` → PATH） |
| `transcribe_wav` | `tools/transcribe_audio.py` | WAV(base64) POST 到犀照后端 `/voice/asr`（豆包 ASR），返回转写文本；需 `X-Sync-Token` |
| `meeting_audio_transcribe` | `tools/meeting_audio_transcribe.py` | 一键管线：抽轨 + 转写，输出 `{ok, text, chars, duration_sec, engine}`，供智能体写入会议/审讯转写（`meeting.addUtterance`） |

## 用法

```bash
python tools/extract_audio.py --input 会议录像.mp4 --output meeting16k.wav
python tools/transcribe_audio.py --wav meeting16k.wav --base-url http://127.0.0.1:8766 --token <X-Sync-Token>
python tools/meeting_audio_transcribe.py --input 讯问录音.m4a --base-url http://127.0.0.1:8766 --token <X-Sync-Token>
```

## 自测

```bash
python tests/test_kit.py
```

纯标准库；转写用本地 mock `/voice/asr` 校验握手（令牌校验、base64 RIFF 上传、文本解析）。
