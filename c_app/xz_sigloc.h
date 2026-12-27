#pragma once
/* xz_sigloc.h - 犀照「应急无线信号定位 / 星闪·蓝牙·Wi-Fi·GNSS 多机交叉定位」
 *
 * 自研能力：闻简手机/手表等设备在险境中可通过星闪（NearLink）/蓝牙 BLE/Wi-Fi 发出或暴露无线信号，
 * 两台及以上闻简（或单机多点）采集周边信号并上报，犀照以真实数学方法（对数距离路径损耗、
 * 锚点自校准、多站圆交会/加权最小二乘、信号指纹 kNN、GNSS 融合）解算目标位置，
 * 可选大模型对残差/异常观测进行诊断并给出参数修整建议（坐标始终由确定性求解器给出，模型不编造坐标）。
 * 同时支持：搜救报警人（SOS 信标/手机手表信号）与查找嫌疑人（现场可疑设备 MAC/星闪地址）。
 *
 * HTTP 接入（agent_api.c，写操作不在 viewer 白名单）：
 *   POST /sigloc/ingest       采集上报（可单条或 scans[]；写入 sigloc_scans + 审计）
 *   GET  /sigloc/scans        最近采集列表（?case_id=&limit=）
 *   POST /sigloc/anchor       锚点新增/更新/删除（?delete=true，按 case_id+kind+bssid）
 *   GET  /sigloc/anchors      锚点列表（?case_id=）
 *   POST /sigloc/fingerprint  指纹点新增/删除（?delete=true&id=）
 *   GET  /sigloc/fingerprints 指纹列表（?case_id=）
 *   POST /sigloc/solve        多机交叉定位求解（scan_id/scan_ids/scans/scan，target_kind/target_id，use_llm）
 *   GET  /sigloc/estimates    历史求解记录（?case_id=）
 *
 * 入口：char* XzSigLocAction(const char* action, const char* req_json, char* err, int err_cap);
 *   action: ingest | scans | anchor | anchors | fingerprint | fingerprints | solve | estimates
 */
#ifdef __cplusplus
extern "C" {
#endif
char* XzSigLocAction(const char* action, const char* req_json, char* err, int err_cap);
#ifdef __cplusplus
}
#endif
