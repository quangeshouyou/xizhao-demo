# 通用「多角度照片 → 真实 3D 房间/场景」重建管线（photo3dgs v2）

不绑定具体案件/固定路径：任意案件、任意照片目录或照片清单均可发起真实 3DGS 重建。

## 1. Python 通用管线（桌面训练节点）

入口：`scripts/photo3d_recon.py`（依赖 `scripts/photo3d_recon_lib/`：COLMAP 整理/抽帧、gsplat 训练器、通用对齐器、gauss I/O）。
运行解释器需带 torch + gsplat；COLMAP 可执行文件单独配置（见下）。

常用命令：

```bash
<venv_python> scripts/photo3d_recon.py \
  --case-id <案件ID> --photos-dir <照片目录> --output-dir <输出目录> \
  --quality fast \
  --colmap-exe <colmap.exe> \
  [--photos-json <照片清单.json>] [--use-video-frames] \
  [--target-ply <案件3DGS扫描.ply>] [--target-model-id <扫描模型id>] \
  [--steps N] [--width W] [--height H] [--cap-max N] [--max-images N] \
  [--timeout-s 秒] [--resume] [--no-icp] [--assumed-height-m 2.6] \
  [--reuse-sparse-dir <已有COLMAP TXT>] [--reuse-train-dir <已有训练目录>] [--reuse-images-dir <已有图片目录>]
```

流程与产物：
1. **整理媒体**：照片/视频统一按 EXIF 纠正、缩放到最长边 1600（`reuse-images-dir` 可跳过），ASCII 安全文件名（便于复用稀疏模型）；`--use-video-frames` 对每段视频按清晰度在 5 个时间比例附近抽帧（`<stem>_v0..v4.jpg`）。
2. **COLMAP SfM**：`feature_extractor`（PINHOLE，同尺寸单相机/混尺寸自动按尺寸分相机）→ `exhaustive_matcher` → `mapper` → 选择注册视角最多的模型并 `model_converter` 导出 TXT。任一阶段失败会带日志尾部真实报错。
3. **3DGS 训练**（`photo3d_recon_lib/trainer.py`，沿用已验证参数：L1+0.2*SSIM、Adam 学习率、MCMC 致密化，6GB 显存安全）：
   - `fast`：6000 步 / 960×720 / 高斯上限 200k / 视角上限 120
   - `standard`：18000 步 / 1280×960 / 450k / 180
   - `high`：30000 步 / 1440×1080 / 500k / 240
   - 可用 `--steps/--width/--height/--cap-max/--max-images` 覆盖。
   - 支持默认全量训练、结束时抽样评估 PSNR/SSIM、每 2000 步保存 `ckpt_last.pt`（`--resume` 断点续训）、`--timeout-s` 超时与 `cancel-file` 取消。
4. **对齐导出**（`photo3d_recon_lib/aligner.py`）：
   - 有 `--target-ply`：由相机水平轴估计重力 + 最小面积俯视包围盒估计 Manhattan 朝向 → 目标点云稳健包围盒定初始尺度 → 24 个轴对齐旋转候选按对称最近邻打分 → 相似变换 ICP 精修 → 过滤限量导出标准 3DGS PLY（binary LE, SH0）。
   - 无 target：自动 Y-up、地面 y=0、水平居中，尺度按 `--assumed-height-m`（默认 2.6m）估计，并在报告中标注假设与告警。
5. **输出**（`--output-dir`）：
   - `photo_3dgs.ply`：标准 3DGS PLY
   - `alignment_report.json`：变换矩阵/尺度/候选/ICP 残差/导出统计
   - `result.json`：模型路径、点数、高斯数、尺寸、PSNR/SSIM、各阶段耗时、对齐信息
   - `progress.json`：实时进度（C 端轮询）
   - `pipeline.log`：完整日志

## 2. C 后端动作（桌面/鸿蒙共享源码 `xz_photo3d.c`）

| 动作 | 说明 |
| --- | --- |
| `scene.photo3d.train` | 通用真实训练。桌面：收集任意照片（`data_url` 原图 / `asset:<id>` / 路径 / `photos_dir`）→ 启动 Python 管线 → 进度/日志/超时/取消 → 注册 `scene_models`（`model_photo3dgs_<job>`，或显式 `model_id`）→ 新建/更新实景世界（splats 指向新模型、保留 media 相册、清空 photoRoom/roomModel）→ 写审计与案件时间线。鸿蒙：自动转远程协同（调用桌面 `scene.photo3d.train`，轮询并 `export` 拉回 PLY/结果，本地注册模型与世界）。 |
| `scene.photo3d.reconstruct` | `mode=local` 快速本地投影（降级方案，SfM 位姿+照片贴图烘焙，支持 `poses/sfm_path`）；`mode=remote` + `method=photo3dgs`（或 `engine=photo3dgs`）等价真实训练协同（鸿蒙→桌面）；`mode=remote` 且无 method 为旧投影协同。 |
| `scene.photo3d.cancel` | 取消运行中任务（写 `cancel.flag`，Python 与 C 均会终止子进程）。 |
| `scene.photo3d.job_status` / `get` | 返回状态/阶段/进度/消息，训练任务附带 `log_tail`、`log_path` 与完整 `result`。 |
| `scene.photo3d.list` / `export` / `apply` / `delete` | 列表；导出（训练任务含 `model_b64` 供协同拉回）；应用（训练结果挂载 splats/清旧房间字段，投影结果挂 photoRoom）；删除（清理任务目录、自动创建的模型/世界/资产，不删除用户已有模型与世界）。 |
| `scene.photo3d.engines` / `config` | 查询平台/训练工具链（Python/COLMAP/脚本）、位姿资产、默认对齐扫描模型与协同地址；保存协同桌面地址。 |

默认工具发现顺序（均可通过动作参数或 `app_settings` 覆盖）：
- Python：`venv_python` → `photo3d_python` → 环境变量 `PHOTO3D_PYTHON` → exe 同级 `recon_venv/venv` → 上级 `recon_research/photo3dgs/venv` → exe 下 `python` → PATH（要求带 torch）。
- COLMAP：`colmap_exe` → `photo3d_colmap` → `PHOTO3D_COLMAP` → exe 下 `tools/colmap.exe` → 上级 `recon_research/tools/colmap313/bin/colmap.exe` → PATH。
- 管线脚本：`script` → `photo3d_script` → exe 下 `scripts/photo3d_recon.py` → 上级 `scripts/photo3d_recon.py`。

任务参数（除 photos/photos_dir 外）：`quality`(fast/standard/high)、`steps/width/height/cap_max/max_images/max_side/use_video_frames`、`target_model_id/target_ply/auto_target/no_target`、`apply/create_world/world_id/title`、`timeout_s/resume/no_icp`、`reuse_sparse_dir/reuse_train_dir/reuse_images_dir`、`desktop_url`、`venv_python/colmap_exe/script`。

## 3. 前端重建区（`ui/scene_world_gen.js`，双端同步）

- 照片来源：本地多选（生成 420px RGB 供快速投影 + 1600px JPEG 原图供训练）、案件资产、上方现场照片。
- 模式：`本地真实训练（桌面 COLMAP+3DGS）` / `远程协同（鸿蒙→桌面真实训练并拉回）` / `快速本地投影（SfM 位姿+照片贴图）`。
- 参数：质量档、步数、视角上限、视频抽帧；展示任务阶段/进度/日志尾行/结果摘要/重建记录（载入、应用、删除）与取消按钮。

## 3.1 智能选帧 / 质量检测 / 估算 / 缓存复用（v2.1 升级）

- **智能视频抽帧**（默认 `--select-mode auto`）：时间均匀候选帧 → 清晰度（480×360 灰度 Laplacian 方差）+ 时间分位槽覆盖 + dHash 感知哈希去重贪心挑选；自动过滤模糊/严重过曝帧；每段视频输出候选数/过滤数/选中帧明细；`--select-mode uniform` 回退旧均匀抽帧。
- **照片质量检测**：整理时自动计算清晰度/亮度/过曝/欠曝/dHash，写入 `work/quality_report.json` 并复制到 `out/quality_report.json`；`--drop-low-quality` 可选剔除，`--min-sharpness` 可调阈值（默认 20）；报告统计可用视角/独特视角估计/预计耗时。
- **估算模式**：`--estimate-only` 只做整理+质量检测并输出 `estimate`（可用视角、独特视角、各阶段耗时估算、6GB 显存安全说明），不启动 SfM/训练。
- **自动缓存复用/断点续训**：同输出目录同指纹自动复用 `work/sparse_txt` 与 `train`；检测到未完成 `ckpt_last.pt` 自动续训；`--no-auto-reuse` 禁用。C 端按案件+输入指纹跨任务复用 images/sparse_txt/同质量训练结果（`cache_of`）。
- **追溯字段**：result.json 增加 `input_hash/operator/stage_elapsed_s/auto_reused_*/quality_report/estimate`；失败结果带 `error_category/hint/retryable`。

## 3.2 任务记录（可修改/可追溯/可复跑/双端持久化）

- `photo3d_jobs` 扩展列：`title/params_json/actor/error/input_hash/cache_of/kind`；应用重启后遗留 running 任务自动标记 interrupted（缓存保留，可重试）。
- `scene.photo3d.rename {job_id,title}`；`scene.photo3d.retry|rerun {job_id,覆盖参数}`（复用 inputs.json/同指纹缓存，覆盖质量档走完整重建）；`scene.photo3d.realign {job_id,target,wid}`（复用已训练缓存仅重跑对齐并替换世界 splats）。
- `scene.photo3d.delete {job_id,keep_model?,delete_world?}`（被世界引用的模型自动保留；`keep_model=1` 可保留模型供案件复用）。
- `scene.photo3d.export {job_id,include_model?,save_to_file?}`（`save_to_file=1` 写出 `data/exports/photo3d_<job>.json`）。
- `scene.photo3d.get/job_status` 返回标题/参数快照/操作者/指纹/缓存来源/错误/日志尾部/结果/时间线；`list` 返回摘要；`engines` 增加 `qualities`（档位/估算系数/显存说明）与 `running_jobs`。
- 防重复：同案件同指纹运行中直接复用返回 `duplicate=1`；已有训练任务运行时拒绝新训练提交。

## 4. 限制与说明

- 鸿蒙端无本地 Python/COLMAP/GPU 训练能力：真实训练依赖协同桌面节点（同一局域网、8766 且放行防火墙、双方 `X-Sync-Token` 一致）；鸿蒙本地仅保留快速投影降级模式。
- 快速本地投影需要对应照片的 SfM 位姿（`poses/sfm_path` 或案件 `room_recon/sfm_result.json` / `photo3d/sfm_result.json`），无位姿时会明确提示改用真实训练/协同。
- 无扫描目标自动对齐的尺度是按房间高度假设估计（默认 2.6m），报告中有告警，不用于量测；有扫描目标时使用 24 旋转候选 + ICP 精修。
- COLMAP 穷举匹配在 130+ 视角约数分钟；输入照片需有足够视角重叠（建议 20+ 张或照片+视频帧连续采集），重叠不足时可能只注册部分视角。
- 6GB 显存安全：默认/快档上限受控；更高分辨率/更多高斯可自行调整参数，但需自行承担显存风险。
- 训练任务工作目录（`data/photo3d/jobs/<job>/`）包含输入、COLMAP 中间结果与 checkpoint，删除任务时会一并清理；如需复用缓存请在删除前保留 `reuse_*` 目录。
