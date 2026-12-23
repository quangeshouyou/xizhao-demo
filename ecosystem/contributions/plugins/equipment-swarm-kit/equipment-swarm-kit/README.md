# equipment-swarm-kit

警用装备智能中枢离线工具包（纯 Python 标准库，无第三方依赖，Python ≥ 3.9）。与犀照后端 `c_app/xz_equip.c` 的 21 类装备目录与 `/equip/*` 接口契约保持一致，可用于任何“多设备智能体”的装备规划、白名单校验、虚拟预演、健康巡检与刑侦全流程联动草稿生成。

| 工具 | 作用 | 输入 | 关键输出 |
| --- | --- | --- | --- |
| `tools/equip_catalog.py` | 21 类警用装备目录、协议、动作能力白名单查询与校验 | `{}` / `{category}` / `{find_action}` / `{check:{category,action,capabilities?}}` | `categories[{id,label,group,protocols,actions}]`、`drivers`、`allowed` |
| `tools/equip_plan.py` | 蜂群任务规划（干跑）与显式步骤白名单/参数校验 | `{goal,devices,case_id?,params?}` 或 `{devices,steps:[{device_id,action,params}]}` | `steps`、`counts{planned,skipped}`、`warnings`、`summary` |
| `tools/equip_sim.py` | 确定性虚拟仿真执行（全部结果 `simulated:true`） | `{devices:[{id,category,x,y,battery...}],steps:[{device_id,action,params}]}` | `results`、`telemetry`、`counts{done,failed}` |
| `tools/equip_linkage.py` | 执行结果 → 生命点/证据草稿/线索草稿/待办草稿 | `{case_id,steps:[{device_id,action,result,...}]}` | `life_points`、`evidence_drafts`、`clue_drafts`、`todo_drafts`、`counts` |
| `tools/equip_health.py` | 离线/低电量/指令积压/告警状态巡检 | `{devices:[{id,battery,last_seen_s_ago,online,status,pending_commands}]}` | `problems`、`events`、`problem_count` |

统一 CLI：`python tools/<tool>.py --json '<json>'` 或从 stdin 读取；输出 UTF-8 JSON，非法输入返回 `ok=false` 且退出码 1。

## 内置 21 类装备

PDA/警务通、5G 执法记录仪、布控球、无人机、机器狗、无人船/感知艇、生命探测仪、热成像、AR 眼镜/头盔、电子脚环、蓝牙肩灯/信标、PDT/PoC 对讲机、智能警车、移动指挥车、毒品/爆炸物检测仪、酒精检测仪、身份证/指纹采集、手机取证、UWB 基站、视图库/情指行网关、自定义设备。

每类含协议列表与动作白名单（如无人机 `takeoff,land,rth,hover,goto,gimbal,snapshot,record_start,record_stop,thermal_scan,megaphone,locate`）。`ping/status/stream_probe` 为通用动作。

## 蜂群任务目标

- `search_rescue`（搜救搜索）：生命探测、热成像、无人机、机器狗、布控球、执法记录仪、PDA 信号扫描/位置、肩灯、电子脚环
- `search_suspect`（搜捕嫌疑人）：布控球抓拍/车牌、记录仪、无人机、机器狗、PDA、脚环、警车、AR 眼镜
- `surveil`（监控布控）：布控球、记录仪、无人机、指挥车、车载录像
- `patrol`（立体巡逻）：警车、机器狗、无人机、肩灯、PDA、AR 眼镜
- `forensics`（现场取证）：记录仪、AR、手机取证、身份证、IMS 检测、酒精检测
- `case_full`（刑侦全流程 13 步）：覆盖扫描/探测/热成像/巡查/抓拍/录像/取证/读证/检测

设备选择优先级：同 `case_id` 优先 > 在线 > 高电量 > 直连协议（http/https/tcp）优先；缺某类装备对应步骤如实 `SKIPPED` 并写明原因。显式步骤最多 6 步，动作必须在类别或设备额外 `capabilities` 白名单内，参数仅保留白名单键（x,y,lat,lng,alt,angle,pan,tilt,zoom,seconds,text,distance,direction,plate,name,threshold,duration,route,hotspot,radius,channel,mode,fence,megaphone,area,target,source,tag,person,dx,dy,waypoints,count,speed,heading,azimuth,floor,note,id_no,sample,device）。

## 与犀照后端配合

- 真实设备接入：`POST /equip/register`（category/protocol/endpoint），支持 `http/https`（`POST {endpoint}/command` 直连）、`tcp`（一行 JSON 请求/响应）、`rtsp`（`stream_probe` 真实 OPTIONS+DESCRIBE 解析 SDP 轨道）、`queue`（`GET /equip/commands` + `POST /equip/ack` 网关）；`sim` 为虚拟演示。
- 语义调度：`POST /equip/nl`（大模型规划 1~6 步 → C 侧白名单校验 → 执行并返回 `command_id`）。
- 蜂群任务：`POST /equip/mission`（规则目标或 `case_full`），自动联动 `sigloc` 生命/热成像点融合、生成案件证据（SHA-256+保管链）、线索时间线、待办、告警事件。
- 本工具包的 `equip_plan` 可在下发前干跑校验；`equip_sim` 可在无硬件时验证策略；`equip_linkage` 与后端联动字段一一对应。

## 自测

```bash
python tests/test_kit.py -v
```

## 边界

- 目录与共识协议基于公开警用采购/装备资料整理，具体厂商私有 SDK 需按厂商文档适配；混合平台以犀照 `/equip/*` 为准。
- `equip_sim` 输出全部为虚拟仿真（`simulated:true`），不代表真实硬件动作；真实控制请使用后端 `http/tcp/queue` 驱动，并人工监护物理动作。
- 工具包不直接写数据库，也不修改真实设备；它输出确定性规划/校验/预演/联动草稿。
