# scene-semantic-kit —— 3D 场景语义操控工具包

把自然语言现场指令解析为结构化 3D 场景动作并在场景对象图上真实执行、逐步留痕。来源为犀照自研 3D 场景语义交互层（文字/语音指认、空间指代、物证锚点绑定）。

## 工具

| 工具 | 作用 |
| --- | --- |
| `parse_scene_command` | 中文指令 → 动作计划：动作、目标（房间/对象/类型/楼层/“X的Y”）、参数、否定、多动作拆分、澄清提示 |
| `apply_scene_actions` | 在场景 JSON 上执行动作，返回修改后场景 + 命中/未命中 + 时间戳前后审计 |
| `summarize_scene` | 场景状态汇总（可见/隐藏/高亮/半透明/物证标记/聚焦选区/按房间分布）与中文摘要 |

纯 Python 标准库、可离线运行。

## 支持的动作

- `highlight` 高亮（可带颜色）、`hide` 隐藏、`show` 显示、`solo` 只显示
- `focus` 聚焦/飞到、`opacity` 透明度（30%/百分之四十/半透明）
- `mark` 标记物证（对象或区域，可绑定证据编号/标签/备注）、`unmark` 取消标记
- `clear_highlight` 清除高亮、`reset` 复位显示状态（保留物证标记）
- `screenshot` / `measure` / `orbit` / `bookmark`：记录为交由 3D 查看器执行的动作

## 示例

```bash
python tools/parse_scene_command.py --text "把厨房的冰箱高亮"
python tools/parse_scene_command.py --text "先高亮电视再隐藏沙发然后标记电视为物证"
python tools/apply_scene_actions.py --scene scene.json --command "标记玄关为物证" --label "门锁痕迹"
python tools/summarize_scene.py --scene scene_out.json
```

场景 JSON 约定：

```json
{
  "name": "现场名称",
  "rooms": [{"id": "r1", "name": "厨房", "floor": 1}],
  "objects": [{"id": "o1", "name": "冰箱", "type": "家电", "room": "厨房", "floor": 1}],
  "markers": [],
  "camera": {},
  "selection": null
}
```

## 约定与边界

- 多目标条件为 AND 关系（如“二楼的卧室”= 楼层 2 且房间为卧室）；对象未显式标注 `floor` 时从其所属房间继承。
- 指令缺少目标/参数时不静默猜测：返回 `needs_clarify=true`、`missing` 与中文澄清提示。
- 所有执行都写入审计（时间戳、动作、目标、命中对象前后状态），未匹配到对象时如实记录 `unmatched`。
- `reset` 只复位显示/高亮/透明度/聚焦，不删除物证标记（取消标记需显式指令）。

## 自测

```bash
python tests/test_kit.py
```

13 项用例全部通过：解析（房间对象、类型、物证标记、聚焦、楼层、透明度、多动作、否定、澄清）、执行（高亮审计、隐藏家具、对象/区域标记与取消、聚焦/透明度/只显示/复位、连续动作、查看器动作、汇总）。
