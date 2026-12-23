#pragma once
/* 审讯/会议实时质控（确定性规则引擎）
 *
 * 数据源：meetings + utterances(speaker,text,ms) + deadlines
 * 规则表：<exe>/data/qc_rules.json（不存在时自动写出内嵌默认规则）
 * 告警表：interrogation_qc_alerts
 *
 * 函数约定：
 *   - QcEnsureTables() 幂等建表（含旧库补列）
 *   - QcRunMeeting(meeting_id, &report_json) 幂等重跑：先删除该会议
 *     source='deterministic' 旧告警再写入；成功返回告警条数(>=0)，
 *     失败返回 -1；report_json 始终尽量输出 malloc JSON（调用方 free）。
 *   - QcRunAll(limit, &report_json) 批量重跑（limit<=0 全部），返回处理会议数。
 *   - QcAlertsJson(meeting_id, case_id) 查询告警 + 统计，返回 malloc JSON。
 */
#ifdef __cplusplus
extern "C" {
#endif

void QcEnsureTables(void);

int QcRunMeeting(const char* meeting_id, char** report_json_out);

int QcRunAll(int limit, char** report_json_out);

char* QcAlertsJson(const char* meeting_id, const char* case_id);

/* 返回规则表文件路径（UTF-8，静态缓冲，仅供诊断显示） */
const char* QcRulesPath(void);

/* ---- 纯函数评估接口（不访问数据库，供双端对照夹具测试/复用） ---- */
typedef struct {
    const char* id;      /* 段 id，可空（为空时按序号生成） */
    const char* text;    /* 文本 */
    int speaker;         /* speakerIndex（0 默认视为讯问人） */
    int ms;              /* 相对会议开始的毫秒数 */
} QcEvalUtterance;

/* 根据会议 kind 判定模板模式：
 *   "interrogation"           显式审讯/讯问/询问/audition/interrogation/INTERVIEW
 *   "general"                 显式会议/普通/meeting/general 等其它非空值
 *   "interrogation_default"   kind 为空（历史案件，默认按审讯处理） */
const char* QcTemplateModeForKind(const char* kind);

/* 纯函数：按 rules_json（NULL/空 用内嵌默认规则）与模板评估一组转写。
 * template 传模板/模式：""/"*"/"all" 不过滤；"general" 仅通用规则（E01）；
 * "interrogation"/"audition"/中文别名或 "interrogation_default" 启用审讯类规则。
 * finalize 非 0 时执行会末聚合检查（E01/E03 及 presence 兜底），对应完整会议回放。
 * 返回 malloc JSON：{"ok":true,"template_mode":...,"enabled_rules":[...],
 *   "alerts":[...],"stats":{...}}；调用方 free。失败返回 {"ok":false,...}。 */
char* QcEvaluateUtterances(const char* rules_json,
                           const QcEvalUtterance* utts, int nutt,
                           const char* template, int finalize);

#ifdef __cplusplus
}
#endif
