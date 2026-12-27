/* scans.h - 多设备协同现场扫描：会话/参与者/分片上传/融合编排
 *
 * 与 ingest_api.c 的 8767 HTTP 路由、data_cmds.inc 的 scan.* 动作共用同一套实现。
 * 所有 Scan*Json 函数返回 malloc 分配的 JSON 字符串（调用方 free），
 * 并通过 http_status 返回建议的 HTTP 状态码（200/201/400/401/404/409/413/416/500）。
 * 返回 JSON 恒定包含 "ok": true/false；失败时含 code 与 message。
 */
#ifndef XIZHAO_SCANS_H
#define XIZHAO_SCANS_H

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCAN_CHUNK_SIZE_DEFAULT   4194304
#define SCAN_CHUNK_SIZE_MAX       8388608
#define SCAN_MAX_FRAGMENT_BYTES   (256LL * 1024LL * 1024LL)
#define SCAN_MAX_FRAGMENT_MB      256

void ScanEnsureTables(void);

/* POST /scan/session/create {case_id,title?,anchors?,world_frame?} */
char* ScanCreateSessionJson(cJSON* args, int* http_status);

/* POST /scan/session/join {join_code,device_name,caps?,slice_label?} */
char* ScanJoinSessionJson(cJSON* args, int* http_status);

/* POST /scan/session/heartbeat header X-Device-Token {session_id,progress?,qc?,status?} */
char* ScanHeartbeatJson(const char* device_token, int debug_ok, cJSON* args, int* http_status);

/* POST /scan/fragment_begin header X-Device-Token
 * {session_id,fragment_id?,name,bytes,sha256,chunk_size?,meta} */
char* ScanFragmentBeginJson(const char* device_token, int debug_ok, cJSON* args, int* http_status);

/* POST /scan/chunk?upload_id=&index= header X-Device-Token，body 原始字节 */
char* ScanFragmentChunkRaw(const char* device_token, int debug_ok,
                           const char* upload_id, int index,
                           const unsigned char* data, size_t len, int* http_status);

/* 带可选 X-Chunk-SHA256 校验的分块上传入口；expected_sha256_header 可为 NULL/""。
 * 同 index 重放：内容一致幂等成功(replayed=true)，内容不一致返回 409 E_CHUNK_CONFLICT 不覆盖。 */
char* ScanFragmentChunkRawEx(const char* device_token, int debug_ok,
                             const char* upload_id, int index,
                             const unsigned char* data, size_t len,
                             const char* expected_sha256_header, int* http_status);

/* POST /scan/fragment_finish header X-Device-Token {upload_id} */
char* ScanFragmentFinishJson(const char* device_token, int debug_ok, cJSON* args, int* http_status);

/* POST /scan/session/merge {session_id,force?}
 * 旧入口，等价于受信任入口（仅限本机 data 命令或已通过 X-Sync-Token/回环校验的 8767 路由调用）。 */
char* ScanMergeSessionJson(cJSON* args, int* http_status);
/* 受信任同步端入口（回环或 X-Sync-Token 校验通过后调用）。 */
char* ScanMergeTrustedJson(cJSON* args, int* http_status);
char* ScansMergeTrusted(cJSON* args, int* http_status);
/* 普通设备/参与者入口：一律 403 FORBIDDEN，禁止参与者自行触发融合。 */
char* ScanMergeFromDeviceJson(cJSON* args, int* http_status);
char* ScansMergeFromDevice(cJSON* args, int* http_status);
/* 统一入口：is_trusted=0 返回 403 FORBIDDEN；force 仅为合并策略参数，不能绕过校验。 */
char* ScanMergeSessionJsonWithAuth(cJSON* args, int is_trusted, int* http_status);

/* GET /scan/session/status?session_id= */
char* ScanSessionStatusJson(const char* session_id, int* http_status);

/* GET /scan/sessions?case_id= */
char* ScanSessionsListJson(const char* case_id, int* http_status);

/* 本机动作 scan.joinCode {id} */
char* ScanJoinCodeJson(const char* session_id, int* http_status);

/* POST /scan/session/close {session_id} / 本机动作 scan.close：关闭会话，拒绝新加入/上传/融合 */
char* ScanCloseSessionJson(const char* session_id, int* http_status);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_SCANS_H */
