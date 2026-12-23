// napi_init.cpp — SpatialReconKit 3D 房间扫描 Native 模块
// 完整流程：检查支持 → 创建 AR Engine 会话(配置) → 创建 SpatialRecon 会话
//   → 推帧线程(Update AR + 跟踪状态检查 + PushARFrame + 相机预览/点云投影) → StartSession 异步重建 → 保存 PLY → 销毁
// 封装 SpatialReconKit（3DGS 端侧重建）+ AR Engine，通过 N-API 暴露给 ArkTS。
//
// 新增：实时相机预览（YUV→RGB 降采样）+ 特征点投影到画面归一化坐标，供 ArkTS 叠加显示。
//
// 以下签名已对照官方文档（spatial_recon_interface.h / ar_engine_core.h）核实：
//   1. AR Engine 头文件路径：#include "ar/ar_engine_core.h"。
//   2. AREngine_ARStatus 成功值：ARENGINE_SUCCESS（0）。
//   3. StartSession 回调：HMS_SpatialReconCallbackFunc = void (*)(HMS_SpatialReconStatus)，单参数。
//   4. HMS_SpatialRecon_ModelWriteInfo 字段：modelFile（完整绝对路径）/ modelFormat（格式枚举）。
//   5. 相机图像：ARENGINE_IMAGE_YUV_420_888，三独立平面（Y=0, U=1, V=2），Y pixelStride 恒 1。
#include "napi/native_api.h"
#include "spatial/spatial_recon_interface.h"
#include "ar/ar_engine_core.h"
#include <string>
#include <thread>
#include <chrono>
#include <atomic>
#include <vector>
#include <mutex>
#include <cmath>
#include <algorithm>
#include <cstring>
#include <cstdio>
#include <cstdint>
#include <fstream>
#include <sstream>
#include <new>
#include <dirent.h>
#include <hilog/log.h>
#include <native_window/external_window.h>
#include <native_buffer/native_buffer.h>
#include <sys/mman.h>
#include <cstdarg>

// ============ 全局会话状态 ============
static HMS_SpatialRecon_Session* g_session = nullptr;
static AREngine_ARSession* g_arSession = nullptr;
static AREngine_ARFrame* g_arFrame = nullptr;
static std::string g_workPath = "";
static std::string g_modelPath = "";
static std::atomic<float> g_progress{0.0f};
static std::atomic<bool> g_scanning{false};   // true = 推帧中 或 重建中
static std::atomic<bool> g_pushStop{false};   // 推帧线程停止标志
static std::thread g_pushThread;
static OHNativeWindow* g_previewWindow = nullptr;
static std::mutex g_winMutex;
static int g_winW = 0, g_winH = 0;

// ===== 嫌疑人再现（人体感知）会话 =====
static AREngine_ARSession* g_hSession = nullptr;
static AREngine_ARFrame* g_hFrame = nullptr;
static std::thread g_hThread;
static std::atomic<bool> g_hStop{false};
static std::atomic<bool> g_hRunning{false};
static std::mutex g_bodyMutex;
static std::vector<float> g_bodyPts;      // 归一化并已旋转的 xy
static std::vector<int32_t> g_bodyConn;   // 点索引对
static std::vector<int32_t> g_bodyValid;
static std::vector<int32_t> g_bodyTypes;

// 实时 AR 特征点云缓冲（世界坐标系 [x0,y0,z0, ...]，向后兼容 getPointCloud）
static std::mutex g_pcMutex;
static std::vector<float> g_pointCloud;

// ============ 实时相机预览缓冲 ============
// g_rgbImage: 降采样 RGB 紧凑数组（g_previewW × g_previewH × 3）
// g_screenPoints: 投影后的归一化 2D 点 [x0,y0, x1,y1, ...]，x/y ∈ [0,1]（相对预览图像）
static std::mutex g_previewMutex;
static std::vector<uint8_t> g_rgbImage;
static std::vector<float> g_screenPoints;
static int g_previewW = 0;
static int g_previewH = 0;
static int g_tracking = 2;      // 0=TRACKING, 1=PAUSED, 2=STOPPED
static int g_featureCount = 0;  // 当前帧特征点数

// 扫描采集计数
static std::atomic<int> g_frameCount{0};      // 已成功推入的帧数（扫描进度依据）
static std::atomic<bool> g_maxReached{false}; // 是否已达最大重建帧数（需自动停止）
static std::atomic<int> g_reconStatus{-1};    // 上次重建返回的 status（-1=未重建，供 UI 诊断）

// 最大重建帧数守卫值（防御性上限；实际以 PushARFrame 返回 EXCEEDS_MAXIMUM 为准）。
// 提高到远大于 SDK 真实限制的值，让 EXCEEDS_MAXIMUM 成为主要触发，避免过早中断。
static const int SCAN_MAX_FRAMES_GUARD = 5000;

// 预览降采样最大宽度（性能与清晰度折中）
static const int PREVIEW_MAX_W = 560;

// ============ 回调 ============

/// 重建完成回调：status==SPATIAL_RECON_STATUS_SUCCESS(0) 表示成功，模型已保存
static void OnReconFinished(HMS_SpatialReconStatus status) {
    g_reconStatus = (int)status;
    if (status == SPATIAL_RECON_STATUS_SUCCESS) {
        // g_modelPath 已在 StopScan 里设置（完整路径）
        // 诊断：确认 result.ply 是否真的落盘（排查 GS node 加载失败 / 上传 13900002）
        FILE* f = fopen(g_modelPath.c_str(), "rb");
        if (f != nullptr) {
            fseek(f, 0, SEEK_END);
            long sz = ftell(f);
            fclose(f);
            OH_LOG_Print(LOG_APP, LOG_INFO, 0, "SpatialRecon", "result.ply generated, size=%{public}ld, path=%{public}s", sz, g_modelPath.c_str());
        } else {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "SpatialRecon", "result.ply NOT FOUND, path=%{public}s", g_modelPath.c_str());
            DIR* dir = opendir(g_workPath.c_str());
            if (dir != nullptr) {
                struct dirent* ent;
                while ((ent = readdir(dir)) != nullptr) {
                    OH_LOG_Print(LOG_APP, LOG_INFO, 0, "SpatialRecon", "workPath entry: %{public}s", ent->d_name);
                }
                closedir(dir);
            } else {
                OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "SpatialRecon", "cannot open workPath: %{public}s", g_workPath.c_str());
            }
        }
    } else {
        // 重建失败：清空 g_modelPath，避免 UI 误报成功
        g_modelPath = "";
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "SpatialRecon", "recon FAILED, status=%{public}d", (int)status);
    }
    g_scanning = false;
}

// ============ YUV → RGB ============

/// YUV_420_888（三独立平面）→ RGBA 紧凑数组，并降采样到 dstW×dstH。
/// 最近邻采样，BT.601 full-range 转 RGB，alpha 恒 255。
static void Yuv420ToRgb(const uint8_t* yData, int yRowStride, int yPixelStride,
                        const uint8_t* uData, int uRowStride, int uPixelStride,
                        const uint8_t* vData, int vRowStride, int vPixelStride,
                        int srcW, int srcH, int dstW, int dstH, std::vector<uint8_t>& outRgb) {
    outRgb.assign((size_t)dstW * dstH * 4, 0);
    if (yData == nullptr || uData == nullptr || vData == nullptr) return;
    float scaleX = (float)srcW / dstW;
    float scaleY = (float)srcH / dstH;
    for (int dy = 0; dy < dstH; ++dy) {
        int sy = std::min((int)(dy * scaleY), srcH - 1);
        const uint8_t* yRow = yData + (size_t)sy * yRowStride;
        for (int dx = 0; dx < dstW; ++dx) {
            int sx = std::min((int)(dx * scaleX), srcW - 1);
            int yy = yRow[sx * yPixelStride];
            int ux = sx / 2;
            int uy = sy / 2;
            int uu = uData[(size_t)uy * uRowStride + ux * uPixelStride];
            int vv = vData[(size_t)uy * vRowStride + ux * vPixelStride];
            int c = yy - 16;
            int d = uu - 128;
            int e = vv - 128;
            int r = (298 * c + 409 * e + 128) >> 8;
            int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
            int b = (298 * c + 516 * d + 128) >> 8;
            size_t idx = ((size_t)dy * dstW + dx) * 4;
            outRgb[idx + 0] = (uint8_t)std::clamp(r, 0, 255);
            outRgb[idx + 1] = (uint8_t)std::clamp(g, 0, 255);
            outRgb[idx + 2] = (uint8_t)std::clamp(b, 0, 255);
            outRgb[idx + 3] = 255;
        }
    }
}

// ============ 图像旋转 ============

/// RGBA 图像顺时针旋转 90°（相机 sensor 是横屏，竖屏显示需旋转）。
/// 输出宽高互换：dstW = srcH, dstH = srcW。
/// 顺时针映射：(x, y) → (srcH-1-y, x)。
static void RotateRgba90CW(const std::vector<uint8_t>& src, int srcW, int srcH, std::vector<uint8_t>& dst) {
    int dstW = srcH;
    int dstH = srcW;
    dst.assign((size_t)dstW * dstH * 4, 0);
    for (int y = 0; y < srcH; ++y) {
        for (int x = 0; x < srcW; ++x) {
            int nx = srcH - 1 - y;
            int ny = x;
            size_t sIdx = ((size_t)y * srcW + x) * 4;
            size_t dIdx = ((size_t)ny * dstW + nx) * 4;
            dst[dIdx + 0] = src[sIdx + 0];
            dst[dIdx + 1] = src[sIdx + 1];
            dst[dIdx + 2] = src[sIdx + 2];
            dst[dIdx + 3] = src[sIdx + 3];
        }
    }
}

// ============ 点云投影 ============

/// 世界坐标点云投影到归一化屏幕坐标（column-major 4x4 矩阵）。
/// clip = projection * view * world；NDC = clip.xyz / clip.w；屏幕归一化 = NDC * 0.5 + 0.5（y 翻转）。
static void ProjectPointCloud(const float* view, const float* proj,
                              const float* points, int pointCount,
                              std::vector<float>& outScreen, int step = 1) {
    outScreen.clear();
    if (points == nullptr || pointCount <= 0) return;
    for (int i = 0; i < pointCount; i += step) {
        float x = points[i * 4 + 0];
        float y = points[i * 4 + 1];
        float z = points[i * 4 + 2];
        // view * [x,y,z,1]（column-major）
        float vx = view[0] * x + view[4] * y + view[8] * z + view[12];
        float vy = view[1] * x + view[5] * y + view[9] * z + view[13];
        float vz = view[2] * x + view[6] * y + view[10] * z + view[14];
        float vw = view[3] * x + view[7] * y + view[11] * z + view[15];
        // proj * [vx,vy,vz,vw]
        float cx = proj[0] * vx + proj[4] * vy + proj[8] * vz + proj[12] * vw;
        float cy = proj[1] * vx + proj[5] * vy + proj[9] * vz + proj[13] * vw;
        float cz = proj[2] * vx + proj[6] * vy + proj[10] * vz + proj[14] * vw;
        float cw = proj[3] * vx + proj[7] * vy + proj[11] * vz + proj[15] * vw;
        if (cw <= 0.0001f) continue;
        float ndcX = cx / cw;
        float ndcY = cy / cw;
        float ndcZ = cz / cw;
        if (ndcX < -1.0f || ndcX > 1.0f || ndcY < -1.0f || ndcY > 1.0f || ndcZ < -1.0f || ndcZ > 1.0f) continue;
        float sx = ndcX * 0.5f + 0.5f;
        float sy = 1.0f - (ndcY * 0.5f + 0.5f);
        outScreen.push_back(sx);
        outScreen.push_back(sy);
    }
}

// ============ 原生预览 Surface（XComponent 直通，30fps 低延迟） ============
static void XZLog(const char* fmt, ...) {
    char buf[256] = {0};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0xFF00, "XZScan", "%{public}s", buf);
}
static void WritePreviewSurface(const uint8_t* rgba, int w, int h) {
    std::lock_guard<std::mutex> lk(g_winMutex);
    if (!g_previewWindow || !rgba || w <= 0 || h <= 0) return;
    if (w != g_winW || h != g_winH) {
        if (OH_NativeWindow_NativeWindowHandleOpt(g_previewWindow, SET_BUFFER_GEOMETRY, w, h) != 0) return;
        g_winW = w; g_winH = h;
    }
    OHNativeWindowBuffer* buf = nullptr;
    int fence = -1;
    int32_t rq = OH_NativeWindow_NativeWindowRequestBuffer(g_previewWindow, &buf, &fence);
    if (rq != 0 || buf == nullptr) {
        static int errLogged = 0;
        if (errLogged < 5) { XZLog("RequestBuffer failed ret=%d", (int)rq); errLogged++; }
        return;
    }
    BufferHandle* bh = OH_NativeWindow_GetBufferHandleFromNative(buf);
    if (bh == nullptr) { OH_NativeWindow_NativeWindowAbortBuffer(g_previewWindow, buf); return; }
    void* addr = mmap(bh->virAddr, (size_t)bh->size, PROT_READ | PROT_WRITE, MAP_SHARED, bh->fd, 0);
    if (addr == MAP_FAILED) {
        static int mmLogged = 0;
        if (mmLogged < 5) { XZLog("mmap failed size=%d fd=%d", (int)bh->size, (int)bh->fd); mmLogged++; }
        OH_NativeWindow_NativeWindowAbortBuffer(g_previewWindow, buf);
        return;
    }
    uint8_t* dst = static_cast<uint8_t*>(addr);
    size_t rowBytes = (size_t)w * 4;
    for (int y = 0; y < h; ++y) {
        memcpy(dst + (size_t)y * (size_t)bh->stride, rgba + (size_t)y * rowBytes, rowBytes);
    }
    munmap(addr, (size_t)bh->size);
    Region region;
    region.rects = nullptr;
    region.rectNumber = 0;
    OH_NativeWindow_NativeWindowFlushBuffer(g_previewWindow, buf, fence, region);
    static int okLogged = 0;
    if (okLogged < 3) { XZLog("preview frame %dx%d stride=%d written", w, h, (int)bh->stride); okLogged++; }
}

// ============ 实时相机预览更新 ============


/// 每帧更新：相机图像（YUV→RGB）+ 特征点云（世界坐标 + 投影到画面坐标）。
static void UpdatePreview(bool full) {
    if (g_arSession == nullptr || g_arFrame == nullptr) return;

    AREngine_ARCamera* camera = nullptr;
    if (HMS_AREngine_ARFrame_AcquireCamera(g_arSession, g_arFrame, &camera) != ARENGINE_SUCCESS || camera == nullptr)
        return;

    // 1. 跟踪状态
    AREngine_ARTrackingState trackingState = ARENGINE_TRACKING_STATE_STOPPED;
    HMS_AREngine_ARCamera_GetTrackingState(g_arSession, camera, &trackingState);
    int tracking = (int)trackingState;

    // 2. view + projection 矩阵
    float view[16] = {0};
    float proj[16] = {0};
    HMS_AREngine_ARCamera_GetViewMatrix(g_arSession, camera, view, 16);
    AREngine_ClipPlaneDistance clipPlane = { 0.1f, 100.0f };
    HMS_AREngine_ARCamera_GetProjectionMatrix(g_arSession, camera, clipPlane, proj, 16);

    // 3. 相机图像 → RGB 降采样
    AREngine_ARImage* image = nullptr;
    if (HMS_AREngine_ARFrame_AcquireCameraImage(g_arSession, g_arFrame, &image) == ARENGINE_SUCCESS && image != nullptr) {
        int srcW = 0, srcH = 0, planeCount = 0;
        HMS_AREngine_ARImage_GetWidth(g_arSession, image, &srcW);
        HMS_AREngine_ARImage_GetHeight(g_arSession, image, &srcH);
        HMS_AREngine_ARImage_GetPlaneCount(g_arSession, image, &planeCount);

        if (planeCount >= 3 && srcW > 0 && srcH > 0) {
            const uint8_t* yData = nullptr; int yLen = 0;
            const uint8_t* uData = nullptr; int uLen = 0;
            const uint8_t* vData = nullptr; int vLen = 0;
            int yPixelStride = 1, yRowStride = srcW;
            int uPixelStride = 1, uRowStride = srcW / 2;
            int vPixelStride = 1, vRowStride = srcW / 2;
            HMS_AREngine_ARImage_GetPlaneData(g_arSession, image, 0, &yData, &yLen);
            HMS_AREngine_ARImage_GetPlaneData(g_arSession, image, 1, &uData, &uLen);
            HMS_AREngine_ARImage_GetPlaneData(g_arSession, image, 2, &vData, &vLen);
            HMS_AREngine_ARImage_GetPlanePixelStride(g_arSession, image, 0, &yPixelStride);
            HMS_AREngine_ARImage_GetPlaneRowStride(g_arSession, image, 0, &yRowStride);
            HMS_AREngine_ARImage_GetPlanePixelStride(g_arSession, image, 1, &uPixelStride);
            HMS_AREngine_ARImage_GetPlaneRowStride(g_arSession, image, 1, &uRowStride);
            HMS_AREngine_ARImage_GetPlanePixelStride(g_arSession, image, 2, &vPixelStride);
            HMS_AREngine_ARImage_GetPlaneRowStride(g_arSession, image, 2, &vRowStride);

            int dstW = srcW;
            int dstH = srcH;
            if (dstW > PREVIEW_MAX_W) {
                dstH = (int)((float)dstH * PREVIEW_MAX_W / dstW);
                dstW = PREVIEW_MAX_W;
            }

            std::vector<uint8_t> rgb;
            Yuv420ToRgb(yData, yRowStride, yPixelStride, uData, uRowStride, uPixelStride,
                        vData, vRowStride, vPixelStride, srcW, srcH, dstW, dstH, rgb);

            // 旋转 90° 顺时针（相机 sensor 横屏 → 竖屏显示）
            std::vector<uint8_t> rgbRotated;
            RotateRgba90CW(rgb, dstW, dstH, rgbRotated);
            int rotW = dstH;
            int rotH = dstW;
            // XComponent 原生 Surface 直通（每帧）
            WritePreviewSurface(rgbRotated.data(), rotW, rotH);

            // 4. 点云：世界坐标 + 投影到画面坐标（仅推帧时计算，预览帧跳过）
            std::vector<float> worldPts;
            std::vector<float> screenPts;
            int featureCount = -1;
            AREngine_ARPointCloud* pc = nullptr;
            if (full && HMS_AREngine_ARFrame_AcquirePointCloud(g_arSession, g_arFrame, &pc) == ARENGINE_SUCCESS && pc != nullptr) {
                int32_t dataSize = 0;
                if (HMS_AREngine_ARPointCloud_GetNumberOfPoints(g_arSession, pc, &dataSize) == ARENGINE_SUCCESS && dataSize > 0) {
                    const float* data = nullptr;
                    if (HMS_AREngine_ARPointCloud_GetData(g_arSession, pc, &data) == ARENGINE_SUCCESS && data != nullptr) {
                        int pointCount = dataSize / 4;
                        featureCount = pointCount;
                        int pstep = pointCount > 20000 ? (pointCount / 20000 + 1) : 1;
                        int pstepScreen = pointCount > 2000 ? (pointCount / 2000 + 1) : 1;
                        // 世界坐标（最多 2 万点，抽样）
                        worldPts.reserve((size_t)(pointCount / pstep + 1) * 3);
                        for (int i = 0; i < pointCount; i += pstep) {
                            worldPts.push_back(data[i * 4 + 0]);
                            worldPts.push_back(data[i * 4 + 1]);
                            worldPts.push_back(data[i * 4 + 2]);
                        }
                        // 投影到画面坐标（最多 2000 点，足够叠加显示）
                        ProjectPointCloud(view, proj, data, pointCount, screenPts, pstepScreen);
                    }
                }
                HMS_AREngine_ARPointCloud_Release(pc);
            }
            if (!full) featureCount = -1;

            // 投影点同步旋转（顺时针 90°）：(x, y) → (1 - y, x)
            for (size_t pi = 0; pi + 1 < screenPts.size(); pi += 2) {
                float px = screenPts[pi];
                float py = screenPts[pi + 1];
                screenPts[pi] = 1.0f - py;
                screenPts[pi + 1] = px;
            }

            // 5. 存入全局缓冲（预览帧只更新跟踪状态）
            {
                std::lock_guard<std::mutex> lock(g_previewMutex);
                g_tracking = tracking;
                if (full) {
                    g_rgbImage.swap(rgbRotated);
                    g_screenPoints.swap(screenPts);
                    g_previewW = rotW;
                    g_previewH = rotH;
                    if (featureCount >= 0) g_featureCount = featureCount;
                }
            }
            if (full) {
                std::lock_guard<std::mutex> lock(g_pcMutex);
                g_pointCloud.swap(worldPts);
            }
        }
        HMS_AREngine_ARImage_Release(image);
    }
    HMS_AREngine_ARCamera_Release(camera);
}

// ============ 推帧线程 ============

/// 后台线程：循环更新 AR Engine 帧并推给 SpatialRecon（必须在 StartSession 之前全部推完）
static void PushFrameLoop() {
    int iter = 0;
    while (!g_pushStop.load()) {
        AREngine_ARStatus arRet = HMS_AREngine_ARSession_Update(g_arSession, g_arFrame);
        if (arRet == ARENGINE_SUCCESS) {
            AREngine_ARCamera* camera = nullptr;
            if (HMS_AREngine_ARFrame_AcquireCamera(g_arSession, g_arFrame, &camera) == ARENGINE_SUCCESS) {
                AREngine_ARTrackingState trackingState = ARENGINE_TRACKING_STATE_STOPPED;
                bool tracked = false;
                if (HMS_AREngine_ARCamera_GetTrackingState(g_arSession, camera, &trackingState) == ARENGINE_SUCCESS
                    && trackingState == ARENGINE_TRACKING_STATE_TRACKING) {
                    tracked = true;
                }
                HMS_AREngine_ARCamera_Release(camera);
                // 预览每帧都出画面（即使跟踪中/丢失），保证实时可视
                bool pushNow = tracked && (iter % 2 == 0);
                UpdatePreview(pushNow);
                iter++;
                if (tracked) {
                    if (pushNow) {
                    HMS_SpatialReconStatus pushStatus = HMS_SpatialRecon_PushARFrame(g_session, g_arSession, g_arFrame);
                    if (pushStatus == SPATIAL_RECON_STATUS_SUCCESS) {
                        g_frameCount.fetch_add(1);
                        // 防御性上限保护：达到守卫值自动停止推帧
                        if (g_frameCount.load() >= SCAN_MAX_FRAMES_GUARD) {
                            g_maxReached = true;
                            break;
                        }
                    } else if (pushStatus == SPATIAL_RECON_STATUS_EXCEEDS_MAXIMUM) {
                        // 达到最大重建帧数，自动停止推帧，等待上层触发重建
                        g_maxReached = true;
                        break;
                    }
                    }
                }
            }
        }
        static int logTick = 0;
        if ((++logTick % 30) == 0) {
            XZLog("loop frames=%d tracking=%d features=%d", g_frameCount.load(), g_tracking, g_featureCount);
        }
        // 预览帧率：≈30fps；重建推帧每 2 帧一次（≈15fps）
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
}

// ============ PLY 后处理（去除 3DGS 絮状漂浮物 / 离群高斯） ============
// 说明：
//   - 只依赖端侧标准 C++17，流式按批读取，不把整个文件读入内存。
//   - 支持输入：binary_little_endian（优先）+ ascii；输出统一 binary_little_endian。
//   - 属性顺序、类型不假设，按 header 记录的 offset/stride 解析。
namespace {

// PLY 标量类型（支持 float/double/uchar/char/ushort/short/uint/int 及其固定宽度别名）
enum class PlyScalarType {
    Int8, Uint8, Int16, Uint16, Int32, Uint32, Float32, Float64, Unknown
};

struct PlyProperty {
    std::string name;       // 属性名
    std::string typeText;   // 原始类型文本（写回 header 时保持原样）
    PlyScalarType type = PlyScalarType::Unknown;
};

struct PlyElement {
    std::string name;                    // element 名称
    long long count = 0;                 // 元素个数
    bool hasList = false;                // 是否含 list 属性（顶点不支持 list）
    std::vector<PlyProperty> props;      // 标量属性列表（按 header 顺序）
};

struct PlyHeader {
    bool ascii = false;
    bool binaryLE = false;
    bool binaryBE = false;
    std::vector<PlyElement> elements;    // 所有 element（保持 header 顺序）
    std::streamoff dataOffset = 0;       // 数据区在文件中的起始偏移
};

// 标量类型字节数
static size_t PlyTypeSize(PlyScalarType t) {
    switch (t) {
        case PlyScalarType::Int8:
        case PlyScalarType::Uint8:   return 1;
        case PlyScalarType::Int16:
        case PlyScalarType::Uint16:  return 2;
        case PlyScalarType::Int32:
        case PlyScalarType::Uint32:
        case PlyScalarType::Float32: return 4;
        case PlyScalarType::Float64: return 8;
        default:                     return 0;
    }
}

// header 类型文本 → 类型枚举
static PlyScalarType ParsePlyType(const std::string& s) {
    if (s == "char" || s == "int8")      return PlyScalarType::Int8;
    if (s == "uchar" || s == "uint8")    return PlyScalarType::Uint8;
    if (s == "short" || s == "int16")    return PlyScalarType::Int16;
    if (s == "ushort" || s == "uint16")  return PlyScalarType::Uint16;
    if (s == "int" || s == "int32")      return PlyScalarType::Int32;
    if (s == "uint" || s == "uint32")    return PlyScalarType::Uint32;
    if (s == "float" || s == "float32")  return PlyScalarType::Float32;
    if (s == "double" || s == "float64") return PlyScalarType::Float64;
    return PlyScalarType::Unknown;
}

// 从顶点记录按类型读取一个标量（文件为 little-endian，HarmonyOS ARM64 亦为小端）
static double ReadScalarLE(const uint8_t* p, PlyScalarType t) {
    switch (t) {
        case PlyScalarType::Int8:   { int8_t v;   std::memcpy(&v, p, 1); return (double)v; }
        case PlyScalarType::Uint8:  { uint8_t v;  std::memcpy(&v, p, 1); return (double)v; }
        case PlyScalarType::Int16:  { int16_t v;  std::memcpy(&v, p, 2); return (double)v; }
        case PlyScalarType::Uint16: { uint16_t v; std::memcpy(&v, p, 2); return (double)v; }
        case PlyScalarType::Int32:  { int32_t v;  std::memcpy(&v, p, 4); return (double)v; }
        case PlyScalarType::Uint32: { uint32_t v; std::memcpy(&v, p, 4); return (double)v; }
        case PlyScalarType::Float32:{ float v;    std::memcpy(&v, p, 4); return (double)v; }
        case PlyScalarType::Float64:{ double v;   std::memcpy(&v, p, 8); return v; }
        default: return 0.0;
    }
}

// 解析 PLY header；只接受 ascii / binary_little_endian（big_endian 明确失败）
static bool ParsePlyHeader(std::ifstream& in, PlyHeader& hdr) {
    std::string line;
    if (!std::getline(in, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line != "ply") return false;

    PlyElement* cur = nullptr;
    bool ended = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::istringstream ss(line);
        std::string kw;
        if (!(ss >> kw)) continue;
        if (kw == "comment" || kw == "obj_info") continue;

        if (kw == "format") {
            std::string fmt; std::string ver;
            ss >> fmt >> ver;
            if (fmt == "ascii") hdr.ascii = true;
            else if (fmt == "binary_little_endian") hdr.binaryLE = true;
            else if (fmt == "binary_big_endian") hdr.binaryBE = true;
            else return false;
        } else if (kw == "element") {
            std::string name;
            long long cnt = 0;
            if (!(ss >> name >> cnt) || cnt < 0) return false;
            PlyElement e;
            e.name = name;
            e.count = cnt;
            hdr.elements.push_back(std::move(e));
            cur = &hdr.elements.back();
        } else if (kw == "property") {
            if (cur == nullptr) return false;
            std::string t1;
            if (!(ss >> t1)) return false;
            if (t1 == "list") {
                // 记录 list 存在，但顶点属性不支持 list；非顶点元素在顶点之后可忽略。
                std::string t2, t3, pname;
                if (!(ss >> t2 >> t3 >> pname)) return false;
                cur->hasList = true;
            } else {
                std::string pname;
                if (!(ss >> pname)) return false;
                PlyProperty p;
                p.name = pname;
                p.typeText = t1;
                p.type = ParsePlyType(t1);
                if (p.type == PlyScalarType::Unknown) return false;
                cur->props.push_back(std::move(p));
            }
        } else if (kw == "end_header") {
            ended = true;
            break;
        }
        // 其它未知关键字忽略
    }
    if (!ended) return false;
    if (!hdr.ascii && !hdr.binaryLE) return false;  // 仅支持 ascii / binary_little_endian
    hdr.dataOffset = (std::streamoff)in.tellg();
    return hdr.dataOffset >= 0;
}

// 固定布局元素的步长；含 list 时不可用（返回 false）
static bool ElementStride(const PlyElement& e, size_t& strideOut) {
    if (e.hasList) return false;
    size_t s = 0;
    for (const auto& p : e.props) {
        size_t sz = PlyTypeSize(p.type);
        if (sz == 0) return false;
        s += sz;
    }
    strideOut = s;
    return true;
}

// 把输入流定位到 vertex 元素的数据起点（跳过其前面的元素）
static bool SeekToVertexElement(std::ifstream& in, const PlyHeader& hdr, int vertexIndex) {
    in.clear();
    in.seekg(hdr.dataOffset, std::ios::beg);
    if (!in) return false;
    for (int i = 0; i < vertexIndex; ++i) {
        const PlyElement& e = hdr.elements[i];
        size_t stride = 0;
        if (!ElementStride(e, stride)) return false;  // 前置元素含 list，无法安全跳过
        if (hdr.ascii) {
            long long tokens = e.count * (long long)e.props.size();
            for (long long k = 0; k < tokens; ++k) {
                double dummy = 0.0;
                if (!(in >> dummy)) return false;
            }
        } else {
            long long bytes = e.count * (long long)stride;
            in.seekg((std::streamoff)bytes, std::ios::cur);
            if (!in) return false;
        }
    }
    return true;
}

// 透明度（logit）→ sigmoid，判断是否保留
static bool OpacityKeepValue(double v, double threshold) {
    double s;
    if (v >= 0.0) s = 1.0 / (1.0 + std::exp(-v));
    else { double e = std::exp(v); s = e / (1.0 + e); }
    return s >= threshold;
}

// 尺度（log）→ exp，取三分量最大值判断是否超限
static bool ScaleKeepValue(double s0, double s1, double s2, double maxScale) {
    double e0 = std::exp(s0);
    double e1 = std::exp(s1);
    double e2 = std::exp(s2);
    if (!std::isfinite(e0) || !std::isfinite(e1) || !std::isfinite(e2)) return false;
    return std::max(e0, std::max(e1, e2)) <= maxScale;
}

// 追加一个 float 到输出缓冲（显式 little-endian）
static void AppendFloatLE(std::vector<uint8_t>& buf, float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, 4);
    buf.push_back((uint8_t)(u & 0xFF));
    buf.push_back((uint8_t)((u >> 8) & 0xFF));
    buf.push_back((uint8_t)((u >> 16) & 0xFF));
    buf.push_back((uint8_t)((u >> 24) & 0xFF));
}

// napi 字符串参数读取
static bool ReadStringArg(napi_env env, napi_value v, std::string& out) {
    napi_valuetype t = napi_undefined;
    if (napi_typeof(env, v, &t) != napi_ok || t != napi_string) return false;
    size_t len = 0;
    if (napi_get_value_string_utf8(env, v, nullptr, 0, &len) != napi_ok) return false;
    std::vector<char> buf(len + 1, '\0');
    size_t written = 0;
    if (napi_get_value_string_utf8(env, v, buf.data(), len + 1, &written) != napi_ok) return false;
    out.assign(buf.data(), written);
    return true;
}

// 过滤入口：原地不改输入，写 outPath。规则见下。
static bool FilterPlyFile(const std::string& inPath, const std::string& outPath,
                          double opacityThreshold, double maxScale) {
    try {
        // 基本参数校验：输出路径不能为空，且不能覆盖原文件
        if (inPath.empty() || outPath.empty()) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "empty path, in=%{public}s out=%{public}s",
                         inPath.c_str(), outPath.c_str());
            return false;
        }
        if (inPath == outPath) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "outPath equals inPath, refuse");
            return false;
        }

        std::ifstream in(inPath, std::ios::binary);
        if (!in.is_open()) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "open input failed: %{public}s", inPath.c_str());
            return false;
        }

        PlyHeader hdr;
        if (!ParsePlyHeader(in, hdr)) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "parse PLY header failed: %{public}s", inPath.c_str());
            return false;
        }
        if (hdr.binaryBE) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "binary_big_endian unsupported");
            return false;
        }

        // 定位 vertex 元素
        int vIdx = -1;
        for (size_t i = 0; i < hdr.elements.size(); ++i) {
            if (hdr.elements[i].name == "vertex") { vIdx = (int)i; break; }
        }
        if (vIdx < 0) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "vertex element not found");
            return false;
        }
        const PlyElement& vtx = hdr.elements[(size_t)vIdx];
        if (vtx.hasList) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "vertex element with list property unsupported");
            return false;
        }

        // 计算每个属性的 offset 与 stride，记录需要使用的属性索引（不假设顺序）
        const size_t propCount = vtx.props.size();
        std::vector<size_t> offsets(propCount, 0);
        size_t stride = 0;
        int ix = -1, iy = -1, iz = -1, iOpacity = -1;
        int iScale[3] = { -1, -1, -1 };
        for (size_t i = 0; i < propCount; ++i) {
            const PlyProperty& p = vtx.props[i];
            size_t sz = PlyTypeSize(p.type);
            if (sz == 0) {
                OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "unknown property type: %{public}s", p.typeText.c_str());
                return false;
            }
            offsets[i] = stride;
            stride += sz;
            if (p.name == "x") ix = (int)i;
            else if (p.name == "y") iy = (int)i;
            else if (p.name == "z") iz = (int)i;
            else if (p.name == "opacity") iOpacity = (int)i;
            else if (p.name == "scale_0") iScale[0] = (int)i;
            else if (p.name == "scale_1") iScale[1] = (int)i;
            else if (p.name == "scale_2") iScale[2] = (int)i;
        }
        if (stride == 0 || ix < 0 || iy < 0 || iz < 0) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "missing x/y/z property or empty stride");
            return false;
        }
        const bool hasOpacity = (iOpacity >= 0);
        const bool hasScale = (iScale[0] >= 0 && iScale[1] >= 0 && iScale[2] >= 0);
        const long long totalVerts = vtx.count;
        const PlyScalarType typeX = vtx.props[(size_t)ix].type;
        const PlyScalarType typeY = vtx.props[(size_t)iy].type;
        const PlyScalarType typeZ = vtx.props[(size_t)iz].type;
        const PlyScalarType typeO = hasOpacity ? vtx.props[(size_t)iOpacity].type : PlyScalarType::Unknown;
        const PlyScalarType typeS0 = hasScale ? vtx.props[(size_t)iScale[0]].type : PlyScalarType::Unknown;
        const PlyScalarType typeS1 = hasScale ? vtx.props[(size_t)iScale[1]].type : PlyScalarType::Unknown;
        const PlyScalarType typeS2 = hasScale ? vtx.props[(size_t)iScale[2]].type : PlyScalarType::Unknown;

        // ---------- 第 1 遍：统计候选点坐标（用于中位数 / MAD），并统计各规则命中数 ----------
        std::vector<float> candX, candY, candZ;
        {
            long long reserveN = std::min<long long>(totalVerts, 1000000LL);
            if (reserveN > 0) {
                candX.reserve((size_t)reserveN);
                candY.reserve((size_t)reserveN);
                candZ.reserve((size_t)reserveN);
            }
        }
        long long opacityOkCount = 0;  // 仅通过 opacity 过滤
        long long candCount = 0;       // 通过 opacity + scale 过滤

        if (!SeekToVertexElement(in, hdr, vIdx)) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "seek to vertex data failed");
            return false;
        }

        if (hdr.binaryLE) {
            const int kBatch = 8192;
            std::vector<uint8_t> buf((size_t)kBatch * stride);
            long long remaining = totalVerts;
            while (remaining > 0) {
                int n = (int)std::min<long long>(remaining, (long long)kBatch);
                size_t want = (size_t)n * stride;
                in.read(reinterpret_cast<char*>(buf.data()), (std::streamsize)want);
                if (in.gcount() != (std::streamsize)want) {
                    OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "short read at vertex %{public}lld",
                                 (long long)(totalVerts - remaining));
                    return false;
                }
                for (int i = 0; i < n; ++i) {
                    const uint8_t* rec = buf.data() + (size_t)i * stride;
                    bool opacityOk = hasOpacity
                        ? OpacityKeepValue(ReadScalarLE(rec + offsets[(size_t)iOpacity], typeO), opacityThreshold)
                        : true;
                    if (!opacityOk) continue;
                    ++opacityOkCount;
                    bool scaleOk = hasScale
                        ? ScaleKeepValue(ReadScalarLE(rec + offsets[(size_t)iScale[0]], typeS0),
                                         ReadScalarLE(rec + offsets[(size_t)iScale[1]], typeS1),
                                         ReadScalarLE(rec + offsets[(size_t)iScale[2]], typeS2), maxScale)
                        : true;
                    if (!scaleOk) continue;
                    ++candCount;
                    candX.push_back((float)ReadScalarLE(rec + offsets[(size_t)ix], typeX));
                    candY.push_back((float)ReadScalarLE(rec + offsets[(size_t)iy], typeY));
                    candZ.push_back((float)ReadScalarLE(rec + offsets[(size_t)iz], typeZ));
                }
                remaining -= n;
            }
        } else {
            // ascii：逐顶点读取所有属性 token（header 保证为标量）
            std::vector<double> vals(propCount, 0.0);
            for (long long v = 0; v < totalVerts; ++v) {
                bool ok = true;
                for (size_t i = 0; i < propCount; ++i) {
                    if (!(in >> vals[i])) { ok = false; break; }
                }
                if (!ok) {
                    OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "ascii parse failed at vertex %{public}lld", v);
                    return false;
                }
                bool opacityOk = hasOpacity ? OpacityKeepValue(vals[(size_t)iOpacity], opacityThreshold) : true;
                if (!opacityOk) continue;
                ++opacityOkCount;
                bool scaleOk = hasScale
                    ? ScaleKeepValue(vals[(size_t)iScale[0]], vals[(size_t)iScale[1]], vals[(size_t)iScale[2]], maxScale)
                    : true;
                if (!scaleOk) continue;
                ++candCount;
                candX.push_back((float)vals[(size_t)ix]);
                candY.push_back((float)vals[(size_t)iy]);
                candZ.push_back((float)vals[(size_t)iz]);
            }
        }

        // ---------- 计算 x/y/z 中位数与 MAD（仅候选点） ----------
        double med[3] = { 0.0, 0.0, 0.0 };
        double mad[3] = { 1e-6, 1e-6, 1e-6 };
        if (candCount > 0) {
            std::vector<float>* axes[3] = { &candX, &candY, &candZ };
            for (int a = 0; a < 3; ++a) {
                std::vector<float>& src = *axes[a];
                std::vector<float> tmp(src);
                size_t n = tmp.size();
                size_t mid = n / 2;
                std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.end());
                double m = (double)tmp[mid];
                if ((n % 2) == 0 && mid > 0) {
                    float lower = *std::max_element(tmp.begin(), tmp.begin() + mid);
                    m = 0.5 * ((double)lower + (double)tmp[mid]);
                }
                med[a] = m;
                for (size_t i = 0; i < n; ++i) {
                    tmp[i] = (float)std::fabs((double)src[i] - m);
                }
                std::nth_element(tmp.begin(), tmp.begin() + mid, tmp.end());
                double md = (double)tmp[mid];
                if ((n % 2) == 0 && mid > 0) {
                    float lower = *std::max_element(tmp.begin(), tmp.begin() + mid);
                    md = 0.5 * ((double)lower + (double)tmp[mid]);
                }
                mad[a] = (md > 0.0) ? md : 1e-6;  // MAD 为 0 时用 1e-6 保护
            }
        }

        // 位置过滤后可保留数量
        const double kMadFactor = 6.0;
        long long strictCount = 0;
        if (candCount > 0) {
            double tx = kMadFactor * mad[0];
            double ty = kMadFactor * mad[1];
            double tz = kMadFactor * mad[2];
            for (size_t i = 0; i < candX.size(); ++i) {
                if (std::fabs((double)candX[i] - med[0]) <= tx &&
                    std::fabs((double)candY[i] - med[1]) <= ty &&
                    std::fabs((double)candZ[i] - med[2]) <= tz) {
                    ++strictCount;
                }
            }
        }
        // 释放候选坐标内存，避免大文件常驻
        std::vector<float>().swap(candX);
        std::vector<float>().swap(candY);
        std::vector<float>().swap(candZ);

        // 位置保留判定（统一用 float 精度比较，保证统计阶段与写出阶段判定完全一致）
        auto PositionKeep = [&](double x, double y, double z) -> bool {
            if (candCount <= 0) return false;
            float fx = (float)x;
            float fy = (float)y;
            float fz = (float)z;
            return std::fabs((double)fx - med[0]) <= kMadFactor * mad[0] &&
                   std::fabs((double)fy - med[1]) <= kMadFactor * mad[1] &&
                   std::fabs((double)fz - med[2]) <= kMadFactor * mad[2];
        };

        // ---------- 选择过滤级别（保证尽量保留 ≥1000 点） ----------
        // tier 0: opacity + scale + 位置；tier 1: opacity + scale；
        // tier 2: 仅 opacity；tier 3: 全部保留。
        int tier = 3;
        long long plannedKept = totalVerts;
        const long long kMinKeep = 1000;
        if (strictCount >= kMinKeep) { tier = 0; plannedKept = strictCount; }
        else if (candCount >= kMinKeep) { tier = 1; plannedKept = candCount; }
        else if (opacityOkCount >= kMinKeep) { tier = 2; plannedKept = opacityOkCount; }
        else { tier = 3; plannedKept = totalVerts; }

        // 记录级保留判定（binary 路径复用）
        auto RecordKeep = [&](const uint8_t* rec) -> bool {
            if (tier == 3) return true;
            if (hasOpacity &&
                !OpacityKeepValue(ReadScalarLE(rec + offsets[(size_t)iOpacity], typeO), opacityThreshold)) {
                return false;
            }
            if (tier <= 1 && hasScale &&
                !ScaleKeepValue(ReadScalarLE(rec + offsets[(size_t)iScale[0]], typeS0),
                                ReadScalarLE(rec + offsets[(size_t)iScale[1]], typeS1),
                                ReadScalarLE(rec + offsets[(size_t)iScale[2]], typeS2), maxScale)) {
                return false;
            }
            if (tier == 0) {
                return PositionKeep(ReadScalarLE(rec + offsets[(size_t)ix], typeX),
                                    ReadScalarLE(rec + offsets[(size_t)iy], typeY),
                                    ReadScalarLE(rec + offsets[(size_t)iz], typeZ));
            }
            return true;
        };

        // ---------- 组织输出 header ----------
        // binary 输入：保持原 property 列表与类型；ascii 输入：统一转 float。
        std::string header;
        {
            std::ostringstream os;
            os << "ply\n";
            os << "format binary_little_endian 1.0\n";
            os << "comment scan3d filterPly kept " << plannedKept << " of " << totalVerts
               << " (tier " << tier << ")\n";
            os << "element vertex " << plannedKept << "\n";
            for (const auto& p : vtx.props) {
                if (hdr.ascii) os << "property float " << p.name << "\n";
                else os << "property " << p.typeText << " " << p.name << "\n";
            }
            os << "end_header\n";
            header = os.str();
        }

        // ---------- 第 2 遍：写输出 ----------
        std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) {
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "open output failed: %{public}s", outPath.c_str());
            return false;
        }
        auto WriteFail = [&]() -> bool {
            out.close();
            std::remove(outPath.c_str());
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "write output failed: %{public}s", outPath.c_str());
            return false;
        };

        out.write(header.data(), (std::streamsize)header.size());
        if (!out) return WriteFail();

        in.clear();
        if (!SeekToVertexElement(in, hdr, vIdx)) return WriteFail();

        long long written = 0;
        std::vector<uint8_t> outBuf;
        const size_t kFlushBytes = 4 * 1024 * 1024;
        outBuf.reserve(kFlushBytes);

        auto FlushOutBuf = [&]() -> bool {
            if (outBuf.empty()) return true;
            out.write(reinterpret_cast<const char*>(outBuf.data()), (std::streamsize)outBuf.size());
            outBuf.clear();
            return (bool)out;
        };

        if (hdr.binaryLE) {
            // 二进制输入：按原 stride 整条拷贝保留顶点记录（字节级复制，类型无关）
            const int kBatch = 8192;
            std::vector<uint8_t> inBuf((size_t)kBatch * stride);
            long long remaining = totalVerts;
            while (remaining > 0) {
                int n = (int)std::min<long long>(remaining, (long long)kBatch);
                size_t want = (size_t)n * stride;
                in.read(reinterpret_cast<char*>(inBuf.data()), (std::streamsize)want);
                if (in.gcount() != (std::streamsize)want) return WriteFail();
                for (int i = 0; i < n; ++i) {
                    const uint8_t* rec = inBuf.data() + (size_t)i * stride;
                    if (!RecordKeep(rec)) continue;
                    outBuf.insert(outBuf.end(), rec, rec + stride);
                    ++written;
                    if (outBuf.size() >= kFlushBytes && !FlushOutBuf()) return WriteFail();
                }
                remaining -= n;
            }
        } else {
            // ascii 输入：解析后按 float 写 little-endian
            std::vector<double> vals(propCount, 0.0);
            for (long long v = 0; v < totalVerts; ++v) {
                bool ok = true;
                for (size_t i = 0; i < propCount; ++i) {
                    if (!(in >> vals[i])) { ok = false; break; }
                }
                if (!ok) return WriteFail();
                bool keep = true;
                if (tier != 3 && hasOpacity &&
                    !OpacityKeepValue(vals[(size_t)iOpacity], opacityThreshold)) {
                    keep = false;
                }
                if (keep && tier <= 1 && hasScale &&
                    !ScaleKeepValue(vals[(size_t)iScale[0]], vals[(size_t)iScale[1]],
                                    vals[(size_t)iScale[2]], maxScale)) {
                    keep = false;
                }
                if (keep && tier == 0 &&
                    !PositionKeep(vals[(size_t)ix], vals[(size_t)iy], vals[(size_t)iz])) {
                    keep = false;
                }
                if (!keep) continue;
                for (size_t i = 0; i < propCount; ++i) {
                    AppendFloatLE(outBuf, (float)vals[i]);
                }
                ++written;
                if (outBuf.size() >= kFlushBytes && !FlushOutBuf()) return WriteFail();
            }
        }

        if (!FlushOutBuf()) return WriteFail();
        out.flush();
        if (!out) return WriteFail();
        out.close();

        if (written != plannedKept) {
            // 理论上不会发生；若发生说明 header 与数据不一致，删除半成品
            std::remove(outPath.c_str());
            OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter",
                         "count mismatch: planned=%{public}lld written=%{public}lld",
                         plannedKept, written);
            return false;
        }

        OH_LOG_Print(LOG_APP, LOG_INFO, 0, "Scan3DFilter",
                     "done: total=%{public}lld kept=%{public}lld tier=%{public}d opacity=%{public}f scale=%{public}f out=%{public}s",
                     totalVerts, written, tier, (float)opacityThreshold, (float)maxScale, outPath.c_str());
        return true;
    } catch (const std::bad_alloc&) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "out of memory");
        return false;
    } catch (...) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "unexpected exception");
        return false;
    }
}

} // namespace

// ============ N-API 导出函数 ============

/// PLY 后处理：过滤低透明度 / 过大尺度 / 位置离群的 3DGS 高斯
/// 参数：inPath、outPath、opacityThreshold（默认 0.05）、maxScale（默认 2.0）
static napi_value FilterPly(napi_env env, napi_callback_info info) {
    try {
        size_t argc = 4;
        napi_value args[4] = { nullptr, nullptr, nullptr, nullptr };
        napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

        bool ok = false;
        if (argc >= 4) {
            std::string inPath, outPath;
            double opacityThreshold = 0.05;
            double maxScale = 2.0;
            bool argsOk = ReadStringArg(env, args[0], inPath) &&
                          ReadStringArg(env, args[1], outPath) &&
                          napi_get_value_double(env, args[2], &opacityThreshold) == napi_ok &&
                          napi_get_value_double(env, args[3], &maxScale) == napi_ok;
            if (!argsOk) {
                OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "invalid arguments");
            } else {
                // 参数保护：非法阈值回退默认值
                if (!(opacityThreshold > 0.0) || !std::isfinite(opacityThreshold)) opacityThreshold = 0.05;
                if (!(maxScale > 0.0) || !std::isfinite(maxScale)) maxScale = 2.0;
                ok = FilterPlyFile(inPath, outPath, opacityThreshold, maxScale);
            }
        }

        napi_value result;
        napi_get_boolean(env, ok, &result);
        return result;
    } catch (...) {
        OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "Scan3DFilter", "filterPly exception");
        napi_value result;
        napi_get_boolean(env, false, &result);
        return result;
    }
}

/// 检查设备是否支持 3DGS 重建
static napi_value HitTest(napi_env env, napi_callback_info info) {
    size_t argc = 2;
    napi_value args[2];
    napi_value obj;
    napi_create_object(env, &obj);
    double px = 0, py = 0;
    bool hit = false;
    double dist = 0, wx = 0, wy = 0, wz = 0;
    if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc >= 2 &&
        napi_get_value_double(env, args[0], &px) == napi_ok &&
        napi_get_value_double(env, args[1], &py) == napi_ok &&
        g_arSession != nullptr && g_arFrame != nullptr) {
        AREngine_ARHitResultList* list = nullptr;
        AREngine_ARHitResult* hr = nullptr;
        AREngine_ARPose* pose = nullptr;
        if (HMS_AREngine_ARHitResultList_Create(g_arSession, &list) == ARENGINE_SUCCESS && list != nullptr) {
            if (HMS_AREngine_ARFrame_HitTest(g_arSession, g_arFrame, (float)px, (float)py, list) == ARENGINE_SUCCESS) {
                int32_t sz = 0;
                if (HMS_AREngine_ARHitResultList_GetSize(g_arSession, list, &sz) == ARENGINE_SUCCESS && sz > 0 &&
                    HMS_AREngine_ARHitResult_Create(g_arSession, &hr) == ARENGINE_SUCCESS && hr != nullptr &&
                    HMS_AREngine_ARHitResultList_GetItem(g_arSession, list, 0, hr) == ARENGINE_SUCCESS) {
                    float d = 0;
                    HMS_AREngine_ARHitResult_GetDistance(g_arSession, hr, &d);
                    if (HMS_AREngine_ARPose_Create(g_arSession, nullptr, 0, &pose) == ARENGINE_SUCCESS && pose != nullptr &&
                        HMS_AREngine_ARHitResult_GetHitPose(g_arSession, hr, pose) == ARENGINE_SUCCESS) {
                        float raw[ARENGINE_POSE_RAW_SIZE] = {0};
                        if (HMS_AREngine_ARPose_GetPoseRaw(g_arSession, pose, raw, ARENGINE_POSE_RAW_SIZE) == ARENGINE_SUCCESS) {
                            // 列主序 4x4 矩阵的平移分量在 raw[12..14]（raw[4..6] 是旋转矩阵第一列）
                            hit = true; dist = d; wx = raw[12]; wy = raw[13]; wz = raw[14];
                        }
                    }
                }
            }
            HMS_AREngine_ARHitResultList_Destroy(list);
        }
        if (hr) HMS_AREngine_ARHitResult_Destroy(hr);
        if (pose) HMS_AREngine_ARPose_Destroy(pose);
    }
    napi_value v;
    napi_get_boolean(env, hit, &v); napi_set_named_property(env, obj, "hit", v);
    napi_create_double(env, dist, &v); napi_set_named_property(env, obj, "distance", v);
    napi_create_double(env, wx, &v); napi_set_named_property(env, obj, "x", v);
    napi_create_double(env, wy, &v); napi_set_named_property(env, obj, "y", v);
    napi_create_double(env, wz, &v); napi_set_named_property(env, obj, "z", v);
    return obj;
}

static napi_value IsSupport(napi_env env, napi_callback_info info) {
    bool support = HMS_SpatialRecon_IsSupport(SPATIAL_RECON_MODEL_TYPE_GS) == SPATIAL_RECON_STATUS_SUCCESS;
    napi_value result;
    napi_get_boolean(env, support, &result);
    return result;
}

/// 开始扫描：创建 AR Engine 会话 + SpatialRecon 会话 + 启动推帧线程
/// 参数：workPath（工作目录，必须已存在）
static napi_value StartScan(napi_env env, napi_callback_info info) {
    try {
        size_t argc = 1;
        napi_value args[1];
        napi_get_cb_info(env, info, &argc, args, nullptr, nullptr);

        size_t len = 0;
        napi_get_value_string_utf8(env, args[0], nullptr, 0, &len);
        char* buf = new char[len + 1];
        napi_get_value_string_utf8(env, args[0], buf, len + 1, &len);
        g_workPath = std::string(buf);
        delete[] buf;

        g_modelPath = "";
        g_progress = 0.0f;
        g_frameCount = 0;
        g_maxReached = false;

        if (HMS_SpatialRecon_IsSupport(SPATIAL_RECON_MODEL_TYPE_GS) != SPATIAL_RECON_STATUS_SUCCESS) {
            napi_value result;
            napi_get_boolean(env, false, &result);
            return result;
        }

        if (HMS_AREngine_ARSession_Create(nullptr, nullptr, &g_arSession) != ARENGINE_SUCCESS
            || g_arSession == nullptr) {
            napi_value result;
            napi_get_boolean(env, false, &result);
            return result;
        }

        AREngine_ARConfig* arConfig = nullptr;
        HMS_AREngine_ARConfig_Create(g_arSession, &arConfig);
        HMS_AREngine_ARConfig_SetUpdateMode(g_arSession, arConfig, ARENGINE_UPDATE_MODE_LATEST);
        HMS_AREngine_ARConfig_SetFocusMode(g_arSession, arConfig, ARENGINE_FOCUS_MODE_AUTO);
        /* 启用设备深度/ToF（若支持）与水平/垂直平面检测，给 SpatialRecon 提供真实尺度约束 */
        if (HMS_AREngine_CheckSupported(ARENGINE_FEATURE_TYPE_DEPTH) == ARENGINE_SUCCESS) {
            HMS_AREngine_ARConfig_SetDepthMode(g_arSession, arConfig, ARENGINE_DEPTH_MODE_AUTOMATIC);
        }
        HMS_AREngine_ARConfig_SetPlaneFindingMode(g_arSession, arConfig,
            ARENGINE_PLANE_FINDING_MODE_HORIZONTAL_AND_VERTICAL);
        HMS_AREngine_ARSession_Configure(g_arSession, arConfig);
        HMS_AREngine_ARConfig_Destroy(arConfig);

        if (HMS_AREngine_ARSession_Resume(g_arSession) != ARENGINE_SUCCESS) {
            HMS_AREngine_ARSession_Destroy(g_arSession);
            g_arSession = nullptr;
            napi_value result;
            napi_get_boolean(env, false, &result);
            return result;
        }

        if (HMS_AREngine_ARFrame_Create(g_arSession, &g_arFrame) != ARENGINE_SUCCESS) {
            HMS_AREngine_ARSession_Pause(g_arSession);
            HMS_AREngine_ARSession_Destroy(g_arSession);
            g_arSession = nullptr;
            napi_value result;
            napi_get_boolean(env, false, &result);
            return result;
        }

        if (HMS_SpatialRecon_CreateSession(SPATIAL_RECON_MODEL_TYPE_GS, g_workPath.c_str(), &g_session) != SPATIAL_RECON_STATUS_SUCCESS
            || g_session == nullptr) {
            HMS_AREngine_ARFrame_Destroy(g_arFrame);
            g_arFrame = nullptr;
            HMS_AREngine_ARSession_Pause(g_arSession);
            HMS_AREngine_ARSession_Destroy(g_arSession);
            g_arSession = nullptr;
            napi_value result;
            napi_get_boolean(env, false, &result);
            return result;
        }

        g_scanning = true;
        if (g_pushThread.joinable()) {
            g_pushStop = true;
            g_pushThread.join();
        }
        g_pushStop = false;
        g_pushThread = std::thread(PushFrameLoop);

        napi_value result;
        napi_get_boolean(env, true, &result);
        return result;
    } catch (...) {
        g_scanning = false;
        napi_value result;
        napi_get_boolean(env, false, &result);
        return result;
    }
}

/// 停止扫描并启动重建：停推帧线程 → StartSession(带输出配置，异步重建 + 自动保存)
static napi_value StopScan(napi_env env, napi_callback_info info) {
    try {
        g_pushStop = true;
        if (g_pushThread.joinable()) g_pushThread.join();

        if (g_session != nullptr) {
            // 用完整绝对路径，避免 SDK 只拿到文件名时保存到未知位置（排查 result.ply 不存在）
            g_modelPath = g_workPath + "/result.ply";
            HMS_SpatialRecon_ModelWriteInfo writeInfo;
            writeInfo.modelFile = g_modelPath.c_str();
            writeInfo.modelFormat = SPATIAL_RECON_OUTPUT_FORMAT_PLY;
            // 检查启动结果：失败时同步复位 g_scanning，否则 UI 轮询会永久停在“重建中”
            HMS_SpatialReconStatus startSt = HMS_SpatialRecon_StartSession(g_session, &writeInfo, OnReconFinished);
            if (startSt != SPATIAL_RECON_STATUS_SUCCESS) {
                g_reconStatus = (int)startSt;
                g_modelPath = "";
                g_scanning = false;
                OH_LOG_Print(LOG_APP, LOG_ERROR, 0, "SpatialRecon", "StartSession FAILED, status=%{public}d", (int)startSt);
            }
        } else {
            // 没有有效会话：直接结束扫描态，避免界面永远卡在“重建中 0%”
            g_reconStatus = (int)SPATIAL_RECON_STATUS_FAILED;
            g_modelPath = "";
            g_scanning = false;
        }

        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    } catch (...) {
        g_scanning = false;
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    }
}

/// 查询重建进度（0.0 ~ 1.0）
static napi_value GetProgress(napi_env env, napi_callback_info info) {
    try {
        if (g_session != nullptr) {
            float progress = 0.0f;
            HMS_SpatialReconStage stage;
            HMS_SpatialRecon_GetProgress(g_session, &progress, &stage);
            g_progress = progress;
        }
        napi_value result;
        napi_create_double(env, g_progress.load(), &result);
        return result;
    } catch (...) {
        napi_value result;
        napi_create_double(env, 0.0, &result);
        return result;
    }
}

/// 是否扫描/重建中
static napi_value IsScanning(napi_env env, napi_callback_info info) {
    napi_value result;
    napi_get_boolean(env, g_scanning.load(), &result);
    return result;
}

/// 获取模型文件路径（重建完成后返回 result.ply，未完成返回空串）
static napi_value GetModelPath(napi_env env, napi_callback_info info) {
    napi_value result;
    napi_create_string_utf8(env, g_modelPath.c_str(), g_modelPath.length(), &result);
    return result;
}

/// 获取最近一帧 AR 特征点云（世界坐标，扁平数组 [x0,y0,z0, ...]，向后兼容）
static napi_value GetPointCloud(napi_env env, napi_callback_info info) {
    // 返回 Float32Array（一次 memcpy），并对超大点云按三元组抽样，避免逐个建 JS 数组造成卡顿
    std::lock_guard<std::mutex> lock(g_pcMutex);
    size_t tri = g_pointCloud.size() / 3;
    size_t step = tri > 100000 ? (tri + 99999) / 100000 : 1;   // 最多约 10 万点
    size_t outTri = (tri + step - 1) / step;
    if (outTri == 0) {
        napi_value empty;
        void* p0 = nullptr; napi_value ab0;
        napi_create_arraybuffer(env, 0, &p0, &ab0);
        napi_create_typedarray(env, napi_float32_array, 0, ab0, 0, &empty);
        return empty;
    }
    void* data = nullptr;
    napi_value ab;
    napi_create_arraybuffer(env, outTri * 3 * sizeof(float), &data, &ab);
    float* dst = static_cast<float*>(data);
    size_t k = 0;
    for (size_t i = 0; i < tri; i += step) {
        dst[k * 3] = g_pointCloud[i * 3];
        dst[k * 3 + 1] = g_pointCloud[i * 3 + 1];
        dst[k * 3 + 2] = g_pointCloud[i * 3 + 2];
        k++;
    }
    napi_value view;
    napi_create_typedarray(env, napi_float32_array, outTri * 3, ab, 0, &view);
    return view;
}

/// 轻量统计：扫描轮询使用，不拷贝任何图像/点云缓冲区
static napi_value GetStats(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lock(g_previewMutex);
    napi_value obj;
    napi_create_object(env, &obj);
    napi_value w, h, trk, fc, frames, maxR, recon;
    napi_create_int32(env, g_previewW, &w);
    napi_create_int32(env, g_previewH, &h);
    napi_create_int32(env, g_tracking, &trk);
    napi_create_int32(env, g_featureCount, &fc);
    napi_create_int32(env, g_frameCount.load(), &frames);
    napi_get_boolean(env, g_maxReached.load(), &maxR);
    napi_create_int32(env, g_reconStatus.load(), &recon);
    napi_set_named_property(env, obj, "width", w);
    napi_set_named_property(env, obj, "height", h);
    napi_set_named_property(env, obj, "tracking", trk);
    napi_set_named_property(env, obj, "featureCount", fc);
    napi_set_named_property(env, obj, "frameCount", frames);
    napi_set_named_property(env, obj, "maxReached", maxR);
    napi_set_named_property(env, obj, "reconStatus", recon);
    return obj;
}

/// 获取实时相机预览帧：{ width, height, rgb(Uint8Array), points(Float32Array), tracking, featureCount }
static napi_value GetCameraFrame(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lock(g_previewMutex);

    napi_value obj;
    napi_create_object(env, &obj);

    napi_value w, h, trk, fc, frames, maxR, recon;
    napi_create_int32(env, g_previewW, &w);
    napi_create_int32(env, g_previewH, &h);
    napi_create_int32(env, g_tracking, &trk);
    napi_create_int32(env, g_featureCount, &fc);
    napi_create_int32(env, g_frameCount.load(), &frames);
    napi_get_boolean(env, g_maxReached.load(), &maxR);
    napi_create_int32(env, g_reconStatus.load(), &recon);
    napi_set_named_property(env, obj, "width", w);
    napi_set_named_property(env, obj, "height", h);
    napi_set_named_property(env, obj, "tracking", trk);
    napi_set_named_property(env, obj, "featureCount", fc);
    napi_set_named_property(env, obj, "frameCount", frames);
    napi_set_named_property(env, obj, "maxReached", maxR);
    napi_set_named_property(env, obj, "reconStatus", recon);

    // rgb: Uint8Array
    if (!g_rgbImage.empty()) {
        void* rgbData = nullptr;
        napi_value rgbBuf;
        napi_create_arraybuffer(env, g_rgbImage.size(), &rgbData, &rgbBuf);
        memcpy(rgbData, g_rgbImage.data(), g_rgbImage.size());
        napi_value rgbView;
        napi_create_typedarray(env, napi_uint8_array, g_rgbImage.size(), rgbBuf, 0, &rgbView);
        napi_set_named_property(env, obj, "rgb", rgbView);
    }

    // points: Float32Array（归一化 2D 坐标）
    if (!g_screenPoints.empty()) {
        void* ptData = nullptr;
        napi_value ptBuf;
        napi_create_arraybuffer(env, g_screenPoints.size() * sizeof(float), &ptData, &ptBuf);
        memcpy(ptData, g_screenPoints.data(), g_screenPoints.size() * sizeof(float));
        napi_value ptView;
        napi_create_typedarray(env, napi_float32_array, g_screenPoints.size(), ptBuf, 0, &ptView);
        napi_set_named_property(env, obj, "points", ptView);
    }

    return obj;
}

/// 释放会话（页面退出/重建完成后调用，避免泄漏；先销毁 SpatialRecon 再销毁 AR 会话）
static napi_value Release(napi_env env, napi_callback_info info) {
    try {
        g_pushStop = true;
        if (g_pushThread.joinable()) g_pushThread.join();

        {
            std::lock_guard<std::mutex> lock(g_pcMutex);
            g_pointCloud.clear();
        }
        {
            std::lock_guard<std::mutex> lock(g_previewMutex);
            g_rgbImage.clear();
            g_screenPoints.clear();
            g_previewW = 0;
            g_previewH = 0;
            g_featureCount = 0;
            g_tracking = 2;
        }

        if (g_session != nullptr) {
            HMS_SpatialRecon_DestroySession(g_session);
            g_session = nullptr;
        }
        if (g_arFrame != nullptr) {
            HMS_AREngine_ARFrame_Destroy(g_arFrame);
            g_arFrame = nullptr;
        }
        if (g_arSession != nullptr) {
            HMS_AREngine_ARSession_Pause(g_arSession);
            HMS_AREngine_ARSession_Destroy(g_arSession);
            g_arSession = nullptr;
        }
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    } catch (...) {
        napi_value result;
        napi_get_undefined(env, &result);
        return result;
    }
}

static napi_value SetPreviewSurface(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value argv[1] = {nullptr};
    napi_get_cb_info(env, info, &argc, argv, nullptr, nullptr);
    napi_value result;
    napi_get_boolean(env, false, &result);
    if (argc < 1 || argv[0] == nullptr) return result;
    char sid[64] = {0};
    size_t len = 0;
    napi_get_value_string_utf8(env, argv[0], sid, sizeof(sid), &len);
    uint64_t surfaceId = static_cast<uint64_t>(strtoull(sid, nullptr, 10));
    {
    std::lock_guard<std::mutex> lk(g_winMutex);
    if (g_previewWindow != nullptr) {
        OH_NativeWindow_DestroyNativeWindow(g_previewWindow);
        g_previewWindow = nullptr;
    }
    }
    OHNativeWindow* win = nullptr;
    if (OH_NativeWindow_CreateNativeWindowFromSurfaceId(surfaceId, &win) != 0 || win == nullptr) {
        XZLog("CreateNativeWindowFromSurfaceId failed id=%s", sid);
        return result;
    }
    OH_NativeWindow_NativeWindowHandleOpt(win, SET_FORMAT, NATIVEBUFFER_PIXEL_FMT_RGBA_8888);
    uint64_t usage = NATIVEBUFFER_USAGE_CPU_WRITE | NATIVEBUFFER_USAGE_HW_RENDER | NATIVEBUFFER_USAGE_HW_TEXTURE;
    OH_NativeWindow_NativeWindowHandleOpt(win, SET_USAGE, usage);
    {
        std::lock_guard<std::mutex> lk(g_winMutex);
        g_previewWindow = win;
        g_winW = 0; g_winH = 0;
    }
    XZLog("setPreviewSurface id=%s ok", sid);
    {
        int tw = 420, th = 560;
        std::vector<uint8_t> test((size_t)tw * th * 4, 255);
        for (int y = 0; y < th; ++y) {
            for (int x = 0; x < tw; ++x) {
                size_t o = ((size_t)y * tw + x) * 4;
                test[o] = (uint8_t)(x * 255 / tw);
                test[o + 1] = (uint8_t)(y * 255 / th);
                test[o + 2] = 180;
                test[o + 3] = 255;
            }
        }
        WritePreviewSurface(test.data(), tw, th);
    }
    napi_get_boolean(env, true, &result);
    return result;
}

static napi_value ClearPreviewSurface(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lk(g_winMutex);
    if (g_previewWindow != nullptr) {
        OH_NativeWindow_DestroyNativeWindow(g_previewWindow);
        g_previewWindow = nullptr;
    }
    g_winW = 0; g_winH = 0;
    napi_value result;
    napi_get_undefined(env, &result);
    return result;
}

static napi_value GetOverlayPoints(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lock(g_previewMutex);
    size_t n = g_screenPoints.size();
    void* data = nullptr;
    napi_value ab;
    napi_create_arraybuffer(env, n * sizeof(float), &data, &ab);
    if (n > 0 && data != nullptr) {
        memcpy(data, g_screenPoints.data(), n * sizeof(float));
    }
    napi_value view;
    napi_create_typedarray(env, napi_float32_array, n, ab, 0, &view);
    return view;
}

// ============ 嫌疑人再现：人体骨架 + 原生预览 ============
static void ReenactLoop() {
    int fw = 0, fh = 0;
    while (!g_hStop.load()) {
        if (g_hSession == nullptr || g_hFrame == nullptr) break;
        AREngine_ARStatus arRet = HMS_AREngine_ARSession_Update(g_hSession, g_hFrame);
        if (arRet == ARENGINE_SUCCESS) {
            AREngine_ARCamera* camera = nullptr;
            if (HMS_AREngine_ARFrame_AcquireCamera(g_hSession, g_hFrame, &camera) == ARENGINE_SUCCESS && camera != nullptr) {
                AREngine_ARImage* image = nullptr;
                if (HMS_AREngine_ARFrame_AcquireCameraImage(g_hSession, g_hFrame, &image) == ARENGINE_SUCCESS && image != nullptr) {
                    int srcW = 0, srcH = 0, planeCount = 0;
                    HMS_AREngine_ARImage_GetWidth(g_hSession, image, &srcW);
                    HMS_AREngine_ARImage_GetHeight(g_hSession, image, &srcH);
                    HMS_AREngine_ARImage_GetPlaneCount(g_hSession, image, &planeCount);
                    if (planeCount >= 3 && srcW > 0 && srcH > 0) {
                        const uint8_t* yData = nullptr; int yLen = 0;
                        const uint8_t* uData = nullptr; int uLen = 0;
                        const uint8_t* vData = nullptr; int vLen = 0;
                        int yPS = 1, yRS = srcW, uPS = 1, uRS = srcW / 2, vPS = 1, vRS = srcW / 2;
                        HMS_AREngine_ARImage_GetPlaneData(g_hSession, image, 0, &yData, &yLen);
                        HMS_AREngine_ARImage_GetPlaneData(g_hSession, image, 1, &uData, &uLen);
                        HMS_AREngine_ARImage_GetPlaneData(g_hSession, image, 2, &vData, &vLen);
                        HMS_AREngine_ARImage_GetPlanePixelStride(g_hSession, image, 0, &yPS);
                        HMS_AREngine_ARImage_GetPlaneRowStride(g_hSession, image, 0, &yRS);
                        HMS_AREngine_ARImage_GetPlanePixelStride(g_hSession, image, 1, &uPS);
                        HMS_AREngine_ARImage_GetPlaneRowStride(g_hSession, image, 1, &uRS);
                        HMS_AREngine_ARImage_GetPlanePixelStride(g_hSession, image, 2, &vPS);
                        HMS_AREngine_ARImage_GetPlaneRowStride(g_hSession, image, 2, &vRS);
                        int dstW = srcW, dstH = srcH;
                        if (dstW > PREVIEW_MAX_W) {
                            dstH = (int)((float)dstH * PREVIEW_MAX_W / dstW);
                            dstW = PREVIEW_MAX_W;
                        }
                        std::vector<uint8_t> rgb;
                        Yuv420ToRgb(yData, yRS, yPS, uData, uRS, uPS, vData, vRS, vPS, srcW, srcH, dstW, dstH, rgb);
                        std::vector<uint8_t> rot;
                        RotateRgba90CW(rgb, dstW, dstH, rot);
                        WritePreviewSurface(rot.data(), dstH, dstW);
                        fw = srcW; fh = srcH;
                        std::lock_guard<std::mutex> lk(g_previewMutex);
                        g_tracking = 0;
                    }
                    HMS_AREngine_ARImage_Release(image);
                }
                HMS_AREngine_ARCamera_Release(camera);
            }

            // 人体骨架
            AREngine_ARTrackableList* list = nullptr;
            if (HMS_AREngine_ARTrackableList_Create(g_hSession, &list) == ARENGINE_SUCCESS && list != nullptr) {
                if (HMS_AREngine_ARSession_GetAllTrackables(g_hSession, ARENGINE_TRACKABLE_BODY, list) == ARENGINE_SUCCESS) {
                    int32_t n = 0;
                    HMS_AREngine_ARTrackableList_GetSize(g_hSession, list, &n);
                    if (n > 0) {
                        AREngine_ARTrackable* tr = nullptr;
                        if (HMS_AREngine_ARTrackableList_AcquireItem(g_hSession, list, 0, &tr) == ARENGINE_SUCCESS && tr != nullptr) {
                            AREngine_ARBody* body = reinterpret_cast<AREngine_ARBody*>(tr);
                            const float* pts = nullptr;
                            const AREngine_ARBodySkeletonType* types = nullptr;
                            const AREngine_ARBodySkeletonType* conn = nullptr;
                            const int32_t* validArr = nullptr;
                            int32_t pc = 0, cc = 0;
                            if (HMS_AREngine_ARBody_GetSkeletonPointCount(g_hSession, body, &pc) == ARENGINE_SUCCESS &&
                                HMS_AREngine_ARBody_GetSkeletonPointData2D(g_hSession, body, &pts) == ARENGINE_SUCCESS &&
                                HMS_AREngine_ARBody_GetSkeletonTypes(g_hSession, body, &types) == ARENGINE_SUCCESS &&
                                HMS_AREngine_ARBody_GetSkeletonConnectionSize(g_hSession, body, &cc) == ARENGINE_SUCCESS &&
                                HMS_AREngine_ARBody_GetSkeletonConnection(g_hSession, body, &conn) == ARENGINE_SUCCESS &&
                                pts != nullptr && types != nullptr) {
                                HMS_AREngine_ARBody_GetSkeletonPointIsValid(g_hSession, body, &validArr);
                                std::vector<float> outPts; outPts.reserve((size_t)pc * 2);
                                std::vector<int32_t> outValid;
                                std::vector<int32_t> outTypes; outTypes.reserve((size_t)pc);
                                int idxOf[32];
                                for (int k = 0; k < 32; ++k) idxOf[k] = -1;
                                for (int i = 0; i < pc; ++i) {
                                    float x = pts[i * 2], y = pts[i * 2 + 1];
                                    if (x > 1.5f || y > 1.5f) {
                                        if (fw > 0 && fh > 0) { x /= fw; y /= fh; }
                                    }
                                    // 与预览一致的 90° 顺时针旋转
                                    float nx = 1.0f - y;
                                    float ny = x;
                                    outPts.push_back(nx);
                                    outPts.push_back(ny);
                                    int t = (int)types[i];
                                    if (t > 0 && t < 32) idxOf[t] = i;
                                    outValid.push_back(validArr != nullptr ? validArr[i] : 1);
                                    outTypes.push_back(t);
                                }
                                std::vector<int32_t> outConn;
                                for (int c = 0; c + 1 < cc * 2 && conn != nullptr; c += 2) {
                                    int a = idxOf[(int)conn[c]];
                                    int b = idxOf[(int)conn[c + 1]];
                                    if (a >= 0 && b >= 0) { outConn.push_back(a); outConn.push_back(b); }
                                }
                                std::lock_guard<std::mutex> lk(g_bodyMutex);
                                g_bodyPts.swap(outPts);
                                g_bodyConn.swap(outConn);
                                g_bodyValid.swap(outValid);
                                g_bodyTypes.swap(outTypes);
                            }
                            HMS_AREngine_ARTrackable_Release(tr);
                        }
                    } else {
                        std::lock_guard<std::mutex> lk(g_bodyMutex);
                        g_bodyPts.clear(); g_bodyConn.clear(); g_bodyValid.clear(); g_bodyTypes.clear();
                    }
                }
                HMS_AREngine_ARTrackableList_Destroy(list);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(33));
    }
}

static napi_value StartReenact(napi_env env, napi_callback_info info) {
    napi_value result;
    napi_get_boolean(env, false, &result);
    if (g_hRunning.load()) { napi_get_boolean(env, true, &result); return result; }
    if (g_arSession != nullptr) return result;   // 扫码会话进行中，禁止并开
    if (HMS_AREngine_ARSession_Create_Human_Perception(nullptr, nullptr, &g_hSession) != ARENGINE_SUCCESS || g_hSession == nullptr) {
        g_hSession = nullptr;
        return result;
    }
    if (HMS_AREngine_ARFrame_Create(g_hSession, &g_hFrame) != ARENGINE_SUCCESS) {
        HMS_AREngine_ARSession_Destroy(g_hSession);
        g_hSession = nullptr;
        return result;
    }
    {
        std::lock_guard<std::mutex> lk(g_bodyMutex);
        g_bodyPts.clear(); g_bodyConn.clear(); g_bodyValid.clear();
    }
    g_hStop = false;
    g_hRunning = true;
    g_hThread = std::thread(ReenactLoop);
    napi_get_boolean(env, true, &result);
    return result;
}

static napi_value StopReenact(napi_env env, napi_callback_info info) {
    g_hStop = true;
    if (g_hThread.joinable()) g_hThread.join();
    g_hRunning = false;
    if (g_hFrame != nullptr) { HMS_AREngine_ARFrame_Destroy(g_hFrame); g_hFrame = nullptr; }
    if (g_hSession != nullptr) {
        HMS_AREngine_ARSession_Pause(g_hSession);
        HMS_AREngine_ARSession_Destroy(g_hSession);
        g_hSession = nullptr;
    }
    {
        std::lock_guard<std::mutex> lk(g_bodyMutex);
        g_bodyPts.clear(); g_bodyConn.clear(); g_bodyValid.clear();
    }
    napi_value result;
    napi_get_undefined(env, &result);
    return result;
}

static napi_value IsReenactRunning(napi_env env, napi_callback_info info) {
    napi_value result;
    napi_get_boolean(env, g_hRunning.load(), &result);
    return result;
}

static napi_value GetBodySkeleton(napi_env env, napi_callback_info info) {
    std::lock_guard<std::mutex> lk(g_bodyMutex);
    napi_value obj;
    napi_create_object(env, &obj);
    auto makeF32 = [&](const std::vector<float>& v) {
        void* data = nullptr; napi_value ab;
        napi_create_arraybuffer(env, v.size() * sizeof(float), &data, &ab);
        if (!v.empty() && data) memcpy(data, v.data(), v.size() * sizeof(float));
        napi_value view;
        napi_create_typedarray(env, napi_float32_array, v.size(), ab, 0, &view);
        return view;
    };
    auto makeI32 = [&](const std::vector<int32_t>& v) {
        void* data = nullptr; napi_value ab;
        napi_create_arraybuffer(env, v.size() * sizeof(int32_t), &data, &ab);
        if (!v.empty() && data) memcpy(data, v.data(), v.size() * sizeof(int32_t));
        napi_value view;
        napi_create_typedarray(env, napi_int32_array, v.size(), ab, 0, &view);
        return view;
    };
    napi_set_named_property(env, obj, "points", makeF32(g_bodyPts));
    napi_set_named_property(env, obj, "conn", makeI32(g_bodyConn));
    napi_set_named_property(env, obj, "valid", makeI32(g_bodyValid));
    napi_set_named_property(env, obj, "types", makeI32(g_bodyTypes));
    return obj;
}

// ============ N-API 模块注册 ============
EXTERN_C_START
static napi_value Init(napi_env env, napi_value exports) {
    napi_property_descriptor desc[] = {
        { "isSupport", nullptr, IsSupport, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "hitTest", nullptr, HitTest, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "startScan", nullptr, StartScan, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getProgress", nullptr, GetProgress, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isScanning", nullptr, IsScanning, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stopScan", nullptr, StopScan, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getModelPath", nullptr, GetModelPath, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getPointCloud", nullptr, GetPointCloud, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getStats", nullptr, GetStats, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "setPreviewSurface", nullptr, SetPreviewSurface, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "clearPreviewSurface", nullptr, ClearPreviewSurface, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getOverlayPoints", nullptr, GetOverlayPoints, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "startReenact", nullptr, StartReenact, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "stopReenact", nullptr, StopReenact, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "isReenactRunning", nullptr, IsReenactRunning, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getBodySkeleton", nullptr, GetBodySkeleton, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "getCameraFrame", nullptr, GetCameraFrame, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "filterPly", nullptr, FilterPly, nullptr, nullptr, nullptr, napi_default, nullptr },
        { "release", nullptr, Release, nullptr, nullptr, nullptr, napi_default, nullptr },
    };
    napi_define_properties(env, exports, sizeof(desc) / sizeof(desc[0]), desc);
    return exports;
}
EXTERN_C_END

static napi_module demoModule = {
    .nm_version = 1,
    .nm_flags = 0,
    .nm_filename = nullptr,
    .nm_register_func = Init,
    .nm_modname = "scan3d",
    .nm_priv = nullptr,
    .reserved = { 0 },
};

extern "C" __attribute__((constructor)) void RegisterEntryModule(void) {
    napi_module_register(&demoModule);
}
