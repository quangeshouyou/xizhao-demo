# surveil-video-analysis-kit —— 监控视频线索分析工具包

面向监控视频研判的离线工具包，来源为犀照自研监控视频智能分析模块（元信息探测、智能抽帧与拼图、OSD 归一、跨视频碰撞、线索缓存）。

## 工具

| 工具 | 作用 | 依赖 |
| --- | --- | --- |
| `video_probe` | 内置 MP4/MOV 容器解析（时长/轨道/分辨率/编码 fourcc），可选 ffprobe 补充 | 纯标准库（ffprobe 可选） |
| `osd_time_normalize` | 识别 OSD 文本中的多格式时间戳，归一化 ISO/epoch，检测倒退/间隔/重复 | 纯标准库 |
| `cross_video_collide` | 跨视频事件碰撞：时间重叠/窗口 + 目标归一化一致 + 区域一致 → 置信分与依据 | 纯标准库 |
| `frame_select_plan` | 抽帧计划：时间比例（默认 5 点）/ 均匀 / 指定时间窗，输出时间点与建议文件名 | 纯标准库 |

## 示例

```bash
python tools/video_probe.py --input cam1.mp4
python tools/osd_time_normalize.py --input osd_lines.txt --gap-s 5
python tools/cross_video_collide.py --events events.json --window-s 60 --min-score 0.4
python tools/frame_select_plan.py --duration 120 --frames 5 --mode ratio --prefix cam1
```

事件 JSON 示例：

```json
[
  {"id": "e1", "video": "cam1", "start": "2026-12-20 14:00:00", "end": "2026-12-20 14:00:20",
   "target": "京A·12345", "region": "东门", "event": "进入"},
  {"id": "e2", "video": "cam2", "start": "2026-12-20 14:00:25", "end": "2026-12-20 14:00:45",
   "target": "京a12345", "region": "东门", "event": "进入"}
]
```

## 约定与边界

- 目标归一化会忽略空格、`·`、`-` 等并转大写（如 `京A·12345` 与 `京a12345` 视为同一目标）。
- 只比较来自不同视频的事件对；同一视频内事件不产生碰撞对。
- OSD 时间无时区信息，按 UTC 计算 epoch（输出 `timezone_note` 提醒人工统一时区）。
- 跨视频碰撞分数只表示时空与标识相似度，作为线索排序依据，不构成同一人的结论。

## 自测

```bash
python tests/test_kit.py
```

7 项用例通过：MP4 容器探测（时长/轨道/编码/分辨率/坏文件）、OSD 多格式解析与倒退/间隔跳变、跨视频碰撞配对与窗口过滤、抽帧计划（比例/均匀/时间窗）。
