/* 犀照 · 端侧真实照片三维重建（纯 C，无 Python/COLMAP/gsplat 依赖，双端同源编译）
 * 管线：照片解码 → ORB 特征 → 汉明匹配 + 基础矩阵 RANSAC → 增量式 SfM + 稀疏光束法平差
 *       → 多视图平面扫描稠密深度 → 体素多视融合 → 上方向/尺度归一化 → 导出标准 3DGS PLY（SH0 高斯点云）
 */
#ifndef XZ_P3NATIVE_H
#define XZ_P3NATIVE_H

#ifdef __cplusplus
extern "C" {
#endif

typedef struct P3NativeOpts {
    const char* quality;         /* fast / standard / high */
    int max_images;              /* 参与重建的最大照片数，0=自动 */
    int max_side;                /* 工作分辨率最长边，0=按质量档 */
    int steps;                   /* 兼容桌面参数（端侧作为精度等级：0 自动） */
    double assumed_height_m;     /* 用于估计真实尺度（默认 2.6 米） */
    int no_dense;                /* 1=仅稀疏点云高斯化（快速模式/调试） */
    int max_points;              /* 输出高斯上限，0=按质量档 */
    const char* sfm_cache_path;  /* 可选：SfM 位姿缓存路径（用于断点/复用） */
    const char* align_ref_ply;   /* 可选：参考 3DGS 扫描 PLY 路径（同案件已有模型，用于相似变换 ICP 对齐/定尺度） */
} P3NativeOpts;

typedef struct P3NativeStats {
    int images_total;
    int images_loaded;
    int images_registered;
    int features_total;
    int pairs_tested;
    int pairs_valid;
    int matches_total;
    int matches_inliers;
    int sfm_points;
    int dense_views;
    int dense_vertices;
    int sparse_points_kept;
    int gaussians;
    double dims[3];              /* X(mm 宽), Y(高), Z(深) 米 */
    double scale_m;              /* SfM -> 米 的尺度 */
    double elapsed_ms;
    int aligned;                 /* 1=已与参考扫描 ICP 对齐，0=仅自动重力/尺度归一化 */
} P3NativeStats;

/* 日志/进度回调：stage 为阶段标识，progress 0..1，message 为中文说明 */
typedef void (*P3NativeLogFn)(void* ud, const char* stage, double progress, const char* message);
/* 取消回调：返回非 0 表示任务已取消 */
typedef int (*P3NativeCancelFn)(void* ud);

typedef struct P3NativeResult {
    int ok;                      /* 1=成功，0=失败 */
    int cancelled;               /* 1=用户取消 */
    char error[512];             /* 失败原因（中文） */
    char ply_path[1024];         /* 生成的 PLY 绝对/相对路径 */
    P3NativeStats stats;
} P3NativeResult;

/* 端侧真实重建入口：
 *   image_paths/n_images：已落盘的原始照片路径（JPEG/PNG 等，stb_image 解码）
 *   out_dir：任务输出目录（用于写中间日志/缓存；可为 NULL）
 *   ply_out：输出 PLY 路径
 *   opts：参数（可为 NULL 使用默认值）
 * 返回 0 成功（res->ok=1），非 0 失败/取消（res->error 给出原因）。
 */
int XzP3NativeReconstruct(const char** image_paths, int n_images,
                          const char* out_dir, const char* ply_out,
                          const P3NativeOpts* opts,
                          P3NativeLogFn logfn, P3NativeCancelFn cancelfn, void* ud,
                          P3NativeResult* res);

/* 端侧引擎自检描述（供 scene.photo3d.engines 展示） */
const char* XzP3NativeEngineName(void);
int XzP3NativeAvailable(void);

#ifdef __cplusplus
}
#endif

#endif
