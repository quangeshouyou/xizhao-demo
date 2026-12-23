# case-memory-kit —— 案件长期记忆与检索工具包

面向案件长期记忆的离线检索工具包，来源为犀照自研长期记忆模块（BM25F、实体加权、同义词、时效衰减、MMR、冲突与版本）。

## 工具

| 工具 | 作用 |
| --- | --- |
| `memory_index` | 文档数组 → BM25F 索引 JSON（四字段词频/长度、IDF、平均长度、同义词表、原始文档与 facts） |
| `memory_search` | 查询 → BM25F + 同义词扩展 + 实体精确加权 + 时间衰减 + 归一化 + MMR 去重 → Top-K（含分数构成/命中词/片段） |
| `memory_conflict` | 新旧记忆 facts 冲突检测（同实体同属性不同取值 → 冲突；同值 → 一致） |

纯 Python 标准库、可离线运行。

## 示例

```bash
python tools/memory_index.py --docs docs.json --output index.json
python tools/memory_search.py --index index.json --query "东门 监控 盗窃" --top-k 5 --now 2026-12-23
python tools/memory_conflict.py --existing index.json --new-docs new_docs.json
```

文档 JSON 字段：`id`、`title`、`content`、`entities[]`、`tags[]`、`time`（ISO）、`facts[{entity, slot, value, time}]`（可选）。

## 检索策略说明

- 字段权重：title 3.0 / entities 2.0 / tags 2.0 / content 1.0；BM25 参数 k1=1.5、b=0.75。
- 同义词：查询命中同义词键时扩展同义词（权重 0.6），默认内置常见刑侦同义词表（可传入自定义表合并）。
- 实体加权：查询文本中直接出现文档实体（去空白/大小写、长度≥2）时，分数最多 ×1.5。
- 时效衰减：`0.5 ** (days / half_life_days)`，`half_life_days<=0` 关闭。
- MMR：`λ·score - (1-λ)·max_sim`（字符二元组 Jaccard），`λ=1` 不做多样性去重。
- 冲突检测不自动覆盖任何一方，保留双方取值与来源文档时间并输出人工复核建议。

## 自测

```bash
python tests/test_kit.py
```

10 项用例通过：分词、时间解析与衰减、索引构建、基础检索与分数构成、同义词扩展、实体加权、时效偏好、MMR 多样性、空命中、冲突与一致判定。
