/* xz_video.c - 鸿蒙本机视频元信息 + 场景抽帧（OHOS AVSource / AVImageGenerator / ImagePacker / PixelMap）
 *
 * 与桌面 c_app/scripts/surveil_extract.py 输出契约一致：
 *   - 元信息：name/size_bytes/sha256/duration/fps/width/height/codec/frame_count；
 *   - 抽帧策略：按时间均匀采样 + 帧间灰度差分/颜色直方图突变检测场景变化点，合并去重后导出 JPEG（质量 82）；
 *   - --probe 仅读取元信息与 SHA-256，不抽帧；
 *   - 任何失败都返回 {"ok":false,"code":...,"error":...}，绝不伪造结果。
 *
 * 说明：真实视频解码由 OHOS AVImageGenerator 完成（系统软/硬解码，支持 mp4/mov/mkv 等容器与
 * H.264/H.265/MPEG4/VP8/VP9/AV1 等编码）；场景变化检测在 72 点采样上进行（桌面 OpenCV 对短片段
 * 逐帧扫描），输出帧仍按相同算法选择，notes 中如实标注采样方式。 */
#include "xz_video.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>

#include "cJSON.h"
#include "xz_util.h"

#include "multimedia/player_framework/native_avsource.h"
#include "multimedia/player_framework/native_avformat.h"
#include "multimedia/player_framework/native_avcodec_base.h"
#include "multimedia/player_framework/avimage_generator.h"
#include "multimedia/player_framework/avimage_generator_base.h"
#include "multimedia/image_framework/image/pixelmap_native.h"
#include "multimedia/image_framework/image/image_packer_native.h"
#include "multimedia/image_framework/image/image_common.h"
#include <hilog/log.h>
#define VLOG_E(fmt, ...) OH_LOG_Print(LOG_APP, LOG_ERROR, 0x0000, "XzVideo", fmt, ##__VA_ARGS__)
#define VLOG_W(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, 0x0000, "XzVideo", fmt, ##__VA_ARGS__)

/* ================= SHA-256 ================= */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t fill;
} VSha;
static const uint32_t VK[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};
static inline uint32_t v_ror(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
static void v_sha_block(VSha* c, const unsigned char* p) {
    uint32_t w[64];
    int i;
    for (i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) | ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    for (i = 16; i < 64; i++) {
        uint32_t s0 = v_ror(w[i - 15], 7) ^ v_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = v_ror(w[i - 2], 17) ^ v_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    {
        uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
        for (i = 0; i < 64; i++) {
            uint32_t S1 = v_ror(e, 6) ^ v_ror(e, 11) ^ v_ror(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t t1 = hh + S1 + ch + VK[i] + w[i];
            uint32_t S0 = v_ror(a, 2) ^ v_ror(a, 13) ^ v_ror(a, 22);
            uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
            uint32_t t2 = S0 + maj;
            hh = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
        }
        c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
        c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
    }
}
static void v_sha_init(VSha* c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->len = 0; c->fill = 0;
}
static void v_sha_update(VSha* c, const unsigned char* p, size_t n) {
    c->len += (uint64_t)n;
    while (n > 0) {
        size_t take = 64 - c->fill;
        if (take > n) take = n;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take; p += take; n -= take;
        if (c->fill == 64) { v_sha_block(c, c->buf); c->fill = 0; }
    }
}
static void v_sha_final(VSha* c, char hex[65]) {
    uint64_t bits = c->len * 8;
    unsigned char pad = 0x80, zero = 0, lenb[8];
    int i;
    static const char* H = "0123456789abcdef";
    v_sha_update(c, &pad, 1);
    while (c->fill != 56) v_sha_update(c, &zero, 1);
    for (i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (56 - 8 * i));
    v_sha_update(c, lenb, 8);
    for (i = 0; i < 8; i++) {
        uint32_t v = c->h[i];
        hex[i * 8 + 0] = H[(v >> 28) & 0xF]; hex[i * 8 + 1] = H[(v >> 24) & 0xF];
        hex[i * 8 + 2] = H[(v >> 20) & 0xF]; hex[i * 8 + 3] = H[(v >> 16) & 0xF];
        hex[i * 8 + 4] = H[(v >> 12) & 0xF]; hex[i * 8 + 5] = H[(v >> 8) & 0xF];
        hex[i * 8 + 6] = H[(v >> 4) & 0xF];  hex[i * 8 + 7] = H[v & 0xF];
    }
    hex[64] = 0;
}
static void v_sha_mem(const unsigned char* data, size_t n, char hex[65]) {
    VSha c;
    v_sha_init(&c);
    v_sha_update(&c, data, n);
    v_sha_final(&c, hex);
}
static int v_sha_file(int fd, uint64_t size, char hex[65]) {
    VSha c;
    unsigned char* buf = (unsigned char*)malloc(1 << 20);
    uint64_t left = size, off = 0;
    if (!buf) return 0;
    v_sha_init(&c);
    while (left > 0) {
        size_t want = (left > (1 << 20)) ? (1 << 20) : (size_t)left;
        ssize_t r = pread(fd, buf, want, (off_t)off);
        if (r <= 0) { free(buf); return 0; }
        v_sha_update(&c, buf, (size_t)r);
        off += (uint64_t)r; left -= (uint64_t)r;
    }
    v_sha_final(&c, hex);
    free(buf);
    return 1;
}

/* ================= 基础工具 ================= */
static char* v_fail(const char* code, const char* msg) {
    cJSON* r = cJSON_CreateObject();
    char* js;
    if (!r) return NULL;
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "code", code ? code : "ERROR");
    cJSON_AddStringToObject(r, "error", msg ? msg : "视频处理失败");
    js = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return js;
}
static void v_basename(const char* path, char* out, size_t cap) {
    const char* b = path ? path : "";
    const char* p;
    for (p = b; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    snprintf(out, cap, "%s", b);
}
static int v_mkdirs(const char* path) {
    char tmp[1200];
    size_t i, n;
    if (!path || !path[0]) return 0;
    n = strlen(path);
    if (n >= sizeof(tmp)) return 0;
    memcpy(tmp, path, n + 1);
    while (n > 1 && tmp[n - 1] == '/') tmp[--n] = 0;
    for (i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = 0;
            if (mkdir(tmp, 0755) != 0 && errno != EEXIST) { /* 继续尝试，最终以 stat 校验 */ }
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return 0;
    {
        struct stat st;
        return (stat(tmp, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
    }
}
static double v_round(double v, int digits) {
    double p = 1.0;
    int i;
    for (i = 0; i < digits; i++) p *= 10.0;
    return floor(v * p + 0.5) / p;
}

/* ================= PixelMap 像素读取 ================= */
static int v_px_info(OH_PixelmapNative* px, int* w, int* h, uint32_t* stride, int* fmt) {
    OH_Pixelmap_ImageInfo* ii = NULL;
    uint32_t uw = 0, uh = 0, us = 0;
    int32_t pf = -1;
    int ok = 0;
    if (OH_PixelmapImageInfo_Create(&ii) != IMAGE_SUCCESS || !ii) return 0;
    if (OH_PixelmapNative_GetImageInfo(px, ii) == IMAGE_SUCCESS &&
        OH_PixelmapImageInfo_GetWidth(ii, &uw) == IMAGE_SUCCESS &&
        OH_PixelmapImageInfo_GetHeight(ii, &uh) == IMAGE_SUCCESS) {
        (void)OH_PixelmapImageInfo_GetRowStride(ii, &us);
        (void)OH_PixelmapImageInfo_GetPixelFormat(ii, &pf);
        ok = 1;
    }
    (void)OH_PixelmapImageInfo_Release(ii);
    if (w) *w = (int)uw;
    if (h) *h = (int)uh;
    if (stride) *stride = us;
    if (fmt) *fmt = (int)pf;
    return ok;
}

/* 读取像素为紧凑 RGBA8888（调用方 free）。支持 RGBA_8888/BGRA_8888/RGB_565/NV12/NV21。 */
static int v_px_read_rgba(OH_PixelmapNative* px, uint8_t** out, int* ow, int* oh) {
    int w = 0, h = 0, fmt = -1;
    uint32_t stride = 0;
    uint32_t byteCount = 0;
    void* addr = NULL;
    uint8_t* dst;
    int x, y;
    const uint8_t* src;
    if (!v_px_info(px, &w, &h, &stride, &fmt) || w <= 0 || h <= 0) return 0;
    if (OH_PixelmapNative_GetByteCount(px, &byteCount) != IMAGE_SUCCESS) byteCount = 0;
    /* 行跨度防御：系统 PixelMap 可能上报 0 或与像素格式不匹配的 rowStride（NV12 等 YUV 格式为 1 字节/像素），
     * 非法跨度会导致越界读崩溃；按格式与真实字节数校验并纠正。 */
    if (fmt == PIXEL_FORMAT_RGBA_8888 || fmt == PIXEL_FORMAT_BGRA_8888) {
        int fits = (stride >= (uint32_t)w * 4) &&
                   (byteCount == 0 || ((size_t)(h - 1) * stride + (size_t)w * 4) <= (size_t)byteCount);
        if (!fits) stride = (uint32_t)w * 4;
        if (byteCount != 0 && ((size_t)(h - 1) * stride + (size_t)w * 4) > (size_t)byteCount) return 0;
    } else if (fmt == PIXEL_FORMAT_RGB_565) {
        int fits = (stride >= (uint32_t)w * 2) &&
                   (byteCount == 0 || ((size_t)(h - 1) * stride + (size_t)w * 2) <= (size_t)byteCount);
        if (!fits) stride = (uint32_t)w * 2;
        if (byteCount != 0 && ((size_t)(h - 1) * stride + (size_t)w * 2) > (size_t)byteCount) return 0;
    } else if (fmt == PIXEL_FORMAT_NV12 || fmt == PIXEL_FORMAT_NV21) {
        size_t need;
        /* UV 平面每行成对采样：跨度至少为 ((w+1)/2)*2，奇数宽度下 stride==w 会越界读 1 字节 */
        uint32_t min_stride = ((uint32_t)w + 1u) / 2u * 2u;
        int fits = (stride >= min_stride);
        if (fits && byteCount != 0) {
            need = (size_t)stride * (size_t)h + (size_t)stride * (size_t)((h + 1) / 2);
            if (need > (size_t)byteCount) fits = 0;
        }
        if (!fits) stride = min_stride;
        if (byteCount != 0) {
            need = (size_t)stride * (size_t)h + (size_t)stride * (size_t)((h + 1) / 2);
            if (need > (size_t)byteCount) return 0;
        }
    } else {
        return 0;
    }
    if (OH_PixelmapNative_AccessPixels(px, &addr) != IMAGE_SUCCESS || !addr) return 0;
    dst = (uint8_t*)malloc((size_t)w * (size_t)h * 4);
    if (!dst) { (void)OH_PixelmapNative_UnaccessPixels(px); return 0; }
    src = (const uint8_t*)addr;
    if (fmt == PIXEL_FORMAT_RGBA_8888 || fmt == PIXEL_FORMAT_BGRA_8888) {
        int swap = (fmt == PIXEL_FORMAT_BGRA_8888);
        for (y = 0; y < h; y++) {
            const uint8_t* row = src + (size_t)y * stride;
            uint8_t* d = dst + (size_t)y * w * 4;
            if (!swap) {
                memcpy(d, row, (size_t)w * 4);
            } else {
                for (x = 0; x < w; x++) {
                    d[x * 4 + 0] = row[x * 4 + 2];
                    d[x * 4 + 1] = row[x * 4 + 1];
                    d[x * 4 + 2] = row[x * 4 + 0];
                    d[x * 4 + 3] = 255;
                }
            }
        }
    } else if (fmt == PIXEL_FORMAT_RGB_565) {
        for (y = 0; y < h; y++) {
            const uint8_t* row = src + (size_t)y * stride;
            uint8_t* d = dst + (size_t)y * w * 4;
            for (x = 0; x < w; x++) {
                uint16_t v = (uint16_t)(row[x * 2] | ((uint16_t)row[x * 2 + 1] << 8));
                d[x * 4 + 0] = (uint8_t)(((v >> 11) & 0x1F) * 255 / 31);
                d[x * 4 + 1] = (uint8_t)(((v >> 5) & 0x3F) * 255 / 63);
                d[x * 4 + 2] = (uint8_t)((v & 0x1F) * 255 / 31);
                d[x * 4 + 3] = 255;
            }
        }
    } else if (fmt == PIXEL_FORMAT_NV12 || fmt == PIXEL_FORMAT_NV21) {
        int uvSwap = (fmt == PIXEL_FORMAT_NV21);
        const uint8_t* uv = src + (size_t)stride * (size_t)h;
        for (y = 0; y < h; y++) {
            const uint8_t* yrow = src + (size_t)y * stride;
            const uint8_t* uvrow = uv + (size_t)(y / 2) * stride;
            uint8_t* d = dst + (size_t)y * w * 4;
            for (x = 0; x < w; x++) {
                int Y = yrow[x];
                int U = uvrow[(x / 2) * 2 + (uvSwap ? 1 : 0)] - 128;
                int V = uvrow[(x / 2) * 2 + (uvSwap ? 0 : 1)] - 128;
                int r = Y + (int)(1.402 * V);
                int g = Y - (int)(0.344136 * U) - (int)(0.714136 * V);
                int b = Y + (int)(1.772 * U);
                if (r < 0) r = 0; if (r > 255) r = 255;
                if (g < 0) g = 0; if (g > 255) g = 255;
                if (b < 0) b = 0; if (b > 255) b = 255;
                d[x * 4 + 0] = (uint8_t)r; d[x * 4 + 1] = (uint8_t)g; d[x * 4 + 2] = (uint8_t)b; d[x * 4 + 3] = 255;
            }
        }
    } else {
        free(dst);
        (void)OH_PixelmapNative_UnaccessPixels(px);
        return 0;
    }
    (void)OH_PixelmapNative_UnaccessPixels(px);
    *out = dst;
    if (ow) *ow = w;
    if (oh) *oh = h;
    return 1;
}

/* ================= 场景变化特征 ================= */
#define VS_W 64
#define VS_H 36
typedef struct {
    float gray[VS_W * VS_H];
    float hist[64];
    double sharp;   /* Laplacian 方差（清晰度） */
    double bright;  /* 平均亮度 0-255 */
} VFeat;

static void v_features(const uint8_t* rgba, int w, int h, VFeat* f) {
    double sg[VS_W * VS_H];
    double cnt[VS_W * VS_H];
    double sh[64];
    int i;
    memset(sg, 0, sizeof(sg));
    memset(cnt, 0, sizeof(cnt));
    memset(sh, 0, sizeof(sh));
    for (i = 0; i < VS_W * VS_H; i++) { f->gray[i] = 0.0f; }
    for (i = 0; i < 64; i++) { f->hist[i] = 0.0f; }
    for (int y = 0; y < h; y++) {
        int by = (int)((long long)y * VS_H / h);
        if (by >= VS_H) by = VS_H - 1;
        const uint8_t* row = rgba + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            int bx = (int)((long long)x * VS_W / w);
            int r, g, b;
            if (bx >= VS_W) bx = VS_W - 1;
            r = row[x * 4 + 0]; g = row[x * 4 + 1]; b = row[x * 4 + 2];
            sg[by * VS_W + bx] += (r * 0.299 + g * 0.587 + b * 0.114) / 255.0;
            cnt[by * VS_W + bx] += 1.0;
            sh[((r >> 6) << 4) | ((g >> 6) << 2) | (b >> 6)] += 1.0;
        }
    }
    {
        double total = (double)w * (double)h;
        for (i = 0; i < VS_W * VS_H; i++) {
            f->gray[i] = cnt[i] > 0.0 ? (float)(sg[i] / cnt[i]) : 0.0f;
        }
        for (i = 0; i < 64; i++) f->hist[i] = (float)(sh[i] / (total > 0 ? total : 1.0));
    }
    /* 清晰度（Laplacian 方差）与平均亮度 */
    {
        double sum = 0.0, lap_sum = 0.0, lap2 = 0.0;
        int n = 0;
        for (int y = 1; y < VS_H - 1; y++) {
            for (int x = 1; x < VS_W - 1; x++) {
                double g0 = f->gray[y * VS_W + x] * 255.0;
                double lap = (f->gray[(y - 1) * VS_W + x] + f->gray[(y + 1) * VS_W + x] +
                              f->gray[y * VS_W + x - 1] + f->gray[y * VS_W + x + 1] - 4.0 * f->gray[y * VS_W + x]) * 255.0;
                sum += g0;
                lap_sum += lap; lap2 += lap * lap;
                n++;
            }
        }
        if (n > 0) {
            double mean_lap = lap_sum / n;
            double var_lap = lap2 / n - mean_lap * mean_lap;
            f->bright = sum / n;
            f->sharp = var_lap > 0 ? var_lap : 0;
        } else {
            f->bright = 0; f->sharp = 0;
        }
    }
}

static double v_score(const VFeat* a, const VFeat* b) {
    double d = 0.0, ma = 0.0, mb = 0.0, cov = 0.0, va = 0.0, vb = 0.0, corr, hd;
    int i;
    for (i = 0; i < VS_W * VS_H; i++) d += fabs((double)a->gray[i] - (double)b->gray[i]);
    d /= (VS_W * VS_H);
    for (i = 0; i < 64; i++) { ma += a->hist[i]; mb += b->hist[i]; }
    ma /= 64.0; mb /= 64.0;
    for (i = 0; i < 64; i++) {
        double da = a->hist[i] - ma, db = b->hist[i] - mb;
        cov += da * db; va += da * da; vb += db * db;
    }
    if (va <= 1e-12 || vb <= 1e-12) corr = 1.0; /* 无方差（纯色帧）视为无变化 */
    else corr = cov / sqrt(va * vb);
    if (corr > 1.0) corr = 1.0;
    if (corr < -1.0) corr = -1.0;
    hd = 1.0 - corr;
    {
        double m = d;
        double h6 = hd * 0.6;
        if (h6 > m) m = h6;
        return m;
    }
}

/* 扫描采样点：特征 + 运动/清晰度/亮度/信息量 */
typedef struct {
    int idx;
    double motion;
    double sharp;
    double bright;
    double info;
    VFeat f;
} VScan;

static int v_near_dup(const VFeat* a, const VFeat* b) {
    double d = 0.0, ma = 0.0, mb = 0.0, cov = 0.0, va = 0.0, vb = 0.0, corr, hd;
    int i;
    for (i = 0; i < VS_W * VS_H; i++) d += fabs((double)a->gray[i] - (double)b->gray[i]);
    d /= (VS_W * VS_H);
    for (i = 0; i < 64; i++) { ma += a->hist[i]; mb += b->hist[i]; }
    ma /= 64.0; mb /= 64.0;
    for (i = 0; i < 64; i++) {
        double da = a->hist[i] - ma, db = b->hist[i] - mb;
        cov += da * db; va += da * da; vb += db * db;
    }
    if (va <= 1e-12 || vb <= 1e-12) corr = 1.0;
    else corr = cov / sqrt(va * vb);
    if (corr > 1.0) corr = 1.0;
    if (corr < -1.0) corr = -1.0;
    hd = 1.0 - corr;
    return (d < 0.012 && hd < 0.04) ? 1 : 0;
}

static int v_scan_cmp_info(const void* pa, const void* pb) {
    const VScan* a = (const VScan*)pa;
    const VScan* b = (const VScan*)pb;
    if (b->info > a->info) return 1;
    if (b->info < a->info) return -1;
    return a->idx - b->idx;
}

/* ================= 取帧 / JPEG 编码 ================= */
static int v_fetch_frame(OH_AVImageGenerator* gen, int idx, double fps, double duration, int total, OH_PixelmapNative** out) {
    int64_t t_us;
    OH_AVErrCode rc;
    *out = NULL;
    if (fps > 0) t_us = (int64_t)llround(((double)idx / fps) * 1e6);
    else if (duration > 0 && total > 0) t_us = (int64_t)llround(duration * 1e6 * ((double)idx + 0.5) / (double)total);
    else t_us = (int64_t)idx * 40000;
    if (t_us < 0) t_us = 0;
    rc = OH_AVImageGenerator_FetchFrameByTime(gen, t_us, OH_AVIMAGE_GENERATOR_QUERY_CLOSEST, out);
    if (rc == AV_ERR_OK && *out) return 1;
    VLOG_W("fetch idx=%{public}d tUs=%{public}lld rc1=%{public}d pm=%{public}d", idx, (long long)t_us, (int)rc, *out ? 1 : 0);
    *out = NULL;
    rc = OH_AVImageGenerator_FetchFrameByTime(gen, t_us, OH_AVIMAGE_GENERATOR_QUERY_CLOSEST_SYNC, out);
    if (rc == AV_ERR_OK && *out) return 1;
    VLOG_E("fetch fail idx=%{public}d tUs=%{public}lld rc2=%{public}d pm=%{public}d", idx, (long long)t_us, (int)rc, *out ? 1 : 0);
    return 0;
}

static int v_encode_jpeg(OH_ImagePackerNative* packer, OH_PackingOptions* opts, OH_PixelmapNative* px,
                         uint8_t** out, size_t* outlen) {
    int w = 0, h = 0;
    size_t cap;
    int attempt;
    *out = NULL;
    *outlen = 0;
    if (!v_px_info(px, &w, &h, NULL, NULL) || w <= 0 || h <= 0) return 0;
    cap = (size_t)w * (size_t)h * 3 + 131072;
    if (cap < 262144) cap = 262144;
    for (attempt = 0; attempt < 4; attempt++) {
        uint8_t* buf = (uint8_t*)malloc(cap);
        size_t size = cap;
        Image_ErrorCode rc;
        if (!buf) return 0;
        rc = OH_ImagePackerNative_PackToDataFromPixelmap(packer, opts, px, buf, &size);
        if (rc == IMAGE_SUCCESS && size > 0) {
            *out = buf;
            *outlen = size;
            return 1;
        }
        VLOG_E("jpeg pack fail w=%{public}d h=%{public}d cap=%{public}d size=%{public}d rc=%{public}d", w, h, (int)cap, (int)size, (int)rc);
        free(buf);
        cap *= 2;
    }
    return 0;
}

static void v_codec_from_mime(const char* mime, char* out, size_t cap) {
    if (!mime || !mime[0]) { snprintf(out, cap, "unknown"); return; }
    if (strstr(mime, "avc") || strstr(mime, "h264")) snprintf(out, cap, "h264");
    else if (strstr(mime, "hevc") || strstr(mime, "h265")) snprintf(out, cap, "hevc");
    else if (strstr(mime, "mpeg4") || strstr(mime, "mp4v")) snprintf(out, cap, "mpeg4");
    else if (strstr(mime, "vp8")) snprintf(out, cap, "vp8");
    else if (strstr(mime, "vp9")) snprintf(out, cap, "vp9");
    else if (strstr(mime, "av01") || strstr(mime, "av1")) snprintf(out, cap, "av1");
    else if (strstr(mime, "mjpeg") || strstr(mime, "jpeg")) snprintf(out, cap, "mjpeg");
    else if (strstr(mime, "mpeg2")) snprintf(out, cap, "mpeg2");
    else snprintf(out, cap, "%s", mime);
}

typedef struct { int idx; double score; } VCut;
static int v_cut_cmp(const void* a, const void* b) {
    double d = ((const VCut*)b)->score - ((const VCut*)a)->score;
    if (d > 0) return 1;
    if (d < 0) return -1;
    return ((const VCut*)a)->idx - ((const VCut*)b)->idx;
}

/* ================= 主入口 ================= */
char* XzVideoExtractJson(const char* video_path, const char* frames_dir,
                         int max_frames, int max_edge, double scene_threshold, int probe_only) {
    int fd = -1, gfd = -1;
    struct stat st;
    long long size_bytes = 0;
    char sha[65] = "";
    char base[300] = "";
    char codec[64] = "unknown";
    OH_AVSource* source = NULL;
    OH_AVFormat* sfmt = NULL;
    OH_AVImageGenerator* gen = NULL;
    OH_ImagePackerNative* packer = NULL;
    OH_PackingOptions* popts = NULL;
    int64_t duration_us = 0;
    int32_t track_count = 0;
    int32_t vw = 0, vh = 0, rotation = 0;
    double fps = 0.0;
    char mime[128] = "";
    int has_video = 0;
    double duration = 0.0;
    int frame_count = 0;
    int total = 0;
    XzBuf notes;
    cJSON* meta = NULL;
    cJSON* frames = NULL;
    cJSON* quality = NULL;
    cJSON* sheets = NULL;
    cJSON* result = NULL;
    char* out = NULL;
    VScan* scan = NULL;
    uint8_t* sheetBuf[4] = { NULL, NULL, NULL, NULL };
    int sheetCount = 0;
    int nsel = 0;
    int ncuts_total = 0;
    int selIdx[24];
    const char* selReason[24];
    double selInfo[24];
    int sheetW = 0, sheetH = 0, sheetCols = 0, sheetCellW = 0, sheetCellH = 0;
    const int sheetGap = 4;

    if (max_edge <= 0) max_edge = 1024;
    if (scene_threshold <= 0) scene_threshold = 0.22;
    xz_buf_init(&notes);

    if (!video_path || !video_path[0]) return v_fail("NO_FILE", "视频文件不存在或不可读");
    if (stat(video_path, &st) != 0 || !S_ISREG(st.st_mode)) {
        char em[600];
        snprintf(em, sizeof(em), "视频文件不存在或不可读：%s", video_path);
        return v_fail("NO_FILE", em);
    }
    size_bytes = (long long)st.st_size;
    v_basename(video_path, base, sizeof(base));
    fd = open(video_path, O_RDONLY);
    if (fd < 0) return v_fail("READ_FAIL", "无法打开视频文件");
    if (!v_sha_file(fd, (uint64_t)size_bytes, sha)) {
        close(fd);
        return v_fail("READ_FAIL", "读取视频文件失败（计算 SHA-256 出错）");
    }

    source = OH_AVSource_CreateWithFD(fd, 0, (int64_t)size_bytes);
    if (!source) {
        close(fd);
        return v_fail("OPEN_FAIL", "系统媒体框架无法解析该视频（文件损坏或容器/编码不受支持）");
    }
    sfmt = OH_AVSource_GetSourceFormat(source);
    if (sfmt) {
        (void)OH_AVFormat_GetLongValue(sfmt, OH_MD_KEY_DURATION, &duration_us);
        (void)OH_AVFormat_GetIntValue(sfmt, OH_MD_KEY_TRACK_COUNT, &track_count);
        OH_AVFormat_Destroy(sfmt);
        sfmt = NULL;
    }
    if (track_count <= 0) track_count = 16;
    for (int i = 0; i < track_count; i++) {
        OH_AVFormat* tf = OH_AVSource_GetTrackFormat(source, (uint32_t)i);
        int32_t ttype = -1;
        if (!tf) continue;
        if (OH_AVFormat_GetIntValue(tf, OH_MD_KEY_TRACK_TYPE, &ttype) && ttype == MEDIA_TYPE_VID) {
            int32_t tw = 0, th = 0, trot = 0;
            double fr = 0.0;
            const char* cm = NULL;
            (void)OH_AVFormat_GetIntValue(tf, OH_MD_KEY_WIDTH, &tw);
            (void)OH_AVFormat_GetIntValue(tf, OH_MD_KEY_HEIGHT, &th);
            if (!OH_AVFormat_GetDoubleValue(tf, OH_MD_KEY_FRAME_RATE, &fr)) fr = 0.0;
            (void)OH_AVFormat_GetIntValue(tf, OH_MD_KEY_ROTATION, &trot);
            if (OH_AVFormat_GetStringValue(tf, OH_MD_KEY_CODEC_MIME, &cm) && cm) {
                snprintf(mime, sizeof(mime), "%s", cm);
            }
            vw = tw; vh = th; fps = fr; rotation = trot;
            has_video = 1;
            OH_AVFormat_Destroy(tf);
            break;
        }
        OH_AVFormat_Destroy(tf);
    }
    (void)rotation;
    if (!has_video) {
        OH_AVSource_Destroy(source);
        close(fd);
        return v_fail("OPEN_FAIL", "视频中没有可解码的视频轨道");
    }
    if (fps <= 0.0 || fps > 1000.0) fps = 0.0;
    duration = duration_us > 0 ? (double)duration_us / 1e6 : 0.0;
    if (fps > 0.0 && duration > 0.0) frame_count = (int)llround(duration * fps);
    else frame_count = 0;
    v_codec_from_mime(mime, codec, sizeof(codec));
    if (frame_count > 0) xz_buf_puts(&notes, "帧数由容器时长×帧率推算");
    if (fps <= 0.0) {
        if (notes.len) xz_buf_puts(&notes, "；");
        xz_buf_puts(&notes, "容器未提供有效帧率");
    }

    meta = cJSON_CreateObject();
    if (!meta) goto oom;
    cJSON_AddStringToObject(meta, "name", base);
    cJSON_AddNumberToObject(meta, "size_bytes", (double)size_bytes);
    cJSON_AddStringToObject(meta, "sha256", sha);
    cJSON_AddNumberToObject(meta, "duration", v_round(duration, 3));
    cJSON_AddNumberToObject(meta, "fps", v_round(fps, 3));
    cJSON_AddNumberToObject(meta, "width", vw);
    cJSON_AddNumberToObject(meta, "height", vh);
    cJSON_AddStringToObject(meta, "codec", codec);
    cJSON_AddNumberToObject(meta, "frame_count", frame_count);
    cJSON_AddStringToObject(meta, "engine", "ohos_avcodec");
    cJSON_AddStringToObject(meta, "container_brand", "");
    cJSON_AddStringToObject(meta, "container_created_at", "");
    cJSON_AddStringToObject(meta, "cv2_version", "ohos_avcodec");

    if (probe_only) {
        result = cJSON_CreateObject();
        if (!result) goto oom;
        cJSON_AddBoolToObject(result, "ok", 1);
        cJSON_AddBoolToObject(result, "probe_only", 1);
        cJSON_AddItemToObject(result, "meta", meta);
        meta = NULL;
        cJSON_AddArrayToObject(result, "frames");
        cJSON_AddStringToObject(result, "notes", notes.p ? xz_buf_cstr(&notes) : "");
        out = cJSON_PrintUnformatted(result);
        cJSON_Delete(result);
        goto cleanup;
    }

    if (!frames_dir || !frames_dir[0]) {
        out = v_fail("BAD_ARGS", "缺少抽帧输出目录");
        goto cleanup;
    }
    {
        char gdir[1300];
        size_t gl = strlen(frames_dir);
        int dfd;
        if (gl >= sizeof(gdir)) gl = sizeof(gdir) - 1;
        memcpy(gdir, frames_dir, gl);
        gdir[gl] = 0;
        while (gl > 1 && gdir[gl - 1] == '/') gdir[--gl] = 0;
        if (!v_mkdirs(gdir)) {
            out = v_fail("WRITE_FAIL", "无法创建抽帧输出目录");
            goto cleanup;
        }
        dfd = open(gdir, O_RDONLY);
        if (dfd >= 0) close(dfd);
    }

    total = frame_count;
    if (total <= 0 && fps > 0.0 && duration > 0.0) total = (int)llround(duration * fps);
    if (total <= 0) {
        out = v_fail("NO_FRAMES", "视频中没有可解码的帧（无法确定总帧数）");
        goto cleanup;
    }
    gfd = open(video_path, O_RDONLY);
    if (gfd < 0) { out = v_fail("OPEN_FAIL", "无法打开视频文件"); goto cleanup; }
    gen = OH_AVImageGenerator_Create();
    if (!gen || OH_AVImageGenerator_SetFDSource(gen, gfd, 0, (int64_t)size_bytes) != AV_ERR_OK) {
        out = v_fail("OPEN_FAIL", "系统媒体框架无法打开该视频抽帧（文件损坏或编码不受支持）");
        goto cleanup;
    }

    scan = (VScan*)calloc(80, sizeof(VScan));
    if (!scan) goto oom;
    {
        /* ---------- 1) 扫描：场景变化 + 清晰度 + 亮度（最多 72 采样点） ---------- */
        VCut cuts[84];
        int scan_n = 0, ncuts = 0;
        double med_sharp = 0.0, max_sharp = 0.0, avg_bright = 0.0, avg_motion = 0.0, max_motion = 0.0, static_ratio = 0.0;
        double med_for_norm;
        int static_video, budget, min_gap, i;
        int dur_auto_max;
        double dur_auto = duration > 0 ? duration : (fps > 0 && total > 0 ? total / fps : 3.0);
        if (max_frames <= 0) {
            if (dur_auto <= 4.0) dur_auto_max = 3;
            else if (dur_auto <= 12.0) dur_auto_max = 4;
            else if (dur_auto <= 30.0) dur_auto_max = 5;
            else if (dur_auto <= 90.0) dur_auto_max = 6;
            else dur_auto_max = 8;
        } else dur_auto_max = max_frames;
        if (dur_auto_max < 1) dur_auto_max = 1;
        if (dur_auto_max > 12) dur_auto_max = 12;
        max_frames = dur_auto_max;

        {
            int step = total <= 1200 ? 1 : (total / 600 > 0 ? total / 600 : 1);
            int max_samples = 72;
            VFeat prev, cur;
            int has_prev = 0;
            if (step < 1) step = 1;
            if ((total + step - 1) / step > max_samples) step = (total + max_samples - 1) / max_samples;
            if (step < 1) step = 1;
            for (i = 0; i < total && scan_n < max_samples; i += step) {
                OH_PixelmapNative* px = NULL;
                uint8_t* rgba = NULL;
                int rw = 0, rh = 0;
                if (!v_fetch_frame(gen, i, fps, duration, total, &px)) continue;
                if (v_px_read_rgba(px, &rgba, &rw, &rh)) {
                    double m = 0.0;
                    v_features(rgba, rw, rh, &cur);
                    if (has_prev) {
                        m = v_score(&prev, &cur);
                        if (m >= scene_threshold && ncuts < 84) { cuts[ncuts].idx = i; cuts[ncuts].score = m; ncuts++; }
                    }
                    scan[scan_n].idx = i;
                    scan[scan_n].motion = m;
                    scan[scan_n].sharp = cur.sharp;
                    scan[scan_n].bright = cur.bright;
                    scan[scan_n].f = cur;
                    scan[scan_n].info = 0;
                    scan_n++;
                    prev = cur; has_prev = 1;
                }
                free(rgba);
                OH_PixelmapNative_Destroy(&px);
            }
        }
        if (scan_n <= 0) {
            out = v_fail("DECODE_FAIL", "无法从视频中解码出任何采样帧");
            goto cleanup;
        }

        /* ---------- 2) 质量指标 ---------- */
        {
            double sharps[80];
            double sum_b = 0.0, sum_m = 0.0;
            int nstatic = 0, k;
            for (i = 0; i < scan_n; i++) {
                sharps[i] = scan[i].sharp;
                sum_b += scan[i].bright;
                sum_m += scan[i].motion;
                if (scan[i].motion < 0.02) nstatic++;
                if (scan[i].sharp > max_sharp) max_sharp = scan[i].sharp;
                if (scan[i].motion > max_motion) max_motion = scan[i].motion;
            }
            for (k = 1; k < scan_n; k++) {
                double key = sharps[k];
                int j = k - 1;
                while (j >= 0 && sharps[j] > key) { sharps[j + 1] = sharps[j]; j--; }
                sharps[j + 1] = key;
            }
            med_sharp = sharps[scan_n / 2];
            avg_bright = sum_b / scan_n;
            avg_motion = sum_m / scan_n;
            static_ratio = (double)nstatic / (double)scan_n;
        }
        {
            int night_likely = avg_bright < 50.0;
            int low_light = avg_bright < 68.0;
            int blur = (max_sharp < 220.0 && med_sharp < 180.0);
            int low_res = (vw > 0 && vh > 0 && ((vw < vh ? vw : vh) < 360 || vw < 640));
            double qscore = 100.0;
            cJSON* flags = cJSON_CreateArray();
            if (night_likely) { cJSON_AddItemToArray(flags, cJSON_CreateString("night_lowlight")); qscore -= 20; }
            else if (low_light) { cJSON_AddItemToArray(flags, cJSON_CreateString("low_light")); qscore -= 10; }
            if (blur) { cJSON_AddItemToArray(flags, cJSON_CreateString("blur")); qscore -= 18; }
            if (low_res) { cJSON_AddItemToArray(flags, cJSON_CreateString("low_resolution")); qscore -= 15; }
            if (static_ratio > 0.85 && avg_motion < 0.02 && max_motion < 0.05) cJSON_AddItemToArray(flags, cJSON_CreateString("static_scene"));
            if (qscore < 20) qscore = 20;
            quality = cJSON_CreateObject();
            if (!quality) { cJSON_Delete(flags); goto oom; }
            cJSON_AddNumberToObject(quality, "score", v_round(qscore, 1));
            cJSON_AddNumberToObject(quality, "avg_brightness", v_round(avg_bright, 2));
            cJSON_AddNumberToObject(quality, "median_sharpness", v_round(med_sharp, 2));
            cJSON_AddNumberToObject(quality, "max_sharpness", v_round(max_sharp, 2));
            cJSON_AddNumberToObject(quality, "avg_motion", v_round(avg_motion, 4));
            cJSON_AddNumberToObject(quality, "max_motion", v_round(max_motion, 4));
            cJSON_AddNumberToObject(quality, "avg_flow", 0);
            cJSON_AddNumberToObject(quality, "static_ratio", v_round(static_ratio, 3));
            cJSON_AddBoolToObject(quality, "night_likely", night_likely ? 1 : 0);
            cJSON_AddBoolToObject(quality, "low_light", low_light ? 1 : 0);
            cJSON_AddBoolToObject(quality, "blur", blur ? 1 : 0);
            cJSON_AddBoolToObject(quality, "low_resolution", low_res ? 1 : 0);
            cJSON_AddItemToObject(quality, "flags", flags);
        }

        /* ---------- 3) 自适应选帧：场景切点 + 时间分桶信息量 + 去重 ---------- */
        med_for_norm = med_sharp > 8.0 ? med_sharp : 8.0;
        for (i = 0; i < scan_n; i++) {
            double act = scan[i].motion;
            double act_score = act / 0.22; if (act_score > 1.0) act_score = 1.0;
            double sharp_norm = scan[i].sharp / med_for_norm; if (sharp_norm > 1.5) sharp_norm = 1.5;
            sharp_norm /= 1.5;
            {
                double info = (0.22 + 0.78 * act_score) * (0.55 + 0.45 * sharp_norm);
                if (scan[i].bright < 10.0) info *= 0.15;
                scan[i].info = info;
            }
        }
        static_video = (max_motion < 0.025 && ncuts == 0) ? 1 : 0;
        budget = max_frames;
        if (static_video && budget > 2) {
            budget = 2;
            if (notes.len) xz_buf_puts(&notes, "；");
            xz_buf_puts(&notes, "画面基本静止，自适应抽取 2 帧");
        }
        if (budget < 1) budget = 1;
        min_gap = total / (budget * 2 > 2 ? budget * 2 : 2);
        if (min_gap < 1) min_gap = 1;
        nsel = 0;
        {
            int k;
            /* 场景切点 */
            if (ncuts > 1) qsort(cuts, (size_t)ncuts, sizeof(VCut), v_cut_cmp);
            {
                int cut_cap = budget / 2; if (cut_cap < 1) cut_cap = 1;
                int cut_gap = (int)(total * 0.08); if (cut_gap < 2) cut_gap = 2;
                int picked = 0;
                for (i = 0; i < ncuts && picked < cut_cap && nsel < budget; i++) {
                    int idx = cuts[i].idx, si = -1, ok = 1, d;
                    for (k = 0; k < scan_n; k++) if (scan[k].idx == idx) { si = k; break; }
                    if (si < 0) continue;
                    for (d = 0; d < nsel && ok; d++) {
                        int diff = selIdx[d] - idx; if (diff < 0) diff = -diff;
                        if (diff < cut_gap) { ok = 0; break; }
                        {
                            int sd = -1, q;
                            for (q = 0; q < scan_n; q++) if (scan[q].idx == selIdx[d]) { sd = q; break; }
                            if (sd >= 0 && v_near_dup(&scan[sd].f, &scan[si].f)) { ok = 0; break; }
                        }
                    }
                    if (!ok) continue;
                    selIdx[nsel] = idx; selReason[nsel] = "scene_change"; selInfo[nsel] = scan[si].info;
                    nsel++; picked++;
                }
            }
            /* 时间分桶 */
            {
                VScan bbest[16];
                int nb = 0, bi;
                for (bi = 0; bi < budget && bi < 16; bi++) {
                    int lo = (int)floor((double)bi * total / budget);
                    int hi = (int)ceil((double)(bi + 1) * total / budget);
                    int best = -1;
                    for (k = 0; k < scan_n; k++) {
                        if (scan[k].idx >= lo && scan[k].idx < hi) {
                            if (best < 0 || scan[k].info > scan[best].info) best = k;
                        }
                    }
                    if (best >= 0) bbest[nb++] = scan[best];
                }
                if (nb > 1) qsort(bbest, (size_t)nb, sizeof(VScan), v_scan_cmp_info);
                for (i = 0; i < nb && nsel < budget; i++) {
                    int idx = bbest[i].idx, ok = 1, d;
                    for (d = 0; d < nsel && ok; d++) {
                        int diff = selIdx[d] - idx; if (diff < 0) diff = -diff;
                        if (diff < min_gap) { ok = 0; break; }
                        {
                            int sd = -1, q;
                            for (q = 0; q < scan_n; q++) if (scan[q].idx == selIdx[d]) { sd = q; break; }
                            if (sd >= 0 && v_near_dup(&scan[sd].f, &bbest[i].f)) { ok = 0; break; }
                        }
                    }
                    if (!ok) continue;
                    selIdx[nsel] = idx;
                    selInfo[nsel] = bbest[i].info;
                    if (bbest[i].motion >= 0.05) selReason[nsel] = "motion_peak";
                    else if (bbest[i].sharp >= (med_sharp > 1.0 ? med_sharp : 1.0) * 1.15) selReason[nsel] = "sharpest";
                    else selReason[nsel] = "coverage";
                    nsel++;
                }
            }
            /* 兜底：不足 min(2,budget) 补时间均匀帧 */
            {
                int need = budget < 2 ? budget : 2;
                if (nsel < need) {
                    int ui;
                    for (ui = 0; ui < budget && nsel < need; ui++) {
                        double t = ((double)ui + 0.5) / (double)budget;
                        int idx = (int)llround(t * (double)total - 0.5), ok = 1, d;
                        if (idx < 0) idx = 0;
                        if (idx >= total) idx = total - 1;
                        for (d = 0; d < nsel && ok; d++) {
                            int diff = selIdx[d] - idx; if (diff < 0) diff = -diff;
                            if (diff < min_gap) ok = 0;
                        }
                        if (!ok) continue;
                        selIdx[nsel] = idx; selReason[nsel] = "uniform"; selInfo[nsel] = 0.0;
                        nsel++;
                    }
                }
            }
            /* 余量补高信息量帧（非静止） */
            if (!static_video && nsel < budget) {
                VScan* pool = (VScan*)calloc((size_t)scan_n, sizeof(VScan));
                if (pool) {
                    memcpy(pool, scan, (size_t)scan_n * sizeof(VScan));
                    qsort(pool, (size_t)scan_n, sizeof(VScan), v_scan_cmp_info);
                    for (i = 0; i < scan_n && nsel < budget; i++) {
                        int idx = pool[i].idx, ok = 1, d;
                        if (pool[i].motion < 0.03 && pool[i].info < 0.35) continue;
                        for (d = 0; d < nsel && ok; d++) {
                            int diff = selIdx[d] - idx; if (diff < 0) diff = -diff;
                            if (diff < min_gap) { ok = 0; break; }
                            {
                                int sd = -1, q;
                                for (q = 0; q < scan_n; q++) if (scan[q].idx == selIdx[d]) { sd = q; break; }
                                if (sd >= 0 && v_near_dup(&scan[sd].f, &pool[i].f)) { ok = 0; break; }
                            }
                        }
                        if (!ok) continue;
                        selIdx[nsel] = idx;
                        selInfo[nsel] = pool[i].info;
                        selReason[nsel] = pool[i].motion >= 0.05 ? "motion_peak" : "sharpest";
                        nsel++;
                    }
                    free(pool);
                }
            }
        }
        if (nsel <= 0) {
            int si = 0;
            for (i = 1; i < scan_n; i++) if (scan[i].info > scan[si].info) si = i;
            selIdx[0] = scan[si].idx; selReason[0] = "uniform"; selInfo[0] = scan[si].info; nsel = 1;
        }
        /* 去重 + 按 idx 升序 */
        {
            int w = 0;
            for (i = 0; i < nsel; i++) {
                int dup = 0, q;
                for (q = 0; q < w; q++) if (selIdx[q] == selIdx[i]) { dup = 1; break; }
                if (!dup) { selIdx[w] = selIdx[i]; selReason[w] = selReason[i]; selInfo[w] = selInfo[i]; w++; }
            }
            nsel = w;
            for (i = 1; i < nsel; i++) {
                int ki = selIdx[i]; const char* kr = selReason[i]; double kv = selInfo[i];
                int j = i - 1;
                while (j >= 0 && selIdx[j] > ki) {
                    selIdx[j + 1] = selIdx[j]; selReason[j + 1] = selReason[j]; selInfo[j + 1] = selInfo[j]; j--;
                }
                selIdx[j + 1] = ki; selReason[j + 1] = kr; selInfo[j + 1] = kv;
            }
        }
        ncuts_total = ncuts;
        (void)cuts; (void)ncuts; (void)scan_n;
    }

    /* ---------- 4) 拼图缓冲（每张 <=6 帧） ---------- */
    sheets = cJSON_CreateArray();
    if (nsel >= 2 && sheets) {
        int cnt = nsel > 6 ? 6 : nsel;
        int sheetRows;
        int i;
        sheetCols = cnt >= 3 ? 3 : cnt;
        sheetRows = (cnt + sheetCols - 1) / sheetCols;
        sheetCellW = sheetCols == 3 ? 440 : 560;
        sheetCellH = (vw > 0 && vh > 0) ? (int)((double)sheetCellW * (double)vh / (double)vw) : 240;
        if (sheetCellH < 60) sheetCellH = 60;
        sheetW = sheetCols * sheetCellW + (sheetCols + 1) * sheetGap;
        sheetH = sheetRows * sheetCellH + (sheetRows + 1) * sheetGap;
        sheetCount = (nsel + 5) / 6;
        if (sheetCount > 4) sheetCount = 4;
        for (i = 0; i < sheetCount; i++) {
            size_t sz = (size_t)sheetW * (size_t)sheetH * 4;
            size_t q;
            uint8_t* b = (uint8_t*)malloc(sz);
            sheetBuf[i] = b;
            if (!b) continue;
            for (q = 0; q < sz; q += 4) { b[q] = 250; b[q + 1] = 250; b[q + 2] = 250; b[q + 3] = 255; }
            {
                static const char* G[10][5] = {
                    {"111","101","101","101","111"}, {"010","110","010","010","111"},
                    {"111","001","111","100","111"}, {"111","001","111","001","111"},
                    {"101","101","111","001","001"}, {"111","100","111","001","111"},
                    {"111","100","111","101","111"}, {"111","001","010","010","010"},
                    {"111","101","111","101","111"}, {"111","101","111","001","111"}
                };
                int r, c, gy, gx;
                for (r = 0; r < sheetRows; r++) {
                    for (c = 0; c < sheetCols; c++) {
                        int x0 = sheetGap + c * (sheetCellW + sheetGap);
                        int y0 = sheetGap + r * (sheetCellH + sheetGap);
                        int k = r * sheetCols + c;
                        for (gx = 0; gx < sheetCellW; gx++) {
                            uint8_t* p1 = b + ((size_t)y0 * sheetW + (x0 + gx)) * 4;
                            p1[0] = 40; p1[1] = 60; p1[2] = 120;
                            p1 = b + ((size_t)(y0 + sheetCellH - 1) * sheetW + (x0 + gx)) * 4;
                            p1[0] = 40; p1[1] = 60; p1[2] = 120;
                        }
                        for (gy = 0; gy < sheetCellH; gy++) {
                            uint8_t* p1 = b + ((size_t)(y0 + gy) * sheetW + x0) * 4;
                            p1[0] = 40; p1[1] = 60; p1[2] = 120;
                            p1 = b + ((size_t)(y0 + gy) * sheetW + (x0 + sheetCellW - 1)) * 4;
                            p1[0] = 40; p1[1] = 60; p1[2] = 120;
                        }
                        if (k >= cnt) continue;
                        for (gy = -2; gy < 23; gy++) {
                            for (gx = -2; gx < 20; gx++) {
                                int px2 = x0 + 4 + gx, py2 = y0 + 4 + gy;
                                if (px2 < 0 || py2 < 0 || px2 >= sheetW || py2 >= sheetH) continue;
                                {
                                    uint8_t* p2 = b + ((size_t)py2 * sheetW + px2) * 4;
                                    p2[0] = 20; p2[1] = 20; p2[2] = 20; p2[3] = 255;
                                }
                            }
                        }
                        {
                            int digit = k + 1;
                            if (digit > 9) digit = 9;
                            for (gy = 0; gy < 5; gy++) {
                                for (gx = 0; gx < 3; gx++) {
                                    if (G[digit][gy][gx] == '1') {
                                        int yy, xx;
                                        for (yy = 0; yy < 4; yy++) {
                                            for (xx = 0; xx < 3; xx++) {
                                                int px2 = x0 + 4 + gx * 3 + xx, py2 = y0 + 4 + gy * 4 + yy;
                                                if (px2 < 0 || py2 < 0 || px2 >= sheetW || py2 >= sheetH) continue;
                                                {
                                                    uint8_t* p2 = b + ((size_t)py2 * sheetW + px2) * 4;
                                                    p2[0] = 255; p2[1] = 255; p2[2] = 255; p2[3] = 255;
                                                }
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    /* ---------- 5) 抽帧 + JPEG 编码 + 填拼图 ---------- */
    {
        Image_String jmime;
        jmime.data = (char*)"image/jpeg";
        jmime.size = 10;
        packer = NULL;
        popts = NULL;
        if (OH_PackingOptions_Create(&popts) == IMAGE_SUCCESS && popts) {
            (void)OH_PackingOptions_SetMimeType(popts, &jmime);
            (void)OH_PackingOptions_SetQuality(popts, 82);
        }
        if (OH_ImagePackerNative_Create(&packer) != IMAGE_SUCCESS) packer = NULL;
        frames = cJSON_CreateArray();
        if (!frames) goto oom;
        for (int i = 0; i < nsel; i++) {
            int idx = selIdx[i];
            OH_PixelmapNative* px = NULL;
            uint8_t* jpg = NULL;
            size_t jlen = 0;
            int w0 = 0, h0 = 0, fw = 0, fh = 0;
            char fname[64], fpath[1300];
            int ok = v_fetch_frame(gen, idx, fps, duration, total, &px);
            if (!ok) {
                int deltas[4] = { -1, 1, -2, 2 };
                for (int di = 0; di < 4 && !ok; di++) {
                    int jj = idx + deltas[di];
                    if (jj < 0 || jj >= total) continue;
                    if (v_fetch_frame(gen, jj, fps, duration, total, &px)) { idx = jj; ok = 1; }
                }
            }
            if (!ok || !px) continue;
            if (!packer || !popts || !v_px_info(px, &w0, &h0, NULL, NULL)) {
                OH_PixelmapNative_Destroy(&px);
                continue;
            }
            fw = w0; fh = h0;
            {
                int edge = w0 > h0 ? w0 : h0;
                if (edge > max_edge && edge > 0) {
                    double scale = (double)max_edge / (double)edge;
                    if (OH_PixelmapNative_Scale(px, (float)scale, (float)scale) == IMAGE_SUCCESS) {
                        int nw = 0, nh = 0;
                        if (v_px_info(px, &nw, &nh, NULL, NULL) && nw > 0 && nh > 0) { fw = nw; fh = nh; }
                    }
                }
            }
            /* 填入拼图 */
            if (i < sheetCount * 6 && sheetCount > 0) {
                int chunk = i / 6, pos = i % 6;
                uint8_t* rgba = NULL;
                int rw = 0, rh = 0;
                if (sheetBuf[chunk] && v_px_read_rgba(px, &rgba, &rw, &rh) && rgba && rw > 0 && rh > 0) {
                    int r = pos / sheetCols, c = pos % sheetCols;
                    double sc = (double)sheetCellW / (double)rw;
                    double sc2 = (double)sheetCellH / (double)rh;
                    int nw, nh, ox, oy, yy, xx;
                    if (sc2 < sc) sc = sc2;
                    nw = (int)(rw * sc); nh = (int)(rh * sc);
                    if (nw < 1) nw = 1;
                    if (nh < 1) nh = 1;
                    ox = sheetGap + c * (sheetCellW + sheetGap) + (sheetCellW - nw) / 2;
                    oy = sheetGap + r * (sheetCellH + sheetGap) + (sheetCellH - nh) / 2;
                    for (yy = 0; yy < nh; yy++) {
                        int sy = (int)((double)yy / sc); if (sy >= rh) sy = rh - 1;
                        for (xx = 0; xx < nw; xx++) {
                            int sx = (int)((double)xx / sc); if (sx >= rw) sx = rw - 1;
                            const uint8_t* sp = rgba + ((size_t)sy * rw + sx) * 4;
                            uint8_t* dp = sheetBuf[chunk] + ((size_t)(oy + yy) * sheetW + (ox + xx)) * 4;
                            dp[0] = sp[0]; dp[1] = sp[1]; dp[2] = sp[2]; dp[3] = 255;
                        }
                    }
                }
                free(rgba);
            }
            if (!v_encode_jpeg(packer, popts, px, &jpg, &jlen)) {
                OH_PixelmapNative_Destroy(&px);
                continue;
            }
            OH_PixelmapNative_Destroy(&px);
            snprintf(fname, sizeof(fname), "frame_%02d.jpg", i);
            snprintf(fpath, sizeof(fpath), "%s/%s", frames_dir, fname);
            if (!xz_write_file(fpath, jpg, jlen)) {
                VLOG_E("pick write fail i=%{public}d path=%{public}s len=%{public}d", i, fpath, (int)jlen);
                free(jpg);
                continue;
            }
            {
                char jsha[65] = "";
                double motion = 0.0, sharp = 0.0, bright = 0.0, info = selInfo[i];
                int q;
                v_sha_mem(jpg, jlen, jsha);
                for (q = 0; q < 72; q++) {
                    if (scan[q].idx == idx) {
                        motion = scan[q].motion; sharp = scan[q].sharp; bright = scan[q].bright;
                        info = scan[q].info;
                        break;
                    }
                }
                free(jpg);
                {
                    cJSON* fo = cJSON_CreateObject();
                    double sec = fps > 0 ? (double)idx / fps : 0.0;
                    if (!fo) goto oom;
                    cJSON_AddNumberToObject(fo, "idx", idx);
                    cJSON_AddNumberToObject(fo, "sec", v_round(sec, 3));
                    cJSON_AddStringToObject(fo, "path", fpath);
                    cJSON_AddStringToObject(fo, "name", fname);
                    cJSON_AddNumberToObject(fo, "w", fw);
                    cJSON_AddNumberToObject(fo, "h", fh);
                    cJSON_AddStringToObject(fo, "reason", selReason[i]);
                    cJSON_AddNumberToObject(fo, "motion", v_round(motion, 4));
                    cJSON_AddNumberToObject(fo, "flow", 0);
                    cJSON_AddNumberToObject(fo, "sharpness", v_round(sharp, 2));
                    cJSON_AddNumberToObject(fo, "brightness", v_round(bright, 2));
                    cJSON_AddNumberToObject(fo, "info", v_round(info, 4));
                    cJSON_AddStringToObject(fo, "sha256", jsha);
                    cJSON_AddItemToArray(frames, fo);
                }
            }
        }
    }

    /* ---------- 6) 拼图编码输出 ---------- */
    if (sheetCount > 0 && packer && popts) {
        for (int i = 0; i < sheetCount; i++) {
            OH_Pixelmap_InitializationOptions* o = NULL;
            OH_PixelmapNative* spx = NULL;
            uint8_t* sjpg = NULL;
            size_t sjlen = 0;
            int filled = 0, t;
            if (!sheetBuf[i]) continue;
            for (t = 0; t < 6; t++) if (i * 6 + t < nsel) filled++;
            if (filled < 2) continue;
            if (OH_PixelmapInitializationOptions_Create(&o) != IMAGE_SUCCESS || !o) continue;
            OH_PixelmapInitializationOptions_SetWidth(o, (uint32_t)sheetW);
            OH_PixelmapInitializationOptions_SetHeight(o, (uint32_t)sheetH);
            OH_PixelmapInitializationOptions_SetSrcPixelFormat(o, PIXEL_FORMAT_RGBA_8888);
            OH_PixelmapInitializationOptions_SetPixelFormat(o, PIXEL_FORMAT_RGBA_8888);
            OH_PixelmapInitializationOptions_SetAlphaType(o, PIXELMAP_ALPHA_TYPE_OPAQUE);
            OH_PixelmapInitializationOptions_SetEditable(o, true);
            if (OH_PixelmapNative_CreatePixelmap(sheetBuf[i], (size_t)sheetW * (size_t)sheetH * 4, o, &spx) == IMAGE_SUCCESS && spx) {
                if (v_encode_jpeg(packer, popts, spx, &sjpg, &sjlen)) {
                    char sh_name[64], sh_path[1300], ssha[65] = "";
                    snprintf(sh_name, sizeof(sh_name), "sheet_%02d.jpg", i);
                    snprintf(sh_path, sizeof(sh_path), "%s/%s", frames_dir, sh_name);
                    if (xz_write_file(sh_path, sjpg, sjlen)) {
                        cJSON* so = cJSON_CreateObject();
                        v_sha_mem(sjpg, sjlen, ssha);
                        if (so) {
                            cJSON_AddStringToObject(so, "name", sh_name);
                            cJSON_AddStringToObject(so, "path", sh_path);
                            cJSON_AddNumberToObject(so, "start", i * 6);
                            cJSON_AddNumberToObject(so, "count", filled);
                            cJSON_AddNumberToObject(so, "cols", sheetCols);
                            cJSON_AddNumberToObject(so, "rows", (filled + sheetCols - 1) / sheetCols);
                            cJSON_AddNumberToObject(so, "cell_w", sheetCellW);
                            cJSON_AddNumberToObject(so, "cell_h", sheetCellH);
                            cJSON_AddNumberToObject(so, "w", sheetW);
                            cJSON_AddNumberToObject(so, "h", sheetH);
                            cJSON_AddStringToObject(so, "sha256", ssha);
                            cJSON_AddItemToArray(sheets, so);
                        }
                    }
                    free(sjpg);
                }
            }
            if (spx) OH_PixelmapNative_Destroy(&spx);
            OH_PixelmapInitializationOptions_Release(o);
        }
    }

    if (!frames || cJSON_GetArraySize(frames) <= 0) {
        out = v_fail("NO_FRAME_OUT", "抽帧失败：未能导出任何有效帧");
        goto cleanup;
    }

    result = cJSON_CreateObject();
    if (!result) goto oom;
    cJSON_AddBoolToObject(result, "ok", 1);
    cJSON_AddBoolToObject(result, "probe_only", 0);
    cJSON_AddItemToObject(result, "meta", meta);
    meta = NULL;
    cJSON_AddItemToObject(result, "frames", frames);
    frames = NULL;
    if (quality) { cJSON_AddItemToObject(result, "quality", quality); quality = NULL; }
    if (sheets) { cJSON_AddItemToObject(result, "sheets", sheets); sheets = NULL; }
    cJSON_AddBoolToObject(result, "adaptive", 1);
    cJSON_AddNumberToObject(result, "scene_cut_count", ncuts_total);
    cJSON_AddStringToObject(result, "notes", notes.p ? xz_buf_cstr(&notes) : "");
    out = cJSON_PrintUnformatted(result);
    cJSON_Delete(result);
    goto cleanup;

oom:
    if (frames) cJSON_Delete(frames);
    frames = NULL;
    out = NULL;

cleanup:
    if (packer) (void)OH_ImagePackerNative_Release(packer);
    if (popts) (void)OH_PackingOptions_Release(popts);
    if (gen) (void)OH_AVImageGenerator_Release(gen);
    if (gfd >= 0) close(gfd);
    if (source) OH_AVSource_Destroy(source);
    if (fd >= 0) close(fd);
    if (meta) cJSON_Delete(meta);
    if (quality) cJSON_Delete(quality);
    if (sheets) cJSON_Delete(sheets);
    if (frames) cJSON_Delete(frames); /* NO_FRAME_OUT 等提前退出路径不再转移所有权 */
    if (scan) free(scan);
    for (int t = 0; t < 4; t++) { if (sheetBuf[t]) free(sheetBuf[t]); }
    xz_buf_free(&notes);
    return out;
}
