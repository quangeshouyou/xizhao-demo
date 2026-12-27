# spacetime-reachability-kit

时空可达性核验工具（纯 Python 标准库、可离线运行）。来源于犀照自研时空可达性推理引擎（`/spacetime/check`），与跨镜轨迹串联（`/crosscam/link`）配套使用。

## 判定规则

- 同一主体的事件按时间升序比较相邻对：`required_mps = distance_m / max(1, time_gap_s)`；
- `required <= walk_mps` → `feasible`（步行）；`<= jog_mps` → `tight`（慢跑）；`<= run_mps` → `tight`（奔跑）；`<= drive_mps` → `tight`（驾车）；`> drive_mps` → `impossible`；时间或位置未知 → `unknown`；`time_gap <= 0 且 distance > 0` → `impossible`（同刻异地）；
- 位置解析：`pos`（[x,y,z] 或 {x,y,z}）优先 → `place` 匹配 `scene.objects`（id/name，AABB 中心）→ `scene.anchors`（归一化坐标 × dims）；
- 时间格式：`YYYY-MM-DD HH:MM:SS` / `YYYY-MM-DDTHH:MM:SS` / `YYYY/MM/DD HH:MM:SS` / `HH:MM:SS`（同一天）；
- 多主体同现：不同主体事件位置相同（同对象或距离 ≤ same_place_radius）且 |Δt| ≤ coincide_window_s（或 `end` 区间相交）合并为组（最多 12 组）。

## 用法

```bash
python -X utf8 tools/reachability.py --request req.json
python -X utf8 tools/reachability.py --events '[{"id":"e1","subject":"张三","time":"2026-12-20 21:00:00","pos":[0,0,0]},{"id":"e2","subject":"张三","time":"2026-12-20 21:05:00","pos":[300,0,0]}]'
```

## 自测

```bash
PYTHONIOENCODING=utf-8 python -X utf8 tests/test_kit.py -v
```

## 限制

结果为几何/速度约束的辅助推断（假设直线距离、固定速度阈值），不等于真实道路通行时间；未知位置/时间按 `unknown` 返回，不猜测；须人工复核。

## 2026-12-27 更新
- 已接入犀照统一语义层：intent 命令 `spacetime.check` 与同名数据动作，可被一句话直接触发；支持多能力顺序组合（如“做时空轨迹核验和待补证据分析”一次执行两项）。
- 与犀照最新主线同步复核：模块 2026-12-27 全量审查修复（越界/OOM 释放等），回归通过。
