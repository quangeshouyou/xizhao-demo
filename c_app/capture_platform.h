/* capture_platform.h - 桌面端采集平台后端能力（第 13-17 轮）
 *
 * 提供：
 *   - GET /time 时间同步
 *   - 采集会话 / 采集时间线
 *   - 检查表模板 / 模板化 checklist
 *   - OCR 人工复核队列
 *   - 封签/扣押条码核对
 *   - 照片卷宗 PDF/OFD 导出与证据链导出包 zip + 校验
 * 所有 *Json 函数返回 malloc 的 JSON 字符串（调用方 free），
 * 并通过 http_status 返回建议 HTTP 状态码。
 */
#ifndef XIZHAO_CAPTURE_PLATFORM_H
#define XIZHAO_CAPTURE_PLATFORM_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 幂等建表：capture_sessions / capture_session_events / capture_checklists / seal_checks
 * 以及 mobile_captures 的 client_id/manifest_hash/session_id 列与唯一索引。 */
void CapturePlatformEnsureTables(void);

/* GET /time */
char* CaptureTimeJson(void);

/* 采集会话与时间线 */
char* CaptureSessionCreateJson(cJSON* args, int* http_status);
char* CaptureSessionsListJson(const char* case_id, int* http_status);
char* CaptureSessionGetJson(const char* id, int* http_status);
char* CaptureSessionCloseJson(const char* id, int* http_status);
char* CaptureTimelineJson(const char* case_id, int limit, int* http_status);

/* 供 captures.c 在保存事务内写会话事件（kind: session_created/capture_added/session_closed） */
int CaptureSessionEventInsert(const char* session_id, const char* case_id, const char* kind,
                              const char* ref_id, const char* title, const char* detail_json,
                              const char* actor, const char* at);

/* 检查表模板 */
char* CaptureTemplatesJson(const char* case_id, int* http_status);
char* CaptureTemplateSaveJson(cJSON* args, int* http_status);
/* 计算案件生效模板的 checklist（写入 checklist / suggestions cJSON 数组），
 * complete_out 返回是否全部完成；模板信息写入 tpl_*（可传 NULL）。 */
void CaptureTemplateChecklistBuild(const char* cid, cJSON* checklist, cJSON* suggestions,
                                   int* complete_out, char* tpl_id, int tpl_id_cap,
                                   char* tpl_name, int tpl_name_cap, int* tpl_ver);

/* 现场任务卡（与鸿蒙 TaskCardStore 的 GET /capture/tasks?case_id= 契约对齐）
 * GET  /capture/tasks?case_id=&status=&limit=
 * POST /capture/tasks/save   {case_id, id?, task_id?, title, description?, priority?,
 *                             status?, capture_type?, due_at?}
 * POST /capture/tasks/status {id|task_id, status}（pending/doing/done 状态机）
 * POST /capture/tasks/delete {id|task_id}
 * 返回字段与鸿蒙 TaskCard 模型一致，linked_capture_ids 由 mobile_captures.meta_json.task_id 实时推导。 */
char* CaptureTasksListJson(const char* case_id, const char* status, int limit, int* http_status);
char* CaptureTaskSaveJson(cJSON* args, int* http_status);
char* CaptureTaskStatusJson(cJSON* args, int* http_status);
char* CaptureTaskDeleteJson(cJSON* args, int* http_status);

/* OCR 人工复核队列 */
char* CaptureReviewListJson(const char* case_id, const char* status, int* http_status);
char* CaptureReviewConfirmJson(cJSON* args, int* http_status);

/* 封签/扣押条码核对 */
char* CaptureSealVerifyJson(cJSON* args, int* http_status);
char* CaptureSealChecksJson(const char* case_id, int* http_status);

/* 照片卷宗与证据链导出包 */
char* CaptureDossierJson(cJSON* args, int* http_status);
char* CapturePackageExportJson(cJSON* args, int* http_status);
char* CapturePackageVerifyJson(cJSON* args, int* http_status);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_CAPTURE_PLATFORM_H */
