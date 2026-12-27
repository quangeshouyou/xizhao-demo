/* linkage.h - 犀照「跨案串并 / 时空轨迹 / 通信资金异常分析」独立模块
 *
 * 纯 C + cJSON 自包含实现（MSVC / C99+），不访问数据库/网络。
 * 调用方从数据库组装输入 JSON 文本传入；所有输出结论均基于输入数据并引用真实 ID，
 * 仅作为侦查线索参考，不构成事实认定。
 *
 * 输入 JSON（字段可缺失）：
 * {
 *   "cases":[{id,case_no,title,type,status,occurred_at,summary}],
 *   "persons":[{id,name,id_no,phone,wechat?,bank_account?,address?,case_ids?:[]}],
 *   "vehicles":[{id,plate,vin?,color?,owner_person_id?,case_ids?:[]}],
 *   "evidences":[{id,case_id,code,type,description,collected_at,location?}],
 *   "events":[{id,case_id,seq,kind,detail,at,location?,persons?:[ids],vehicles?:[ids]}],
 *   "transactions":[{id,case_id,from,to,amount,currency?,at,source}],
 *   "communications":[{id,case_id,from,to,type,at,duration?,summary?}],
 *   "config":{window_minutes?,txn_count_threshold?,txn_amount_threshold?,
 *             comm_count_threshold?,night_hours?:[23,5]}
 * }
 *
 * API：
 *   LinkageAnalyze(input_json, err_out)
 *       -> JSON 结果字符串：{ok,version:"linkage-1",generated_at,case_count,stats:{...},
 *          cross_case_links,suspect_case_clusters,trajectories,time_location_conflicts,
 *          finance_signals,comm_signals,disclaimers}
 *   LinkageSummaryText(input_json, err_out)
 *       -> 中文简报文本（真实引用 case_no / id，含免责声明）
 *   LinkageFree(p)  释放本模块返回的任意堆内存
 *
 * 约定：成功返回 malloc 字符串且 *err_out=NULL；失败返回 NULL 且 *err_out 为
 *       malloc 错误说明（调用方 free）。
 */
#ifndef XIZHAO_LINKAGE_H
#define XIZHAO_LINKAGE_H

#ifdef __cplusplus
extern "C" {
#endif

char* LinkageAnalyze(const char* input_json, char** err_out);
char* LinkageSummaryText(const char* input_json, char** err_out);
void LinkageFree(void* p);
const char* LinkageVersion(void);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_LINKAGE_H */
