---
name: emergency-signal-localization
description: "应急无线信号定位（星闪 NearLink / 蓝牙 BLE / Wi-Fi / GNSS 多机交叉 · 生命探测融合 · ARPA 矢量预测）：在报警人（手机/手表/信标）身陷险境或需要搜寻嫌疑人/走失人员时，用一台或多台采集端扫描周边无线信号（Wi-Fi BSSID、BLE 地址、星闪地址、RSSI、GNSS），上报后做 RSSI→距离、锚点自校准、双机圆交会/多站加权最小二乘、指纹 kNN、GNSS 投影、生命探测点融合，输出目标位置/置信半径/方位/水平距离/垂直高差/速度矢量/轨迹预测/CPA-TCPA 风险与雷达图；支持自然语言/语音语义指令（/sigloc/nl）。Use when 需要在室内外快速定位发出无线信号的求助者/嫌疑人设备、两台出警终端交叉定位、融合生命探测与信号指纹缩小范围、或需要类 ARPA 运动预测与避碰风险。Do NOT use for 未授权的跟踪/监视、采集通信内容、把 RSSI 当作精确测距鉴定结论、或在大模型不可用时伪造定位坐标。"
version: 1.1.0
display_name: "应急无线信号定位（星闪/蓝牙/Wi-Fi 多机交叉 · 生命探测 · ARPA 预测）"
tags: ["emergency-rescue", "nearlink", "ble", "wifi", "rssi-localization", "multilateration", "fingerprint", "arpa", "life-detector", "定位", "搜救", "星闪", "多机交叉"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 应急无线信号定位（星闪/蓝牙/Wi-Fi 多机交叉 · 生命探测 · ARPA 预测）

在出警/救援现场，报警人（手机、手表、求救信标）或目标设备会通过**星闪（NearLink）/蓝牙 BLE/Wi-Fi** 暴露或广播信号。本技能定义一套**真实可落地**的采集 → 上报 → 多机交叉 → 融合解算 → 语义交互流程：闻简手机端扫描信号并上报，犀照（Windows/鸿蒙电脑）后端求解并返回可追溯位置、雷达显示、速度矢量与 ARPA（CPA/TCPA）预测。适用于刑侦搜救/追捕、消防应急、矿山/地下室搜救、室内资产与人员寻找等通用场景。

配套离线算法工具包：`plugins/signal-localization-kit`（RSSI→距离与多站求解、指纹 kNN、ARPA CPA/TCPA、稳健融合跟踪 `fusion_tracker`，纯 Python 标准库，23 项自测通过）。

## 何时使用

- 报警人身处险境、其手机/手表/求救信标发出星闪/BLE/Wi-Fi 信号，需要在现场快速缩小搜索范围；
- 两名出警人员各带一台闻简，对**同一案件/同一目标信号**分别扫描上报，做双机交叉定位；
- 现场已有 AP/蓝牙信标锚点、或预先采集过无线信号指纹库（walk-survey），需要融合位置；
- 叠加生命探测仪（雷达/音频/热成像等）给出的点位，与无线定位/指纹/GNSS 融合；
- 目标在移动，需要计算速度、航向、未来 5/10/30 秒预测位置与相对台站的 CPA/TCPA 风险（类船舶 ARPA 思路）；
- 用一句自然语言（“用两台闻简交叉定位这个蓝牙手表”“找报警人位置”）触发定位/查询。

## 不适用 / 护栏

- 仅限**授权应急/警务/搜救**场景；不得用于未授权跟踪、监视或窥探他人隐私；
- 只使用信号的地址/名称/RSSI 等链路元数据，**不采集、不解析通信内容**；
- RSSI 定位受多径、遮挡、握持姿态影响，结果是**候选/估计与置信半径**，不构成测量鉴定结论，须现场人工核实；
- 两站交会在无其他证据时天然存在镜像歧义，必须输出两个候选并标明 `ambiguous`，不得隐去；
- 大模型只能做诊断与参数修整建议（调整路径损耗指数 n/tx、剔除异常观测）；**最终坐标必须由确定性求解器给出**，模型不得编造坐标；模型不可用/失败须如实返回错误，不得伪造定位；
- 目标设备为求救者本人时应有明确授权（主动开启求救信标/告知）；涉及第三人设备须依法授权。

## 端到端流程

1. **闻简采集**（移动端）
   - 申请权限：`ohos.permission.APPROXIMATELY_LOCATION`、`ohos.permission.LOCATION`、`ohos.permission.ACCESS_BLUETOOTH`、`ohos.permission.ACCESS_NEARLINK`（Wi-Fi 需 `GET_WIFI_INFO`/`SET_WIFI_INFO`）。
   - 扫描：`wifiManager`（BSSID/SSID/RSSI/frequency）、`ble.startBLEScan`（address/name/rssi）、`NearLinkKit` 星闪扫描（address/name/rssi）、`geoLocationManager.getCurrentLocation`（GNSS 经纬度/精度）。
   - 可选：开启**星闪求救信标**（`advertising.startAdvertising`，serviceUuids 标识求救）供搜救端扫描发现；允许手动选择目标地址（BLE/NearLink address 或 Wi-Fi BSSID）。
2. **上报**：`POST /sigloc/ingest`（写库 + 审计）——单条或 `scans[]`（支持两台闻简分别上报）。
3. **求解**：`POST /sigloc/solve`（见下）。同案件 ±10 分钟内、同一目标的多台采集自动按 `device_id` 去重合并（每个设备取最新一次采集）进行交叉定位。
4. **语义交互**：`POST /sigloc/nl`（自然语言 → 严格 JSON 指令 `solve|latest|scans` + 可选 target → 执行并返回）。模型只解析意图，坐标来自求解器。
5. **展示**：雷达画布（本机/队友台站、目标闪烁周期随距离变化、置信圆、镜像候选、锚点、指纹/生命探测点、速度箭头与预测点）；结果面板列方位/水平距离/高度/速度/ARPA 诊断。

## 接口契约（核心）

### `POST /sigloc/ingest`
请求（单个 scan 或 `{"scans":[...]}`）：
```json
{
  "case_id": "A2026-00001",
  "device_id": "WN-1234",
  "device_name": "闻简",
  "role": "rescue",                // rescue | target | sos | sensor
  "gnss": {"lat": 39.90, "lng": 116.40, "accuracy": 8},
  "station": {"x": 0, "y": 0},     // 可选：室内局部台站坐标(米)；无 station 时用各自 GNSS 投影到局部平面
  "alt": 20,                        // 可选：台站/本机高程(米)
  "target": {"kind": "ble", "id": "AA:BB:CC:DD:EE:02"},  // 可选：目标信号
  "target_alt": 12,                 // 可选：目标高程（GNSS/人工）
  "wifi": [{"bssid": "00:11:22:33:44:55", "ssid": "AP1", "rssi": -72}],
  "ble": [{"address": "AA:BB:CC:DD:EE:02", "name": "Watch", "rssi": -74}],
  "nearlink": [{"address": "11:22:33:AA:BB:FF", "name": "NearLink-Watch", "rssi": -68}],
  "life": [{"x": 4, "y": 3, "strength": 0.9, "accuracy": 3, "source": "life_radar"}],  // 可选：生命探测点
  "auto_fp": true                  // 可选（或 role=survey）：带台站坐标的采集自动保存为该位置指纹（0.5m 内覆盖更新）
}
```
响应：`{"ok":true,"saved":n,"fingerprints_saved":n,"scan_id":"...","scan_ids":[...],"counts":{"wifi":..,"ble":..,"nearlink":..,"total":..}}`
说明：同一案件内同一设备/同位置（±1m）的多次采集在求解时按**中值滤波**合并抗单次离群；同一设备在不同位置（>1m）的采集作为多个虚拟台站参与交叉定位（边走边测多点融合）；3 台及以上自动走多站 WLS。

### `POST /sigloc/solve`
请求：`{"case_id":"...","scan_id":"..."|"scan_ids":[...]|"scans":[...],"target_kind":"ble|nearlink|wifi","target_id":"...","use_llm":true,"include_siblings":true,"grid":true,"ranges":[{"device":"RTT-A","x":0,"y":0,"distance_m":5.0,"sigma_m":0.4}]}`
（`target_*` 可省略，服务端按跨台站共现次数+均值+波形稳定性+非Wi-Fi偏好+历史目标关联自动评分选择；`ranges` 为硬件测距观测（Wi-Fi RTT 802.11mc / UWB / 星闪测距），可单独或与 RSSI 混合求解；`grid=false` 可关闭网格后验。）
**墙体/障碍**：`POST /sigloc/barrier` `{case_id,x1,y1,x2,y2,loss_db,note}` 添加/更新（`delete:true,id` 删除）；`GET /sigloc/barriers?case_id=` 查看。求解时台站→目标连线穿墙则按 dB 加回等效自由空间 RSSI 并迭代重算（最多 3 轮）。
响应（节选）：
```json
{
 "ok": true,
 "estimate": {"x":4.14,"y":2.86,"radius_m":3.1,"confidence":0.69,"method":"two_station_intersection+fingerprint_knn","ambiguous":false,"lat":null,"lng":null},
 "candidates": [{"x":4,"y":3.02,"residual_m":0,"note":"station_circle_intersection"},{"x":4,"y":-3.02,"residual_m":0,"note":"station_circle_intersection_mirror"}],
 "stations": [{"device_id":"WN-A","x":0,"y":0,"rssi":-74.4,"dist_m":5.01,"horiz_dist_m":4.39,"azimuth_deg":65.6,"blink_ms":491,"strength":0.43}],
 "vector": {"available":true,"vx_mps":0.13,"vy_mps":0.46,"speed_mps":0.48,"speed_kmh":1.7,"course_deg":15.8,"predictions":[{"t_s":5,"x":5.05,"y":5.53}]},
 "arpa": [{"observer_device":"WN-A","range_m":5.44,"bearing_deg":53.9,"cpa_m":5.44,"tcpa_s":0,"risk":"medium"}],
 "vertical": {"available":true,"target_alt_m":12,"station_alt_m":20,"vertical_m":-8},
 "life_sensors": {"used":true,"x":4,"y":3,"radius_m":3},
 "fingerprint": {"matched":true,"x":4.2,"y":2.8,"radius_m":2.5},
 "ai": {"used":true,"applied":true,"diagnosis":"...","reasoning":"...","applied_path_n":2.3},
 "fusion": {"method":"grid_bayes","used":true,"posterior_radius_m":8.1,"sigma_m":4.05,"effective_n":338.3,"prior_used":true,"multimodal":false,"best_mode_prob":0.42,"candidates":[{"x":7,"y":0,"prob":0.42}]},
 "robust": {"groups":2,"samples_total":4,"outlier_count":1,"outliers":[3],"ranging_used":0},
 "barriers": {"count":1,"applied":true,"crossings":1,"total_loss_db":10},
 "target_candidates": [{"kind":"ble","id":"AA:...","stations":2,"mean_rssi":-62,"std_db":0,"score":143,"selected":true}],
 "track": [{"ts":...,"x":5,"y":0,"radius_m":6.3}, {"ts":...,"x":7.9,"y":0,"current":true}],
 "estimate_id": "se_...", "ai_enhanced": true
}
```
台站项新增：`source`（rssi/ranging）、`samples`（聚合采样数）、`rssi_std_db`（MAD 稳健波动）、`excluded/reject_reason`（被稳健剔除）、`wall_loss_db`（穿墙补偿）。

### `POST /sigloc/nl`
请求：`{"text":"用两台闻简交叉定位这个蓝牙手表 AA:BB:CC:DD:EE:02","case_id":"...","use_llm":true}`；支持动作 `solve|latest|scans|barriers|fingerprints|anchors`，返回 `{ok, interpreted:{action,case_id,target_kind,target_id}, answer, result:{...}}`。大模型不可用时返回 `AI_UNAVAILABLE` 真实错误（调用方回退确定性求解）。

## 数学方法（确定性、可追溯）

- **RSSI→距离**：对数距离路径损耗 `d = 10^((tx - rssi)/(10*n))`（默认 tx=-59dBm, n=2.2）；距离不确定度按 `rssi±4dB` 换算。
- **锚点自校准**：对场景中已知坐标的 AP/BLE/星闪锚点（`POST /sigloc/anchor`），用多组 `(log10(d), rssi)` 最小二乘拟合 `n/tx`（≥4 组且残差好时启用并记录）。
- **双机交叉**：两台台站（或同一机移动两步）各得距离圆，求交得两个镜像候选；≥3 站用 Gauss-Newton 加权最小二乘求唯一解与不确定度（置信半径）。
- **指纹 kNN**：`POST /sigloc/fingerprint` 保存 `(x,y,signals)` 采样点；求解时按共享信号 MAE + 缺失惩罚取 top-k 加权坐标与散布半径（共享≥2、误差阈值 14dB 内有效）。
- **生命探测融合**：`life[]` 点位按强度/(精度²) 加权作为独立位置估计，同时参与两站镜像消歧。
- **GNSS 投影**：以多站/参考点 GNSS 均值为原点，经纬度转局部平面米（equirectangular），输出本地坐标并可逆变换回经纬度。
- **速度矢量/ARPA**：同一案件同一目标与上一条估计的 ts 差 ≥2s 时，`vx/vy=(dx/dt,dy/dt)`，航向 0°=北（y+）；预测 +5/+10/+30s 位置；对每个台站观察者按相对运动求 `TCPA=max(0, -(r·v)/(v·v))`、`CPA=|r+v·TCPA|`；`CPA≤3m 且 TCPA≤30s→high`，`≤8m 且 ≤60s→medium`，否则 low；无速度矢量时 `risk=unknown`。
- **雷达/闪烁**：目标距最近台站水平距离 `d` → `blink_ms=clamp(250+55*d, 250, 2600)`（**越近越快**），强度 `clamp((rssi+100)/60,0.05,1)`（越远越弱）；雷达中心取最近台站，显示方位/距离环、队友台站、候选镜像、锚点、生命探测点与预测轨迹。
- **稳健剔除与墙体**：Gauss-Newton 迭代内使用 Huber 权重（|残差|>2m 线性降权）；≥4 组观测用留一子集 RANSAC（内点阈 `max(2.2m, 1.8σd)`，内点最多/中位残差最小）剔除异常台站并重算；墙体/障碍按线段相交计衰减，观测 RSSI 加回衰减后重算距离并迭代至收敛。
- **网格贝叶斯融合/连续跟踪**：在几何解附近（R=clamp(1.8·rad+4,7,30)m，格点≤120×120）按 RSSI 高斯似然（σdB=clamp(4.2/√samples,2.2,5)）、测距高斯似然、穿墙衰减、指纹、生命探测、目标 GNSS 与上一条同目标估计的运动先验（预测位置=上一位置+速度×Δt，σ=clamp(max(上次半径,3)+0.6·速度·Δt,3,60)）逐点加权，输出后验均值/σ/2σ 半径/有效粒子数/多峰候选概率；存在额外证据或先验时采用后验均值，仅 RSSI 时保留确定性几何点估计并融合后验半径，多峰时保持歧义候选不强行合并。输出 `track` 历史轨迹（最近 12 条+当前）。
- **大模型修整**：把观测/残差/候选/指纹/生命探测/样本数/墙体/稳健剔除信息（不含原始敏感数据）交模型输出 `{diagnosis,reasoning,path_n?,tx_power?,exclude?}`；严格校验范围（n∈[1.5,4.0]，tx∈[-95,-40]，exclude 仅索引），**仅在残差改善时应用**，否则保留基线并注明；大模型坐标绝不采用。

## 参数与配置

| 名称 | 说明 | 默认 |
| --- | --- | --- |
| `tx_power` | 1 米参考 RSSI (dBm) | -59 |
| `path_n` | 路径损耗指数 | 2.2 |
| 锚点 | `POST /sigloc/anchor` `{case_id,kind,bssid,x,y,tx_power,path_n}`（或 `delete:true`） | — |
| 指纹点 | `POST /sigloc/fingerprint` `{case_id,x,y,wifi/ble/nearlink/signals}` | — |
| 合并窗口 | 同一案件多设备采集合入时间窗 | ±600 秒 |

## 精度与边界

- 室外 GNSS 良好时可直接用目标 GNSS（若求救端能上报自身经纬度）；RSSI 交叉适合 GNSS 不可用的室内/楼宇/地下场景；
- 精度典型 2–8 米（受多径/遮挡/天线方向影响）；锚点自校准 + 指纹 + 生命探测 + 第三台闻简/移动再测可显著改善；
- 两站仅给两个镜像候选，必须借助指纹/生命探测/目标 GNSS/第三站消歧；
- 垂直高差需提供 `alt`/`target_alt`（GNSS 高度或人工）；否则明确输出不可用；
- 星闪扫描/广播依赖设备硬件与 `ACCESS_NEARLINK` 权限，不支持时如实报错；Wi-Fi 扫描需定位权限，部分系统会随机化 BSSID（需授权/校准）；
- 生命探测需具体设备的点位/强度输入（`life[]`），本技能不含特定生命探测仪私有 SDK 适配。

## 自测建议

- 合成场景：两台台站 (0,0)/(10,0)，目标 (4,3)，按 `tx=-59,n=2.2` 生成 RSSI（约 -74.4/-77.2 dBm）→ 求解应落在 (4,3) 附近，候选含 (4,3.02) 与镜像 (4,-3.02)；
- 两次定位间隔 ≥2s 并移动目标 → 检查 `vector.speed_mps/course_deg/predictions` 与 `arpa[].cpa_m/tcpa_s/risk`；
- `POST /sigloc/nl` 说“用两台闻简交叉定位这个蓝牙手表 <地址>” → 应解析为 `solve` 并返回估计；
- 异常输入（无证据、无目标、两站无交会）应返回真实错误或 `ambiguous:true`，不得伪造坐标。
- 多次采样：同设备同位置 3 次采样（[-74,-74,-100]）应取中值 -74 并标记 `samples=3`；4 台站含 1 个 -40dBm 离群台站应 `robust.outlier_count=1` 并剔除；单段墙体 loss=10dB 应 `barriers.applied=true` 且估计回到墙后真值；仅 `ranges` 两条 5m 测距应解出 (5,0) 且 `method` 含 `ranging`；`auto_fp` 采集应使 `fingerprints_saved=1` 且 0.5m 内重复采集覆盖不新增。
