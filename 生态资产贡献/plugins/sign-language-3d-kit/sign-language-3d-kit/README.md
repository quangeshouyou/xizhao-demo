# sign-language-3d-kit

手语 3D 数字人（犀照/闻简）配套离线校验工具集，纯 Python 标准库、可离线运行。

## 工具

| 工具 | 作用 |
|---|---|
| `tools/validate_gloss.py` | 校验中文→手语 gloss JSON（schema/type/emotion/长度/计数） |
| `tools/fingerspell.py` | 拼音 → 字母指语序列（归一 + 非法字符校验） |
| `tools/dict_validate.py` | 手语词典 JSON/CSV 导入校验（重复/缺拼音/非法字符） |

## 示例

```bash
python -X utf8 tools/validate_gloss.py --gloss '{"gloss":[{"word":"明天","type":"sign","emotion":"neutral"},{"word":"东门","type":"name","emotion":"neutral"}]}'
python -X utf8 tools/fingerspell.py --word 东门 --pinyin dongmen
python -X utf8 tools/dict_validate.py --dict 'word,pinyin\n谢谢,xiexie\n帮助,bangzhu\n谢谢,xiexie' --format csv
```

## 自测

```bash
PYTHONIOENCODING=utf-8 python -X utf8 tests/test_kit.py -v
```

## 来源

对应犀照/闻简自研实现：`/sign/lang`（大模型手语语序译写）、`sign_sentence.js`（句子级 3D 数字人演示引擎）、`sign_sentence_data.js`（36 个高频刑侦/应急词动作扩展）、`sign_dict_admin.js`（8202 词词典导入/校验/导出）。所有工具仅做数据校验，不替代通用手语规范，requires_human_review 语义见 skill `sign-language-3d-avatar`。

## 2026-12-27 更新
- 配合闻简手语能力升级：手语交流/无障碍对话页 3D 数字人支持全屏显示；本地手语识别内置 31 个常用词整词标准动作模板 + 26 个拼音手指字母（指语）模板与词典 8202 词拼音索引，任意词典词可经手指字母拼写识别并给出候选词（全本地、无 API、实时）。
- 既有 3 个工具（validate_gloss / fingerspell / dict_validate）保持不变并复核通过。
