/* scan_fusion.h - 多设备现场扫描点云融合 核心算法模块（纯 C，MVP）
 *
 * 功能：
 *   - ASCII PLY 点云读写（丢弃 NaN/Inf）
 *   - 体素下采样（体素内平均）、统计式离群点剔除
 *   - 粗配准：Kabsch（协方差 SVD, 3x3 Jacobi 特征分解，可含 Umeyama 尺度）、
 *             PCA 主轴对齐（质心 + 主轴，枚举轴置换/符号组合择最优）、
 *             锚点 Kabsch
 *   - 精配准：ICP（KD-tree 最近邻，Tukey 裁剪权重，点到点，绝对重估变换）
 *   - 重叠率、体素平均合并、主入口 SfAlignAndMerge（含接受/冲突判定与 JSON 报告）
 *
 * 矩阵约定（重要）：
 *   所有 4x4 变换矩阵 T[16] 均为 **行主序（row-major）**，按列向量作用：
 *       p' = T * [p; 1]
 *       [ T[0]  T[1]  T[2]  T[3]  ]   [x]
 *       [ T[4]  T[5]  T[6]  T[7]  ] * [y]
 *       [ T[8]  T[9]  T[10] T[11] ]   [z]
 *       [ T[12] T[13] T[14] T[15] ]   [1]
 *   即旋转 R[r][c] = T[r*4+c]，平移 tx=T[3], ty=T[7], tz=T[11]，最后一行 0 0 0 1。
 *   T 将“源/待变换点云”坐标映射到“目标坐标系”，例如 SfKabsch(src,dst) 输出
 *   T 满足 dst ≈ T(src)，SfAlignAndMerge(a,b,...) 输出 T 满足 a ≈ T(b)。
 *
 * 通用约定：
 *   - 返回 int 的函数：1 成功，0 失败（SfAlignAndMerge 返回值见其说明）。
 *   - 所有输出 SfCloud 调用前必须零初始化（SfCloud c = {0}; 或 memset），
 *     函数会先释放其中原有 xyz（如果非 NULL）再写入，失败时保持为空。
 *   - 所有 SfCloud.xyz 为 malloc 分配的连续 float[count*3]（x,y,z 交错）。
 *   - SfCloud.voxelScale：可选调用方建议体素尺寸（>0 时主入口优先采用；
 *     PLY 读取后置 0，主入口按点云包围盒对角线自动取 diag/150）。
 *   - 主入口返回的 report_json_out 为 malloc 分配的 UTF-8 JSON 字符串，调用方 free()。
 *   - 坐标系单位按米，阈值 rmse_max 默认 0.03（米）。
 */
#ifndef XIZHAO_SCAN_FUSION_H
#define XIZHAO_SCAN_FUSION_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float* xyz;        /* count*3 交错坐标 */
    int count;         /* 点数 */
    float voxelScale;  /* 建议体素尺寸（0 = 自动） */
} SfCloud;

typedef struct {
    int iterations;        /* 实际 ICP 迭代次数 */
    int inliers;           /* 最终内点数（最近邻距离 <= inlier 阈值） */
    int correspondences;   /* 候选对应数（最近邻距离 <= 对应门限） */
    float inlier_ratio;    /* inliers / correspondences（候选内比例；无候选时为 0） */
    float rmse;            /* 内点对应距离 RMSE（米；无内点时 0） */
} SfIcpStats;

typedef struct {
    float overlap_min;     /* 接受阈值：重叠体素比例 >= 0.20 */
    float inlier_min;      /* 接受阈值：inlier_ratio >= 0.60 */
    float rmse_max;        /* 接受阈值：RMSE <= 0.03 米 */
    int   max_iter;        /* ICP 最大迭代次数（默认 80） */
    float icp_tol;         /* ICP 收敛阈值：平移增量(m) 与旋转增量(rad) 均 < tol */
    float voxel_size;      /* 预处理/重叠/合并体素尺寸，<=0 自动 */
    int   remove_outliers; /* 是否统计剔除离群点（1 开） */
    int   outlier_k;       /* 统计离群点 kNN 的 k（默认 8） */
    float outlier_std;     /* 统计阈值 mean + std * outlier_std（默认 2.5） */
} SfAlignParams;

/* 默认参数：overlap_min=0.20, inlier_min=0.60, rmse_max=0.03,
 * max_iter=80, icp_tol=1e-4, voxel_size=0, remove_outliers=1,
 * outlier_k=8, outlier_std=2.5 */
void SfAlignParamsDefault(SfAlignParams* p);

/* ---------- 点云 I/O 与构造 ---------- */

/* 读取 ASCII PLY。支持注释、property 列表中的 x/y/z（可含其他属性），
 * 仅支持 format ascii 1.0。坐标 NaN/Inf 的点被丢弃；无法解析/非 ASCII/
 * 无有效点返回 0。成功时 cloud->voxelScale = 0。 */
int SfLoadPlyAscii(const char* path, SfCloud* cloud);

/* 写出 ASCII PLY（只写有限坐标点）。成功返回 1。 */
int SfSavePlyAscii(const char* path, const SfCloud* cloud);

/* 释放点云并清零字段（安全处理 NULL）。 */
void SfFreeCloud(SfCloud* cloud);

/* 从显式坐标数组拷贝点云（丢弃 NaN/Inf）。out 需零初始化。
 * 成功且有效点数 > 0 返回 1。 */
int SfCloudFromPoints(SfCloud* out, const float* xyz, int count);

/* 变换点云：out = T(in)，T 行主序（T 可为 NULL 表示恒等）。out 需零初始化。 */
int SfTransformCloud(const SfCloud* in, const float* T4x4, SfCloud* out);

/* ---------- 预处理 ---------- */

/* 体素下采样（体素内取平均）。体素网格使用 floor(x/s + 0.5) 的中心对齐
 * 体素化，避免位于整数坐标平面上的点因噪声在相邻体素间抖动。
 * voxelSize <= 0 时等价于拷贝有效点（过滤 NaN/Inf）。out 需零初始化。 */
int SfVoxelDownsample(const SfCloud* cloud, float voxelSize, SfCloud* out);

/* 统计离群点剔除：对每点取第 k 近邻距离 d_k，阈值 = mean + std_mul*std，
 * 保留 d_k <= 阈值的点。k 会被限制到 [1, count-1]；out 需零初始化。 */
int SfRemoveOutliers(const SfCloud* cloud, int k, float std_mul, SfCloud* out);

/* ---------- 粗配准 ---------- */

/* Kabsch/Umeyama：给定 n>=3 组对应点 src[i] -> dst[i]（各 n*3 交错 float），
 * 求刚体变换 T 使 dst ≈ T(src)。withScale!=0 时求最优相似变换 dst ≈ s*R*src+t
 * （s 写入旋转缩放后的线性部分）。旋转通过 H^T H 的 3x3 Jacobi 特征分解
 * 得 SVD，并对 det(R)<0 的反射情况做符号修正保证 det(R)=+1。 */
int SfKabsch(const float* srcPts, const float* dstPts, int count, int withScale, float T[16]);

/* PCA 粗配准：求 T 使 dst ≈ T(src)。分别求两云质心与协方差 3x3 特征向量
 * （Jacobi，特征值降序、右手系），枚举 6 种轴置换 x 4 种行列式为 +1 的符号
 * 组合，将 src 采样点经候选变换后到 dst 的最近邻截断距离均值最小者作为结果
 * （截断阈值 = 0.02 * dst 包围盒对角线）。src/dst 有效点数需 >= 3。 */
int SfPcaAlign(const SfCloud* src, const SfCloud* dst, float T[16]);

/* 锚点配准：anchorSrc[i] 与 anchorDst[i] 为对应坐标（各 count*3），
 * 调用 Kabsch 求 anchorSrc -> anchorDst 的刚体变换。count >= 3。 */
int SfAnchorAlign(const float* anchorSrc, const float* anchorDst, int count, float T[16]);

/* ---------- 精配准 ICP ---------- */

/* 点到点 ICP：求 T 使 dst ≈ T(src)，initT 可为 NULL（恒等）。
 * - 对 dst 构建平衡 KD-tree 做最近邻；
 * - 每轮迭代用 Tukey biweight 权重 w=(1-(d/gate)^2)^2（d<gate），
 *   对应门限 gate 从 0.07*diag 逐轮乘 0.85 衰减到 0.012*diag；
 * - 以匹配点对（原始 src 与对应 dst，带权）做加权 Kabsch 绝对重估 T；
 * - 旋转增量角与平移增量均 < tol 时收敛。
 * 最终统计：evalGate = 0.06*diag 内为候选对应，inlier 阈值 = 0.012*diag，
 * inlier_ratio = inliers / correspondences，rmse 为内点距离 RMSE。
 * maxIter <= 0 时按 1 处理；outT 必填，outStats 可为 NULL。 */
int SfIcp(const SfCloud* srcPts, const SfCloud* dstPts, const float initT[16],
          int maxIter, float tol, float outT[16], SfIcpStats* outStats);

/* ---------- 重叠与合并 ---------- */

/* 重叠率：两云在同一坐标系下，共享体素数 / min(体素A数, 体素B数)。
 * voxelSize <= 0 时自动取两云包围盒对角线最大值 / 150。无有效点返回 0。 */
float SfOverlapRatio(const SfCloud* a, const SfCloud* b, float voxelSize);

/* 合并：将 b 经 T（行主序，把 b 映射到 a 坐标系；NULL 视为恒等）变换后与 a 合并。
 * gap > 0 时按 gap 体素做平均合并（同一体素的所有点取平均，输出体素数 <= 两点数之和）；
 * gap <= 0 时直接拼接有效点。out 需零初始化。 */
int SfMergeClouds(const SfCloud* a, const SfCloud* b, const float T_ba[16],
                  float gap, SfCloud* out);

/* ---------- 对外主入口 ---------- */

/* 多设备点云对齐并合并：a 为基准云，b 为待配准云，求 T 使 a ≈ T(b)。
 * 流程：过滤非法点 -> 体素下采样 -> 统计去离群点 ->
 *       若 anchorCount>=3 且 anchorA/anchorB 非空：锚点 Kabsch（anchorA 为 a 坐标系下坐标，
 *         anchorB 为 b 坐标系下对应坐标，内部求 anchorB -> anchorA 变换）；
 *       否则 PCA 粗配准 -> ICP 精配准 ->
 *       变换 b 后计算 overlap、inlier_ratio、rmse -> 阈值判定：
 *       accepted = overlap>=overlap_min && inlier_ratio>=inlier_min && rmse<=rmse_max。
 * accepted 时合并输出 outMerged；否则 outMerged 为空（count=0），仍输出报告。
 * outT 始终写入最终估计的 4x4（行主序）变换（失败时为恒等）。
 * 报告 JSON 字段：
 *   {ok, accepted, overlap, inlier_ratio, rmse, iterations,
 *    transform:[16], source_points, target_points, merged_points, reason,
 *    processed_source_points, processed_target_points}
 * reason 取值："OK" / "LOW_OVERLAP" / "LOW_INLIER" / "HIGH_RMSE" /
 *              "INVALID_INPUT" / "EMPTY_CLOUD" / "TOO_FEW_POINTS" /
 *              "ANCHOR_ALIGN_FAILED" / "PCA_ALIGN_FAILED" / "ICP_FAILED" 等。
 * 返回值：1 = accepted；0 = 计算成功但判定 conflict（reason 给出原因）；
 *         -1 = 输入/处理错误（报告 ok=false）。 */
int SfAlignAndMerge(const SfCloud* a, const SfCloud* b,
                    const float* anchorA, const float* anchorB, int anchorCount,
                    char** report_json_out, SfCloud* outMerged, float outT[16]);

/* 同 SfAlignAndMerge，但可指定参数（params 为 NULL 使用默认参数）。 */
int SfAlignAndMergeEx(const SfCloud* a, const SfCloud* b,
                      const float* anchorA, const float* anchorB, int anchorCount,
                      const SfAlignParams* params,
                      char** report_json_out, SfCloud* outMerged, float outT[16]);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_SCAN_FUSION_H */
