---
name: police-equipment-orchestration
description: "警用装备智能调度与多设备蜂群联动（21 类装备 · 语义指令 · 白名单校验 · 蜂群任务 · 刑侦全流程落库）：面对无人机/机器狗/无人船、5G 执法记录仪、布控球、生命探测仪、热成像、AR 眼镜/头盔、电子脚环、蓝牙肩灯、PDT/PoC 对讲机、智能警车、移动指挥车、毒品/爆炸物检测仪、酒精检测仪、身份证/指纹采集、手机取证、UWB 基站、视图库/情指行网关、PDA/警务通等装备，完成登记接入、遥测、动作白名单校验、自然语言/语音语义调度、按任务的蜂群协同、装备健康巡检，以及生命探测/热成像→信号定位融合、抓拍/检测/取证→证据与保管链、证件/发现点→线索时间线、复核待办与告警事件。Use when 需要把多种警用/应急装备统一接入并智能调控、用一句话调度多台设备协同完成任务、做搜救/搜捕/布控/巡逻/取证/刑侦全流程装备协同、或在无硬件时做虚拟预演与安全校验。Do NOT use for 未授权的设备控制/监视、绕过设备能力白名单下发危险动作、把虚拟仿真结果当真实硬件遥测、或在大模型/设备不可用时伪造指令执行结果。"
version: 1.0.0
display_name: "警用装备智能调度（21 类装备 · 语义控制 · 蜂群任务 · 全流程联动）"
tags: ["police-equipment", "multi-device", "swarm", "semantic-control", "capability-whitelist", "drone", "bodycam", "ptz", "life-detector", "evidence-linkage", "警用装备", "蜂群", "多设备联动", "语义调度", "刑侦"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 警用装备智能调度与多设备蜂群联动

把多类警用装备统一接入一个可校验、可追溯的装备中枢：**登记装备 → 上报遥测 → 自然语言/语音语义调度 → 蜂群任务协同 → 健康巡检 → 刑侦全流程落库联动**。配套离线工具包 `plugins/equipment-swarm-kit`（21 类目录、规划、白名单校验、虚拟仿真、健康巡检、联动草稿，纯 Python 标准库）。

## 何时使用

- 用户说“让无人机去东侧热成像搜索，布控球抓拍，执法记录仪录像，发现生命点联动信号定位”；
- 需要执行搜救搜索、搜捕嫌疑人、监控布控、立体巡逻、现场取证，或**刑侦全流程装备协同**；
- 要把 PDA/警务通、执法记录仪、布控球、生命探测仪、热成像、AR 眼镜、电子脚环、对讲机、警车、检测/取证设备统一管理并按案件联动；
- 需要检查装备离线、低电量、指令积压、设备 SOS/告警并生成待办；
- 无真实硬件时，需要虚拟预演/白名单校验/策略验证（明确标注 simulated）。

## 不适用 / 护栏

- 仅限授权警务/应急/巡防/搜救场景；设备控制动作须现场人员监护，返回结果均 `requires_human_review:true`；
- **设备必须已登记且动作必须在类别/设备能力白名单内**；模型只能理解意图与规划，不能编造设备、动作或执行结果；参数仅接受白名单键；
- `sim` 虚拟设备结果必须带 `simulated:true`，不得冒充真实设备遥测；真实设备通信失败如实 `FAILED` 并保留错误信息；
- 不绕过 GB/T 28181、GA/T 1400、GA/T 947、GA/T 1987 及移动警务安全要求接入未授权专网；
- 不自动删除/篡改既有案件证据、线索与保管链；自动生成的证据/线索/待办均带来源与标记，须人工复核。

## 21 类装备目录（动作白名单节选）

| 类别 id | 装备 | 协议 | 典型动作 |
| --- | --- | --- | --- |
| `pda` | 移动警务终端/警务通/PDA | http/android/ble/nfc/usb/queue/sim | `signal_scan, identify_card, scan_qr, print_ticket, report_location, panic, locate` |
| `bodycam` | 5G 执法记录仪 | http/rtsp/gb28181/gat1400/queue/sim | `record_start, record_stop, snapshot, live_stream, locate, sos_ack` |
| `ptz_ball` | 4G/5G 移动布控球 | http/rtsp/gb28181/onvif/queue/sim | `ptz_move, zoom, snapshot, record_start, record_stop, locate, track_plate, track_face` |
| `drone` | 警用无人机 | http/rtsp/gb28181/sdk/queue/sim | `takeoff, land, rth, hover, goto, gimbal, snapshot, record_start, record_stop, thermal_scan, megaphone, locate` |
| `robot_dog` | 警用机器狗 | http/sdk/queue/sim | `stand, lie, forward, back, left, right, patrol, snapshot, record_start, stop, locate` |
| `robot_boat` | 无人船/智能感知艇 | http/sdk/queue/sim | `launch, navigate, return, snapshot, sonar_scan, stop, locate` |
| `life_detector` | 生命探测仪 | http/wifi/usb/sdk/queue/sim | `scan, locate, snapshot, stop` |
| `thermal` | 红外热成像仪 | http/rtsp/sdk/queue/sim | `snapshot, thermal_scan, record_start, record_stop, stop, locate` |
| `ar_glasses` | 警用 AR 眼镜/头盔 | http/sdk/android/queue/sim | `display_push, snapshot, identify_person, locate, record_start` |
| `e_anklet` | 电子脚环 | http/ble/uwb/queue/sim | `locate, fence_set, alarm_ack, buzz` |
| `beacon` | 蓝牙肩灯/信标 | http/ble/queue/sim | `beacon_on, beacon_off, locate, flash, sos` |
| `pdt_radio` | PDT/PoC 对讲机 | http/ble/sdk/queue/sim | `ptt_on, ptt_off, locate, message_send, sos` |
| `vehicle` | 智能警车/车载终端 | http/rtsp/gb28181/queue/sim | `locate, siren, record_start, live_stream, obd_read` |
| `mobile_command` | 移动指挥车/单兵图传 | http/rtsp/gb28181/queue/sim | `live_stream, record_start, locate, broadcast` |
| `ims_detector` | 毒品/爆炸物检测仪 | http/usb/ble/queue/sim | `sample_scan, result_get, locate` |
| `alcohol_tester` | 酒精检测仪 | http/ble/usb/queue/sim | `test, result_get, locate` |
| `id_reader` | 身份证/指纹采集 | http/usb/nfc/pcsc/queue/sim | `read_id, fingerprint, portrait` |
| `phone_forensics` | 手机取证/电子数据设备 | http/usb/sdk/queue/sim | `analyze, export` |
| `uwb_anchor` | UWB/室内定位基站 | http/uwb/ble/queue/sim | `locate, calibrate, beacon` |
| `gateway` | 视图库/接处警/情指行网关 | http/rest/queue/sim | `sync_case, push_view, pull_alarm` |
| `custom` | 自定义设备 | http/sim/queue | `ping, status, locate, stop`（可扩展 `capabilities`） |

通用动作：`ping, status, stream_probe`（RTSP 真实 OPTIONS/DESCRIBE 探测）。

## 接入协议（犀照后端 `/equip/*`）

| 协议 | 真实行为 | 适用 |
| --- | --- | --- |
| `http/https` | `POST {endpoint}/command`，体 `{command_id,device_id,action,params,case_id,mission_id,ts}`；解析响应并同步在线/电量/坐标/状态；失败如实 FAILED | 支持 HTTP API 的设备/网关/自建适配器 |
| `tcp` | 连接 `host:port`，发送一行 JSON 指令，读取一行/JSON 响应并同步遥测 | 串口服务器、RS485 网关、工业设备、警务通 Socket |
| `rtsp` | `stream_probe` 发 OPTIONS+DESCRIBE，解析 RTSP 状态与 SDP 轨道（m=video/m=audio、a=control）；返回 `rtsp_url` 可用于视频源接入 | 执法记录仪/布控球/摄像机可达性核验 |
| `queue` | 指令入队，设备/网关 `GET /equip/commands?id=` 拉取、`POST /equip/ack` 回执（DONE/FAILED + result） | GB28181/ONVIF/PDT/BLE/USB/SDK 等经网关适配 |
| `sim` | 内置确定性虚拟仿真，结果强制 `simulated:true` | 演示/培训/策略预演/自动化测试 |

核心接口：`GET /equip/catalog` · `POST /equip/register` · `GET /equip/list` · `GET /equip/status?case_id=` · `POST /equip/telemetry` · `POST /equip/command` · `GET /equip/commands` · `POST /equip/ack` · `POST /equip/remove` · `GET /equip/health` · `GET /equip/events` · `POST /equip/mission` · `GET /equip/missions` · `POST /equip/nl` · `POST /equip/linkage` · `POST /equip/seed_demo`（仅虚拟演示）。

## 语义调度（`/equip/nl`）

请求：`{"text":"先让无人机起飞对东侧热成像搜索，再让布控球抓拍，执法记录仪开始录像，发现生命点就联动信号定位","case_id":"A1","execute":true}`
流程：
1. 读取已登记装备清单与每台设备允许动作；大模型只输出严格 JSON：`{"intent","summary","steps":[{"device_id","action","params","label","reason"}]}`，最多 6 步；
2. C 侧校验：device_id 必须存在；action 必须在类别/设备能力白名单；params 仅保留白名单键（数值/布尔/短字符串/简单数组）；非法步骤丢弃并记入 `warnings`，全部非法则 `INVALID_PLAN` 不执行；
3. 按序执行（sim/http/tcp/queue），返回每步真实 `status` 与 `command_id`、`answer`、`mission_id`；大模型不可用/失败如实 `AI_UNAVAILABLE/AI_ERROR/AI_INVALID_JSON`；
4. 自动触发装备联动。

## 蜂群任务（`/equip/mission`）

`goal` 支持 `search_rescue / search_suspect / surveil / patrol / forensics / case_full`（亦支持中文别名）。
- 每步按类别选择装备：同 `case_id` 优先（+500）> 在线（+200）> 电量×0.5 > 直连协议（http/https/tcp +30）；
- 缺装备类别对应步骤 `SKIPPED` 并注明“未接入该类装备”，不伪造；
- `case_full` 为 13 步刑侦全流程装备协同（PDA 信号扫描、生命探测、热成像、无人机、机器狗、布控球、记录仪、AR、警车、手机取证、身份证、IMS、酒精检测）；
- 返回 `mission_id`、`status`（COMPLETED/PARTIAL/QUEUED/FAILED/NO_DEVICE）、`counts`、`steps`、`summary`、`linkage`，写入 `equip_missions` 与审计。

## 刑侦全流程联动落库

装备执行结果在 `/equip/mission`、`/equip/nl`、`/equip/linkage` 中自动联动：
- **生命探测/热成像/无人机检测点**（`detections`/`hotspots`）→ 写入信号定位 `sigloc`（role=sensor）并尝试 `sigloc` 融合求解（生命-only 可产出 `life_sensor_fusion` 估计）；
- **抓拍图/图传流**（`image`/`stream_url`）、**检测结果**（`sample_scan`/`test`）、**电子数据**（`analyze`/`export`）→ 生成案件证据（`evidence`，SHA-256 哈希 + `evidence_custody` 保管链首条 DISCOVERED），来源记录 `equip:<device>:<command_id>[:simulated]`，虚拟数据描述带 `[虚拟演示数据]`；
- **证件读取/发现点** → 写入询问线索时间线 `inquiry_clues`（`identity`/`equip_detection`）；
- 自动生成 `agent_todos` 复核待办（有生命热成像点则 high 优先级）；
- 装备遥测 `status` 含 `SOS/ALARM/PANIC/EMERGENCY` → 写 `equip_events`（device_alarm，high）+ 高优待办 + 审计。

## 健康巡检（`/equip/health`）

输出问题清单与建议：离线 >90s、低电量 <20%、指令 PENDING >30s 未回执、设备告警状态；同时写 `equip_events`；不虚构在线状态，判定基于真实遥测时间戳与回执记录。

## 自测建议

- 目录校验：`equip_catalog.py` `check:{category:"drone",action:"takeoff"}` 允许，`fly_to_moon` 拒绝；
- 规则规划：缺无人机/热成像设备时 `search_rescue` 对应步骤 `SKIPPED`，其余按同案/在线/电量选设备；
- 协议：本地启动 HTTP/TCP/RTSP 模拟设备，分别验证 `/equip/command` 直连、TCP 行协议、`stream_probe` 解析 SDP 轨道、queue 拉取/回执；
- 全流程：seed_demo 后 `/equip/mission {goal:"case_full"}` 应 13 步完成，并生成 ≥6 份证据（含保管链）、≥2 条线索、≥1 条待办，生命/热成像点写入 sigloc 且求解成功；
- 语义：`/equip/nl` 一句话多设备指令应经白名单校验执行，非法动作不入计划；
- 异常：未登记装备/设备不存在/动作不支持/大模型不可用均返回真实错误或 skipped，不得伪造执行成功。
