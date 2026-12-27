# 部署说明

> 口径说明：正文中的 161 条路由 / 86 张业务表为 v7.0.2 初版统计；2026-12-24 最新构建的 8766 主 API 路由映射为 199 条、全仓幂等建表定义为 164 项（含长期记忆 14 表与新增模块表），以文末「2026-12-28 最新更新」为准。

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
2. 优先命中 138 条能力目录（2026-12-27 由 84 条扩展）的直接执行；复杂请求进入 DeepSeek 工具调用（业务 CRUD / KG / `data_action` / `ui_scene_action`）；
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

---

## 2026-12-24 最新构建更新（v7.0.2+，备用竞赛包）

> 本节为 2026-12-24 重做备用竞赛包时补充，完整条目见《完整开发文档》第 15 章。

- **语音**：全双工实时语音（豆包 Seeduplex 3.0）唯一下发；已移除全部 TTS/语音合成调用（桌面 `AiVoiceTurn` / `assist.voice.turn` / `/voice/turn` / 桥接 `tts`、`ttsrt`；闻简 `DoubaoTts`、`DeepSeekSpeech.synthesize`、`NarrationAgent` 旁白合成）；失败透明报错。
- **语义**：`intent.resolve` / `/nlu/parse` 由大模型真实语义理解（不靠固定词表）；在线模式不启用本地固定词别名抢跑，离线规则兜底标注 `mode=fallback`；任意可见控件语义兜底。
- **手语 3D 数字人（双向）**：`POST /sign/lang` 大模型手语译写（gloss + 表情）+ 3D 数字人演示（36 词 3D 动作扩展 + 指语回退）；手语识别→文字/实时语音，文字/语音→手语；手语模板“校准”术语替代旧“示教”。
- **长期记忆 · 知识库 · 向量检索**：`xz_memory.c` 混合检索（BM25F + 本地 `local_ngram_v1` 向量 + 可选 OpenAI 兼容外部嵌入 `memory.embed`）；「设置 → 长期记忆 · 向量检索」配置 base/model/key（密钥 DPAPI 加密）；面板支持摘要/召回、语义搜索、构建向量、外部嵌入、添加/编辑/删除/恢复、合并/拆分、固定、冲突裁决、重建、导出/导入等。
- **界面与语义可达**：`intel_organizer.js` 智能研判 59 卡片 4 组收纳 + 搜索 + 常用/最近；73/73 案件详情卡片均有语义命令；任意可见控件语义操作。
- **新能力**：时空可达性、期限监视、事件入库、案件简报、蜂群专案组、讯问护栏、证言矛盾、证据缺口、电子数据、跨摄像头、图谱推理、模拟法庭、同步冲突裁决、卷宗组卷/审查、主动扫描、重建问答、记忆入库/检索、Auto-Pilot 编排、文书检查；闻简新增同步状态/主动首页/语音编排/快捷查看/现场笔记/无障碍页面。
- **数字口径**：8766 主 API `RouteOf` 路由映射 199 条（v7.0.2 初版 134 条）；全仓幂等建表定义含长期记忆 14 表等共 164 项（原口径 86 张业务表 + 新增模块表与记忆表）。
- **生态**：Agentic Hub 生态资产 28 项全部审核上线（Skill 9 / SwarmSkill 4 / Plugin 12 / Connector 1 / Expert 1 / Expert Team 1）；社区 Issue/PR 29 条（15 Issue + 14 PR，含 9 个真实代码 PR）；公开仓库 GitHub/AtomGit 单一提交（最新以仓库为准）（脱敏、无轮次字样）。

### 安装与配置补充（安装物版本以文末 2026-12-28 为准）

- Windows：运行 `installers/犀照Setup-7.0.2-x64.exe`（2026-12-28 重打，443,977,538 字节；登录页预填 `admin / Admin@123456`，直接点「进入系统」）。
- 鸿蒙电脑：`installers/犀照鸿蒙电脑版_7.0.2_signed.hap`（2026-12-28 重建，284,769,373 字节，约 272MB）。
- 闻简：`installers/闻简_1.0.2_signed.hap`（2026-12-28 重建，91,794,868 字节，约 88MB）；手机无线调试地址示例 `192.168.200.5:41461`（`hdc tconn`）。
- 语音：仅配置豆包语音 API Key 即可使用全双工实时语音；不需要任何 TTS 配置。
- 可选语义嵌入：桌面「设置 → 长期记忆 · 向量检索」填写 Base URL / 模型 / API Key（保存经 `setkey` 写库，`_key` 结尾自动 DPAPI 加密）；不填则用本地向量 + BM25F。
- 验证：`curl -H "X-Sync-Token: <令牌>" http://127.0.0.1:8766/config/ai` 返回包含 `embed` 配置块；`/assist/voice/turn` 返回 `tts:false`、不含 `audio`。


---

## 2026-12-27 最新更新（v7.0.2+，竞赛包）

> 本节为 2026-12-27 全量审查修复与能力升级时补充；完整条目见《完整开发文档》第 15 章与《产品使用说明书》第 14 章。

- **三端全功能审查与修复**：Windows 后端 `c_app`、桌面前端 `ui/`、鸿蒙电脑 `xizhao_hm`、闻简 `entry/` 并行审查，修复约 **150 个文件**中的真实缺陷（缓冲区 / 栈溢出、数组越界、并发竞态与锁、假成功 / 静默降级、权限 / RBAC 绕过与 DOM 注入、敏感内容落盘加密与同步队列校验、资源泄漏与页面切换竞态等）；Windows 后端统一回归 **20 项 / 1202 断言全部 PASS**；三端重新构建并真机安装实测。
- **语义理解全量接入**：后端 **43 个分析 / 研判模块**全部注册为数据动作（`data_action`）与结构化意图命令（`intent.resolve`）——蜂群专案组 `swarm.debate`、Auto-Pilot `autopilot.plan/run`、`agent.orchestrate` 多 Agent 协同编排（`agents[]` 或 `profile` 刑侦 / 经侦 / 全流程，依次真实运行并汇总，实测 2/2 成功）、时空核验 `spacetime.check`、陈述矛盾 `testimony.contradict`、待补证据 `evidence.gaps`、讯问合规 `interrog.guard`、模拟预演 `mocktrial.run`、组卷 `casefile.build`、终检 `casefile.audit`、案件简报 `brief.generate`、案件问答 `ask.case`、期限督办 `deadline.watch`、文书合规 `doc.check`、文书草稿 `docgen.draft`、电子数据 `edata.analyze`、跨镜串联 `crosscam.link`、图谱推理 `graph.reason`、重建质检 `recon.qa`、记忆检索 / 沉淀 `memory.search` / `memory.ingest`、案卷巡检 `audit.pilot`、追问树 `qtree.build`、询问提纲 `interview.outline`、时间线重建 `timeline.build`、保管链审计 `custody.audit`、文件分拣 `files.route`、手法碰撞 `pattern.link`、行动建议 `actions.suggest`、事件入库 `events.ingest`、主动扫描 `proactive.scan`、线索 `clues.*`、多模态 `multimodal.understand`、手语译写 `sign.lang`、同步冲突 `sync.conflicts` / `sync.resolve`、智能检索 `search.smart` 等；第二批 `sigloc.solve/nl/scans/estimates/anchors/fingerprints`、`testimony.verify/testimony.scene`、`omni.ask`、`surveil.capabilities`。`surveil.*` / `omni.*` / `swarm.*` / `memory.*` / `photo3d.*` / `world.*` / `agentflow.*` / `brain.*` 只读动作可语义直调，写 / 删除仍转人工确认提案。`intent.c` 命令 84→**138 条**、前端映射约 **97 条**；支持 `sequence` 一句话多能力顺序组合（如“先信号定位解算，再待补证据，最后行动建议”）与大模型多轮多工具连续调用（≤8 轮，如“终检 → 待补证据 → 建议”一次完成）；系统提示词禁止思考过程泄漏 + 后端回复清洗。
- **闻简手语与无障碍**：3D 数字人全屏（全屏 / 还原、相机按画布自适应、横竖屏）；内置 **31 个常用词**整词标准动作模板（116 维特征，DTW）；**26 个拼音手指字母（指语）模板 + 词典全量 8202 词拼音索引**，任意词典词可用手指字母拼写识别并给出候选词（`qiangjie` → 候选含“抢劫”、`dianhua` → 电话、`jingcha` → 警察），候选可点选回传；纯本地无 API、识别约 **6–10ms/段**实时不卡顿；仍支持手势模板校准扩充。无障碍双向对话页 3D 舞台与底部发送 / 全双工语音 / 手语识别完整可见。
- **UI 修复**：自动对比度审计 10 个桌面模块页对比度问题 **0**（修复「主机」按钮浅青字白底等 50+ 处）；截断修复（无障碍对话页、按钮 / 提示文字、建议条两行等）。
- **安装包（2026-12-27 重打）**：`installers/犀照Setup-7.0.2-x64.exe`（含最新 `XizhaoC.exe` 与 `ui/`）、`installers/犀照鸿蒙电脑版_7.0.2_signed.hap`（同步最新前端与原生后端）、`installers/闻简_1.0.2_signed.hap`（手语全屏 3D、指语识别、内置手语模板）；预置评审用 API Key / 同步令牌。
- **承接 2026-12-24/25 增量**：应急无线信号定位 v2（`/sigloc/*` 9 接口）、21 类警用装备智能中枢（`/equip/*` 16 接口，含 `/equip/nl` 语义调度与蜂群任务）、长期记忆 · 知识库 · 向量检索（`xz_memory.c` 混合检索）等。
- **公开仓库**：GitHub `quangeshouyou/xizhao-demo` 与 GitCode（AtomGit）`xiangdanglan/xizhao-demo` 已同步最新单一干净提交（脱敏、无密钥、不含视频）。

---

## 2026-12-28 最新更新（v7.0.2+，竞赛包）

> 本节为 2026-12-28 开箱即用、主动研判按需化、闻简定位雷达与更多合并等更新补充；完整条目见《完整开发文档》第 16 篇与《产品使用说明书》第 15 章。

- **开箱即用：登录预填 + 预置测试案件**：登录页预填演示账号（`admin` / `Admin@123456`），直接点「进入系统」；三端安装包随包预置完整测试案件「威海港口仓库盗窃案」（`A2026-00001` / `case_demo_1`：人员 5、证据 6 含保管链、文书 12、期限 5、财物 6、会议 2、空间标注 6、3DGS 现场点云、现场勘验记录入库文件与案件记忆 / 知识图谱 / 审计哈希链）；`db.c` 新增 `XzMigrateLegacyPaths()` 使种子库路径在首次启动时自动适配安装目录，DPAPI 密钥在本机首次启动重写。
- **主动研判更聪明、按需触发**：`proactive_brain.c` 以实质态势指纹（排除时间等漂移项）驱动评估，首次仅建基线、相同态势沉默、同标题 24h 去重、冷却 / 每小时 / 每日上限；`presence.c` 为每台闻简维护 `push_engine_state` 指纹，无变化不评估不推送；`xz_omni.c` / `xz_brain.c` / `xz_swarm.c` 自动简报与定时巡检默认关闭；`agent_api.c` 事件仅唤醒主动研判（`ProactiveBrainKick`），`main.c` 不再每 5400 tick 自动编排；桌面端去掉 60 秒主动收件箱定时轮询。
- **闻简应急信号定位（白色界面 + 实时定位雷达 + 多机协同）**：修复 BLE / 星闪扫描报错；整页与闻简其他功能统一浅色主题；`SignalLocatePage.ets` 新增 Canvas 实时定位雷达（北向上 / 首向上切换，无磁力计机型自动降级「首向上·手动」并支持 −15° / +15° 调整；未求解按 RSSI 估算距离并标注 ≈、方位稳定示意；点选信号 / 目标 / 台站查看详情与相对我方 ARPA；原始信号可「设为目标并上报定位」）；`targetAuto` 自动选目标由后端按跨台站共现 + 历史目标关联统一选择，求解后回填。
- **闻简「更多」入口合并**：`MoreHubPage.ets` 将 12 项入口合并为 7 项 4 组（手语与无障碍 / 智能助手 / 现场工具 / 同步与冲突），新增 4 个矢量功能图标 `ic_hub_*.svg`，去掉溢出说明文字。
- **桌面端修复**：标题栏拖拽不再吞按钮点击（警用装备中枢可正常打开）；`ui/innov_sigloc.js` 定位面板改为浅色玻璃卡片；入口 `index.html?v=74`、`app.js?v=33`。
- **构建与文档**：Windows Setup（2026-12-28 20:53，443,977,538 字节）、鸿蒙电脑版 HAP（20:29，284,769,373 字节）、闻简 HAP（21:00，91,794,868 字节）均为最新；`产品使用说明书_7.0.2.pdf` 86 页、`开发文档_7.0.2.pdf` 72 页、`defense.pptx` 25 页；介绍片 2026-12-28 重制 v2（8:18 / 1080p / 19 章，去重并按自然叙事重排；手语章改用闻简真机 3D 数字人实拍）与 12-28 真机截图集 `screenshots/` 已同步。
