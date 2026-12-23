# signal-localization-kit

应急无线信号定位离线算法工具包（纯 Python 标准库，无第三方依赖，Python ≥ 3.9）。

四个确定性工具，统一 `--json '<payload>'` 或 stdin 输入 JSON、stdout 输出 JSON；非法输入返回 `ok=false` 且退出码 1：

| 工具 | 作用 | 输入 | 关键输出 |
| --- | --- | --- | --- |
| `tools/rssi_localize.py` | RSSI→距离（对数路径损耗）、锚点最小二乘自校准、双站圆交会 / 多站 Gauss-Newton 加权最小二乘 | `stations[{x,y,rssi}]`（≥2）、可选 `tx_power/path_n/calibration_pairs` | `estimate{x,y,radius_m,ambiguous,method,residual_m}`、`candidates`、`distances`、`calibration` |
| `tools/fingerprint_match.py` | 无线信号指纹 top-k 加权 kNN 定位 | `observation[{kind,bssid,rssi}]`、`fingerprints[{x,y,signals}]`、可选 `k/max_error` | `matched`、`x/y/radius_m`、`best_mae_db`、`candidates`；共享信号 <2 或误差超阈值返回 `matched=false`（不猜测） |
| `tools/arpa_cpa.py` | 类 ARPA 运动矢量与 CPA/TCPA 避碰风险 | `target{x,y,vx,vy}`、`observers[{device,x,y}]` | `vector{speed_mps,speed_kmh,course_deg,predictions}`、`arpa[{range_m,bearing_deg,cpa_m,tcpa_s,risk}]` |
| `tools/fusion_tracker.py` | 多次采样中值 + RANSAC/Huber 稳健剔除 + 墙体衰减迭代 + 硬件测距 + 网格贝叶斯融合与连续跟踪先验 | `stations[{x,y,rssi|rssi_samples|distance_m,sigma_m,samples}]`、可选 `barriers/priors/tx_power/path_n` | `estimate{x,y,radius_m,confidence,method}`、`stations`、`outliers`、`barriers{applied,crossings,total_loss_db}`、`fusion{posterior_radius_m,sigma_m,effective_n,points}` |

## 数学方法

- 距离换算：`d = 10^((tx - rssi) / (10 * n))`，默认 `tx=-59 dBm`、`n=2.2`，距离限幅 `0.3–600 m`。
- 自校准：`calibration_pairs` 至少 4 组时按 `rssi = tx - 10*n*log10(d)` 做最小二乘，`n` 限幅 `[1.5, 4.5]`、`tx` 限幅 `[-95, -30]`；显式传入 `tx_power`/`path_n` 时以显式值为准。
- 权重：`σd = (d(rssi-4) - d(rssi+4)) / 2`，`w = 1/σd²`。
- 双站：圆交会求两交点（镜像），交点偏离基线 `h>0.35 m` 时标记 `ambiguous=true` 并保留两个候选；`radius = 2.5 + 0.15*D + (2 若 ambiguous)`。
- 多站（≥3）：Gauss-Newton 加权最小二乘（最多 60 次迭代、步长限幅 30 m、阻尼 `1e-3`），半径由协方差估计 `sqrt(cov)*1.3` 限幅 `[1.5, 200]`。
- 指纹：指纹与观测按共享信号做平均绝对误差 `mae`，加缺失惩罚 `err = mae + 8 * (1 - shared/union)`；取 `err` 最小的 top-k，权重 `1/(0.3+err)²` 加权求位置，`radius = 2.5 + sqrt(加权方差)`；共享信号 <2 或最佳 `mae > max_error` 时拒绝匹配。
- ARPA：`TCPA = max(0, -(r·v)/|v|²)`，`CPA = |r + v*TCPA|`；风险 `high`（CPA≤3 m 且 TCPA≤30 s）、`medium`（CPA≤8 m 且 TCPA≤60 s）、其余 `low`；目标静止（速度≤0.05 m/s）时风险 `unknown`。坐标约定：x 向东、y 向北，航向 0°=北、顺时针。

## 使用示例

```bash
python tools/rssi_localize.py --json '{"stations":[{"x":0,"y":0,"rssi":-74.4},{"x":10,"y":0,"rssi":-79.9}]}'
python tools/fingerprint_match.py --json '{"observation":[{"kind":"ble","bssid":"AA:01","rssi":-69},{"kind":"wifi","bssid":"BB:01","rssi":-62}],"fingerprints":[{"x":4,"y":3,"signals":[{"kind":"ble","bssid":"AA:01","rssi":-68},{"kind":"wifi","bssid":"BB:01","rssi":-61}]}]}'
python tools/arpa_cpa.py --json '{"target":{"x":6,"y":4,"vx":0.13,"vy":0.46},"observers":[{"device":"WN-A","x":0,"y":0},{"device":"WN-B","x":10,"y":0}]}'
```

也支持 stdin：`echo '{...}' | python tools/rssi_localize.py`。

## 自测

```bash
python tests/test_kit.py -v
```

## 边界与定位

- 这是离线算法工具包，不做射频扫描本身；扫描数据由调用方（如闻简手机端 Wi-Fi/BLE/星闪扫描、犀照后端）提供。
- 非视距、多径、人体遮挡会显著影响 RSSI 测距精度；室内建议先采 `calibration_pairs` 或建立指纹库。
- 两站定位存在镜像歧义，需第三台站、指纹或生命探测/方位信息消歧。
- `fusion_tracker.py` 综合升级：同设备同位置多次采样取中值抗离群；≥4 个观测用留一子集 RANSAC 识别并剔除异常台站；台站→目标连线穿过墙体线段时按 `loss_db` 迭代补偿；`distance_m`（WiFi RTT/UWB/星闪测距）按 `sigma` 直接参与加权；最后用网格贝叶斯后验融合输出后验半径与有效粒子数，`priors` 可用于连续跟踪/运动预测。仅 RSSI 观测时点估计保留确定性几何解、网格用于不确定度与多峰判断，避免后验尾部偏置。
- 与完整系统（backend `/sigloc/*` 接口、多机交叉、生命探测融合、大模型诊断修整、雷达界面）的配合见配套 Skill `emergency-signal-localization`。
