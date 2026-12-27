#pragma once

/*
 * 3DGS（3D Gaussian Splatting）重建服务客户端。
 *
 * 配置（app_settings）：
 *   recon_base   服务根地址（例如 https://recon.example.com），必须配置
 *   recon_key    访问密钥（以 *_key 存储，由 AiSetSetting 自动加密、AiGetSecret 解密）
 *   recon_model  模型名，缺省 "3dgs"
 *
 * 服务协议：
 *   提交 POST {recon_base}/jobs
 *        Content-Type: application/json
 *        Authorization: Bearer {recon_key}
 *        {"type":"3dgs","model":"<model>","case_id":"...","images":[...]}
 *   查询 GET  {recon_base}/jobs/{provider_job_id}
 *   响应 {"id":"provider-job-id","status":"queued|running|succeeded|failed",
 *         "result":{"ply":"url","glb":"url","preview":"url"},"error":"..."}
 *
 * 返回值为 malloc 分配的 JSON 字符串，调用方负责 free()。
 * 未配置服务、传输失败或 HTTP 非 2xx 时返回 {"ok":false,"message":"..."}，
 * 并通过 err 返回具体错误（含状态码与响应前 300 字），绝不伪造进度或结果。
 */

/* 提交重建。images_json 是 JSON 数组字符串，元素为 data URI 或纯 base64。
   成功返回 malloc JSON {"ok":true,"message":"...","job":{...}} */
char* ReconSubmit(const char* case_id, const char* images_json, char* err, int ecap);

/* 刷新并返回某本地任务。成功返回 malloc JSON {"ok":true,"job":{...}} */
char* ReconStatus(const char* job_id, char* err, int ecap);

/* 列出某案件的重建任务，malloc JSON {"ok":true,"jobs":[...]} */
char* ReconList(const char* case_id);
