# 犀照 · 完整开发文档（交付索引与阅读指南）

> 版本基线：v7.0.2（桌面端双后端：Windows 版 + 鸿蒙电脑版 2in1）
> 适用形态：Windows 桌面端「犀照」(`E:\yixiang\c_app`) + 鸿蒙电脑版「犀照」(`E:\yixiang\xizhao_hm`) + HarmonyOS 移动端「闻简」(`E:\yixiang\entry`)
> 文档状态：以当前最新源码为准（代码盘点见第 01 章与附录清单）

## 一、本套文档包含什么

本目录是「犀照」刑侦全流程 AI 办案中枢的**完整开发文档**，面向研发、测试、运维、交付与验收人员。内容全部基于源码实盘核实（模块、端口、路由、数据表、能力均从代码提取），不含虚构能力。

| 文件 | 标题 | 适合谁读 |
|---|---|---|
| `00_README.md` | 交付物索引与阅读指南 | 所有人 |
| `01_项目总览与业务价值.md` | 产品定位、目标用户、核心价值、能力全景、代码盘点 | 产品/管理/新成员 |
| `02_系统架构与部署拓扑.md` | 架构图、进程模型、4 端口服务、数据流、部署拓扑 | 架构师/运维 |
| `03_犀照桌面端功能说明书.md` | 桌面端 30+ 业务功能与 UI 模块说明（含现场 3D 户型图/区域匹配/白模/动态还原、卷宗 → 3D 现场 AI 自动还原、空间证据链双向锚定、卷宗 AI 智能补正闭环、统一语义入口与主动建议） | 产品/测试/用户 |
| `04_闻简鸿蒙端功能说明书.md` | 鸿蒙端页面、扫描采集、指令、语音、质控、导出 | 移动端研发/测试 |
| `05_双端互通与实时协同.md` | 步骤上报、智能关联、态势推送、待办联动、协同扫描、语音与统一语义入口协同 | 前后端/集成测试 |
| `06_Agent蜂群与智能编排.md` | 18 Agent、Harness、记忆、反思、护栏、待办、用量预算、统一语义入口与记录级语义工具 | 算法/后端 |
| `07_数据模型与数据库表.md` | 86 张业务表结构、索引、关系、演进建议 | 后端/数据 |
| `08_API接口手册.md` | 4 端口 161 条端点，方法/鉴权/参数/响应/示例 | 前后端/集成 |
| `09_安全合规与AI治理.md` | RBAC、HMAC、令牌轮换、Origin 守卫、AI 治理原则 | 安全/合规/评审 |
| `10_构建测试与部署运维.md` | 构建命令、测试套件、安装包制作、验收清单 | 研发/运维/交付 |
| `11_版本演进与变更记录.md` | 版本标识、能力组成、已知限制 | 所有人 |
| `12_鸿蒙电脑版技术说明.md` | 鸿蒙电脑版（2in1）架构、ArkTS/ArkWeb 宿主桥、NDK 原生后端（同一套 C 后端源码）、Win32→OHOS 兼容层、Python 脚本能力的原生 C 重写、构建验证与已知限制 | 架构师/鸿蒙研发/测试 |
| `14_智能主动研判与稳定性修复.md` | 智能主动研判与稳定性说明：主动研判大脑（proactive_brain.c）态势快照 / LLM 决策 / 服务端闸门 / 兜底、presence_sense.js 在座与环境感知（本地人脸检测）、调度线程改动、编排页显示精简、UI 布局与鸿蒙兼容层稳定性修复完整说明 | 所有人 |
| `犀照_完整开发文档.md` | 以上正文合并版（含封面与目录） | 归档/打印 |
| `犀照_完整开发文档.pdf` | 合并版 PDF（A4 排版、目录、页码、代码高亮） | 归档/评审/交付 |
| `tools/` | 文档生成脚本（Markdown 合并、HTML 转换、Chrome 无头打印 PDF） | 文档维护者 |

## 二、推荐阅读路径

1. **首次接触项目**：`01` → `02` → `03` → `04` → `12`
2. **后端/算法开发**：`02` → `06` → `07` → `08` → `09` → `12`
3. **移动端开发**：`04` → `05` → `09`；**鸿蒙电脑版开发**：`12` → `02` → `10`
4. **测试/验收**：`03` → `04` → `05` → `10` → `12`
5. **安全评审**：`09` → `02`（端口与鉴权）→ `08`（鉴权头与限流）
6. **交付归档**：直接使用 `犀照_完整开发文档.pdf`

## 三、源码位置速查

| 端 | 根目录 | 技术栈 | 关键入口 |
|---|---|---|---|
| 桌面端「犀照」 | `E:\yixiang\c_app` | C（MSVC `/MT` 静态链接）+ SQLite 合并源码 + WebView2（`webui.cpp`）+ 内嵌/裁剪 Python | `main.c`（Win32 宿主 + 4 服务启动）、`ui/index.html` + `ui/app.js` |
| 鸿蒙电脑版「犀照」 | `E:\yixiang\xizhao_hm` | HarmonyOS ArkTS Stage + ArkWeb + NDK 原生后端 `libxizhao.so`（同一套 C 后端源码；脚本能力原生 C 重写） | `entry/src/main/ets/pages/Index.ets`、`cpp/napi_init.cpp`、`cpp/hm_main.c`、`cpp/CMakeLists.txt` |
| 鸿蒙端「闻简」 | `E:\yixiang\entry` | HarmonyOS ArkTS + NAPI | `entry/src/main/ets/entryability/EntryAbility.ets`、`pages/Index.ets` |
| 安装包 | `E:\yixiang\犀照_完整交付\犀照Setup-7.0.2-x64.exe` | NSIS（`c_app/installer/xizhao_setup.nsi`）自包含 | 内置 WebView2Runtime、裁剪 Python、pdftotext、ui/scripts/字体；另有便携版 zip 与鸿蒙 HAP（见第 10、12 章） |

## 四、术语速查

| 术语 | 说明 |
|---|---|
| 犀照 | Windows 桌面端办案中枢，本地优先、回环 HTTP 服务 |
| 闻简 | HarmonyOS 移动端，负责会议录音转写、现场采集、3D 扫描、意图执行 |
| X-Sync-Token | 桌面端服务令牌，宿主 WebView 与鸿蒙端请求本机 8765–8768 的统一凭证 |
| X-Auth-Token | 用户登录会话令牌（`/auth/login` 返回），按 `admin/operator/viewer` 角色执行 RBAC |
| Agent 蜂群 | 18 个业务 Agent + 编排器 + 黑板 + 提案确认 + 检查点回滚 |
| Harness | 运行时治理层：待办、用量/预算、上下文压缩、HMAC 签名、令牌轮换、失败限流 |
| KG | 知识图谱（`kg_nodes/kg_edges/kg_facts/kg_conflicts`） |
| 卷宗六维审查 | 程序/证据/期限/文书/一致性/事实要素（七何） |
| 互补「双端」 | 鸿蒙采集与协作、桌面汇聚与深度分析，通过回环/局域网 HTTP + 步骤上报联动 |
| 鸿蒙电脑版 | 犀照的 HarmonyOS PC（2in1）原生版本：ArkTS + ArkWeb 界面 + NDK 原生后端 libxizhao.so，与 Windows 版同端口 8765–8768、同 API、同令牌（详见第 12 章） |
| 全双工实时语音 | 三端唯一语音通道：豆包 Seeduplex 3.0（`wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue`，model 1.2.6.0，jupiter 音色），登录后自动开启、600ms 本地静音判停、barge-in 实时打断；语音指令经 Function Calling 工具 `xizhao_command` 走统一语义指令总线（详见第 5.6 节） |
| 统一语义入口 | 豆包全双工语音、聊天框文字、现场 3D 语音/文字、手势同源调用 `xzSemanticAsk`：先走 `intent.resolve`（83 条能力目录），未命中交给 DeepSeek 工具调用；写操作走提案+人工确认，界面动作经 `agent_ui_commands` 队列下发（详见第 3.3.1、5.7、6.2.4 节） |
| 户型图与区域匹配 | 现场 3D「户型图」面板支持底图上传压缩入库、两点标定、画墙/房间、DXF 导入、由自动制图导入房间；WebGL 白模叠加 3DGS，支持透明度与聚焦房间；户型↔3DGS 自动对齐 + 手动微调 + 房间面积/覆盖率/标注归属/照片归属（详见第 3.7.1–3.7.3 节） |
| 卷宗 → 3D 现场 AI 自动还原 | 动态还原面板输入自然语言要求，由 `scene.reenact.generate` 读取案件卷宗、证据、口供与现场标注，生成 0~1 归一化坐标的 3D 时空推演脚本（主体轨迹与事件、证据溯源），支持对话改脚本、假设分支与事件时间轴跳转；无 DeepSeek 时降级规则推演（详见第 3.7.3 节与 8.7 节） |
| 空间证据链 | 3D 现场 ↔ 卷宗证据双向时空锚定：证据详情「查看 3D 位置 / AI 推荐落位」，现场 3D 悬浮面板「空间证据链」、点选画面落位、点击锚点弹出证据卡；`evidence.context` / `scene.anchor.*` 幂等写入 `scene_annotations` 并记入案件时间线与审计（详见第 3.7、7.7 节） |
| AI 智能补正闭环 | 卷宗六维审查发现问题后一键生成可编辑的补正文书草稿与待办 / 证据补采清单 / 期限督办，人工确认落库（`documents` DRAFT / `agent_todos`）后自动复审，对比前后评分与已解决 / 仍存在 / 新增问题；记录存 `review_corrections` 表（详见第 3.5、7.12 节） |
| 犀照连接 | 闻简的唯一连接配置：设置 → 同步与令牌（犀照连接），填写桌面地址与 X-Sync-Token；8765/8766/8767/8768 端口按主机自动推导（详见第 13 章） |

## 五、生成与复现

本套文档由 `tools/` 下的脚本生成合并版与 PDF：

```bash
# 1) 合并各章节为 犀照_完整开发文档.md
python "E:\yixiang\犀照_完整交付\开发文档\tools\merge_docs.py"
# 2) Markdown → 排版 HTML
python "E:\yixiang\犀照_完整交付\开发文档\tools\md_to_html.py"
# 3) Chrome 无头打印 PDF
python "E:\yixiang\犀照_完整交付\开发文档\tools\build_pdf.py"
```

> 脚本依赖：Python 3.8+（标准库即可，PDF 页数校验使用 `pypdf`，缺失时按文件大小校验）；Chrome 位于 `C:\Program Files\Google\Chrome\Application\chrome.exe`。


---

## 附：双后端说明（Windows 版 / 鸿蒙电脑版）

> 当前版本 v7.0.2：现场 3D 户型图与区域匹配（含 WebGL 白模与动态现场还原）、统一语义智能层（`xzSemanticAsk` + 83 条能力目录 + DeepSeek 工具调用 + 界面指令队列）与节点级主动建议；三端语音统一为豆包 Seeduplex 3.0 全双工实时语音，闻简连接配置为「设置 → 同步与令牌（犀照连接）」单一入口，鸿蒙电脑版与 Windows 版同源同构（鸿蒙实现见第 12 章）。

犀照自 7.0.0 起提供双后端：Windows 10/11 x64 版与鸿蒙电脑（HarmonyOS PC / 2in1）版。两版对外完全一致：相同的 4 个本地服务与端口（8765 同步 / 8766 主 API / 8767 入库·取证 / 8768 语音身份）、相同的同一套 API 路由（Windows / 鸿蒙电脑版同源编译）、相同的 SQLite 数据模型、相同的 X-Sync-Token 与 HMAC 鉴权；闻简可连接任一版本的犀照。

| 维度 | Windows 版 | 鸿蒙电脑版（2in1） |
|---|---|---|
| 界面 | WebView2 承载 ui/（https://app.local） | ArkTS 壳 + ArkWeb 承载同一套 ui/（onInterceptRequest 映射 rawfile） |
| 后端 | C 宿主进程（XizhaoC.exe），单进程多线程 | NDK 原生 libxizhao.so（同一套 C 后端源码，CMake/BiSheng 编译） |
| 系统能力 | Win32 / Winsock / WinHTTP / BCrypt / DPAPI | POSIX(pthread/socket) + 兼容层；HTTP/WebSocket 经 ArkTS @ohos.net.http / @ohos.net.webSocket；加密与 DPAPI 等价为原生 C 实现 |
| 脚本化能力 | 内嵌 Python（OCR / 入库解析 / 取证插件 / 声纹分析） | 同功能全部原生化 C 实现（xz_ocr / xz_ingest / xz_scene / xz_fx_* / xz_voice），无 Python 依赖 |
| 部署 | 自包含安装包 犀照Setup-7.0.2-x64.exe（另有便携版 zip） | 犀照鸿蒙电脑版_7.0.2_signed.hap（2in1，原生 ArkTS + ArkWeb + NDK） |

