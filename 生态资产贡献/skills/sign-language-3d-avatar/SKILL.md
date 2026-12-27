---
name: sign-language-3d-avatar
description: "手语 3D 数字人（句子级手语译写与演示）：把中文句子/段落按聋人通用手语语序转写为 gloss 序列（时间/地点等话题前置、主语-宾语-动词、虚词省略、疑问/否定/强调表情标记、人名地名用拼音指语），驱动 3D 二次元数字人逐词连续手语演示（动作库优先、拼音字母指语回退、引擎文本兜底），并支持双向链路（手语识别/语音/文字 → 大模型理解 → 文字 + 全双工实时语音回复）。Use when 需要把文字或语音转成手语语序、驱动 3D 数字人打手语、与听障人士双向沟通、或校验/导入手语词典。Do NOT use for 声称替代官方通用手语标准、在不加载 3D 引擎时伪造手语演示、或用系统 TTS 播报。"
version: 1.0.0
display_name: "手语 3D 数字人（句子级手语译写与演示）"
tags: ["sign-language", "3d-avatar", "accessibility", "gloss", "fingerspell", "手语", "数字人", "无障碍", "犀照", "闻简"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 手语 3D 数字人（句子级手语译写与演示）

把**中文句子/段落**按聋人通用手语语序转换为 gloss 序列，驱动 **3D 二次元数字人**逐词连续手语演示，并为听障人士提供**双向沟通**能力。来源于犀照（Windows/鸿蒙电脑）与闻简（手机）已落地的自研实现：`sign_sentence.js`（句子级引擎）、`sign_sentence_data.js`（36 个高频刑侦/应急词 3D 动作扩展）、`sign_dict_admin.js`（词典导入/校验）、`/sign/lang`（大模型译写接口）、闻简 `SignTalkPage` / `SignDialoguePage`。

## 何时使用

- 把一句话/一段话转为**手语语序 gloss**，交给 3D 数字人演示；
- 与听障人士沟通：手语识别 / 语音 / 文字 → 大模型语义 → 文字 + 全双工实时语音 + 3D 整句手语；
- 校验/导入手语词典（8202 公开词目基础，支持导入 8214 授权词表或自定义词表）；
- 校验大模型返回的 gloss 是否符合约定 schema。

不适用：声称提供官方标准手语动作库；在未加载 3D 引擎/未就绪时假装完成了演示；使用系统 TTS（本项目语音一律走全双工实时语音）。

## 接口契约：`POST /sign/lang`（只读计算）

请求：`{"text": "中文句子/段落（UTF-8 ≤ 1000 字节）", "case_id": "可选", "options": {"max_tokens": 4096}}`

成功响应：
```json
{
  "ok": true, "tool": "sign_lang", "text": "…",
  "gloss": [
    {"word": "明天", "source": "明天", "type": "sign", "emotion": "neutral", "note": ""},
    {"word": "东门", "source": "东门", "type": "name", "emotion": "neutral", "note": "地点前置"}
  ],
  "expression": "emphasis",
  "word_count": 18, "sign_count": 15, "fingerspell_count": 0,
  "summary": "…", "unsupported": [], "warnings": [], "ai_enhanced": true,
  "requires_human_review": false
}
```
错误：`{"ok": false, "tool": "sign_lang", "code": "BAD_REQUEST|NO_INPUT|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR", "message": "…"}`。

C 侧约束：word trim/去控制符/64B 截断、纯标点过滤、type∈sign|fingerspell|number|name|unknown、emotion∈neutral|question|negation|emphasis（非法归一）、source 必须是原文连续子串否则清空、gloss 上限 40、解析失败以 `max_tokens=8192` + 压缩提示重试 1 次、仍失败透明报错（不编造、不降级词典）。

## 手语语序规则（写入大模型提示）

1. 话题前置：时间、地点等先于主句；疑问句/否定句用 `expression` 标记（question/negation），必要时 `emotion` 标在对应词上；
2. 基本语序：主语 → 宾语 → 动词；省略“的/了/吗/呢/把/被”等虚词与量词助词；
3. 人名、地名、专有名词、无对应手语词的用 `type: "fingerspell"`（需要提供拼音做字母指语）；
4. 数字用 `type: "number"`（如“9 点”）；
5. `unknown` 用于无法手语表达的片段，并写入 `unsupported`；
6. 不得增删或编造原意；`source` 保留对应原文片段以便追溯。

## 3D 数字人演示策略（`sign_sentence.js` / `XZSignSentence`）

- `requestGloss(text, opts)` 调用 `/sign/lang`（真实错误透明返回，绝不假成功）；
- `plan(gloss, opts)` 纯逻辑生成播放计划：对每个词按顺序选择 `action`（词库动作模板，含 `sign_sentence_data.js` 的 36 个高频刑侦/应急词扩展：救命/危险/身份证/电话/地址/时间/受伤/血/刀/车/钱/偷/抓/跑/监控/证据/法院/律师/看守所/嫌疑/受害/安全/手机/钱包/抢/打架/诈骗/护照/证人/现场…）→ `fingerspell`（无动作但有拼音时转字母指语）→ `text`（交给引擎 `playText` 做词典/分词回退）→ `skip`（unknown）；
- `playSentence(textOrGloss, opts)` 顺序驱动 `XZSignAvatar.playWord/playText`，支持 `speed/stop/onEvent`，发出 `gloss/plan/word/emotion/played/skip/done/error` 事件；按 `emotion` 字符串设置表情（若 3D 引擎有表情接口）并始终发出 emotion 事件供字幕提示；
- 无 avatar/无引擎/网络失败/空 gloss/全部 unknown 返回明确 `ok:false` 错误码，不静默成功；不生成语音/TTS（语音由全双工实时语音模块负责）。

## 双向沟通链路（闻简 SignTalkPage / SignDialoguePage）

- 文字/语音 → `/sign/lang` → 3D 整句手语（逐词字幕 + 表情标记）；
- 手语识别（本地 HandLandmarker + 手势/手语词典驱动）→ 大模型语义理解 → 文字 + 全双工实时语音回复 → 回复文本再转 3D 整句手语；
- `/sign/lang` 不可用时：**如实显示错误**，可选“本地分词演示（未经大模型语序重组）”并明确标注来源。

## 词典管理与校验

- 基础词典：8202 条公开通用手语词目（`sign_dictionary_data.js`，标注公开子集 `isComplete=false`）；可导入 8214 授权词表或自定义词表；
- `sign_dict_admin.js`：JSON/CSV 导入（引号/换行/BOM 兼容）、去重（批内/与现有）、覆盖/合并、localStorage overlay 回放、校验报告（重复/缺拼音/拼音非法字符/过长/乱码）、导出 JSON/CSV 与校验报告；
- 本 skill 配套插件 **sign-language-3d-kit** 提供 3 个离线校验工具（见下）。

## 工具（插件 sign-language-3d-kit）

```bash
python tools/validate_gloss.py --gloss '{"gloss":[{"word":"明天","type":"sign","emotion":"neutral"}]}'
python tools/fingerspell.py --word 东门 --pinyin dongmen
python tools/dict_validate.py --dict words.csv --format csv
```

## 护栏与限制

- 手语 gloss 与 3D 示意动作为辅助参考，须以**通用手语规范**为准；
- 指语回退需要拼音（系统不内置完整中文→拼音词典）；
- 手语识别依赖已绑定/示教的词模板；模板为空时明确提示“未绑定不猜测”；
- 不输出定罪/量刑结论；不把“未找到动作”说成成功演示；不静默降级为 TTS。

## 2026-12-27 更新
- 3D 数字人全屏显示：手语交流/无障碍双向对话页 3D 舞台放大并支持「全屏/还原」（全屏时隐藏其余面板、数字人铺满整屏，相机按画布比例自适应、支持横竖屏）。
- 内置手语识别模板（纯本地、无 API、实时 ~6–10ms/段）：31 个常用词整词标准动作模板（你好/谢谢/请/对不起/再见/是/不是/帮助/我/你/要/不要/可以/不可以/水/吃饭/疼/痛/医院/报警/警察/名字/多少/哪里/请慢一点/手语翻译/没事/早上好/需要/不明白/欢迎）；26 个拼音手指字母（指语）模板 + 词典全量 8202 词拼音索引：任意词典词可用手指字母拼写识别并给出候选词（可点选回传），不自动瞎猜；仍支持手势模板校准扩充。
- 语义层：/sign/lang 与手语动作均可被统一语义入口调用（intent 命令 sign.lang 等；多能力顺序编排可用）。
