# photo3d-recon-kit —— 照片/视频 3DGS 重建工具包

面向现场还原的多角度照片/视频 → 3D 高斯泼溅（3DGS）重建辅助插件。来源为犀照自研照片重建管线（COLMAP SfM + gsplat 训练 + 对齐）与原生离线重建模块，把管线中可独立复用的规划、评估、PLY 解析与空间对齐能力封装为智能体可调用的标准工具。

## 工具

| 工具 | 作用 | 依赖 |
| --- | --- | --- |
| `recon_plan` | 清点照片/视频、读取尺寸、评估输入质量并推荐档位与训练参数 | 纯 Python 标准库（视频时长需 ffprobe，可选） |
| `colmap_stats` | 解析 COLMAP TXT 稀疏模型，统计注册视角/点数/重投影误差/基线与告警 | 纯标准库 |
| `gauss_ply_info` | 3DGS PLY 统计与完整性校验（高斯数、SH 阶、包围盒、尺度/不透明度、四元数归一化） | 纯标准库 |
| `gauss_ply_transform` | 3DGS PLY 相似变换：包围盒对齐、居中、归一化、偏航旋转、平移、缩放（同步更新对数尺度与四元数） | 纯标准库 |
| `recon_command` | 生成/校验（并可选执行）完整重建命令：媒体整理与视频抽帧 → COLMAP → 3DGS 训练 → 对齐 | 执行需 photo3d_recon.py + COLMAP + torch/gsplat |

## 典型流程

1. `recon_plan` 评估照片/视频目录，确认视角数与档位（视角不足/低清会明确告警）。
2. `recon_command` 生成命令并做前置检查；`--run` 执行重建（耗时较长，建议后台运行并保留日志与返回码）。
3. 重建完成后用 `gauss_ply_info` 校验输出 PLY（高斯数、SH 阶、包围盒、不透明度）。
4. 用 `gauss_ply_transform --fit-bbox-to 现场扫描.ply` 将照片 3DGS 与现场扫描 3DGS 按包围盒对齐；必要时叠加 `--yaw-deg` / `--translate` 微调。
5. 对齐后用 `gauss_ply_info` 复核包围盒与尺度。

## 约定与边界

- 工具不伪造成功：失败会返回非零退出码或明确错误字段；前置检查未通过时 `recon_command --run` 拒绝执行。
- PLY 仅支持 3DGS 顶点元素（含 x/y/z 及标准属性）；写入统一为 `binary_little_endian`。
- 重建耗时/显存取决于显卡与视角数（`fast/standard/high` 分别对应 6k/18k/30k 步训练），请按 `recon_plan` 的估算安排。
- 所有变换为等比相似变换（不改变高斯形状比例），四元数在偏航旋转后重新归一化。

## 自测

```bash
python tests/test_kit.py
```

纯标准库，离线运行，7 项用例全部通过（PLY 读写/统计、居中对齐与尺度同步、包围盒对齐与偏航旋转、重建规划、COLMAP 统计、命令生成与前置检查）。
