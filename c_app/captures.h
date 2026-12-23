/* captures.h - 移动现场采集入库（照片/文书/人像/车辆/足迹/视频/条码等）
 *
 * 与 agent_api.c 的 8766 HTTP 路由（/capture/save、/captures、/capture/image）
 * 以及 data_cmds.inc 的 capture.* 动作共用同一套实现。
 * 所有 *Json 函数返回 malloc 分配的 JSON 字符串（调用方 free），
 * 并通过 http_status 返回建议的 HTTP 状态码。
 * 返回 JSON 恒定包含 "ok": true/false；失败时含 code 与 message。
 * 真实落盘真实 SHA-256，写入 mobile_captures + evidence + evidence_custody
 * + case_events 哈希链 + event_stream + 审计 CAPTURE_SAVED。
 */
#ifndef XIZHAO_CAPTURES_H
#define XIZHAO_CAPTURES_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CAPTURE_MAX_BYTES          (32LL * 1024LL * 1024LL) /* 单文件解码后上限 32MB */
#define CAPTURE_ACTION_MAX_BYTES   (8LL * 1024LL * 1024LL)  /* 桥接动作内联 base64 上限 8MB */

/* 幂等建表（需在持有 DbLock 或允许递归加锁的上下文中调用；内部自动判定）。 */
void CaptureEnsureTables(void);

/* POST /capture/save 与动作 capture.save 共用实现。
 * args 为请求 JSON 对象（含 case_id/kind/title/file_base64/mime/file_name?/meta/sha256?）。
 * 成功返回 {ok:true, capture_id, evidence_id, code, sha256, size, meta, message:"已入库"}。 */
char* CaptureSaveJson(cJSON* args, int* http_status);

/* GET /captures?case_id=&kind=&limit= */
char* CapturesListJson(const char* case_id, const char* kind, int limit, int* http_status);

/* GET /capture/image?id= ：读取原始字节（路径校验位于 data\captures 内）。
 * 成功返回 1，*data_out 为 malloc 字节（调用方 free），mime_out 为 Content-Type。
 * 失败返回 0，*http_status 与 msg 说明原因。 */
int CaptureReadImage(const char* id, unsigned char** data_out, int* len_out,
                     char* mime_out, int mime_cap, int* http_status,
                     char* msg, int msg_cap);

/* 动作 capture.image {id}：文件 <= 8MB 返回 {ok,mime,base64}，过大返回 ok:false。 */
char* CaptureImageActionJson(const char* id);

/* 动作 capture.summary {case_id}：按 kind/capture_type 计数 + 现场照相检查表建议。 */
char* CapturesSummaryJson(const char* case_id, int* http_status);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CAPTURES_H */
