#ifndef XZ_SIGNLANG_H
#define XZ_SIGNLANG_H

/* 犀照 · 手语句子级 3D 数字人引擎（中文句子 → 真实大模型手语语序 gloss → 3D 数字人连续演示）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /sign/lang
 *   只读计算：不写数据库、不写文件、不访问 DB（本模块不 include db.h，也不做任何 SQL）。
 *   主线程可用 HandleJsonComputeHttp(..., XzSignLang, "手语译写失败") 同构接入，并对 viewer 放行。
 *
 * 入口：char* XzSignLang(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败时同时写 err（err 可为 NULL）。
 *
 * 请求 JSON：
 *   {
 *     "text": "必填：中文句子/段落（UTF-8 字节数上限 1000；超过返回 BAD_REQUEST，不截断）",
 *     "case_id": "可选：案件 id（仅用于模型角色路由/用量记账，不访问案件数据）",
 *     "options": { "max_tokens": 4096 }   // 可选：首次调用 max_tokens，缺省 4096，
 *                                         // 夹取范围 512..8192；重试固定 8192
 *   }
 *
 * 行为：
 *   1) 空 / 纯空白 text -> NO_INPUT；非法 JSON / 缺 text / text 非字符串 /
 *      case_id 非字符串 / text 超过 1000 字节 -> BAD_REQUEST。
 *   2) 调用真实大模型 AiJsonSimpleRoleMax("chat", case_id, sys, user, max_tokens, ...)：
 *      将中文转换为【中国通用手语语序】的 gloss 序列（时间/地点等话题前置、主语-宾语-动词、
 *      省略“的/了/吗”等虚词、疑问/否定用表情/标记表达；人名地名专用词用指语或保留原词；
 *      数字归一化；不遗漏原意、不编造内容）。
 *      要求严格 JSON：{"gloss":[{"word","source","type","emotion","note"}],
 *        "expression","summary","unsupported":[...]}，
 *      type∈sign|fingerspell|number|name|unknown，emotion∈neutral|question|negation|emphasis。
 *   3) C 侧校验与清洗（反幻觉）：
 *      - word：trim、去控制字符、UTF-8 安全截断到 64 字节；为空或仅标点的项过滤掉；
 *      - type 非法归一为 sign；emotion 非法归一为 neutral；
 *      - source：trim、截断 120 字节；非空但不在原文中（非连续逐字子串）则清空并记 warning；
 *      - note：截断 160 字节；
 *      - gloss 最多 40 项，超出截断并记 warning；
 *      - unsupported 最多 10 项，每项截断 120 字节；
 *      - 清洗后 gloss 为空 -> 视为无效模型返回（触发重试/LLM_INVALID_JSON）。
 *   4) 解析失败 / 截断 / 清洗后无有效 gloss：自动用 max_tokens=8192 + 压缩提示重试 1 次；
 *      仍失败透明返回 LLM_INVALID_JSON；模型未配置/缺失 -> LLM_UNAVAILABLE；
 *      调用网络/上游失败 -> LLM_ERROR。不降级规则假装成功。
 *
 * 成功返回（malloc，调用方 free）：
 *   {
 *     "ok": true, "tool": "sign_lang",
 *     "text": "清洗后的原文（trim）",
 *     "gloss": [{"word","source","type","emotion","note"}],
 *     "expression": "neutral|question|negation|emphasis",   // 模型顶层 expression 归一；缺失时取首个非 neutral 项 emotion
 *     "word_count": N,          // gloss 项数
 *     "sign_count": N,          // type=sign 的项数
 *     "fingerspell_count": N,   // type=fingerspell 的项数
 *     "summary": "一句话说明",
 *     "unsupported": ["无法手语表达的原文片段"],
 *     "warnings": ["..."],      // 重试/截断/过滤/source 清空等
 *     "ai_enhanced": true,
 *     "note": "手语译写为辅助参考，须以通用手语规范为准",
 *     "requires_human_review": bool
 *       // 定义：存在 unsupported 项、type=unknown 项或 warnings 非空时为 true，否则 false
 *   }
 * 失败返回：
 *   {"ok":false,"tool":"sign_lang",
 *    "code":"BAD_REQUEST|NO_INPUT|LLM_UNAVAILABLE|LLM_INVALID_JSON|LLM_ERROR",
 *    "message":"中文错误说明"}
 *
 * 限制：手语译写仅作辅助参考；gloss 条数上限 40；原文上限 1000 UTF-8 字节；
 *       不访问数据库、不保存历史、不生成语音、不修改任何全局状态。
 * 兼容：C99 / OHOS clang（无多字节字符常量、无 Windows-only API；除入口外全部 static）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzSignLang(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_SIGNLANG_H */
