/* eval.h - 犀照「评测与回放平台」v1 核心库（黄金集回放 + 指标报告）
 *
 * 独立纯 C 模块（Windows / MSVC，C99 及以上），默认不依赖 SQLite / 网络：
 *   - 递归扫描 golden 目录下的 <category>/<case_id>/fixture.json + expected.json；
 *   - 内置确定性 JSON 层评测：
 *       * 将 fixture.tables 组装为审查输入并调用 case_review.c 的 CaseReviewRun，
 *         比对 expected.review_rules / forbidden_rules / case_score_min|max；
 *       * 对会议转写执行内置文本质控规则（QC_*），比对 expected.qc_alerts /
 *         forbidden_qc_alerts；
 *       * 对 fixture.inputs.agent_codes 执行内置 JSON 层 Agent 分析器
 *         （evidence / deadline / document），比对 expected.agent_findings；
 *       * 校验 fixture.tables.agent_proposals 的状态/工具/决定时间等期望；
 *   - 通过 EvalHooks.run_case 预留回调，由主程序注入基于真实 SQLite(+临时库)
 *     的运行器；回调返回的 JSON 可覆盖 review_rules / qc_alerts / agent_findings /
 *     score 等段落，未覆盖的段落回退到内置确定性评测；
 *   - 输出报告 JSON 到 out_file（或默认 eval/report_<timestamp>.json）并返回
 *     报告字符串（调用方用 EvalFree 释放）。
 *
 * 所有返回的 char* 均为 malloc 分配、UTF-8 编码，可通过 EvalFree 释放。
 */
#ifndef XIZHAO_EVAL_H
#define XIZHAO_EVAL_H

#ifdef __cplusplus
extern "C" {
#endif

#define EVAL_HOOKS_VERSION 1

/* 主程序注入的回调集合。
 *
 * run_case 契约（可选，settings 允许为 NULL）：
 *   入参：
 *     hook_ctx      调用方传入的上下文指针（EvalRunSuite 的 hook_ctx）
 *     fixture_json  fixture.json 原始 UTF-8 文本
 *     expected_json expected.json 原始 UTF-8 文本（可为 NULL/空，当缺失时）
 *   出参：
 *     *result_json_out  成功覆盖时返回 malloc 的结果 JSON 对象（EvalFree 释放）；
 *                       支持的键（全部可选，缺省段落回退到内置评测）：
 *         "score": number,
 *         "review_rules": [{"rule_id","severity","entities":["id",...]}],
 *         "qc_alerts": [{"ruleId","utteranceId","meetingId"}],
 *         "agent_findings": [{"agent_code","severity","ref","text"}]
 *     *err_out          失败时可选的 malloc 错误说明（EvalFree 释放）。
 *   返回值：0 表示使用了回调结果；非 0 或 *result_json_out == NULL 表示回退内置评测。
 */
typedef struct EvalHooks {
    int version; /* 必须为 EVAL_HOOKS_VERSION */
    int (*run_case)(void* hook_ctx,
                    const char* fixture_json,
                    const char* expected_json,
                    char** result_json_out,
                    char** err_out);
} EvalHooks;

/* 运行整个黄金集。
 *   golden_dir  UTF-8 目录路径；NULL/空串则使用 EvalDefaultGoldenDir()。
 *   out_file    报告输出路径（UTF-8）；NULL/空串则写入
 *               <golden 上级目录>/report_<UTC时间戳>.json（若无 eval 上级则 eval/report_*.json）。
 *   hooks       可为 NULL；非 NULL 时要求 version == EVAL_HOOKS_VERSION。
 *   hook_ctx    透传给 hooks->run_case。
 * 返回 malloc 的报告 JSON 字符串（即写入文件的内容）；目录不可访问等致命错误返回 NULL。
 * 返回指针用 EvalFree 释放。 */
char* EvalRunSuite(const char* golden_dir, const char* out_file,
                   const EvalHooks* hooks, void* hook_ctx);

/* 读取并校验一份已生成的报告 JSON（对象且包含 total/cases），返回其文本内容
 * （malloc，EvalFree 释放）。路径无效/非合法报告返回 NULL。 */
char* EvalReportLoad(const char* path);

/* 释放本模块返回的任意堆内存。 */
void EvalFree(void* p);

/* 返回 exe 所在目录下的 eval/golden 绝对路径（UTF-8，malloc）。
 * 路径以 "\\eval\\golden" 结尾，便于主程序直接调用 EvalRunSuite。 */
char* EvalDefaultGoldenDir(void);

/* 将 fixture JSON 转换为 CaseReviewRun 的规范输入 JSON（tables → 审查输入，
 * 并把数据库枚举状态映射为 case_review.c 识别的中文审查词汇）。
 * 返回值 malloc（EvalFree 释放）；解析失败返回 NULL。
 * 供主程序回调与内置适配器复用，保证审查语义一致。 */
char* EvalFixtureReviewInput(const char* fixture_json);

/* 模块版本字符串（如 "eval-v1"）。 */
const char* EvalVersion(void);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_EVAL_H */
