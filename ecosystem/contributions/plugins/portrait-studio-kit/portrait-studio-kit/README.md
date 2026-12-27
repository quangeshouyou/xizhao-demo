# portrait-studio-kit · 刑侦模拟画像室工具包

面向刑侦**模拟画像**与**目击证人沟通**的离线结构化工具包（纯 Python 标准库，可离线运行）。源自犀照/闻简自研「模拟画像室」（三端：Windows 桌面、鸿蒙电脑版、闻简手机端，含真实 3D 人像 Three.js 引擎、本地离线写实扩散引擎与全流程跨模块联动）。

## 工具

| 工具 | 作用 |
| --- | --- |
| `tools/portrait_features.py` | 特征校验/归一/口述确定性关键词抽取：嫌疑人/车辆/物证/现场四类；输出规范特征、未知取值提示、完整度评分与中文摘要 |
| `tools/portrait_prompt.py` | 把结构化特征编译为照片级写实提示词（英文正向 + 负向词），兼容 SD1.5 Realistic Vision 与通用文生图服务 |
| `tools/portrait_3d_map.py` | 特征→真实 3D 人像驱动映射：MakeHuman CC0 网格/真实皮肤/眼球/毛发/服装 + 性别/年龄/表情形变目标 + 配饰，输出可直接传 `XzPortrait3D.update` 的载荷 |
| `tools/scene_entities.py` | 现场实体结构校验（最多 12 实体）与中文画面方位→归一化 [x,z] 坐标 / 尺度 / 包围盒尺寸 |
| `tools/portrait_payload_check.py` | 保存入库预检：字段合法性、PNG 魔数与尺寸/SHA-256、体积与敏感信息（手机号/身份证号）提示 |

## 示例

```bash
python tools/portrait_features.py --target-type suspect --text "男，三十多岁，圆脸，短发偏分，浓眉，黑框眼镜，穿深蓝色夹克"
python tools/portrait_prompt.py --target-type suspect --features '{"gender":"男","hair_style":"短发","glasses":"黑框眼镜","clothing_top":"深蓝色夹克"}'
python tools/portrait_3d_map.py --features '{"gender":"女","age_range":"60岁以上","hair_style":"长发","clothing_style":"西装","expression":"微笑"}'
python tools/scene_entities.py --scene '{"time_of_day":"夜晚","entities":[{"role":"嫌疑人","kind":"suspect","name":"甲","position":"画面左侧中景","action":"持刀威胁"}]}'
python tools/portrait_payload_check.py --payload '{"case_id":"c1","target_type":"suspect","name":"甲","features":{},"png_b64":""}'
```

## 测试

```bash
python -m unittest tests/test_portrait_kit.py -v
```

## 与完整系统对接

- 犀照后端 `/portrait/*`：`ai_features`（口述→结构化）、`ai_image`/`ai_refine`（写实画像）、`scene_recon`（现场还原）、`save`（保存画像并写入案件证据链 SHA-256+保管链+审计）、`list`/`get`/`delete`/`config`。
- 真实 3D 人像资产（MakeHuman CC0，17MB+）：`real_human.glb`（41 mesh，含人口学/表情形变目标与真实贴图）与 `scene_person.glb`；3D 引擎与图示卡片选择器位于犀照前端 `innov_portrait3d.js` / `innov_portrait_picker.js`，闻简手机端通过 ArkWeb `rawfile/portrait3d` 同源运行。
- 画像成果真实联动：言景核验（画像现场实体构造 3D 现场对象）、动态还原/现场重演（角色/事件/依据）、推演沙盘（模拟画像核对支持/反对项与报告）、蜂群研判/全能中枢/主动研判、多 Agent 编排工具与 3D 现场标记。

## 说明与限制

- 关键词抽取为确定性规则，不调用大模型；复杂口语可结合犀照后端大模型解析。
- 模拟画像与 AI 生成内容仅作办案辅助参考，不构成鉴定意见，须经办案人员依法核实。
- 开源仓库：https://github.com/quangeshouyou/xizhao-demo ｜ https://atomgit.com/xiangdanglan/xizhao-demo
