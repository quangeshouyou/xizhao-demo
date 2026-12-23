/* cite_verify.h - 犀照「确定性证据引用校验内核」独立模块
 *
 * 对标 Nuix / OpenHansken 的“答案结论必须可回链证据，无引用降级/拒答”原则。
 * 本模块不依赖数据库，输入为调用方（后续由 db 组装）传入的 JSON 文本：
 *
 * {
 *   "case_id": "...",
 *   "auto_extract": true,                 // 可选，顶层默认 true（claim 级可覆盖）
 *   "evidence":    [{"id":"EV-1","code":"EV-T1","description":"..."}],
 *   "documents":   [{"id":"D1","title":"..."}],
 *   "utterances":  [{"id":"u1","text":"..."}],
 *   "annotations": [{"id":"A1","label":"...","evidence_id":"EV-1"}],
 *   "claims":      [{"id":"c1","text":"嫌疑人于3月2日到案",
 *                    "refs":["EV-1","u1"],
 *                    "kind":"decision|action|fact|general"}]
 * }
 *
 * refs（以及文本中抽取到的编号）可指向 evidence.id / evidence.code /
 * document.id / utterance.id / annotation.id。缺失或不存在的引用会被明确标记。
 *
 * 约定：
 *   - 返回的字符串均由 malloc 分配，调用方使用 free() 或 CiteFree() 释放。
 *   - CiteExtractRefs 失败返回 NULL，并在 err_out（若非 NULL）给出可读错误。
 *   - CiteVerifyClaims / CiteSanitizeReply 始终返回 JSON 字符串；输入非法时
 *     返回 {"ok":0,"error":"..."}。
 *   - 所有分数均为真实计算结果（UTF-8 中文/英文 token/ngram 覆盖率），
 *     不编造引用：没有线索时 candidates 为空数组。
 */
#ifndef XIZHAO_CITE_VERIFY_H
#define XIZHAO_CITE_VERIFY_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 从结论文本中自动抽取引用线索。
 * 线索来源：
 *   1) [ref:xxx] 标记           -> method "marker"
 *   2) 证据编号模式 EV-xxx、A####-###、#123 及 evidence.code 字面量
 *                               -> method "code"
 *   3) 与各来源文本（evidence.description / document.title /
 *      utterance.text / annotation.label）的 token/ngram 覆盖率 > 0.35
 *                               -> method "overlap"（score 为覆盖率 0..1）
 * 仅输出能解析到输入索引中实体的线索，不存在的编号不列为候选（不编造）。
 * 输出：{"candidates":[{"ref_id","ref_type","score","method"}]}
 * 失败返回 NULL，err_out（若非 NULL）为 malloc 字符串。 */
char* CiteExtractRefs(const char* input_json, const char* claim_text, char** err_out);

/* 逐条校验 claims：
 *   - refs 存在性检查：不存在的引用列入 invalid_refs（字符串数组）；
 *   - 无 refs 且 auto_extract=true（顶层默认 true，claim 级 auto_extract 可覆盖）
 *     时自动抽取候选；
 *   - support_score = 0.5 * 有效引用加权 + 0.5 * 文本覆盖率（0..1）；
 *   - status/action：
 *       supported / pass    有有效引用且 support_score >= 0.5
 *       weak / degrade      有引用但低分，或无引用但有候选（建议标为待核实/降级）
 *       unsupported / block 无有效引用且无候选（拒答/不得入卷）
 * 输出：
 * {
 *   "ok":1, "case_id":"...", "total":N,
 *   "counts":{"supported":a,"weak":b,"unsupported":c},
 *   "claims":[{"id","text","kind","status","action","support_score",
 *              "valid_refs":[{ref_id,ref_type,score,method}],
 *              "invalid_refs":[], "candidates":[...], "reason"}]
 * }
 * 输入非法 JSON / 缺 claims 返回 {"ok":0,"error":"..."}。 */
char* CiteVerifyClaims(const char* input_json);

/* 对 LLM 回复文本做引用校验包装：
 *   - 提取回复中的引用（[ref:xxx] marker 与编号 code），对照索引校验存在性；
 *   - verified = 是否存在至少一条有效引用；
 *   - strict=1 且 verified=false 时，在回复末尾追加真实提示
 *     “⚠ 未找到可溯源证据引用，请人工核实后再采纳”，不修改原文事实内容；
 * 输出：
 * {
 *   "ok":1, "verified":true|false,
 *   "valid_refs":[{ref_id,ref_type,score,method}],
 *   "invalid_refs":[], "warnings":[],
 *   "reply_with_notice":"..."
 * }
 * 输入非法 JSON 返回 {"ok":0,"error":"..."}。 */
char* CiteSanitizeReply(const char* input_json, const char* reply_text, int strict);

/* free() 的包装，便于调用方统一释放本模块返回的堆内存。 */
void CiteFree(void* p);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CITE_VERIFY_H */
