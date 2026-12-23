# 部署说明

> **⚡ 开箱即用**：`installers/` 内的 Windows 安装包、犀照鸿蒙电脑版 HAP、闻简 HAP 均已预置审核用 API Key（DeepSeek + 豆包语音）与同步令牌，首次启动自动写入，**解包安装即用、无需手动设置**；下文「填写 API Key」仅为更换自己 Key 的可选步骤。

## 1. 项目简介

「犀照 · 刑侦全流程 AI 办案中枢」v7.0.2 由三端组成：
- **犀照 Windows 版**：自包含安装包 `犀照Setup-7.0.2-x64.exe`（内置 WebView2 运行时、裁剪 Python、pdftotext、字体，离线可装）；
- **犀照鸿蒙电脑版（2in1）**：`犀照鸿蒙电脑版_7.0.2_signed.hap`（ArkTS + ArkWeb 界面 + NDK 原生后端 `libxizhao.so`，约 83MB，已签名）；
- **闻简（HarmonyOS 手机）**：`闻简_1.0.2_signed.hap`（包名 `com.meetingmaster.agent`，约 9MB，已签名）；
- **openJiuwen 生态适配桥**：Python 脚本 `ecosystem/integration/openjiuwen/xizhao_bridge.py`（标准库，连接本机犀照 8766 服务）。

数据默认保存在本机（SQLite + `data/` 目录），除 AI 模型调用外不依赖公网。

## 2. 环境依赖与版本要求

| 组件 | 版本 / 要求 | 说明 |
|---|---|---|
| Windows（运行犀照 Windows 版） | Windows 10 / 11 x64 | 安装包自包含运行时，无需另装 .NET / WebView2 / Python |
| HarmonyOS 设备（闻简 / 犀照鸿蒙电脑版） | HarmonyOS 6.1.1（API 24）及以上 | 闻简：phone / tablet / 2in1；犀照鸿蒙电脑版：2in1 / tablet |
| 局域网 | 闻简与犀照主机处于同一 Wi-Fi / 热点 | 需放行 TCP 8765–8768 |
| AI 模型服务 | DeepSeek 文字模型 API Key、豆包语音 API Key | **已内置审核用预置 Key**（首次启动自动写入并加密保存，无需手动配置）；如需更换在「AI 引擎设置」修改；基础办案功能离线亦可用 |
| openJiuwen 适配桥 | Python 3.9+（仅标准库） | 可选 openJiuwen agent-core / JiuwenSwarm 运行环境 |
| 构建依赖（仅从源码构建时需要） | Windows：Visual Studio 2022 MSVC + Windows SDK + WebView2 NuGet + Node.js；鸿蒙：DevEco Studio（hvigorw、OHOS NDK、BiSheng 编译器、JUnit） | 常规体验直接使用安装包即可 |

## 3. 配置项

| 配置项 | 位置 | 说明 |
|---|---|---|
| 登录账号 | 首次启动登录页 | 默认管理员 `admin` / `Admin@123456`（首次登录后请修改） |
| AI 引擎密钥 | 犀照「设置（左下齿轮）→ AI 引擎设置」 | AppID / API Key / TTS 音色；DeepSeek（文字模型）；语音 ASR/TTS；保存后仅显示“已配置 · 留空保持不变” |
| 同步令牌 X-Sync-Token | 犀照「设置 → 安全 · 同步令牌」 | 32 位令牌，可复制、可轮换；闻简连接与适配桥均需此令牌 |
| 闻简直连配置 | 闻简「更多 → 闻简 → 直连配置」/「设置 → 同步与令牌」 | Agent 地址 `http://<犀照IP>:8766`、入库地址 `http://<犀照IP>:8767`、桌面同步令牌 |
| 适配桥参数 | 命令行 / 环境变量 | `--base`（默认 `http://127.0.0.1:8766`）、`--sync-token`、`--user`、`--password` |
| 数据目录 | Windows：安装目录 `data\`；鸿蒙电脑版：应用沙箱 `filesDir/xizhao` | 数据库 `xizhao.db`、证据与采集文件、模型、备份 |

## 4. 部署及启动步骤

### 4.1 获取源码（仅开发者）

源码不放入提交包，按 README 第一节的个人仓库地址克隆（https://github.com/quangeshouyou/xizhao-demo）（目录：`c_app/` 犀照 Windows 后端与 UI、`xizhao_hm/` 犀照鸿蒙电脑版、`wenjian/` 闻简（原 `entry/` 工程）、`ecosystem/integration/openjiuwen/` 适配桥、`ecosystem/contributions/` 生态资产）。

### 4.2 安装犀照（Windows 版，推荐体验路径）

> 安装包随提交包提供：`installers/犀照Setup-7.0.2-x64.exe`（自包含，离线可装）。

1. 双击 `犀照Setup-7.0.2-x64.exe`，按向导安装（默认目录 `Program Files\Xizhao`，创建桌面与开始菜单快捷方式）；
2. 首次启动会在本机创建 `data\xizhao.db` 并启动 8765–8768 四个本地服务；如 Windows 防火墙弹窗，请在**专用网络**允许访问；
3. 登录（`admin` / `Admin@123456`）；
4. 「AI 引擎设置」已预置审核用 Key，**无需填写**；如需更换自己的 Key，修改后「保存并生效」；
5. 复制「安全 · 同步令牌」的 32 位令牌。

### 4.3 安装犀照（鸿蒙电脑版 2in1）

> 安装包随提交包提供：`installers/犀照鸿蒙电脑版_7.0.2_signed.hap`（已签名，可直接安装；若与目标设备签名/证书不匹配，可按 `installers/鸿蒙安装包_安装说明.txt` 用 DevEco 重新签名）。

1. 将 `犀照鸿蒙电脑版_7.0.2_signed.hap` 通过 DevEco Studio 或 `hdc install` 安装到 HarmonyOS PC（2in1，bundle `com.xizhao.pc`）；
2. 首次启动允许**相机、麦克风**权限（会议录音转写、现场照相）；应用自动初始化数据目录并启动 8765–8768 服务；
3. 后续登录、AI 设置、同步令牌步骤同 4.2。

### 4.4 安装闻简并连接

> 安装包随提交包提供：`installers/闻简_1.0.2_signed.hap`（已签名，可直接安装；若与目标设备签名/证书不匹配，可用 DevEco 自动签名或发布证书重签，见 `installers/鸿蒙安装包_安装说明.txt`）。

1. 在 HarmonyOS 手机安装已签名闻简 HAP（包名 `com.meetingmaster.agent`），首次打开授予麦克风/相机/相册/定位权限；
2. 犀照主机查看本机 WLAN IP（系统维护面板）；
3. 闻简「设置 → 同步与令牌（犀照 Agent）」粘贴 32 位令牌保存；
4. 闻简「更多 → 闻简 → 直连配置」填 `http://<犀照IP>:8766`、`http://<犀照IP>:8767` →「保存配置」→「测试连接」；
5. 浏览器访问 `http://<犀照IP>:8766/ping` 可验证连通。

### 4.5 运行 openJiuwen 生态适配桥

```bash
cd ecosystem/integration/openjiuwen
python xizhao_bridge.py --self-test        # 无需犀照运行：内置 mock 自测（期望 SELF-TEST PASS 11 checks）
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> --demo-ping
python xizhao_bridge.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
    --user admin --password Admin@123456 --swarm-review A2026-00001 --write-todos --out six_dim_report.md
```
# 4.5.1 openJiuwen agent-core 真实运行（可选，已实测 openjiuwen==0.1.23，需 Python 3.11+）
# 本次实测环境：Python 3.12.8 + pip install openjiuwen；API Key 仅通过环境变量传入
set DEEPSEEK_API_KEY=sk-...   # PowerShell: $env:DEEPSEEK_API_KEY="sk-..."
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> ^
    --user admin --password Admin@123456 --case-id A2026-00001 --mode overview   # 2.3s, ReAct 2 轮
python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> ^
    --user admin --password Admin@123456 --case-id A2026-00001 --mode sixdim     # ~100.5s, ReAct 3 轮
# 实测输出与日志见 ecosystem/integration/openjiuwen/evidence/（run_*.log / *_result.txt / openjiuwen_*.png）
- 若已安装 openJiuwen agent-core / JiuwenSwarm：在 Agent 代码中 `from xizhao_bridge import XizhaoClient, XizhaoToolkit, register_to_openjiuwen`，调用 `register_to_openjiuwen(agent, toolkit)` 注册 7 个工具，或直接加载 `tools_schema.json`。

#### 4.5.2 JiuwenSwarm（workswarm==0.2.10）集群模式真实运行（可选，已实测）

> 官方代码仓：<https://github.com/openJiuwen-ai/jiuwenswarm>（`workswarm` 包即该仓库发布的 JiuwenSwarm 运行时）。

1. 安装：`pip install workswarm`（Python 3.11+）；`jiuwenswarm-init` 初始化 `~/.jiuwenswarm`。
2. 模型配置：`~/.jiuwenswarm/config/.env` 填 `API_BASE`、`API_KEY`（只在本机）、`MODEL_NAME=deepseek-chat`、`MODEL_PROVIDER=OpenAI`、`ENDPOINT_PROFILE=deepseek`。
3. 接入犀照：`~/.jiuwenswarm/config/config.yaml` 的 `mcp.servers` 注册 stdio 服务 `xizhao-case-api`：`command` 为 Python 路径，`args` 为 `ecosystem/contributions/hub-packs/xizhao-case-api/connector_mcp.py`，`env` 填 `XIZHAO_BASE=http://127.0.0.1:8766`、`XIZHAO_SYNC_TOKEN`、`XIZHAO_USER`、`XIZHAO_PASSWORD`、`PYTHONIOENCODING=utf-8`、`PYTHONUTF8=1`（Windows 管道编码）。
4. 启动：`jiuwenswarm-start all` → Web UI http://localhost:5173（AgentServer 18092 / WebChannel 19000 / Gateway 19001）。
5. 使用：新建任务 → 模式切换为 **集群模式**（模型 `deepseek-chat`，权限 完全访问权限）→ 输入六维审查指令（调用 `xizhao-case-api` 读取案件 A2026-00001 真实数据并做卷宗六维审查）→ TeamLeader 自动组建 7 名成员、拆 7 个任务；本次实测 7/7 完成约 8 分钟、真实 MCP 调用 19 次、产出《卷宗六维审查报告》67.4 KB / 534 行。证据：`ecosystem/integration/openjiuwen/evidence/jiuwenswarm_*`。

### 4.6 从源码构建（开发者）

```bash
# 1) 犀照 Windows 版（含全部后端 C 源）
cd /e/yixiang/c_app && cmd //c 'E:\yixiang\c_app\build.bat'

# 2) 闻简 HAP
cd /e/yixiang && hvigorw assembleHap --mode module -p product=default -p buildMode=release --no-daemon
# 产物：entry/build/default/outputs/default/entry-default-signed.hap

# 3) 犀照鸿蒙电脑版 HAP
cd /e/yixiang/xizhao_hm && hvigorw assembleHap --mode module -p product=default -p buildMode=debug --no-daemon
# 产物：entry/build/default/outputs/default/entry-default-unsigned.hap（需签名后安装）
```
> hvigorw 需设置 `NODE_HOME`、`DEVECO_SDK_HOME`、`JAVA_HOME`（DevEco Studio 自带 jbr）。安装包制作：NSIS 脚本 `c_app/installer/xizhao_setup.nsi`。

### 4.7 Docker 部署（可选）

本项目为本地优先的桌面/移动端应用（Windows 桌面宿主 + HarmonyOS 2in1 + HarmonyOS 手机），不提供 Docker 镜像；本地安装包即为最简部署方式。openJiuwen 适配桥为纯 Python 脚本，可在任意 Python 3.9+ 环境运行（可直接容器化）。

## 5. 核心功能使用说明

### 5.1 使用入口

- 犀照：安装后的桌面应用窗口（Windows `XizhaoC.exe` / 鸿蒙电脑版 HAP）；左侧导航：助手、案件、人员、证据、文书、期限、财物、编排、会议、审计；顶部全局搜索（Ctrl K）与「现场3D」快捷入口。
- 闻简：手机 App；底部导航：会议、纪要、现场、设置、更多。
- openJiuwen：适配桥 CLI 或作为工具集注册到 agent-core / JiuwenSwarm。

### 5.2 体验流程

**流程一：一次采集，三级增强（设备互联核心链路）**
1. 闻简「现场」→ 选择当前案件 A2026-00001；
2. 「现场采集」→ 现场照相（按组照引导：方位→概貌→中心→细目，加水印与质量分析）、物证微距、手绘草图、标尺测量、环境信息等；
3. 切换「三维重建」→「端侧 3DGS 扫描（本地重建，不联网）」→ 生成模型并做空间标注；
4. 犀照「案件 → A2026-00001 → 案件详情」查看「闻简动态 / 移动采集 / 三维现场重建」，顶部「现场3D」查看点云场景。

**流程二：会议 → 纪要 → AI 深度复核**
1. 闻简「会议」选择模板 → 开始录音 → 实时字幕；
2. 生成纪要 → 点击「AI 深度复核」→ 犀照生成复核记录与反思记忆；
3. 犀照「会议 / 审讯」查看转写、纪要与 14 条质控；导出 Word/PPT/PDF/Markdown。

**流程三：卷宗六维审查（openJiuwen 多角色）**
1. 启动犀照并确保适配桥可访问 8766（`--demo-ping` 验证）；
2. 执行 `--swarm-review A2026-00001 --write-todos --out six_dim_report.md`；
3. 查看报告（6 个角色各维度发现 + Leader 汇总 + 人工复核建议），并在犀照「办案待办 / 闻简待办」查看生成的待办。

**流程四：案件全景与智能助手**
1. 犀照「案件」打开 A2026-00001：时间线、知识图谱、证据（4）、文书（2）、期限（1）；
2. 工作台对话输入示例问题；智能助手调用工具与 Agent 返回结构化建议（AI 仅辅助，须人工复核）。

**流程五：现场 3D 户型图 → 区域匹配 → 动态还原**
1. 犀照顶部进入「现场 3D」并载入已扫描模型；
2. 打开「户型图」面板 →「图纸编辑」：上传户型底图、两点标定比例尺、画墙/画矩形房间（或导入 DXF / 从自动制图平面图导入房间）；
3. 切到「区域匹配」：执行自动对齐（PCA + 四向 90° + ±40° 细搜 + 占据栅格贴合度评分），用拖拽/滚轮/滑杆手动微调，查看房间面积、覆盖率、标注与照片归属，点击保存；
4. 查看 WebGL 白模叠加 3DGS（墙体/地板透明度滑杆、聚焦房间）；在动态现场还原面板播放/暂停/拖动时间轴，或说“回放动态还原”；
5. 可直接对智能助手说“把客厅墙体调透明”“只显示主卧”“打开户型图”“保存当前匹配”等，由统一语义层执行；写业务数据仍会先提案、待确认。

**流程六：统一语义层与全量工具**
1. 使用豆包全双工语音、聊天框文字、现场 3D 语音/手势输入同一句话，例如“查看当前案件还有哪些期限风险”；
2. 优先命中 83 条能力目录的直接执行；复杂请求进入 DeepSeek 工具调用（业务 CRUD / KG / `data_action` / `ui_scene_action`）；
3. 写操作弹出提案，确认“确认/批准”后才落库；在打开户型、自动对齐、保存匹配等节点顶部会给出主动建议。

### 5.3 预设示例输入

- `查看当前案件还有哪些期限风险，并按紧急程度列出`
- `对这个案件的证据链做一次完整性检查，列出缺口与补正建议`
- `根据讯问笔录与现场重建，列出口供与空间证据不一致的地方`
- `生成一份卷宗六维审查摘要（程序/证据/期限/文书/一致性/七何要素）`
- `打开户型图，把客厅墙体调透明`
- `只显示主卧` / `自动对齐户型`
- `回放动态还原` / `保存当前匹配`
- 闻简现场语音指令示例：`现场照相`、`三维重建`、`打开手绘草图`（以设备端实际支持为准）

### 5.4 主要 API（节选，共 4 端口 161 路由）

| 端口 | 方法与路径 | 说明 |
|---|---|---|
| 8765 | `GET /ping`、`/recon/sync` | 同步服务与 3D 重建任务同步 |
| 8766 | `GET /ping` | 连通性探测（免令牌） |
| 8766 | `POST /auth/login` | 登录（返回会话令牌与角色） |
| 8766 | `GET /cases`、`GET /case/overview` | 案件列表 / 总览 |
| 8766 | `POST /agent/chat` | 智能助手对话 |
| 8766 | `POST /agent/run`、`/agent/run/cancel`、`/agent/run/resume` | 运行 / 取消 / 断点续跑 Agent |
| 8766 | `GET/POST /agent/todos` | 办案待办 |
| 8766 | `POST /agent/reflect`、`GET /agent/reflections` | 反思复核 |
| 8766 | `POST /agent/assist/context` | 节点级主动建议 |
| 8766 | `/agent/ui/emit`、`GET /agent/ui/pending`、`POST /agent/ui/ack` | 语义界面指令队列 |
| 8766 | `/scene/floorplan`、`/scene/floorplans`、`/scene/floorplan/get`、`/scene/floorplan/delete`、`/scene/match`、`/scene/matches` | 户型图与区域匹配 |
| 8766 | `GET /agent/usage`、`GET /agent/events`、`GET/POST /agent/memory` | 用量 / 增量事件 / 案件记忆 |
| 8766 | `GET/POST /wenjian/steps` | 闻简步骤上报 |
| 8766 | `GET /system/info`、`GET /system/health` | 系统信息与健康 |
| 8767 | `/ingest/*`、`/forensics/*`、`/scan/*`、`/media` | 入库、取证、扫描、媒体 |
| 8768 | 语音分析 / 声纹档案 / 身份假设 | 语音身份服务 |

完整清单见交付《08_API接口手册》。

## 6. 示例数据

- 内置演示案件（脱敏/模拟数据，**安装包已预置 `data/xizhao.db` 与示例 3D 模型，首次启动自动加载**）：
  - `A2026-00001` 威海港口仓库盗窃案（证据 4 · 文书 2 · 期限 1；含示例现场 3D 场景与闻简动态）；
  - `A2026-00002` 端到端演练案件 2026；
  - `A2026-00003` 审查验证案件 2026。
- 取证工具包示例：`digital-forensics-kit` 工具可 `--make-sample` 生成示例 PCAP；测试用例自动生成示例 ZIP / 文本文件。
- 报错排查示例：`python scripts/deadline.py --measure criminal_detention --start 2026-12-10T09:00:00 --extend 4 --now 2026-12-19T10:00:00`。
- 所有数据均为模拟/脱敏数据，不含真实公民个人信息。

## 7. 稳定性与体验保障

- 本地运行：除 AI 模型 API 外无公网依赖；断网时基础办案功能可用，闻简离线队列缓存补传；
- 数据安全：本机 SQLite 事务 + `data/` 本地存储；备份/恢复、自诊断、审计链修复在「系统维护」；
- 自动化验证：20 项统一测试 / 1202 条断言全部通过；生态资产测试 23 + 17 + 24 + 14 项、适配桥自测 11 项通过；全部能力已在对应端完成编译，未真机实测环节按“已实现、待现场验证”标注；
- 连续运行：演示环境可持续运行 ≥30 分钟，支持多位评委轮流体验；预设示例输入与演示案件便于快速上手；
- 容错：接口失败返回明确错误；闻简轮询退避；错误输入不崩溃；AI 写操作需人工确认，检查点可回滚。

## 8. 常见问题

| 问题 | 原因 | 解决 |
|---|---|---|
| 闻简提示“未配置桌面同步令牌” | 未填写令牌 | 闻简「设置 → 同步与令牌」填入 32 位令牌并保存 |
| 闻简 401 / “令牌错误” | 两端令牌不一致或已轮换 | 从犀照「设置 → 安全 · 同步令牌」重新复制 |
| 闻简 429 / 认证失败次数过多 | 错误令牌累计 5 次触发限流 | 等待 Retry-After 秒数；填入正确令牌并保存后立即恢复 |
| 一直“未连接 / 网络不可达” | 不在同一局域网 / IP 错 / 防火墙拦截 | 核对 IP；放行 TCP 8765–8768；浏览器访问 `http://<IP>:8766/ping` |
| 犀照启动后端口被占用 | 其他程序占用 8765–8768 | 关闭占用程序后重启犀照 |
| 鸿蒙电脑版界面空白 | HAP 不完整或启动异常 | 确认安装的是完整 HAP；关闭应用重开 |
| 鸿蒙电脑版相机/麦克风不可用 | 首次启动权限被拒 | 系统「设置 → 应用 → 犀照 → 权限」开启后重启 |
| 适配桥 `--demo-ping` 失败 | 犀照未启动或端口/地址不对 | 确认犀照运行；`--base http://127.0.0.1:8766`；检查令牌 |
| 适配桥 `--swarm-review` 无输出 | 未登录或 `/agent/chat` 返回错误 | 传入 `--user/--password` 或令牌；查看报错摘要 |
| AI 回答失败 | API Key 失效 / 额度不足或网络不可用 | 检查网络与额度；在「AI 引擎设置」更换为自己的 Key 并保存 |
| PDF 导出失败 | 目标目录不可写 / 系统时间异常 | 更换输出目录；校准系统时间；查看「审计」日志 |
