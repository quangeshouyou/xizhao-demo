#ifndef XZ_SPACETIME_H
#define XZ_SPACETIME_H

/* 犀照 · 时空轨迹可达性推理引擎（只读纯计算：位置解析 + 时间解析 + 速度约束判定 + 多主体同现检测）
 *
 * 建议 HTTP 接入（由主线程 agent_api.c 挂载，本模块不修改任何路由文件）：
 *   POST /spacetime/check
 *   处理：HandleJsonComputeHttp(..., XzSpacetimeCheck, "时空轨迹核验失败")，与 /timeline/build 同构。
 *   只读纯计算：不读数据库、不写文件、不访问网络，仅使用 cJSON 做 JSON 解析/生成。
 *
 * 入口：char* XzSpacetimeCheck(const char* req_json, char* err, int err_cap);
 *   返回 malloc 字符串（调用方 free()）；失败时同样返回带 ok:false 的 JSON（并写入 err）。
 *
 * 请求 JSON：
 * {
 *   "scene": {
 *     "dims": {"x":30,"y":3,"z":20},
 *     "objects":[{"id":"o1","name":"东门","type":"gate","min":[x,y,z],"max":[x,y,z]}],
 *     "anchors":[{"id":"a1","label":"血迹","x":0.5,"y":0.1,"z":0.5}],
 *     "rooms":[...]
 *   },
 *   "events":[
 *     {"id":"e1","subject":"张三","time":"2026-12-20 14:00:00","place":"东门","source":"监控"},
 *     {"id":"e2","subject":"张三","time":"2026-12-20 14:02:00","place":"仓库后门",
 *      "pos":[x,y,z],"end":"可选区间结束时间"}
 *   ],
 *   "options":{"walk_mps":1.5,"jog_mps":3.0,"run_mps":5.0,"drive_mps":12.0,
 *              "same_place_radius":1.5,"coincide_window_s":60}
 * }
 *
 * 位置解析（每个事件独立）：
 *   1) pos 优先：支持 [x,y,z] 或 {"x":..,"y":..,"z":..} 三个有限数值；
 *   2) 否则 place 匹配 scene.objects / scene.rooms 的 id 或 name（去 ASCII 空白、忽略 ASCII 大小写；
 *      先精确 id/name，再包含匹配取最长名称；简单别名 门口->门/入口、入口->门、窗边/窗户->窗）；
 *      再匹配 scene.anchors 的 id 或 label，锚点坐标为归一化值 × dims（小 AABB 中心即该点）；
 *   3) 无场景 / 无匹配 / 缺少有效 dims（仅锚点）-> 位置未知（unknown）。
 *
 * 时间解析：自行实现 civil->days（不依赖 timegm/localtime，跨平台含 OHOS 可用），
 *   支持 "YYYY-MM-DD HH:MM:SS"、"YYYY-MM-DDTHH:MM:SS"、"YYYY/MM/DD HH:MM:SS"、
 *   "HH:MM:SS"（同一天，自 00:00 起）；秒可省略（按 0），忽略末尾 Z；解析失败/非法日期 -> 未知。
 *
 * 可达性判定：同一 subject 的事件按时间升序（时间未知者排后），比较相邻对：
 *   time_gap_s = t2 - t1；distance_m = 欧氏距离；required_mps = distance_m / max(1, time_gap_s)；
 *   - 位置或时间未知                          -> unknown
 *   - time_gap_s <= 0 且 distance_m > 0        -> impossible（同刻异地）
 *   - required <= walk_mps                     -> feasible，transport "步行"
 *   - required <= jog_mps                      -> tight，transport "慢跑"
 *   - required <= run_mps                      -> tight，transport "奔跑"
 *   - required <= drive_mps                    -> tight，transport "驾车"
 *   - required >  drive_mps                    -> impossible，transport "超出驾车速度"
 *
 * 同现检测：不同 subject 的事件对，位置相同（同 object_id 或距离 <= same_place_radius）且
 *   时间接近（|t2-t1| <= coincide_window_s，或事件 end 区间相交）-> 按地点/对象合并为组（最多 12 组）。
 *
 * 成功返回（所有数组始终存在；数值四舍五入到 3 位小数；未知数值为 null）：
 *   {"ok":true,"tool":"spacetime_check","event_count":N,
 *    "pairs":[{a,b,subject,t1,t2,place1,place2,time_gap_s,distance_m,required_mps,
 *              status,transport,explanation,a_source,b_source}],
 *    "coincidences":[{place,object_id,events:[id...],subjects:[...],overlap_s?,explanation}],
 *    "summary":{total_pairs,feasible,tight,impossible,unknown,coincidence_count,text},
 *    "suggestions":["中文建议..."],"clarifications":["中文说明..."]}
 * 失败返回：
 *   {"ok":false,"tool":"spacetime_check","code":"NO_INPUT|BAD_REQUEST","message":"..."}
 *   - 空 events -> NO_INPUT；非法 JSON / 根非对象 / events 非数组 -> BAD_REQUEST。
 *
 * 兼容：C99 / OHOS clang（不出现多字节字符常量；仅普通 UTF-8 字符串字面量）。 */

#ifdef __cplusplus
extern "C" {
#endif

char* XzSpacetimeCheck(const char* req_json, char* err, int err_cap);

#ifdef __cplusplus
}
#endif

#endif /* XZ_SPACETIME_H */
