/* xz_reconevidence.h - 犀照「重建结果自动登记为证据并写入哈希链审计」模块（C99 / 双端同源）
 *
 * 功能：把照片/视频 3DGS 重建产物（PLY / 模型文件）自动计算 SHA-256，
 *       写入 evidence 表（按 case_id + hash 去重），并调用 db.c 的 Audit()
 *       记入 audit_events 哈希链。
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /recon/register
 *   注意：该接口是【写操作】（读取本机文件、插入 evidence、追加审计哈希链），
 *         主线程路由不要对 viewer 放行（建议要求 operator/admin），
 *         且请求由 HTTP 工作线程处理，不要在 UI 主线程调用（避免大文件哈希阻塞界面）。
 *
 * 入口：char* XzReconEvidence(const char* req_json, char* err, int err_cap);
 * 请求体（UTF-8 JSON）：
 *   {
 *     "case_id": "必填（案件 id 或案号）",
 *     "file_path": "本机文件绝对路径（必填，或与 sha256 二选一）",
 *     "title": "必填：证据标题",
 *     "type": "3dgs|pointcloud|mesh|photo_recon|video_recon",
 *     "source": "可选，默认 照片3DGS重建",
 *     "description": "可选",
 *     "collected_at": "可选，缺省当前 UTC（YYYY-MM-DDTHH:MM:SSZ）",
 *     "model_id": "可选，关联 scene_models id（写入 description 备注）",
 *     "sha256": "可选（64 位十六进制；不提供则由 C 读取 file_path 流式计算）",
 *     "actor": "可选，审计操作人，默认 api"
 *   }
 * 响应（成功）：
 *   { ok:true, tool:"recon_register", dedup:false,
 *     evidence:{ id, code, case_id, type, status, source, hash, description,
 *                collected_at, size_bytes },
 *     hash_source:"file|provided", audited:true, requires_human_review:true, message }
 *   去重命中：不重复插入、不重复审计，返回已有 evidence 记录，dedup:true, audited:false。
 *   审计失败：证据已插入，audited:false，并附 warning 字段说明。
 * 响应（失败）：
 *   { ok:false, tool:"recon_register",
 *     code:"BAD_REQUEST|NO_INPUT|CASE_NOT_FOUND|FILE_NOT_FOUND|HASH_FAILED|
 *           DB_UNAVAILABLE|DB_ERROR", message }
 *   同时把中文原因写入 err（可为 NULL）。不伪造哈希、不访问网络。
 *
 * 说明：
 *   - evidence 表实际列：id, case_id, code, type, status, source, hash, description, collected_at。
 *     表中没有 title/name/size 列：title 与描述、文件名、model_id 合并写入 description；
 *     status 使用现有枚举值 DISCOVERED；type 保存请求中的规范代码。
 *   - 哈希：内置标准 SHA-256（与 Python hashlib 一致），文件以 64KB 分块流式计算；
 *     仅接受本机常规文件（拒绝 UNC/网络路径），大小上限 512MB，空文件拒绝。
 * 兼容：C99 / OHOS clang（不出现多字节字符常量）。 */

#ifndef XIZHAO_RECONEVIDENCE_H
#define XIZHAO_RECONEVIDENCE_H

#ifdef __cplusplus
extern "C" {
#endif

/* 登记重建结果为证据（写库 + 审计哈希链）。返回 malloc 的 JSON 字符串，调用方 free */
char* XzReconEvidence(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_RECONEVIDENCE_H */
