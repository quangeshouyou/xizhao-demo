---
name: photo3d-scene-reconstruction
description: "多角度照片/视频 → 真实 3D 场景（3DGS）重建流程技能：清点媒体与档位规划、COLMAP 稀疏重建质量评估、3DGS 训练与对齐、PLY 完整性校验，并给出明确的质量门控与失败处理。Use when 用户提供现场照片/视频需要还原真实三维现场、校验已有 3DGS PLY、或将照片 3DGS 与现场扫描 3DGS 对齐。Do NOT use for 凭想象生成虚假场景或用展示图冒充重建结果。"
version: 1.0.0
display_name: "多角度照片/视频 3D 场景重建"
tags: ["3dgs", "photo-reconstruction", "colmap", "scene", "现场还原", "照片重建"]
author: "xizhao-team"
license: "Apache-2.0"
---

# 多角度照片/视频 3D 场景重建（photo3d-scene-reconstruction）

把现场照片与视频还原为**可验证的真实 3D 高斯泼溅（3DGS）场景**，并对每一步给出可核查的指标。纯流程技能，工具能力由 `photo3d-recon-kit` 插件提供（可选配合 `scene-semantic-kit` 做场景语义标注）。

## 何时使用

- 用户提供一组现场照片/视频，需要生成或改进真实 3D 场景。
- 需要判断输入是否足够（视角数/分辨率/重复），并给出重建档位与耗时预估。
- 已有 3DGS PLY，需要校验完整性或与现场扫描模型做空间对齐。
- 重建失败或质量不达标时，需要定位环节（输入 / SfM / 训练 / 对齐）并给出补救建议。

不适用：从单张照片臆造不存在的空间；用示意图或程序化盒子冒充真实重建；把未完成的训练说成成功。

## 工具

| 工具 | 用途 | 必需性 |
| --- | --- | --- |
| `recon_plan` | 清点媒体、评估质量、推荐档位与参数 | 必需 |
| `recon_command` | 生成并校验重建命令（可选执行） | 必需（执行重建时） |
| `colmap_stats` | 评估 COLMAP 稀疏重建质量 | 强烈建议 |
| `gauss_ply_info` | 校验 3DGS PLY（属性/SH 阶/包围盒/尺度/不透明度） | 必需（验收） |
| `gauss_ply_transform` | 与参考扫描模型包围盒对齐/旋转/平移 | 需要对齐时 |

## 工作流

1. **清点与规划**：调用 `recon_plan(input=<照片/视频目录>)`，记录 `photo_count`/`video_count`/`views_estimate`/`median_long_edge_px`、`recommended_quality` 与 `warnings`。
2. **输入门禁**：若 `views_estimate < 8` 或存在大量低清照片，先向用户说明风险并建议补拍；如用户坚持继续，在报告中保留该告警。
3. **重建命令**：用 `recon_command` 生成命令并检查 `preflight_checks`（输入目录、脚本、COLMAP 可执行文件、参考 PLY 是否存在）。需要视频参与时加 `--use-video-frames`。
4. **执行与留痕**：仅在用户确认后执行（`run=true`）；保存命令、退出码、日志尾部与产物路径。超时或失败时如实报告失败阶段与日志，不得声称成功。
5. **SfM 质量评估**：对输出中的 COLMAP 稀疏模型调用 `colmap_stats`，关注 `registered_images`、`mean_reprojection_error_px`（默认阈值 1.5px）、`points3d_count`、平均观测数与 `warnings`。
6. **3DGS 验收**：对训练输出 PLY 调用 `gauss_ply_info`，确认 `standard_3dgs=true`、高斯数量合理（非 0 且符合档位预期）、SH 阶合法、包围盒尺寸与现场量级相符、`rot_normalized=true`。
7. **空间对齐（可选）**：若有现场扫描 3DGS，调用 `gauss_ply_transform --fit-bbox-to <扫描.ply>`；仍存在轴向偏差时再叠加 `--yaw-deg` / `--translate` 微调，并用 `gauss_ply_info` 复核包围盒。
8. **场景语义（可选）**：对齐后可用 `scene-semantic-kit` 对高亮/物证标记等语义操作留痕。
9. **输出报告**：汇总输入统计、档位与参数、SfM 指标、PLY 校验指标、对齐参数、全部 warnings 与产物路径。

## 质量门控

| 检查项 | 通过条件 | 不达标处理 |
| --- | --- | --- |
| 视角数 | ≥ 16（最低 ≥ 8） | 说明风险，建议补拍重叠视角 |
| 照片分辨率 | 中位最长边 ≥ 800px | 降档或建议补拍高分辨率 |
| 平均重投影误差 | ≤ 1.5px | 标注几何一致性偏弱，建议增加重叠/纹理 |
| 3D 点数 | ≥ 500 | 提示稀疏结构偏弱 |
| 输出 PLY | `standard_3dgs=true` 且 `gaussians > 0` | 判定失败并报告实际缺失项 |
| 对齐包围盒 | 对齐后中心/尺寸与参考一致（误差在复检中可接受） | 重新核对参考模型与变换参数 |

## 边界与护栏

- **真实优先**：所有数字来自工具返回与真实日志；未运行的步骤不得写成已完成。
- **耗时如实**：训练可能数十分钟到数小时，执行前明确告知预计耗时并避免阻塞交互。
- **失败透明**：任何阶段失败都输出失败环节、原始错误尾部与建议补救方向；不伪造 PLY、指标或成功状态。
- **数据安全**：照片/视频与现场模型属于敏感材料；对外分享仅使用脱敏样例与指标，不公开原始现场素材。

## 最小验收清单

- [ ] `recon_plan` 结果与 warnings 已记录
- [ ] 重建命令与前置检查已记录（如执行则含退出码与日志尾部）
- [ ] `colmap_stats` 指标已记录
- [ ] 输出 PLY 的 `gauss_ply_info` 校验通过
- [ ] 如对齐：变换参数与复检包围盒已记录
- [ ] 全部未达标项均如实说明
