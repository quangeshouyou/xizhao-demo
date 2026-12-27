#ifndef XZ_CROSSCAM_H
#define XZ_CROSSCAM_H

/* 犀照 · 跨镜轨迹串联（多路监控/事件同主体时空链 + 可达性判定 + 大模型关联依据）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /crosscam/link            （只读计算：不写 DB/文件/网络，可 viewer 放行）
 *   处理：与 /spacetime/check、/evidence/gaps 同构，HandleJsonComputeHttp(..., XzCrosscamLink, "...")。
 *
 * 入口：char* XzCrosscamLink(const char* req_json, char* err, int err_cap);
 *   返回 malloc 字符串（调用方 free()）；失败时同样返回带 ok:false 的 JSON（并写 err）。
 *
 * 请求 JSON：
 * {
 *   "case_id": "可选（案件 id 或案号）；提供时只读汇总该案真实 DB 候选；仅手动模式可省略",
 *   "observations": [
 *     {"id":"o1","camera":"东门监控","place":"东门","pos":[0,0,0],
 *      "time":"2026-12-20 21:00:00","subject":"嫌疑人甲",
 *      "appearance":"黑衣/口罩/身高175","plate":"鲁B12345","source":"人工/外部"}
 *   ],
 *   "window_minutes": 180,
 *   "options": {"max_gap_minutes":120,"walk_mps":1.5,"jog_mps":3.0,
 *               "run_mps":5.0,"drive_mps":12.0,"same_place_radius":1.5}
 * }
 *
 * 候选观察来源（合并、去重、总量上限 120 条）：
 *   a) 请求内 observations（手动/外部传入）：ref_id = "obs:<id>"（id 缺省 o1、o2…）；
 *      支持 pos 为 [x,y,z] / {"x","y","z"} / "x,y,z" 字符串；
 *      支持相机 camera、地点 place、时间 time、主体 subject、外貌 appearance、号牌 plate、
 *      来源 source、片段 snippet（也接受 description 作为 snippet）。
 *   b) 提供 case_id 时，只读查询该案真实 SQLite（DbLock + S.prepare_v2，绝不写库，
 *      PRAGMA 探测表/列，表不存在/列不符则安全跳过；不读取 app_settings/users 等表）：
 *      - case_events：ref_id="event:<seq>"，time=at，title=kind，snippet=detail，
 *        camera=actor，place/subject/appearance/plate 从 detail 中按「地点：/主体：/车牌：/外观：」
 *        等中文键值模式提取（提取不到则留空）；
 *      - surveil_events（存在时）：ref_id="surveil:<id>"，time=occurred_at，place=location，
 *        subject/plate 取 persons_json/vehicles_json 首个可用字段，snippet=actions+description；
 *      - inquiry_clues（存在时）：ref_id="clue:<id>"，time=ts（若 payload JSON 含 time 则优先），
 *        place/camera/subject/appearance/plate 若 payload 为 JSON 对象则按同名字段提取，
 *        否则按中文键值模式从 payload 文本提取；title=label/kind，snippet=payload。
 *   window_minutes（默认 180，<=0 表示不按时间窗过滤）：若手动 observations 含可解析时间，
 *      DB 候选只保留时间落在 [最早观察时间-window, 最晚观察时间+window] 内的记录（时间未知的 DB
 *      记录在该模式下被排除；无手动时间则不按窗过滤）。
 *   无任何候选 -> NO_INPUT。DB 为空/无此案 -> CASE_NOT_FOUND；g_db 空 -> DB_UNAVAILABLE；
 *   cases 表查询异常 -> DB_ERROR。
 *
 * 时间解析（自实现 civil->days，不依赖 timegm/localtime，跨平台含 OHOS）：
 *   支持 "YYYY-MM-DD HH:MM:SS"、"YYYY-MM-DDTHH:MM:SS"、"YYYY/MM/DD HH:MM:SS"、
 *   "HH:MM:SS"（同一天，自 00:00 起）；秒可省略（按 0）；忽略末尾 Z；解析失败 -> 未知。
 *
 * 位置/距离规则：
 *   1) 两条观察都有 pos -> 欧氏距离；
 *   2) 否则两者 place 规范化（去 ASCII 空白+小写）后相等 -> 距离 0（同地点）；
 *   3) 否则距离未知。
 *
 * 确定性预处理（纯 C，options 阈值，默认同 xz_spacetime）：
 *   主体分组键：subject 非空 -> 主体本身；否则 plate 非空 -> 号牌（去空白+忽略大小写）；
 *   否则 appearance 非空 -> 外貌标注；否则每条观察自成一组的未标注主体。
 *   同组按时间升序（时间未知者排后，按输入顺序）。相邻对判定：
 *   time_gap_s = t2 - t1；distance_m；required_mps = distance_m / max(1, |time_gap_s|)；
 *   - 位置或时间未知                                  -> unknown
 *   - |time_gap_s| > max_gap_minutes*60（>0 时生效）  -> unknown（超过关联时间窗）
 *   - time_gap_s <= 0 且 distance_m > 0               -> impossible（同刻异地）
 *   - required <= walk_mps                            -> feasible（步行）
 *   - <= jog_mps / <= run_mps / <= drive_mps          -> tight（慢跑/奔跑/驾车）
 *   - >  drive_mps                                    -> impossible
 *   确定性结果作为 links 的一部分（source="rule"）。
 *
 * 大模型（AiJsonSimpleRoleMax("chat", case_id 或 "manual", ...)，真实调用，不降级假装）：
 *   - user prompt 由候选观察（UTF-8 截断）+ 确定性相邻可达性结果 + options 组成，总长控制 <=10000 字节
 *     （超出时压缩摘要并逐步减少候选数量）。
 *   - system prompt 要求严格 JSON：tracks[]/sightings[]/link_basis/confidence/gaps[]、
 *     links[]（from/to/status/time_gap_s/distance_m/required_mps/explanation）、
 *     unlinked[]（id/reason）、summary；只允许使用候选 ref_id，禁止编造。
 *   - 首次 max_tokens=4096；解析失败或有效内容为空时以 max_tokens=8192 + 压缩候选重试 1 次；
 *     仍失败 -> LLM_INVALID_JSON。调用失败：未配置模型 -> LLM_UNAVAILABLE，其他 -> LLM_ERROR。
 *
 * 反幻觉与规范化（C 侧）：
 *   - tracks[].sightings[].id、links[].from/to、unlinked[].id 必须逐字命中候选池，否则丢弃；
 *     sighting 的 camera/time/place 一律回填真实候选值（不接受模型改写），quote 保留（截断）；
 *     无有效 sighting 的 track 整条丢弃。
 *   - links 与确定性 links 按候选对（无序对）合并去重：模型 status 非法时用确定性结果；
 *     数值优先使用确定性计算（模型自算数值仅在候选对无确定性数值时采用）；
 *     模型给出但确定性未覆盖的候选对也会保留（source="llm"），并附确定性复核值。
 *     每条 link 还会附带 rule_status（确定性状态，若有）以便人工核对。
 *     约定 links[].time_gap_s = t(to) - t(from)（确定性相邻对按时间升序故非负；模型补充的
 *     反向链接可为负，表示 to 早于 from；速度判定按 |time_gap_s| 计算）。
 *   - citations 按 tracks -> links -> unlinked 首次出现顺序回填真实候选 type/title/snippet。
 *   - confidence 归一为 high|medium|low（非法值按 low）。
 *
 * 成功返回（所有数组始终存在；未知数值为 null）：
 *   {"ok":true,"tool":"crosscam_link","case_id":"...","observation_count":N,"subject_count":N,
 *    "tracks":[{"subject":"...","sightings":[{"id":"obs:o1","camera":"...","time":"...","place":"...","quote":"可选原文"}],
 *               "link_basis":"...","confidence":"high|medium|low","gaps":["..."]}],
 *    "links":[{"from":"...","to":"...","subject":"...","status":"feasible|tight|impossible|unknown",
 *              "time_gap_s":N|null,"distance_m":N|null,"required_mps":N|null,
 *              "explanation":"...","source":"rule|llm|merged","rule_status":"..."}],
 *    "unlinked":[{"id":"...","reason":"..."}],
 *    "summary":"...",
 *    "citations":[{"ref_id":"...","type":"...","title":"...","snippet":"..."}],
 *    "ai_enhanced":true,"ai_error":"","candidate_count":N,"requires_human_review":true}
 *   observation_count == candidate_count == 候选总数；subject_count 为分组数。
 *
 * 失败返回：{"ok":false,"tool":"crosscam_link","code":"...","message":"..."}
 *   错误码：BAD_REQUEST（非法 JSON/根非对象/observations 非数组/case_id 非法类型）/
 *           NO_INPUT（无任何候选观察）/
 *           CASE_NOT_FOUND（case_id 不存在于 cases）/ DB_UNAVAILABLE（g_db 为空）/
 *           DB_ERROR（数据库查询异常）/ LLM_UNAVAILABLE（未配置模型）/
 *           LLM_INVALID_JSON（模型输出非 JSON 或过滤后无有效内容，重试后仍失败）/ LLM_ERROR（调用失败）。
 *
 * 限制（必须人工核对）：
 *   - 结果仅供研判线索：疑似同一主体的跨镜关联基于外貌/衣着/车辆/时空可达等间接特征，
 *     不构成身份同一认定；须办案人员逐条核对原始监控、时间戳与原始记录。
 *   - 可达性基于直线距离与匀速假设，未考虑道路阻隔、楼层与停留；模型可能误判，确定性结果为参照。
 *   - DB 候选的地点/主体为文本模式提取，可能不完整；时间未知或位置未知的记录仅参与模型研判。
 *   - 本模块不写数据库、不写文件、不访问除大模型接口外的网络。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量；
 *       除入口 XzCrosscamLink 外所有辅助函数均为 static）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzCrosscamLink(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_CROSSCAM_H */
