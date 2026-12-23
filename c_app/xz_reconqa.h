#ifndef XZ_RECONQA_H
#define XZ_RECONQA_H

/* 犀照 · 现场重建质检 / 补拍建议（只读确定性质检 + 可选大模型补充建议）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何已有文件）：
 *   POST /recon/qa   （只读计算，可由 viewer 放行；不写 DB、不写文件、不访问网络，
 *                     仅 options.use_ai=true 时经既有 ai.c 调用已配置的大模型）
 *   请求体：{"case_id":"必填（案件 id 或案号）",
 *            "options":{"use_ai":false,"include_fragments":true}}
 *     - options 可省略；use_ai 缺省 false（默认纯确定性质检）；include_fragments 缺省 true。
 *     - use_ai / include_fragments 仅接受布尔值或 0/1，其他类型返回 BAD_REQUEST。
 *     - options.use_ai=false 时完全跳过模型调用（不要求模型已配置）。
 *
 * 入口：char* XzReconQa(const char* req_json, char* err, int err_cap);
 *   返回 malloc 的 UTF-8 JSON 字符串（调用方 free）；失败返回 ok:false JSON 并写 err。
 *
 * 成功响应（字段顺序固定）：
 * {
 *   "ok":true, "tool":"recon_qa", "case_id":"", "case_no":"", "case_title":"",
 *   "target_count":N,
 *   "targets":[
 *     {"type":"recon_job|scene_model|scan_session|photo_recon",
 *      "id":"真实行 id", "name":"...", "status":"ok|warn|fail|unknown",
 *      "case_id":"...", "ref":"recon:<id>|model:<id>|scan:<id>|photo3d:<id>",
 *      "score":0..100,
 *      "checks":[{"key":"...","item":"...","status":"ok|warn|fail|unknown",
 *                 "detail":"...","ref":"..."}],
 *      "issues":[{"severity":"high|medium|low","detail":"...","suggestion":"..."}],
 *      "suggestions":["去重后的补拍/补录建议（由 issues.suggestion 汇总）"]}
 *   ],
 *   "overall_status":"ok|warn|fail|unknown",
 *   "stats":{"ok":N,"warn":N,"fail":N,"unknown":N},
 *   "checklist":[{"item":"...","ok":true|false|null,"detail":"..."}],
 *   "suggestions":["整体补拍/补录建议（各目标建议去重汇总 + 全局规则建议）"],
 *   "summary":"中文综述",
 *   "warnings":["..."],
 *   "missing_tables":["..."],
 *   "ai_enhanced":true|false, "ai_error":"", "ai_error_code":"",
 *   "ai_summary":"", "ai_suggestions":[], "ai_notes":[],
 *   "generated_at":"YYYY-MM-DD HH:MM:SS",
 *   "requires_human_review":true
 * }
 *
 * 失败返回：
 *   {"ok":false,"tool":"recon_qa","code":"...","message":"..."} 并写 err。
 *   顶层错误码：
 *     NO_INPUT            请求体为空
 *     BAD_REQUEST         非法 JSON、缺少/空 case_id、options 或选项类型非法
 *     CASE_NOT_FOUND      cases 表无匹配 id/案号
 *     DB_UNAVAILABLE      g_db 未就绪或内存不足
 *     DB_ERROR            cases 表缺失或基础查询失败
 *   模型错误码（确定性质检照常成功返回，不使顶层 ok 变 false）：
 *     LLM_UNAVAILABLE     未配置模型（或调用时明确返回未配置）
 *     LLM_INVALID_JSON    首次与一次重试后仍无法解析/无有效内容
 *     LLM_ERROR           模型调用失败（网络/HTTP/其他）
 *   上述 LLM_* 写入 ai_error_code，ai_enhanced=false，ai_error 为中文说明；
 *   targets/stats/checklist/suggestions/summary 等确定性结果保持完整。
 *
 * 真实数据来源（只读 SQLite，SQL 全部参数绑定；缺表跳过并写 missing_tables/warnings）：
 *   cases(id, case_no, title)
 *   recon_jobs(id, provider_job_id, case_id, status, result_json, error, created_at, updated_at)
 *     result_json 真实字段（样例已核对）：ply, glb, source, sha256,
 *     meta{size_bytes, model_format, ply_header, vertices, parse_kind, format_mime,
 *          ai_classified, confidence, fields, original_name}；
 *     不存在的字段（PSNR/覆盖率/空洞等）一律记 unknown，绝不编造。
 *   scene_models(id, case_id, name, model_path, real_length, real_width, real_height,
 *                scale_x, scale_y, scale_z, rotation_x/y/z, offset_x/y/z,
 *                environment, weather, source, metadata, created_at, updated_at)
 *     metadata 可能含真实指标：psnr_holdout/psnr_align/psnr/ssim/lpips/gaussians/views/note
 *     （仅当该列真实存在这些键时才评估）。
 *   scan_sessions(id, case_id, title, status, join_code, world_frame_json, anchors_json,
 *                 merge_rev, result_json, created_at, updated_at, join_expires_at)
 *   scan_fragments(id, session_id, device_id, seq, kind, name, bytes, sha256, chunk_size,
 *                  chunks_total, received_json, status, ply_path, meta_json, bbox_json,
 *                  metrics_json, report_json, created_at, uploaded_at)
 *     （无 case_id 列，按 session_id 关联；status 取值 uploading/verified/merged/aligned/
 *       conflict/rejected；分片完整度按 received_json 数组长度与 chunks_total 比对）
 *   photo3d_jobs(id, case_id, status, stage, progress, mode, message, result_json, error,
 *                title, kind, created_at, updated_at)
 *   evidence(case_id, code, type, description) 与
 *   ingested_files(case_id, name, mime, kind, title, status)
 *     （仅用于 checklist 中“相关三维/照片证据、重建文件是否入库”统计，不生成 target）
 *
 * 检查项与阈值（阈值均为“辅助质检”口径，写入每个 check.detail；不满足数据条件记 unknown）：
 *   通用：
 *     - target.status = 该目标 checks 最严重状态（fail > warn > unknown > ok）；
 *     - target.score = round(100 * ok 数 / 该目标 checks 总数)（含 unknown 在分母，仅表示
 *       确定性检查通过比例，不是重建质量评分）；
 *     - overall_status：任一 target fail -> fail；否则任一 warn -> warn；否则有 target 且
 *       全部 ok -> ok；否则 unknown（无 target 或全 unknown）；
 *     - stats 按所有 target 的 checks 逐项计数；checklist 不计入 stats。
 *   recon_job：
 *     job_status        status（小写）succeeded/success/done/ok -> ok；
 *                       failed/fail/error/timeout/canceled/cancelled/aborted -> fail；
 *                       pending/queued/running/processing/uploading/in_progress -> warn；
 *                       其他/空 -> unknown；
 *     job_dedup         同案 provider_job_id（非空）或 result_json.sha256（非空）重复的
 *                       任务数 > 1 -> warn，否则 ok；
 *     result_artifact   result_json 为空/非法 JSON/无 ply 且无 glb -> fail；否则 ok
 *                       （仅记录声明路径，不校验文件存在与可读性）；
 *     result_checksum   result_json.sha256 为 64 位十六进制 -> ok；缺失/非法 -> warn；
 *     model_format      meta.model_format 为 ply/glb（或按 ply/glb 路径扩展名识别）-> ok；
 *                       缺失且无法识别 -> unknown；
 *     vertex_count      meta.vertices：>=100000 ok；30000..99999 warn；<30000 fail；缺失 unknown；
 *     model_size        meta.size_bytes：>=1048576 ok；262144..1048575 warn；<262144 fail；缺失 unknown；
 *     ply_header        meta.ply_header 的 "element vertex N" 与 meta.vertices 一致 -> ok；
 *                       不一致 -> warn；缺其一或无法解析 -> unknown；
 *     quality_metrics   在 result_json/meta 中查找真实存在的 psnr_holdout/psnr/psnr_align/
 *                       ssim/lpips/gaussians/views/coverage/holes/hole_ratio；
 *                       一个都没有 -> unknown（不编造）；存在则按下方指标阈值逐项评估
 *                       （vertices 已由 vertex_count 单独评估，此处不重复计入，故仅含 vertices 时
 *                       quality_metrics 仍为 unknown）。
 *   scene_model：
 *     model_path        model_path 非空 -> ok；空 -> fail（不校验文件可读性）；
 *     real_dimensions   real_length/real_width/real_height（表未声明单位，按米口径核对）：
 *                       任一负值 -> fail；全为 0/空 -> fail；部分 >0 部分 0/空 -> warn；
 *                       全 >0 且 max>50 或 min<0.1 -> warn（疑似非米单位/录入异常）；
 *                       全 >0 且 0.1..50 -> ok；
 *     scale             scale_x/y/z：全部 NULL/空 -> unknown（无法确认是否等同 1）；
 *                       存在非空：非数值或 <=0 -> fail；全为 1 -> ok；否则 -> warn；
 *     model_source      source 非空 -> ok，空 -> unknown；
 *     metadata          metadata 非空且不是合法 JSON -> warn；为空 -> quality_metrics unknown；
 *                       合法对象则评估其中真实存在的指标（同下）；note 非空时记录备注（ok）。
 *   scan_session：
 *     session_status    done/completed/closed/finished/merged -> ok；
 *                       open/scanning/uploading/merging/active/created -> warn；
 *                       failed/error/aborted/cancelled -> fail；空 -> unknown；
 *     join_expiry       status 为进行中且 join_expires_at 非空并按本地时间字符串比较已过期
 *                       -> warn；未过期 -> ok；字段为空 -> unknown；
 *     world_frame       world_frame_json 为空/空对象 {} -> warn；非法 JSON -> fail；
 *                       非空对象 -> ok；
 *     anchors           anchors_json 为空/空数组 [] -> warn；非法 JSON -> fail；
 *                       1 个锚点 -> warn；>=2 个 -> ok；非数组对象 -> unknown；
 *     merge_result      result_json 非法 JSON -> fail；会话为 done 但为空 -> fail；
 *                       非 done 且为空 -> warn（尚未生成融合结果）；非空合法 -> ok；
 *     merge_rev         merge_rev>0 -> ok；=0 且会话 done -> warn；=0 且非 done -> unknown；
 *     fragments         （options.include_fragments=false 时 unknown 跳过）
 *                              无片段：会话 done -> fail，否则 warn；
 *                              全部为 verified/merged/aligned 且分片齐全 -> ok；
 *                              存在 rejected/conflict 或分片未接收完整 -> fail；
 *                              仅存在 uploading 等未完成状态 -> warn；
 *     fragment_metrics  片段 metrics_json 中真实存在 overlap/inlier_ratio/rmse 时取最差值评估：
 *                              overlap >=0.4 ok，0.2..0.4 warn，<0.2 fail；
 *                              inlier_ratio >=0.5 ok，0.3..0.5 warn，<0.3 fail；
 *                              rmse <=0.03 ok，0.03..0.1 warn，>0.1 fail；
 *                              无任何片段或 metrics_json 均为空 -> unknown。
 *   photo_recon（photo3d_jobs 行）：
 *     job_status        succeeded/success/done/completed/ok -> ok；
 *                       failed/fail/error/timeout/canceled/cancelled/aborted -> fail；
 *                       pending/queued/running/processing -> warn；其他/空 -> unknown；
 *     result_result     result_json 非法 JSON -> fail；成功但为空 -> fail；进行中且为空 -> warn；
 *                       非空合法 -> ok；
 *     result_artifact   result_json 含 model_path/ply/glb 非空字符串 -> ok；
 *                       非空但无这些字段 -> unknown；为空 -> unknown（已由 result_result 覆盖）；
 *     quality_metrics   同 recon_job（result_json 中真实指标；缺失 -> unknown）。
 *   质量指标阈值（仅当指标真实存在时使用）：
 *     PSNR（优先 psnr_holdout，其次 psnr，再次 psnr_align，单位 dB）：
 *       >=22 ok；18..22 warn；<18 fail；
 *     SSIM：>=0.85 ok；0.70..0.85 warn；<0.70 fail；
 *     LPIPS：<=0.20 ok；0.20..0.35 warn；>0.35 fail；
 *     gaussians/vertices：>=100000 ok；30000..100000 warn；<30000 fail；
 *     views：>=100 ok；30..100 warn；<30 fail；
 *     coverage（按 0..1 比例）：>=0.8 ok；0.6..0.8 warn；<0.6 fail；超出 0..1 记 warn（单位未声明）；
 *     holes / hole_count：0 ok；1..10 warn；>10 fail；
 *     hole_ratio（0..1）：<=0.05 ok；0.05..0.2 warn；>0.2 fail。
 *   checklist（案件的 8 项汇总，ok 为 true/false/null）：
 *     1) 存在重建数据；2) 重建任务执行成功；3) 场景模型真实尺寸完整；
 *     4) 扫描会话世界坐标系与锚点完整；5) 扫描碎片上传完整；
 *     6) 存在可量化重建质量指标（点数/PSNR/SSIM/LPIPS/配准指标等）；
 *     7) 相关三维/照片证据已入库；8) 相关重建模型文件已入库（ingested_files）。
 *     （表不存在或未查询 -> ok=null，detail 如实说明）
 *
 * 补拍/补录建议：全部由规则根据真实 check 结果生成，写入对应 issue.suggestion 与
 * target.suggestions，并在顶层 suggestions 去重汇总；全局规则追加：
 *   - 同源重复重建任务；进行中且加入码已过期的扫描会话；本案无重建数据时的补采提示；
 *   - 无任何 issue 时给出“仍需现场核对模型比例与完整性”的提示。
 *
 * 可选 AI（options.use_ai=true）：
 *   - 先检查 AiHasDeepSeek()；未配置 -> ai_enhanced=false, ai_error_code=LLM_UNAVAILABLE；
 *   - 以确定性检查结果摘要调用 AiJsonSimpleRoleMax("chat", case_id, ...)；
 *     要求严格 JSON：{"summary":"...","suggestions":["..."],"notes":["..."]}；
 *     首次 max_tokens=4096，解析失败用压缩提示 + max_tokens=8192 重试 1 次；
 *   - AI 结果只写入 ai_summary/ai_suggestions/ai_notes，不修改任何确定性字段
 *     （targets/checks/stats/checklist/suggestions/summary/overall_status），不产生 ref；
 *   - 失败透明：ai_enhanced=false + ai_error/ai_error_code，确定性结果照常返回。
 *   - use_ai=false（默认）：ai_enhanced=false，ai_error=""，ai_error_code=""。
 *
 * 限制与安全：
 *   - 只读查询上述表；不读取 app_settings/users/auth_sessions 等配置或凭据表
 *     （模型配置仅由 ai.c 内部读取）。不写任何表/文件，不访问网络（AI 除外，由 ai.c 发起）。
 *   - 不校验 model_path/ply 等文件是否存在/可读/内容正确（C 层避免跨平台路径编码问题），
 *     仅记录落库声明路径与大小；真实尺寸单位、像素/高斯数量与视觉效果须在三维查看器及现场核对。
 *   - 缺表/缺列/查询失败不会崩溃：跳过并写入 missing_tables/warnings，对应检查为 unknown。
 *   - 全模块除入口 XzReconQa 外均为 static；C99；无多字节字符常量；不使用 Windows-only API
 *     （时间用标准 time/localtime；无 _snprintf/_stricmp 等，字符串格式化统一 snprintf）。
 *   - 质检结果为办案辅助，固定 requires_human_review=true；实际重建效果、比例尺与证据效力
 *     须人工现场核实。
 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzReconQa(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_RECONQA_H */
