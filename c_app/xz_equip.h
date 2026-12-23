#ifndef XZ_EQUIP_H
#define XZ_EQUIP_H

/* 犀照 · 警用装备智能中枢（全类别装备登记/遥测/指令/语义调度/蜂群任务/健康巡检）
 * 纯 C99 + SQLite + cJSON；不引入第三方依赖；双端（Windows 桌面 / 鸿蒙电脑）同源。
 *
 * HTTP 路由（agent_api.c 挂载）：
 *   GET/POST /equip/catalog    装备类别与能力目录
 *   POST     /equip/register   登记/更新装备（category/protocol/endpoint/case_id/...）
 *   GET/POST /equip/list       装备列表（可按 case_id/category 过滤）
 *   GET/POST /equip/status     单机详情 + 最近遥测 + 待回执指令
 *   POST     /equip/telemetry  装备遥测上报（任何协议；更新在线/电量/位置/状态）
 *   POST     /equip/command    下发指令（sim 内置仿真执行；http 直连转发；其余入队等设备拉取）
 *   GET      /equip/commands   装备拉取待执行指令
 *   POST     /equip/ack        设备回执（DONE/FAILED + result，可携带遥测字段）
 *   POST     /equip/remove     移除装备
 *   GET      /equip/health     装备健康/离线/低电量/积压指令巡检 + 事件
 *   POST     /equip/mission    规则蜂群任务（search_rescue/search_suspect/surveil/patrol/forensics）
 *   POST     /equip/nl         自然语言/语音语义调度（大模型规划→严格校验→执行→可追溯结果）
 *   GET      /equip/missions   最近任务记录
 *   POST     /equip/seed_demo  登记一组明确标注为虚拟演示的 sim 装备（仅演示/测试，不冒充真实硬件）
 *   GET      /equip/events     装备事件/告警
 *
 * 真实设备协议：
 *   - protocol=http/https + endpoint：POST {endpoint}/command（若 endpoint 已含 /command 则直接使用），
 *     请求体 {command_id,device_id,action,params,case_id,mission_id,ts}；响应 JSON 作为执行结果，
 *     并从响应顶层/telemetry 字段同步在线状态、电量、坐标、状态。失败如实标记 FAILED 并记录错误。
 *   - protocol=sim：内置虚拟仿真器（响应明确带 simulated:true），仅用于演示与自动化验证。
 *   - 其他协议（rtsp/gb28181/onvif/pdt/ble/usb/sdk/...）：指令进入设备网关队列，
 *     由现场网关/设备通过 GET /equip/commands -> POST /equip/ack 拉取回执；不伪造执行结果。
 *
 * 语义调度（/equip/nl）：
 *   - 真实大模型（AiJsonSimpleRoleMax）读取装备类别能力白名单 + 当前登记的设备清单，
 *     把用户一句话解析为 1~6 步结构化设备指令 {device_id, action, params, label, reason}；
 *     C 侧严格校验：设备必须存在、动作必须在类别/设备能力白名单内、参数键白名单过滤；
 *     大模型不能编造设备或动作，不能直接产生控制台/命令执行以外的副作用。
 *   - 校验通过后按序真实执行（sim/http/queue），返回计划、每步真实状态与可追溯指令 ID；
 *     大模型不可用/失败如实返回 AI_UNAVAILABLE/AI_ERROR/AI_INVALID_JSON，不伪造结果。
 *
 * 蜂群任务（/equip/mission）：
 *   - 按任务目标（搜索救援/搜捕/布控/巡逻/现场取证）从已登记装备中按类别匹配最优设备
 *     （优先同案件、在线、电量高），协同编排多台装备；缺某类设备则该步如实 SKIPPED 并说明。
 */
char* XzEquipAction(const char* action, const char* req_json, char* err, int err_cap);

#endif
