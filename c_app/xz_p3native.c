/* 犀照 · 端侧真实照片三维重建（纯 C 实现，双端同源：Windows MSVC / 鸿蒙 OHOS NDK）
 *
 * 说明（真实算法，不依赖桌面 Python/COLMAP/gsplat）：
 *   1) 照片解码：stb_image 解码后缩放到工作分辨率；
 *   2) 特征：多尺度 FAST 角点 + 强度质心方向 + 旋转 BRIEF 256bit 二进制描述子（ORB 类）；
 *   3) 匹配：汉明距离暴力最近邻 + 比值/交叉校验，归一化八点法基础矩阵 RANSAC 几何验证；
 *   4) 增量式 SfM：本质矩阵分解求初始相机对 → 线性三角化 → 6 点 DLT RANSAC PnP →
 *      全局稀疏光束法平差（Schur 补 LM，Huber 权重）→ 联合轨迹三角化；
 *   5) 稠密：基于已知位姿的多视图平面扫描（逆深度假设 + 邻视图颜色一致性 + 3x3 盒式聚合）→
 *      亚像素深度 → 反投影多视体素哈希融合（含稀疏 SfM 点）；
 *   6) 归一化：由相机上方向估计重力、按房间高度估计米制尺度；
 *   7) 导出：标准 3DGS PLY（binary LE，SH0，opacity logit，log 尺度，四元数 wxyz），
 *      每个稠密/稀疏点为各向同性高斯，可直接由 scene_world.js 解析渲染。
 *
 * 所有输出几何与颜色均来自输入照片真实重建；失败时返回明确中文原因，不生成虚假结果。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdint.h>
#include <float.h>
#include <ctype.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#include "xz_p3native.h"

#if defined(XIZHAO_OHOS) && !defined(_MSC_VER)
#define _snprintf snprintf
#endif

#ifdef P3N_STANDALONE
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_GIF
#endif
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(XIZHAO_OHOS) && !defined(_MSC_VER)
#include <pthread.h>
#include <unistd.h>
#define P3N_POSIX_THREADS 1
#elif defined(_MSC_VER) && !defined(XIZHAO_OHOS)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define P3N_WIN_THREADS 1
#endif
#include "stb_image.h"

/* =====================================================================
 * 基础工具
 * ===================================================================== */
static void* p3n_alloc(size_t n) {
    void* p = malloc(n ? n : 1);
    return p;
}
static void* p3n_calloc(size_t n, size_t sz) {
    return calloc(n ? n : 1, sz ? sz : 1);
}

/* 64bit popcount：GCC/Clang 用内建，MSVC/其它用 SWAR */
static inline int p3n_popcnt64(uint64_t x) {
#if defined(_MSC_VER)
    return (int)__popcnt64(x);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_popcountll(x);
#else
    x = x - ((x >> 1) & 0x5555555555555555ULL);
    x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
    x = (x + (x >> 4)) & 0x0F0F0F0F0F0F0F0FULL;
    return (int)((x * 0x0101010101010101ULL) >> 56);
#endif
}
static inline int p3n_popcnt512(const uint64_t a[8], const uint64_t b[8]) {
    return p3n_popcnt64(a[0] ^ b[0]) + p3n_popcnt64(a[1] ^ b[1]) +
           p3n_popcnt64(a[2] ^ b[2]) + p3n_popcnt64(a[3] ^ b[3]) +
           p3n_popcnt64(a[4] ^ b[4]) + p3n_popcnt64(a[5] ^ b[5]) +
           p3n_popcnt64(a[6] ^ b[6]) + p3n_popcnt64(a[7] ^ b[7]);
}

static int p3n_dbg(void) {
    static int v = -1;
    if (v < 0) { const char* e = getenv("P3N_DEBUG"); v = e ? atoi(e) : 0; }
    return v;
}
static double p3n_now_ms(void) {
#if defined(_MSC_VER) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L)
    struct timespec ts;
    if (timespec_get(&ts, TIME_UTC) == TIME_UTC)
        return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#endif
    return (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
}

/* ---- 轻量并行：静态分块，结果确定性不依赖线程调度 ---- */
typedef void (*P3NRangeFn)(int start, int end, void* ud);
static int g_p3n_threads = -1;
static int p3n_thread_count(void) {
    if (g_p3n_threads < 0) {
        int n = 0;
        const char* e = getenv("P3N_THREADS");
        if (e) n = atoi(e);
        if (n <= 0) {
#if defined(P3N_POSIX_THREADS)
            long c = sysconf(_SC_NPROCESSORS_ONLN);
            n = c > 0 ? (int)c : 4;
#elif defined(P3N_WIN_THREADS)
            SYSTEM_INFO si;
            GetSystemInfo(&si);
            n = (int)si.dwNumberOfProcessors;
#else
            n = 4;
#endif
            if (n > 8) n = 8;
            if (n < 1) n = 1;
        }
        g_p3n_threads = n;
    }
    return g_p3n_threads;
}
typedef struct { P3NRangeFn fn; void* ud; int s, e; } P3NRangeArg;
#if defined(P3N_POSIX_THREADS)
static void* p3n_thr_entry(void* p) { P3NRangeArg* a = (P3NRangeArg*)p; a->fn(a->s, a->e, a->ud); return NULL; }
#elif defined(P3N_WIN_THREADS)
static DWORD WINAPI p3n_thr_entry(LPVOID p) { P3NRangeArg* a = (P3NRangeArg*)p; a->fn(a->s, a->e, a->ud); return 0; }
#endif
static void p3n_parallel_for(int n, P3NRangeFn fn, void* ud) {
    int nt = p3n_thread_count();
    P3NRangeArg args[16];
    int t, launched = 0;
#if defined(P3N_POSIX_THREADS)
    pthread_t th[16];
#elif defined(P3N_WIN_THREADS)
    HANDLE th[16];
#endif
    if (n <= 0) return;
    if (nt > n) nt = n;
    if (nt > 16) nt = 16;
    if (nt <= 1) { fn(0, n, ud); return; }
    for (t = 0; t < nt; t++) {
        args[t].fn = fn; args[t].ud = ud;
        args[t].s = (int)((long long)n * t / nt);
        args[t].e = (int)((long long)n * (t + 1) / nt);
    }
    for (t = 1; t < nt; t++) {
#if defined(P3N_POSIX_THREADS)
        if (pthread_create(&th[t], NULL, p3n_thr_entry, &args[t]) == 0) launched |= (1 << t);
#elif defined(P3N_WIN_THREADS)
        th[t] = CreateThread(NULL, 0, p3n_thr_entry, &args[t], 0, NULL);
        if (th[t]) launched |= (1 << t);
#endif
    }
    args[0].fn(args[0].s, args[0].e, args[0].ud);
    for (t = 1; t < nt; t++) {
        if (!(launched & (1 << t))) { args[t].fn(args[t].s, args[t].e, args[t].ud); continue; }
#if defined(P3N_POSIX_THREADS)
        pthread_join(th[t], NULL);
#elif defined(P3N_WIN_THREADS)
        WaitForSingleObject(th[t], INFINITE);
        CloseHandle(th[t]);
#endif
    }
}

static inline double p3n_clampd(double v, double lo, double hi) {
    if (v != v) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static inline int p3n_clampi(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

typedef struct { double x, y, z; } V3;
static inline V3 v3(double x, double y, double z) { V3 r; r.x = x; r.y = y; r.z = z; return r; }
static inline V3 v3add(V3 a, V3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline V3 v3sub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline V3 v3scale(V3 a, double s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline double v3dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline V3 v3cross(V3 a, V3 b) {
    return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x);
}
static inline double v3norm(V3 a) { return sqrt(v3dot(a, a)); }
static inline V3 v3normed(V3 a) {
    double n = v3norm(a);
    if (n < 1e-15) return v3(0, 0, 0);
    return v3scale(a, 1.0 / n);
}

/* 行主序 3x3 矩阵 */
static void m3_identity(double* M) {
    M[0] = 1; M[1] = 0; M[2] = 0;
    M[3] = 0; M[4] = 1; M[5] = 0;
    M[6] = 0; M[7] = 0; M[8] = 1;
}
static void m3_mul(const double* A, const double* B, double* C) {
    double T[9];
    int i, j, k;
    for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) {
        double s = 0;
        for (k = 0; k < 3; k++) s += A[i * 3 + k] * B[k * 3 + j];
        T[i * 3 + j] = s;
    }
    memcpy(C, T, sizeof(T));
}
static void m3_mulv(const double* A, const double* v, double* out) {
    double t[3];
    t[0] = A[0] * v[0] + A[1] * v[1] + A[2] * v[2];
    t[1] = A[3] * v[0] + A[4] * v[1] + A[5] * v[2];
    t[2] = A[6] * v[0] + A[7] * v[1] + A[8] * v[2];
    out[0] = t[0]; out[1] = t[1]; out[2] = t[2];
}
static void m3_mulvt(const double* A, const double* v, double* out) {
    double t[3];
    t[0] = A[0] * v[0] + A[3] * v[1] + A[6] * v[2];
    t[1] = A[1] * v[0] + A[4] * v[1] + A[7] * v[2];
    t[2] = A[2] * v[0] + A[5] * v[1] + A[8] * v[2];
    out[0] = t[0]; out[1] = t[1]; out[2] = t[2];
}
static double m3_det(const double* M) {
    return M[0] * (M[4] * M[8] - M[5] * M[7]) - M[1] * (M[3] * M[8] - M[5] * M[6]) +
           M[2] * (M[3] * M[7] - M[4] * M[6]);
}
static int m3_inv(const double* M, double* out) {
    double d = m3_det(M);
    double t[9];
    if (fabs(d) < 1e-18) return 0;
    t[0] = (M[4] * M[8] - M[5] * M[7]) / d;
    t[1] = (M[2] * M[7] - M[1] * M[8]) / d;
    t[2] = (M[1] * M[5] - M[2] * M[4]) / d;
    t[3] = (M[5] * M[6] - M[3] * M[8]) / d;
    t[4] = (M[0] * M[8] - M[2] * M[6]) / d;
    t[5] = (M[2] * M[3] - M[0] * M[5]) / d;
    t[6] = (M[3] * M[7] - M[4] * M[6]) / d;
    t[7] = (M[1] * M[6] - M[0] * M[7]) / d;
    t[8] = (M[0] * M[4] - M[1] * M[3]) / d;
    memcpy(out, t, sizeof(t));
    return 1;
}
static int p3n_inv3(const double* A, double* inv) {
    double d = m3_det(A);
    if (fabs(d) < 1e-20) return 0;
    return m3_inv(A, inv);
}
/* Rodrigues：旋转向量 w -> 旋转矩阵 R（行主序） */
static void m3_rodrigues(const double w[3], double* R) {
    double th = sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]);
    double c, s, k, x, y, z;
    if (th < 1e-12) { m3_identity(R); return; }
    c = cos(th); s = sin(th);
    k = (1.0 - c) / (th * th);
    x = w[0]; y = w[1]; z = w[2];
    {
        double st = s / th;
        R[0] = c + k * x * x;      R[1] = k * x * y - st * z; R[2] = k * x * z + st * y;
        R[3] = k * y * x + st * z; R[4] = c + k * y * y;      R[5] = k * y * z - st * x;
        R[6] = k * z * x - st * y; R[7] = k * z * y + st * x; R[8] = c + k * z * z;
    }
}
static void m3_to_rotvec(const double* R, double w[3]) {
    double tr = R[0] + R[4] + R[8];
    double c = p3n_clampd((tr - 1.0) * 0.5, -1.0, 1.0);
    double th = acos(c);
    if (th < 1e-9) {
        w[0] = 0.5 * (R[7] - R[5]);
        w[1] = 0.5 * (R[2] - R[6]);
        w[2] = 0.5 * (R[3] - R[1]);
        return;
    }
    if (th > M_PI - 1e-6) {
        double xx = (R[0] + 1.0) * 0.5, yy = (R[4] + 1.0) * 0.5, zz = (R[8] + 1.0) * 0.5;
        double ax, ay, az;
        if (xx >= yy && xx >= zz) { ax = sqrt(fmax(0, xx)); ay = R[1] / (2 * ax + 1e-12); az = R[2] / (2 * ax + 1e-12); }
        else if (yy >= zz) { ay = sqrt(fmax(0, yy)); ax = R[1] / (2 * ay + 1e-12); az = R[5] / (2 * ay + 1e-12); }
        else { az = sqrt(fmax(0, zz)); ax = R[2] / (2 * az + 1e-12); ay = R[5] / (2 * az + 1e-12); }
        w[0] = ax * th; w[1] = ay * th; w[2] = az * th;
        return;
    }
    {
        double s = th / (2.0 * sin(th));
        w[0] = (R[7] - R[5]) * s;
        w[1] = (R[2] - R[6]) * s;
        w[2] = (R[3] - R[1]) * s;
    }
}

/* 对称矩阵 Jacobi 特征分解：A(n*n, 行主序，将被破坏)，特征值 evals，特征向量 V 列为主序 */
static void p3n_jacobi_eigen(double* A, int n, double* evals, double* V) {
    int i, j, k, sweep;
    for (i = 0; i < n; i++) for (j = 0; j < n; j++) V[i * n + j] = (i == j) ? 1.0 : 0.0;
    for (sweep = 0; sweep < 24; sweep++) {
        double off = 0.0, scale = 0.0;
        for (i = 0; i < n; i++) {
            scale += fabs(A[i * n + i]);
            for (j = i + 1; j < n; j++) off += fabs(A[i * n + j]);
        }
        if (off <= 1e-11 * (scale + 1e-30)) break;
        for (i = 0; i < n; i++) {
            for (j = i + 1; j < n; j++) {
                double aij = A[i * n + j];
                double aii, ajj, tau, t, c, s;
                if (fabs(aij) < 1e-18) continue;
                aii = A[i * n + i]; ajj = A[j * n + j];
                tau = (ajj - aii) / (2.0 * aij);
                t = (tau >= 0 ? 1.0 : -1.0) / (fabs(tau) + sqrt(1.0 + tau * tau));
                c = 1.0 / sqrt(1.0 + t * t);
                s = t * c;
                for (k = 0; k < n; k++) {
                    double aki = A[k * n + i], akj = A[k * n + j];
                    A[k * n + i] = c * aki - s * akj;
                    A[k * n + j] = s * aki + c * akj;
                }
                for (k = 0; k < n; k++) {
                    double aik = A[i * n + k], ajk = A[j * n + k];
                    A[i * n + k] = c * aik - s * ajk;
                    A[j * n + k] = s * aik + c * ajk;
                }
                for (k = 0; k < n; k++) {
                    double vki = V[k * n + i], vkj = V[k * n + j];
                    V[k * n + i] = c * vki - s * vkj;
                    V[k * n + j] = s * vki + c * vkj;
                }
            }
        }
    }
    for (i = 0; i < n; i++) evals[i] = A[i * n + i];
}
/* 取对称矩阵最小特征值对应特征向量（n<=16） */
static int p3n_sym_smallest_vec(const double* M, int n, double* out) {
    double A[16 * 16], V[16 * 16], ev[16];
    int i, j, best = 0;
    if (n > 16) return 0;
    for (i = 0; i < n; i++) for (j = 0; j < n; j++) A[i * n + j] = M[i * n + j];
    p3n_jacobi_eigen(A, n, ev, V);
    for (i = 1; i < n; i++) if (ev[i] < ev[best]) best = i;
    for (i = 0; i < n; i++) out[i] = V[i * n + best];
    return 1;
}
static void p3n_sym3(const double* M, double* ev, double* V) {
    double A[9];
    memcpy(A, M, sizeof(A));
    p3n_jacobi_eigen(A, 3, ev, V);
}
/* 3x3 SVD：M = U * diag(S) * V^T，U/V 列主序存储，S 降序 */
static void p3n_svd3(const double* M, double* U, double* S, double* V) {
    double MtM[9], evv[3];
    int i, j, k;
    for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) {
        double a = 0;
        for (k = 0; k < 3; k++) a += M[k * 3 + i] * M[k * 3 + j];
        MtM[i * 3 + j] = a;
    }
    p3n_sym3(MtM, evv, V);
    for (i = 0; i < 3; i++) for (j = i + 1; j < 3; j++) {
        if (evv[j] > evv[i]) {
            double t = evv[i]; evv[i] = evv[j]; evv[j] = t;
            for (k = 0; k < 3; k++) { t = V[k * 3 + i]; V[k * 3 + i] = V[k * 3 + j]; V[k * 3 + j] = t; }
        }
    }
    for (i = 0; i < 3; i++) S[i] = sqrt(fmax(0.0, evv[i]));
    /* 直接由 U_i = M V_i / S_i 求左奇异向量（避免重奇异值/退化时 U 与 V 列顺序错配） */
    for (i = 0; i < 3; i++) {
        if (S[i] > 1e-6 * (S[0] > 1e-30 ? S[0] : 1.0)) {
            double mv[3] = { 0, 0, 0 };
            double n2 = 0;
            for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) mv[j] += M[j * 3 + k] * V[k * 3 + i];
            for (j = 0; j < 3; j++) n2 += mv[j] * mv[j];
            if (n2 > 0) {
                double inv = 1.0 / sqrt(n2);
                for (j = 0; j < 3; j++) U[j * 3 + i] = mv[j] * inv;
                continue;
            }
        }
        /* 零奇异值：Gram-Schmidt 找与已求 U 列正交的单位向量 */
        {
            int best = -1;
            double bestn = -1, bestv[3] = { 0, 0, 1 };
            int e;
            for (e = 0; e < 3; e++) {
                double v[3] = { e == 0 ? 1.0 : 0.0, e == 1 ? 1.0 : 0.0, e == 2 ? 1.0 : 0.0 };
                int q;
                double n2;
                for (q = 0; q < i && q < 3; q++) {
                    double d = v[0] * U[0 * 3 + q] + v[1] * U[1 * 3 + q] + v[2] * U[2 * 3 + q];
                    v[0] -= d * U[0 * 3 + q]; v[1] -= d * U[1 * 3 + q]; v[2] -= d * U[2 * 3 + q];
                }
                n2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2];
                if (n2 > bestn) { bestn = n2; best = e; bestv[0] = v[0]; bestv[1] = v[1]; bestv[2] = v[2]; }
            }
            if (bestn > 1e-18) {
                double inv = 1.0 / sqrt(bestn);
                for (j = 0; j < 3; j++) U[j * 3 + i] = bestv[j] * inv;
            } else {
                for (j = 0; j < 3; j++) U[j * 3 + i] = (j == i) ? 1.0 : 0.0;
            }
            (void)best;
        }
    }
}

/* =====================================================================
 * 图像读取 / 缩放 / 模糊
 * ===================================================================== */
static unsigned char* p3n_read_file(const char* path, int* out_len) {
    FILE* f = fopen(path, "rb");
    long sz;
    unsigned char* buf;
    size_t got;
    if (out_len) *out_len = 0;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    sz = ftell(f);
    if (sz <= 0 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    fseek(f, 0, SEEK_SET);
    buf = (unsigned char*)p3n_alloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got == 0) { free(buf); return NULL; }
    if (out_len) *out_len = (int)got;
    return buf;
}

static unsigned char* p3n_resize_rgb(const unsigned char* src, int sw, int sh, int dw, int dh) {
    unsigned char* dst = (unsigned char*)p3n_alloc((size_t)dw * dh * 3);
    int x, y;
    if (!dst) return NULL;
    if (dw == sw && dh == sh) { memcpy(dst, src, (size_t)dw * dh * 3); return dst; }
    for (y = 0; y < dh; y++) {
        double fy = ((double)y + 0.5) * sh / dh - 0.5;
        int y0 = (int)floor(fy);
        double wy = fy - y0;
        int y1;
        if (y0 < 0) { y0 = 0; wy = 0; }
        y1 = y0 + 1; if (y1 >= sh) y1 = sh - 1;
        for (x = 0; x < dw; x++) {
            double fx = ((double)x + 0.5) * sw / dw - 0.5;
            int x0 = (int)floor(fx);
            double wx = fx - x0;
            int x1, c;
            const unsigned char* p00; const unsigned char* p10; const unsigned char* p01; const unsigned char* p11;
            unsigned char* q;
            if (x0 < 0) { x0 = 0; wx = 0; }
            x1 = x0 + 1; if (x1 >= sw) x1 = sw - 1;
            p00 = src + ((size_t)y0 * sw + x0) * 3;
            p10 = src + ((size_t)y0 * sw + x1) * 3;
            p01 = src + ((size_t)y1 * sw + x0) * 3;
            p11 = src + ((size_t)y1 * sw + x1) * 3;
            q = dst + ((size_t)y * dw + x) * 3;
            for (c = 0; c < 3; c++) {
                double v = (1 - wy) * ((1 - wx) * p00[c] + wx * p10[c]) + wy * ((1 - wx) * p01[c] + wx * p11[c]);
                q[c] = (unsigned char)p3n_clampi((int)(v + 0.5), 0, 255);
            }
        }
    }
    return dst;
}

static unsigned char* p3n_rgb_to_gray(const unsigned char* rgb, int w, int h) {
    unsigned char* g = (unsigned char*)p3n_alloc((size_t)w * h);
    int i;
    if (!g) return NULL;
    for (i = 0; i < w * h; i++) {
        g[i] = (unsigned char)((77 * rgb[i * 3] + 150 * rgb[i * 3 + 1] + 29 * rgb[i * 3 + 2] + 128) >> 8);
    }
    return g;
}

static unsigned char* p3n_box_blur(const unsigned char* g, int w, int h) {
    unsigned char* out = (unsigned char*)p3n_alloc((size_t)w * h);
    uint32_t* integ;
    int x, y, stride = w + 1;
    if (!out) return NULL;
    integ = (uint32_t*)p3n_calloc((size_t)(w + 1) * (h + 1), sizeof(uint32_t));
    if (!integ) { free(out); return NULL; }
    for (y = 0; y < h; y++) {
        uint32_t rs = 0;
        for (x = 0; x < w; x++) {
            rs += g[y * w + x];
            integ[(y + 1) * stride + (x + 1)] = integ[y * stride + (x + 1)] + rs;
        }
    }
    for (y = 0; y < h; y++) {
        int y0 = y - 2 < 0 ? 0 : y - 2;
        int y1 = y + 2 >= h ? h - 1 : y + 2;
        for (x = 0; x < w; x++) {
            int x0 = x - 2 < 0 ? 0 : x - 2;
            int x1 = x + 2 >= w ? w - 1 : x + 2;
            uint32_t s = integ[(y1 + 1) * stride + (x1 + 1)] - integ[y0 * stride + (x1 + 1)] -
                         integ[(y1 + 1) * stride + x0] + integ[y0 * stride + x0];
            int area = (x1 - x0 + 1) * (y1 - y0 + 1);
            out[y * w + x] = (unsigned char)(s / (uint32_t)area);
        }
    }
    free(integ);
    return out;
}

/* =====================================================================
 * ORB 类特征：多尺度 FAST + 方向质心 + 旋转 BRIEF
 * ===================================================================== */
typedef struct P3NFeature {
    float x, y;
    float scale;
    float angle;
    float resp;
    unsigned char sd[128];    /* 直立描述子（对同滚转视角最稳定） */
    unsigned char sdr[128];   /* 旋转不变描述子（按主导方向旋转，跨横竖拍匹配） */
} P3NFeature;

typedef struct P3NFastCorner {
    int x, y;
    int score;
} P3NFastCorner;

typedef struct P3NBrief {
    int16_t off[32][512][4];
} P3NBrief;

static void p3n_brief_init(P3NBrief* br) {
    uint32_t seed = 0x9E3779B9u;
    int i, a, k;
    double px[1024], py[1024];
    for (i = 0; i < 1024; i++) {
        double x = 0, y = 0;
        int tries = 0;
        for (;;) {
            double gx, gy;
            seed = seed * 1664525u + 1013904223u;
            gx = ((double)(seed >> 8) / 16777216.0 - 0.5) * 2.0;
            seed = seed * 1664525u + 1013904223u;
            gy = ((double)(seed >> 8) / 16777216.0 - 0.5) * 2.0;
            seed = seed * 1664525u + 1013904223u;
            { double t = ((double)(seed >> 8) / 16777216.0 - 0.5) * 2.0; gx += t; }
            seed = seed * 1664525u + 1013904223u;
            { double t = ((double)(seed >> 8) / 16777216.0 - 0.5) * 2.0; gy += t; }
            x = gx * 8.5;
            y = gy * 8.5;
            if (x * x + y * y <= 24.0 * 24.0) break;
            if (++tries > 100) { x = 0; y = 0; break; }
        }
        px[i] = x; py[i] = y;
    }
    for (a = 0; a < 32; a++) {
        double th = (double)a * (2.0 * M_PI / 32.0);
        double c = cos(th), s = sin(th);
        for (k = 0; k < 512; k++) {
            double x1 = px[k * 2], y1 = py[k * 2], x2 = px[k * 2 + 1], y2 = py[k * 2 + 1];
            double r1x = c * x1 - s * y1, r1y = s * x1 + c * y1;
            double r2x = c * x2 - s * y2, r2y = s * x2 + c * y2;
            br->off[a][k][0] = (int16_t)lrint(r1x);
            br->off[a][k][1] = (int16_t)lrint(r1y);
            br->off[a][k][2] = (int16_t)lrint(r2x);
            br->off[a][k][3] = (int16_t)lrint(r2y);
        }
    }
}

static int p3n_fast_detect(const unsigned char* img, int w, int h, int thr, int margin, int perCell,
                           P3NFastCorner* out, int cap) {
    static const int cx[16] = { 0, 1, 2, 3, 3, 3, 2, 1, 0, -1, -2, -3, -3, -3, -2, -1 };
    static const int cy[16] = { -3, -3, -2, -1, 0, 1, 2, 3, 3, 3, 2, 1, 0, -1, -2, -3 };
    int x, y, n = 0;
    P3NFastCorner* tmp;
    if (w < margin * 2 + 8 || h < margin * 2 + 8) return 0;
    tmp = (P3NFastCorner*)p3n_alloc(sizeof(P3NFastCorner) * (size_t)(w * h / 4 + 16));
    if (!tmp) return 0;
    for (y = margin; y < h - margin; y++) {
        const unsigned char* row = img + (size_t)y * w;
        for (x = margin; x < w - margin; x++) {
            int p = row[x];
            int v[16], i, bright = 0, dark = 0, score = 0;
            v[0] = img[(size_t)(y + cy[0]) * w + x + cx[0]];
            v[8] = img[(size_t)(y + cy[8]) * w + x + cx[8]];
            v[4] = img[(size_t)(y + cy[4]) * w + x + cx[4]];
            v[12] = img[(size_t)(y + cy[12]) * w + x + cx[12]];
            if (v[0] > p + thr) bright++; else if (v[0] < p - thr) dark++;
            if (v[8] > p + thr) bright++; else if (v[8] < p - thr) dark++;
            if (v[4] > p + thr) bright++; else if (v[4] < p - thr) dark++;
            if (v[12] > p + thr) bright++; else if (v[12] < p - thr) dark++;
            if (bright < 3 && dark < 3) continue;
            {
                int okB = 0, okD = 0, runB = 0, runD = 0, maxRunB = 0, maxRunD = 0;
                for (i = 0; i < 16; i++) {
                    int q = img[(size_t)(y + cy[i]) * w + x + cx[i]];
                    v[i] = q;
                    if (q > p + thr) { runB++; runD = 0; if (runB > maxRunB) maxRunB = runB; }
                    else if (q < p - thr) { runD++; runB = 0; if (runD > maxRunD) maxRunD = runD; }
                    else { runB = 0; runD = 0; }
                }
                for (i = 0; i < 8; i++) {
                    int q = v[i];
                    if (q > p + thr) { runB++; runD = 0; if (runB > maxRunB) maxRunB = runB; }
                    else if (q < p - thr) { runD++; runB = 0; if (runD > maxRunD) maxRunD = runD; }
                    else { runB = 0; runD = 0; }
                }
                okB = maxRunB >= 9;
                okD = maxRunD >= 9;
                if (!okB && !okD) continue;
            }
            for (i = 0; i < 16; i++) score += abs(v[i] - p);
            if (n < (w * h / 4 + 16)) { tmp[n].x = x; tmp[n].y = y; tmp[n].score = score; n++; }
        }
    }
    {
        int gx = 16, gy = 12;
        P3NFastCorner best[192][12];
        if (perCell > 12) perCell = 12;
        if (perCell < 1) perCell = 1;
        int cnt[192];
        int cell, i, outn = 0;
        for (cell = 0; cell < 192; cell++) cnt[cell] = 0;
        for (i = 0; i < n; i++) {
            int ix = (int)((long long)tmp[i].x * gx / w);
            int iy = (int)((long long)tmp[i].y * gy / h);
            int j;
            if (ix < 0) ix = 0; if (ix >= gx) ix = gx - 1;
            if (iy < 0) iy = 0; if (iy >= gy) iy = gy - 1;
            cell = iy * gx + ix;
            if (cnt[cell] < perCell) {
                best[cell][cnt[cell]++] = tmp[i];
            } else {
                int weak = 0;
                for (j = 1; j < perCell; j++) if (best[cell][j].score < best[cell][weak].score) weak = j;
                if (tmp[i].score > best[cell][weak].score) best[cell][weak] = tmp[i];
            }
        }
        for (cell = 0; cell < 192 && outn < cap; cell++) {
            int j;
            for (j = 0; j < cnt[cell] && outn < cap; j++) out[outn++] = best[cell][j];
        }
        free(tmp);
        return outn;
    }
}

/* 由灰度图计算梯度场（中心差分），供主导方向估计与旋转不变描述子双线性采样 */
static void p3n_level_grads(const unsigned char* g, int w, int h, float* gx, float* gy) {
    int x, y;
    for (y = 0; y < h; y++) {
        const unsigned char* r0 = g + (size_t)(y > 0 ? y - 1 : y) * w;
        const unsigned char* r1 = g + (size_t)(y < h - 1 ? y + 1 : y) * w;
        const unsigned char* rc = g + (size_t)y * w;
        float* ox = gx + (size_t)y * w;
        float* oy = gy + (size_t)y * w;
        for (x = 0; x < w; x++) {
            int xm = x > 0 ? x - 1 : x, xp = x < w - 1 ? x + 1 : x;
            ox[x] = (float)((int)rc[xp] - (int)rc[xm]);
            oy[x] = (float)((int)r1[x] - (int)r0[x]);
        }
    }
}
static inline void p3n_bilin2(const float* gx, const float* gy, int w, int h, double x, double y,
                              double* ox, double* oy) {
    int x0 = (int)floor(x), y0 = (int)floor(y);
    double fx = x - x0, fy = y - y0;
    int x1 = x0 + 1, y1 = y0 + 1;
    if (x0 < 0) { x0 = 0; fx = 0; }
    if (x0 >= w - 1) { x0 = w - 2; x1 = w - 1; fx = 1; }
    if (x1 < 0) x1 = 0;
    if (x1 >= w) x1 = w - 1;
    if (y0 < 0) { y0 = 0; fy = 0; }
    if (y0 >= h - 1) { y0 = h - 2; y1 = h - 1; fy = 1; }
    if (y1 < 0) y1 = 0;
    if (y1 >= h) y1 = h - 1;
    {
        double w00 = (1 - fx) * (1 - fy), w10 = fx * (1 - fy), w01 = (1 - fx) * fy, w11 = fx * fy;
        size_t i00 = (size_t)y0 * w + x0, i10 = (size_t)y0 * w + x1;
        size_t i01 = (size_t)y1 * w + x0, i11 = (size_t)y1 * w + x1;
        *ox = w00 * gx[i00] + w10 * gx[i10] + w01 * gx[i01] + w11 * gx[i11];
        *oy = w00 * gy[i00] + w10 * gy[i10] + w01 * gy[i01] + w11 * gy[i11];
    }
}
/* 主导方向：±10 像素窗口 36 方向梯度直方图（高斯加权 + 圆周平滑 + 抛物线插值） */
static double p3n_dominant_orientation(const float* gx, const float* gy, int w, int h, int cx, int cy) {
    double hist[36];
    double best = -1.0;
    int i, bi = 0, dx, dy;
    const double sigma = 4.5;
    memset(hist, 0, sizeof(hist));
    for (dy = -12; dy <= 12; dy++) {
        int y = cy + dy;
        if (y < 0 || y >= h) continue;
        for (dx = -12; dx <= 12; dx++) {
            int x = cx + dx;
            double vx, vy, mag, ang, wgt;
            int bin;
            if (x < 0 || x >= w) continue;
            vx = gx[(size_t)y * w + x];
            vy = gy[(size_t)y * w + x];
            mag = sqrt(vx * vx + vy * vy);
            if (mag < 1e-6) continue;
            ang = atan2(vy, vx);
            wgt = mag * exp(-(dx * dx + dy * dy) / (2.0 * sigma * sigma));
            bin = (int)floor((ang + M_PI) / (2.0 * M_PI) * 36.0);
            bin %= 36; if (bin < 0) bin += 36;
            hist[bin] += wgt;
        }
    }
    {
        double sm[36];
        for (i = 0; i < 36; i++) {
            sm[i] = (hist[(i + 35) % 36] + 2.0 * hist[i] + hist[(i + 1) % 36]) * 0.25;
        }
        for (i = 0; i < 36; i++) if (sm[i] > best) { best = sm[i]; bi = i; }
        if (best < 1e-9) return 0.0;
        {
            double l = sm[(bi + 35) % 36], c = sm[bi], r = sm[(bi + 1) % 36];
            double den = l - 2.0 * c + r;
            double delta = fabs(den) > 1e-12 ? 0.5 * (l - r) / den : 0.0;
            if (delta > 0.5) delta = 0.5;
            if (delta < -0.5) delta = -0.5;
            return ((double)bi + delta + 0.5) * (2.0 * M_PI / 36.0) - M_PI;
        }
    }
}
/* 旋转不变 128 维 SIFT 描述子：按主导方向旋转 16x16 采样网格，梯度角度相对主导方向，
   4x4 空间格 × 8 方向三线性插值，RootSIFT 归一化（对相机横竖拍/滚转鲁棒） */
static void p3n_describe_sift(const float* gx, const float* gy, int w, int h, int cx, int cy,
                              double theta, unsigned char sd[128]) {
    double d[128];
    double ct = cos(theta), st = sin(theta);
    int sy2, sx2;
    memset(d, 0, sizeof(d));
    for (sy2 = 0; sy2 < 16; sy2++) {
        double v = -8.0 + (sy2 + 0.5);
        for (sx2 = 0; sx2 < 16; sx2++) {
            double u = -8.0 + (sx2 + 0.5);
            double x = (double)cx + ct * u - st * v;
            double y = (double)cy + st * u + ct * v;
            double vx, vy, mag, phi, wgt, cxf, cyf, of;
            int ix0, iy0, ob0, iyy, obb, q;
            if (x < 1.0 || x > w - 2.0 || y < 1.0 || y > h - 2.0) continue;
            p3n_bilin2(gx, gy, w, h, x, y, &vx, &vy);
            mag = sqrt(vx * vx + vy * vy);
            if (mag < 1e-6) continue;
            phi = atan2(vy, vx) - theta;
            while (phi < -M_PI) phi += 2.0 * M_PI;
            while (phi >= M_PI) phi -= 2.0 * M_PI;
            cxf = (u + 8.0) * 0.25 - 0.5;
            cyf = (v + 8.0) * 0.25 - 0.5;
            ix0 = (int)floor(cxf);
            iy0 = (int)floor(cyf);
            of = (phi + M_PI) / (2.0 * M_PI) * 8.0 - 0.5;
            ob0 = (int)floor(of);
            wgt = mag * exp(-(u * u + v * v) / 32.0);
            for (q = 0; q < 2; q++) {
                double wx;
                int ix;
                if (q == 0) { ix = ix0; wx = 1.0 - (cxf - ix0); }
                else { ix = ix0 + 1; wx = cxf - ix0; }
                if (ix < 0 || ix > 3) continue;
                for (iyy = 0; iyy < 2; iyy++) {
                    double wyy;
                    int iy;
                    if (iyy == 0) { iy = iy0; wyy = 1.0 - (cyf - iy0); }
                    else { iy = iy0 + 1; wyy = cyf - iy0; }
                    if (iy < 0 || iy > 3) continue;
                    for (obb = 0; obb < 2; obb++) {
                        double wo;
                        int ob;
                        if (obb == 0) { ob = ob0; wo = 1.0 - (of - ob0); }
                        else { ob = ob0 + 1; wo = of - ob0; }
                        ob = ((ob % 8) + 8) % 8;
                        d[((ix * 4 + iy) * 8) + ob] += wgt * wx * wyy * wo;
                    }
                }
            }
        }
    }
    {
        double sum = 0, clamped = 0;
        int idx;
        for (idx = 0; idx < 128; idx++) sum += d[idx];
        if (sum < 1e-9) { memset(sd, 0, 128); return; }
        for (idx = 0; idx < 128; idx++) {
            d[idx] /= sum;
            if (d[idx] > 0.2) { d[idx] = 0.2; }
            clamped += d[idx];
        }
        if (clamped < 1e-9) { memset(sd, 0, 128); return; }
        for (idx = 0; idx < 128; idx++) {
            double val = sqrt(d[idx] / clamped);
            if (val > 1.0) val = 1.0;
            sd[idx] = (unsigned char)(val * 255.0 + 0.5);
        }
    }
}


static int p3n_extract_features(const unsigned char* gray, int w, int h, const P3NBrief* br, int mode,
                                P3NFeature** out_feat, int* out_n) {
    static const double scales[6] = { 1.0, 1.25, 1.5625, 1.953125, 2.44140625, 3.0517578125 };
    int lv, total = 0, cap = 4096;
    P3NFeature* feats = (P3NFeature*)p3n_alloc(sizeof(P3NFeature) * (size_t)cap);
    int margin = 16;
    int maxLv = 5, perCell = 10, fastThr = 10;
    if (mode <= 0) { maxLv = 4; perCell = 4; fastThr = 12; }
    else if (mode == 1) { maxLv = 5; perCell = 4; fastThr = 10; }
    else if (mode == 2) { maxLv = 6; perCell = 5; fastThr = 10; }
    else { maxLv = 6; perCell = 6; fastThr = 8; }
    (void)br;
    if (!feats) { *out_feat = NULL; *out_n = 0; return 0; }
    for (lv = 0; lv < maxLv; lv++) {
        double sc = scales[lv];
        int lw = (int)floor(w / sc + 0.5), lh = (int)floor(h / sc + 0.5);
        unsigned char* lg = NULL;
        float* gxf = NULL;
        float* gyf = NULL;
        P3NFastCorner* corners = NULL;
        int nc, i;
        if (lw < margin * 2 + 8 || lh < margin * 2 + 8) continue;
        if (lv == 0) {
            lg = (unsigned char*)p3n_alloc((size_t)w * h);
            if (!lg) break;
            memcpy(lg, gray, (size_t)w * h);
        } else {
            int x, y;
            lg = (unsigned char*)p3n_alloc((size_t)lw * lh);
            if (!lg) break;
            for (y = 0; y < lh; y++) {
                double fy = ((double)y + 0.5) * h / lh - 0.5;
                int y0 = (int)floor(fy); double wy = fy - y0; int y1;
                if (y0 < 0) { y0 = 0; wy = 0; }
                y1 = y0 + 1; if (y1 >= h) y1 = h - 1;
                for (x = 0; x < lw; x++) {
                    double fx = ((double)x + 0.5) * w / lw - 0.5;
                    int x0 = (int)floor(fx); double wx = fx - x0; int x1;
                    double v;
                    if (x0 < 0) { x0 = 0; wx = 0; }
                    x1 = x0 + 1; if (x1 >= w) x1 = w - 1;
                    v = (1 - wy) * ((1 - wx) * gray[(size_t)y0 * w + x0] + wx * gray[(size_t)y0 * w + x1]) +
                        wy * ((1 - wx) * gray[(size_t)y1 * w + x0] + wx * gray[(size_t)y1 * w + x1]);
                    lg[(size_t)y * lw + x] = (unsigned char)p3n_clampi((int)(v + 0.5), 0, 255);
                }
            }
        }
        gxf = (float*)p3n_alloc(sizeof(float) * (size_t)lw * lh);
        gyf = (float*)p3n_alloc(sizeof(float) * (size_t)lw * lh);
        if (!gxf || !gyf) { free(gxf); free(gyf); free(lg); break; }
        {
            unsigned char* sm = p3n_box_blur(lg, lw, lh);
            if (sm) { p3n_level_grads(sm, lw, lh, gxf, gyf); free(sm); }
            else p3n_level_grads(lg, lw, lh, gxf, gyf);
        }
        corners = (P3NFastCorner*)p3n_alloc(sizeof(P3NFastCorner) * 4096);
        if (!corners) { free(gxf); free(gyf); free(lg); break; }
        nc = p3n_fast_detect(lg, lw, lh, fastThr, margin, perCell, corners, 4096);
        for (i = 0; i < nc; i++) {
            int cx = corners[i].x, cy = corners[i].y;
            double theta = 0;
            if (total >= cap) {
                P3NFeature* nf;
                cap *= 2;
                nf = (P3NFeature*)realloc(feats, sizeof(P3NFeature) * (size_t)cap);
                if (!nf) { free(feats); feats = NULL; free(corners); free(gxf); free(gyf); free(lg); *out_feat = NULL; *out_n = 0; return 0; }
                feats = nf;
            }
            {
                P3NFeature* f = &feats[total];
                memset(f, 0, sizeof(*f));
                f->x = (float)(cx * sc);
                f->y = (float)(cy * sc);
                f->scale = (float)sc;
                f->resp = (float)corners[i].score;
                theta = p3n_dominant_orientation(gxf, gyf, lw, lh, cx, cy);
                p3n_describe_sift(gxf, gyf, lw, lh, cx, cy, 0.0, f->sd);
                p3n_describe_sift(gxf, gyf, lw, lh, cx, cy, theta, f->sdr);
                f->angle = (float)theta;
                total++;
            }
        }
        free(corners);
        free(gxf);
        free(gyf);
        free(lg);
    }
    *out_feat = feats;
    *out_n = total;
    return total;
}


/* =====================================================================
 * 匹配 / 基础矩阵 RANSAC / 本质矩阵 / PnP / 三角化 / 光束法平差
 * ===================================================================== */
typedef struct P3NMRes { int a, b, dist; } P3NMRes;
static int p3n_mres_cmp(const void* pa, const void* pb) {
    const P3NMRes* A = (const P3NMRes*)pa;
    const P3NMRes* B = (const P3NMRes*)pb;
    return A->dist - B->dist;
}

/* 128 维 RootSIFT 描述子平方距离（4 字节展开 + 早停：>=lim 即返回 lim） */
static inline int p3n_desc_l2(const unsigned char* a, const unsigned char* b, int lim) {
    int dist = 0, kk;
    for (kk = 0; kk < 128; kk += 4) {
        int d0 = (int)a[kk] - (int)b[kk];
        int d1 = (int)a[kk + 1] - (int)b[kk + 1];
        int d2 = (int)a[kk + 2] - (int)b[kk + 2];
        int d3 = (int)a[kk + 3] - (int)b[kk + 3];
        dist += d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3;
        if (dist >= lim) return lim;
    }
    return dist;
}
/* 双描述子特征距离：mode 0=直立描述子（同滚转），1=旋转不变描述子（跨横竖拍） */
static inline int p3n_feat_dist(const P3NFeature* a, const P3NFeature* b, int lim, int mode) {
    if (mode == 1) return p3n_desc_l2(a->sdr, b->sdr, lim);
    if (mode == 2) {
        int du = p3n_desc_l2(a->sd, b->sd, lim);
        int dr = p3n_desc_l2(a->sdr, b->sdr, du < lim ? du : lim);
        return du < dr ? du : dr;
    }
    return p3n_desc_l2(a->sd, b->sd, lim);
}

static double p3n_ratio(void) {
    static double v = -1.0;
    if (v < 0.0) {
        const char* e = getenv("P3N_RATIO");
        v = e ? atof(e) : 0.78;
        if (v < 0.3) v = 0.3;
        if (v > 0.98) v = 0.98;
    }
    return v;
}

/* 暴力匹配：描述子距离 + 比值校验 + 交叉最近邻（带早停剪枝）。返回匹配数，outA/outB 按距离升序截断 maxOut */
static int p3n_match_pair(const P3NFeature* fa, int na, const P3NFeature* fb, int nb,
                          int* outA, int* outB, int maxOut, int mode) {
    int* bestA; int* bestAD; int* secondA; int* bestB; int* bestBD;
    P3NMRes* cand = NULL;
    int nc = 0, cap = 1024, i, j, k, outn = 0;
    if (na <= 0 || nb <= 0) return 0;
    bestA = (int*)p3n_alloc(sizeof(int) * (size_t)na);
    bestAD = (int*)p3n_alloc(sizeof(int) * (size_t)na);
    secondA = (int*)p3n_alloc(sizeof(int) * (size_t)na);
    bestB = (int*)p3n_alloc(sizeof(int) * (size_t)nb);
    bestBD = (int*)p3n_alloc(sizeof(int) * (size_t)nb);
    if (!bestA || !bestAD || !secondA || !bestB || !bestBD) { free(bestA); free(bestAD); free(secondA); free(bestB); free(bestBD); return 0; }
    for (i = 0; i < na; i++) { bestA[i] = -1; bestAD[i] = 1000000; secondA[i] = 1000000; }
    for (j = 0; j < nb; j++) { bestB[j] = -1; bestBD[j] = 1000000; }
    cand = (P3NMRes*)p3n_alloc(sizeof(P3NMRes) * (size_t)cap);
    if (!cand) { free(bestA); free(bestAD); free(secondA); free(bestB); free(bestBD); return 0; }
    for (i = 0; i < na; i++) {
        const P3NFeature* fa_i = &fa[i];
        for (j = 0; j < nb; j++) {
            int lim = secondA[i];
            int dist = p3n_feat_dist(fa_i, &fb[j], lim, mode);
            if (dist >= lim) continue;
            if (dist < bestAD[i]) {
                secondA[i] = bestAD[i];
                bestAD[i] = dist; bestA[i] = j;
            } else if (dist < secondA[i]) secondA[i] = dist;
            if (dist < bestBD[j]) { bestBD[j] = dist; bestB[j] = i; }
        }
    }
    for (i = 0; i < na; i++) {
        int jb = bestA[i];
        int d1 = bestAD[i];
        int d2 = secondA[i];
        if (jb < 0) continue;
        if (bestB[jb] != i) continue;
        if (d1 > 45000) continue;
        if (d2 < 1000000 && d1 > (double)d2 * p3n_ratio()) continue;
        if (nc >= cap) {
            cap *= 2;
            cand = (P3NMRes*)realloc(cand, sizeof(P3NMRes) * (size_t)cap);
            if (!cand) break;
        }
        cand[nc].a = i; cand[nc].b = jb; cand[nc].dist = d1; nc++;
    }
    if (nc > 1) qsort(cand, (size_t)nc, sizeof(P3NMRes), p3n_mres_cmp);
    for (k = 0; k < nc && outn < maxOut; k++) {
        outA[outn] = cand[k].a; outB[outn] = cand[k].b; outn++;
    }
    free(cand); free(bestA); free(bestAD); free(secondA); free(bestB); free(bestBD);
    return outn;
}

/* 线性方程求解（部分主元高斯消元），A n*n 行主序，b n，结果写回 x */
static int p3n_solve_linear(double* A, double* b, int n, double* x) {
    int i, j, k;
    for (i = 0; i < n; i++) {
        int piv = i;
        double mx = fabs(A[i * n + i]);
        for (k = i + 1; k < n; k++) {
            double v = fabs(A[k * n + i]);
            if (v > mx) { mx = v; piv = k; }
        }
        if (mx < 1e-14) return 0;
        if (piv != i) {
            double t;
            for (j = 0; j < n; j++) { t = A[i * n + j]; A[i * n + j] = A[piv * n + j]; A[piv * n + j] = t; }
            t = b[i]; b[i] = b[piv]; b[piv] = t;
        }
        for (k = i + 1; k < n; k++) {
            double f = A[k * n + i] / A[i * n + i];
            if (f == 0) continue;
            for (j = i; j < n; j++) A[k * n + j] -= f * A[i * n + j];
            b[k] -= f * b[i];
        }
    }
    for (i = n - 1; i >= 0; i--) {
        double s = b[i];
        for (j = i + 1; j < n; j++) s -= A[i * n + j] * x[j];
        x[i] = s / A[i * n + i];
    }
    for (i = 0; i < n; i++) if (x[i] != x[i]) return 0;
    return 1;
}
/* 对称正定 Cholesky 求解：成功返回 1，A 被破坏（上三角 L^T 等），b 被破坏 */
static int p3n_chol_solve(double* A, double* b, int n, double* x) {
    int i, j, k;
    for (i = 0; i < n; i++) {
        for (j = 0; j <= i; j++) {
            double s = A[i * n + j];
            for (k = 0; k < j; k++) s -= A[i * n + k] * A[j * n + k];
            if (i == j) {
                if (!(s > 1e-18)) return 0;
                A[i * n + i] = sqrt(s);
            } else {
                A[i * n + j] = s / A[j * n + j];
            }
        }
    }
    for (i = 0; i < n; i++) {
        double s = b[i];
        for (k = 0; k < i; k++) s -= A[i * n + k] * x[k];
        x[i] = s / A[i * n + i];
    }
    for (i = n - 1; i >= 0; i--) {
        double s = x[i];
        for (k = i + 1; k < n; k++) s -= A[k * n + i] * x[k];
        x[i] = s / A[i * n + i];
    }
    for (i = 0; i < n; i++) if (x[i] != x[i]) return 0;
    return 1;
}

/* 归一化坐标（Hartley）：计算 T（3x3 行主序）与变换后的坐标 */
static void p3n_norm_points(const double* x, const double* y, int n, double T[9], double* nx, double* ny) {
    double mx = 0, my = 0, mean = 0, s;
    int i;
    for (i = 0; i < n; i++) { mx += x[i]; my += y[i]; }
    mx /= n; my /= n;
    for (i = 0; i < n; i++) mean += sqrt((x[i] - mx) * (x[i] - mx) + (y[i] - my) * (y[i] - my));
    mean /= n;
    s = mean > 1e-9 ? sqrt(2.0) / mean : 1.0;
    T[0] = s; T[1] = 0; T[2] = -s * mx;
    T[3] = 0; T[4] = s; T[5] = -s * my;
    T[6] = 0; T[7] = 0; T[8] = 1;
    for (i = 0; i < n; i++) {
        nx[i] = s * (x[i] - mx);
        ny[i] = s * (y[i] - my);
    }
}
/* 八点法：输入已归一化坐标的索引集合，输出像素坐标 F（Tb^T * Fn * Ta） */
static int p3n_f_eight_point(const double* nxa, const double* nya, const double* nxb, const double* nyb,
                             const int* idx, int m, const double Ta[9], const double Tb[9], double Fpix[9]) {
    double ATA[81];
    double F[9], fv[9];
    double TbT[9] = { Tb[0], Tb[3], Tb[6], Tb[1], Tb[4], Tb[7], Tb[2], Tb[5], Tb[8] };
    int i, j, k;
    if (m < 8) return 0;
    memset(ATA, 0, sizeof(ATA));
    for (i = 0; i < m; i++) {
        int id = idx[i];
        double xa = nxa[id], ya = nya[id], xb = nxb[id], yb = nyb[id];
        double r[9];
        r[0] = xb * xa; r[1] = xb * ya; r[2] = xb;
        r[3] = yb * xa; r[4] = yb * ya; r[5] = yb;
        r[6] = xa;      r[7] = ya;      r[8] = 1.0;
        for (j = 0; j < 9; j++) for (k = j; k < 9; k++) ATA[j * 9 + k] += r[j] * r[k];
    }
    for (j = 0; j < 9; j++) for (k = 0; k < j; k++) ATA[j * 9 + k] = ATA[k * 9 + j];
    if (!p3n_sym_smallest_vec(ATA, 9, fv)) return 0;
    for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) F[j * 3 + k] = fv[j * 3 + k];
    /* 强迫秩 2：SVD 第三奇异值置零 */
    {
        double T1[9], T2[9];
        double U[9], S[3], V[9];
        p3n_svd3(F, U, S, V);
        S[2] = 0.0;
        {
            double Vs[9];
            for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) Vs[j * 3 + k] = (j == k) ? S[j] : 0.0;
            /* V^T 行主序：VT[j*3+k] = V[k*3+j] */
            {
                double VT[9];
                for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) VT[j * 3 + k] = V[k * 3 + j];
                m3_mul(U, Vs, T1);
                m3_mul(T1, VT, F);
            }
        }
    }
    /* Fpix = Tb^T * F * Ta */
    {
        double T1[9];
        m3_mul(TbT, F, T1);
        m3_mul(T1, Ta, Fpix);
    }
    return 1;
}
static double p3n_sampson2(const double F[9], double xa, double ya, double xb, double yb) {
    double xah[3] = { xa, ya, 1.0 }, xbh[3] = { xb, yb, 1.0 };
    double Fx[3], Ftx[3];
    double num, den;
    m3_mulv(F, xah, Fx);
    m3_mulvt(F, xbh, Ftx);
    num = xb * Fx[0] + yb * Fx[1] + Fx[2];
    den = Fx[0] * Fx[0] + Fx[1] * Fx[1] + Ftx[0] * Ftx[0] + Ftx[1] * Ftx[1];
    if (den < 1e-18) return 1e9;
    return (num * num) / den;   /* 平方像素误差 */
}

/* 基础矩阵 RANSAC：返回最佳内点数，Fout 像素坐标，inl 输出内点索引 */
static int p3n_ransac_F(const double* xa, const double* ya, const double* xb, const double* yb, int n,
                        double Fout[9], int* inl, int* out_ninl) {
    double Ta[9], Tb[9];
    double* nxa, *nya, *nxb, *nyb;
    double bestF[9];
    int* bestMask;
    int bestCount = 0, it, i;
    int maxIter = n > 220 ? 220 : 360;
    int minIter = 60;
    uint32_t seed = 0x1234567u ^ (uint32_t)n;
    double th2 = 3.5 * 3.5;
    *out_ninl = 0;
    if (n < 16) return 0;
    nxa = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nya = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nxb = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nyb = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    bestMask = (int*)p3n_alloc(sizeof(int) * (size_t)n);
    if (!nxa || !nya || !nxb || !nyb || !bestMask) { free(nxa); free(nya); free(nxb); free(nyb); free(bestMask); return 0; }
    p3n_norm_points(xa, ya, n, Ta, nxa, nya);
    p3n_norm_points(xb, yb, n, Tb, nxb, nyb);
    for (it = 0; it < maxIter; it++) {
        int idx[8];
        int chosen[8], c, tries;
        double F[9];
        int cnt = 0;
        for (c = 0; c < 8; c++) {
            int id, dup;
            for (tries = 0; tries < 30; tries++) {
                seed = seed * 1664525u + 1013904223u;
                id = (int)((seed >> 8) % (uint32_t)n);
                dup = 0;
                for (i = 0; i < c; i++) if (chosen[i] == id) { dup = 1; break; }
                if (!dup) break;
            }
            if (tries >= 30) { c = -1; break; }
            chosen[c] = id; idx[c] = id;
        }
        if (c < 0) continue;
        if (!p3n_f_eight_point(nxa, nya, nxb, nyb, idx, 8, Ta, Tb, F)) continue;
        for (i = 0; i < n; i++) {
            double e = p3n_sampson2(F, xa[i], ya[i], xb[i], yb[i]);
            if (e < th2) cnt++;
        }
        if (cnt > bestCount) {
            bestCount = cnt;
            memcpy(bestF, F, sizeof(bestF));
            if (it >= minIter && bestCount > (int)(0.65 * n)) maxIter = it + 20;
        }
    }
    if (bestCount < 12) { free(nxa); free(nya); free(nxb); free(nyb); free(bestMask); return 0; }
    /* 用全部内点重估计（两轮） */
    for (it = 0; it < 2; it++) {
        int* ids = (int*)p3n_alloc(sizeof(int) * (size_t)bestCount);
        int m = 0;
        double F2[9];
        if (!ids) break;
        for (i = 0; i < n; i++) if (p3n_sampson2(bestF, xa[i], ya[i], xb[i], yb[i]) < th2) ids[m++] = i;
        if (m >= 8) {
            if (p3n_f_eight_point(nxa, nya, nxb, nyb, ids, m, Ta, Tb, F2)) {
                int c2 = 0;
                for (i = 0; i < n; i++) if (p3n_sampson2(F2, xa[i], ya[i], xb[i], yb[i]) < th2) c2++;
                if (c2 >= bestCount - 1) { memcpy(bestF, F2, sizeof(bestF)); bestCount = c2; }
            }
        }
        free(ids);
    }
    /* 输出最终内点 */
    {
        int m = 0;
        for (i = 0; i < n; i++) {
            if (p3n_sampson2(bestF, xa[i], ya[i], xb[i], yb[i]) < th2) inl[m++] = i;
        }
        memcpy(Fout, bestF, sizeof(bestF));
        *out_ninl = m;
    }
    free(nxa); free(nya); free(nxb); free(nyb); free(bestMask);
    return *out_ninl;
}

/* 归一化坐标两点三角化（用于本质矩阵配置选择）：P_a=[I|0], P_b=[R|t] */
static void p3n_acc4(double A[16], const double r[4]) {
    int j, k;
    for (j = 0; j < 4; j++) for (k = j; k < 4; k++) A[j * 4 + k] += r[j] * r[k];
}
static int p3n_tri_norm_pair(const double* R, const double* t, double xa, double ya, double xb, double yb, double X[3]) {
    double A[16];
    double P1[3][4] = { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } };
    double P2[3][4];
    double r[4], sol[4];
    int j, k;
    memset(A, 0, sizeof(A));
    P2[0][0] = R[0]; P2[0][1] = R[1]; P2[0][2] = R[2]; P2[0][3] = t[0];
    P2[1][0] = R[3]; P2[1][1] = R[4]; P2[1][2] = R[5]; P2[1][3] = t[1];
    P2[2][0] = R[6]; P2[2][1] = R[7]; P2[2][2] = R[8]; P2[2][3] = t[2];
    for (j = 0; j < 4; j++) r[j] = xa * P1[2][j] - P1[0][j];
    p3n_acc4(A, r);
    for (j = 0; j < 4; j++) r[j] = ya * P1[2][j] - P1[1][j];
    p3n_acc4(A, r);
    for (j = 0; j < 4; j++) r[j] = xb * P2[2][j] - P2[0][j];
    p3n_acc4(A, r);
    for (j = 0; j < 4; j++) r[j] = yb * P2[2][j] - P2[1][j];
    p3n_acc4(A, r);
    for (j = 0; j < 4; j++) for (k = 0; k < j; k++) A[j * 4 + k] = A[k * 4 + j];
    if (!p3n_sym_smallest_vec(A, 4, sol)) return 0;
    if (fabs(sol[3]) < 1e-12) return 0;
    X[0] = sol[0] / sol[3]; X[1] = sol[1] / sol[3]; X[2] = sol[2] / sol[3];
    return 1;
}

#define P3N_MAX_FHYP 12
/* 多点基础矩阵假设：保留若干互不相同的候选模型并按采样内点数排序，
   供调用方用本质矩阵正深度（cheirality）挑选真正模型，避免重复纹理产生的伪模型占优 */
static int p3n_ransac_F_top(const double* xa, const double* ya, const double* xb, const double* yb, int n,
                            double Fs[P3N_MAX_FHYP][9], int* counts, int maxHyp) {
    double Ta[9], Tb[9];
    double* nxa; double* nya; double* nxb; double* nyb;
    double hypF[P3N_MAX_FHYP][9];
    int hypC[P3N_MAX_FHYP];
    int nh = 0, it, i, j, k;
    uint32_t seed = 0x9e3779b9u ^ (uint32_t)(n * 131 + 7);
    double th2 = 3.0 * 3.0;
    int maxIter = n > 250 ? 800 : 1000;
    int* ids;
    if (n < 16 || maxHyp < 1) return 0;
    if (maxHyp > P3N_MAX_FHYP) maxHyp = P3N_MAX_FHYP;
    nxa = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nya = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nxb = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    nyb = (double*)p3n_alloc(sizeof(double) * (size_t)n);
    ids = (int*)p3n_alloc(sizeof(int) * (size_t)n);
    if (!nxa || !nya || !nxb || !nyb || !ids) { free(nxa); free(nya); free(nxb); free(nyb); free(ids); return 0; }
    p3n_norm_points(xa, ya, n, Ta, nxa, nya);
    p3n_norm_points(xb, yb, n, Tb, nxb, nyb);
    for (it = 0; it < maxIter; it++) {
        int chosen[8], c, tries;
        int pool = n;
        double F[9], fnorm = 0, Fn[9];
        int cnt = 0, dup = -1, worst = -1;
        /* 前 2 轮用确定性前缀样本（top8 / top16 间隔）尝试最小二乘基础矩阵，其余均匀采样 */
        if ((it & 3) == 0 && n > 64) {
            int frac = it / maxIter;
            pool = 40 + (n - 40) * frac;
        }
        for (c = 0; c < 8; c++) {
            int id;
            if (it == 0) { id = c; }
            else if (it == 1) { id = c * 2; if (id >= n) id = n - 1 - c; }
            else {
                for (tries = 0; tries < 30; tries++) {
                    seed = seed * 1664525u + 1013904223u;
                    id = (int)((seed >> 8) % (uint32_t)pool);
                    int q, d2 = 0;
                    for (q = 0; q < c; q++) if (chosen[q] == id) { d2 = 1; break; }
                    if (!d2) break;
                }
                if (tries >= 30) { c = -1; break; }
            }
            chosen[c] = id;
        }
        if (c < 0) continue;
        if (!p3n_f_eight_point(nxa, nya, nxb, nyb, chosen, 8, Ta, Tb, F)) continue;
        for (i = 0; i < 9; i++) fnorm += F[i] * F[i];
        if (fnorm < 1e-20) continue;
        fnorm = sqrt(fnorm);
        for (i = 0; i < 9; i++) Fn[i] = F[i] / fnorm;
        for (i = 0; i < n; i++) {
            if (p3n_sampson2(F, xa[i], ya[i], xb[i], yb[i]) < th2) cnt++;
        }
        if (cnt < 12) continue;
        for (i = 0; i < nh; i++) {
            double d = 0;
            for (k = 0; k < 9; k++) d += Fn[k] * hypF[i][k];
            if (fabs(d) > 0.86) { dup = i; break; }
        }
        if (dup >= 0) {
            if (cnt > hypC[dup]) { memcpy(hypF[dup], Fn, sizeof(Fn)); hypC[dup] = cnt; }
            continue;
        }
        if (nh < maxHyp) {
            memcpy(hypF[nh], Fn, sizeof(Fn));
            hypC[nh] = cnt;
            nh++;
        } else {
            worst = 0;
            for (i = 1; i < nh; i++) if (hypC[i] < hypC[worst]) worst = i;
            if (cnt > hypC[worst]) { memcpy(hypF[worst], Fn, sizeof(Fn)); hypC[worst] = cnt; }
        }
    }
    /* 每个候选用其全部内点做最小二乘精化（两轮） */
    for (i = 0; i < nh; i++) {
        double Fcur[9];
        int cnt;
        memcpy(Fcur, hypF[i], sizeof(Fcur));
        cnt = hypC[i];
        for (it = 0; it < 2; it++) {
            int m = 0;
            double F2[9];
            for (j = 0; j < n; j++) {
                if (p3n_sampson2(Fcur, xa[j], ya[j], xb[j], yb[j]) < th2) ids[m++] = j;
            }
            if (m < 8) break;
            if (!p3n_f_eight_point(nxa, nya, nxb, nyb, ids, m, Ta, Tb, F2)) break;
            {
                int c2 = 0;
                for (j = 0; j < n; j++) if (p3n_sampson2(F2, xa[j], ya[j], xb[j], yb[j]) < th2) c2++;
                if (c2 >= cnt - 2) { memcpy(Fcur, F2, sizeof(Fcur)); cnt = c2; }
                else break;
            }
        }
        memcpy(Fs[i], Fcur, sizeof(Fcur));
        counts[i] = cnt;
    }
    /* 按内点数降序排序 */
    for (i = 0; i < nh; i++) for (j = i + 1; j < nh; j++) {
        if (counts[j] > counts[i]) {
            int tc = counts[i]; double tf[9];
            counts[i] = counts[j]; counts[j] = tc;
            memcpy(tf, Fs[i], sizeof(tf)); memcpy(Fs[i], Fs[j], sizeof(Fs[i])); memcpy(Fs[j], tf, sizeof(tf));
        }
    }
    free(nxa); free(nya); free(nxb); free(nyb); free(ids);
    return nh;
}

/* 本质矩阵分解：由像素 F 与两相机各自内参得到 R,t（a 相机 → b 相机：Xc_b = R Xc_a + t） */
static int p3n_essential_pose(const double F[9], double f1, double cx1, double cy1,
                              double f2, double cx2, double cy2,
                              const double* xa, const double* ya, const double* xb, const double* yb, int n,
                              double Rout[9], double tout[3]) {
    double K1[9] = { f1, 0, cx1, 0, f1, cy1, 0, 0, 1 };
    double K2T[9] = { f2, 0, 0, 0, f2, 0, cx2, cy2, 1 };
    double E[9], U[9], S[3], V[9], W[9], WT[9], Vt[9], R1[9], R2[9], t1[3], tmp[9];
    int i, j, k, best = -1, bestCount = -1;
    m3_mul(K2T, (double*)F, tmp);
    m3_mul(tmp, K1, E);
    p3n_svd3(E, U, S, V);
    /* 强制 U/V 行列式为正 */
    if (m3_det(U) < 0) for (i = 0; i < 3; i++) U[i * 3 + 2] = -U[i * 3 + 2];
    if (m3_det(V) < 0) for (i = 0; i < 3; i++) V[i * 3 + 2] = -V[i * 3 + 2];
    W[0] = 0; W[1] = -1; W[2] = 0;
    W[3] = 1; W[4] = 0; W[5] = 0;
    W[6] = 0; W[7] = 0; W[8] = 1;
    memcpy(WT, W, sizeof(W));
    WT[1] = 1; WT[3] = -1;
    for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) Vt[i * 3 + j] = V[j * 3 + i];
    m3_mul(U, W, tmp); m3_mul(tmp, Vt, R1);
    m3_mul(U, WT, tmp); m3_mul(tmp, Vt, R2);
    for (i = 0; i < 3; i++) t1[i] = U[i * 3 + 2];
    {
        double Rs[2][9]; double ts[2][3];
        memcpy(Rs[0], R1, sizeof(R1)); memcpy(Rs[1], R2, sizeof(R2));
        memcpy(ts[0], t1, sizeof(t1));
        for (i = 0; i < 3; i++) ts[1][i] = -t1[i];
        for (k = 0; k < 4; k++) {
            const double* R = Rs[k / 2];
            const double* t = ts[k % 2];
            int cnt = 0;
            double invf1 = 1.0 / f1, invf2 = 1.0 / f2;
            for (i = 0; i < n; i++) {
                double na_x = (xa[i] - cx1) * invf1, na_y = (ya[i] - cy1) * invf1;
                double nb_x = (xb[i] - cx2) * invf2, nb_y = (yb[i] - cy2) * invf2;
                double X[3], Xb[3];
                if (!p3n_tri_norm_pair(R, t, na_x, na_y, nb_x, nb_y, X)) continue;
                if (X[2] <= 1e-9) continue;
                m3_mulv(R, X, Xb);
                Xb[0] += t[0]; Xb[1] += t[1]; Xb[2] += t[2];
                if (Xb[2] <= 1e-9) continue;
                /* 重投影误差检查 */
                {
                    double pa = f1 * X[0] / X[2] + cx1 - xa[i], pb0 = f1 * X[1] / X[2] + cy1 - ya[i];
                    double pbx = f2 * Xb[0] / Xb[2] + cx2 - xb[i], pby = f2 * Xb[1] / Xb[2] + cy2 - yb[i];
                    if (pa * pa + pb0 * pb0 > 36.0 || pbx * pbx + pby * pby > 36.0) continue;
                }
                cnt++;
            }
            if (cnt > bestCount) { bestCount = cnt; best = k; }
        }
        if (best < 0) return 0;
        memcpy(Rout, Rs[best / 2], sizeof(Rs[0]));
        memcpy(tout, ts[best % 2], sizeof(ts[0]));
        /* 归一化 t */
        {
            double tn = sqrt(tout[0] * tout[0] + tout[1] * tout[1] + tout[2] * tout[2]);
            if (tn < 1e-12) return 0;
            tout[0] /= tn; tout[1] /= tn; tout[2] /= tn;
        }
    }
    return bestCount;
}

/* 多视三角化：obs 为相机索引/关键点索引数组，imgs 已含位姿与工作分辨率。输出 X、最大重投影误差、最大视差角 */

/* =====================================================================
 * 图像结构 / 三维点 / 三角化 / PnP / 光束法平差
 * ===================================================================== */
typedef struct P3NImage {
    char path[1024];
    int w, h;
    unsigned char* rgb;       /* 工作分辨率 RGB */
    unsigned char* gray;      /* 工作分辨率灰度 */
    P3NFeature* feat;
    int nfeat;
    double fx, fy, cx, cy;    /* 工作分辨率内参 */
    int registered;
    double R[9], t[3];        /* Xc = R Xw + t */
    double C[3];              /* 相机中心 */
    /* 稠密阶段降采样图 */
    int dw, dh;
    unsigned char* drgb;
    unsigned char* dgray;
    double dfx, dfy, dcx, dcy;
    int dense_used;
} P3NImage;

typedef struct P3NPoint {
    double X[3];
    double col[3];            /* 0..255 */
    int n;
    int img[16];
    int kp[16];
    int alive;
} P3NPoint;

typedef struct P3NC2D3D { double X[3]; double u, v; } P3NC2D3D;

static int p3n_triangulate_views(P3NImage* imgs, const int* oi, const int* okp, int n,
                                 double X[3], double* outErr, double* outParDeg) {
    double A[16];
    double P[3][4], sol[4];
    double maxErr = 0, maxAngle = 0;
    int a, i, j, k;
    memset(A, 0, sizeof(A));
    if (n < 2) return 0;
    for (a = 0; a < n; a++) {
        P3NImage* im = &imgs[oi[a]];
        double r[4];
        const double* R = im->R;
        const double* t = im->t;
        for (j = 0; j < 3; j++) {
            P[0][j] = im->fx * R[0 * 3 + j] + im->cx * R[2 * 3 + j];
            P[1][j] = im->fy * R[1 * 3 + j] + im->cy * R[2 * 3 + j];
            P[2][j] = R[2 * 3 + j];
        }
        P[0][3] = im->fx * t[0] + im->cx * t[2];
        P[1][3] = im->fy * t[1] + im->cy * t[2];
        P[2][3] = t[2];
        {
            double u = im->feat[okp[a]].x, v = im->feat[okp[a]].y;
            for (j = 0; j < 4; j++) r[j] = u * P[2][j] - P[0][j];
            p3n_acc4(A, r);
            for (j = 0; j < 4; j++) r[j] = v * P[2][j] - P[1][j];
            p3n_acc4(A, r);
        }
    }
    for (j = 0; j < 4; j++) for (k = 0; k < j; k++) A[j * 4 + k] = A[k * 4 + j];
    if (!p3n_sym_smallest_vec(A, 4, sol)) return 0;
    if (fabs(sol[3]) < 1e-12) return 0;
    X[0] = sol[0] / sol[3]; X[1] = sol[1] / sol[3]; X[2] = sol[2] / sol[3];
    if (!(X[0] == X[0]) || !(X[1] == X[1]) || !(X[2] == X[2])) return 0;
    if (fabs(X[0]) > 1e5 || fabs(X[1]) > 1e5 || fabs(X[2]) > 1e5) return 0;
    /* 重投影误差 + 正深度 */
    for (a = 0; a < n; a++) {
        P3NImage* im = &imgs[oi[a]];
        double xc[3], u, v, du, dv, e;
        xc[0] = X[0]; xc[1] = X[1]; xc[2] = X[2];
        {
            double tmp[3];
            m3_mulv(im->R, X, tmp);
            xc[0] = tmp[0] + im->t[0]; xc[1] = tmp[1] + im->t[1]; xc[2] = tmp[2] + im->t[2];
        }
        if (xc[2] <= 1e-6) return 0;
        u = im->fx * xc[0] / xc[2] + im->cx;
        v = im->fy * xc[1] / xc[2] + im->cy;
        du = u - im->feat[okp[a]].x;
        dv = v - im->feat[okp[a]].y;
        e = sqrt(du * du + dv * dv);
        if (e > maxErr) maxErr = e;
    }
    /* 视差角：相机中心到点射线之间最大夹角 */
    for (i = 0; i < n; i++) {
        P3NImage* im1 = &imgs[oi[i]];
        double c1[3], r1[3], n1;
        c1[0] = -(im1->R[0] * im1->t[0] + im1->R[3] * im1->t[1] + im1->R[6] * im1->t[2]);
        c1[1] = -(im1->R[1] * im1->t[0] + im1->R[4] * im1->t[1] + im1->R[7] * im1->t[2]);
        c1[2] = -(im1->R[2] * im1->t[0] + im1->R[5] * im1->t[1] + im1->R[8] * im1->t[2]);
        r1[0] = X[0] - c1[0]; r1[1] = X[1] - c1[1]; r1[2] = X[2] - c1[2];
        n1 = sqrt(r1[0] * r1[0] + r1[1] * r1[1] + r1[2] * r1[2]);
        if (n1 < 1e-9) continue;
        for (j = i + 1; j < n; j++) {
            P3NImage* im2 = &imgs[oi[j]];
            double c2[3], r2[3], n2, cs, ang;
            c2[0] = -(im2->R[0] * im2->t[0] + im2->R[3] * im2->t[1] + im2->R[6] * im2->t[2]);
            c2[1] = -(im2->R[1] * im2->t[0] + im2->R[4] * im2->t[1] + im2->R[7] * im2->t[2]);
            c2[2] = -(im2->R[2] * im2->t[0] + im2->R[5] * im2->t[1] + im2->R[8] * im2->t[2]);
            r2[0] = X[0] - c2[0]; r2[1] = X[1] - c2[1]; r2[2] = X[2] - c2[2];
            n2 = sqrt(r2[0] * r2[0] + r2[1] * r2[1] + r2[2] * r2[2]);
            if (n2 < 1e-9) continue;
            cs = p3n_clampd((r1[0] * r2[0] + r1[1] * r2[1] + r1[2] * r2[2]) / (n1 * n2), -1.0, 1.0);
            ang = acos(cs) * 180.0 / M_PI;
            if (ang > maxAngle) maxAngle = ang;
        }
    }
    if (outErr) *outErr = maxErr;
    if (outParDeg) *outParDeg = maxAngle;
    return 1;
}

static double p3n_reproj_err2(const P3NImage* im, const double* R, const double* t, const double X[3], double u, double v);
/* 多视轨迹鲁棒三角化：对 >=3 观测尝试所有两两组合，取重投影内点最多解，再对内点精化；
 * 过滤因弱配对引入的错误轨迹观测。keep 输出每个观测是否保留，outN 为保留观测数。 */
static int p3n_tri_track(P3NImage* imgs, const int* oi, const int* okp, int on, double X[3],
                         int* keep, double* outErr, double* outPar, int* outN) {
    int a, b, q;
    double err = 0, par = 0;
    *outN = 0;
    if (on < 2) return 0;
    for (q = 0; q < on; q++) keep[q] = 0;
    if (getenv("P3N_LEGACYTRI")) {
        if (!p3n_triangulate_views(imgs, oi, okp, on, X, &err, &par)) return 0;
        for (q = 0; q < on; q++) keep[q] = 1;
        *outN = on;
        if (outErr) *outErr = err;
        if (outPar) *outPar = par;
        return 1;
    }
    if (on == 2) {
        if (!p3n_triangulate_views(imgs, oi, okp, 2, X, &err, &par)) return 0;
        keep[0] = keep[1] = 1; *outN = 2;
        if (outErr) *outErr = err;
        if (outPar) *outPar = par;
        return 1;
    }
    {
        int bestCnt = -1, bestA = -1, bestB = -1;
        double bestX[3] = { 0, 0, 0 };
        for (a = 0; a < on; a++) for (b = a + 1; b < on; b++) {
            int oi2[2], okp2[2], cnt = 0;
            double Xc[3], e2, p2;
            oi2[0] = oi[a]; okp2[0] = okp[a];
            oi2[1] = oi[b]; okp2[1] = okp[b];
            if (!p3n_triangulate_views(imgs, oi2, okp2, 2, Xc, &e2, &p2)) continue;
            if (e2 > 4.0 || p2 < 0.5) continue;
            for (q = 0; q < on; q++) {
                P3NImage* im = &imgs[oi[q]];
                double zc = im->R[6] * Xc[0] + im->R[7] * Xc[1] + im->R[8] * Xc[2] + im->t[2];
                if (zc <= 1e-6) continue;
                if (p3n_reproj_err2(im, im->R, im->t, Xc, im->feat[okp[q]].x, im->feat[okp[q]].y) < 16.0) cnt++;
            }
            if (cnt > bestCnt) { bestCnt = cnt; bestA = a; bestB = b; memcpy(bestX, Xc, sizeof(bestX)); }
        }
        if (bestCnt < 2) return 0;
        {
            int oi3[16], okp3[16], on3 = 0, idx3[16];
            for (q = 0; q < on; q++) {
                P3NImage* im = &imgs[oi[q]];
                double zc = im->R[6] * bestX[0] + im->R[7] * bestX[1] + im->R[8] * bestX[2] + im->t[2];
                if (zc <= 1e-6) continue;
                if (p3n_reproj_err2(im, im->R, im->t, bestX, im->feat[okp[q]].x, im->feat[okp[q]].y) < 16.0) {
                    if (on3 < 16) { oi3[on3] = oi[q]; okp3[on3] = okp[q]; idx3[on3] = q; on3++; }
                }
            }
            if (on3 < 2) return 0;
            if (!p3n_triangulate_views(imgs, oi3, okp3, on3, X, &err, &par)) return 0;
            if (err > 6.0) return 0;
            for (q = 0; q < on3; q++) keep[idx3[q]] = 1;
            *outN = on3;
            if (outErr) *outErr = err;
            if (outPar) *outPar = par;
            (void)bestA; (void)bestB;
            return 1;
        }
    }
}

/* DLT 6 点以上 PnP（归一化图像坐标 + 3D 归一化），输出 Xc = R Xw + t */
static int p3n_pnp_dlt(const P3NC2D3D* cs, int n, double f, double cx, double cy, double R[9], double t[3]) {
    double ATA[144], pv[12], p2[12];
    double mu[3] = { 0, 0, 0 }, mean = 0, s;
    int i, j, k;
    if (n < 6) return 0;
    for (i = 0; i < n; i++) { mu[0] += cs[i].X[0]; mu[1] += cs[i].X[1]; mu[2] += cs[i].X[2]; }
    mu[0] /= n; mu[1] /= n; mu[2] /= n;
    for (i = 0; i < n; i++) {
        double dx = cs[i].X[0] - mu[0], dy = cs[i].X[1] - mu[1], dz = cs[i].X[2] - mu[2];
        mean += sqrt(dx * dx + dy * dy + dz * dz);
    }
    mean /= n;
    if (mean < 1e-9) return 0;
    s = sqrt(3.0) / mean;
    memset(ATA, 0, sizeof(ATA));
    for (i = 0; i < n; i++) {
        double Xn[4], nx, ny, r[12];
        Xn[0] = s * (cs[i].X[0] - mu[0]);
        Xn[1] = s * (cs[i].X[1] - mu[1]);
        Xn[2] = s * (cs[i].X[2] - mu[2]);
        Xn[3] = 1.0;
        nx = (cs[i].u - cx) / f;
        ny = (cs[i].v - cy) / f;
        /* row1: [Xn, 0, -nx*Xn] */
        for (j = 0; j < 4; j++) r[j] = Xn[j];
        for (j = 0; j < 4; j++) r[4 + j] = 0;
        for (j = 0; j < 4; j++) r[8 + j] = -nx * Xn[j];
        for (j = 0; j < 12; j++) for (k = j; k < 12; k++) ATA[j * 12 + k] += r[j] * r[k];
        for (j = 0; j < 4; j++) r[j] = 0;
        for (j = 0; j < 4; j++) r[4 + j] = Xn[j];
        for (j = 0; j < 4; j++) r[8 + j] = -ny * Xn[j];
        for (j = 0; j < 12; j++) for (k = j; k < 12; k++) ATA[j * 12 + k] += r[j] * r[k];
    }
    for (j = 0; j < 12; j++) for (k = 0; k < j; k++) ATA[j * 12 + k] = ATA[k * 12 + j];
    if (!p3n_sym_smallest_vec(ATA, 12, pv)) return 0;
    /* P = P' * N, N: X' = s*X - s*mu */
    for (k = 0; k < 12; k++) p2[k] = pv[k];
    {
        double N[16];
        double P[3][4], M[9], U[9], S[3], V[9], R0[9], lam = 0;
        int rr, cc2;
        memset(N, 0, sizeof(N));
        N[0] = s; N[1] = 0; N[2] = 0; N[3] = -s * mu[0];
        N[4] = 0; N[5] = s; N[6] = 0; N[7] = -s * mu[1];
        N[8] = 0; N[9] = 0; N[10] = s; N[11] = -s * mu[2];
        N[12] = 0; N[13] = 0; N[14] = 0; N[15] = 1;
        for (rr = 0; rr < 3; rr++) for (cc2 = 0; cc2 < 4; cc2++) {
            double sum = 0;
            for (k = 0; k < 4; k++) sum += p2[rr * 4 + k] * N[k * 4 + cc2];
            P[rr][cc2] = sum;
        }
        for (rr = 0; rr < 3; rr++) for (cc2 = 0; cc2 < 3; cc2++) M[rr * 3 + cc2] = P[rr][cc2];
        p3n_svd3(M, U, S, V);
        {
            double VT[9];
            for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) VT[j * 3 + k] = V[k * 3 + j];
            m3_mul(U, VT, R0);
        }
        if (m3_det(R0) < 0) { for (rr = 0; rr < 9; rr++) R0[rr] = -R0[rr]; }
        for (rr = 0; rr < 9; rr++) lam += M[rr] * R0[rr];
        lam /= 3.0;
        if (fabs(lam) < 1e-12) return 0;
        memcpy(R, R0, sizeof(R0));
        for (rr = 0; rr < 3; rr++) t[rr] = P[rr][3] / lam;
    }
    return 1;
}

static double p3n_pose_cost(const P3NC2D3D* cs, int n, double f, double cx, double cy, const double* R, const double* t) {
    double cost = 0;
    const double delta = 2.0;
    int i;
    for (i = 0; i < n; i++) {
        double xc[3];
        m3_mulv(R, cs[i].X, xc);
        xc[0] += t[0]; xc[1] += t[1]; xc[2] += t[2];
        if (xc[2] <= 1e-4) { cost += delta * delta * 4; continue; }
        {
            double du = f * xc[0] / xc[2] + cx - cs[i].u;
            double dv = f * xc[1] / xc[2] + cy - cs[i].v;
            double r = sqrt(du * du + dv * dv);
            cost += (r <= delta) ? 0.5 * r * r : delta * (r - 0.5 * delta);
        }
    }
    return cost;
}

static void p3n_pose_refine_lm(P3NC2D3D* cs, int n, double f, double cx, double cy, double R[9], double t[3], int iters) {
    double lambda = 1e-2;
    int it, i, j, k;
    for (it = 0; it < iters; it++) {
        double A[36], b[6], A2[36], dx[6];
        double Rold[9], told[3], Rnew[9], tnew[3], c0, c1, w[3];
        memset(A, 0, sizeof(A));
        memset(b, 0, sizeof(b));
        for (i = 0; i < n; i++) {
            double Xc[3], Xr[3], D[2][3], Jc[2][6], r[2], x, y, z, invz, rr, wt, xr, yr, zr;
            m3_mulv(R, cs[i].X, Xr);
            Xc[0] = Xr[0] + t[0]; Xc[1] = Xr[1] + t[1]; Xc[2] = Xr[2] + t[2];
            if (Xc[2] <= 1e-4) continue;
            x = Xc[0]; y = Xc[1]; z = Xc[2]; invz = 1.0 / z;
            xr = Xr[0]; yr = Xr[1]; zr = Xr[2];
            r[0] = f * x * invz + cx - cs[i].u;
            r[1] = f * y * invz + cy - cs[i].v;
            rr = sqrt(r[0] * r[0] + r[1] * r[1]);
            wt = rr <= 2.0 ? 1.0 : 2.0 / rr;
            D[0][0] = f * invz; D[0][1] = 0; D[0][2] = -f * x * invz * invz;
            D[1][0] = 0; D[1][1] = f * invz; D[1][2] = -f * y * invz * invz;
            /* R_new = exp(w) R_old, t_new = t + dt：旋转雅可比作用在 R X（不含平移）上 */
            for (k = 0; k < 3; k++) {
                double M[3][3] = { { 0, zr, -yr }, { -zr, 0, xr }, { yr, -xr, 0 } };
                double s0 = D[0][0] * M[0][k] + D[0][1] * M[1][k] + D[0][2] * M[2][k];
                double s1 = D[1][0] * M[0][k] + D[1][1] * M[1][k] + D[1][2] * M[2][k];
                Jc[0][k] = s0; Jc[1][k] = s1;
            }
            for (k = 0; k < 3; k++) { Jc[0][3 + k] = D[0][k]; Jc[1][3 + k] = D[1][k]; }
            for (j = 0; j < 6; j++) {
                double g = wt * (Jc[0][j] * r[0] + Jc[1][j] * r[1]);
                b[j] -= g;
                for (k = 0; k < 6; k++) A[j * 6 + k] += wt * (Jc[0][j] * Jc[0][k] + Jc[1][j] * Jc[1][k]);
            }
        }
        for (j = 0; j < 6; j++) A[j * 6 + j] += lambda * (A[j * 6 + j] + 1e-6);
        memcpy(A2, A, sizeof(A));
        if (!p3n_chol_solve(A2, b, 6, dx)) { lambda *= 10; continue; }
        memcpy(Rold, R, sizeof(Rold)); memcpy(told, t, sizeof(told));
        w[0] = dx[0]; w[1] = dx[1]; w[2] = dx[2];
        m3_rodrigues(w, Rnew);
        /* Rnew = exp(w) * Rold */
        {
            double Rt[9];
            memcpy(Rt, Rold, sizeof(Rt));
            m3_mul(Rnew, Rt, R);
        }
        t[0] = told[0] + dx[3]; t[1] = told[1] + dx[4]; t[2] = told[2] + dx[5];
        c0 = p3n_pose_cost(cs, n, f, cx, cy, Rold, told);
        c1 = p3n_pose_cost(cs, n, f, cx, cy, R, t);
        if (c1 < c0) { lambda *= 0.5; if (lambda < 1e-7) lambda = 1e-7; }
        else { memcpy(R, Rold, sizeof(Rold)); memcpy(t, told, sizeof(told)); lambda *= 4; if (lambda > 1e6) break; }
    }
}

static double p3n_reproj_err2(const P3NImage* im, const double* R, const double* t, const double X[3], double u, double v) {
    double xc[3];
    m3_mulv(R, X, xc);
    xc[0] += t[0]; xc[1] += t[1]; xc[2] += t[2];
    if (xc[2] <= 1e-6) return 1e9;
    {
        double du = im->fx * xc[0] / xc[2] + im->cx - u;
        double dv = im->fy * xc[1] / xc[2] + im->cy - v;
        return du * du + dv * dv;
    }
}

/* PnP：DLT 初值 + 鲁棒 LM 精化；全点尝试 + 7 点采样 RANSAC 双通道，
   对近平面/噪声对应更稳健。返回内点数（内点阈值 9px）并输出位姿。 */
static int p3n_estimate_pose(P3NC2D3D* cs, int n, P3NImage* im, double R[9], double t[3], int* outInl) {
    double bestR[9], bestT[3];
    int bestCount = 0, it, i, j;
    uint32_t seed = 0x2468ACEu ^ (uint32_t)n;
    int* mask;
    const double inl2 = 81.0;  /* 9px 内点阈值 */
    if (n < 6) return 0;
    mask = (int*)p3n_alloc(sizeof(int) * (size_t)n);
    if (!mask) return 0;
    /* 通道 1：全点/前缀子集 DLT + LM 精化（对应按可靠度排序，前缀更可靠） */
    {
        int tn;
        for (tn = 0; tn < 2; tn++) {
            int m = (tn == 0) ? n : (n < 16 ? n : 16);
            double Rc[9], tc[3];
            if (tn == 1 && m == n) continue;
            if (p3n_pnp_dlt(cs, m, im->fx, im->cx, im->cy, Rc, tc)) {
                int cnt = 0;
                p3n_pose_refine_lm(cs, m, im->fx, im->cx, im->cy, Rc, tc, 25);
                for (i = 0; i < n; i++) {
                    double xc[3], e2;
                    m3_mulv(Rc, cs[i].X, xc);
                    xc[0] += tc[0]; xc[1] += tc[1]; xc[2] += tc[2];
                    if (xc[2] <= 1e-4) continue;
                    e2 = p3n_reproj_err2(im, Rc, tc, cs[i].X, cs[i].u, cs[i].v);
                    if (e2 < inl2) cnt++;
                }
                if (p3n_dbg() & 32) fprintf(stderr, "[pnp] ch1 n=%d m=%d cnt=%d\n", n, m, cnt);
                if (cnt > bestCount) { bestCount = cnt; memcpy(bestR, Rc, sizeof(bestR)); memcpy(bestT, tc, sizeof(bestT)); }
            } else if (p3n_dbg() & 32) fprintf(stderr, "[pnp] ch1 dlt fail n=%d m=%d\n", n, m);
        }
    }
    /* 通道 2：7 点 DLT + 小规模 LM 的 PROSAC 式 RANSAC（cs 已按可靠度排序） */
    for (it = 0; it < 800; it++) {
        int chosen[8], c, tries;
        P3NC2D3D sub[8];
        double Rc[9], tc[3];
        int cnt = 0;
        int pool = n;
        if (it < 500 && n > 14) {
            int frac = it * 2 / 500;
            pool = 14 + (n - 14) * frac;
            if (pool > n) pool = n;
        }
        for (c = 0; c < 7; c++) {
            int id;
            if (it == 0) id = c;
            else if (it == 1) id = (c * 2 < n) ? c * 2 : c;
            else {
                for (tries = 0; tries < 30; tries++) {
                    seed = seed * 1664525u + 1013904223u;
                    id = (int)((seed >> 8) % (uint32_t)pool);
                    int q, dup = 0;
                    for (q = 0; q < c; q++) if (chosen[q] == id) { dup = 1; break; }
                    if (!dup) break;
                }
                if (tries >= 30) { c = -1; break; }
            }
            chosen[c] = id; sub[c] = cs[id];
        }
        if (c < 0) continue;
        if (!p3n_pnp_dlt(sub, 7, im->fx, im->cx, im->cy, Rc, tc)) continue;
        p3n_pose_refine_lm(sub, 7, im->fx, im->cx, im->cy, Rc, tc, 10);
        for (i = 0; i < n; i++) {
            double xc[3], e2;
            m3_mulv(Rc, cs[i].X, xc);
            xc[0] += tc[0]; xc[1] += tc[1]; xc[2] += tc[2];
            if (xc[2] <= 1e-4) continue;
            e2 = p3n_reproj_err2(im, Rc, tc, cs[i].X, cs[i].u, cs[i].v);
            if (e2 < inl2) cnt++;
        }
        if (cnt > bestCount) {
            bestCount = cnt;
            memcpy(bestR, Rc, sizeof(bestR)); memcpy(bestT, tc, sizeof(bestT));
            if (bestCount > (int)(0.7 * n) && it > 50) break;
        }
    }
    if (p3n_dbg() & 32) fprintf(stderr, "[pnp] n=%d bestCount=%d\n", n, bestCount);
    if (bestCount < 6) { free(mask); return 0; }
    /* 用全部内点精化两轮 */
    for (j = 0; j < 2; j++) {
        int m = 0;
        P3NC2D3D* sub;
        for (i = 0; i < n; i++) {
            double xc[3], e2;
            m3_mulv(bestR, cs[i].X, xc);
            xc[0] += bestT[0]; xc[1] += bestT[1]; xc[2] += bestT[2];
            if (xc[2] <= 1e-4) continue;
            e2 = p3n_reproj_err2(im, bestR, bestT, cs[i].X, cs[i].u, cs[i].v);
            if (e2 < inl2) mask[m++] = i;
        }
        if (m < 6) break;
        sub = (P3NC2D3D*)p3n_alloc(sizeof(P3NC2D3D) * (size_t)m);
        if (!sub) break;
        for (i = 0; i < m; i++) sub[i] = cs[mask[i]];
        p3n_pose_refine_lm(sub, m, im->fx, im->cx, im->cy, bestR, bestT, 15);
        free(sub);
    }
    {
        int cnt = 0;
        for (i = 0; i < n; i++) {
            double xc[3], e2;
            m3_mulv(bestR, cs[i].X, xc);
            xc[0] += bestT[0]; xc[1] += bestT[1]; xc[2] += bestT[2];
            if (xc[2] <= 1e-4) continue;
            e2 = p3n_reproj_err2(im, bestR, bestT, cs[i].X, cs[i].u, cs[i].v);
            if (e2 < inl2) { if (outInl) outInl[cnt] = i; cnt++; }
        }
        if (cnt < 6) { free(mask); return 0; }
        memcpy(R, bestR, sizeof(bestR)); memcpy(t, bestT, sizeof(bestT));
        free(mask);
        return cnt;
    }
}


/* ---------- 全局稀疏光束法平差（Schur 补 LM + Huber） ---------- */
typedef struct P3NObs { int cam; int pt; double u, v; } P3NObs;

static double p3n_ba_cost(const P3NImage* imgs, P3NPoint* const* lpts, const P3NObs* obs, int nobs) {
    double cost = 0, delta = 2.0;
    int i;
    for (i = 0; i < nobs; i++) {
        const P3NImage* im = &imgs[obs[i].cam];
        const P3NPoint* p = lpts[obs[i].pt];
        double xc[3], du, dv, r;
        m3_mulv(im->R, p->X, xc);
        xc[0] += im->t[0]; xc[1] += im->t[1]; xc[2] += im->t[2];
        if (xc[2] <= 1e-4) { cost += delta * delta * 4; continue; }
        du = im->fx * xc[0] / xc[2] + im->cx - obs[i].u;
        dv = im->fy * xc[1] / xc[2] + im->cy - obs[i].v;
        r = sqrt(du * du + dv * dv);
        cost += (r <= delta) ? 0.5 * r * r : delta * (r - 0.5 * delta);
    }
    return cost;
}

static void p3n_bundle_adjust(P3NImage* imgs, int nimg, P3NPoint* pts, int npts,
                              int fix1, int fix2, int iters, double* outRmse) {
    int* camFree = NULL;       /* nimg：>=0 自由相机索引，-1 固定/未注册 */
    P3NPoint** lpts = NULL;    /* 参与优化的点指针 */
    int nlp = 0;
    int* obsStart = NULL;
    P3NObs* obs = NULL;
    int nobs = 0, nfree = 0;
    double* U = NULL, * bc = NULL, * V = NULL, * bp = NULL, * W = NULL, * Y = NULL, * Vinv = NULL, * S = NULL, * rhs = NULL, * dx = NULL;
    int i, j, k, it, dim;
    int smallWins = 0;
    double lambda = 1e-3;
    if (npts <= 0 || nimg <= 0) return;
    camFree = (int*)p3n_alloc(sizeof(int) * (size_t)nimg);
    lpts = (P3NPoint**)p3n_alloc(sizeof(P3NPoint*) * (size_t)npts);
    if (!camFree || !lpts) { free(camFree); free(lpts); return; }
    for (i = 0; i < nimg; i++) camFree[i] = (imgs[i].registered && i != fix1 && i != fix2) ? -1 : -2;
    /* 选点 + 观测计数 */
    for (i = 0; i < npts; i++) {
        int cnt = 0, ok = 1;
        if (!pts[i].alive || pts[i].n < 2) continue;
        for (k = 0; k < pts[i].n; k++) {
            int ci = pts[i].img[k];
            if (ci < 0 || ci >= nimg || !imgs[ci].registered) { ok = 0; break; }
            cnt++;
        }
        if (!ok || cnt < 2) continue;
        for (k = 0; k < pts[i].n; k++) {
            int ci = pts[i].img[k];
            if (camFree[ci] == -1) camFree[ci] = 0; /* 占位 */
        }
        lpts[nlp++] = &pts[i];
        nobs += cnt;
    }
    if (nlp <= 0 || nobs <= 0) { free(camFree); free(lpts); return; }
    nfree = 0;
    for (i = 0; i < nimg; i++) if (camFree[i] == 0) camFree[i] = nfree++;
    if (nfree <= 0) { free(camFree); free(lpts); return; }
    obsStart = (int*)p3n_alloc(sizeof(int) * (size_t)(nlp + 1));
    obs = (P3NObs*)p3n_alloc(sizeof(P3NObs) * (size_t)nobs);
    if (!obsStart || !obs) { free(camFree); free(lpts); free(obsStart); free(obs); return; }
    {
        int oi = 0;
        for (j = 0; j < nlp; j++) {
            P3NPoint* p = lpts[j];
            obsStart[j] = oi;
            for (k = 0; k < p->n; k++) {
                int ci = p->img[k];
                obs[oi].cam = ci;
                obs[oi].pt = j;
                obs[oi].u = imgs[ci].feat[p->kp[k]].x;
                obs[oi].v = imgs[ci].feat[p->kp[k]].y;
                oi++;
            }
        }
        obsStart[nlp] = oi;
    }
    dim = nfree * 6;
    U = (double*)p3n_calloc((size_t)dim * dim, sizeof(double));
    bc = (double*)p3n_calloc((size_t)dim, sizeof(double));
    V = (double*)p3n_calloc((size_t)nlp * 9, sizeof(double));
    bp = (double*)p3n_calloc((size_t)nlp * 3, sizeof(double));
    W = (double*)p3n_calloc((size_t)nobs * 18, sizeof(double));
    Y = (double*)p3n_calloc((size_t)nobs * 18, sizeof(double));
    Vinv = (double*)p3n_calloc((size_t)nlp * 9, sizeof(double));
    S = (double*)p3n_calloc((size_t)dim * dim, sizeof(double));
    rhs = (double*)p3n_calloc((size_t)dim, sizeof(double));
    dx = (double*)p3n_calloc((size_t)dim, sizeof(double));
    if (!U || !bc || !V || !bp || !W || !Y || !Vinv || !S || !rhs || !dx) goto cleanup;

    for (it = 0; it < iters; it++) {
        double cost0, cost1;
        double* saveRt;
        double* saveX;
        int okSolve = 0;
        cost0 = p3n_ba_cost(imgs, lpts, obs, nobs);
        saveRt = (double*)p3n_alloc(sizeof(double) * 12 * (size_t)nimg);
        saveX = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)nlp);
        if (!saveRt || !saveX) { free(saveRt); free(saveX); break; }
        for (i = 0; i < nimg; i++) {
            memcpy(saveRt + i * 12, imgs[i].R, 9 * sizeof(double));
            memcpy(saveRt + i * 12 + 9, imgs[i].t, 3 * sizeof(double));
        }
        for (j = 0; j < nlp; j++) memcpy(saveX + j * 3, lpts[j]->X, 3 * sizeof(double));

        memset(U, 0, sizeof(double) * (size_t)dim * dim);
        memset(bc, 0, sizeof(double) * (size_t)dim);
        memset(V, 0, sizeof(double) * (size_t)nlp * 9);
        memset(bp, 0, sizeof(double) * (size_t)nlp * 3);
        memset(W, 0, sizeof(double) * (size_t)nobs * 18);
        /* 累加 */
        for (i = 0; i < nobs; i++) {
            int ci = obs[i].cam, pj = obs[i].pt;
            P3NImage* im = &imgs[ci];
            P3NPoint* P = lpts[pj];
            double Xc[3], Xr[3], D[2][3], Mrot[3][3], Jc[2][6], Jp[2][3], r[2];
            double x, y, z, invz, rr, wt, sw, xr, yr, zr;
            int fi = camFree[ci];
            m3_mulv(im->R, P->X, Xr);
            Xc[0] = Xr[0] + im->t[0]; Xc[1] = Xr[1] + im->t[1]; Xc[2] = Xr[2] + im->t[2];
            if (Xc[2] <= 1e-4) continue;
            x = Xc[0]; y = Xc[1]; z = Xc[2]; invz = 1.0 / z;
            xr = Xr[0]; yr = Xr[1]; zr = Xr[2];
            r[0] = im->fx * x * invz + im->cx - obs[i].u;
            r[1] = im->fy * y * invz + im->cy - obs[i].v;
            rr = sqrt(r[0] * r[0] + r[1] * r[1]);
            wt = rr <= 2.0 ? 1.0 : 2.0 / rr;
            sw = sqrt(wt);
            D[0][0] = im->fx * invz; D[0][1] = 0; D[0][2] = -im->fx * x * invz * invz;
            D[1][0] = 0; D[1][1] = im->fy * invz; D[1][2] = -im->fy * y * invz * invz;
            Mrot[0][0] = 0; Mrot[0][1] = zr;  Mrot[0][2] = -yr;
            Mrot[1][0] = -zr; Mrot[1][1] = 0; Mrot[1][2] = xr;
            Mrot[2][0] = yr;  Mrot[2][1] = -xr; Mrot[2][2] = 0;
            for (j = 0; j < 3; j++) {
                Jc[0][j] = sw * (D[0][0] * Mrot[0][j] + D[0][1] * Mrot[1][j] + D[0][2] * Mrot[2][j]);
                Jc[1][j] = sw * (D[1][0] * Mrot[0][j] + D[1][1] * Mrot[1][j] + D[1][2] * Mrot[2][j]);
            }
            for (j = 0; j < 3; j++) { Jc[0][3 + j] = sw * D[0][j]; Jc[1][3 + j] = sw * D[1][j]; }
            /* Jp = D * R */
            for (j = 0; j < 3; j++) {
                Jp[0][j] = sw * (D[0][0] * im->R[0 * 3 + j] + D[0][1] * im->R[1 * 3 + j] + D[0][2] * im->R[2 * 3 + j]);
                Jp[1][j] = sw * (D[1][0] * im->R[0 * 3 + j] + D[1][1] * im->R[1 * 3 + j] + D[1][2] * im->R[2 * 3 + j]);
            }
            /* 残差乘 sw，用于 b */
            {
                double rr0 = r[0] * sw, rr1 = r[1] * sw;
                if (fi >= 0) {
                    double* Uf = U + (size_t)(fi * 6) * (size_t)dim + fi * 6;
                    for (j = 0; j < 6; j++) {
                        bc[fi * 6 + j] -= Jc[0][j] * rr0 + Jc[1][j] * rr1;
                        for (k = 0; k < 6; k++) Uf[j * dim + k] += Jc[0][j] * Jc[0][k] + Jc[1][j] * Jc[1][k];
                    }
                }
                {
                    double* Vp = V + pj * 9;
                    for (j = 0; j < 3; j++) {
                        bp[pj * 3 + j] -= Jp[0][j] * rr0 + Jp[1][j] * rr1;
                        for (k = 0; k < 3; k++) Vp[j * 3 + k] += Jp[0][j] * Jp[0][k] + Jp[1][j] * Jp[1][k];
                    }
                }
                for (j = 0; j < 6; j++) for (k = 0; k < 3; k++) {
                    W[i * 18 + j * 3 + k] = Jc[0][j] * Jp[0][k] + Jc[1][j] * Jp[1][k];
                }
            }
        }
        /* V 阻尼+求逆 */
        for (j = 0; j < nlp; j++) {
            double* Vp = V + j * 9;
            double tr = Vp[0] + Vp[4] + Vp[8];
            double dmp = lambda * (tr / 3.0 + 1e-6);
            Vp[0] += dmp; Vp[4] += dmp; Vp[8] += dmp;
            if (!p3n_inv3(Vp, Vinv + j * 9)) {
                memset(Vinv + j * 9, 0, 9 * sizeof(double));
                Vinv[j * 9 + 0] = Vinv[j * 9 + 4] = Vinv[j * 9 + 8] = 1.0;
            }
        }
        /* Schur 补 */
        memset(S, 0, sizeof(double) * (size_t)dim * dim);
        memcpy(rhs, bc, sizeof(double) * (size_t)dim);
        memset(Y, 0, sizeof(double) * (size_t)nobs * 18);
        for (j = 0; j < nlp; j++) {
            int a0 = obsStart[j], a1 = obsStart[j + 1];
            const double* Vi = Vinv + j * 9;
            int a, b;
            for (a = a0; a < a1; a++) {
                const double* Wa = W + a * 18;
                double* Ya = Y + a * 18;
                int ca = camFree[obs[a].cam];
                int q, t;
                /* Y = W * Vinv */
                for (k = 0; k < 6; k++) for (q = 0; q < 3; q++) {
                    double s = 0;
                    for (t = 0; t < 3; t++) s += Wa[k * 3 + t] * Vi[t * 3 + q];
                    Ya[k * 3 + q] = s;
                }
                if (ca >= 0) {
                    for (k = 0; k < 6; k++) {
                        double s = 0;
                        for (q = 0; q < 3; q++) s += Ya[k * 3 + q] * bp[j * 3 + q];
                        rhs[ca * 6 + k] -= s;
                    }
                }
            }
            for (a = a0; a < a1; a++) {
                int ca = camFree[obs[a].cam];
                if (ca < 0) continue;
                for (b = a0; b < a1; b++) {
                    int cb = camFree[obs[b].cam];
                    const double* Wb = W + b * 18;
                    const double* Ya = Y + a * 18;
                    int q, t;
                    if (cb < 0) continue;
                    for (k = 0; k < 6; k++) for (q = 0; q < 6; q++) {
                        double s = 0, sb = 0;
                        for (t = 0; t < 3; t++) s += Ya[k * 3 + t] * Wb[q * 3 + t];
                        sb = s;
                        S[(ca * 6 + k) * dim + (cb * 6 + q)] -= sb;
                    }
                }
            }
        }
        for (k = 0; k < dim; k++) {
            double v = S[k * dim + k];
            S[k * dim + k] += lambda * (fabs(v) + 1e-6);
        }
        {
            double* Scopy = (double*)p3n_alloc(sizeof(double) * (size_t)dim * dim);
            if (Scopy) {
                memcpy(Scopy, S, sizeof(double) * (size_t)dim * dim);
                okSolve = p3n_solve_linear(Scopy, rhs, dim, dx);
                if (okSolve) { int qq; for (qq = 0; qq < dim; qq++) dx[qq] = -dx[qq]; }
                free(Scopy);
            }
        }
        if (!okSolve) {
            if (p3n_dbg()) fprintf(stderr, "[ba] chol fail it=%d\n", it);
            free(saveRt); free(saveX);
            lambda *= 10.0;
            if (lambda > 1e6) break;
            continue;
        }
        /* 更新自由相机 */
        for (i = 0; i < nimg; i++) {
            int fi = camFree[i];
            if (fi >= 0) {
                double w3[3] = { dx[fi * 6], dx[fi * 6 + 1], dx[fi * 6 + 2] };
                double Rold[9], Rd[9];
                memcpy(Rold, imgs[i].R, sizeof(Rold));
                m3_rodrigues(w3, Rd);
                m3_mul(Rd, Rold, imgs[i].R);
                imgs[i].t[0] += dx[fi * 6 + 3];
                imgs[i].t[1] += dx[fi * 6 + 4];
                imgs[i].t[2] += dx[fi * 6 + 5];
            }
        }
        /* 更新点：dp = Vinv * (bp - sum W^T dx) */
        for (j = 0; j < nlp; j++) {
            int a0 = obsStart[j], a1 = obsStart[j + 1];
            double acc[3] = { bp[j * 3], bp[j * 3 + 1], bp[j * 3 + 2] }, dp[3];
            int a;
            for (a = a0; a < a1; a++) {
                int ca = camFree[obs[a].cam];
                int q;
                if (ca < 0) continue;
                for (k = 0; k < 3; k++) {
                    double s = 0;
                    for (q = 0; q < 6; q++) s += W[a * 18 + q * 3 + k] * dx[ca * 6 + q];
                    acc[k] -= s;
                }
            }
            for (k = 0; k < 3; k++) {
                dp[k] = Vinv[j * 9 + k * 3 + 0] * acc[0] + Vinv[j * 9 + k * 3 + 1] * acc[1] + Vinv[j * 9 + k * 3 + 2] * acc[2];
                lpts[j]->X[k] += dp[k];
            }
        }
        cost1 = p3n_ba_cost(imgs, lpts, obs, nobs);
        if (p3n_dbg()) fprintf(stderr, "[ba] it=%d cost0=%.3f cost1=%.3f lam=%.3g\n", it, cost0, cost1, lambda);
        if (cost1 < cost0 - 1e-9) {
            lambda *= 0.4;
            if (lambda < 1e-7) lambda = 1e-7;
            if (cost0 - cost1 < 1e-4 * (fabs(cost0) + 1e-9)) smallWins++;
            else smallWins = 0;
        } else {
            /* 回滚 */
            for (i = 0; i < nimg; i++) {
                memcpy(imgs[i].R, saveRt + i * 12, 9 * sizeof(double));
                memcpy(imgs[i].t, saveRt + i * 12 + 9, 3 * sizeof(double));
            }
            for (j = 0; j < nlp; j++) memcpy(lpts[j]->X, saveX + j * 3, 3 * sizeof(double));
            lambda *= 6.0;
            if (lambda > 1e5) { free(saveRt); free(saveX); break; }
        }
        free(saveRt); free(saveX);
        if (smallWins >= 2) break;
    }
    /* 重算所有已注册相机中心 */
    for (i = 0; i < nimg; i++) {
        if (!imgs[i].registered) continue;
        double C[3];
        m3_mulvt(imgs[i].R, imgs[i].t, C);
        imgs[i].C[0] = -C[0]; imgs[i].C[1] = -C[1]; imgs[i].C[2] = -C[2];
    }
    if (outRmse && nobs > 0) {
        double se = 0;
        int cnt = 0;
        for (i = 0; i < nobs; i++) {
            const P3NImage* im = &imgs[obs[i].cam];
            const P3NPoint* p = lpts[obs[i].pt];
            double xc[3], du, dv;
            m3_mulv(im->R, p->X, xc);
            xc[0] += im->t[0]; xc[1] += im->t[1]; xc[2] += im->t[2];
            if (xc[2] <= 1e-4) continue;
            du = im->fx * xc[0] / xc[2] + im->cx - obs[i].u;
            dv = im->fy * xc[1] / xc[2] + im->cy - obs[i].v;
            if (du * du + dv * dv > 100.0) continue;
            se += du * du + dv * dv;
            cnt++;
        }
        *outRmse = cnt > 0 ? sqrt(se / cnt) : 0.0;
    }
cleanup:
    free(camFree); free(lpts); free(obsStart); free(obs);
    free(U); free(bc); free(V); free(bp); free(W); free(Y); free(Vinv); free(S); free(rhs); free(dx);
}

/* =====================================================================
 * SfM 编排 / 稠密重建 / 体素融合 / PLY 导出 / 对外入口
 * ===================================================================== */
typedef struct P3NCtx {
    P3NativeLogFn logfn;
    P3NativeCancelFn cancelfn;
    void* ud;
    int cancelled;
} P3NCtx;

static void p3n_log(P3NCtx* c, const char* stage, double progress, const char* msg) {
    if (c && c->logfn) c->logfn(c->ud, stage, p3n_clampd(progress, 0.0, 1.0), msg ? msg : "");
}
static int p3n_is_cancelled(P3NCtx* c) {
    if (!c) return 0;
    if (c->cancelled) return 1;
    if (c->cancelfn && c->cancelfn(c->ud)) { c->cancelled = 1; return 1; }
    return 0;
}

static void p3n_sample_rgb(const P3NImage* im, double x, double y, double col[3]) {
    int xi = (int)floor(x + 0.5), yi = (int)floor(y + 0.5);
    const unsigned char* p;
    if (xi < 0) xi = 0; if (xi >= im->w) xi = im->w - 1;
    if (yi < 0) yi = 0; if (yi >= im->h) yi = im->h - 1;
    p = im->rgb + ((size_t)yi * im->w + xi) * 3;
    col[0] = p[0]; col[1] = p[1]; col[2] = p[2];
}

static int p3n_dbl_cmp(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return (x > y) - (x < y);
}
static double p3n_pct(const double* sorted, int n, double p) {
    double idx;
    int i;
    double f;
    if (n <= 0) return 0;
    if (p <= 0) return sorted[0];
    if (p >= 1) return sorted[n - 1];
    idx = p * (n - 1);
    i = (int)floor(idx);
    f = idx - i;
    if (i >= n - 1) return sorted[n - 1];
    return sorted[i] * (1 - f) + sorted[i + 1] * f;
}

/* ---------------- 并查集（仅 SfM 轨迹构建用） ---------------- */
static int p3n_uf_find(int* parent, int x) {
    int r = x;
    while (parent[r] != r) r = parent[r];
    while (parent[x] != r) { int nx = parent[x]; parent[x] = r; x = nx; }
    return r;
}
static void p3n_uf_union(int* parent, int* rank, int a, int b) {
    int ra = p3n_uf_find(parent, a), rb = p3n_uf_find(parent, b);
    if (ra == rb) return;
    if (rank[ra] < rank[rb]) { int t = ra; ra = rb; rb = t; }
    parent[rb] = ra;
    if (rank[ra] == rank[rb]) rank[ra]++;
}
/* 带"同图冲突"检查的并查集合并：合并后的轨迹不得包含同一图像的多个关键点 */
static int p3n_uf_union2(int* parent, int* rank, uint64_t* b0, uint64_t* b1, int a, int b) {
    int ra = p3n_uf_find(parent, a), rb = p3n_uf_find(parent, b);
    if (ra == rb) return 1;
    if ((b0[ra] & b0[rb]) || (b1[ra] & b1[rb])) return 0;
    if (rank[ra] < rank[rb]) { int t = ra; ra = rb; rb = t; }
    parent[rb] = ra;
    b0[ra] |= b0[rb];
    b1[ra] |= b1[rb];
    if (rank[ra] == rank[rb]) rank[ra]++;
    return 1;
}

typedef struct P3NPair {
    int a, b;
    int n;
    int* ka;
    int* kb;
    double F[9];
    double R[9];
    double t[3];
    int good;
    int pose_ok;
} P3NPair;

typedef struct P3NSfmOut {
    int registered;
    int npts_alive;
    int pairs_tested;
    int pairs_valid;
    long matches_total;
    long matches_inliers;
    int init_a, init_b;
    int n_tracks;
} P3NSfmOut;

/* 把 2D-3D 对应打包为 P3NC2D3D：按图像内轨迹查找 kp 坐标 */
static int p3n_find_track_kp(const int* tImg, const int* tKp, int start, int end, int img) {
    int k;
    for (k = start; k < end; k++) if (tImg[k] == img) return tKp[k];
    return -1;
}

/* 两视图光束法平差：固定相机 i，优化相机 j 相对位姿与三维点（Huber，Schur 补 LM） */
static int p3n_refine_pair_pose(P3NImage* imgs, int ii, int jj, const int* ka, const int* kb, int n,
                                double R[9], double t[3]) {
    P3NImage timgs[2];
    P3NPoint* pts;
    double invfa = 1.0 / imgs[ii].fx, invfb = 1.0 / imgs[jj].fx;
    int k, alive = 0, rc = 0;
    double rmse = 0;
    if (n < 8) return 0;
    memset(timgs, 0, sizeof(timgs));
    timgs[0] = imgs[ii]; timgs[1] = imgs[jj];
    timgs[0].registered = 1; timgs[1].registered = 1;
    m3_identity(timgs[0].R);
    timgs[0].t[0] = timgs[0].t[1] = timgs[0].t[2] = 0;
    memcpy(timgs[1].R, R, sizeof(timgs[1].R));
    memcpy(timgs[1].t, t, sizeof(timgs[1].t));
    pts = (P3NPoint*)p3n_calloc((size_t)n, sizeof(P3NPoint));
    if (!pts) return 0;
    for (k = 0; k < n; k++) {
        P3NPoint* P = &pts[k];
        double nax, nay, nbx, nby, X[3], Xb[3], e2a, e2b;
        nax = (imgs[ii].feat[ka[k]].x - imgs[ii].cx) * invfa;
        nay = (imgs[ii].feat[ka[k]].y - imgs[ii].cy) * invfa;
        nbx = (imgs[jj].feat[kb[k]].x - imgs[jj].cx) * invfb;
        nby = (imgs[jj].feat[kb[k]].y - imgs[jj].cy) * invfb;
        if (!p3n_tri_norm_pair(R, t, nax, nay, nbx, nby, X)) continue;
        if (X[2] <= 1e-5) continue;
        m3_mulv(R, X, Xb);
        Xb[0] += t[0]; Xb[1] += t[1]; Xb[2] += t[2];
        if (Xb[2] <= 1e-5) continue;
        e2a = p3n_reproj_err2(&imgs[ii], timgs[0].R, timgs[0].t, X, imgs[ii].feat[ka[k]].x, imgs[ii].feat[ka[k]].y);
        e2b = p3n_reproj_err2(&imgs[jj], R, t, X, imgs[jj].feat[kb[k]].x, imgs[jj].feat[kb[k]].y);
        if (e2a > 100.0 || e2b > 100.0) continue;
        P->X[0] = X[0]; P->X[1] = X[1]; P->X[2] = X[2];
        P->n = 2; P->img[0] = 0; P->kp[0] = ka[k]; P->img[1] = 1; P->kp[1] = kb[k];
        P->alive = 1;
        alive++;
    }
    if (alive < 8) { free(pts); return 0; }
    p3n_bundle_adjust(timgs, 2, pts, n, 0, -1, 16, &rmse);
    memcpy(R, timgs[1].R, sizeof(timgs[1].R));
    memcpy(t, timgs[1].t, sizeof(timgs[1].t));
    rc = 1;
    free(pts);
    return rc;
}


/* 通过已验证配对 (r,u) 的相对位姿链式初始化新相机：旋转直接合成，平移方向由配对给出，
   单自由度尺度 s 由已有 2D-3D 对应（若不足则用配对三角化深度与已有点深度中值比）估计 */
static int p3n_chain_pose(P3NImage* imgs, int r, int u, const P3NPair* pr,
                          P3NC2D3D* cs, int ncs, P3NPoint* pts, int npts,
                          double R[9], double t[3]) {
    double Rrel[9], trel[3], RrelT[9], Ru_r[9], tdir[3], base[3];
    double sGrid = 1.0, sDepth = 1.0, bestCost = 1e30, bestS = 1.0;
    int haveGrid = 0, haveDepth = 0;
    int i, j;
    memcpy(Rrel, pr->R, sizeof(Rrel));
    memcpy(trel, pr->t, sizeof(trel));
    for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) RrelT[i * 3 + j] = Rrel[j * 3 + i];
    if (r == pr->a && u == pr->b) {
        memcpy(Ru_r, Rrel, sizeof(Ru_r));
        memcpy(tdir, trel, sizeof(tdir));
    } else if (r == pr->b && u == pr->a) {
        double tmp[3];
        memcpy(Ru_r, RrelT, sizeof(Ru_r));
        m3_mulv(RrelT, trel, tmp);
        tdir[0] = -tmp[0]; tdir[1] = -tmp[1]; tdir[2] = -tmp[2];
    } else return 0;
    {
        double tn = sqrt(tdir[0] * tdir[0] + tdir[1] * tdir[1] + tdir[2] * tdir[2]);
        if (tn < 1e-12) return 0;
        tdir[0] /= tn; tdir[1] /= tn; tdir[2] /= tn;
    }
    m3_mul(Ru_r, imgs[r].R, R);
    m3_mulv(Ru_r, imgs[r].t, base);
    /* 候选 1：2D-3D 对应（cs）上的一维对数尺度网格 + Huber 代价 */
    if (ncs >= 4) {
        int gi;
        double step;
        for (gi = 0; gi < 260; gi++) {
            double s = 0.02 * pow(5000.0, (double)gi / 259.0);
            double cost = 0;
            for (i = 0; i < ncs; i++) {
                double xc[3], Xc_r[3], ru, rv, rr;
                m3_mulv(imgs[r].R, cs[i].X, Xc_r);
                Xc_r[0] += imgs[r].t[0]; Xc_r[1] += imgs[r].t[1]; Xc_r[2] += imgs[r].t[2];
                m3_mulv(Ru_r, Xc_r, xc);
                xc[0] += base[0] + s * tdir[0];
                xc[1] += base[1] + s * tdir[1];
                xc[2] += base[2] + s * tdir[2];
                if (xc[2] <= 1e-4) { cost += 400.0; continue; }
                ru = imgs[u].fx * xc[0] / xc[2] + imgs[u].cx - cs[i].u;
                rv = imgs[u].fy * xc[1] / xc[2] + imgs[u].cy - cs[i].v;
                rr = sqrt(ru * ru + rv * rv);
                cost += (rr <= 4.0) ? 0.5 * rr * rr : 4.0 * (rr - 2.0);
            }
            if (cost < bestCost) { bestCost = cost; sGrid = s; }
        }
        step = sGrid * 0.02;
        for (gi = 0; gi < 30; gi++) {
            double s = sGrid - step * 0.5 + step * (double)gi / 30.0;
            double cost = 0;
            if (s < 0.005) continue;
            for (i = 0; i < ncs; i++) {
                double xc[3], Xc_r[3], ru, rv, rr;
                m3_mulv(imgs[r].R, cs[i].X, Xc_r);
                Xc_r[0] += imgs[r].t[0]; Xc_r[1] += imgs[r].t[1]; Xc_r[2] += imgs[r].t[2];
                m3_mulv(Ru_r, Xc_r, xc);
                xc[0] += base[0] + s * tdir[0];
                xc[1] += base[1] + s * tdir[1];
                xc[2] += base[2] + s * tdir[2];
                if (xc[2] <= 1e-4) { cost += 400.0; continue; }
                ru = imgs[u].fx * xc[0] / xc[2] + imgs[u].cx - cs[i].u;
                rv = imgs[u].fy * xc[1] / xc[2] + imgs[u].cy - cs[i].v;
                rr = sqrt(ru * ru + rv * rv);
                cost += (rr <= 4.0) ? 0.5 * rr * rr : 4.0 * (rr - 2.0);
            }
            if (cost < bestCost) { bestCost = cost; sGrid = s; }
        }
        haveGrid = 1;
    }
    /* 候选 2：配对三角化深度与已有点在 r 视角深度中值比（不依赖可能含噪的 cs） */
    {
        double* ex = (double*)p3n_alloc(sizeof(double) * (size_t)(npts > 0 ? npts : 1));
        double* tp = (double*)p3n_alloc(sizeof(double) * (size_t)(pr->n > 0 ? pr->n : 1));
        int ne = 0, nt = 0;
        if (ex && tp) {
            for (i = 0; i < npts && ne < npts; i++) {
                int q;
                if (!pts[i].alive) continue;
                for (q = 0; q < pts[i].n; q++) {
                    if (pts[i].img[q] == r) {
                        double Xc_r[3];
                        double z;
                        m3_mulv(imgs[r].R, pts[i].X, Xc_r);
                        z = Xc_r[2] + imgs[r].t[2];
                        if (z > 1e-4) ex[ne++] = z;
                        break;
                    }
                }
            }
            for (i = 0; i < pr->n && nt < pr->n; i++) {
                double invfa = 1.0 / imgs[pr->a].fx, invfb = 1.0 / imgs[pr->b].fx;
                double nax = (imgs[pr->a].feat[pr->ka[i]].x - imgs[pr->a].cx) * invfa;
                double nay = (imgs[pr->a].feat[pr->ka[i]].y - imgs[pr->a].cy) * invfa;
                double nbx = (imgs[pr->b].feat[pr->kb[i]].x - imgs[pr->b].cx) * invfb;
                double nby = (imgs[pr->b].feat[pr->kb[i]].y - imgs[pr->b].cy) * invfb;
                double X[3], Xb[3], z;
                if (!p3n_tri_norm_pair(Rrel, trel, nax, nay, nbx, nby, X)) continue;
                if (r == pr->a) z = X[2];
                else { m3_mulv(Rrel, X, Xb); Xb[0] += trel[0]; Xb[1] += trel[1]; Xb[2] += trel[2]; z = Xb[2]; }
                if (z > 1e-6) tp[nt++] = z;
            }
            if (ne > 3 && nt > 3) {
                double me, mt;
                qsort(ex, (size_t)ne, sizeof(double), p3n_dbl_cmp);
                qsort(tp, (size_t)nt, sizeof(double), p3n_dbl_cmp);
                me = p3n_pct(ex, ne, 0.5); mt = p3n_pct(tp, nt, 0.5);
                if (me > 1e-6 && mt > 1e-6) {
                    double tn = sqrt(trel[0] * trel[0] + trel[1] * trel[1] + trel[2] * trel[2]);
                    sDepth = me / mt * (tn > 1e-9 ? tn : 1.0);
                    if (sDepth < 0.02) sDepth = 0.02;
                    if (sDepth > 100.0) sDepth = 100.0;
                    haveDepth = 1;
                }
            }
        }
        free(ex); free(tp);
    }
    /* 用 cs 内点数在候选尺度间择优（弱配对对应噪声多时，深度比尺度常更可靠） */
    if (haveGrid && haveDepth && ncs >= 4) {
        double cand[2];
        int ci, bestInl = -1;
        double bestC = 1e30;
        cand[0] = sGrid; cand[1] = sDepth;
        for (ci = 0; ci < 2; ci++) {
            double s = cand[ci];
            int inl = 0;
            double cost = 0;
            for (i = 0; i < ncs; i++) {
                double xc[3], Xc_r[3], ru, rv, rr;
                m3_mulv(imgs[r].R, cs[i].X, Xc_r);
                Xc_r[0] += imgs[r].t[0]; Xc_r[1] += imgs[r].t[1]; Xc_r[2] += imgs[r].t[2];
                m3_mulv(Ru_r, Xc_r, xc);
                xc[0] += base[0] + s * tdir[0];
                xc[1] += base[1] + s * tdir[1];
                xc[2] += base[2] + s * tdir[2];
                if (xc[2] <= 1e-4) { cost += 400.0; continue; }
                ru = imgs[u].fx * xc[0] / xc[2] + imgs[u].cx - cs[i].u;
                rv = imgs[u].fy * xc[1] / xc[2] + imgs[u].cy - cs[i].v;
                rr = sqrt(ru * ru + rv * rv);
                if (rr < 12.0) inl++;
                cost += (rr <= 4.0) ? 0.5 * rr * rr : 4.0 * (rr - 2.0);
            }
            if (inl > bestInl || (inl == bestInl && cost < bestC)) { bestInl = inl; bestC = cost; bestS = s; }
        }
    } else if (haveDepth) {
        bestS = sDepth;
    } else if (haveGrid) {
        bestS = sGrid;
    } else {
        bestS = 1.0;
    }
    t[0] = base[0] + bestS * tdir[0];
    t[1] = base[1] + bestS * tdir[1];
    t[2] = base[2] + bestS * tdir[2];
    return 1;
}

/* 为未注册图像 u 寻找与某个已注册图像的最强已验证配对并链式/尺度拟合位姿 */
static int p3n_chain_for_image(P3NImage* imgs, int u, const P3NPair* pairs, int npairs,
                               P3NC2D3D* cs, int ncs, P3NPoint* pts, int npts,
                               double R[9], double t[3]) {
    int pi, r = -1, bestScore = -1;
    const P3NPair* bp = NULL;
    for (pi = 0; pi < npairs; pi++) {
        const P3NPair* pr = &pairs[pi];
        int rr = -1;
        if (!pr->pose_ok) continue;
        if (pr->a == u && imgs[pr->b].registered) rr = pr->b;
        else if (pr->b == u && imgs[pr->a].registered) rr = pr->a;
        if (rr < 0) continue;
        if (pr->good > bestScore) { bestScore = pr->good; r = rr; bp = pr; }
    }
    if (!bp) return 0;
    return p3n_chain_pose(imgs, r, u, bp, cs, ncs, pts, npts, R, t);
}

static int p3n_count_pose_inliers(P3NImage* im, P3NC2D3D* cs, int n, const double R[9], const double t[3]) {
    int i, cnt = 0;
    for (i = 0; i < n; i++) {
        double Xc[3];
        m3_mulv(R, cs[i].X, Xc);
        Xc[0] += t[0]; Xc[1] += t[1]; Xc[2] += t[2];
        if (Xc[2] <= 1e-4) continue;
        if (p3n_reproj_err2(im, R, t, cs[i].X, cs[i].u, cs[i].v) < 81.0) cnt++;
    }
    return cnt;
}
static int p3n_chain_pose_refine(P3NImage* imgs, int u, const P3NPair* pairs, int npairs,
                                 P3NC2D3D* cs, int ncs, P3NPoint* pts, int npts,
                                 double R[9], double t[3]) {
    int i, m = 0;
    if (!p3n_chain_for_image(imgs, u, pairs, npairs, cs, ncs, pts, npts, R, t)) return 0;
    if (ncs >= 6) {
        P3NC2D3D* sub = (P3NC2D3D*)p3n_alloc(sizeof(P3NC2D3D) * (size_t)ncs);
        if (sub) {
            for (i = 0; i < ncs; i++) {
                double Xc[3];
                m3_mulv(R, cs[i].X, Xc);
                Xc[0] += t[0]; Xc[1] += t[1]; Xc[2] += t[2];
                if (Xc[2] <= 1e-4) continue;
                if (p3n_reproj_err2(&imgs[u], R, t, cs[i].X, cs[i].u, cs[i].v) < 36.0) sub[m++] = cs[i];
            }
            if (m >= 6) p3n_pose_refine_lm(sub, m, imgs[u].fx, imgs[u].cx, imgs[u].cy, R, t, 25);
            free(sub);
        }
    }
    return 1;
}

/* 引导匹配（已知相对位姿 R,t）：沿极线带内做描述子最近邻 + 三角化正深度/重投影验证，
   把一对图像的真实匹配从几十个扩展到上百个，用于构建更稠密的轨迹 */
static int p3n_guided_match(const P3NImage* ia, const P3NImage* ib, const double R[9], const double t[3],
                            int* outA, int* outB, int cap, int mode) {
    double E[9];
    double* nxb; double* nyb;
    int j, i, nout = 0;
    double invfb = 1.0 / ib->fx, invfa = 1.0 / ia->fx;
    E[0] = 0; E[1] = -t[2]; E[2] = t[1];
    E[3] = t[2]; E[4] = 0; E[5] = -t[0];
    E[6] = -t[1]; E[7] = t[0]; E[8] = 0;
    m3_mul(E, R, E);
    nxb = (double*)p3n_alloc(sizeof(double) * (size_t)(ib->nfeat > 0 ? ib->nfeat : 1));
    nyb = (double*)p3n_alloc(sizeof(double) * (size_t)(ib->nfeat > 0 ? ib->nfeat : 1));
    if (!nxb || !nyb) { free(nxb); free(nyb); return 0; }
    for (j = 0; j < ib->nfeat; j++) {
        nxb[j] = (ib->feat[j].x - ib->cx) * invfb;
        nyb[j] = (ib->feat[j].y - ib->cy) * invfb;
    }
    for (i = 0; i < ia->nfeat && nout < cap; i++) {
        double xa = (ia->feat[i].x - ia->cx) * invfa;
        double ya = (ia->feat[i].y - ia->cy) * invfa;
        double l0 = E[0] * xa + E[1] * ya + E[2];
        double l1 = E[3] * xa + E[4] * ya + E[5];
        double l2 = E[6] * xa + E[7] * ya + E[8];
        double ln = sqrt(l0 * l0 + l1 * l1);
        int best = -1, second = -1, bestD = 1000000, secondD = 1000000;
        if (ln < 1e-9) continue;
        l0 /= ln; l1 /= ln; l2 /= ln;
        for (j = 0; j < ib->nfeat; j++) {
            double dist_ep = fabs(l0 * nxb[j] + l1 * nyb[j] + l2) * ib->fx;
            if (dist_ep > 2.0) continue;
            int dist = p3n_feat_dist(&ia->feat[i], &ib->feat[j], secondD, mode);
            if (dist >= secondD) continue;
            if (dist < bestD) { secondD = bestD; second = best; bestD = dist; best = j; }
            else if (dist < secondD) { secondD = dist; second = j; }
        }
        if (best < 0) continue;
        if (bestD > 30000) continue;
        if (second >= 0 && bestD > (double)secondD * 0.82) continue;
        {
            double X[3], Xb[3], pa0, pa1, pb0, pb1;
            if (!p3n_tri_norm_pair(R, t, xa, ya, nxb[best], nyb[best], X)) continue;
            if (X[2] <= 1e-6) continue;
            m3_mulv(R, X, Xb);
            Xb[0] += t[0]; Xb[1] += t[1]; Xb[2] += t[2];
            if (Xb[2] <= 1e-6) continue;
            pa0 = ia->fx * X[0] / X[2] + ia->cx - ia->feat[i].x;
            pa1 = ia->fy * X[1] / X[2] + ia->cy - ia->feat[i].y;
            pb0 = ib->fx * Xb[0] / Xb[2] + ib->cx - ib->feat[best].x;
            pb1 = ib->fy * Xb[1] / Xb[2] + ib->cy - ib->feat[best].y;
            if (pa0 * pa0 + pa1 * pa1 > 2.25 || pb0 * pb0 + pb1 * pb1 > 2.25) continue;
            outA[nout] = i; outB[nout] = best; nout++;
        }
    }
    free(nxb); free(nyb);
    return nout;
}

/* 单应矩阵 8 自由度最小二乘（归一化坐标） */
static int p3n_f_homography(const double* nxa, const double* nya, const double* nxb, const double* nyb,
                            const int* idx, int m, double H[9]) {
    double ATA[81];
    int a, j, k;
    if (m < 4) return 0;
    memset(ATA, 0, sizeof(ATA));
    for (a = 0; a < m; a++) {
        int id = idx[a];
        double x = nxa[id], y = nya[id], u = nxb[id], v = nyb[id];
        double r1[9] = { -x, -y, -1, 0, 0, 0, u * x, u * y, u };
        double r2[9] = { 0, 0, 0, -x, -y, -1, v * x, v * y, v };
        for (j = 0; j < 9; j++) for (k = j; k < 9; k++) ATA[j * 9 + k] += r1[j] * r1[k] + r2[j] * r2[k];
    }
    for (j = 0; j < 9; j++) for (k = 0; k < j; k++) ATA[j * 9 + k] = ATA[k * 9 + j];
    return p3n_sym_smallest_vec(ATA, 9, H);
}
static double p3n_h_err(const double H[9], double x, double y, double u, double v) {
    double w = H[6] * x + H[7] * y + H[8];
    double pu, pv, du, dv;
    if (fabs(w) < 1e-12) return 1e9;
    pu = (H[0] * x + H[1] * y + H[2]) / w;
    pv = (H[3] * x + H[4] * y + H[5]) / w;
    du = pu - u; dv = pv - v;
    return du * du + dv * dv;
}
/* 单应 RANSAC（平面/近纯旋转退化场景的稳健匹配验证），返回内点数（inl 为原始匹配索引） */
static int p3n_ransac_H(const double* xa, const double* ya, const double* xb, const double* yb, int n,
                        double thrPx, double f, int* inl, int* outNinl) {
    double Ta[9], Tb[9], TbTA[9], *nxa, *nya, *nxb, *nyb;
    double bestH[9];
    int bestCount = 0, it, i, j, k, m;
    uint32_t seed = 0x13579BDFu ^ (uint32_t)(n * 17 + 3);
    double th2;
    *outNinl = 0;
    if (n < 12) return 0;
    th2 = 0.0;
    nxa = (double*)p3n_alloc(sizeof(double) * n);
    nya = (double*)p3n_alloc(sizeof(double) * n);
    nxb = (double*)p3n_alloc(sizeof(double) * n);
    nyb = (double*)p3n_alloc(sizeof(double) * n);
    if (!nxa || !nya || !nxb || !nyb) { free(nxa); free(nya); free(nxb); free(nyb); return 0; }
    p3n_norm_points(xa, ya, n, Ta, nxa, nya);
    p3n_norm_points(xb, yb, n, Tb, nxb, nyb);
    (void)TbTA; (void)f;
    th2 = thrPx * Ta[0];
    th2 = th2 * th2;
    for (it = 0; it < 260; it++) {
        int chosen[4], c, tries, H[9] = { 0 };
        double Hm[9];
        for (c = 0; c < 4; c++) {
            int id;
            for (tries = 0; tries < 30; tries++) {
                seed = seed * 1664525u + 1013904223u;
                id = (int)((seed >> 8) % (uint32_t)n);
                int q, dup = 0;
                for (q = 0; q < c; q++) if (chosen[q] == id) { dup = 1; break; }
                if (!dup) break;
            }
            if (tries >= 30) { c = -1; break; }
            chosen[c] = id;
        }
        if (c < 0) continue;
        (void)H;
        if (!p3n_f_homography(nxa, nya, nxb, nyb, chosen, 4, Hm)) continue;
        {
            int cnt = 0;
            for (i = 0; i < n; i++) if (p3n_h_err(Hm, nxa[i], nya[i], nxb[i], nyb[i]) < th2) cnt++;
            if (cnt > bestCount) { bestCount = cnt; memcpy(bestH, Hm, sizeof(bestH)); }
        }
    }
    if (bestCount < 8) { free(nxa); free(nya); free(nxb); free(nyb); return 0; }
    /* 用全部内点精化两轮 */
    for (it = 0; it < 2; it++) {
        int* ids = (int*)p3n_alloc(sizeof(int) * (size_t)n);
        double H2[9];
        m = 0;
        if (!ids) break;
        for (i = 0; i < n; i++) if (p3n_h_err(bestH, nxa[i], nya[i], nxb[i], nyb[i]) < th2) ids[m++] = i;
        if (m >= 4 && p3n_f_homography(nxa, nya, nxb, nyb, ids, m, H2)) {
            int c2 = 0;
            for (i = 0; i < n; i++) if (p3n_h_err(H2, nxa[i], nya[i], nxb[i], nyb[i]) < th2) c2++;
            if (c2 >= bestCount - 1) { memcpy(bestH, H2, sizeof(bestH)); bestCount = c2; }
        }
        free(ids);
    }
    m = 0;
    for (i = 0; i < n; i++) if (p3n_h_err(bestH, nxa[i], nya[i], nxb[i], nyb[i]) < th2) inl[m++] = i;
    /* 对称检查使用 b→a 误差过大者剔除 */
    {
        int keep = 0;
        for (j = 0; j < m; j++) {
            int id = inl[j];
            if (p3n_h_err(bestH, nxa[id], nya[id], nxb[id], nyb[id]) < th2) inl[keep++] = id;
        }
        m = keep;
    }
    *outNinl = m;
    free(nxa); free(nya); free(nxb); free(nyb);
    return m;
}

typedef struct P3NPairRes {
    int valid;
    int pose_ok;
    int gates_ok;
    int nm;
    int ngood;
    int mode;
    int* ka;
    int* kb;
    double F[9];
    double R[9];
    double t[3];
} P3NPairRes;

/* 单对图像几何求解（线程安全、只读 imgs）：
 *   - 直立描述子优先，几何不足时回退旋转不变描述子；
 *   - F 内点足够但本质位姿正深度不足（近纯旋转/平面退化）时仍作为"弱配对"保留匹配用于轨迹；
 *   - 位姿可用时做两视图 BA 精化 + 极线引导匹配扩增。 */
static void p3n_solve_pair(const P3NImage* imgs, int i, int j, P3NPairRes* out) {
    enum { MAXO = 480 };
    int ma[MAXO], mb[MAXO], bma[MAXO], bmb[MAXO], wma[MAXO], wmb[MAXO];
    double xa[MAXO], ya[MAXO], xb[MAXO], yb[MAXO];
    double ixa[MAXO], iya[MAXO], ixb[MAXO], iyb[MAXO];
    int inl[MAXO];
    double Fhyps[P3N_MAX_FHYP][9];
    int hcnt[P3N_MAX_FHYP];
    double bestF[9], bestR[9], bestT[3];
    double weakF[9];
    int bestGn = -1, bestMode = -1, bestNm = 0, bestInlF = 0;
    int weakMode = -1, weakNm = 0, weakMk = 0;
    int mode, k, h;
    memset(out, 0, sizeof(*out));
    if (!imgs[i].feat || !imgs[j].feat) return;
    if (imgs[i].nfeat < 30 || imgs[j].nfeat < 30) return;
    out->gates_ok = 1;
    for (mode = 0; mode < 2; mode++) {
        int nm, nh, gnMode = -1, bestH = -1, bestMk = 0;
        if (mode == 1 && getenv("P3N_NOROT")) break;
        double Fm[9], Rm[9], Tm[3];
        nm = p3n_match_pair(imgs[i].feat, imgs[i].nfeat, imgs[j].feat, imgs[j].nfeat, ma, mb, MAXO, mode);
        if (nm < 20) continue;
        for (k = 0; k < nm; k++) {
            xa[k] = imgs[i].feat[ma[k]].x; ya[k] = imgs[i].feat[ma[k]].y;
            xb[k] = imgs[j].feat[mb[k]].x; yb[k] = imgs[j].feat[mb[k]].y;
        }
        nh = p3n_ransac_F_top(xa, ya, xb, yb, nm, Fhyps, hcnt, P3N_MAX_FHYP);
        for (h = 0; h < nh; h++) {
            int mk = 0, gn;
            double iR[9], iT[3];
            for (k = 0; k < nm; k++)
                if (p3n_sampson2(Fhyps[h], xa[k], ya[k], xb[k], yb[k]) < 9.0) inl[mk++] = k;
            if (mk > bestMk) { bestMk = mk; bestH = h; }
            if (mk < 12) continue;
            for (k = 0; k < mk; k++) {
                int id = inl[k];
                ixa[k] = xa[id]; iya[k] = ya[id]; ixb[k] = xb[id]; iyb[k] = yb[id];
            }
            gn = p3n_essential_pose(Fhyps[h], imgs[i].fx, imgs[i].cx, imgs[i].cy,
                                    imgs[j].fx, imgs[j].cx, imgs[j].cy,
                                    ixa, iya, ixb, iyb, mk, iR, iT);
            if (gn > gnMode) {
                gnMode = gn;
                memcpy(Fm, Fhyps[h], sizeof(Fm));
                memcpy(Rm, iR, sizeof(Rm));
                memcpy(Tm, iT, sizeof(Tm));
            }
        }
        if (bestH >= 0 && bestMk > weakMk) {
            int q = 0;
            for (k = 0; k < nm && q < MAXO; k++) {
                if (p3n_sampson2(Fhyps[bestH], xa[k], ya[k], xb[k], yb[k]) < 9.0) {
                    wma[q] = ma[k]; wmb[q] = mb[k]; q++;
                }
            }
            if (q > 0) {
                weakMk = q; weakNm = nm; weakMode = mode;
                memcpy(weakF, Fhyps[bestH], sizeof(weakF));
            }
        }
        if (p3n_dbg()) fprintf(stderr, "[p3n] pair %d-%d mode=%d nm=%d nh=%d gn=%d inl=%d\n", i, j, mode, nm, nh, gnMode, bestMk);
        if (gnMode > bestGn) {
            bestGn = gnMode; bestMode = mode; bestNm = nm;
            bestInlF = bestMk;
            memcpy(bestF, Fm, sizeof(bestF));
            memcpy(bestR, Rm, sizeof(bestR));
            memcpy(bestT, Tm, sizeof(bestT));
            memcpy(bma, ma, sizeof(int) * (size_t)nm);
            memcpy(bmb, mb, sizeof(int) * (size_t)nm);
        }
        if (gnMode >= 12) break;
    }
    /* 弱几何支撑配对（F 内点过少）易给出错误相对位姿，并会被导向匹配自我强化；此处要求足够原始内点 */
    if (bestInlF >= 22 && bestGn >= 8 && bestMode >= 0) {
        double invfa = 1.0 / imgs[i].fx, invfb = 1.0 / imgs[j].fx;
        int ngood = 0;
        int* gka = (int*)p3n_alloc(sizeof(int) * (size_t)(bestNm + 700));
        int* gkb = (int*)p3n_alloc(sizeof(int) * (size_t)(bestNm + 700));
        if (gka && gkb) {
            for (k = 0; k < bestNm; k++) {
                double ax = imgs[i].feat[bma[k]].x, ay = imgs[i].feat[bma[k]].y;
                double bx = imgs[j].feat[bmb[k]].x, by = imgs[j].feat[bmb[k]].y;
                double nax, nay, nbx, nby, X[3], Xb[3], pa0, pa1, pb0, pb1, RX[3], na, nb, cs, ang;
                if (p3n_sampson2(bestF, ax, ay, bx, by) >= 9.0) continue;
                nax = (ax - imgs[i].cx) * invfa; nay = (ay - imgs[i].cy) * invfa;
                nbx = (bx - imgs[j].cx) * invfb; nby = (by - imgs[j].cy) * invfb;
                if (!p3n_tri_norm_pair(bestR, bestT, nax, nay, nbx, nby, X)) continue;
                if (X[2] <= 1e-6) continue;
                m3_mulv(bestR, X, Xb);
                Xb[0] += bestT[0]; Xb[1] += bestT[1]; Xb[2] += bestT[2];
                if (Xb[2] <= 1e-6) continue;
                pa0 = imgs[i].fx * X[0] / X[2] + imgs[i].cx - ax;
                pa1 = imgs[i].fy * X[1] / X[2] + imgs[i].cy - ay;
                pb0 = imgs[j].fx * Xb[0] / Xb[2] + imgs[j].cx - bx;
                pb1 = imgs[j].fy * Xb[1] / Xb[2] + imgs[j].cy - by;
                if (pa0 * pa0 + pa1 * pa1 > 36.0 || pb0 * pb0 + pb1 * pb1 > 36.0) continue;
                m3_mulv(bestR, X, RX);
                na = sqrt(RX[0] * RX[0] + RX[1] * RX[1] + RX[2] * RX[2]);
                nb = sqrt(Xb[0] * Xb[0] + Xb[1] * Xb[1] + Xb[2] * Xb[2]);
                if (na < 1e-9 || nb < 1e-9) continue;
                cs = p3n_clampd((RX[0] * Xb[0] + RX[1] * Xb[1] + RX[2] * Xb[2]) / (na * nb), -1.0, 1.0);
                ang = acos(cs) * 180.0 / M_PI;
                if (ang < 0.7) continue;
                gka[ngood] = bma[k]; gkb[ngood] = bmb[k]; ngood++;
            }
            if (ngood >= 10) p3n_refine_pair_pose((P3NImage*)imgs, i, j, gka, gkb, ngood, bestR, bestT);
            if (ngood >= 8) {
                int extra = p3n_guided_match(&imgs[i], &imgs[j], bestR, bestT, gka + ngood, gkb + ngood, 400, bestMode);
                ngood += extra;
            }
            if (ngood >= 8) {
                out->valid = 1; out->pose_ok = 1; out->nm = bestNm; out->ngood = ngood; out->mode = bestMode;
                out->ka = gka; out->kb = gkb;
                memcpy(out->F, bestF, sizeof(out->F));
                memcpy(out->R, bestR, sizeof(out->R));
                memcpy(out->t, bestT, sizeof(out->t));
                return;
            }
        }
        free(gka); free(gkb);
    }
    /* 弱配对（近纯旋转/近平面退化）：用单应 RANSAC 验证匹配（平面场景稳健），供后续 PnP 注册使用 */
    if (weakMk >= 18) {
        double* wx = (double*)p3n_alloc(sizeof(double) * (size_t)weakMk);
        double* wy = (double*)p3n_alloc(sizeof(double) * (size_t)weakMk);
        double* wu = (double*)p3n_alloc(sizeof(double) * (size_t)weakMk);
        double* wv = (double*)p3n_alloc(sizeof(double) * (size_t)weakMk);
        int* inlH = (int*)p3n_alloc(sizeof(int) * (size_t)weakMk);
        if (wx && wy && wu && wv && inlH) {
            int nh = 0, q = 0;
            double fAvg = 0.5 * (imgs[i].fx + imgs[j].fx);
            for (k = 0; k < weakMk; k++) {
                wx[k] = imgs[i].feat[wma[k]].x; wy[k] = imgs[i].feat[wma[k]].y;
                wu[k] = imgs[j].feat[wmb[k]].x; wv[k] = imgs[j].feat[wmb[k]].y;
            }
            nh = p3n_ransac_H(wx, wy, wu, wv, weakMk, 4.0, fAvg, inlH, &nh);
            if (nh >= 16) {
                int* gka = (int*)p3n_alloc(sizeof(int) * (size_t)nh);
                int* gkb = (int*)p3n_alloc(sizeof(int) * (size_t)nh);
                if (gka && gkb) {
                    for (k = 0; k < nh; k++) { gka[k] = wma[inlH[k]]; gkb[k] = wmb[inlH[k]]; }
                    out->valid = 1; out->pose_ok = 0; out->nm = weakNm; out->ngood = nh; out->mode = weakMode;
                    out->ka = gka; out->kb = gkb;
                    memcpy(out->F, weakF, sizeof(out->F));
                    m3_identity(out->R); out->t[0] = out->t[1] = out->t[2] = 0;
                    free(wx); free(wy); free(wu); free(wv); free(inlH);
                    return;
                }
                free(gka); free(gkb);
            }
        }
        free(wx); free(wy); free(wu); free(wv); free(inlH);
    }
}

typedef struct { int a, b; } P3NPairTask;
typedef struct { P3NImage* imgs; P3NPairTask* tasks; P3NPairRes* res; } P3NPairJob;
static void p3n_pair_worker(int start, int end, void* ud) {
    P3NPairJob* job = (P3NPairJob*)ud;
    int t;
    for (t = start; t < end; t++) {
        p3n_solve_pair(job->imgs, job->tasks[t].a, job->tasks[t].b, &job->res[t]);
    }
}


/* 增量式 SfM（原地更新 imgs 位姿与生成 pts 数组）。返回成功标志与统计 */
static int p3n_run_sfm(P3NImage* imgs, int nimg, P3NPoint** out_pts, int* out_npts,
                       double work_f, double work_cx, double work_cy,
                       P3NCtx* ctx, P3NSfmOut* so) {
    P3NPair* pairs = NULL;
    int npairs = 0, pairCap = 0;
    int totalKp = 0, i, j, k;
    int* imgOff = NULL;
    int* parent = NULL, *rank = NULL;
    int* trackOfGkp = NULL;
    int* tImg = NULL, *tKp = NULL, *tStart = NULL, *tPid = NULL;
    int nTracks = 0, totalObs = 0;
    int* imgTrackStart = NULL, *imgTrackList = NULL;
    int** kpPt = NULL;
    P3NPoint* pts = NULL;
    int npts = 0, ptCap = 0;
    int bestPair = -1, bestScore = 0;
    int* tried = NULL;
    int initA = -1, initB = -1;
    int regCount = 0;
    int rc = 0;
    long pairsTested = 0, pairsValid = 0, matchesTotal = 0, matchesInliers = 0;
    int maxOut = 480;
    int* ma = NULL, *mb = NULL;

    (void)work_f; (void)work_cx; (void)work_cy;
    if (nimg < 3) return 0;
    memset(so, 0, sizeof(*so));
    ma = (int*)p3n_alloc(sizeof(int) * (size_t)maxOut);
    mb = (int*)p3n_alloc(sizeof(int) * (size_t)maxOut);
    imgOff = (int*)p3n_alloc(sizeof(int) * (size_t)(nimg + 1));
    if (!ma || !mb || !imgOff) goto cleanup;
    imgOff[0] = 0;
    for (i = 0; i < nimg; i++) { imgOff[i + 1] = imgOff[i] + imgs[i].nfeat; }
    totalKp = imgOff[nimg];
    parent = (int*)p3n_alloc(sizeof(int) * (size_t)totalKp);
    rank = (int*)p3n_calloc((size_t)totalKp, sizeof(int));
    trackOfGkp = (int*)p3n_alloc(sizeof(int) * (size_t)totalKp);
    if (!parent || !rank || !trackOfGkp) goto cleanup;
    for (i = 0; i < totalKp; i++) { parent[i] = i; trackOfGkp[i] = -1; }

    /* ---------- 1) 配对匹配 + 基础矩阵 RANSAC + 本质矩阵相对位姿（多线程分块并行） ---------- */
    {
        long totalPairs = (long)nimg * (nimg - 1) / 2;
        long donePairs = 0;
        int capPairs = (int)(totalPairs > 0 ? totalPairs : 1);
        int batch = 48, base, ti;
        P3NPairTask* tasks = (P3NPairTask*)p3n_alloc(sizeof(P3NPairTask) * (size_t)capPairs);
        P3NPairRes* pres = (P3NPairRes*)p3n_calloc((size_t)batch, sizeof(P3NPairRes));
        int ntasks = 0;
        if (!tasks || !pres) { free(tasks); free(pres); goto cleanup; }
        for (i = 0; i < nimg; i++) for (j = i + 1; j < nimg; j++) {
            tasks[ntasks].a = i; tasks[ntasks].b = j; ntasks++;
        }
        for (base = 0; base < ntasks; base += batch) {
            int cnt = ntasks - base;
            P3NPairJob job;
            if (cnt > batch) cnt = batch;
            memset(pres, 0, sizeof(P3NPairRes) * (size_t)cnt);
            job.imgs = imgs; job.tasks = tasks + base; job.res = pres;
            p3n_parallel_for(cnt, p3n_pair_worker, &job);
            for (ti = 0; ti < cnt; ti++) {
                int ii = tasks[base + ti].a, jj = tasks[base + ti].b;
                donePairs++;
                pairsTested++;
                if (!pres[ti].valid) continue;
                matchesTotal += pres[ti].nm;
                matchesInliers += pres[ti].ngood;
                if (pres[ti].pose_ok) pairsValid++;
                if (npairs >= pairCap) {
                    int ncap = pairCap ? pairCap * 2 : 64;
                    P3NPair* np = (P3NPair*)realloc(pairs, sizeof(P3NPair) * (size_t)ncap);
                    if (np) { pairs = np; pairCap = ncap; }
                }
                if (npairs < pairCap) {
                    P3NPair* pr = &pairs[npairs];
                    memset(pr, 0, sizeof(*pr));
                    pr->a = ii; pr->b = jj; pr->n = pres[ti].ngood; pr->good = pres[ti].ngood;
                    pr->pose_ok = pres[ti].pose_ok;
                    pr->ka = pres[ti].ka; pr->kb = pres[ti].kb;
                    pres[ti].ka = NULL; pres[ti].kb = NULL;
                    if (pr->ka && pr->kb) {
                        memcpy(pr->F, pres[ti].F, sizeof(pr->F));
                        memcpy(pr->R, pres[ti].R, sizeof(pr->R));
                        memcpy(pr->t, pres[ti].t, sizeof(pr->t));
                        npairs++;
                        if (p3n_dbg()) fprintf(stderr, "[p3n] valid pair %d-%d good=%d mode=%d\n", ii, jj, pres[ti].ngood, pres[ti].mode);
                        if (pr->pose_ok && pr->good > bestScore) { bestScore = pr->good; bestPair = npairs - 1; }
                    } else { free(pr->ka); free(pr->kb); pr->ka = pr->kb = NULL; }
                } else {
                    free(pres[ti].ka); free(pres[ti].kb);
                    pres[ti].ka = pres[ti].kb = NULL;
                }
            }
            {
                char msg[160];
                _snprintf(msg, sizeof(msg), "特征匹配与几何验证 %ld/%ld 对，有效 %ld 对", donePairs, totalPairs, pairsValid);
                msg[sizeof(msg) - 1] = 0;
                p3n_log(ctx, "match", 0.25 + 0.18 * ((double)donePairs / (double)(totalPairs > 0 ? totalPairs : 1)), msg);
            }
            if (p3n_is_cancelled(ctx)) break;
        }
        for (ti = 0; ti < batch; ti++) { free(pres[ti].ka); free(pres[ti].kb); }
        free(tasks); free(pres);
    }
    /* 并查集轨迹合并：先合并位姿可靠配对（pose_ok），再合并弱配对；合并时禁止同图重复观测 */
    {
        uint64_t* ub0 = (uint64_t*)p3n_calloc((size_t)(totalKp > 0 ? totalKp : 1), sizeof(uint64_t));
        uint64_t* ub1 = (uint64_t*)p3n_calloc((size_t)(totalKp > 0 ? totalKp : 1), sizeof(uint64_t));
        if (ub0 && ub1) {
            int pass, pi;
            for (i = 0; i < nimg; i++) {
                for (k = imgOff[i]; k < imgOff[i + 1]; k++) {
                    if (i < 64) ub0[k] = 1ULL << i;
                    else if (i < 128) ub1[k] = 1ULL << (i - 64);
                }
            }
            for (pass = 0; pass < 1; pass++) {
                for (pi = 0; pi < npairs; pi++) {
                    P3NPair* pr = &pairs[pi];
                    if (!pr->pose_ok) continue;
                    for (k = 0; k < pr->n; k++) {
                        p3n_uf_union2(parent, rank, ub0, ub1, imgOff[pr->a] + pr->ka[k], imgOff[pr->b] + pr->kb[k]);
                    }
                }
            }
        }
        free(ub0); free(ub1);
    }
    if (p3n_is_cancelled(ctx)) goto cleanup;
    if (bestPair < 0 || npairs < 1) goto cleanup;
    /* 初始配对选择：优先选配对图中最大连通分量内质量最高的一对，避免困在小分量 */
    {
        int dsu[64], compSize[64], bestComp = -1, bestCompSize = -1, pi;
        int bi = bestPair, bestG = -1;
        for (i = 0; i < nimg && i < 64; i++) { dsu[i] = i; compSize[i] = 1; }
        for (pi = 0; pi < npairs; pi++) {
            int a = pairs[pi].a, b = pairs[pi].b;
            if (a >= 64 || b >= 64) continue;
            while (dsu[a] != a) { dsu[a] = dsu[dsu[a]]; a = dsu[a]; }
            while (dsu[b] != b) { dsu[b] = dsu[dsu[b]]; b = dsu[b]; }
            if (a != b) { dsu[b] = a; compSize[a] += compSize[b]; }
        }
        for (i = 0; i < nimg && i < 64; i++) {
            int r = i;
            while (dsu[r] != r) r = dsu[r];
            if (r == i && compSize[r] > bestCompSize) { bestCompSize = compSize[r]; bestComp = r; }
        }
        if (bestComp >= 0) {
            for (pi = 0; pi < npairs; pi++) {
                int a = pairs[pi].a, r = a;
                if (a >= 64) continue;
                while (dsu[r] != r) r = dsu[r];
                if (r != bestComp) continue;
                if (!pairs[pi].pose_ok) continue;
                if (pairs[pi].good > bestG) { bestG = pairs[pi].good; bi = pi; }
            }
            bestPair = bi;
        }
    }
    initA = pairs[bestPair].a; initB = pairs[bestPair].b;

    /* ---------- 2) 轨迹（并查集） ---------- */
    {
        int* cnt = (int*)p3n_calloc((size_t)totalKp, sizeof(int));
        int* rootToTid = (int*)p3n_alloc(sizeof(int) * (size_t)totalKp);
        int obsTotal = 0;
        if (!cnt || !rootToTid) { free(cnt); free(rootToTid); goto cleanup; }
        for (i = 0; i < totalKp; i++) rootToTid[i] = -1;
        for (i = 0; i < totalKp; i++) {
            int r = p3n_uf_find(parent, i);
            parent[i] = r;
            cnt[r]++;
        }
        nTracks = 0;
        for (i = 0; i < totalKp; i++) {
            if (cnt[i] >= 2) { rootToTid[i] = nTracks++; obsTotal += cnt[i]; }
        }
        if (nTracks <= 0) { free(cnt); free(rootToTid); goto cleanup; }
        tStart = (int*)p3n_alloc(sizeof(int) * (size_t)(nTracks + 1));
        tImg = (int*)p3n_alloc(sizeof(int) * (size_t)obsTotal);
        tKp = (int*)p3n_alloc(sizeof(int) * (size_t)obsTotal);
        tPid = (int*)p3n_alloc(sizeof(int) * (size_t)nTracks);
        if (!tStart || !tImg || !tKp || !tPid) { free(cnt); free(rootToTid); goto cleanup; }
        {
            int acc = 0, tid;
            for (i = 0; i < totalKp; i++) if (rootToTid[i] >= 0) { tStart[rootToTid[i]] = acc; acc += cnt[i]; }
            tStart[nTracks] = acc;
            /* 填充：需要每轨迹游标；同一轨迹同一图像出现多个关键点时保留第一个（防止错误匹配合并导致轨迹重复观测） */
            {
                int* cur = (int*)p3n_alloc(sizeof(int) * (size_t)nTracks);
                int* oldStart = (int*)p3n_alloc(sizeof(int) * (size_t)(nTracks + 1));
                int* keepN = (int*)p3n_alloc(sizeof(int) * (size_t)nTracks);
                if (!cur || !oldStart || !keepN) { free(cur); free(oldStart); free(keepN); free(cnt); free(rootToTid); goto cleanup; }
                memcpy(oldStart, tStart, sizeof(int) * (size_t)(nTracks + 1));
                for (i = 0; i < nTracks; i++) { cur[i] = tStart[i]; tPid[i] = -1; }
                for (i = 0; i < nimg; i++) {
                    for (k = 0; k < imgs[i].nfeat; k++) {
                        int g = imgOff[i] + k;
                        int r = parent[g];
                        tid = rootToTid[r];
                        if (tid >= 0) {
                            int pos;
                            if (cur[tid] > oldStart[tid] && tImg[cur[tid] - 1] == i) continue;
                            pos = cur[tid]++;
                            tImg[pos] = i;
                            tKp[pos] = k;
                            trackOfGkp[g] = tid;
                        }
                    }
                }
                {
                    int wi = 0;
                    for (i = 0; i < nTracks; i++) keepN[i] = cur[i] - oldStart[i];
                    for (tid = 0; tid < nTracks; tid++) {
                        int q;
                        tStart[tid] = wi;
                        for (q = 0; q < keepN[tid]; q++) {
                            tImg[wi] = tImg[oldStart[tid] + q];
                            tKp[wi] = tKp[oldStart[tid] + q];
                            wi++;
                        }
                    }
                    tStart[nTracks] = wi;
                    totalObs = wi;
                }
                free(cur); free(oldStart); free(keepN);
            }
        }
        free(cnt); free(rootToTid);
        /* 每图像观测到的轨迹列表 */
        imgTrackStart = (int*)p3n_alloc(sizeof(int) * (size_t)(nimg + 1));
        imgTrackList = (int*)p3n_alloc(sizeof(int) * (size_t)totalObs);
        if (!imgTrackStart || !imgTrackList) goto cleanup;
        {
            int* icnt = (int*)p3n_calloc((size_t)nimg, sizeof(int));
            int acc = 0;
            if (!icnt) goto cleanup;
            for (i = 0; i < totalObs; i++) icnt[tImg[i]]++;
            for (i = 0; i < nimg; i++) { imgTrackStart[i] = acc; acc += icnt[i]; }
            imgTrackStart[nimg] = acc;
            {
                int* cur = (int*)p3n_alloc(sizeof(int) * (size_t)nimg);
                if (!cur) { free(icnt); goto cleanup; }
                for (i = 0; i < nimg; i++) cur[i] = imgTrackStart[i];
                for (i = 0; i < nTracks; i++) {
                    for (k = tStart[i]; k < tStart[i + 1]; k++) {
                        int im = tImg[k];
                        imgTrackList[cur[im]++] = i;
                    }
                }
                free(cur);
            }
            free(icnt);
        }
    }

    /* ---------- 3) 初始化：初始对 + 初始点 ---------- */
    kpPt = (int**)p3n_calloc((size_t)nimg, sizeof(int*));
    if (!kpPt) goto cleanup;
    for (i = 0; i < nimg; i++) {
        kpPt[i] = (int*)p3n_alloc(sizeof(int) * (size_t)(imgs[i].nfeat > 0 ? imgs[i].nfeat : 1));
        if (!kpPt[i]) goto cleanup;
        for (k = 0; k < imgs[i].nfeat; k++) kpPt[i][k] = -1;
    }
    ptCap = 2048;
    pts = (P3NPoint*)p3n_calloc((size_t)ptCap, sizeof(P3NPoint));
    tried = (int*)p3n_calloc((size_t)nimg, sizeof(int));
    if (!pts || !tried) goto cleanup;
    /* ---------- 3) 全局位姿求解：基于已验证配对相对位姿的旋转平均 + 平移方向最小二乘 ---------- */
    {
        int dsu[128], deg[128], compId[128], nComp = 0, bestComp = -1, bestSize = -1;
        int ci, pi, k2;
        char* puse = NULL;
        for (ci = 0; ci < nimg && ci < 128; ci++) { dsu[ci] = ci; deg[ci] = 0; compId[ci] = -1; }
        for (pi = 0; pi < npairs; pi++) {
            P3NPair* pr = &pairs[pi];
            int a, b;
            if (!pr->pose_ok) continue;
            a = pr->a; b = pr->b;
            if (a >= 128 || b >= 128) continue;
            deg[a]++; deg[b]++;
            {
                int ra = a, rb = b;
                while (dsu[ra] != ra) ra = dsu[ra];
                while (dsu[rb] != rb) rb = dsu[rb];
                if (ra != rb) dsu[rb] = ra;
            }
        }
        for (ci = 0; ci < nimg && ci < 128; ci++) {
            int r = ci, sz = 0, cj2;
            while (dsu[r] != r) r = dsu[r];
            if (deg[ci] <= 0) continue;
            for (cj2 = 0; cj2 < nimg && cj2 < 128; cj2++) {
                int r2 = cj2;
                if (deg[cj2] <= 0) continue;
                while (dsu[r2] != r2) r2 = dsu[r2];
                if (r2 == r) sz++;
            }
            (void)sz;
            if (r == ci) {
                int sz2 = 0;
                for (cj2 = 0; cj2 < nimg && cj2 < 128; cj2++) {
                    int r2 = cj2;
                    if (deg[cj2] <= 0) continue;
                    while (dsu[r2] != r2) r2 = dsu[r2];
                    if (r2 == ci) sz2++;
                }
                if (sz2 > bestSize) { bestSize = sz2; bestComp = ci; }
            }
        }
        if (bestComp < 0 || bestSize < 2) goto cleanup;
        nComp = 0;
        for (ci = 0; ci < nimg && ci < 128; ci++) {
            int r = ci;
            if (deg[ci] <= 0) continue;
            while (dsu[r] != r) r = dsu[r];
            if (r == bestComp) { compId[ci] = 1; nComp++; }
        }
        if (nComp < 2) goto cleanup;
        /* 旋转图：选度数最大的相机为锚点，弦距离平均（加权）迭代 */
        {
            int anchor = -1, bestDeg = -1;
            double Rc[128][9];
            int use2[128];
            for (ci = 0; ci < nimg && ci < 128; ci++) {
                m3_identity(Rc[ci]);
                if (compId[ci] && deg[ci] > bestDeg) { bestDeg = deg[ci]; anchor = ci; }
            }
            if (anchor < 0) goto cleanup;
            puse = (char*)p3n_calloc((size_t)(npairs > 0 ? npairs : 1), 1);
            if (!puse) goto cleanup;
            for (pi = 0; pi < npairs; pi++) puse[pi] = pairs[pi].pose_ok ? 1 : 0;
            {
                int sweep;
                /* 先用全部 pose 配对做旋转平均，再剔除不一致配对重算 */
                int pass;
                for (pass = 0; pass < 2; pass++) {
                    for (ci = 0; ci < nimg && ci < 128; ci++) m3_identity(Rc[ci]);
                    for (sweep = 0; sweep < 60; sweep++) {
                        double maxDelta = 0;
                        for (ci = 0; ci < nimg && ci < 128; ci++) {
                            double S[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 }, W = 0, Rnew[9], U[9], Sv[3], V[9], Vt[9];
                            double d;
                            int j;
                            if (!compId[ci] || ci == anchor) continue;
                            for (pi = 0; pi < npairs; pi++) {
                                P3NPair* pr = &pairs[pi];
                                double wgt;
                                if (!puse[pi]) continue;
                                if (pr->a >= 128 || pr->b >= 128 || !compId[pr->a] || !compId[pr->b]) continue;
                                wgt = 1.0 + (double)pr->good * 0.001;
                                if (pr->a == ci) {
                                    double T[9];
                                    /* R_a = R_ab^T R_b */
                                    for (j = 0; j < 9; j++) T[j] = (j % 3 == 0) ? pr->R[j] : pr->R[j];
                                    {
                                        double Rt[9];
                                        Rt[0] = pr->R[0]; Rt[1] = pr->R[3]; Rt[2] = pr->R[6];
                                        Rt[3] = pr->R[1]; Rt[4] = pr->R[4]; Rt[5] = pr->R[7];
                                        Rt[6] = pr->R[2]; Rt[7] = pr->R[5]; Rt[8] = pr->R[8];
                                        m3_mul(Rt, Rc[pr->b], T);
                                        for (j = 0; j < 9; j++) S[j] += wgt * T[j];
                                    }
                                } else if (pr->b == ci) {
                                    double T[9];
                                    m3_mul(pr->R, Rc[pr->a], T);
                                    for (j = 0; j < 9; j++) S[j] += wgt * T[j];
                                } else continue;
                                W += wgt;
                            }
                            if (W < 1e-9) continue;
                            for (j = 0; j < 9; j++) S[j] /= W;
                            p3n_svd3(S, U, Sv, V);
                            for (j = 0; j < 3; j++) { Vt[0 * 3 + j] = V[j * 3 + 0]; Vt[1 * 3 + j] = V[j * 3 + 1]; Vt[2 * 3 + j] = V[j * 3 + 2]; }
                            m3_mul(U, Vt, Rnew);
                            if (m3_det(Rnew) < 0) {
                                double D2[9] = { 1, 0, 0, 0, 1, 0, 0, 0, -1 }, Tmp[9];
                                m3_mul(Vt, D2, Tmp);
                                m3_mul(U, Tmp, Rnew);
                            }
                            d = 0;
                            for (j = 0; j < 9; j++) d += fabs(Rnew[j] - Rc[ci][j]);
                            if (d > maxDelta) maxDelta = d;
                            memcpy(Rc[ci], Rnew, sizeof(Rnew));
                        }
                        if (maxDelta < 1e-6) break;
                    }
                    if (pass == 0) {
                        /* 剔除与平均旋转严重不一致的配对（>25°） */
                        for (pi = 0; pi < npairs; pi++) {
                            P3NPair* pr = &pairs[pi];
                            double T[9], tr, ang;
                            if (!puse[pi]) continue;
                            if (pr->a >= 128 || pr->b >= 128 || !compId[pr->a] || !compId[pr->b]) { puse[pi] = 0; continue; }
                            m3_mul(pr->R, Rc[pr->a], T);
                            {
                                double Dm[9];
                                int r2, c2;
                                for (r2 = 0; r2 < 3; r2++) for (c2 = 0; c2 < 3; c2++) Dm[r2 * 3 + c2] = T[r2 * 3 + c2] - Rc[pr->b][r2 * 3 + c2];
                                tr = 0;
                                for (r2 = 0; r2 < 9; r2++) tr += Dm[r2] * Dm[r2];
                            }
                            ang = sqrt(tr);
                            if (ang > 0.90) puse[pi] = 0;
                        }
                    }
                }
                /* 剔除与锚点不连通（或孤立）的相机：其全局位姿不可信，撤销后交由增量 PnP 重新注册 */
                {
                    int reach[128], stack[128], sp = 0, iso = 0;
                    for (ci = 0; ci < nimg && ci < 128; ci++) reach[ci] = 0;
                    reach[anchor] = 1; stack[sp++] = anchor;
                    while (sp > 0) {
                        int cur = stack[--sp], pi2;
                        for (pi2 = 0; pi2 < npairs; pi2++) {
                            P3NPair* pr = &pairs[pi2];
                            int other;
                            if (!puse[pi2] || pr->a >= 128 || pr->b >= 128) continue;
                            if (!compId[pr->a] || !compId[pr->b]) continue;
                            if (pr->a == cur) other = pr->b;
                            else if (pr->b == cur) other = pr->a;
                            else continue;
                            if (!reach[other]) { reach[other] = 1; stack[sp++] = other; }
                        }
                    }
                    for (ci = 0; ci < nimg && ci < 128; ci++) {
                        if (compId[ci] && !reach[ci]) { compId[ci] = 0; iso++; }
                    }
                    if (iso > 0) {
                        nComp = 0;
                        for (ci = 0; ci < nimg && ci < 128; ci++) if (compId[ci]) nComp++;
                        if (p3n_dbg()) fprintf(stderr, "[glob] disconnected cams removed=%d remain=%d\n", iso, nComp);
                        if (nComp < 2) goto cleanup;
                    }
                }
                for (ci = 0; ci < nimg && ci < 128; ci++) {
                    if (!compId[ci]) continue;
                    memcpy(imgs[ci].R, Rc[ci], sizeof(imgs[ci].R));
                    imgs[ci].registered = 1;
                }
                if (p3n_dbg()) {
                    int usedP = 0;
                    for (pi = 0; pi < npairs; pi++) if (puse[pi]) usedP++;
                    fprintf(stderr, "[glob] nComp=%d anchor=%d usedPosePairs=%d\n", nComp, anchor, usedP);
                }
            }
            /* 平移/尺度：C_b - C_a = s_p * v_p，锚点 C=0，首对尺度固定 1 */
            {
                int vidx[128], ncVar = 0, nP = 0, firstP = -1, pidx[256];
                int D, k3, a, b, r2, c2;
                double* ATA = NULL, *rhs = NULL, *sol = NULL;
                for (ci = 0; ci < nimg && ci < 128; ci++) {
                    if (compId[ci] && ci != anchor) vidx[ci] = ncVar++;
                    else vidx[ci] = -1;
                }
                for (pi = 0; pi < npairs && pi < 256; pi++) {
                    P3NPair* pr = &pairs[pi];
                    pidx[pi] = -1;
                    if (!puse[pi] || pr->a >= 128 || pr->b >= 128 || !compId[pr->a] || !compId[pr->b]) continue;
                    if (firstP < 0) { firstP = pi; continue; }
                    pidx[pi] = nP++;
                }
                D = ncVar * 3;
                (void)nP; (void)firstP; (void)pidx;
                if (D > 0 && D < 600) {
                    ATA = (double*)p3n_calloc((size_t)D * D, sizeof(double));
                    rhs = (double*)p3n_calloc((size_t)D, sizeof(double));
                    sol = (double*)p3n_calloc((size_t)D, sizeof(double));
                }
                if (ATA && rhs && sol) {
                    /* 单位基线传播（s_p=1）：先得到一致的相机中心初值，再由全局 BA 用真实观测修正尺度 */
                    for (pi = 0; pi < npairs && pi < 256; pi++) {
                        P3NPair* pr = &pairs[pi];
                        double v[3], Rtmp[3], coef[600], wgt;
                        int rowi;
                        if (!puse[pi] || pr->a >= 128 || pr->b >= 128 || !compId[pr->a] || !compId[pr->b]) continue;
                        m3_mulvt((double*)pr->R, pr->t, Rtmp);
                        m3_mulvt(imgs[pr->a].R, Rtmp, v);
                        v[0] = -v[0]; v[1] = -v[1]; v[2] = -v[2];
                        wgt = 1.0 + (double)pr->good * 0.0005;
                        for (rowi = 0; rowi < 3; rowi++) {
                            double rv2 = v[rowi];
                            for (k3 = 0; k3 < D; k3++) coef[k3] = 0;
                            if (vidx[pr->b] >= 0) coef[vidx[pr->b] * 3 + rowi] += 1.0;
                            if (vidx[pr->a] >= 0) coef[vidx[pr->a] * 3 + rowi] -= 1.0;
                            for (r2 = 0; r2 < D; r2++) if (coef[r2] != 0) {
                                rhs[r2] += wgt * coef[r2] * rv2;
                                for (c2 = 0; c2 < D; c2++) if (coef[c2] != 0) ATA[r2 * D + c2] += wgt * coef[r2] * coef[c2];
                            }
                        }
                    }
                    /* 轻微正则避免数值奇异 */
                    for (k3 = 0; k3 < D; k3++) ATA[k3 * D + k3] += 1e-6;
                    if (p3n_dbg()) {
                        int q8;
                        fprintf(stderr, "[glob] D=%d ncVar=%d nP=%d firstP=%d used=", D, ncVar, nP, firstP);
                        for (q8 = 0; q8 < npairs && q8 < 64; q8++) if (puse[q8]) fprintf(stderr, "%d-%d,", pairs[q8].a, pairs[q8].b);
                        fprintf(stderr, "\n");
                    }
                    if (p3n_chol_solve(ATA, rhs, D, sol)) {
                        for (ci = 0; ci < nimg && ci < 128; ci++) {
                            if (!compId[ci]) continue;
                            if (vidx[ci] >= 0) {
                                imgs[ci].C[0] = sol[vidx[ci] * 3];
                                imgs[ci].C[1] = sol[vidx[ci] * 3 + 1];
                                imgs[ci].C[2] = sol[vidx[ci] * 3 + 2];
                            } else {
                                imgs[ci].C[0] = imgs[ci].C[1] = imgs[ci].C[2] = 0;
                            }
                        }
                    } else {
                        for (ci = 0; ci < nimg && ci < 128; ci++) {
                            if (compId[ci]) imgs[ci].C[0] = imgs[ci].C[1] = imgs[ci].C[2] = 0;
                        }
                    }
                    for (ci = 0; ci < nimg && ci < 128; ci++) {
                        if (!compId[ci]) continue;
                        {
                            double tc[3];
                            m3_mulv(imgs[ci].R, imgs[ci].C, tc);
                            imgs[ci].t[0] = -tc[0]; imgs[ci].t[1] = -tc[1]; imgs[ci].t[2] = -tc[2];
                        }
                    }
                }
                free(ATA); free(rhs); free(sol);
            }
            /* 锚点 + 第二相机用于 BA 固定规范 */
            if (p3n_dbg()) {
                int q9;
                for (q9 = 0; q9 < nimg; q9++) if (compId[q9]) {
                    fprintf(stderr, "[glob] cam %d C=(%.2f,%.2f,%.2f) det=%.2f\n", q9, imgs[q9].C[0], imgs[q9].C[1], imgs[q9].C[2], m3_det(imgs[q9].R));
                }
            }
            initA = anchor;
            initB = -1;
            for (ci = 0; ci < nimg && ci < 128; ci++) if (compId[ci] && ci != anchor) { initB = ci; break; }
            if (initB < 0) goto cleanup;
            regCount = nComp;
            /* 轨迹三角化：所有已注册分量内轨迹 */
            {
            int nAtt = 0, nOk = 0;
            for (k2 = 0; k2 < nTracks; k2++) {
                int s0 = tStart[k2], s1 = tStart[k2 + 1], q4, on4 = 0, oi4[16], okp4[16], keep4[16], kept4 = 0;
                double X4[3], err4, par4;
                if (tPid[k2] >= 0) continue;
                for (q4 = s0; q4 < s1 && on4 < 16; q4++) {
                    int im4 = tImg[q4];
                    if (im4 >= 0 && im4 < nimg && compId[im4] && kpPt[im4][tKp[q4]] < 0) {
                        oi4[on4] = im4; okp4[on4] = tKp[q4]; on4++;
                    }
                }
                if (on4 < 2) continue;
                nAtt++;
                if (p3n_tri_track(imgs, oi4, okp4, on4, X4, keep4, &err4, &par4, &kept4) && err4 < 4.0 && par4 > 1.0 && kept4 >= 2) {
                    nOk++;
                    P3NPoint* P4;
                    int q5;
                    if (npts >= ptCap) {
                        int ncap = ptCap * 2;
                        P3NPoint* np = (P3NPoint*)realloc(pts, sizeof(P3NPoint) * (size_t)ncap);
                        if (!np) break;
                        pts = np; ptCap = ncap;
                    }
                    P4 = &pts[npts];
                    memset(P4, 0, sizeof(*P4));
                    memcpy(P4->X, X4, sizeof(X4));
                    {
                        int fk = -1;
                        for (q5 = 0; q5 < on4; q5++) if (keep4[q5]) { fk = okp4[q5]; p3n_sample_rgb(&imgs[oi4[q5]], imgs[oi4[q5]].feat[fk].x, imgs[oi4[q5]].feat[fk].y, P4->col); break; }
                    }
                    P4->n = 0;
                    for (q5 = 0; q5 < on4 && P4->n < 16; q5++) {
                        if (!keep4[q5]) continue;
                        P4->img[P4->n] = oi4[q5]; P4->kp[P4->n] = okp4[q5];
                        kpPt[oi4[q5]][okp4[q5]] = npts;
                        P4->n++;
                    }
                    P4->alive = 1;
                    tPid[k2] = npts;
                    npts++;
                }
            }
            if (p3n_dbg()) fprintf(stderr, "[glob] tracks=%d attempted=%d ok=%d npts=%d\n", nTracks, nAtt, nOk, npts);
            }
            /* 全局 BA 精化（固定锚点/第二相机规范） */
            if (npts >= 12) {
                double rmse0 = 0;
                p3n_bundle_adjust(imgs, nimg, pts, npts, initA, -1, 40, &rmse0);
                if (p3n_dbg()) fprintf(stderr, "[p3n] global init comp=%d npts=%d ba_rmse=%.3f\n", nComp, npts, rmse0);
            }
        }
        free(puse);
    }
    if (p3n_dbg()) fprintf(stderr, "[p3n] init pair %d-%d npts=%d regcount=%d\n", initA, initB, npts, regCount);
    if (npts < 12) goto cleanup;
    p3n_log(ctx, "sfm", 0.46, "初始相机对已建立，开始增量式 SfM…");

    /* ---------- 4) 增量式注册 + 三角化 + BA ---------- */
    for (;;) {
        int bestImg = -1, bestCorr = 0;
        P3NC2D3D* cs = NULL;
        int* bestTracks = NULL;
        int nBestTracks = 0;
        int tcount, ti;
        if (p3n_is_cancelled(ctx)) goto cleanup;
        if (regCount >= nimg) break;
        /* 选对应最多的未注册图像；若所有图像对应不足，则用已注册图像的已验证配对链式初始化 */
        {
            int corrCnt[128];
            int pi;
            int usedChain = 0, chainR = -1;
            const P3NPair* chainPr = NULL;
            bestImg = -1; bestCorr = 0;
            for (i = 0; i < nimg && i < 128; i++) corrCnt[i] = 0;
            /* 用已注册图像特征上的 3D 点 + 两两配对匹配，直接构造 2D-3D 对应计数（不依赖弱配对合并轨迹） */
            for (pi = 0; pi < npairs; pi++) {
                const P3NPair* pr = &pairs[pi];
                int u = -1, r = -1;
                if (!imgs[pr->a].registered && imgs[pr->b].registered) { u = pr->a; r = pr->b; }
                else if (!imgs[pr->b].registered && imgs[pr->a].registered) { u = pr->b; r = pr->a; }
                if (u < 0 || u >= 128) continue;
                for (k = 0; k < pr->n; k++) {
                    int kr = (u == pr->a) ? pr->kb[k] : pr->ka[k];
                    int pid = kpPt[r][kr];
                    if (pid >= 0 && pid < npts && pts[pid].alive) corrCnt[u]++;
                }
            }
            for (i = 0; i < nimg && i < 128; i++) {
                if (imgs[i].registered || tried[i]) continue;
                if (corrCnt[i] > bestCorr) { bestCorr = corrCnt[i]; bestImg = i; }
            }
            if (bestImg < 0 || bestCorr < 6) {
                int bestScore = -1;
                for (pi = 0; pi < npairs; pi++) {
                    const P3NPair* pr = &pairs[pi];
                    int u = -1, r = -1;
                    if (!pr->pose_ok) continue;
                    if (!imgs[pr->a].registered && imgs[pr->b].registered && !tried[pr->a]) { u = pr->a; r = pr->b; }
                    else if (!imgs[pr->b].registered && imgs[pr->a].registered && !tried[pr->b]) { u = pr->b; r = pr->a; }
                    if (u < 0 || u >= 128) continue;
                    {
                        int score = pr->good + (u < 128 ? corrCnt[u] * 500 : 0);
                        if (score > bestScore) { bestScore = score; bestImg = u; chainR = r; chainPr = pr; usedChain = 1; }
                    }
                }
                if (!usedChain) break;
            }
            {
                int m = 0, capCs = bestCorr > 0 ? bestCorr : 1;
                cs = (P3NC2D3D*)p3n_alloc(sizeof(P3NC2D3D) * (size_t)capCs);
                if (!cs) break;
                {
                    int pass;
                    for (pass = 0; pass < 2; pass++) {
                        for (pi = 0; pi < npairs && m < capCs; pi++) {
                            const P3NPair* pr = &pairs[pi];
                            int r = -1;
                            if ((pass == 0) != (pr->pose_ok != 0)) continue;
                            if (pr->a == bestImg && imgs[pr->b].registered) r = pr->b;
                            else if (pr->b == bestImg && imgs[pr->a].registered) r = pr->a;
                            if (r < 0) continue;
                            for (k = 0; k < pr->n && m < capCs; k++) {
                                int ku = (pr->a == bestImg) ? pr->ka[k] : pr->kb[k];
                                int kr = (pr->a == bestImg) ? pr->kb[k] : pr->ka[k];
                                int pid = kpPt[r][kr];
                                if (pid < 0 || pid >= npts || !pts[pid].alive) continue;
                                cs[m].X[0] = pts[pid].X[0]; cs[m].X[1] = pts[pid].X[1]; cs[m].X[2] = pts[pid].X[2];
                                cs[m].u = imgs[bestImg].feat[ku].x; cs[m].v = imgs[bestImg].feat[ku].y;
                                if ((p3n_dbg() & 64) && m < 8) {
                                    double e2 = p3n_reproj_err2(&imgs[r], imgs[r].R, imgs[r].t, pts[pid].X, imgs[r].feat[kr].x, imgs[r].feat[kr].y);
                                    fprintf(stderr, "[cs] img=%d r=%d pair=%d-%d pose=%d pid=%d rr=%.1f X=(%.1f,%.1f,%.1f) uv=(%.0f,%.0f) featR=(%.0f,%.0f)\n", bestImg, r, pr->a, pr->b, pr->pose_ok, pid, sqrt(e2), pts[pid].X[0], pts[pid].X[1], pts[pid].X[2], imgs[bestImg].feat[ku].x, imgs[bestImg].feat[ku].y, imgs[r].feat[kr].x, imgs[r].feat[kr].y);
                                }
                                m++;
                            }
                        }
                    }
                }
                bestCorr = m;
                {
                    double Rnew[9], tnew[3];
                    if (usedChain) {
                        if (!p3n_chain_pose(imgs, chainR, bestImg, chainPr, cs, bestCorr, pts, npts, Rnew, tnew)) {
                            free(cs); tried[bestImg] = 1; continue;
                        }
                        if (bestCorr >= 6) p3n_pose_refine_lm(cs, bestCorr, imgs[bestImg].fx, imgs[bestImg].cx, imgs[bestImg].cy, Rnew, tnew, 20);
                    } else {
                        int* inlIdx = NULL;
                        int ninl = 0;
                        if (bestCorr >= 6) {
                            inlIdx = (int*)p3n_alloc(sizeof(int) * (size_t)bestCorr);
                            if (!inlIdx) { free(cs); break; }
                            ninl = p3n_estimate_pose(cs, bestCorr, &imgs[bestImg], Rnew, tnew, inlIdx);
                            free(inlIdx);
                        }
                        {
                            double Rc[9], tc[3];
                            int nchain = -1;
                            if (bestCorr >= 4 && p3n_chain_pose_refine(imgs, bestImg, pairs, npairs, cs, bestCorr, pts, npts, Rc, tc)) {
                                nchain = p3n_count_pose_inliers(&imgs[bestImg], cs, bestCorr, Rc, tc);
                            }
                            if (p3n_dbg()) fprintf(stderr, "[p3n] reg img=%d corr=%d pnp=%d chaininl=%d\n", bestImg, bestCorr, ninl, nchain);
                            if (ninl < 6 && nchain >= 6) {
                                memcpy(Rnew, Rc, sizeof(Rnew)); memcpy(tnew, tc, sizeof(tnew));
                                ninl = nchain; usedChain = 1;
                            }
                        }
                        if (ninl < 6) {
                            if (p3n_dbg()) fprintf(stderr, "[p3n] reg img=%d fail corr=%d\n", bestImg, bestCorr);
                            free(cs); tried[bestImg] = 1; continue;
                        }
                    }
                    memcpy(imgs[bestImg].R, Rnew, sizeof(Rnew));
                    memcpy(imgs[bestImg].t, tnew, sizeof(tnew));
                    {
                        double C[3];
                        m3_mulvt(Rnew, tnew, C);
                        imgs[bestImg].C[0] = -C[0]; imgs[bestImg].C[1] = -C[1]; imgs[bestImg].C[2] = -C[2];
                    }
                    imgs[bestImg].registered = 1;
                    regCount++;
                    for (ti = 0; ti < nimg; ti++) tried[ti] = 0;
                    if (p3n_dbg()) fprintf(stderr, "[p3n] reg img=%d via %s corr=%d regcount=%d\n", bestImg, usedChain ? "chain" : "pnp", bestCorr, regCount);
                    free(cs);
                }
            }
        }
        nBestTracks = imgTrackStart[bestImg + 1] - imgTrackStart[bestImg];
        bestTracks = (int*)p3n_alloc(sizeof(int) * (size_t)(nBestTracks > 0 ? nBestTracks : 1));
        if (!bestTracks) break;
        for (ti = 0; ti < nBestTracks; ti++) bestTracks[ti] = imgTrackList[imgTrackStart[bestImg] + ti];
        /* 4a) 已有三维点的轨迹：为新图像补充观测（重投影一致时） */
        for (ti = 0; ti < nBestTracks; ti++) {
            int tid = bestTracks[ti];
            int pid = tPid[tid];
            int kp;
            if (pid < 0 || pid >= npts || !pts[pid].alive) continue;
            kp = p3n_find_track_kp(tImg, tKp, tStart[tid], tStart[tid + 1], bestImg);
            if (kp < 0) continue;
            if (kpPt[bestImg][kp] >= 0) continue;
            if (pts[pid].n < 16) {
                double e2 = p3n_reproj_err2(&imgs[bestImg], imgs[bestImg].R, imgs[bestImg].t, pts[pid].X,
                                            imgs[bestImg].feat[kp].x, imgs[bestImg].feat[kp].y);
                if (e2 < 25.0) {
                    pts[pid].img[pts[pid].n] = bestImg;
                    pts[pid].kp[pts[pid].n] = kp;
                    pts[pid].n++;
                    kpPt[bestImg][kp] = pid;
                }
            }
        }
        /* 4b) 新轨迹三角化：包含新图像与至少一张已注册图像 */
        for (ti = 0; ti < nBestTracks; ti++) {
            int tid = bestTracks[ti];
            int s0, s1, q, on = 0, oi[16], okp[16];
            double X[3], err, par;
            if (tPid[tid] >= 0) continue;
            s0 = tStart[tid]; s1 = tStart[tid + 1];
            for (q = s0; q < s1 && on < 16; q++) {
                int im = tImg[q];
                if (imgs[im].registered && kpPt[im][tKp[q]] < 0) {
                    oi[on] = im; okp[on] = tKp[q]; on++;
                }
            }
            if (on < 2) continue;
            {
                int hasNew = 0;
                for (q = 0; q < on; q++) if (oi[q] == bestImg) { hasNew = 1; break; }
                if (!hasNew) continue;
            }
            {
                int keep[16], kept = 0, q2, hasBest = 0, ckp = -1;
                if (p3n_tri_track(imgs, oi, okp, on, X, keep, &err, &par, &kept) && err < 4.0 && par > 1.0 && kept >= 2) {
                    P3NPoint* P;
                    for (q2 = 0; q2 < on; q2++) if (keep[q2] && oi[q2] == bestImg) { hasBest = 1; ckp = okp[q2]; break; }
                    if (!hasBest) continue;
                    if (npts >= ptCap) {
                        int ncap = ptCap * 2;
                        P3NPoint* np = (P3NPoint*)realloc(pts, sizeof(P3NPoint) * (size_t)ncap);
                        if (!np) break;
                        pts = np; ptCap = ncap;
                    }
                    P = &pts[npts];
                    memset(P, 0, sizeof(*P));
                    memcpy(P->X, X, sizeof(X));
                    p3n_sample_rgb(&imgs[bestImg], imgs[bestImg].feat[ckp].x, imgs[bestImg].feat[ckp].y, P->col);
                    P->n = 0;
                    for (q2 = 0; q2 < on && P->n < 16; q2++) {
                        if (!keep[q2]) continue;
                        P->img[P->n] = oi[q2]; P->kp[P->n] = okp[q2];
                        kpPt[oi[q2]][okp[q2]] = npts;
                        P->n++;
                    }
                    P->alive = 1;
                    tPid[tid] = npts;
                    npts++;
                }
            }
        }
        free(bestTracks);
        /* 4c) 光束法平差（固定初始对，Schur 补 LM） */
        {
            double rmse = 0;
            int baIters = regCount < nimg ? 6 : 12;
            if (!getenv("P3N_NOBA")) p3n_bundle_adjust(imgs, nimg, pts, npts, initA, -1, baIters, &rmse);
            if (p3n_dbg()) fprintf(stderr, "[p3n] BA reg=%d npts=%d rmse=%.2f\n", regCount, npts, rmse);
            /* 剔除明显劣化点 */
            for (i = 0; i < npts; i++) {
                P3NPoint* P = &pts[i];
                double maxErr = 0, maxPar = 0;
                int oi[16], okp[16];
                if (!P->alive) continue;
                if (P->n < 2) { P->alive = 0; continue; }
                for (k = 0; k < P->n; k++) {
                    double e2 = p3n_reproj_err2(&imgs[P->img[k]], imgs[P->img[k]].R, imgs[P->img[k]].t, P->X,
                                                imgs[P->img[k]].feat[P->kp[k]].x, imgs[P->img[k]].feat[P->kp[k]].y);
                    double e = sqrt(e2);
                    if (e > maxErr) maxErr = e;
                    oi[k] = P->img[k]; okp[k] = P->kp[k];
                }
                if (maxErr > 9.0) { P->alive = 0; continue; }
                (void)maxPar;
            }
        }
        {
            char msg[160];
            _snprintf(msg, sizeof(msg), "增量 SfM：已配准 %d/%d 张，稀疏点 %d", regCount, nimg, npts);
            msg[sizeof(msg) - 1] = 0;
            p3n_log(ctx, "sfm", 0.46 + 0.18 * ((double)regCount / (double)nimg), msg);
        }
    }
    if (p3n_is_cancelled(ctx)) goto cleanup;
    /* ---------- 5) 最终 BA + 严格过滤 ---------- */
    if (regCount >= 3) {
        double rmse = 0;
        p3n_bundle_adjust(imgs, nimg, pts, npts, initA, -1, 32, &rmse);
        if (p3n_dbg()) fprintf(stderr, "[p3n] final BA1 rmse=%.3f\n", rmse);
    }
    {
        int alive = 0;
        for (i = 0; i < npts; i++) {
            P3NPoint* P = &pts[i];
            double maxErr = 0, maxPar = 0;
            int oi[16], okp[16], on = 0;
            if (!P->alive) continue;
            if (P->n < 2) { P->alive = 0; continue; }
            for (k = 0; k < P->n; k++) {
                double e2 = p3n_reproj_err2(&imgs[P->img[k]], imgs[P->img[k]].R, imgs[P->img[k]].t, P->X,
                                            imgs[P->img[k]].feat[P->kp[k]].x, imgs[P->img[k]].feat[P->kp[k]].y);
                double e = sqrt(e2);
                if (e > maxErr) maxErr = e;
                oi[on] = P->img[k]; okp[on] = P->kp[k]; on++;
            }
            if (maxErr > 5.0) { P->alive = 0; continue; }
            {
                /* 用 reproj 射线夹角估算最大视差 */
                double X[3], err = 0, par = 0;
                memcpy(X, P->X, sizeof(X));
                for (k = 0; k < on; k++) {
                    int a = oi[k];
                    V3 C = v3(imgs[a].C[0], imgs[a].C[1], imgs[a].C[2]);
                    V3 Rv = v3normed(v3sub(v3(X[0], X[1], X[2]), C));
                    int q;
                    for (q = k + 1; q < on; q++) {
                        int b = oi[q];
                        V3 C2 = v3(imgs[b].C[0], imgs[b].C[1], imgs[b].C[2]);
                        V3 Rv2 = v3normed(v3sub(v3(X[0], X[1], X[2]), C2));
                        double cs = p3n_clampd(v3dot(Rv, Rv2), -1.0, 1.0);
                        double ang = acos(cs) * 180.0 / M_PI;
                        if (ang > par) par = ang;
                    }
                }
                (void)err;
                maxPar = par;
            }
            if (maxPar < 1.0) { P->alive = 0; continue; }
            alive++;
        }
        if (alive < 12) goto cleanup;
        /* 剔除极远/离群点（相对相机中心分布中位数 > 7 倍） */
        {
            double cc[3] = { 0, 0, 0 }, med;
            double* ds = (double*)p3n_alloc(sizeof(double) * (size_t)(alive > 0 ? alive : 1));
            int nc = 0, na = 0;
            for (i = 0; i < nimg; i++) if (imgs[i].registered) { cc[0] += imgs[i].C[0]; cc[1] += imgs[i].C[1]; cc[2] += imgs[i].C[2]; nc++; }
            if (nc > 0 && ds) {
                cc[0] /= nc; cc[1] /= nc; cc[2] /= nc;
                for (i = 0; i < npts; i++) if (pts[i].alive) {
                    double dx = pts[i].X[0] - cc[0], dy = pts[i].X[1] - cc[1], dz = pts[i].X[2] - cc[2];
                    ds[na++] = sqrt(dx * dx + dy * dy + dz * dz);
                }
                if (na > 0) {
                    qsort(ds, (size_t)na, sizeof(double), p3n_dbl_cmp);
                    med = p3n_pct(ds, na, 0.5);
                    if (med > 1e-6) {
                        int kept = 0;
                        for (i = 0; i < npts; i++) if (pts[i].alive) {
                            double dx = pts[i].X[0] - cc[0], dy = pts[i].X[1] - cc[1], dz = pts[i].X[2] - cc[2];
                            if (sqrt(dx * dx + dy * dy + dz * dz) > med * 4.5) pts[i].alive = 0;
                            else kept++;
                        }
                        alive = kept;
                    }
                }
            }
            free(ds);
        }
        /* 过滤离群点后再做一轮精化：更干净的观测集合让相机与点进一步收敛 */
        if (regCount >= 3 && alive >= 12 && !getenv("P3N_NOBA")) {
            double rmse2 = 0;
            p3n_bundle_adjust(imgs, nimg, pts, npts, initA, -1, 18, &rmse2);
            if (p3n_dbg()) fprintf(stderr, "[p3n] final BA2 alive=%d rmse=%.3f\n", alive, rmse2);
        }
        so->npts_alive = alive;
    }
    so->registered = regCount;
    so->pairs_tested = (int)pairsTested;
    so->pairs_valid = (int)pairsValid;
    so->matches_total = matchesTotal;
    so->matches_inliers = matchesInliers;
    so->init_a = initA;
    so->init_b = initB;
    so->n_tracks = nTracks;
    *out_pts = pts;
    *out_npts = npts;
    pts = NULL;
    rc = 1;
cleanup:
    if (pairs) {
        for (i = 0; i < npairs; i++) { free(pairs[i].ka); free(pairs[i].kb); }
        free(pairs);
    }
    free(ma); free(mb); free(imgOff); free(parent); free(rank); free(trackOfGkp);
    free(tImg); free(tKp); free(tStart); free(tPid);
    free(imgTrackStart); free(imgTrackList);
    if (kpPt) {
        for (i = 0; i < nimg; i++) free(kpPt[i]);
        free(kpPt);
    }
    free(tried);
    if (pts) free(pts);
    return rc;
}

/* =====================================================================
 * 稠密重建：多视图平面扫描深度 + 体素哈希融合 + 3DGS PLY 导出
 * ===================================================================== */
typedef struct P3NVox {
    uint64_t key;
    double sx, sy, sz;
    float sr, sg, sb;
    float w;
} P3NVox;

typedef struct P3NVoxTable {
    P3NVox* e;
    size_t cap;
    size_t used;
    double voxel;
    double ox, oy, oz;
} P3NVoxTable;

static uint64_t p3n_mix64(uint64_t k) {
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}
static int p3n_vox_init(P3NVoxTable* T, size_t cap, double voxel, double ox, double oy, double oz) {
    memset(T, 0, sizeof(*T));
    T->e = (P3NVox*)p3n_calloc(cap, sizeof(P3NVox));
    if (!T->e) return 0;
    T->cap = cap;
    T->voxel = voxel;
    T->ox = ox; T->oy = oy; T->oz = oz;
    return 1;
}
static void p3n_vox_free(P3NVoxTable* T) {
    if (T) { free(T->e); T->e = NULL; T->cap = T->used = 0; }
}
static P3NVox* p3n_vox_find(P3NVoxTable* T, uint64_t key) {
    size_t mask, i;
    if (!T->e || T->cap == 0) return NULL;
    if (key == 0) return NULL;
    mask = T->cap - 1;
    i = (size_t)(p3n_mix64(key) & mask);
    for (;;) {
        P3NVox* v = &T->e[i];
        if (v->key == 0) return NULL;
        if (v->key == key) return v;
        i = (i + 1) & mask;
    }
}
static int p3n_vox_grow(P3NVoxTable* T) {
    size_t ncap = T->cap * 2, mask, oldcap = T->cap, i;
    P3NVox* ne = (P3NVox*)p3n_calloc(ncap, sizeof(P3NVox));
    if (!ne) return 0;
    mask = ncap - 1;
    for (i = 0; i < oldcap; i++) {
        if (T->e[i].key != 0) {
            size_t j = (size_t)(p3n_mix64(T->e[i].key) & mask);
            while (ne[j].key != 0) j = (j + 1) & mask;
            ne[j] = T->e[i];
        }
    }
    free(T->e);
    T->e = ne; T->cap = ncap;
    return 1;
}
static int p3n_vox_add(P3NVoxTable* T, uint64_t key, double x, double y, double z,
                       double r, double g, double b, double w) {
    size_t mask, i;
    if (key == 0) return 0;
    if ((T->used + 1) * 10 > T->cap * 7) {
        if (!p3n_vox_grow(T)) return 0;
    }
    mask = T->cap - 1;
    i = (size_t)(p3n_mix64(key) & mask);
    for (;;) {
        P3NVox* v = &T->e[i];
        if (v->key == 0) {
            v->key = key;
            v->sx = x * w; v->sy = y * w; v->sz = z * w;
            v->sr = (float)(r * w); v->sg = (float)(g * w); v->sb = (float)(b * w);
            v->w = (float)w;
            T->used++;
            return 1;
        }
        if (v->key == key) {
            v->sx += x * w; v->sy += y * w; v->sz += z * w;
            v->sr += (float)(r * w); v->sg += (float)(g * w); v->sb += (float)(b * w);
            v->w += (float)w;
            return 1;
        }
        i = (i + 1) & mask;
    }
}
static uint64_t p3n_vkey(P3NVoxTable* T, double x, double y, double z) {
    long long ix = (long long)floor((x - T->ox) / T->voxel) + 500000;
    long long iy = (long long)floor((y - T->oy) / T->voxel) + 500000;
    long long iz = (long long)floor((z - T->oz) / T->voxel) + 500000;
    if (ix < 0) ix = 0; if (ix > 1048574) ix = 1048574;
    if (iy < 0) iy = 0; if (iy > 1048574) iy = 1048574;
    if (iz < 0) iz = 0; if (iz > 1048574) iz = 1048574;
    return ((uint64_t)ix) | ((uint64_t)iy << 20) | ((uint64_t)iz << 40);
}

/* 3x3 盒式模糊单平面（原地） */
static void p3n_box3_plane(float* vol, int w, int h, float* tmp) {
    int x, y;
    for (y = 0; y < h; y++) {
        const float* row = vol + (size_t)y * w;
        float* out = tmp + (size_t)y * w;
        for (x = 0; x < w; x++) {
            int x0 = x > 0 ? x - 1 : 0, x1 = x < w - 1 ? x + 1 : w - 1;
            out[x] = (row[x0] + row[x] + row[x1]) * (1.0f / 3.0f);
        }
    }
    for (y = 0; y < h; y++) {
        int y0 = y > 0 ? y - 1 : 0, y1 = y < h - 1 ? y + 1 : h - 1;
        const float* r0 = tmp + (size_t)y0 * w, *r1 = tmp + (size_t)y * w, *r2 = tmp + (size_t)y1 * w;
        float* out = vol + (size_t)y * w;
        for (x = 0; x < w; x++) out[x] = (r0[x] + r1[x] + r2[x]) * (1.0f / 3.0f);
    }
}

static void p3n_sample_bilinear_rgb(const unsigned char* rgb, int w, int h, double u, double v, int out[3]) {
    int x0 = (int)floor(u), y0 = (int)floor(v);
    double fx = u - x0, fy = v - y0;
    int x1 = x0 + 1, y1 = y0 + 1, c;
    if (x0 < 0) { x0 = 0; fx = 0; }
    if (x0 >= w) x0 = w - 1;
    if (x1 < 0) x1 = 0; if (x1 >= w) x1 = w - 1;
    if (y0 < 0) { y0 = 0; fy = 0; }
    if (y0 >= h) y0 = h - 1;
    if (y1 < 0) y1 = 0; if (y1 >= h) y1 = h - 1;
    for (c = 0; c < 3; c++) {
        double p00 = rgb[((size_t)y0 * w + x0) * 3 + c];
        double p10 = rgb[((size_t)y0 * w + x1) * 3 + c];
        double p01 = rgb[((size_t)y1 * w + x0) * 3 + c];
        double p11 = rgb[((size_t)y1 * w + x1) * 3 + c];
        double val = (1 - fy) * ((1 - fx) * p00 + fx * p10) + fy * ((1 - fx) * p01 + fx * p11);
        out[c] = (int)(val + 0.5);
    }
}

/* =====================================================================
 * 稠密重建：多视图平面扫描深度（Census + 颜色 SAD 代价、3x3 盒式聚合、
 * 子像素插值、中值去噪/平面孔洞修补）+ 跨视角深度一致性检查 + 体素加权融合
 * ===================================================================== */
static inline int p3n_popcnt32(uint32_t x) {
#if defined(_MSC_VER)
    return (int)__popcnt(x);
#elif defined(__GNUC__) || defined(__clang__)
    return __builtin_popcount(x);
#else
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    return (int)((((x + (x >> 4)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24);
#endif
}

/* 5x5 Census 变换（24 bit 局部强弱模式）：对曝光/白平衡漂移鲁棒，与颜色 SAD 互补 */
static uint32_t p3n_census5_at(const unsigned char* g, int w, int h, int x, int y) {
    uint32_t c = 0;
    int dx, dy, bit = 0;
    int center = g[(size_t)y * w + x];
    for (dy = -2; dy <= 2; dy++) for (dx = -2; dx <= 2; dx++) {
        int xx, yy;
        if (dx == 0 && dy == 0) continue;
        xx = x + dx; yy = y + dy;
        if (xx < 0) xx = 0; else if (xx >= w) xx = w - 1;
        if (yy < 0) yy = 0; else if (yy >= h) yy = h - 1;
        if (g[(size_t)yy * w + xx] > center) c |= (1u << bit);
        bit++;
    }
    return c;
}
static uint32_t* p3n_census5_map(const unsigned char* g, int w, int h) {
    uint32_t* m = (uint32_t*)p3n_alloc(sizeof(uint32_t) * (size_t)w * (size_t)h);
    int x, y;
    if (!m) return NULL;
    for (y = 0; y < h; y++) for (x = 0; x < w; x++)
        m[(size_t)y * w + x] = p3n_census5_at(g, w, h, x, y);
    return m;
}

typedef struct P3NSweepCtx {
    const P3NImage* ref;
    const P3NImage* nb;
    const uint32_t* cref;
    const uint32_t* cnb;
    double Rnr[9], tnr[3], invKr[9];
    const double* dd;
    int wD, hD;
    float* vol;
} P3NSweepCtx;

/* 平面扫描：对 k0..k1 深度层做单应变换 + bilinear 采样，累加
 *   cost = 0.22 * RGB SAD + Census Hamming（范围外罚 240） */
static void p3n_sweep_levels(int k0, int k1, void* ud) {
    P3NSweepCtx* sc = (P3NSweepCtx*)ud;
    const P3NImage* ref = sc->ref;
    const P3NImage* nb = sc->nb;
    int wD = sc->wD, hD = sc->hD, y, x, k, ii;
    for (k = k0; k < k1; k++) {
        double d = sc->dd[k];
        float* plane = sc->vol + (size_t)k * (size_t)wD * (size_t)hD;
        double A[9], T1[9], H[9];
        for (ii = 0; ii < 9; ii++) A[ii] = d * sc->Rnr[ii];
        A[2] += sc->tnr[0]; A[5] += sc->tnr[1]; A[8] += sc->tnr[2];
        m3_mul(A, sc->invKr, T1);
        H[0] = nb->dfx * T1[0] + nb->dcx * T1[6];
        H[1] = nb->dfx * T1[1] + nb->dcx * T1[7];
        H[2] = nb->dfx * T1[2] + nb->dcx * T1[8];
        H[3] = nb->dfy * T1[3] + nb->dcy * T1[6];
        H[4] = nb->dfy * T1[4] + nb->dcy * T1[7];
        H[5] = nb->dfy * T1[5] + nb->dcy * T1[8];
        H[6] = T1[6]; H[7] = T1[7]; H[8] = T1[8];
        for (y = 0; y < hD; y++) {
            const unsigned char* rrow = ref->drgb + (size_t)y * wD * 3;
            const uint32_t* crow = sc->cref + (size_t)y * wD;
            float* prow = plane + (size_t)y * wD;
            double bx0 = H[1] * y + H[2], bx3 = H[4] * y + H[5], bx6 = H[7] * y + H[8];
            for (x = 0; x < wD; x++) {
                double w_ = H[6] * x + bx6;
                double u, v, diff;
                int sampled[3], ux, uy, ham;
                if (w_ <= 1e-9) { prow[x] += 240.0f; continue; }
                u = (H[0] * x + bx0) / w_;
                v = (H[3] * x + bx3) / w_;
                if (u < 0 || u > wD - 1 || v < 0 || v > hD - 1) { prow[x] += 240.0f; continue; }
                p3n_sample_bilinear_rgb(nb->drgb, wD, hD, u, v, sampled);
                diff = fabs((double)rrow[x * 3] - sampled[0]) + fabs((double)rrow[x * 3 + 1] - sampled[1]) + fabs((double)rrow[x * 3 + 2] - sampled[2]);
                ux = (int)(u + 0.5); uy = (int)(v + 0.5);
                if (ux < 0) ux = 0; else if (ux >= wD) ux = wD - 1;
                if (uy < 0) uy = 0; else if (uy >= hD) uy = hD - 1;
                ham = p3n_popcnt32(crow[x] ^ sc->cnb[(size_t)uy * wD + ux]);
                prow[x] += (float)(diff * 0.22 + (double)ham);
            }
        }
    }
}

/* 3x3 中值去噪：有效像素做中值平滑去尖刺；无效像素仅在邻域深度一致（平面区）时补洞 */
static void p3n_depth_filter(float* d, int w, int h) {
    float* out = (float*)p3n_alloc(sizeof(float) * (size_t)w * (size_t)h);
    int x, y, dx, dy, a, b;
    if (!out) return;
    for (y = 0; y < h; y++) for (x = 0; x < w; x++) {
        double vals[9];
        int n = 0;
        double c = d[(size_t)y * w + x];
        for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
            int xx = x + dx, yy = y + dy;
            double v;
            if (xx < 0 || xx >= w || yy < 0 || yy >= h) continue;
            v = d[(size_t)yy * w + xx];
            if (v > 1e-6) vals[n++] = v;
        }
        if (c > 1e-6) {
            if (n >= 3) {
                for (a = 0; a < n; a++) for (b = a + 1; b < n; b++) if (vals[b] < vals[a]) { double t = vals[a]; vals[a] = vals[b]; vals[b] = t; }
                out[(size_t)y * w + x] = (float)vals[n / 2];
            } else out[(size_t)y * w + x] = (float)c;
        } else {
            if (n >= 6) {
                double q1, q3;
                for (a = 0; a < n; a++) for (b = a + 1; b < n; b++) if (vals[b] < vals[a]) { double t = vals[a]; vals[a] = vals[b]; vals[b] = t; }
                q1 = vals[n / 4]; q3 = vals[(3 * n) / 4];
                if (q3 > 1e-6 && (q3 - q1) < 0.06 * q3) out[(size_t)y * w + x] = (float)vals[n / 2];
                else out[(size_t)y * w + x] = 0.0f;
            } else out[(size_t)y * w + x] = 0.0f;
        }
    }
    memcpy(d, out, sizeof(float) * (size_t)w * (size_t)h);
    free(out);
}

/* 单视角深度扫描范围：优先用该视角观测到的稀疏三维点深度分位，避免全局球范围过宽浪费深度层 */
static void p3n_view_depth_range(P3NImage* imgs, int ri, P3NPoint* pts, int npts,
                                 double base, double scRadius, double* outNear, double* outFar) {
    double zs[512];
    int nz = 0, i, j;
    double dnear, dfar;
    for (i = 0; i < npts && nz < 512; i++) {
        P3NPoint* P = &pts[i];
        double z;
        if (!P->alive) continue;
        for (j = 0; j < P->n; j++) if (P->img[j] == ri) break;
        if (j >= P->n) continue;
        z = imgs[ri].R[6] * P->X[0] + imgs[ri].R[7] * P->X[1] + imgs[ri].R[8] * P->X[2] + imgs[ri].t[2];
        if (z > 1e-3) zs[nz++] = z;
    }
    dnear = base - scRadius * 1.15;
    if (dnear < scRadius * 0.15) dnear = scRadius * 0.15;
    if (dnear < 1e-3) dnear = 1e-3;
    dfar = base + scRadius * 1.35;
    if (dfar < dnear * 2.0) dfar = dnear * 2.0;
    if (dfar > dnear * 30.0) dfar = dnear * 30.0;
    if (nz >= 8) {
        double z0, z1, n2, f2;
        qsort(zs, (size_t)nz, sizeof(double), p3n_dbl_cmp);
        z0 = p3n_pct(zs, nz, 0.03);
        z1 = p3n_pct(zs, nz, 0.97);
        n2 = z0 * 0.78;
        f2 = z1 * 1.35;
        if (z1 > z0 * 1.15) {
            dnear = n2; dfar = f2;
        }
        if (dnear < 1e-3) dnear = 1e-3;
        if (dfar < dnear * 1.4) dfar = dnear * 1.4;
        if (dfar > dnear * 40.0) dfar = dnear * 40.0;
    }
    *outNear = dnear;
    *outFar = dfar;
}

static int p3n_dense_voxelize(P3NImage* imgs, int nimg, P3NPoint* pts, int npts,
                              int dense_max, int max_dense_views, int nbrs, int depthLevels, int gridN,
                              double assumed_height_m,
                              P3NVoxTable* T, P3NCtx* ctx, P3NativeStats* st) {
    int regIdx[64], nreg = 0, rslot[128], i, k;
    int W = imgs[0].w, H = imgs[0].h;
    double diag = 0;
    double bx[3], bz[3];
    double* tmpv = NULL;
    int aliveCount = 0;
    double ox, oy, oz, voxel;
    double medCamDist = 1.0;
    double scCenter[3] = { 0, 0, 0 }, scRadius = 1.0;
    int dW = 0, dH = 0;
    uint32_t* census[64];
    float* dmap[64];
    int viewList[32], nviews = 0, vi;
    double confThr = 26.0, uniqRat = 0.07;
    const char* ev;
    float* vol = NULL, *nvol = NULL, *buf = NULL;

    for (i = 0; i < 64; i++) { census[i] = NULL; dmap[i] = NULL; }
    for (i = 0; i < 128; i++) rslot[i] = -1;
    ev = getenv("P3N_DTHR"); if (ev) { confThr = atof(ev); if (confThr < 3.0) confThr = 3.0; }
    ev = getenv("P3N_UNIQ"); if (ev) { uniqRat = atof(ev); if (uniqRat < 0.0) uniqRat = 0.0; if (uniqRat > 1.0) uniqRat = 1.0; }
    if (depthLevels > 112) depthLevels = 112;
    if (depthLevels < 16) depthLevels = 16;

    /* 稀疏点包围盒（4%-96% 分位） */
    tmpv = (double*)p3n_alloc(sizeof(double) * (size_t)(npts > 0 ? npts : 1));
    if (!tmpv) return 0;
    for (k = 0; k < 3; k++) { bx[k] = 0; bz[k] = 0; }
    for (k = 0; k < 3; k++) {
        int m = 0;
        for (i = 0; i < npts; i++) if (pts[i].alive) tmpv[m++] = pts[i].X[k];
        if (m > 0) {
            qsort(tmpv, (size_t)m, sizeof(double), p3n_dbl_cmp);
            bx[k] = p3n_pct(tmpv, m, 0.04);
            bz[k] = p3n_pct(tmpv, m, 0.96);
        }
    }
    for (i = 0; i < npts; i++) if (pts[i].alive) aliveCount++;
    if (aliveCount < 4) { free(tmpv); return 0; }
    {
        double ext[3];
        for (k = 0; k < 3; k++) {
            ext[k] = bz[k] - bx[k];
            if (ext[k] < 1e-4) ext[k] = 1e-4;
        }
        diag = sqrt(ext[0] * ext[0] + ext[1] * ext[1] + ext[2] * ext[2]);
        for (k = 0; k < 3; k++) { bx[k] -= ext[k] * 0.08; bz[k] += ext[k] * 0.08; }
    }
    voxel = diag / (double)gridN;
    if (voxel < 1e-6) voxel = 1e-6;
    ox = bx[0] - diag * 0.05; oy = bx[1] - diag * 0.05; oz = bx[2] - diag * 0.05;
    if (!p3n_vox_init(T, (gridN >= 128) ? (size_t)(1 << 19) : (size_t)(1 << 17), voxel, ox, oy, oz)) { free(tmpv); return 0; }
    free(tmpv);

    /* 稀疏点直接入体素（权重 1） */
    for (i = 0; i < npts; i++) {
        if (!pts[i].alive) continue;
        p3n_vox_add(T, p3n_vkey(T, pts[i].X[0], pts[i].X[1], pts[i].X[2]),
                    pts[i].X[0], pts[i].X[1], pts[i].X[2],
                    pts[i].col[0], pts[i].col[1], pts[i].col[2], 1.0);
    }

    /* 已注册图像列表 */
    for (i = 0; i < nimg; i++) if (imgs[i].registered && nreg < 64) { rslot[i] = nreg; regIdx[nreg++] = i; }
    if (nreg < 2) return 0;
    /* 相机间中位距离：用于邻视图基线偏好 */
    {
        int na = 0, a, b;
        int maxD = nreg * (nreg - 1) / 2;
        double* ds = (double*)p3n_alloc(sizeof(double) * (size_t)(maxD > 0 ? maxD : 1));
        if (ds) {
            for (a = 0; a < nreg; a++) for (b = a + 1; b < nreg; b++) {
                P3NImage* A = &imgs[regIdx[a]];
                P3NImage* B = &imgs[regIdx[b]];
                double dx = A->C[0] - B->C[0], dy = A->C[1] - B->C[1], dz = A->C[2] - B->C[2];
                ds[na++] = sqrt(dx * dx + dy * dy + dz * dz);
            }
            if (na > 0) {
                qsort(ds, (size_t)na, sizeof(double), p3n_dbl_cmp);
                medCamDist = p3n_pct(ds, na, 0.35);
                if (medCamDist < 1e-6) medCamDist = 1.0;
            }
            free(ds);
        }
    }

    /* 稠密分辨率 */
    {
        double scaleD = (double)dense_max / (double)(W > H ? W : H);
        if (scaleD > 1.0) scaleD = 1.0;
        dW = (int)floor(W * scaleD + 0.5); dH = (int)floor(H * scaleD + 0.5);
        if (dW < 48) dW = 48; if (dH < 36) dH = 36;
        for (i = 0; i < nreg; i++) {
            P3NImage* im = &imgs[regIdx[i]];
            im->dw = dW; im->dh = dH;
            im->drgb = p3n_resize_rgb(im->rgb, im->w, im->h, dW, dH);
            im->dgray = im->drgb ? p3n_rgb_to_gray(im->drgb, dW, dH) : NULL;
            im->dfx = im->fx * dW / im->w;
            im->dfy = im->fy * dH / im->h;
            im->dcx = dW * 0.5;
            im->dcy = dH * 0.5;
            if (!im->drgb || !im->dgray) goto fail;
            {
                /* 先 5x5 平滑再算 Census，抑制降采样混叠导致的模式位翻转 */
                unsigned char* gb = p3n_box_blur(im->dgray, dW, dH);
                census[i] = p3n_census5_map(gb ? gb : im->dgray, dW, dH);
                free(gb);
            }
            dmap[i] = (float*)p3n_calloc((size_t)dW * dH, sizeof(float));
            if (!census[i] || !dmap[i]) goto fail;
        }
    }

    /* 场景稳健中心与半径（稀疏点中位数 + 80% 分位半径） */
    {
        int k2, m = 0;
        double* vv = (double*)p3n_alloc(sizeof(double) * (size_t)(aliveCount > 0 ? aliveCount : 1));
        if (vv) {
            for (k2 = 0; k2 < 3; k2++) {
                m = 0;
                for (i = 0; i < npts; i++) if (pts[i].alive) vv[m++] = pts[i].X[k2];
                if (m > 0) {
                    qsort(vv, (size_t)m, sizeof(double), p3n_dbl_cmp);
                    scCenter[k2] = p3n_pct(vv, m, 0.5);
                }
            }
            m = 0;
            for (i = 0; i < npts; i++) if (pts[i].alive) {
                double dx = pts[i].X[0] - scCenter[0], dy = pts[i].X[1] - scCenter[1], dz = pts[i].X[2] - scCenter[2];
                vv[m++] = sqrt(dx * dx + dy * dy + dz * dz);
            }
            if (m > 0) {
                qsort(vv, (size_t)m, sizeof(double), p3n_dbl_cmp);
                scRadius = p3n_pct(vv, m, 0.80);
                if (scRadius < 1e-4) scRadius = 1.0;
            }
            free(vv);
        }
    }

    /* 参考视角列表（均匀抽样，至多 max_dense_views） */
    if (nreg <= max_dense_views) {
        for (i = 0; i < nreg; i++) viewList[nviews++] = regIdx[i];
    } else {
        for (i = 0; i < max_dense_views; i++) {
            int idx = (int)floor((double)i * (nreg - 1) / (max_dense_views - 1) + 0.5);
            if (nviews == 0 || viewList[nviews - 1] != regIdx[idx]) viewList[nviews++] = regIdx[idx];
        }
    }
    vol = (float*)p3n_alloc(sizeof(float) * (size_t)dW * dH * (size_t)depthLevels);
    nvol = (float*)p3n_alloc(sizeof(float) * (size_t)dW * dH * (size_t)depthLevels);
    buf = (float*)p3n_alloc(sizeof(float) * (size_t)dW * dH);
    if (!vol || !nvol || !buf) goto fail;

    /* ---------- 阶段 A：逐视角平面扫描深度图（Census+颜色代价） ---------- */
    for (vi = 0; vi < nviews && !p3n_is_cancelled(ctx); vi++) {
        int ri = viewList[vi];
        int rsi = rslot[ri];
        P3NImage* ref = &imgs[ri];
        int nbrIdx[6], nnbr = 0, usedNbr = 0;
        double invd[112], dd[112];
        double dnear, dfar;
        int y, x, accepted = 0, passCost = 0, passUniq = 0;
        float* raw = dmap[rsi];
        {
            double base = sqrt((ref->C[0] - scCenter[0]) * (ref->C[0] - scCenter[0]) +
                               (ref->C[1] - scCenter[1]) * (ref->C[1] - scCenter[1]) +
                               (ref->C[2] - scCenter[2]) * (ref->C[2] - scCenter[2]));
            p3n_view_depth_range(imgs, ri, pts, npts, base, scRadius, &dnear, &dfar);
        }
        for (k = 0; k < depthLevels; k++) {
            double t = depthLevels > 1 ? (double)k / (double)(depthLevels - 1) : 0.0;
            double inv = (1.0 / dnear) + ((1.0 / dfar) - (1.0 / dnear)) * t;
            invd[k] = inv;
            dd[k] = 1.0 / inv;
        }
        /* 邻视图：视角方向相近 + 基线适中 */
        {
            double fr[3] = { ref->R[6], ref->R[7], ref->R[8] };
            double fn = sqrt(fr[0] * fr[0] + fr[1] * fr[1] + fr[2] * fr[2]);
            double bestScore[6];
            int bestIdx[6], q;
            if (fn > 1e-9) { fr[0] /= fn; fr[1] /= fn; fr[2] /= fn; }
            for (i = 0; i < 6; i++) { bestScore[i] = -1e9; bestIdx[i] = -1; }
            for (i = 0; i < nreg; i++) {
                int nj = regIdx[i];
                double fnv[3], dot, dist, score;
                P3NImage* nim = &imgs[nj];
                if (nj == ri) continue;
                fnv[0] = nim->R[6]; fnv[1] = nim->R[7]; fnv[2] = nim->R[8];
                {
                    double nn = sqrt(fnv[0] * fnv[0] + fnv[1] * fnv[1] + fnv[2] * fnv[2]);
                    if (nn < 1e-9) continue;
                    fnv[0] /= nn; fnv[1] /= nn; fnv[2] /= nn;
                }
                dot = fr[0] * fnv[0] + fr[1] * fnv[1] + fr[2] * fnv[2];
                if (dot < 0.15) continue;
                dist = sqrt((nim->C[0] - ref->C[0]) * (nim->C[0] - ref->C[0]) +
                            (nim->C[1] - ref->C[1]) * (nim->C[1] - ref->C[1]) +
                            (nim->C[2] - ref->C[2]) * (nim->C[2] - ref->C[2]));
                if (dist < 1e-4) continue;
                score = dot - 0.55 * fabs(log(dist / (medCamDist > 1e-6 ? medCamDist : 1.0)));
                {
                    int pos = -1;
                    for (q = 0; q < nbrs && q < 6; q++) {
                        if (score > bestScore[q]) { pos = q; break; }
                    }
                    if (pos >= 0) {
                        for (q = (nbrs < 6 ? nbrs : 6) - 1; q > pos; q--) { bestScore[q] = bestScore[q - 1]; bestIdx[q] = bestIdx[q - 1]; }
                        bestScore[pos] = score; bestIdx[pos] = nj;
                    }
                }
            }
            for (q = 0; q < nbrs && q < 6; q++) if (bestIdx[q] >= 0) nbrIdx[nnbr++] = bestIdx[q];
        }
        if (nnbr == 0) continue;
        memset(vol, 0, sizeof(float) * (size_t)dW * dH * (size_t)depthLevels);
        {
            double invKr[9];
            int nidx;
            invKr[0] = 1.0 / ref->dfx; invKr[1] = 0; invKr[2] = -ref->dcx / ref->dfx;
            invKr[3] = 0; invKr[4] = 1.0 / ref->dfy; invKr[5] = -ref->dcy / ref->dfy;
            invKr[6] = 0; invKr[7] = 0; invKr[8] = 1;
            for (nidx = 0; nidx < nnbr; nidx++) {
                P3NImage* nb = &imgs[nbrIdx[nidx]];
                int ns = rslot[nbrIdx[nidx]];
                double RnT[9], Rnr[9], tnr[3], tmp[3];
                P3NSweepCtx sc;
                if (!nb->drgb || nb->dw != dW || nb->dh != dH || ns < 0 || !census[ns]) continue;
                for (i = 0; i < 3; i++) for (k = 0; k < 3; k++) RnT[i * 3 + k] = ref->R[k * 3 + i];
                m3_mul(nb->R, RnT, Rnr);
                m3_mulv(Rnr, ref->t, tmp);
                tnr[0] = nb->t[0] - tmp[0];
                tnr[1] = nb->t[1] - tmp[1];
                tnr[2] = nb->t[2] - tmp[2];
                sc.ref = ref; sc.nb = nb;
                sc.cref = census[rsi]; sc.cnb = census[ns];
                memcpy(sc.Rnr, Rnr, sizeof(Rnr));
                memcpy(sc.tnr, tnr, sizeof(tnr));
                memcpy(sc.invKr, invKr, sizeof(invKr));
                sc.dd = dd; sc.wD = dW; sc.hD = dH; sc.vol = nvol;
                memset(nvol, 0, sizeof(float) * (size_t)dW * dH * (size_t)depthLevels);
                p3n_parallel_for(depthLevels, p3n_sweep_levels, &sc);
                /* 3x3 盒式聚合（代价体空间平滑，抑制噪声） */
                for (k = 0; k < depthLevels; k++) p3n_box3_plane(nvol + (size_t)k * (size_t)dW * (size_t)dH, dW, dH, buf);
                /* 邻视图全局一致性门控：采样像素最佳深度代价中位数过高说明位姿/重叠异常，丢弃该邻视图，避免其污染整幅代价体 */
                {
                    float qv[1024];
                    int qn = 0, sy, sx, stepY = dH / 16, stepX = dW / 16;
                    float med = 0;
                    if (stepY < 1) stepY = 1;
                    if (stepX < 1) stepX = 1;
                    for (sy = 3; sy < dH - 2 && qn < 1024; sy += stepY) for (sx = 3; sx < dW - 2 && qn < 1024; sx += stepX) {
                        float b = 1e30f;
                        for (k = 0; k < depthLevels; k++) {
                            float c = nvol[((size_t)k * (size_t)dH + sy) * dW + sx];
                            if (c < b) b = c;
                        }
                        /* 仅统计存在有效投影（非视场外罚分）的像素，避免低重叠视角被误判 */
                        if (b < 230.0f) qv[qn++] = b;
                    }
                    if (qn > 0) { qsort(qv, (size_t)qn, sizeof(float), p3n_dbl_cmp); med = qv[qn / 2]; }
                    if (p3n_dbg()) fprintf(stderr, "[nbr] ri=%d nb=%d medBest=%.1f qn=%d used=%d\n", ri, nbrIdx[nidx], med, qn, usedNbr);
                    if (qn < 12 || med > (float)(confThr * 1.35)) continue;
                }
                usedNbr++;
                {
                    size_t q2, tot = (size_t)dW * dH * (size_t)depthLevels;
                    for (q2 = 0; q2 < tot; q2++) vol[q2] += nvol[q2];
                }
            }
        }
        if (usedNbr == 0) continue;
        st->dense_views++;
        /* 深度选择：代价阈值 + 次优唯一性 + 抛物线子像素 */
        {
            float thr = (float)(confThr * (double)usedNbr + 10.0);
            float* hist = NULL;
            int hn = 0;
            if (p3n_dbg()) hist = (float*)p3n_alloc(sizeof(float) * (size_t)dW * (size_t)dH);
            for (y = 1; y < dH - 1; y++) for (x = 1; x < dW - 1; x++) {
                float best = 1e30f, second = 1e30f;
                int bk = -1;
                for (k = 0; k < depthLevels; k++) {
                    float c = vol[((size_t)k * (size_t)dH + y) * dW + x];
                    if (c < best) { best = c; bk = k; }
                }
                if (bk < 0 || best > thr) continue;
                passCost++;
                for (k = 0; k < depthLevels; k++) {
                    float c;
                    if (k >= bk - 2 && k <= bk + 2) continue;
                    c = vol[((size_t)k * (size_t)dH + y) * dW + x];
                    if (c < second) second = c;
                }
                if (second < best * (1.0f + (float)uniqRat) + 0.5f) continue;
                passUniq++;
                if (hist && hn < dW * dH) hist[hn++] = best;
                {
                    double invb = invd[bk];
                    if (bk > 0 && bk < depthLevels - 1) {
                        double cL = vol[((size_t)(bk - 1) * (size_t)dH + y) * dW + x];
                        double c0 = best;
                        double cR = vol[((size_t)(bk + 1) * (size_t)dH + y) * dW + x];
                        double denom = cL - 2.0 * c0 + cR;
                        if (denom > 1e-6) {
                            double delta = 0.5 * (cL - cR) / denom;
                            if (delta > 0.5) delta = 0.5;
                            if (delta < -0.5) delta = -0.5;
                            invb = invd[bk] + delta * (invd[1] - invd[0]);
                        }
                    }
                    raw[(size_t)y * dW + x] = (float)(1.0 / (invb > 1e-9 ? invb : 1e-9));
                    accepted++;
                }
            }
            if (hist) {
                if (hn > 3) {
                    qsort(hist, (size_t)hn, sizeof(float), p3n_dbl_cmp);
                    fprintf(stderr, "[dense] ri=%d dnear=%.3f dfar=%.3f used=%d passCost=%d passUniq=%d acc=%d bestP10=%.1f P50=%.1f P90=%.1f thr=%.1f\n",
                            ri, dnear, dfar, usedNbr, passCost, passUniq, accepted,
                            hist[hn / 10] / (float)usedNbr, hist[hn / 2] / (float)usedNbr, hist[(hn * 9) / 10] / (float)usedNbr, thr / (float)usedNbr);
                } else {
                    fprintf(stderr, "[dense] ri=%d dnear=%.3f dfar=%.3f used=%d passCost=%d passUniq=%d acc=%d\n", ri, dnear, dfar, usedNbr, passCost, passUniq, accepted);
                }
                free(hist);
            }
        }
        p3n_depth_filter(raw, dW, dH);
        {
            int vc = 0;
            for (i = 0; i < dW * dH; i++) if (raw[i] > 1e-6f) vc++;
            accepted = vc;
        }
        st->dense_vertices += accepted;
        {
            char msg[160];
            _snprintf(msg, sizeof(msg), "稠密深度估计 %d/%d 视角（有效像素 %d，窗 %d）",
                      vi + 1, nviews, accepted, nnbr);
            msg[sizeof(msg) - 1] = 0;
            p3n_log(ctx, "dense", 0.68 + 0.14 * ((double)(vi + 1) / (double)nviews), msg);
        }
    }
    if (p3n_is_cancelled(ctx)) goto fail;

    /* ---------- 阶段 B：跨视角深度一致性检查 + 加权体素融合 ---------- */
    {
        int vi2, y, x, fused = 0;
        for (vi2 = 0; vi2 < nviews && !p3n_is_cancelled(ctx); vi2++) {
            int ri = viewList[vi2];
            int rsi = rslot[ri];
            P3NImage* ref = &imgs[ri];
            const float* raw = dmap[rsi];
            int viewAcc = 0;
            if (!raw) continue;
            for (y = 1; y < dH - 1; y++) for (x = 1; x < dW - 1; x++) {
                double depth = raw[(size_t)y * dW + x];
                double xc[3], Xw[3], tmp[3];
                int vj, support = 0;
                double weight;
                const unsigned char* colp;
                if (depth <= 1e-6) continue;
                xc[0] = (x - ref->dcx) / ref->dfx * depth;
                xc[1] = (y - ref->dcy) / ref->dfy * depth;
                xc[2] = depth;
                tmp[0] = xc[0] - ref->t[0]; tmp[1] = xc[1] - ref->t[1]; tmp[2] = xc[2] - ref->t[2];
                m3_mulvt(ref->R, tmp, Xw);
                if (fabs(Xw[0]) > 1e6 || fabs(Xw[1]) > 1e6 || fabs(Xw[2]) > 1e6) continue;
                for (vj = 0; vj < nviews; vj++) {
                    int rj, sj;
                    P3NImage* o;
                    double c2[3], u, v, dd2, rel;
                    int ux, uy;
                    if (vj == vi2) continue;
                    rj = viewList[vj]; sj = rslot[rj];
                    if (sj < 0 || !dmap[sj]) continue;
                    o = &imgs[rj];
                    c2[0] = o->R[0] * Xw[0] + o->R[1] * Xw[1] + o->R[2] * Xw[2] + o->t[0];
                    c2[1] = o->R[3] * Xw[0] + o->R[4] * Xw[1] + o->R[5] * Xw[2] + o->t[1];
                    c2[2] = o->R[6] * Xw[0] + o->R[7] * Xw[1] + o->R[8] * Xw[2] + o->t[2];
                    if (c2[2] <= 1e-4) continue;
                    u = o->dfx * c2[0] / c2[2] + o->dcx;
                    v = o->dfy * c2[1] / c2[2] + o->dcy;
                    if (u < 1 || u > dW - 2 || v < 1 || v > dH - 2) continue;
                    ux = (int)(u + 0.5); uy = (int)(v + 0.5);
                    {
                        int wx, wy;
                        double bestRel = 1e9;
                        for (wy = -1; wy <= 1; wy++) for (wx = -1; wx <= 1; wx++) {
                            int xx = ux + wx, yy = uy + wy;
                            double dv;
                            if (xx < 0 || xx >= dW || yy < 0 || yy >= dH) continue;
                            dv = dmap[sj][(size_t)yy * dW + xx];
                            if (dv <= 1e-6) continue;
                            {
                                double r2 = fabs(dv - c2[2]) / c2[2];
                                if (r2 < bestRel) bestRel = r2;
                            }
                        }
                        dd2 = bestRel;
                    }
                    if (dd2 < 0.05) support++;
                }
                if (support < 1) continue;
                weight = 1.0 + 0.75 * (double)(support > 4 ? 4 : support);
                colp = ref->drgb + ((size_t)y * dW + x) * 3;
                p3n_vox_add(T, p3n_vkey(T, Xw[0], Xw[1], Xw[2]), Xw[0], Xw[1], Xw[2],
                            colp[0], colp[1], colp[2], weight);
                viewAcc++; fused++;
            }
            if (p3n_dbg() & 8) fprintf(stderr, "[fuse] ri=%d fused=%d vox=%lu\n", ri, viewAcc, (unsigned long)T->used);
        }
        st->dense_vertices = fused;
        p3n_log(ctx, "dense", 0.83, "跨视角一致性检查与体素融合完成");
    }
    free(vol); free(nvol); free(buf); vol = NULL; nvol = NULL; buf = NULL;
    for (i = 0; i < nreg; i++) {
        P3NImage* im = &imgs[regIdx[i]];
        free(im->drgb); im->drgb = NULL;
        free(im->dgray); im->dgray = NULL;
        free(census[i]); census[i] = NULL;
        free(dmap[i]); dmap[i] = NULL;
    }
    (void)assumed_height_m; (void)diag;
    return T->used > 0;
fail:
    free(vol); free(nvol); free(buf);
    for (i = 0; i < nreg; i++) {
        P3NImage* im = &imgs[regIdx[i]];
        free(im->drgb); im->drgb = NULL;
        free(im->dgray); im->dgray = NULL;
        free(census[i]); census[i] = NULL;
        free(dmap[i]); dmap[i] = NULL;
    }
    return 0;
}

static void p3n_make_up_rotation(const double up[3], double Q[9]) {
    double target[3] = { 0, 1, 0 };
    double axis[3] = { up[1] * target[2] - up[2] * target[1], up[2] * target[0] - up[0] * target[2], up[0] * target[1] - up[1] * target[0] };
    double s = sqrt(axis[0] * axis[0] + axis[1] * axis[1] + axis[2] * axis[2]);
    double c = up[1];
    if (s < 1e-8) {
        if (c > 0) { m3_identity(Q); }
        else { Q[0] = 1; Q[1] = 0; Q[2] = 0; Q[3] = 0; Q[4] = -1; Q[5] = 0; Q[6] = 0; Q[7] = 0; Q[8] = -1; }
        return;
    }
    axis[0] /= s; axis[1] /= s; axis[2] /= s;
    {
        double K[9] = { 0, -axis[2], axis[1], axis[2], 0, -axis[0], -axis[1], axis[0], 0 };
        double K2[9], I[9];
        m3_identity(I);
        m3_mul(K, K, K2);
        {
            int i;
            for (i = 0; i < 9; i++) Q[i] = I[i] + s * K[i] + (1.0 - c) * K2[i];
        }
    }
}

/* 读取参考 3DGS PLY（x/y/z）抽样点，用于相似变换 ICP 对齐 */
static double* p3n_read_ply_points(const char* path, int* outN, int maxPts) {
    FILE* f;
    char line[1024];
    int isBin = 0, nVert = 0, vProps = 0, inVertex = 0;
    int xOff = -1, yOff = -1, zOff = -1, stride = 0, xs = 4, ys = 4, zs = 4;
    int xt = 0, yt = 0, zt = 0;
    int gotHeader = 0;
    *outN = 0;
    if (!path || !path[0]) return NULL;
    f = fopen(path, "rb");
    if (!f) return NULL;
    while (fgets(line, sizeof(line), f)) {
        char *p = line, *tok;
        while (*p == ' ' || *p == '\t') p++;
        if (!strncmp(p, "format", 6)) {
            if (strstr(p, "binary_little_endian")) isBin = 1;
            else if (strstr(p, "ascii")) isBin = 0;
            else { fclose(f); return NULL; }
        } else if (!strncmp(p, "element", 7)) {
            tok = p + 7;
            while (*tok == ' ') tok++;
            if (!strncmp(tok, "vertex", 6)) {
                inVertex = 1;
                tok = strstr(tok, "vertex") + 6;
                while (*tok == ' ') tok++;
                nVert = atoi(tok);
            } else inVertex = 0;
        } else if (!strncmp(p, "property", 8) && inVertex) {
            char type[32] = "", name[64] = "";
            int sz = 4;
            tok = p + 8;
            while (*tok == ' ') tok++;
            {
                int ti = 0;
                while (*tok && *tok != ' ' && *tok != '\t' && *tok != '\r' && *tok != '\n' && ti < 31) type[ti++] = *tok++;
                type[ti] = 0;
            }
            while (*tok == ' ') tok++;
            {
                int ni = 0;
                while (*tok && *tok != ' ' && *tok != '\t' && *tok != '\r' && *tok != '\n' && ni < 63) name[ni++] = *tok++;
                name[ni] = 0;
            }
            if (!strcmp(type, "double")) sz = 8;
            else if (!strcmp(type, "float")) sz = 4;
            else if (!strcmp(type, "uchar") || !strcmp(type, "char")) sz = 1;
            else if (!strcmp(type, "short") || !strcmp(type, "ushort")) sz = 2;
            else if (!strcmp(type, "int") || !strcmp(type, "uint")) sz = 4;
            if (!strcmp(name, "x")) { xOff = stride; xs = sz; xt = type[0] == 'd' ? 1 : 0; }
            else if (!strcmp(name, "y")) { yOff = stride; ys = sz; yt = type[0] == 'd' ? 1 : 0; }
            else if (!strcmp(name, "z")) { zOff = stride; zs = sz; zt = type[0] == 'd' ? 1 : 0; }
            stride += sz;
            vProps++;
        } else if (!strncmp(p, "end_header", 10)) { gotHeader = 1; break; }
    }
    if (!gotHeader || nVert <= 0 || xOff < 0 || yOff < 0 || zOff < 0 || stride <= 0) { fclose(f); return NULL; }
    {
        int sampleN = nVert > maxPts ? maxPts : nVert;
        int step = nVert > sampleN ? (nVert / sampleN) : 1;
        int idx, out = 0;
        double* pts = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)(sampleN + 1));
        if (!pts) { fclose(f); return NULL; }
        if (isBin) {
            long dataStart = ftell(f);
            unsigned char buf[1024];
            for (idx = 0; idx < nVert && out < sampleN; idx += step) {
                double v[3];
                if (stride > (int)sizeof(buf)) break;
                if (fseek(f, dataStart + (long)idx * (long)stride, SEEK_SET) != 0) break;
                if ((int)fread(buf, 1, (size_t)stride, f) != stride) break;
                {
                    int c;
                    for (c = 0; c < 3; c++) {
                        int off = c == 0 ? xOff : (c == 1 ? yOff : zOff);
                        int sz = c == 0 ? xs : (c == 1 ? ys : zs);
                        int isd = c == 0 ? xt : (c == 1 ? yt : zt);
                        if (sz == 4) {
                            float fv; memcpy(&fv, buf + off, 4); v[c] = (double)fv;
                        } else if (sz == 8) {
                            double dv; memcpy(&dv, buf + off, 8); v[c] = dv;
                        } else v[c] = isd ? 0.0 : (double)buf[off];
                    }
                }
                if (v[0] == v[0] && v[1] == v[1] && v[2] == v[2]) {
                    pts[out * 3] = v[0]; pts[out * 3 + 1] = v[1]; pts[out * 3 + 2] = v[2]; out++;
                }
            }
        } else {
            char ln[1024];
            int lineNo = 0;
            while (fgets(ln, sizeof(ln), f) && out < sampleN) {
                double v[3];
                if ((lineNo % step) != 0) { lineNo++; continue; }
                lineNo++;
                if (sscanf(ln, "%lf %lf %lf", &v[0], &v[1], &v[2]) == 3) {
                    pts[out * 3] = v[0]; pts[out * 3 + 1] = v[1]; pts[out * 3 + 2] = v[2]; out++;
                }
            }
        }
        fclose(f);
        if (out < 32) { free(pts); return NULL; }
        /* 去除极远离群点（背景/天空高斯）：按到坐标中位数的距离过滤 */
        {
            double med[3], *dd, *sx;
            int k2, m;
            dd = (double*)p3n_alloc(sizeof(double) * (size_t)out);
            sx = (double*)p3n_alloc(sizeof(double) * (size_t)out);
            if (dd && sx) {
                double md;
                for (k2 = 0; k2 < 3; k2++) {
                    for (m = 0; m < out; m++) sx[m] = pts[m * 3 + k2];
                    qsort(sx, (size_t)out, sizeof(double), p3n_dbl_cmp);
                    med[k2] = p3n_pct(sx, out, 0.5);
                }
                for (m = 0; m < out; m++) {
                    double dx = pts[m * 3] - med[0], dy = pts[m * 3 + 1] - med[1], dz = pts[m * 3 + 2] - med[2];
                    dd[m] = sqrt(dx * dx + dy * dy + dz * dz);
                }
                qsort(sx, 0, sizeof(double), p3n_dbl_cmp);
                memcpy(sx, dd, sizeof(double) * (size_t)out); qsort(sx, (size_t)out, sizeof(double), p3n_dbl_cmp);
                md = p3n_pct(sx, out, 0.5);
                if (md > 1e-6) {
                    int keep = 0;
                    double lim = md * 3.5;
                    for (m = 0; m < out; m++) if (dd[m] <= lim) {
                        pts[keep * 3] = pts[m * 3]; pts[keep * 3 + 1] = pts[m * 3 + 1]; pts[keep * 3 + 2] = pts[m * 3 + 2];
                        keep++;
                    }
                    out = keep;
                }
            }
            free(dd); free(sx);
        }
        if (out < 32) { free(pts); return NULL; }
        *outN = out;
        return pts;
    }
}

/* 3x3 矩阵行列式/UMEYAMA 相似变换求解：Q ≈ s * R * P + t */
static int p3n_umeyama(const double* P, const double* Q, int m, double R[9], double* sout, double t[3]) {
    double pm[3] = { 0, 0, 0 }, qm[3] = { 0, 0, 0 }, varp = 0;
    double H[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    double U[9], S[3], V[9], Rm[9], det, s;
    int i, j, k;
    if (m < 3) return 0;
    for (i = 0; i < m; i++) for (k = 0; k < 3; k++) { pm[k] += P[i * 3 + k]; qm[k] += Q[i * 3 + k]; }
    for (k = 0; k < 3; k++) { pm[k] /= m; qm[k] /= m; }
    for (i = 0; i < m; i++) {
        double dp[3], dq[3];
        for (k = 0; k < 3; k++) { dp[k] = P[i * 3 + k] - pm[k]; dq[k] = Q[i * 3 + k] - qm[k]; varp += dp[k] * dp[k]; }
        for (j = 0; j < 3; j++) for (k = 0; k < 3; k++) H[j * 3 + k] += dq[j] * dp[k];
    }
    varp /= m;
    if (varp < 1e-12) return 0;
    p3n_svd3(H, U, S, V);
    /* m3 treats U/V as row-major (verified): H = U diag(S) V^T */
    {
        double Vt[9], D[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
        for (i = 0; i < 3; i++) for (j = 0; j < 3; j++) Vt[i * 3 + j] = V[j * 3 + i];
        /* det(U V^T) */
        m3_mul(U, Vt, Rm);
        det = m3_det(Rm);
        if (det < 0) {
            D[8] = -1;
            m3_mul(U, D, Rm);
            m3_mul(Rm, Vt, R);
        } else memcpy(R, Rm, sizeof(Rm));
    }
    s = (S[0] * (det < 0 ? 1 : 1) + S[1] + S[2] * (det < 0 ? -1 : 1)) / varp;
    if (!(s > 1e-9) || !(s < 1e9)) return 0;
    *sout = s;
    for (k = 0; k < 3; k++) {
        t[k] = qm[k] - s * (R[k * 3] * pm[0] + R[k * 3 + 1] * pm[1] + R[k * 3 + 2] * pm[2]);
    }
    return 1;
}

static double p3n_icp_cost(const double* P, int np, const double* Q, int nq, const double R[9], double s, const double t[3], double* ds_out) {
    double sum = 0, dsum = 0;
    int i, j, cnt = 0;
    for (i = 0; i < np; i++) {
        double x = s * (R[0] * P[i * 3] + R[1] * P[i * 3 + 1] + R[2] * P[i * 3 + 2]) + t[0];
        double y = s * (R[3] * P[i * 3] + R[4] * P[i * 3 + 1] + R[5] * P[i * 3 + 2]) + t[1];
        double z = s * (R[6] * P[i * 3] + R[7] * P[i * 3 + 1] + R[8] * P[i * 3 + 2]) + t[2];
        double best = 1e30;
        for (j = 0; j < nq; j++) {
            double dx = x - Q[j * 3], dy = y - Q[j * 3 + 1], dz = z - Q[j * 3 + 2];
            double d2 = dx * dx + dy * dy + dz * dz;
            if (d2 < best) best = d2;
        }
        dsum += sqrt(best);
        cnt++;
    }
    (void)ds_out; (void)sum;
    return cnt > 0 ? dsum / cnt : 1e30;
}

/* 相似变换 ICP：P(当前输出坐标) -> Q(参考点云)。返回 1 表示成功并输出变换 */
typedef struct P3NSimRes { double s; double R[9]; double t[3]; double cost; int ok; } P3NSimRes;
static int p3n_icp_align(const double* P, int np, const double* Q, int nq, double fixedScale, P3NSimRes* out) {
    double pc[3] = { 0, 0, 0 }, qc[3] = { 0, 0, 0 };
    double pr = 0, qr = 0, bestC = 1e30;
    P3NSimRes best;
    int i, j, k, cand, it;
    double *Pk = NULL, *Qk = NULL, *sp = NULL, *sq = NULL, *dist = NULL, *sorted = NULL;
    memset(out, 0, sizeof(*out));
    memset(&best, 0, sizeof(best));
    if (np < 24 || nq < 24) return 0;
    Pk = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)np);
    Qk = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)np);
    sp = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)np);
    sq = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)np);
    dist = (double*)p3n_alloc(sizeof(double) * (size_t)np);
    sorted = (double*)p3n_alloc(sizeof(double) * (size_t)np);
    if (!Pk || !Qk || !sp || !sq || !dist || !sorted) {
        free(Pk); free(Qk); free(sp); free(sq); free(dist); free(sorted);
        return 0;
    }
    for (i = 0; i < np; i++) for (k = 0; k < 3; k++) pc[k] += P[i * 3 + k];
    for (i = 0; i < nq; i++) for (k = 0; k < 3; k++) qc[k] += Q[i * 3 + k];
    for (k = 0; k < 3; k++) { pc[k] /= np; qc[k] /= nq; }
    {
        double spv = 0, sqv = 0;
        for (i = 0; i < np; i++) { double dx = P[i * 3] - pc[0], dy = P[i * 3 + 1] - pc[1], dz = P[i * 3 + 2] - pc[2]; spv += dx * dx + dy * dy + dz * dz; }
        for (i = 0; i < nq; i++) { double dx = Q[i * 3] - qc[0], dy = Q[i * 3 + 1] - qc[1], dz = Q[i * 3 + 2] - qc[2]; sqv += dx * dx + dy * dy + dz * dz; }
        pr = sqrt(spv / np); qr = sqrt(sqv / nq);
        if (pr < 1e-9 || qr < 1e-9) {
            free(Pk); free(Qk); free(sp); free(sq); free(dist); free(sorted);
            return 0;
        }
    }
    for (cand = 0; cand < 4; cand++) {
        double ang = cand * M_PI * 0.5;
        double c0 = cos(ang), s0 = sin(ang);
        double R0[9] = { c0, 0, s0, 0, 1, 0, -s0, 0, c0 };
        double Rcur[9], tcur[3], scur, cost;
        P3NSimRes cur;
        memcpy(Rcur, R0, sizeof(Rcur));
        scur = fixedScale > 1e-6 ? fixedScale : (qr / pr);
        for (k = 0; k < 3; k++) tcur[k] = qc[k] - scur * (Rcur[k * 3] * pc[0] + Rcur[k * 3 + 1] * pc[1] + Rcur[k * 3 + 2] * pc[2]);
        cost = p3n_icp_cost(P, np, Q, nq, Rcur, scur, tcur, NULL);
        for (it = 0; it < 14; it++) {
            int m = 0;
            double thr, meanD = 0;
            for (i = 0; i < np; i++) {
                double x = scur * (Rcur[0] * P[i * 3] + Rcur[1] * P[i * 3 + 1] + Rcur[2] * P[i * 3 + 2]) + tcur[0];
                double y = scur * (Rcur[3] * P[i * 3] + Rcur[4] * P[i * 3 + 1] + Rcur[5] * P[i * 3 + 2]) + tcur[1];
                double z = scur * (Rcur[6] * P[i * 3] + Rcur[7] * P[i * 3 + 1] + Rcur[8] * P[i * 3 + 2]) + tcur[2];
                int bj = 0; double bd = 1e30;
                for (j = 0; j < nq; j++) {
                    double dx = x - Q[j * 3], dy = y - Q[j * 3 + 1], dz = z - Q[j * 3 + 2];
                    double d2 = dx * dx + dy * dy + dz * dz;
                    if (d2 < bd) { bd = d2; bj = j; }
                }
                Pk[i * 3] = P[i * 3]; Pk[i * 3 + 1] = P[i * 3 + 1]; Pk[i * 3 + 2] = P[i * 3 + 2];
                Qk[i * 3] = Q[bj * 3]; Qk[i * 3 + 1] = Q[bj * 3 + 1]; Qk[i * 3 + 2] = Q[bj * 3 + 2];
                dist[i] = sqrt(bd);
                meanD += dist[i];
            }
            meanD /= np;
            memcpy(sorted, dist, sizeof(double) * (size_t)np);
            qsort(sorted, (size_t)np, sizeof(double), p3n_dbl_cmp);
            thr = sorted[(int)(0.65 * (np - 1))];
            if (thr > meanD * 1.4) thr = meanD * 1.4;
            for (i = 0; i < np; i++) if (dist[i] <= thr) {
                sp[m * 3] = Pk[i * 3]; sp[m * 3 + 1] = Pk[i * 3 + 1]; sp[m * 3 + 2] = Pk[i * 3 + 2];
                sq[m * 3] = Qk[i * 3]; sq[m * 3 + 1] = Qk[i * 3 + 1]; sq[m * 3 + 2] = Qk[i * 3 + 2];
                m++;
            }
            if (m < 12) break;
            {
                double Rn[9], tn[3], sn = scur, nc;
                if (!p3n_umeyama(sp, sq, m, Rn, &sn, tn)) break;
                sn = scur; /* 尺度由双方稳健高度确定，ICP 仅优化 yaw 与平移 */
                /* 约束为仅绕 Y 轴旋转（保持稳健重力上方向，避免房间被倾斜错配） */
                {
                    double th = atan2(Rn[2], Rn[8]);
                    double cy2 = cos(th), sy2 = sin(th);
                    double pm2[3] = { 0, 0, 0 }, qm2[3] = { 0, 0, 0 };
                    int q2;
                    for (q2 = 0; q2 < m; q2++) for (k = 0; k < 3; k++) { pm2[k] += sp[q2 * 3 + k]; qm2[k] += sq[q2 * 3 + k]; }
                    for (k = 0; k < 3; k++) { pm2[k] /= m; qm2[k] /= m; }
                    Rn[0] = cy2; Rn[1] = 0; Rn[2] = sy2;
                    Rn[3] = 0;   Rn[4] = 1; Rn[5] = 0;
                    Rn[6] = -sy2; Rn[7] = 0; Rn[8] = cy2;
                    for (k = 0; k < 3; k++) tn[k] = qm2[k] - sn * (Rn[k * 3] * pm2[0] + Rn[k * 3 + 1] * pm2[1] + Rn[k * 3 + 2] * pm2[2]);
                }
                {
                    double tr = Rn[0] * Rcur[0] + Rn[3] * Rcur[3] + Rn[6] * Rcur[6] +
                                Rn[1] * Rcur[1] + Rn[4] * Rcur[4] + Rn[7] * Rcur[7] +
                                Rn[2] * Rcur[2] + Rn[5] * Rcur[5] + Rn[8] * Rcur[8];
                    if (tr < -0.5) break;
                }
                nc = p3n_icp_cost(P, np, Q, nq, Rn, sn, tn, NULL);
                if (nc <= cost + 1e-9) {
                    memcpy(Rcur, Rn, sizeof(Rcur)); memcpy(tcur, tn, sizeof(tcur)); scur = sn;
                    if (cost - nc < 1e-4 * cost) { cost = nc; break; }
                    cost = nc;
                } else break;
            }
        }
        cur.s = scur; memcpy(cur.R, Rcur, sizeof(cur.R)); memcpy(cur.t, tcur, sizeof(cur.t)); cur.cost = cost; cur.ok = 1;
        if (cost < bestC) { bestC = cost; best = cur; }
    }
    free(Pk); free(Qk); free(sp); free(sq); free(dist); free(sorted);
    if (!best.ok) return 0;
    best.cost = bestC;
    *out = best;
    return 1;
}

/* 导出标准 3DGS PLY（binary LE，17 floats/点）：稳健重力/朝向估计 + 各向异性高斯属性拟合 */
typedef struct P3NPlyRec { float v[17]; } P3NPlyRec;

static void p3n_mat_to_quat(const double R[9], float q[4]) {
    double tr = R[0] + R[4] + R[8];
    double w, x, y, z;
    if (tr > 0.0) {
        double S = sqrt(tr + 1.0) * 2.0;
        w = 0.25 * S; x = (R[7] - R[5]) / S; y = (R[2] - R[6]) / S; z = (R[3] - R[1]) / S;
    } else if (R[0] > R[4] && R[0] > R[8]) {
        double S = sqrt(1.0 + R[0] - R[4] - R[8]) * 2.0;
        w = (R[7] - R[5]) / S; x = 0.25 * S; y = (R[1] + R[3]) / S; z = (R[2] + R[6]) / S;
    } else if (R[4] > R[8]) {
        double S = sqrt(1.0 + R[4] - R[0] - R[8]) * 2.0;
        w = (R[2] - R[6]) / S; x = (R[1] + R[3]) / S; y = 0.25 * S; z = (R[5] + R[7]) / S;
    } else {
        double S = sqrt(1.0 + R[8] - R[0] - R[4]) * 2.0;
        w = (R[3] - R[1]) / S; x = (R[2] + R[6]) / S; y = (R[5] + R[7]) / S; z = 0.25 * S;
    }
    {
        double n = sqrt(w * w + x * x + y * y + z * z);
        if (n < 1e-12) { q[0] = 1; q[1] = q[2] = q[3] = 0; return; }
        q[0] = (float)(w / n); q[1] = (float)(x / n); q[2] = (float)(y / n); q[3] = (float)(z / n);
    }
}

typedef struct P3NExportXform {
    double Rtot[9];
    double metricScale;
    double b[3];
    int aligned;
} P3NExportXform;
static int p3n_export_ply(P3NVoxTable* T, P3NImage* imgs, int nimg,
                          double assumed_height_m, int max_points, const char* ply_out,
                          const char* align_ref_ply, P3NExportXform* xf,
                          P3NativeStats* st, char* err, int ecap) {
    size_t capN = T ? T->used + 64 : 64;
    size_t i, nlist = 0;
    double *lx = NULL, *ly = NULL, *lz = NULL, *tmp = NULL;
    double *ox = NULL, *oy = NULL, *oz = NULL;
    float *lr = NULL, *lg = NULL, *lb = NULL, *lw = NULL;
    double up[3] = { 0, 1, 0 };
    double Q[9], Rtot[9], cx, cy, cz, scale, dims[3];
    double p5y, p95y, p2x, p98x, p2z, p98z;
    FILE* f = NULL;
    const double SH_C0 = 0.28209479177387814;
    if (!T || T->used == 0) { _snprintf(err, (size_t)ecap, "稠密融合后没有有效三维点"); return 0; }
    lx = (double*)p3n_alloc(sizeof(double) * capN); ly = (double*)p3n_alloc(sizeof(double) * capN);
    lz = (double*)p3n_alloc(sizeof(double) * capN);
    ox = (double*)p3n_alloc(sizeof(double) * capN); oy = (double*)p3n_alloc(sizeof(double) * capN);
    oz = (double*)p3n_alloc(sizeof(double) * capN);
    lr = (float*)p3n_alloc(sizeof(float) * capN); lg = (float*)p3n_alloc(sizeof(float) * capN);
    lb = (float*)p3n_alloc(sizeof(float) * capN); lw = (float*)p3n_alloc(sizeof(float) * capN);
    tmp = (double*)p3n_alloc(sizeof(double) * capN);
    if (!lx || !ly || !lz || !ox || !oy || !oz || !lr || !lg || !lb || !lw || !tmp) {
        _snprintf(err, (size_t)ecap, "内存不足（导出阶段）"); goto fail;
    }
    /* 稳健上方向：相机前向 PCA（对横竖拍/滚转鲁棒）+ 相机上向平均，二者一致性检查 */
    {
        double su[3] = { 0, 0, 0 }, sn = 0;
        double Mf[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
        double ev[3], V[9];
        int k, best = 0;
        for (i = 0; i < (size_t)nimg; i++) {
            double f[3], fn;
            if (!imgs[i].registered) continue;
            su[0] += -imgs[i].R[3]; su[1] += -imgs[i].R[4]; su[2] += -imgs[i].R[5];
            f[0] = imgs[i].R[6]; f[1] = imgs[i].R[7]; f[2] = imgs[i].R[8];
            fn = sqrt(f[0] * f[0] + f[1] * f[1] + f[2] * f[2]);
            if (fn > 1e-9) {
                f[0] /= fn; f[1] /= fn; f[2] /= fn;
                for (k = 0; k < 3; k++) Mf[k * 3 + 0] += f[k] * f[0];
                for (k = 0; k < 3; k++) Mf[k * 3 + 1] += f[k] * f[1];
                for (k = 0; k < 3; k++) Mf[k * 3 + 2] += f[k] * f[2];
            }
            sn++;
        }
        if (sn > 0) {
            double n = sqrt(su[0] * su[0] + su[1] * su[1] + su[2] * su[2]);
            if (n > 1e-9) { su[0] /= n; su[1] /= n; su[2] /= n; }
        }
        if (sn >= 3) {
            p3n_sym3(Mf, ev, V);
            for (k = 1; k < 3; k++) if (ev[k] < ev[best]) best = k;
            {
                double gf[3];
                gf[0] = V[0 * 3 + best]; gf[1] = V[1 * 3 + best]; gf[2] = V[2 * 3 + best];
                {
                    double gn = sqrt(gf[0] * gf[0] + gf[1] * gf[1] + gf[2] * gf[2]);
                    if (gn > 1e-9) {
                        double dot;
                        gf[0] /= gn; gf[1] /= gn; gf[2] /= gn;
                        dot = gf[0] * su[0] + gf[1] * su[1] + gf[2] * su[2];
                        if (fabs(dot) > 0.35) {
                            if (dot < 0) { gf[0] = -gf[0]; gf[1] = -gf[1]; gf[2] = -gf[2]; }
                            up[0] = gf[0]; up[1] = gf[1]; up[2] = gf[2];
                        } else {
                            up[0] = su[0]; up[1] = su[1]; up[2] = su[2];
                        }
                    }
                }
            }
        } else {
            up[0] = su[0]; up[1] = su[1]; up[2] = su[2];
        }
        if (up[0] * up[0] + up[1] * up[1] + up[2] * up[2] < 0.5) { up[0] = 0; up[1] = 1; up[2] = 0; }
    }
    p3n_make_up_rotation(up, Q);
    /* 提取体素：邻域支撑过滤（孤立点需多次观测权重支持）并做上方向旋转 */
    for (i = 0; i < T->cap; i++) {
        P3NVox* v = &T->e[i];
        int nsup = 0, dx, dy, dz;
        uint64_t key;
        long long ix, iy, iz;
        if (v->key == 0 || v->w < 0.5f) continue;
        ix = (long long)(v->key & 0xFFFFF);
        iy = (long long)((v->key >> 20) & 0xFFFFF);
        iz = (long long)((v->key >> 40) & 0xFFFFF);
        for (dz = -1; dz <= 1 && nsup < 1; dz++) for (dy = -1; dy <= 1 && nsup < 1; dy++) for (dx = -1; dx <= 1 && nsup < 1; dx++) {
            long long nx = ix + dx, ny = iy + dy, nz = iz + dz;
            if (!dx && !dy && !dz) continue;
            if (nx < 0 || ny < 0 || nz < 0 || nx > 1048574 || ny > 1048574 || nz > 1048574) continue;
            key = ((uint64_t)nx) | ((uint64_t)ny << 20) | ((uint64_t)nz << 40);
            if (p3n_vox_find(T, key)) nsup++;
        }
        if (nsup == 0 && v->w < 1.5f) continue;
        if (v->w >= 10.0f && nsup > 0) { /* ok */ }
        if (nlist >= capN) break;
        {
            double x = v->sx / v->w, y = v->sy / v->w, z = v->sz / v->w;
            double q[3], p3[3];
            p3[0] = x; p3[1] = y; p3[2] = z;
            m3_mulv(Q, p3, q);
            ox[nlist] = x; oy[nlist] = y; oz[nlist] = z;
            lx[nlist] = q[0]; ly[nlist] = q[1]; lz[nlist] = q[2];
            lr[nlist] = v->sr / v->w; lg[nlist] = v->sg / v->w; lb[nlist] = v->sb / v->w;
            lw[nlist] = v->w;
            nlist++;
        }
    }
    if (nlist < 50) { _snprintf(err, (size_t)ecap, "有效体素过少（%lu），无法导出模型", (unsigned long)nlist); goto fail; }
    /* 水平朝向（yaw）自动对齐：在 0..90° 内搜索使稳健 XZ 包围盒面积最小的角度 */
    {
        double bestArea = 1e30, bestAng = 0.0;
        size_t ns = nlist > 2400 ? 2400 : nlist;
        size_t stride = nlist > ns ? (nlist / ns) : 1;
        double *sx = (double*)p3n_alloc(sizeof(double) * (ns + 1));
        double *sz = (double*)p3n_alloc(sizeof(double) * (ns + 1));
        double *rx = (double*)p3n_alloc(sizeof(double) * (ns + 1));
        double *rz = (double*)p3n_alloc(sizeof(double) * (ns + 1));
        if (sx && sz && rx && rz) {
            size_t cnt = 0, t;
            int deg, pass;
            for (t = 0; t < nlist && cnt < ns; t += stride) { sx[cnt] = lx[t]; sz[cnt] = lz[t]; cnt++; }
            for (pass = 0; pass < 2; pass++) {
                double lo = pass == 0 ? 0.0 : bestAng - 2.0;
                double hi = pass == 0 ? 90.0 : bestAng + 2.0;
                double st = pass == 0 ? 2.0 : 0.25;
                for (double ad = lo; ad <= hi + 1e-9; ad += st) {
                    double rad = ad * M_PI / 180.0;
                    double c = cos(rad), s = sin(rad);
                    double xmin, xmax, zmin, zmax, area;
                    if (pass == 1 && ad > bestAng + 2.01) break;
                    for (t = 0; t < cnt; t++) { rx[t] = c * sx[t] - s * sz[t]; rz[t] = s * sx[t] + c * sz[t]; }
                    memcpy(tmp, rx, sizeof(double) * cnt); qsort(tmp, cnt, sizeof(double), p3n_dbl_cmp);
                    xmin = p3n_pct(tmp, (int)cnt, 0.01); xmax = p3n_pct(tmp, (int)cnt, 0.99);
                    memcpy(tmp, rz, sizeof(double) * cnt); qsort(tmp, cnt, sizeof(double), p3n_dbl_cmp);
                    zmin = p3n_pct(tmp, (int)cnt, 0.01); zmax = p3n_pct(tmp, (int)cnt, 0.99);
                    area = (xmax - xmin) * (zmax - zmin);
                    if (area < bestArea) { bestArea = area; bestAng = ad; }
                }
            }
            {
                double rad = bestAng * M_PI / 180.0;
                double c = cos(rad), s = sin(rad);
                double Ry[9] = { c, 0, -s, 0, 1, 0, s, 0, c };
                for (t = 0; t < nlist; t++) {
                    double x0 = lx[t], z0 = lz[t];
                    lx[t] = c * x0 - s * z0;
                    lz[t] = s * x0 + c * z0;
                }
                m3_mul(Ry, Q, Rtot);
            }
        } else {
            memcpy(Rtot, Q, sizeof(Rtot));
        }
        free(sx); free(sz); free(rx); free(rz);
    }
    /* 百分位统计与归一化 */
    memcpy(tmp, ly, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
    p5y = p3n_pct(tmp, (int)nlist, 0.02); p95y = p3n_pct(tmp, (int)nlist, 0.98);
    memcpy(tmp, lx, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
    p2x = p3n_pct(tmp, (int)nlist, 0.02); p98x = p3n_pct(tmp, (int)nlist, 0.98);
    memcpy(tmp, lz, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
    p2z = p3n_pct(tmp, (int)nlist, 0.02); p98z = p3n_pct(tmp, (int)nlist, 0.98);
    {
        double hh = p95y - p5y;
        double wx = p98x - p2x, wz = p98z - p2z;
        double maxxz = wx > wz ? wx : wz;
        double h_assumed = (assumed_height_m > 0.5 && assumed_height_m < 10.0) ? assumed_height_m : 2.6;
        if (maxxz < 1e-6) maxxz = 1e-6;
        if (hh > maxxz * 0.08 && hh > 1e-6) scale = h_assumed / hh;
        else scale = 4.2 / maxxz;
        if (!(scale > 1e-9)) scale = 1.0;
        cx = (p2x + p98x) * 0.5; cz = (p2z + p98z) * 0.5; cy = p5y;
        dims[0] = wx * scale; dims[1] = hh * scale; dims[2] = wz * scale;
        if (dims[1] < 0.2) dims[1] = h_assumed;
        if (dims[0] < 0.2) dims[0] = 1.0;
        if (dims[2] < 0.2) dims[2] = 1.0;
    }
    /* 转到初始输出坐标（米），并可选与案件参考 3DGS 扫描做相似变换 ICP 对齐 */
    double metricScale = scale;
    {
        double c0[3];
        double simS = 1.0, simR[9], simT[3] = { 0, 0, 0 };
        int aligned = 0;
        c0[0] = cx; c0[1] = cy; c0[2] = cz;
        m3_identity(simR);
        for (i = 0; i < nlist; i++) {
            lx[i] = (lx[i] - cx) * scale;
            ly[i] = (ly[i] - cy) * scale;
            lz[i] = (lz[i] - cz) * scale;
        }
        cx = cy = cz = 0.0;
        scale = 1.0;
        if (align_ref_ply && align_ref_ply[0]) {
            int nq = 0;
            double* Q = p3n_read_ply_points(align_ref_ply, &nq, 800);
            if (Q) {
                int nps = nlist > 520 ? 520 : (int)nlist;
                int pstep = nlist > (size_t)nps ? (int)(nlist / (size_t)nps) : 1;
                int np = 0, t;
                double* P = (double*)p3n_alloc(sizeof(double) * 3 * (size_t)(nps + 1));
                if (P) {
                    for (t = 0; t < (int)nlist && np < nps; t += pstep) {
                        P[np * 3] = lx[t]; P[np * 3 + 1] = ly[t]; P[np * 3 + 2] = lz[t]; np++;
                    }
                    {
                        P3NSimRes sr;
                        double qdiag = 0;
                        int qi;
                        for (qi = 0; qi < nq; qi++) {
                            double rad = sqrt(Q[qi * 3] * Q[qi * 3] + Q[qi * 3 + 1] * Q[qi * 3 + 1] + Q[qi * 3 + 2] * Q[qi * 3 + 2]);
                            if (rad > qdiag) qdiag = rad;
                        }
                        qdiag *= 0.8;
                        if (qdiag < 1e-6) qdiag = 1.0;
                        {
                            double refH = 0.0, fixedS = 1.0;
                            double* qy = (double*)p3n_alloc(sizeof(double) * (size_t)nq);
                            if (qy) {
                                int qyf;
                                for (qyf = 0; qyf < nq; qyf++) qy[qyf] = Q[qyf * 3 + 1];
                                qsort(qy, (size_t)nq, sizeof(double), p3n_dbl_cmp);
                                refH = p3n_pct(qy, nq, 0.98) - p3n_pct(qy, nq, 0.02);
                                free(qy);
                            }
                            if (refH > 0.5 && refH < 8.0 && dims[1] > 0.2) fixedS = refH / dims[1];
                            if (p3n_icp_align(P, np, Q, nq, fixedS, &sr) && sr.cost < 0.20 * qdiag) {
                            aligned = 1;
                            simS = sr.s; memcpy(simR, sr.R, sizeof(simR)); memcpy(simT, sr.t, sizeof(simT));
                            for (i = 0; i < nlist; i++) {
                                double px = lx[i], py = ly[i], pz = lz[i];
                                lx[i] = simS * (simR[0] * px + simR[1] * py + simR[2] * pz) + simT[0];
                                ly[i] = simS * (simR[3] * px + simR[4] * py + simR[5] * pz) + simT[1];
                                lz[i] = simS * (simR[6] * px + simR[7] * py + simR[8] * pz) + simT[2];
                            }
                            metricScale = metricScale * simS;
                            {
                                double Rt2[9];
                                m3_mul(simR, Rtot, Rt2);
                                memcpy(Rtot, Rt2, sizeof(Rtot));
                            }
                            /* 重新统计最终包围尺寸 */
                            memcpy(tmp, lx, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
                            p2x = p3n_pct(tmp, (int)nlist, 0.02); p98x = p3n_pct(tmp, (int)nlist, 0.98);
                            memcpy(tmp, ly, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
                            p5y = p3n_pct(tmp, (int)nlist, 0.02); p95y = p3n_pct(tmp, (int)nlist, 0.98);
                            memcpy(tmp, lz, sizeof(double) * nlist); qsort(tmp, nlist, sizeof(double), p3n_dbl_cmp);
                            p2z = p3n_pct(tmp, (int)nlist, 0.02); p98z = p3n_pct(tmp, (int)nlist, 0.98);
                            dims[0] = p98x - p2x; dims[1] = p95y - p5y; dims[2] = p98z - p2z;
                            if (dims[0] < 0.2) dims[0] = 1.0;
                            if (dims[1] < 0.2) dims[1] = 2.6;
                            if (dims[2] < 0.2) dims[2] = 1.0;
                            if (p3n_dbg()) fprintf(stderr, "[p3n] ICP aligned cost=%.4f s=%.4f dims=%.2fx%.2fx%.2f f=%.3f\n", sr.cost, simS, dims[0], dims[1], dims[2], sr.s / 1.0);
                        } else if (p3n_dbg()) {
                            fprintf(stderr, "[p3n] ICP rejected refpts=%d cost=%.4f diag=%.3f\n", nq, sr.cost, qdiag);
                        }
                        }
                    }
                    free(P);
                }
                free(Q);
            }
        }
        if (xf) {
            memcpy(xf->Rtot, Rtot, sizeof(xf->Rtot));
            xf->metricScale = metricScale;
            /* b = simT - metricScale * simR * c0 */
            {
                double rc[3];
                m3_mulv(simR, c0, rc);
                xf->b[0] = simT[0] - metricScale * rc[0];
                xf->b[1] = simT[1] - metricScale * rc[1];
                xf->b[2] = simT[2] - metricScale * rc[2];
            }
            xf->aligned = aligned;
        }
    }
    /* 输出：各向异性高斯属性拟合（局部 PCA 法向/切向尺度/四元数方向），确定性均匀抽样 */
    {
        size_t outN = nlist, strideBase = 1;
        double stride = 1.0;
        float sigIso = (float)(T->voxel * metricScale * 0.42);
        float logSigmaIso;
        if (sigIso < 0.003f) sigIso = 0.003f;
        if (sigIso > 0.5f) sigIso = 0.5f;
        logSigmaIso = logf(sigIso);
        if (max_points > 0 && nlist > (size_t)max_points) {
            outN = (size_t)max_points;
            stride = (double)nlist / (double)outN;
        }
        (void)strideBase;
        {
            if (p3n_dbg()) fprintf(stderr, "[p3n] export ply_out=[%s] up=(%.2f,%.2f,%.2f) metricScale=%.4f dims=%.2fx%.2fx%.2f\n", ply_out ? ply_out : "(null)", up[0], up[1], up[2], metricScale, dims[0], dims[1], dims[2]);
            f = fopen(ply_out, "wb");
            if (!f) { _snprintf(err, (size_t)ecap, "无法创建输出 PLY：%s", ply_out ? ply_out : ""); goto fail; }
            {
                char hdr[1024];
                int hl = _snprintf(hdr, sizeof(hdr),
                    "ply\n"
                    "format binary_little_endian 1.0\n"
                    "comment xizhao on-device photo3d reconstruction (multi-scale-sift-lite-sfm+mvs+voxel-gaussians)\n"
                    "element vertex %lu\n"
                    "property float x\nproperty float y\nproperty float z\n"
                    "property float nx\nproperty float ny\nproperty float nz\n"
                    "property float f_dc_0\nproperty float f_dc_1\nproperty float f_dc_2\n"
                    "property float opacity\n"
                    "property float scale_0\nproperty float scale_1\nproperty float scale_2\n"
                    "property float rot_0\nproperty float rot_1\nproperty float rot_2\nproperty float rot_3\n"
                    "end_header\n", (unsigned long)outN);
                if (hl <= 0 || fwrite(hdr, 1, (size_t)hl, f) != (size_t)hl) { free(lx); free(ly); free(lz); free(ox); free(oy); free(oz); free(lr); free(lg); free(lb); free(lw); free(tmp); fclose(f); return 0; }
            }
            {
                size_t q, count = 0;
                P3NPlyRec* recs = (P3NPlyRec*)p3n_alloc(sizeof(P3NPlyRec) * 2048);
                if (!recs) { _snprintf(err, (size_t)ecap, "内存不足（写入 PLY）"); free(recs); goto fail; }
                for (q = 0; q < outN; q++) {
                    size_t idx = (nlist > outN) ? (size_t)floor((double)q * stride) : q;
                    P3NPlyRec* r = &recs[count++];
                    double fxp, fyp, fzp;
                    float s0 = logSigmaIso, s1 = logSigmaIso, s2 = logSigmaIso;
                    float qw = 1.0f, qx = 0.0f, qy = 0.0f, qz = 0.0f;
                    if (idx >= nlist) idx = nlist - 1;
                    /* 局部邻域协方差 → 法向/切向（各向异性平坦高斯，贴合表面） */
                    {
                        double mean[3] = { 0, 0, 0 };
                        double nb[27][3];
                        int nn = 0, dx, dy, dz, a, b, c;
                        long long ix, iy, iz;
                        ix = (long long)floor((ox[idx] - T->ox) / T->voxel);
                        iy = (long long)floor((oy[idx] - T->oy) / T->voxel);
                        iz = (long long)floor((oz[idx] - T->oz) / T->voxel);
                        for (dz = -1; dz <= 1; dz++) for (dy = -1; dy <= 1; dy++) for (dx = -1; dx <= 1; dx++) {
                            long long nx = ix + 500000 + dx, ny = iy + 500000 + dy, nz = iz + 500000 + dz;
                            uint64_t key;
                            P3NVox* vv;
                            if (nx < 0 || ny < 0 || nz < 0 || nx > 1048574 || ny > 1048574 || nz > 1048574) continue;
                            key = ((uint64_t)nx) | ((uint64_t)ny << 20) | ((uint64_t)nz << 40);
                            vv = p3n_vox_find(T, key);
                            if (!vv || vv->w < 0.5f) continue;
                            nb[nn][0] = vv->sx / vv->w; nb[nn][1] = vv->sy / vv->w; nb[nn][2] = vv->sz / vv->w;
                            mean[0] += nb[nn][0]; mean[1] += nb[nn][1]; mean[2] += nb[nn][2];
                            nn++;
                            if (nn >= 27) { dz = 2; dy = 2; dx = 2; }
                        }
                        if (nn >= 4) {
                            double C[9] = { 0, 0, 0, 0, 0, 0, 0, 0, 0 };
                            double ev[3], V[9];
                            int oi[3] = { 0, 1, 2 }, k;
                            mean[0] /= nn; mean[1] /= nn; mean[2] /= nn;
                            for (a = 0; a < nn; a++) {
                                double d0 = nb[a][0] - mean[0], d1 = nb[a][1] - mean[1], d2 = nb[a][2] - mean[2];
                                C[0] += d0 * d0; C[1] += d0 * d1; C[2] += d0 * d2;
                                C[3] += d1 * d0; C[4] += d1 * d1; C[5] += d1 * d2;
                                C[6] += d2 * d0; C[7] += d2 * d1; C[8] += d2 * d2;
                            }
                            for (k = 0; k < 9; k++) C[k] /= (double)nn;
                            p3n_sym3(C, ev, V);
                            /* 特征值降序 */
                            for (a = 0; a < 3; a++) for (b = a + 1; b < 3; b++) if (ev[b] > ev[a]) {
                                double tv = ev[a]; ev[a] = ev[b]; ev[b] = tv;
                                { int tt = oi[a]; oi[a] = oi[b]; oi[b] = tt; }
                            }
                            {
                                double Rl[9], Ro[9];
                                double e0 = sqrt(fmax(ev[0], 0.0)), e1 = sqrt(fmax(ev[1], 0.0)), e2 = sqrt(fmax(ev[2], 0.0));
                                for (a = 0; a < 3; a++) for (b = 0; b < 3; b++) Rl[a * 3 + b] = V[a * 3 + oi[b]];
                                if (m3_det(Rl) < 0) { for (a = 0; a < 3; a++) Rl[a * 3 + 2] = -Rl[a * 3 + 2]; }
                                m3_mul(Rtot, Rl, Ro);
                                {
                                    float qt[4];
                                    p3n_mat_to_quat(Ro, qt);
                                    qw = qt[0]; qx = qt[1]; qy = qt[2]; qz = qt[3];
                                }
                                {
                                    double vx = T->voxel * metricScale;
                                    double sg0 = fmax(vx * 0.38, e0 * metricScale * 0.75);
                                    double sg1 = fmax(vx * 0.28, e1 * metricScale * 0.75);
                                    double sg2 = fmin(fmax(vx * 0.06, e2 * metricScale * 0.6), 0.35 * fmax(sg0, sg1));
                                    double mins = 0.003, maxs = 0.25;
                                    if (sg0 > maxs) sg0 = maxs; if (sg1 > maxs) sg1 = maxs; if (sg2 > maxs) sg2 = maxs;
                                    if (sg0 < mins) sg0 = mins; if (sg1 < mins) sg1 = mins; if (sg2 < mins) sg2 = mins;
                                    s0 = (float)log(sg0); s1 = (float)log(sg1); s2 = (float)log(sg2);
                                }
                            }
                        }
                    }
                    fxp = (lx[idx] - cx) * scale;
                    fyp = (ly[idx] - cy) * scale;
                    fzp = (lz[idx] - cz) * scale;
                    r->v[0] = (float)fxp; r->v[1] = (float)fyp; r->v[2] = (float)fzp;
                    r->v[3] = 0; r->v[4] = 0; r->v[5] = 0;
                    r->v[6] = (float)((lr[idx] / 255.0 - 0.5) / SH_C0);
                    r->v[7] = (float)((lg[idx] / 255.0 - 0.5) / SH_C0);
                    r->v[8] = (float)((lb[idx] / 255.0 - 0.5) / SH_C0);
                    r->v[9] = 2.2f;    /* opacity logit ≈ 0.90 */
                    r->v[10] = s0; r->v[11] = s1; r->v[12] = s2;
                    r->v[13] = qw; r->v[14] = qx; r->v[15] = qy; r->v[16] = qz;
                    if (count == 2048) {
                        if (fwrite(recs, sizeof(P3NPlyRec), count, f) != count) { _snprintf(err, (size_t)ecap, "写入 PLY 数据失败"); free(recs); goto fail; }
                        count = 0;
                    }
                }
                if (count > 0) {
                    if (fwrite(recs, sizeof(P3NPlyRec), count, f) != count) { _snprintf(err, (size_t)ecap, "写入 PLY 数据失败"); free(recs); goto fail; }
                }
                free(recs);
            }
            fclose(f); f = NULL;
        }
        st->gaussians = (int)outN;
        st->dense_vertices = (int)nlist;
        st->dims[0] = dims[0]; st->dims[1] = dims[1]; st->dims[2] = dims[2];
        st->scale_m = metricScale;
    }
    free(lx); free(ly); free(lz); free(ox); free(oy); free(oz);
    free(lr); free(lg); free(lb); free(lw); free(tmp);
    return 1;
fail:
    if (f) fclose(f);
    free(lx); free(ly); free(lz); free(ox); free(oy); free(oz);
    free(lr); free(lg); free(lb); free(lw); free(tmp);
    return 0;
}

/* =====================================================================
 * 对外入口
 * ===================================================================== */
static void p3n_norm_path(const char* in, char* out, size_t cap) {
    size_t i = 0;
    if (!out || cap == 0) return;
    if (!in) { out[0] = 0; return; }
    while (in[i] && i + 1 < cap) {
        out[i] = (in[i] == '\\') ? '/' : in[i];
        i++;
    }
    out[i] = 0;
}

/* ---- SfM 位姿/稀疏点缓存（断点续跑/同输入复用，跳过特征与 SfM） ---- */
static int p3n_cache_save(const char* path, P3NImage* imgs, int nimg, P3NPoint* pts, int npts) {
    FILE* f;
    int i, magic = 0x50334E43; /* P3NC */
    if (!path || !path[0]) return 0;
    f = fopen(path, "wb");
    if (!f) return 0;
    if (fwrite(&magic, sizeof(int), 1, f) != 1 || fwrite(&nimg, sizeof(int), 1, f) != 1) { fclose(f); return 0; }
    for (i = 0; i < nimg; i++) {
        int reg = imgs[i].registered;
        int w = imgs[i].w, h = imgs[i].h;
        fwrite(&w, sizeof(int), 1, f); fwrite(&h, sizeof(int), 1, f);
        fwrite(&imgs[i].fx, sizeof(double), 1, f); fwrite(&imgs[i].fy, sizeof(double), 1, f);
        fwrite(&imgs[i].cx, sizeof(double), 1, f); fwrite(&imgs[i].cy, sizeof(double), 1, f);
        fwrite(&reg, sizeof(int), 1, f);
        fwrite(imgs[i].R, sizeof(double), 9, f);
        fwrite(imgs[i].t, sizeof(double), 3, f);
        fwrite(imgs[i].C, sizeof(double), 3, f);
    }
    /* 仅保存存活稀疏点的位置与颜色（稠密/导出阶段无需特征与轨迹） */
    {
        int alive = 0, cnt = 0;
        for (i = 0; i < npts; i++) if (pts[i].alive) alive++;
        fwrite(&alive, sizeof(int), 1, f);
        for (i = 0; i < npts && cnt < alive; i++) {
            if (!pts[i].alive) continue;
            fwrite(pts[i].X, sizeof(double), 3, f);
            fwrite(pts[i].col, sizeof(double), 3, f);
            cnt++;
        }
    }
    fclose(f);
    return 1;
}
static int p3n_cache_load(const char* path, P3NImage* imgs, int nimg, P3NPoint** outPts, int* outN, P3NSfmOut* so, P3NativeStats* st) {
    FILE* f;
    int i, magic = 0, cn = 0;
    if (!path || !path[0]) return 0;
    f = fopen(path, "rb");
    if (!f) return 0;
    if (fread(&magic, sizeof(int), 1, f) != 1 || magic != 0x50334E43) { fclose(f); return 0; }
    if (fread(&cn, sizeof(int), 1, f) != 1 || cn != nimg) { fclose(f); return 0; }
    for (i = 0; i < nimg; i++) {
        int w = 0, h = 0, reg = 0;
        double fx, fy, cx, cy;
        if (fread(&w, sizeof(int), 1, f) != 1 || fread(&h, sizeof(int), 1, f) != 1) { fclose(f); return 0; }
        if (w != imgs[i].w || h != imgs[i].h) { fclose(f); return 0; }
        if (fread(&fx, sizeof(double), 1, f) != 1 || fread(&fy, sizeof(double), 1, f) != 1 ||
            fread(&cx, sizeof(double), 1, f) != 1 || fread(&cy, sizeof(double), 1, f) != 1) { fclose(f); return 0; }
        imgs[i].fx = fx; imgs[i].fy = fy; imgs[i].cx = cx; imgs[i].cy = cy;
        if (fread(&reg, sizeof(int), 1, f) != 1) { fclose(f); return 0; }
        imgs[i].registered = reg;
        if (fread(imgs[i].R, sizeof(double), 9, f) != 9 || fread(imgs[i].t, sizeof(double), 3, f) != 3 ||
            fread(imgs[i].C, sizeof(double), 3, f) != 3) { fclose(f); return 0; }
    }
    {
        int alive = 0, q, regCount = 0;
        P3NPoint* pts;
        if (fread(&alive, sizeof(int), 1, f) != 1 || alive < 3 || alive > 4000000) { fclose(f); return 0; }
        pts = (P3NPoint*)p3n_calloc((size_t)alive + 16, sizeof(P3NPoint));
        if (!pts) { fclose(f); return 0; }
        for (q = 0; q < alive; q++) {
            if (fread(pts[q].X, sizeof(double), 3, f) != 3 || fread(pts[q].col, sizeof(double), 3, f) != 3) { free(pts); fclose(f); return 0; }
            pts[q].alive = 1; pts[q].n = 0;
        }
        for (i = 0; i < nimg; i++) if (imgs[i].registered) regCount++;
        fclose(f);
        *outPts = pts; *outN = alive;
        if (so) {
            memset(so, 0, sizeof(*so));
            so->registered = regCount;
            so->npts_alive = alive;
        }
        if (st) { st->images_registered = regCount; st->sfm_points = alive; }
        return 1;
    }
}

const char* XzP3NativeEngineName(void) {
    return "xizhao-ondevice-photo3d (multi-scale-sift-lite + incremental-sfm + mvs-plane-sweep + voxel-3dgs-ply)";
}
int XzP3NativeAvailable(void) { return 1; }

int XzP3NativeReconstruct(const char** image_paths, int n_images,
                          const char* out_dir, const char* ply_out,
                          const P3NativeOpts* opts,
                          P3NativeLogFn logfn, P3NativeCancelFn cancelfn, void* ud,
                          P3NativeResult* res) {
    P3NCtx ctx;
    P3NImage* imgs = NULL;
    int nimg = 0;
    P3NBrief* brief = NULL;
    P3NPoint* pts = NULL;
    int npts = 0;
    P3NSfmOut so;
    P3NVoxTable table;
    int rc = 0, i, cacheLoaded = 0;
    int workMax = 960, denseMax = 256, maxViews = 14, maxPts = 80000, gridN = 88, nbrs = 3, levels = 48;
    int featMode = 1;
    int W = 0, H = 0;
    double t0;
    char err[512];
    char plyNorm[1100];
    char firstBad[300] = "";
    int failRead = 0, failDec = 0;
    const char* q;
    int* selIdx = NULL;
    int nsel = 0;
    memset(&ctx, 0, sizeof(ctx));
    memset(&so, 0, sizeof(so));
    memset(&table, 0, sizeof(table));
    err[0] = 0;
    if (!res) return -1;
    memset(res, 0, sizeof(*res));
    res->ok = 0;
    if (!image_paths || n_images < 3) {
        _snprintf(res->error, sizeof(res->error), "至少需要 3 张照片才能进行真实三维重建（当前 %d 张）", n_images > 0 ? n_images : 0);
        return -1;
    }
    if (!ply_out || !ply_out[0]) {
        _snprintf(res->error, sizeof(res->error), "缺少输出模型路径");
        return -1;
    }
    ctx.logfn = logfn; ctx.cancelfn = cancelfn; ctx.ud = ud;
    p3n_norm_path(ply_out, plyNorm, sizeof(plyNorm));
    if (p3n_dbg()) fprintf(stderr, "[p3n] ply_out=[%s] plyNorm=[%s] out_dir=[%s]\n", ply_out, plyNorm, out_dir ? out_dir : "");
    t0 = p3n_now_ms();
    q = (opts && opts->quality) ? opts->quality : "standard";
    if (!strcmp(q, "fast")) { workMax = 900; denseMax = 320; maxViews = 16; maxPts = 100000; gridN = 128; nbrs = 3; levels = 72; featMode = 1; }
    else if (!strcmp(q, "high")) { workMax = 1200; denseMax = 480; maxViews = 30; maxPts = 320000; gridN = 176; nbrs = 4; levels = 112; featMode = 3; }
    else { workMax = 1000; denseMax = 400; maxViews = 22; maxPts = 200000; gridN = 152; nbrs = 4; levels = 96; featMode = 2; }
    { const char* efm = getenv("P3N_FM"); if (efm) featMode = atoi(efm); }
    if (getenv("P3N_NODENSE")) denseMax = 0;
    if (opts && opts->max_side >= 320 && opts->max_side <= 1600) workMax = opts->max_side;
    if (opts && opts->max_points > 2000) maxPts = opts->max_points;
    if (opts && opts->no_dense) { denseMax = 0; }
    {
        int wantMax = (opts && opts->max_images > 0) ? opts->max_images : n_images;
        if (wantMax > n_images) wantMax = n_images;
        if (wantMax < 3) wantMax = 3;
        selIdx = (int*)p3n_alloc(sizeof(int) * (size_t)wantMax);
        if (!selIdx) { _snprintf(res->error, sizeof(res->error), "内存不足"); return -1; }
        if (wantMax == n_images) {
            for (i = 0; i < n_images; i++) selIdx[nsel++] = i;
        } else {
            double step = (double)n_images / (double)wantMax;
            int last = -1;
            for (i = 0; i < wantMax; i++) {
                int id = (int)floor((double)i * step + 0.5);
                if (id >= n_images) id = n_images - 1;
                if (id != last) { selIdx[nsel++] = id; last = id; }
            }
        }
    }
    imgs = (P3NImage*)p3n_calloc((size_t)nsel, sizeof(P3NImage));
    if (!imgs) { _snprintf(res->error, sizeof(res->error), "内存不足"); goto done; }
    p3n_log(&ctx, "load", 0.02, "正在解码输入照片…");
    /* 阶段 1：解码 + 缩放到统一工作分辨率 */
    for (i = 0; i < nsel; i++) {
        int len = 0;
        unsigned char* buf;
        int sw = 0, sh = 0, ch = 0;
        unsigned char* decoded;
        char npath[1200];
        if (p3n_is_cancelled(&ctx)) goto cancelled;
        p3n_norm_path(image_paths[selIdx[i]], npath, sizeof(npath));
        buf = p3n_read_file(npath, &len);
        if (!buf) { if (!failRead) { _snprintf(firstBad, sizeof(firstBad), "打开失败:%s", npath); firstBad[sizeof(firstBad)-1]=0; } failRead++; continue; }
        decoded = stbi_load_from_memory(buf, len, &sw, &sh, &ch, 3);
        free(buf);
        if (!decoded || sw <= 0 || sh <= 0) { if (decoded) stbi_image_free(decoded); if (!failDec) { _snprintf(firstBad, sizeof(firstBad), "解码失败:%s len=%d", npath, len); firstBad[sizeof(firstBad)-1]=0; } failDec++; continue; }
        if (W == 0) {
            if (sw >= sh) { W = workMax; H = (int)floor((double)workMax * sh / sw + 0.5); }
            else { H = workMax; W = (int)floor((double)workMax * sw / sh + 0.5); }
            if (H < 16) H = 16; if (W < 16) W = 16;
        }
        {
            P3NImage* im = &imgs[nimg];
            _snprintf(im->path, sizeof(im->path), "%s", npath);
            im->path[sizeof(im->path) - 1] = 0;
            im->w = W; im->h = H;
            im->rgb = p3n_resize_rgb(decoded, sw, sh, W, H);
            stbi_image_free(decoded);
            im->gray = im->rgb ? p3n_rgb_to_gray(im->rgb, W, H) : NULL;
            im->fx = im->fy = 0.667 * (double)(W > H ? W : H);
            im->cx = W * 0.5; im->cy = H * 0.5;
            im->registered = 0;
            if (!im->rgb || !im->gray) { free(im->rgb); free(im->gray); memset(im, 0, sizeof(*im)); continue; }
            nimg++;
        }
        if ((i & 1) == 0) {
            char msg[128];
            _snprintf(msg, sizeof(msg), "已解码 %d/%d 张照片（工作分辨率 %dx%d）", nimg, nsel, W, H);
            msg[sizeof(msg) - 1] = 0;
            p3n_log(&ctx, "load", 0.02 + 0.06 * ((double)(i + 1) / (double)nsel), msg);
        }
    }
    if (nimg < 3) {
        _snprintf(res->error, sizeof(res->error), "有效照片不足（成功解码 %d 张，读文件失败 %d，解码失败 %d，示例：%s）", nimg, failRead, failDec, firstBad);
        goto done;
    }
    res->stats.images_total = nsel;
    res->stats.images_loaded = nimg;
    {
        const char* cpin = (opts && opts->sfm_cache_path && opts->sfm_cache_path[0]) ? opts->sfm_cache_path : getenv("P3N_CACHE");
    if (cpin && cpin[0]) {
        char cpath[1200];
        p3n_norm_path(cpin, cpath, sizeof(cpath));
        if (p3n_cache_load(cpath, imgs, nimg, &pts, &npts, &so, &res->stats)) {
            cacheLoaded = 1;
            p3n_log(&ctx, "cache", 0.30, "已命中 SfM 位姿缓存，跳过特征提取与 SfM，直接进入稠密重建…");
        }
    }
    if (!cacheLoaded) {
    p3n_log(&ctx, "load", 0.08, "照片解码完成，开始提取多尺度特征…");

    /* 阶段 2：特征提取 */
    brief = (P3NBrief*)p3n_alloc(sizeof(P3NBrief));
    if (!brief) { _snprintf(res->error, sizeof(res->error), "内存不足"); goto done; }
    p3n_brief_init(brief);
    for (i = 0; i < nimg; i++) {
        int nf = 0;
        if (p3n_is_cancelled(&ctx)) goto cancelled;
        p3n_extract_features(imgs[i].gray, imgs[i].w, imgs[i].h, brief, featMode, &imgs[i].feat, &nf);
        imgs[i].nfeat = nf;
        res->stats.features_total += nf;
        {
            char msg[128];
            _snprintf(msg, sizeof(msg), "特征提取 %d/%d 张（累计 %d 个特征点）", i + 1, nimg, res->stats.features_total);
            msg[sizeof(msg) - 1] = 0;
            p3n_log(&ctx, "feature", 0.08 + 0.15 * ((double)(i + 1) / (double)nimg), msg);
        }
    }
    free(brief); brief = NULL;
    p3n_log(&ctx, "match", 0.24, "开始特征匹配与几何验证…");

    /* 阶段 3：SfM */
    if (!p3n_run_sfm(imgs, nimg, &pts, &npts, imgs[0].fx, imgs[0].cx, imgs[0].cy, &ctx, &so)) {
        if (p3n_is_cancelled(&ctx)) goto cancelled;
        _snprintf(res->error, sizeof(res->error),
                  "真实 SfM 失败：未能从照片中建立足够可靠的相机位姿与三维点（已解码 %d 张，有效特征 %d 个）；请确保照片拍摄同一场景、视角有重叠、画面清晰且光照正常",
                  nimg, res->stats.features_total);
        goto done;
    }
    res->stats.images_registered = so.registered;
    res->stats.sfm_points = so.npts_alive;
    res->stats.pairs_tested = so.pairs_tested;
    res->stats.pairs_valid = so.pairs_valid;
    {
        char msg[200];
        _snprintf(msg, sizeof(msg), "SfM 完成：配准 %d/%d 张照片，稀疏点 %d 个，有效匹配对 %d 对",
                  so.registered, nimg, so.npts_alive, so.pairs_valid);
        msg[sizeof(msg) - 1] = 0;
        p3n_log(&ctx, "sfm", 0.66, msg);
    }
    {
        const char* cpin = (opts && opts->sfm_cache_path && opts->sfm_cache_path[0]) ? opts->sfm_cache_path : getenv("P3N_CACHE");
        if (cpin && cpin[0] && so.registered >= 3 && so.npts_alive >= 30) {
            char cpath[1200];
            p3n_norm_path(cpin, cpath, sizeof(cpath));
            p3n_cache_save(cpath, imgs, nimg, pts, npts);
        }
    }
    }
    }
    if (so.registered < 3 || so.npts_alive < 30) {
        _snprintf(res->error, sizeof(res->error),
                  "SfM 重建结果不足：仅配准 %d/%d 张照片、%d 个稀疏点；请增加照片数量/重叠度或更换更清晰的照片",
                  so.registered, nimg, so.npts_alive);
        goto done;
    }

    /* 阶段 4：稠密重建 + 体素融合 */
    p3n_log(&ctx, "dense", 0.68, "开始多视图深度与体素融合…");
    if (denseMax > 0) {
        if (!p3n_dense_voxelize(imgs, nimg, pts, npts, denseMax, maxViews, nbrs, levels, gridN,
                                (opts && opts->assumed_height_m > 0.5) ? opts->assumed_height_m : 2.6,
                                &table, &ctx, &res->stats)) {
            if (p3n_is_cancelled(&ctx)) goto cancelled;
            _snprintf(res->error, sizeof(res->error), "稠密重建失败：多视图深度一致性不足或视角重叠不够，无法生成有效表面点");
            goto done;
        }
    } else {
        /* 仅稀疏点云：按稀疏点包围盒建表 */
        int m = 0;
        double bmin[3] = { 1e30, 1e30, 1e30 }, bmax[3] = { -1e30, -1e30, -1e30 };
        for (i = 0; i < npts; i++) if (pts[i].alive) {
            int k;
            m++;
            for (k = 0; k < 3; k++) { if (pts[i].X[k] < bmin[k]) bmin[k] = pts[i].X[k]; if (pts[i].X[k] > bmax[k]) bmax[k] = pts[i].X[k]; }
        }
        if (m < 4) { _snprintf(res->error, sizeof(res->error), "稀疏点不足，无法导出模型"); goto done; }
        {
            double ext = 0;
            int k;
            for (k = 0; k < 3; k++) { double d = bmax[k] - bmin[k]; if (d < 1e-4) d = 1e-4; ext += d * d; }
            if (!p3n_vox_init(&table, 1 << 16, sqrt(ext) / 90.0, bmin[0], bmin[1], bmin[2])) {
                _snprintf(res->error, sizeof(res->error), "内存不足（体素表）");
                goto done;
            }
            for (i = 0; i < npts; i++) if (pts[i].alive) {
                p3n_vox_add(&table, p3n_vkey(&table, pts[i].X[0], pts[i].X[1], pts[i].X[2]),
                            pts[i].X[0], pts[i].X[1], pts[i].X[2], pts[i].col[0], pts[i].col[1], pts[i].col[2], 1.0);
            }
        }
    }
    if (p3n_is_cancelled(&ctx)) goto cancelled;

    /* 阶段 5：导出 PLY */
    p3n_log(&ctx, "export", 0.88, "正在归一化并导出 3DGS PLY（高斯点云）…");
    res->stats.sparse_points_kept = so.npts_alive;
    {
        P3NExportXform xf;
        memset(&xf, 0, sizeof(xf));
        m3_identity(xf.Rtot);
        xf.metricScale = 1.0;
        if (!p3n_export_ply(&table, imgs, nimg,
                        (opts && opts->assumed_height_m > 0.5) ? opts->assumed_height_m : 2.6,
                        maxPts, plyNorm, (opts && opts->align_ref_ply && opts->align_ref_ply[0]) ? opts->align_ref_ply : getenv("P3N_ALIGN_REF"), &xf, &res->stats, err, sizeof(err))) {
        _snprintf(res->error, sizeof(res->error), "%s", err[0] ? err : "导出 PLY 模型失败");
        goto done;
        }
        if (p3n_dbg() && pts) {
            double se1 = 0, se2 = 0; int nchk = 0, pi2;
            for (pi2 = 0; pi2 < npts; pi2++) {
                P3NPoint* P = &pts[pi2];
                double pf[3];
                int q2;
                if (!P->alive) continue;
                pf[0] = xf.metricScale * (xf.Rtot[0] * P->X[0] + xf.Rtot[1] * P->X[1] + xf.Rtot[2] * P->X[2]) + xf.b[0];
                pf[1] = xf.metricScale * (xf.Rtot[3] * P->X[0] + xf.Rtot[4] * P->X[1] + xf.Rtot[5] * P->X[2]) + xf.b[1];
                pf[2] = xf.metricScale * (xf.Rtot[6] * P->X[0] + xf.Rtot[7] * P->X[1] + xf.Rtot[8] * P->X[2]) + xf.b[2];
                for (q2 = 0; q2 < P->n; q2++) {
                    int ci3 = P->img[q2];
                    double e2, xc[3], det;
                    if (!imgs[ci3].registered) continue;
                    e2 = p3n_reproj_err2(&imgs[ci3], imgs[ci3].R, imgs[ci3].t, P->X, imgs[ci3].feat[P->kp[q2]].x, imgs[ci3].feat[P->kp[q2]].y);
                    se1 += sqrt(e2);
                    {
                        double Rv[9], tv[3], Xc[3];
                        int r2, c2, k2;
                        for (r2 = 0; r2 < 3; r2++) for (c2 = 0; c2 < 3; c2++) {
                            double s2 = 0;
                            for (k2 = 0; k2 < 3; k2++) s2 += imgs[ci3].R[r2 * 3 + k2] * xf.Rtot[c2 * 3 + k2];
                            Rv[r2 * 3 + c2] = s2;
                        }
                        for (r2 = 0; r2 < 3; r2++) {
                            tv[r2] = xf.metricScale * imgs[ci3].t[r2] - (Rv[r2 * 3] * xf.b[0] + Rv[r2 * 3 + 1] * xf.b[1] + Rv[r2 * 3 + 2] * xf.b[2]);
                        }
                        m3_mulv(Rv, pf, Xc);
                        Xc[0] += tv[0]; Xc[1] += tv[1]; Xc[2] += tv[2];
                        if (Xc[2] > 1e-6) {
                            double du = imgs[ci3].fx * Xc[0] / Xc[2] + imgs[ci3].cx - imgs[ci3].feat[P->kp[q2]].x;
                            double dv = imgs[ci3].fy * Xc[1] / Xc[2] + imgs[ci3].cy - imgs[ci3].feat[P->kp[q2]].y;
                            se2 += sqrt(du * du + dv * dv);
                        } else se2 += 100.0;
                    }
                    nchk++;
                }
            }
            if (nchk > 0) fprintf(stderr, "[p3n] selfcheck obs=%d rmsSfM=%.3f rmsExport=%.3f\n", nchk, se1 / nchk, se2 / nchk);
        }
        res->stats.aligned = xf.aligned;
        /* 导出最终坐标系下的相机位姿（供渲染/指标评估与追溯；3x4 行主序 viewmat，K 为工作分辨率内参） */
        if (out_dir && out_dir[0]) {
            char cj[1200];
            _snprintf(cj, sizeof(cj), "%s/cameras.json", out_dir);
            cj[sizeof(cj) - 1] = 0;
            {
                FILE* jf = fopen(cj, "wb");
                if (jf) {
                    int ci2, first = 1;
                    double RtT[9];
                    int r2, c2;
                    for (r2 = 0; r2 < 3; r2++) for (c2 = 0; c2 < 3; c2++) RtT[r2 * 3 + c2] = xf.Rtot[c2 * 3 + r2];
                    fprintf(jf, "{\"schema\":\"xizhao-native-cameras-v1\",\"aligned\":%d,\"metric_scale\":%.9g,\"images\":[", xf.aligned, xf.metricScale);
                    for (ci2 = 0; ci2 < nimg; ci2++) {
                        const char* base;
                        double Rv[9], tv[3], Rvb[3];
                        int q2;
                        if (!imgs[ci2].registered) continue;
                        base = strrchr(imgs[ci2].path, '/');
                        if (base) base++; else base = imgs[ci2].path;
                        {
                            int rr, cc;
                            for (rr = 0; rr < 3; rr++) for (cc = 0; cc < 3; cc++) {
                                double s2 = 0;
                                int kk;
                                for (kk = 0; kk < 3; kk++) s2 += imgs[ci2].R[rr * 3 + kk] * RtT[kk * 3 + cc];
                                Rv[rr * 3 + cc] = s2;
                            }
                        }
                        for (q2 = 0; q2 < 3; q2++) Rvb[q2] = Rv[q2 * 3] * xf.b[0] + Rv[q2 * 3 + 1] * xf.b[1] + Rv[q2 * 3 + 2] * xf.b[2];
                        for (q2 = 0; q2 < 3; q2++) tv[q2] = xf.metricScale * imgs[ci2].t[q2] - Rvb[q2];
                        if (!first) fprintf(jf, ",");
                        first = 0;
                        fprintf(jf, "{\"name\":\"%s\",\"width\":%d,\"height\":%d,\"fx\":%.6f,\"fy\":%.6f,\"cx\":%.6f,\"cy\":%.6f,\"viewmat\":[%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g,%.9g]}",
                                base, imgs[ci2].w, imgs[ci2].h, imgs[ci2].fx, imgs[ci2].fy, imgs[ci2].cx, imgs[ci2].cy,
                                Rv[0], Rv[1], Rv[2], tv[0], Rv[3], Rv[4], Rv[5], tv[1], Rv[6], Rv[7], Rv[8], tv[2]);
                    }
                    fprintf(jf, "]}");
                    fclose(jf);
                }
            }
        }
    }
    if (res->stats.gaussians < 100) {
        _snprintf(res->error, sizeof(res->error), "重建结果点数过少（%d），已放弃输出", res->stats.gaussians);
        remove(plyNorm);
        goto done;
    }
    _snprintf(res->ply_path, sizeof(res->ply_path), "%s", plyNorm);
    res->ply_path[sizeof(res->ply_path) - 1] = 0;
    res->stats.elapsed_ms = p3n_now_ms() - t0;
    res->ok = 1;
    {
        char msg[220];
        _snprintf(msg, sizeof(msg), "端侧真实重建完成：%d 视角 / %d 高斯点（%.2f×%.2f×%.2f m），耗时 %.1fs",
                  res->stats.images_registered, res->stats.gaussians,
                  res->stats.dims[0], res->stats.dims[1], res->stats.dims[2],
                  res->stats.elapsed_ms / 1000.0);
        msg[sizeof(msg) - 1] = 0;
        p3n_log(&ctx, "done", 1.0, msg);
    }
    rc = 0;
    goto done;
cancelled:
    res->cancelled = 1;
    res->ok = 0;
    _snprintf(res->error, sizeof(res->error), "任务已取消（端侧重建已中止）");
    rc = 1;
done:
    if (imgs) {
        for (i = 0; i < nimg; i++) {
            free(imgs[i].rgb);
            free(imgs[i].gray);
            free(imgs[i].feat);
            free(imgs[i].drgb);
            free(imgs[i].dgray);
        }
        free(imgs);
    }
    free(brief);
    free(pts);
    free(selIdx);
    p3n_vox_free(&table);
    (void)out_dir;
    return rc;
}
