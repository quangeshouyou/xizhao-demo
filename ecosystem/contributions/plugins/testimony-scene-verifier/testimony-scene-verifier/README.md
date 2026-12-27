# testimony-scene-verifier —— 言景核验：证言 × 3D 现场物理一致性引擎

把证人陈述解析成空间断言（可见性 / 位置 / 距离），用 3D 现场 AABB 几何做视线遮挡、距离与位置推理，并对多份证言互核。纯 Python 标准库、可离线运行（Python 3.9+）。

## 工具

| 工具 | 作用 |
| --- | --- |
| `parse_testimony` | 仅中文语义解析：观察者位置、可见性（看到/没看到）、目标位置、距离（米/厘米/步、定性“很近”），输出断言草稿；可选标注场景名称匹配 |
| `verify_scene` | 核心核验：几何遮挡（15 点采样 + 线段—AABB slab）、距离容差、位置外扩判定，输出 claims / suggestions / cross_exam / summary / clarifications |
| `cross_examine` | 多份证言互核：同一目标可见性相反、或位置声称相距 > 2m 时输出冲突条目 |
| `list_objects` | 列出对象/锚点/房间的 AABB、米制坐标与别名提示，帮助构造场景与核对名称 |

## 输入契约

```json
{
  "case_id": "可选",
  "scene": {
    "name": "案件现场",
    "dims": {"x": 5.2, "y": 3.0, "z": 5.8},
    "objects": [{"id": "door", "name": "门口", "type": "door", "min": [0,0,0], "max": [0.9,2.1,0.2]}],
    "anchors": [{"id": "a1", "label": "血迹", "kind": "blood", "x": 0.12, "y": 0.05, "z": 0.3}],
    "rooms": [{"name": "厨房", "min": [3.0,0,4.5], "max": [5.2,3.0,5.8]}]
  },
  "observer": {"pos": [0.45, 1.6, 0.1], "yaw_deg": 0},
  "testimony": "我站在门口，看到张三蹲在冰箱旁边，离我大约3米。",
  "testimonies": [{"id": "t1", "speaker": "证人A", "text": "..."}]
}
```

- 坐标：对象/房间为米制 AABB（`min`/`max`）；`anchors` 为 `[0,1]` 归一化坐标，按 `dims` 缩放为米（给 `pos` 则视为米制），按 0.15m 小 AABB 参与核验；`dims` 缺省 `{1,1,1}`。
- CLI 每工具支持 `--request req.json`（文件路径或 JSON 字符串）或 `--scene scene.json --testimony "..."`，并支持 `--output-json`。

## 算法要点

1. **解析（纯规则）**：按句号/分号/换行拆分；识别观察者位置（`我站在/坐在/我在/从…望去`）、可见性（否定优先：`没看到/未看到/看不到/看不见`）、目标位置（`<目标>(蹲|站|坐|躺在|靠在|躲在|在)<地点>`，剥离“旁边/附近/里/上/内”等后缀）、距离（`离/距/距离 … N 米|厘米|m|cm|步`，步≈0.7m；`很近/不远处` 为定性）。地点/目标按名称变体 + 同义组（门/门口/入口/房门；窗/窗户/窗边；墙/墙角/墙边）匹配对象/锚点/房间；未匹配则记入 `clarifications` 并判 `unverifiable`。
2. **几何**：观察者眼点取 `observer.pos`；否则取观察者所在地点 AABB 的 x/z 中心 + `y=0.75*dims.y`。目标采样中心 + 8 角点 + 6 面中心（退化取中心）；对每个采样点用 slab 法判断眼点连线是否穿过其它对象 AABB（排除目标自身、观察者所在地点对象、眼点位于其内部的对象及 floor/room 等非遮挡类型）。`visible_ratio` = 可见采样点 / 全部，`blockers` 为遮挡对象名去重排序。
3. **判定**：
   - 可见性 `sees`：`≥0.5` consistent，`≥0.2` questionable，`<0.2` contradicted；`not_sees` 相反；否定断言在实际距离 > 15m 时由 contradicted 降为 questionable。
   - 距离：`tol = max(0.5, 0.3*claimed_m)`，误差 `≤tol` consistent、`≤2*tol` questionable、否则 contradicted；定性“很近”：≤2m consistent、≤4m questionable、否则 contradicted。
   - 位置：目标中心在 place AABB 外扩 0.6m 内 consistent；否则中心距 >1.5m contradicted，否则 questionable。目标未标注/为观察者本人 → unverifiable（“场景未标注该对象，不代表不存在”）。
   - 整体状态取最严重（contradicted > questionable > unverifiable > consistent）；置信度按几何裕度 0.55–0.95，unverifiable 为 0.2。
4. **互核**：同一 target 一份 `sees` 一份 `not_sees`（且均非 unverifiable）→ 冲突；双方均 consistent 判 contradicted，否则 questionable。同一 target 位置声称落在不同地点（场景匹配中心距 >2m，或场景无法同时定位但地名不同）→ 冲突。
5. **汇总**：`score = round(100*(consistent + 0.5*questionable)/max(1,total))`，输出中文摘要与去重澄清项。

## 示例

```bash
python tools/list_objects.py --scene scene.json
python tools/parse_testimony.py --testimony "我站在门口，看到张三蹲在冰箱旁边，离我大约3米。"
python tools/verify_scene.py --scene scene.json --testimony "我站在门口，看到张三蹲在冰箱旁边，离我大约3米。"
python tools/verify_scene.py --request req.json --output-json out.json
python tools/cross_examine.py --request multi_req.json
```

## 自测

```bash
PYTHONIOENCODING=utf-8 python -X utf8 tests/test_kit.py -v
```

31 项用例：解析（观察者位置、否定、距离单位、定性距离、别名后缀、多句拆分、无断言、观察者变体）、遮挡几何（有墙矛盾、无遮挡一致、局部遮挡存疑、否定断言、远距离降级、锚点缩放与眼点）、距离容差（一致/存疑/矛盾/缺观察者）、位置断言（一致/存疑/矛盾/未标注/缺地点）、互核（可见性冲突、位置冲突、无冲突）、summary/score、list_objects、parse_testimony、四工具 CLI round-trip。

## 边界与局限

- 规则解析覆盖常见中文陈述句式，复杂倒装、多重嵌套指代、方言表述可能漏识别（会如实返回 `unverifiable` 而非猜测）。
- 3D 现场简化为轴对齐包围盒（AABB），不处理曲面、透明玻璃、动态遮挡与人体姿态；`yaw_deg` 仅作记录，可见性按 360° 视线几何判定。
- 锚点小 AABB 边长固定 0.15m；观察者眼点在缺少 `observer.pos` 时取地点中心与 `0.75*dims.y`，可能与真实站位有偏差。
