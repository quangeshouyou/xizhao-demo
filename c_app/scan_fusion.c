/* scan_fusion.c - 多设备现场扫描点云融合 核心算法实现（纯 C）
 * 依赖：标准 C 库、math.h、cJSON（仅用于生成报告 JSON）。
 * 矩阵约定见 scan_fusion.h：4x4 行主序，列向量 p' = T * [p;1]。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "scan_fusion.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <float.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ============================ 基础工具 ============================ */

static int SfFiniteF(float v) {
    return (v == v) && (v < FLT_MAX) && (v > -FLT_MAX);
}

static int SfFiniteD(double v) {
    return (v == v) && (v < DBL_MAX) && (v > -DBL_MAX);
}

void SfFreeCloud(SfCloud* cloud) {
    if (!cloud) return;
    if (cloud->xyz) free(cloud->xyz);
    cloud->xyz = NULL;
    cloud->count = 0;
    cloud->voxelScale = 0.0f;
}

static void SfSetCloud(SfCloud* out, float* xyz, int count, float voxelScale) {
    if (out->xyz) free(out->xyz);
    out->xyz = xyz;
    out->count = count;
    out->voxelScale = voxelScale;
}

static void SfIdentity4(float T[16]) {
    int i;
    for (i = 0; i < 16; i++) T[i] = 0.0f;
    T[0] = T[5] = T[10] = T[15] = 1.0f;
}

/* 过滤有限坐标并拷贝为紧凑数组 */
static int SfCopyValid(const SfCloud* in, SfCloud* out) {
    int i, n = 0;
    float* buf;
    if (!in || !out || in->count <= 0 || !in->xyz) {
        SfFreeCloud(out);
        return 0;
    }
    buf = (float*)malloc((size_t)in->count * 3 * sizeof(float));
    if (!buf) {
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < in->count; i++) {
        float x = in->xyz[i * 3 + 0];
        float y = in->xyz[i * 3 + 1];
        float z = in->xyz[i * 3 + 2];
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        buf[n * 3 + 0] = x;
        buf[n * 3 + 1] = y;
        buf[n * 3 + 2] = z;
        n++;
    }
    if (n == 0) {
        free(buf);
        SfFreeCloud(out);
        return 0;
    }
    if (n != in->count) buf = (float*)realloc(buf, (size_t)n * 3 * sizeof(float));
    SfSetCloud(out, buf, n, in->voxelScale);
    return 1;
}

static double SfDiagD(const float* pts, int n) {
    int i;
    double mn[3], mx[3], d2;
    if (!pts || n <= 0) return 0.0;
    for (i = 0; i < 3; i++) { mn[i] = DBL_MAX; mx[i] = -DBL_MAX; }
    for (i = 0; i < n; i++) {
        int k;
        for (k = 0; k < 3; k++) {
            double v = (double)pts[i * 3 + k];
            if (v < mn[k]) mn[k] = v;
            if (v > mx[k]) mx[k] = v;
        }
    }
    d2 = 0.0;
    for (i = 0; i < 3; i++) {
        double e = mx[i] - mn[i];
        d2 += e * e;
    }
    return sqrt(d2);
}

int SfCloudFromPoints(SfCloud* out, const float* xyz, int count) {
    int i, n = 0;
    float* buf;
    if (!out) return 0;
    if (!xyz || count <= 0) {
        SfFreeCloud(out);
        return 0;
    }
    buf = (float*)malloc((size_t)count * 3 * sizeof(float));
    if (!buf) {
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < count; i++) {
        float x = xyz[i * 3 + 0], y = xyz[i * 3 + 1], z = xyz[i * 3 + 2];
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        buf[n * 3 + 0] = x; buf[n * 3 + 1] = y; buf[n * 3 + 2] = z;
        n++;
    }
    if (n == 0) {
        free(buf);
        SfFreeCloud(out);
        return 0;
    }
    if (n != count) buf = (float*)realloc(buf, (size_t)n * 3 * sizeof(float));
    SfSetCloud(out, buf, n, 0.0f);
    return 1;
}

int SfTransformCloud(const SfCloud* in, const float* T4x4, SfCloud* out) {
    int i, n = 0;
    float* buf;
    float T[16];
    if (!in || !out || in->count <= 0 || !in->xyz) {
        SfFreeCloud(out);
        return 0;
    }
    if (T4x4) memcpy(T, T4x4, sizeof(T)); else SfIdentity4(T);
    buf = (float*)malloc((size_t)in->count * 3 * sizeof(float));
    if (!buf) {
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < in->count; i++) {
        float x = in->xyz[i * 3 + 0], y = in->xyz[i * 3 + 1], z = in->xyz[i * 3 + 2];
        float ox, oy, oz;
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        ox = T[0] * x + T[1] * y + T[2] * z + T[3];
        oy = T[4] * x + T[5] * y + T[6] * z + T[7];
        oz = T[8] * x + T[9] * y + T[10] * z + T[11];
        if (!SfFiniteF(ox) || !SfFiniteF(oy) || !SfFiniteF(oz)) continue;
        buf[n * 3 + 0] = ox; buf[n * 3 + 1] = oy; buf[n * 3 + 2] = oz;
        n++;
    }
    if (n == 0) {
        free(buf);
        SfFreeCloud(out);
        return 0;
    }
    if (n != in->count) buf = (float*)realloc(buf, (size_t)n * 3 * sizeof(float));
    SfSetCloud(out, buf, n, in->voxelScale);
    return 1;
}

/* ============================ 3x3 线性代数 ============================ */

static double SfDet3(const double M[9]) {
    return M[0] * (M[4] * M[8] - M[5] * M[7])
         - M[1] * (M[3] * M[8] - M[5] * M[6])
         + M[2] * (M[3] * M[7] - M[4] * M[6]);
}

/* 对称 3x3 矩阵 Jacobi 特征分解。
 * A 行主序输入；输出特征值降序 eval[3]，特征向量矩阵 V 行主序，列 j 为 eval[j]
 * 对应特征向量，且强制 det(V)>0（右手基）。 */
static void SfJacobiEigen3(const double A[9], double eval[3], double V[9]) {
    double a[3][3], v[3][3];
    int i, j, k, it, p, q;
    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++) {
            a[i][j] = A[i * 3 + j];
            v[i][j] = (i == j) ? 1.0 : 0.0;
        }
    for (it = 0; it < 100; it++) {
        double maxoff = 0.0;
        p = 0; q = 1;
        for (i = 0; i < 3; i++)
            for (j = i + 1; j < 3; j++) {
                double av = fabs(a[i][j]);
                if (av > maxoff) { maxoff = av; p = i; q = j; }
            }
        if (maxoff < 1e-16) break;
        {
            double app = a[p][p], aqq = a[q][q], apq = a[p][q];
            double theta = 0.5 * atan2(2.0 * apq, aqq - app);
            double c = cos(theta), s = sin(theta);
            double np, nq;
            a[p][p] = c * c * app - 2.0 * s * c * apq + s * s * aqq;
            a[q][q] = s * s * app + 2.0 * s * c * apq + c * c * aqq;
            a[p][q] = a[q][p] = 0.0;
            for (k = 0; k < 3; k++) {
                if (k == p || k == q) continue;
                np = c * a[k][p] - s * a[k][q];
                nq = s * a[k][p] + c * a[k][q];
                a[k][p] = a[p][k] = np;
                a[k][q] = a[q][k] = nq;
            }
            for (k = 0; k < 3; k++) {
                double vip = v[k][p], viq = v[k][q];
                v[k][p] = c * vip - s * viq;
                v[k][q] = s * vip + c * viq;
            }
        }
    }
    for (i = 0; i < 3; i++) eval[i] = a[i][i];
    /* 特征值降序选择排序 */
    for (i = 0; i < 2; i++) {
        int best = i;
        for (j = i + 1; j < 3; j++)
            if (eval[j] > eval[best]) best = j;
        if (best != i) {
            double t = eval[i]; eval[i] = eval[best]; eval[best] = t;
            for (k = 0; k < 3; k++) {
                t = v[k][i]; v[k][i] = v[k][best]; v[k][best] = t;
            }
        }
    }
    for (i = 0; i < 3; i++)
        for (j = 0; j < 3; j++) V[i * 3 + j] = v[i][j];
    if (SfDet3(V) < 0.0) {
        for (i = 0; i < 3; i++) V[i * 3 + 2] = -V[i * 3 + 2];
    }
}

/* 加权 Kabsch / Umeyama 核心。weights 可 NULL；src/dst 为 n*3。
 * 输出 4x4 行主序 double 变换 dst ≈ s * R * src + t。 */
static int SfKabschCore(const float* src, const float* dst, const double* weights,
                        int n, int withScale, double T[16]) {
    int i, r, c, k;
    double sw = 0.0, ms[3] = {0, 0, 0}, md[3] = {0, 0, 0};
    double H[3][3], AtA[9], eval[3], V[9], U[3][3], R[3][3];
    int have[3] = {0, 0, 0};
    double s0, eps, scale, num, den;
    if (!src || !dst || n < 1) return 0;
    for (i = 0; i < n; i++) {
        double w = weights ? weights[i] : 1.0;
        double px = src[i * 3 + 0], py = src[i * 3 + 1], pz = src[i * 3 + 2];
        double qx = dst[i * 3 + 0], qy = dst[i * 3 + 1], qz = dst[i * 3 + 2];
        if (!SfFiniteD(w) || w < 0.0) return 0;
        if (!SfFiniteF((float)px) || !SfFiniteF((float)py) || !SfFiniteF((float)pz) ||
            !SfFiniteF((float)qx) || !SfFiniteF((float)qy) || !SfFiniteF((float)qz)) return 0;
        if (w == 0.0) continue;
        sw += w;
        ms[0] += w * px; ms[1] += w * py; ms[2] += w * pz;
        md[0] += w * qx; md[1] += w * qy; md[2] += w * qz;
    }
    if (sw < 1e-15) return 0;
    for (i = 0; i < 3; i++) { ms[i] /= sw; md[i] /= sw; }
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++) H[r][c] = 0.0;
    for (i = 0; i < n; i++) {
        double w = weights ? weights[i] : 1.0;
        double ps[3], qd[3];
        if (w == 0.0) continue;
        ps[0] = src[i * 3 + 0] - ms[0];
        ps[1] = src[i * 3 + 1] - ms[1];
        ps[2] = src[i * 3 + 2] - ms[2];
        qd[0] = dst[i * 3 + 0] - md[0];
        qd[1] = dst[i * 3 + 1] - md[1];
        qd[2] = dst[i * 3 + 2] - md[2];
        for (r = 0; r < 3; r++)
            for (c = 0; c < 3; c++)
                H[r][c] += w * ps[r] * qd[c];
    }
    /* AtA = H^T H */
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++) {
            double sum = 0.0;
            for (k = 0; k < 3; k++) sum += H[k][r] * H[k][c];
            AtA[r * 3 + c] = sum;
        }
    SfJacobiEigen3(AtA, eval, V);
    s0 = sqrt(eval[0] > 0.0 ? eval[0] : 0.0);
    if (s0 < 1e-12) return 0;
    eps = 1e-10 * s0 + 1e-15;
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++) U[r][c] = 0.0;
    for (i = 0; i < 3; i++) {
        double si = sqrt(eval[i] > 0.0 ? eval[i] : 0.0);
        if (si > eps) {
            double v[3], u[3], norm2 = 0.0, norm;
            v[0] = V[0 * 3 + i]; v[1] = V[1 * 3 + i]; v[2] = V[2 * 3 + i];
            for (r = 0; r < 3; r++)
                u[r] = (H[r][0] * v[0] + H[r][1] * v[1] + H[r][2] * v[2]) / si;
            for (k = 0; k < i; k++) {
                if (!have[k]) continue;
                {
                    double dot = u[0] * U[0][k] + u[1] * U[1][k] + u[2] * U[2][k];
                    u[0] -= dot * U[0][k];
                    u[1] -= dot * U[1][k];
                    u[2] -= dot * U[2][k];
                }
            }
            for (r = 0; r < 3; r++) norm2 += u[r] * u[r];
            norm = sqrt(norm2);
            if (norm > 1e-8) {
                for (r = 0; r < 3; r++) U[r][i] = u[r] / norm;
                have[i] = 1;
            }
        }
    }
    /* 补全缺失的正交列（退化/秩亏情况） */
    for (i = 0; i < 3; i++) {
        if (have[i]) continue;
        {
            int axis, bestAxis = -1;
            double bestN2 = -1.0, bestVec[3] = {0, 0, 0};
            for (axis = 0; axis < 3; axis++) {
                double cand[3] = {0, 0, 0}, n2 = 0.0;
                int j;
                cand[axis] = 1.0;
                for (j = 0; j < 3; j++) {
                    if (j == i || !have[j]) continue;
                    {
                        double dot = cand[0] * U[0][j] + cand[1] * U[1][j] + cand[2] * U[2][j];
                        cand[0] -= dot * U[0][j];
                        cand[1] -= dot * U[1][j];
                        cand[2] -= dot * U[2][j];
                    }
                }
                n2 = cand[0] * cand[0] + cand[1] * cand[1] + cand[2] * cand[2];
                if (n2 > bestN2) {
                    bestN2 = n2; bestAxis = axis;
                    bestVec[0] = cand[0]; bestVec[1] = cand[1]; bestVec[2] = cand[2];
                }
            }
            if (bestAxis < 0 || bestN2 < 1e-10) return 0;
            {
                double norm = sqrt(bestN2);
                for (r = 0; r < 3; r++) U[r][i] = bestVec[r] / norm;
                have[i] = 1;
            }
        }
    }
    /* R = V * U^T */
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++) {
            double sum = 0.0;
            for (k = 0; k < 3; k++) sum += V[r * 3 + k] * U[c][k];
            R[r][c] = sum;
        }
    if (SfDet3((const double*)&R[0][0]) < 0.0) {
        /* 反射修正：翻转最小奇异值对应的秩 1 项 */
        for (r = 0; r < 3; r++)
            for (c = 0; c < 3; c++)
                R[r][c] -= 2.0 * V[r * 3 + 2] * U[c][2];
    }
    scale = 1.0;
    if (withScale) {
        num = 0.0; den = 0.0;
        for (i = 0; i < n; i++) {
            double w = weights ? weights[i] : 1.0;
            double ps[3], qd[3], rp[3];
            if (w == 0.0) continue;
            ps[0] = src[i * 3 + 0] - ms[0];
            ps[1] = src[i * 3 + 1] - ms[1];
            ps[2] = src[i * 3 + 2] - ms[2];
            qd[0] = dst[i * 3 + 0] - md[0];
            qd[1] = dst[i * 3 + 1] - md[1];
            qd[2] = dst[i * 3 + 2] - md[2];
            for (r = 0; r < 3; r++)
                rp[r] = R[r][0] * ps[0] + R[r][1] * ps[1] + R[r][2] * ps[2];
            num += w * (qd[0] * rp[0] + qd[1] * rp[1] + qd[2] * rp[2]);
            den += w * (ps[0] * ps[0] + ps[1] * ps[1] + ps[2] * ps[2]);
        }
        if (den < 1e-15) return 0;
        scale = num / den;
    }
    {
        double t[3];
        for (r = 0; r < 3; r++) {
            t[r] = md[r] - scale * (R[r][0] * ms[0] + R[r][1] * ms[1] + R[r][2] * ms[2]);
        }
        for (r = 0; r < 3; r++) {
            for (c = 0; c < 3; c++) T[r * 4 + c] = scale * R[r][c];
            T[r * 4 + 3] = t[r];
        }
        T[12] = T[13] = T[14] = 0.0;
        T[15] = 1.0;
    }
    return 1;
}

int SfKabsch(const float* srcPts, const float* dstPts, int count, int withScale, float T[16]) {
    double Td[16];
    int i;
    if (!T || !srcPts || !dstPts || count < 3) return 0;
    if (!SfKabschCore(srcPts, dstPts, NULL, count, withScale, Td)) return 0;
    for (i = 0; i < 16; i++) T[i] = (float)Td[i];
    return 1;
}

int SfAnchorAlign(const float* anchorSrc, const float* anchorDst, int count, float T[16]) {
    if (!T || !anchorSrc || !anchorDst || count < 3) return 0;
    return SfKabsch(anchorSrc, anchorDst, count, 0, T);
}

/* ============================ 体素哈希 ============================ */

typedef struct {
    int ix, iy, iz;
    int used;
    int val;
} SfVoxSlot;

static unsigned int SfHash3(int x, int y, int z) {
    unsigned int h = (unsigned int)x * 73856093u
                   ^ (unsigned int)y * 19349663u
                   ^ (unsigned int)z * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}

static size_t SfNextPow2(size_t n) {
    size_t c = 16;
    while (c < n) {
        if (c > (size_t)1 << 30) return c;
        c <<= 1;
    }
    return c;
}

static int SfVoxelCoord(float x, float y, float z, float s, int* ix, int* iy, int* iz) {
    double fx, fy, fz;
    if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) return 0;
    if (!(s > 0.0f)) return 0;
    fx = floor((double)x / (double)s + 0.5);
    fy = floor((double)y / (double)s + 0.5);
    fz = floor((double)z / (double)s + 0.5);
    if (!(fx > -2147483000.0 && fx < 2147483000.0 &&
          fy > -2147483000.0 && fy < 2147483000.0 &&
          fz > -2147483000.0 && fz < 2147483000.0)) return 0;
    *ix = (int)fx; *iy = (int)fy; *iz = (int)fz;
    return 1;
}

static size_t SfVoxFind(SfVoxSlot* tab, size_t cap, int ix, int iy, int iz, int* isNew) {
    size_t mask = cap - 1;
    size_t pos = (size_t)SfHash3(ix, iy, iz) & mask;
    while (tab[pos].used) {
        if (tab[pos].ix == ix && tab[pos].iy == iy && tab[pos].iz == iz) {
            if (isNew) *isNew = 0;
            return pos;
        }
        pos = (pos + 1) & mask;
    }
    tab[pos].used = 1;
    tab[pos].ix = ix; tab[pos].iy = iy; tab[pos].iz = iz;
    tab[pos].val = 0;
    if (isNew) *isNew = 1;
    return pos;
}

static float SfAutoVoxel(const float* a, int na, const float* b, int nb, float voxelSize) {
    if (voxelSize > 0.0f) return voxelSize;
    {
        double da = SfDiagD(a, na);
        double db = SfDiagD(b, nb);
        double d = da > db ? da : db;
        double v = d / 150.0;
        if (v < 1e-4) v = 1e-4;
        return (float)v;
    }
}

int SfVoxelDownsample(const SfCloud* cloud, float voxelSize, SfCloud* out) {
    int i, nValid = 0, nAcc = 0;
    size_t cap;
    SfVoxSlot* tab;
    double* sx; double* sy; double* sz;
    int* cnt;
    float* buf;
    if (!cloud || !out || cloud->count <= 0 || !cloud->xyz) {
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < cloud->count; i++) {
        float x = cloud->xyz[i * 3], y = cloud->xyz[i * 3 + 1], z = cloud->xyz[i * 3 + 2];
        if (SfFiniteF(x) && SfFiniteF(y) && SfFiniteF(z)) nValid++;
    }
    if (nValid == 0) {
        SfFreeCloud(out);
        return 0;
    }
    if (voxelSize <= 0.0f) {
        float* copy;
        int n = 0;
        copy = (float*)malloc((size_t)nValid * 3 * sizeof(float));
        if (!copy) {
            SfFreeCloud(out);
            return 0;
        }
        for (i = 0; i < cloud->count; i++) {
            float x = cloud->xyz[i * 3], y = cloud->xyz[i * 3 + 1], z = cloud->xyz[i * 3 + 2];
            if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
            copy[n * 3] = x; copy[n * 3 + 1] = y; copy[n * 3 + 2] = z;
            n++;
        }
        SfSetCloud(out, copy, n, cloud->voxelScale);
        return 1;
    }
    cap = SfNextPow2((size_t)nValid * 2 + 16);
    tab = (SfVoxSlot*)calloc(cap, sizeof(SfVoxSlot));
    sx = (double*)calloc((size_t)nValid, sizeof(double));
    sy = (double*)calloc((size_t)nValid, sizeof(double));
    sz = (double*)calloc((size_t)nValid, sizeof(double));
    cnt = (int*)calloc((size_t)nValid, sizeof(int));
    if (!tab || !sx || !sy || !sz || !cnt) {
        free(tab); free(sx); free(sy); free(sz); free(cnt);
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < cloud->count; i++) {
        float x = cloud->xyz[i * 3], y = cloud->xyz[i * 3 + 1], z = cloud->xyz[i * 3 + 2];
        int ix, iy, iz, isNew = 0;
        size_t pos;
        if (!SfVoxelCoord(x, y, z, voxelSize, &ix, &iy, &iz)) continue;
        pos = SfVoxFind(tab, cap, ix, iy, iz, &isNew);
        if (isNew) {
            tab[pos].val = nAcc;
            sx[nAcc] = sy[nAcc] = sz[nAcc] = 0.0;
            cnt[nAcc] = 0;
            nAcc++;
        }
        {
            int idx = tab[pos].val;
            sx[idx] += (double)x; sy[idx] += (double)y; sz[idx] += (double)z;
            cnt[idx]++;
        }
    }
    if (nAcc == 0) {
        free(tab); free(sx); free(sy); free(sz); free(cnt);
        SfFreeCloud(out);
        return 0;
    }
    buf = (float*)malloc((size_t)nAcc * 3 * sizeof(float));
    if (!buf) {
        free(tab); free(sx); free(sy); free(sz); free(cnt);
        SfFreeCloud(out);
        return 0;
    }
    for (i = 0; i < nAcc; i++) {
        double inv = 1.0 / (double)cnt[i];
        buf[i * 3] = (float)(sx[i] * inv);
        buf[i * 3 + 1] = (float)(sy[i] * inv);
        buf[i * 3 + 2] = (float)(sz[i] * inv);
    }
    free(tab); free(sx); free(sy); free(sz); free(cnt);
    SfSetCloud(out, buf, nAcc, voxelSize);
    return 1;
}

float SfOverlapRatio(const SfCloud* a, const SfCloud* b, float voxelSize) {
    int i, nA = 0, nB = 0, uA = 0, uB = 0, both = 0;
    size_t cap;
    SfVoxSlot* tab;
    float vox;
    if (!a || !b || !a->xyz || !b->xyz || a->count <= 0 || b->count <= 0) return 0.0f;
    for (i = 0; i < a->count; i++) {
        if (SfFiniteF(a->xyz[i * 3]) && SfFiniteF(a->xyz[i * 3 + 1]) && SfFiniteF(a->xyz[i * 3 + 2])) nA++;
    }
    for (i = 0; i < b->count; i++) {
        if (SfFiniteF(b->xyz[i * 3]) && SfFiniteF(b->xyz[i * 3 + 1]) && SfFiniteF(b->xyz[i * 3 + 2])) nB++;
    }
    if (nA == 0 || nB == 0) return 0.0f;
    vox = SfAutoVoxel(a->xyz, a->count, b->xyz, b->count, voxelSize);
    cap = SfNextPow2((size_t)(nA + nB) * 2 + 16);
    tab = (SfVoxSlot*)calloc(cap, sizeof(SfVoxSlot));
    if (!tab) return 0.0f;
    for (i = 0; i < a->count; i++) {
        float x = a->xyz[i * 3], y = a->xyz[i * 3 + 1], z = a->xyz[i * 3 + 2];
        int ix, iy, iz, isNew = 0;
        size_t pos;
        if (!SfVoxelCoord(x, y, z, vox, &ix, &iy, &iz)) continue;
        pos = SfVoxFind(tab, cap, ix, iy, iz, &isNew);
        if (isNew) {
            uA++;
            tab[pos].val |= 1;
        }
    }
    for (i = 0; i < b->count; i++) {
        float x = b->xyz[i * 3], y = b->xyz[i * 3 + 1], z = b->xyz[i * 3 + 2];
        int ix, iy, iz, isNew = 0;
        size_t pos;
        if (!SfVoxelCoord(x, y, z, vox, &ix, &iy, &iz)) continue;
        pos = SfVoxFind(tab, cap, ix, iy, iz, &isNew);
        if (isNew) {
            uB++;
            tab[pos].val |= 2;
        } else if (!(tab[pos].val & 2)) {
            uB++;
            if (tab[pos].val & 1) both++;
            tab[pos].val |= 2;
        }
    }
    free(tab);
    {
        int mn = uA < uB ? uA : uB;
        if (mn <= 0) return 0.0f;
        return (float)both / (float)mn;
    }
}

int SfMergeClouds(const SfCloud* a, const SfCloud* b, const float T_ba[16],
                  float gap, SfCloud* out) {
    int i, va = 0, vb = 0, total, n = 0;
    float T[16];
    float* comb;
    if (!a || !b || !out) {
        SfFreeCloud(out);
        return 0;
    }
    if (T_ba) memcpy(T, T_ba, sizeof(T)); else SfIdentity4(T);
    if (a->xyz) for (i = 0; i < a->count; i++) {
        if (SfFiniteF(a->xyz[i * 3]) && SfFiniteF(a->xyz[i * 3 + 1]) && SfFiniteF(a->xyz[i * 3 + 2])) va++;
    }
    if (b->xyz) for (i = 0; i < b->count; i++) {
        float x = b->xyz[i * 3], y = b->xyz[i * 3 + 1], z = b->xyz[i * 3 + 2];
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        vb++;
    }
    total = va + vb;
    if (total <= 0) {
        SfFreeCloud(out);
        return 0;
    }
    comb = (float*)malloc((size_t)total * 3 * sizeof(float));
    if (!comb) {
        SfFreeCloud(out);
        return 0;
    }
    if (a->xyz) for (i = 0; i < a->count; i++) {
        float x = a->xyz[i * 3], y = a->xyz[i * 3 + 1], z = a->xyz[i * 3 + 2];
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        comb[n * 3] = x; comb[n * 3 + 1] = y; comb[n * 3 + 2] = z;
        n++;
    }
    if (b->xyz) for (i = 0; i < b->count; i++) {
        float x = b->xyz[i * 3], y = b->xyz[i * 3 + 1], z = b->xyz[i * 3 + 2];
        float ox, oy, oz;
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        ox = T[0] * x + T[1] * y + T[2] * z + T[3];
        oy = T[4] * x + T[5] * y + T[6] * z + T[7];
        oz = T[8] * x + T[9] * y + T[10] * z + T[11];
        if (!SfFiniteF(ox) || !SfFiniteF(oy) || !SfFiniteF(oz)) continue;
        comb[n * 3] = ox; comb[n * 3 + 1] = oy; comb[n * 3 + 2] = oz;
        n++;
    }
    if (n <= 0) {
        free(comb);
        SfFreeCloud(out);
        return 0;
    }
    if (gap <= 0.0f) {
        if (n != total) comb = (float*)realloc(comb, (size_t)n * 3 * sizeof(float));
        SfSetCloud(out, comb, n, 0.0f);
        return 1;
    } else {
        SfCloud tmp;
        float* xs = comb;
        memset(&tmp, 0, sizeof(tmp));
        tmp.xyz = xs;
        tmp.count = n;
        tmp.voxelScale = gap;
        if (!SfVoxelDownsample(&tmp, gap, out)) {
            free(xs);
            SfFreeCloud(out);
            return 0;
        }
        free(xs);
        out->voxelScale = gap;
        return 1;
    }
}

/* ============================ KD-tree ============================ */

typedef struct {
    int idx;
    int left, right;
    int axis;
    float split;
} SfKdNode;

typedef struct {
    const float* pts;
    int count;
    int root;
    int* order;
    SfKdNode* nodes;
} SfKdTree2;

static int SfKdCmpLess(const float* pts, int a, int b, int axis) {
    float va = pts[a * 3 + axis], vb = pts[b * 3 + axis];
    if (va < vb) return 1;
    if (va > vb) return 0;
    return a < b;
}

static void SfKdSelect(const float* pts, int* order, int l, int r, int target, int axis) {
    int lo = l, hi = r;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        int pivotIdx, store, i, tmp;
        /* median of three by (coord, idx) */
        if (!SfKdCmpLess(pts, order[lo], order[mid], axis)) { tmp = order[lo]; order[lo] = order[mid]; order[mid] = tmp; }
        if (!SfKdCmpLess(pts, order[mid], order[hi], axis)) { tmp = order[mid]; order[mid] = order[hi]; order[hi] = tmp; }
        if (!SfKdCmpLess(pts, order[lo], order[mid], axis)) { tmp = order[lo]; order[lo] = order[mid]; order[mid] = tmp; }
        pivotIdx = order[mid];
        tmp = order[mid]; order[mid] = order[hi]; order[hi] = tmp;
        store = lo;
        for (i = lo; i < hi; i++) {
            if (SfKdCmpLess(pts, order[i], pivotIdx, axis)) {
                tmp = order[store]; order[store] = order[i]; order[i] = tmp;
                store++;
            }
        }
        tmp = order[store]; order[store] = order[hi]; order[hi] = tmp;
        if (store == target) return;
        if (store < target) lo = store + 1;
        else hi = store - 1;
    }
}

static int SfKdBuildRec2(SfKdTree2* tr, int l, int r) {
    int i, k, mid, axis, id;
    float mn[3], mx[3];
    if (l > r) return -1;
    for (k = 0; k < 3; k++) { mn[k] = FLT_MAX; mx[k] = -FLT_MAX; }
    for (i = l; i <= r; i++) {
        const float* p = tr->pts + tr->order[i] * 3;
        for (k = 0; k < 3; k++) {
            if (p[k] < mn[k]) mn[k] = p[k];
            if (p[k] > mx[k]) mx[k] = p[k];
        }
    }
    axis = 0;
    {
        float best = mx[0] - mn[0];
        for (k = 1; k < 3; k++) {
            float e = mx[k] - mn[k];
            if (e > best) { best = e; axis = k; }
        }
    }
    mid = (l + r) / 2;
    SfKdSelect(tr->pts, tr->order, l, r, mid, axis);
    id = mid;
    tr->nodes[id].idx = tr->order[mid];
    tr->nodes[id].axis = axis;
    tr->nodes[id].split = tr->pts[tr->order[mid] * 3 + axis];
    tr->nodes[id].left = SfKdBuildRec2(tr, l, mid - 1);
    tr->nodes[id].right = SfKdBuildRec2(tr, mid + 1, r);
    return id;
}

static int SfKdBuild2(SfKdTree2* tr, const float* pts, int count) {
    int i;
    memset(tr, 0, sizeof(*tr));
    tr->pts = pts;
    tr->count = count;
    tr->order = (int*)malloc((size_t)count * sizeof(int));
    tr->nodes = (SfKdNode*)malloc((size_t)count * sizeof(SfKdNode));
    if (!tr->order || !tr->nodes) {
        free(tr->order); free(tr->nodes);
        tr->order = NULL; tr->nodes = NULL;
        return 0;
    }
    for (i = 0; i < count; i++) tr->order[i] = i;
    tr->root = SfKdBuildRec2(tr, 0, count - 1);
    return 1;
}

static void SfKdFree2(SfKdTree2* tr) {
    if (!tr) return;
    free(tr->order);
    free(tr->nodes);
    tr->order = NULL; tr->nodes = NULL;
}

static void SfKdNearestRec(const SfKdTree2* tr, int node, const float* q,
                           float* bestD2, int* bestIdx) {
    const SfKdNode* nd;
    const float* p;
    float dx, dy, dz, d2, diff;
    int nearId, farId;
    if (node < 0) return;
    nd = &tr->nodes[node];
    p = tr->pts + nd->idx * 3;
    dx = q[0] - p[0]; dy = q[1] - p[1]; dz = q[2] - p[2];
    d2 = dx * dx + dy * dy + dz * dz;
    if (d2 < *bestD2) { *bestD2 = d2; *bestIdx = nd->idx; }
    diff = q[nd->axis] - nd->split;
    if (diff < 0.0f) { nearId = nd->left; farId = nd->right; }
    else { nearId = nd->right; farId = nd->left; }
    if (nearId >= 0) SfKdNearestRec(tr, nearId, q, bestD2, bestIdx);
    if (farId >= 0 && diff * diff < *bestD2)
        SfKdNearestRec(tr, farId, q, bestD2, bestIdx);
}

static int SfKdNearest(const SfKdTree2* tr, const float* q, float* outD2) {
    float best = FLT_MAX;
    int bestIdx = -1;
    SfKdNearestRec(tr, tr->root, q, &best, &bestIdx);
    if (outD2) *outD2 = best;
    return bestIdx;
}

#define SF_KNN_MAX 32
typedef struct { float d2; int idx; } SfKnnItem;

static void SfKnnInsert(SfKnnItem* arr, int* cnt, int K, float d2, int idx) {
    int p;
    if (*cnt < K) {
        p = *cnt;
        while (p > 0 && arr[p - 1].d2 > d2) { arr[p] = arr[p - 1]; p--; }
        arr[p].d2 = d2; arr[p].idx = idx;
        (*cnt)++;
    } else if (d2 < arr[K - 1].d2) {
        p = K - 1;
        while (p > 0 && arr[p - 1].d2 > d2) { arr[p] = arr[p - 1]; p--; }
        arr[p].d2 = d2; arr[p].idx = idx;
    }
}

static void SfKdKnnRec(const SfKdTree2* tr, int node, const float* q, int K,
                       SfKnnItem* arr, int* cnt) {
    const SfKdNode* nd;
    const float* p;
    float dx, dy, dz, d2, diff, worst;
    int nearId, farId;
    if (node < 0) return;
    nd = &tr->nodes[node];
    p = tr->pts + nd->idx * 3;
    dx = q[0] - p[0]; dy = q[1] - p[1]; dz = q[2] - p[2];
    d2 = dx * dx + dy * dy + dz * dz;
    SfKnnInsert(arr, cnt, K, d2, nd->idx);
    diff = q[nd->axis] - nd->split;
    if (diff < 0.0f) { nearId = nd->left; farId = nd->right; }
    else { nearId = nd->right; farId = nd->left; }
    if (nearId >= 0) SfKdKnnRec(tr, nearId, q, K, arr, cnt);
    worst = (*cnt < K) ? FLT_MAX : arr[K - 1].d2;
    if (farId >= 0 && diff * diff < worst)
        SfKdKnnRec(tr, farId, q, K, arr, cnt);
}

/* ============================ 离群点剔除 ============================ */

int SfRemoveOutliers(const SfCloud* cloud, int k, float std_mul, SfCloud* out) {
    SfCloud valid = {0};
    SfKdTree2 tree;
    SfKnnItem* items;
    float* kdist;
    int n, i, j, keepN = 0;
    double mean = 0.0, mean2 = 0.0, threshold;
    float* buf;
    if (!cloud || !out || cloud->count <= 0 || !cloud->xyz) {
        SfFreeCloud(out);
        return 0;
    }
    if (!SfCopyValid(cloud, &valid)) {
        SfFreeCloud(out);
        return 0;
    }
    n = valid.count;
    if (n <= 3) {
        SfSetCloud(out, valid.xyz, valid.count, valid.voxelScale);
        return 1;
    }
    if (k < 1) k = 1;
    if (k > n - 1) k = n - 1;
    if (k > SF_KNN_MAX - 2) k = SF_KNN_MAX - 2;
    if (!SfKdBuild2(&tree, valid.xyz, n)) {
        SfSetCloud(out, valid.xyz, valid.count, valid.voxelScale);
        return 1;
    }
    items = (SfKnnItem*)malloc((size_t)(k + 1) * sizeof(SfKnnItem));
    kdist = (float*)malloc((size_t)n * sizeof(float));
    if (!items || !kdist) {
        free(items); free(kdist);
        SfKdFree2(&tree);
        SfSetCloud(out, valid.xyz, valid.count, valid.voxelScale);
        return 1;
    }
    for (i = 0; i < n; i++) {
        int cnt = 0;
        const float* q = valid.xyz + i * 3;
        /* 取 k+1 近邻（包含自身），第 k 个即 k 近邻距离（用于统计） */
        /* 若存在重合点，第 k 个仍可能为 0，按小距离处理，不影响阈值计算 */
        SfKdKnnRec(&tree, tree.root, q, k + 1, items, &cnt);
        if (cnt >= k + 1) kdist[i] = sqrtf(items[k].d2);
        else if (cnt > 0) kdist[i] = sqrtf(items[cnt - 1].d2);
        else kdist[i] = 0.0f;
        mean += kdist[i];
        mean2 += (double)kdist[i] * kdist[i];
    }
    mean /= n;
    mean2 /= n;
    {
        double var = mean2 - mean * mean;
        double sd;
        if (var < 0.0) var = 0.0;
        sd = sqrt(var);
        threshold = mean + (double)std_mul * sd;
    }
    buf = (float*)malloc((size_t)n * 3 * sizeof(float));
    if (!buf) {
        free(items); free(kdist);
        SfKdFree2(&tree);
        SfSetCloud(out, valid.xyz, valid.count, valid.voxelScale);
        return 1;
    }
    for (i = 0; i < n; i++) {
        if ((double)kdist[i] <= threshold) {
            for (j = 0; j < 3; j++) buf[keepN * 3 + j] = valid.xyz[i * 3 + j];
            keepN++;
        }
    }
    free(items); free(kdist);
    SfKdFree2(&tree);
    SfFreeCloud(&valid);
    if (keepN == 0) {
        free(buf);
        SfFreeCloud(out);
        return 0;
    }
    if (keepN != n) buf = (float*)realloc(buf, (size_t)keepN * 3 * sizeof(float));
    SfSetCloud(out, buf, keepN, cloud->voxelScale);
    return 1;
}

/* ============================ PCA 粗配准 ============================ */

static void SfCovariance3(const float* pts, int n, double mu[3], double cov[9]) {
    int i, r, c;
    double inv = 1.0 / (double)n;
    mu[0] = mu[1] = mu[2] = 0.0;
    for (i = 0; i < n; i++) {
        mu[0] += pts[i * 3 + 0]; mu[1] += pts[i * 3 + 1]; mu[2] += pts[i * 3 + 2];
    }
    mu[0] *= inv; mu[1] *= inv; mu[2] *= inv;
    for (r = 0; r < 9; r++) cov[r] = 0.0;
    for (i = 0; i < n; i++) {
        double p[3];
        p[0] = pts[i * 3 + 0] - mu[0];
        p[1] = pts[i * 3 + 1] - mu[1];
        p[2] = pts[i * 3 + 2] - mu[2];
        for (r = 0; r < 3; r++)
            for (c = 0; c < 3; c++)
                cov[r * 3 + c] += p[r] * p[c];
    }
    for (r = 0; r < 9; r++) cov[r] *= inv;
}

int SfPcaAlign(const SfCloud* src, const SfCloud* dst, float T[16]) {
    static const int perms[6][3] = {
        {0, 1, 2}, {0, 2, 1}, {1, 0, 2},
        {1, 2, 0}, {2, 0, 1}, {2, 1, 0}
    };
    SfCloud s = {0}, d = {0};
    SfKdTree2 tree;
    double mus[3], mud[3], Cs[9], Cd[9], es[3], ed[3], Vs[9], Vd[9];
    double diag, cap, bestScore = DBL_MAX;
    double bestR[3][3], bestT[3];
    int pi, mask, i, haveBest = 0;
    int stride, sampleN, sampleCount;
    float* samples = NULL;
    if (!T || !src || !dst) return 0;
    if (!SfCopyValid(src, &s)) return 0;
    if (!SfCopyValid(dst, &d)) { SfFreeCloud(&s); return 0; }
    if (s.count < 3 || d.count < 3) {
        SfFreeCloud(&s); SfFreeCloud(&d);
        return 0;
    }
    SfCovariance3(s.xyz, s.count, mus, Cs);
    SfCovariance3(d.xyz, d.count, mud, Cd);
    SfJacobiEigen3(Cs, es, Vs);
    SfJacobiEigen3(Cd, ed, Vd);
    diag = SfDiagD(d.xyz, d.count);
    cap = 0.02 * diag;
    if (cap < 1e-4) cap = 1e-4;
    if (!SfKdBuild2(&tree, d.xyz, d.count)) {
        SfFreeCloud(&s); SfFreeCloud(&d);
        return 0;
    }
    sampleN = 1500;
    stride = (s.count + sampleN - 1) / sampleN;
    if (stride < 1) stride = 1;
    sampleCount = (s.count + stride - 1) / stride;
    samples = (float*)malloc((size_t)sampleCount * 3 * sizeof(float));
    if (!samples) {
        SfKdFree2(&tree);
        SfFreeCloud(&s); SfFreeCloud(&d);
        return 0;
    }
    {
        int idx = 0;
        for (i = 0; i < s.count; i += stride) {
            samples[idx * 3 + 0] = s.xyz[i * 3 + 0];
            samples[idx * 3 + 1] = s.xyz[i * 3 + 1];
            samples[idx * 3 + 2] = s.xyz[i * 3 + 2];
            idx++;
        }
        sampleCount = idx;
    }
    for (pi = 0; pi < 6; pi++) {
        for (mask = 0; mask < 8; mask++) {
            double M[9] = {0,0,0,0,0,0,0,0,0};
            double tmp[3][3], R[3][3], t[3], score = 0.0;
            double detR;
            int r, c, k;
            double sgn[3];
            for (k = 0; k < 3; k++) sgn[k] = (mask & (1 << k)) ? -1.0 : 1.0;
            for (k = 0; k < 3; k++) M[k * 3 + perms[pi][k]] = sgn[k];
            /* tmp = Vd * M */
            for (r = 0; r < 3; r++)
                for (c = 0; c < 3; c++) {
                    double sum = 0.0;
                    for (k = 0; k < 3; k++) sum += Vd[r * 3 + k] * M[k * 3 + c];
                    tmp[r][c] = sum;
                }
            /* R = tmp * Vs^T */
            for (r = 0; r < 3; r++)
                for (c = 0; c < 3; c++) {
                    double sum = 0.0;
                    for (k = 0; k < 3; k++) sum += tmp[r][k] * Vs[c * 3 + k];
                    R[r][c] = sum;
                }
            {
                double Rm[9];
                for (r = 0; r < 3; r++)
                    for (c = 0; c < 3; c++) Rm[r * 3 + c] = R[r][c];
                detR = SfDet3(Rm);
            }
            if (detR < 0.5) continue;
            for (r = 0; r < 3; r++) {
                double rmus = R[r][0] * mus[0] + R[r][1] * mus[1] + R[r][2] * mus[2];
                t[r] = mud[r] - rmus;
            }
            for (i = 0; i < sampleCount; i++) {
                double px = samples[i * 3 + 0], py = samples[i * 3 + 1], pz = samples[i * 3 + 2];
                float q[3];
                float d2 = 0.0f;
                double dist;
                q[0] = (float)(R[0][0] * px + R[0][1] * py + R[0][2] * pz + t[0]);
                q[1] = (float)(R[1][0] * px + R[1][1] * py + R[1][2] * pz + t[1]);
                q[2] = (float)(R[2][0] * px + R[2][1] * py + R[2][2] * pz + t[2]);
                SfKdNearest(&tree, q, &d2);
                dist = sqrt((double)d2);
                if (dist > cap) dist = cap;
                score += dist;
            }
            score /= (double)sampleCount;
            if (!haveBest || score < bestScore) {
                haveBest = 1;
                bestScore = score;
                for (r = 0; r < 3; r++) {
                    bestT[r] = t[r];
                    for (c = 0; c < 3; c++) bestR[r][c] = R[r][c];
                }
            }
        }
    }
    SfKdFree2(&tree);
    free(samples);
    SfFreeCloud(&s);
    SfFreeCloud(&d);
    if (!haveBest) return 0;
    {
        int r, c;
        for (r = 0; r < 3; r++) {
            for (c = 0; c < 3; c++) T[r * 4 + c] = (float)bestR[r][c];
            T[r * 4 + 3] = (float)bestT[r];
        }
        T[12] = T[13] = T[14] = 0.0f;
        T[15] = 1.0f;
    }
    return 1;
}

/* ============================ ICP ============================ */

int SfIcp(const SfCloud* srcPts, const SfCloud* dstPts, const float initT[16],
          int maxIter, float tol, float outT[16], SfIcpStats* outStats) {
    SfCloud src = {0}, dst = {0};
    SfKdTree2 tree;
    float curT[16];
    float* transformed = NULL;
    int* matchIdx = NULL;
    float* matchSrc = NULL;
    float* matchDst = NULL;
    double* matchW = NULL;
    double diag, gateStart, gateMin, gate, evalGate, inlierThresh;
    int iter, iterations = 0, converged = 0;
    int ns, nd;
    int inliers = 0, matches = 0;
    double sumSq = 0.0;
    memset(&tree, 0, sizeof(tree));
    if (!outT || !srcPts || !dstPts) return 0;
    if (maxIter <= 0) maxIter = 1;
    if (maxIter > 500) maxIter = 500;
    if (tol <= 0.0f) tol = 1e-5f;
    if (initT) memcpy(curT, initT, sizeof(curT)); else SfIdentity4(curT);
    if (!SfCopyValid(srcPts, &src)) return 0;
    if (!SfCopyValid(dstPts, &dst)) { SfFreeCloud(&src); return 0; }
    ns = src.count; nd = dst.count;
    if (ns < 3 || nd < 3) { SfFreeCloud(&src); SfFreeCloud(&dst); return 0; }
    diag = SfDiagD(dst.xyz, nd);
    if (!(diag > 1e-9)) { SfFreeCloud(&src); SfFreeCloud(&dst); return 0; }
    if (!SfKdBuild2(&tree, dst.xyz, nd)) {
        SfFreeCloud(&src); SfFreeCloud(&dst);
        return 0;
    }
    transformed = (float*)malloc((size_t)ns * 3 * sizeof(float));
    matchIdx = (int*)malloc((size_t)ns * sizeof(int));
    matchSrc = (float*)malloc((size_t)ns * 3 * sizeof(float));
    matchDst = (float*)malloc((size_t)ns * 3 * sizeof(float));
    matchW = (double*)malloc((size_t)ns * sizeof(double));
    if (!transformed || !matchIdx || !matchSrc || !matchDst || !matchW) {
        free(transformed); free(matchIdx); free(matchSrc); free(matchDst); free(matchW);
        SfKdFree2(&tree); SfFreeCloud(&src); SfFreeCloud(&dst);
        return 0;
    }
    gateStart = 0.07 * diag;
    gateMin = 0.012 * diag;
    if (gateMin < 1e-4) gateMin = 1e-4;
    if (gateStart < gateMin) gateStart = gateMin;
    gate = gateStart;
    for (iter = 0; iter < maxIter; iter++) {
        double gate2 = gate * gate;
        int i, nMatch = 0;
        double sumW = 0.0;
        double newTd[16];
        float newT[16];
        iterations++;
        for (i = 0; i < ns; i++) {
            float x = src.xyz[i * 3 + 0], y = src.xyz[i * 3 + 1], z = src.xyz[i * 3 + 2];
            transformed[i * 3 + 0] = curT[0] * x + curT[1] * y + curT[2] * z + curT[3];
            transformed[i * 3 + 1] = curT[4] * x + curT[5] * y + curT[6] * z + curT[7];
            transformed[i * 3 + 2] = curT[8] * x + curT[9] * y + curT[10] * z + curT[11];
        }
        for (i = 0; i < ns; i++) {
            float d2 = 0.0f, q;
            int j = SfKdNearest(&tree, transformed + i * 3, &d2);
            if (j < 0 || d2 >= (float)gate2) continue;
            q = (float)(d2 / gate2);
            {
                double w = (1.0 - (double)q) * (1.0 - (double)q);
                if (w <= 1e-12) continue;
                matchIdx[nMatch] = j;
                matchW[nMatch] = w;
                matchSrc[nMatch * 3 + 0] = src.xyz[i * 3 + 0];
                matchSrc[nMatch * 3 + 1] = src.xyz[i * 3 + 1];
                matchSrc[nMatch * 3 + 2] = src.xyz[i * 3 + 2];
                matchDst[nMatch * 3 + 0] = dst.xyz[j * 3 + 0];
                matchDst[nMatch * 3 + 1] = dst.xyz[j * 3 + 1];
                matchDst[nMatch * 3 + 2] = dst.xyz[j * 3 + 2];
                sumW += w;
                nMatch++;
            }
        }
        if (nMatch < 3 || sumW < 1e-12) break;
        if (!SfKabschCore(matchSrc, matchDst, matchW, nMatch, 0, newTd)) break;
        for (i = 0; i < 16; i++) newT[i] = (float)newTd[i];
        {
            /* 计算与上一轮变换的增量 */
            double tr = 0.0, rotAngle, transDelta;
            int r, c;
            for (r = 0; r < 3; r++)
                for (c = 0; c < 3; c++)
                    tr += (double)newT[r * 4 + c] * (double)curT[r * 4 + c];
            if (tr > 3.0) tr = 3.0;
            if (tr < -1.0) tr = -1.0;
            rotAngle = acos((tr - 1.0) / 2.0);
            transDelta = sqrt(
                (double)(newT[3] - curT[3]) * (newT[3] - curT[3]) +
                (double)(newT[7] - curT[7]) * (newT[7] - curT[7]) +
                (double)(newT[11] - curT[11]) * (newT[11] - curT[11]));
            memcpy(curT, newT, sizeof(curT));
            if (rotAngle < (double)tol && transDelta < (double)tol) {
                converged = 1;
                break;
            }
        }
        gate *= 0.85;
        if (gate < gateMin) gate = gateMin;
    }
    (void)converged;
    memcpy(outT, curT, sizeof(curT));
    /* 最终统计 */
    evalGate = 0.06 * diag;
    if (evalGate < 1e-4) evalGate = 1e-4;
    inlierThresh = 0.012 * diag;
    if (inlierThresh < 2e-3) inlierThresh = 2e-3;
    for (iter = 0; iter < ns; iter++) {
        float x = src.xyz[iter * 3 + 0], y = src.xyz[iter * 3 + 1], z = src.xyz[iter * 3 + 2];
        float q[3], d2 = 0.0f;
        int j;
        q[0] = curT[0] * x + curT[1] * y + curT[2] * z + curT[3];
        q[1] = curT[4] * x + curT[5] * y + curT[6] * z + curT[7];
        q[2] = curT[8] * x + curT[9] * y + curT[10] * z + curT[11];
        j = SfKdNearest(&tree, q, &d2);
        if (j < 0) continue;
        {
            double d = sqrt((double)d2);
            if (d <= evalGate) matches++;
            if (d <= inlierThresh) {
                inliers++;
                sumSq += d * d;
            }
        }
    }
    if (outStats) {
        outStats->iterations = iterations;
        outStats->inliers = inliers;
        outStats->correspondences = matches;
        outStats->inlier_ratio = matches > 0 ? (float)((double)inliers / (double)matches) : 0.0f;
        outStats->rmse = inliers > 0 ? (float)sqrt(sumSq / (double)inliers) : 0.0f;
    }
    free(transformed); free(matchIdx); free(matchSrc); free(matchDst); free(matchW);
    SfKdFree2(&tree);
    SfFreeCloud(&src);
    SfFreeCloud(&dst);
    return 1;
}

/* ============================ ASCII PLY I/O ============================ */

static char* SfTrimLine(char* s) {
    size_t len;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t' ||
                       s[len - 1] == '\r' || s[len - 1] == '\n')) {
        s[--len] = 0;
    }
    return s;
}

#ifndef SF_MAX_PLY_VERTICES
#define SF_MAX_PLY_VERTICES 20000000
#endif

int SfLoadPlyAscii(const char* path, SfCloud* cloud) {
    FILE* f;
    char line[4096];
    int gotPly = 0, isAscii = 0, gotEnd = 0;
    int vertexCount = -1, inVertex = 0;
    int px = -1, py = -1, pz = -1, propCount = 0;
    float* buf = NULL;
    int capPts = 0, nPts = 0;
    int i;
    if (!cloud) return 0;
    SfFreeCloud(cloud);
    if (!path) return 0;
    f = fopen(path, "rb");
    if (!f) return 0;
    while (fgets(line, sizeof(line), f)) {
        char* s = SfTrimLine(line);
        if (s[0] == 0) continue;
        if (!gotPly) {
            if (strncmp(s, "ply", 3) == 0 && (s[3] == 0 || s[3] == ' ' || s[3] == '\t')) {
                gotPly = 1;
                continue;
            }
            fclose(f);
            return 0;
        }
        if (strncmp(s, "comment", 7) == 0 || strncmp(s, "obj_info", 8) == 0) continue;
        if (strncmp(s, "format", 6) == 0) {
            char fmt[64] = {0};
            if (sscanf(s, "format %63s", fmt) == 1) {
                if (strcmp(fmt, "ascii") == 0) isAscii = 1;
                else { fclose(f); return 0; }
            }
            continue;
        }
        if (strncmp(s, "element", 7) == 0) {
            char name[64] = {0};
            int cnt = 0;
            if (sscanf(s, "element %63s %d", name, &cnt) == 2) {
                if (strcmp(name, "vertex") == 0) {
                    inVertex = 1;
                    vertexCount = cnt;
                } else {
                    inVertex = 0;
                }
            }
            continue;
        }
        if (strncmp(s, "property", 8) == 0) {
            if (inVertex) {
                char type[64] = {0}, name[64] = {0};
                if (sscanf(s, "property %63s %63s", type, name) == 2) {
                    if (strcmp(name, "x") == 0) px = propCount;
                    else if (strcmp(name, "y") == 0) py = propCount;
                    else if (strcmp(name, "z") == 0) pz = propCount;
                    propCount++;
                }
            }
            continue;
        }
        if (strncmp(s, "end_header", 10) == 0) {
            gotEnd = 1;
            break;
        }
    }
    if (!gotPly || !isAscii || !gotEnd || vertexCount <= 0 ||
        px < 0 || py < 0 || pz < 0 || propCount <= 0 || propCount > 64) {
        fclose(f);
        return 0;
    }
    /* 头部声明顶点数硬上限（防止恶意 PLY 触发巨额 malloc/崩溃） */
    if (vertexCount > SF_MAX_PLY_VERTICES) {
        fclose(f);
        return 0;
    }
    /* 依据文件剩余字节校验顶点数可行性：每行至少需要 propCount 个非空标记 */
    {
        long long pos = 0, endPos = 0, remaining = 0;
        if (_fseeki64(f, 0, SEEK_CUR) != 0) { fclose(f); return 0; }
        pos = _ftelli64(f);
        if (pos < 0 || _fseeki64(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
        endPos = _ftelli64(f);
        if (_fseeki64(f, pos, SEEK_SET) != 0) { fclose(f); return 0; }
        remaining = endPos - pos;
        if (remaining < 0 || remaining < (long long)vertexCount * (long long)propCount) {
            fclose(f);
            return 0;
        }
        if ((long long)vertexCount * (long long)propCount > 2000000000LL) {
            fclose(f);
            return 0;
        }
    }
    capPts = vertexCount < 256 ? 256 : vertexCount;
    if (capPts > SF_MAX_PLY_VERTICES) capPts = SF_MAX_PLY_VERTICES;
    buf = (float*)malloc((size_t)capPts * 3 * sizeof(float));
    if (!buf) { fclose(f); return 0; }
    for (i = 0; i < vertexCount; i++) {
        char* s;
        do {
            if (!fgets(line, sizeof(line), f)) { free(buf); fclose(f); return 0; }
            s = SfTrimLine(line);
        } while (s[0] == 0);
        {
            double vals[64];
            int k;
            char* p = s;
            for (k = 0; k < propCount; k++) {
                char* endp = NULL;
                double v;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == 0) { free(buf); fclose(f); return 0; }
                v = strtod(p, &endp);
                if (endp == p) { free(buf); fclose(f); return 0; }
                vals[k] = v;
                p = endp;
            }
            {
                double x = vals[px], y = vals[py], z = vals[pz];
                if (SfFiniteD(x) && SfFiniteD(y) && SfFiniteD(z)) {
                    if (nPts >= capPts) {
                        int newCap = capPts * 2;
                        float* nb = (float*)realloc(buf, (size_t)newCap * 3 * sizeof(float));
                        if (!nb) { free(buf); fclose(f); return 0; }
                        buf = nb; capPts = newCap;
                    }
                    buf[nPts * 3 + 0] = (float)x;
                    buf[nPts * 3 + 1] = (float)y;
                    buf[nPts * 3 + 2] = (float)z;
                    nPts++;
                }
            }
        }
    }
    fclose(f);
    if (nPts == 0) { free(buf); return 0; }
    if (nPts != capPts) buf = (float*)realloc(buf, (size_t)nPts * 3 * sizeof(float));
    SfSetCloud(cloud, buf, nPts, 0.0f);
    return 1;
}

int SfSavePlyAscii(const char* path, const SfCloud* cloud) {
    FILE* f;
    int i, n = 0;
    if (!path || !cloud || cloud->count <= 0 || !cloud->xyz) return 0;
    for (i = 0; i < cloud->count; i++) {
        float x = cloud->xyz[i * 3], y = cloud->xyz[i * 3 + 1], z = cloud->xyz[i * 3 + 2];
        if (SfFiniteF(x) && SfFiniteF(y) && SfFiniteF(z)) n++;
    }
    if (n == 0) return 0;
    f = fopen(path, "wb");
    if (!f) return 0;
    fprintf(f, "ply\nformat ascii 1.0\n");
    fprintf(f, "comment generated by Xizhao scan_fusion\n");
    fprintf(f, "element vertex %d\n", n);
    fprintf(f, "property float x\nproperty float y\nproperty float z\n");
    fprintf(f, "end_header\n");
    for (i = 0; i < cloud->count; i++) {
        float x = cloud->xyz[i * 3], y = cloud->xyz[i * 3 + 1], z = cloud->xyz[i * 3 + 2];
        if (!SfFiniteF(x) || !SfFiniteF(y) || !SfFiniteF(z)) continue;
        if (fprintf(f, "%.6f %.6f %.6f\n", x, y, z) < 0) {
            fclose(f);
            return 0;
        }
    }
    if (fclose(f) != 0) return 0;
    return 1;
}

/* ============================ 主入口与报告 ============================ */

void SfAlignParamsDefault(SfAlignParams* p) {
    if (!p) return;
    p->overlap_min = 0.20f;
    p->inlier_min = 0.60f;
    p->rmse_max = 0.03f;
    p->max_iter = 80;
    p->icp_tol = 1e-4f;
    p->voxel_size = 0.0f;
    p->remove_outliers = 1;
    p->outlier_k = 8;
    p->outlier_std = 2.5f;
}

static char* SfMakeReport(int ok, int accepted, float overlap, float inlierRatio,
                          float rmse, int iterations, const float T[16],
                          int sourcePoints, int targetPoints, int mergedPoints,
                          int procSource, int procTarget, const char* reason) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr;
    char* out;
    int i;
    if (!root) return NULL;
    cJSON_AddBoolToObject(root, "ok", ok ? 1 : 0);
    cJSON_AddBoolToObject(root, "accepted", accepted ? 1 : 0);
    cJSON_AddNumberToObject(root, "overlap", (double)overlap);
    cJSON_AddNumberToObject(root, "inlier_ratio", (double)inlierRatio);
    cJSON_AddNumberToObject(root, "rmse", (double)rmse);
    cJSON_AddNumberToObject(root, "iterations", iterations);
    arr = cJSON_CreateArray();
    if (arr) {
        for (i = 0; i < 16; i++) {
            cJSON_AddItemToArray(arr, cJSON_CreateNumber((double)T[i]));
        }
        cJSON_AddItemToObject(root, "transform", arr);
    }
    cJSON_AddNumberToObject(root, "source_points", sourcePoints);
    cJSON_AddNumberToObject(root, "target_points", targetPoints);
    cJSON_AddNumberToObject(root, "merged_points", mergedPoints);
    cJSON_AddStringToObject(root, "reason", reason ? reason : "");
    cJSON_AddNumberToObject(root, "processed_source_points", procSource);
    cJSON_AddNumberToObject(root, "processed_target_points", procTarget);
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

int SfAlignAndMergeEx(const SfCloud* a, const SfCloud* b,
                      const float* anchorA, const float* anchorB, int anchorCount,
                      const SfAlignParams* params,
                      char** report_json_out, SfCloud* outMerged, float outT[16]) {
    SfAlignParams p;
    SfCloud va = {0}, vb = {0}, da = {0}, db = {0}, pa = {0}, pb = {0}, aligned = {0};
    float T[16];
    float outTlocal[16];
    float vox = 0.0f;
    float overlap = 0.0f, inlierRatio = 0.0f, rmse = 0.0f;
    int iterations = 0, accepted = 0, mergedPoints = 0;
    int procSrc = 0, procDst = 0;
    int ret = -1;
    const char* reason = NULL;
    int haveFinalStats = 0;
    SfIcpStats stats;

    memset(&stats, 0, sizeof(stats));
    SfIdentity4(T);
    SfIdentity4(outTlocal);
    if (report_json_out) *report_json_out = NULL;
    if (outT) memcpy(outT, outTlocal, sizeof(outTlocal));
    if (outMerged) SfFreeCloud(outMerged);
    if (params) p = *params; else SfAlignParamsDefault(&p);
    if (p.max_iter <= 0) p.max_iter = 80;
    if (p.icp_tol <= 0.0f) p.icp_tol = 1e-4f;

    if (!a || !b || !outMerged) {
        reason = "INVALID_INPUT";
        goto done;
    }
    if (a->count <= 0 || b->count <= 0 || !a->xyz || !b->xyz) {
        reason = "EMPTY_CLOUD";
        goto done;
    }
    if (anchorCount >= 3 && (!anchorA || !anchorB)) {
        reason = "INVALID_INPUT";
        goto done;
    }
    if (!SfCopyValid(a, &va) || !SfCopyValid(b, &vb)) {
        reason = "EMPTY_CLOUD";
        goto done;
    }
    /* 先统计去离群点，再按去噪后包围盒自动确定体素尺寸并下采样；
     * 避免远处离群点把包围盒对角线放大导致体素过粗。 */
    if (p.remove_outliers) {
        int k = p.outlier_k > 0 ? p.outlier_k : 8;
        float sd = p.outlier_std > 0.0f ? p.outlier_std : 2.5f;
        if (!SfRemoveOutliers(&va, k, sd, &da) || !SfRemoveOutliers(&vb, k, sd, &db)) {
            reason = "PREPROCESS_FAILED";
            goto done;
        }
    } else {
        da = va; memset(&va, 0, sizeof(va));
        db = vb; memset(&vb, 0, sizeof(vb));
    }
    vox = p.voxel_size;
    if (vox <= 0.0f) {
        if (a->voxelScale > 0.0f) vox = a->voxelScale;
        else if (b->voxelScale > 0.0f) vox = b->voxelScale;
    }
    if (vox <= 0.0f) vox = SfAutoVoxel(da.xyz, da.count, db.xyz, db.count, 0.0f);
    if (!SfVoxelDownsample(&da, vox, &pa) || !SfVoxelDownsample(&db, vox, &pb)) {
        reason = "PREPROCESS_FAILED";
        goto done;
    }
    procSrc = pa.count;
    procDst = pb.count;
    if (pa.count < 3 || pb.count < 3) {
        reason = "TOO_FEW_POINTS";
        goto done;
    }
    if (anchorCount >= 3) {
        if (!SfAnchorAlign(anchorB, anchorA, anchorCount, T)) {
            reason = "ANCHOR_ALIGN_FAILED";
            goto done;
        }
    } else {
        if (!SfPcaAlign(&pb, &pa, T)) {
            reason = "PCA_ALIGN_FAILED";
            goto done;
        }
    }
    {
        float Ticp[16];
        memcpy(Ticp, T, sizeof(T));
        if (!SfIcp(&pb, &pa, T, p.max_iter, p.icp_tol, Ticp, &stats)) {
            reason = "ICP_FAILED";
            goto done;
        }
        memcpy(T, Ticp, sizeof(T));
        iterations = stats.iterations;
        inlierRatio = stats.inlier_ratio;
        rmse = stats.rmse;
        haveFinalStats = 1;
    }
    if (!SfTransformCloud(&pb, T, &aligned)) {
        reason = "PREPROCESS_FAILED";
        goto done;
    }
    overlap = SfOverlapRatio(&pa, &aligned, vox);
    {
        int okOverlap = overlap >= p.overlap_min;
        int okInlier = inlierRatio >= p.inlier_min;
        int okRmse = rmse <= p.rmse_max;
        accepted = (okOverlap && okInlier && okRmse && stats.inliers > 0) ? 1 : 0;
        if (accepted) reason = "OK";
        else if (!okOverlap) reason = "LOW_OVERLAP";
        else if (!okInlier) reason = "LOW_INLIER";
        else if (!okRmse) reason = "HIGH_RMSE";
        else reason = "LOW_INLIER";
    }
    if (accepted) {
        if (!SfMergeClouds(&pa, &pb, T, vox, outMerged)) {
            reason = "MERGE_FAILED";
            accepted = 0;
            SfFreeCloud(outMerged);
            goto done;
        }
        mergedPoints = outMerged->count;
    } else {
        SfFreeCloud(outMerged);
        mergedPoints = 0;
    }
    memcpy(outTlocal, T, sizeof(outTlocal));
    if (outT) memcpy(outT, outTlocal, sizeof(outTlocal));
    ret = accepted ? 1 : 0;
done:
    if (reason == NULL) reason = (ret > 0) ? "OK" : "UNKNOWN_ERROR";
    if (outMerged && ret <= 0) {
        /* 冲突/错误时保证空 */
        if (accepted) { /* keep */ } else SfFreeCloud(outMerged);
    }
    if (haveFinalStats) {
        /* 已写入 */
    }
    if (report_json_out) {
        char* rep = SfMakeReport(ret >= 0 ? 1 : 0, accepted, overlap, inlierRatio,
                                 rmse, iterations, outTlocal,
                                 a ? a->count : 0, b ? b->count : 0, mergedPoints,
                                 procSrc, procDst, reason);
        *report_json_out = rep;
    }
    SfFreeCloud(&va); SfFreeCloud(&vb);
    SfFreeCloud(&da); SfFreeCloud(&db);
    SfFreeCloud(&pa); SfFreeCloud(&pb);
    SfFreeCloud(&aligned);
    return ret;
}

int SfAlignAndMerge(const SfCloud* a, const SfCloud* b,
                    const float* anchorA, const float* anchorB, int anchorCount,
                    char** report_json_out, SfCloud* outMerged, float outT[16]) {
    return SfAlignAndMergeEx(a, b, anchorA, anchorB, anchorCount, NULL,
                             report_json_out, outMerged, outT);
}

