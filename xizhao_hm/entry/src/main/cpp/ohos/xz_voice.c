/* xz_voice.c - 鸿蒙原生声纹分析（等价 c_app/scripts/voice_analyze.py）
 *
 * 完整复刻 Python 脚本的算法与输出 JSON：
 *   - 16-bit PCM WAV 解析（RIFF/RIFX/RF64，多声道均值转单声道）
 *   - resample_poly 等价多相重采样（firwin(kaiser 5.0) + upfirdn）
 *   - VAD：25ms 帧 / 10ms 帧移，能量+过零率，300ms 静音合并，过滤 <0.5s
 *   - 帧特征：预加重 0.97、Hamming、512 点 rfft、26 Mel、log、DCT-II 13 维
 *     + 对数能量 + 过零率 = 15 维；窗口均值/标准差 = 30 维，逐维加权后 L2
 *   - 层次聚类：平均链接（预计算距离），轮廓系数选 2..6 最优簇数，
 *     分数 <0.10 回退阈值 0.25，最后质心相似度 >=0.90 合并
 *   - 输出每个说话人质心、分段 WAV base64、档案最相似候选
 */
#define _CRT_SECURE_NO_WARNINGS
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "xz_voice.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdarg.h>
#include <math.h>
#include <ctype.h>
#include <float.h>

#define VZ_PI 3.141592653589793238462643383279502884
#define VZ_SR 16000
#define VZ_FRAME_LEN 400
#define VZ_FRAME_HOP 160
#define VZ_NFFT 512
#define VZ_NBINS (VZ_NFFT / 2 + 1)
#define VZ_N_MEL 26
#define VZ_N_MFCC 13
#define VZ_FEAT_DIM 30
#define VZ_WIN_SEC 3.0
#define VZ_WIN_HOP_SEC 1.5
#define VZ_MAX_MERGE_SEC 30.0
#define VZ_SIM_MERGE 0.75
#define VZ_SIM_CENTROID 0.90
#define VZ_DIST_THRESHOLD 0.25
#define VZ_MIN_SEG_SEC 0.5
#define VZ_MAX_CLUSTERS 6

/* ---------------- 公共小工具 ---------------- */

static void vz_seterr(char* err, int ecap, const char* cls, const char* fmt, ...) {
    if (!err || ecap <= 0) return;
    char msg[600];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    msg[sizeof(msg) - 1] = 0;
    if (cls && cls[0]) snprintf(err, (size_t)ecap, "%s: %s", cls, msg);
    else snprintf(err, (size_t)ecap, "%s", msg);
    err[ecap - 1] = 0;
}

static char* vz_strdup(const char* s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

/* 与 Python round(x, nd) 对齐：按十进制保留 nd 位（就近偶舍入）后转回 double */
static double vz_round_nd(double x, int nd) {
    if (!isfinite(x)) return 0.0;
    char buf[128];
    snprintf(buf, sizeof(buf), "%.*f", nd, x);
    return strtod(buf, NULL);
}

/* 与 Python _l2 一致：L2 归一化；范数非有限或 <1e-10 时置零 */
static void vz_l2(double* v, int dim) {
    double s = 0.0;
    for (int i = 0; i < dim; i++) s += v[i] * v[i];
    double n = sqrt(s);
    if (!isfinite(n) || n < 1e-10) {
        memset(v, 0, sizeof(double) * (size_t)dim);
        return;
    }
    for (int i = 0; i < dim; i++) v[i] /= n;
}

static int vz_cmp_double(const void* a, const void* b) {
    double x = *(const double*)a;
    double y = *(const double*)b;
    return (x > y) - (x < y);
}

static char* vz_b64_encode(const unsigned char* data, size_t len) {
    static const char B[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t outlen = ((len + 2) / 3) * 4;
    char* out = (char*)malloc(outlen + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | data[i + 2];
        out[o++] = B[(v >> 18) & 63];
        out[o++] = B[(v >> 12) & 63];
        out[o++] = B[(v >> 6) & 63];
        out[o++] = B[v & 63];
        i += 3;
    }
    if (i < len) {
        unsigned v = (unsigned)data[i] << 16;
        int rem = (int)(len - i);
        if (rem == 2) v |= (unsigned)data[i + 1] << 8;
        out[o++] = B[(v >> 18) & 63];
        out[o++] = B[(v >> 12) & 63];
        out[o++] = rem == 2 ? B[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return out;
}

static unsigned char* vz_read_all(const char* path, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!path) return NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0 || sz > (long)(1024L * 1024L * 1024L)) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    unsigned char* buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = sz > 0 ? fread(buf, 1, (size_t)sz, f) : 0;
    fclose(f);
    buf[got] = 0;
    if (out_len) *out_len = got;
    return buf;
}

/* ---------------- WAV 解析与重采样 ---------------- */

static uint16_t vz_rd16(const unsigned char* p, int be) {
    return be ? (uint16_t)(((uint16_t)p[0] << 8) | p[1])
              : (uint16_t)(((uint16_t)p[1] << 8) | p[0]);
}
static uint32_t vz_rd32(const unsigned char* p, int be) {
    if (be)
        return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
    return ((uint32_t)p[3] << 24) | ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];
}
static uint64_t vz_rd64(const unsigned char* p, int be) {
    uint64_t hi = vz_rd32(p + (be ? 0 : 4), be);
    uint64_t lo = vz_rd32(p + (be ? 4 : 0), be);
    return (hi << 32) | lo;
}

/* 修正贝塞尔 I0（级数展开，beta<=5 时收敛很快，double 精度足够） */
static double vz_bessel_i0(double x) {
    double term = 1.0, sum = 1.0;
    double x2 = x * x / 4.0;
    for (int k = 1; k < 200; k++) {
        term *= x2 / ((double)k * (double)k);
        sum += term;
        if (term < 1e-18 * sum) break;
    }
    return sum;
}

/* 与 scipy.signal._upfirdn._output_len 一致 */
static size_t vz_out_len(size_t len_h, size_t in_len, int up, int down) {
    unsigned long long L = (unsigned long long)(in_len - 1) * (unsigned long long)up
                         + (unsigned long long)len_h;
    return (size_t)((L - 1) / (unsigned long long)down + 1);
}

/*
 * 等价 scipy.signal.resample_poly(x, up, down) 默认参数：
 *   window=('kaiser', 5.0), padtype='constant', cval=0。
 * 滤波器为 firwin(2*half_len+1, 1/max_rate, window=('kaiser',5.0))*up，
 * 经 upfirdn 零填充卷积后按 down 抽取并裁剪到 n_out。
 */
static int vz_resample_poly(const double* x, size_t n_in, int up, int down,
                            double** out_p, size_t* out_n_p) {
    *out_p = NULL;
    *out_n_p = 0;
    if (n_in == 0) {
        double* z = (double*)malloc(sizeof(double));
        if (!z) return 0;
        *out_p = z;
        *out_n_p = 0;
        return 1;
    }
    if (up == 1 && down == 1) {
        double* y = (double*)malloc(n_in * sizeof(double));
        if (!y) return 0;
        memcpy(y, x, n_in * sizeof(double));
        *out_p = y;
        *out_n_p = n_in;
        return 1;
    }
    int max_rate = up > down ? up : down;
    int half_len = 10 * max_rate;
    size_t numtaps = (size_t)(2 * half_len + 1);
    double fc = 1.0 / (double)max_rate;
    double* h = (double*)malloc(numtaps * sizeof(double));
    if (!h) return 0;
    double i0b = vz_bessel_i0(5.0);
    double alpha = 0.5 * (double)(numtaps - 1);
    double sumh = 0.0;
    for (size_t n = 0; n < numtaps; n++) {
        double m = (double)n - alpha;
        double xarg = fc * m;
        double sinc = (xarg == 0.0) ? 1.0 : sin(VZ_PI * xarg) / (VZ_PI * xarg);
        double val = fc * sinc;
        double t = ((double)n - alpha) / alpha;
        double arg = 1.0 - t * t;
        if (arg < 0.0) arg = 0.0;
        double win = vz_bessel_i0(5.0 * sqrt(arg)) / i0b;
        val *= win;
        h[n] = val;
        sumh += val;
    }
    for (size_t n = 0; n < numtaps; n++) h[n] = h[n] / sumh * (double)up;

    unsigned long long prod = (unsigned long long)n_in * (unsigned long long)up;
    size_t n_out = (size_t)(prod / (unsigned long long)down
                            + ((prod % (unsigned long long)down) ? 1ULL : 0ULL));
    size_t n_pre_pad = (size_t)(down - (half_len % down));
    size_t n_post_pad = 0;
    size_t n_pre_remove = (size_t)((half_len + n_pre_pad) / down);
    while (vz_out_len(numtaps + n_pre_pad + n_post_pad, n_in, up, down) < n_out + n_pre_remove)
        n_post_pad++;
    size_t lh = numtaps + n_pre_pad + n_post_pad;
    double* hp = (double*)calloc(lh, sizeof(double));
    if (!hp) { free(h); return 0; }
    memcpy(hp + n_pre_pad, h, numtaps * sizeof(double));
    free(h);
    double* y = (double*)malloc((n_out ? n_out : 1) * sizeof(double));
    if (!y) { free(hp); return 0; }

    long long lh_ll = (long long)lh;
    long long nin_ll = (long long)n_in;
    long long jnz_lo = (long long)n_pre_pad;
    long long jnz_hi = (long long)(n_pre_pad + numtaps - 1);
    for (size_t k = 0; k < n_out; k++) {
        long long o = (long long)k + (long long)n_pre_remove;
        long long nsc = o * (long long)down;
        double acc = 0.0;
        long long j0 = nsc % up;
        long long jmin = nsc - (nin_ll - 1) * (long long)up;
        if (jmin < jnz_lo) jmin = jnz_lo;
        long long jstart = j0;
        if (jstart < jmin) {
            long long diff = jmin - jstart;
            jstart += ((diff + up - 1) / up) * (long long)up;
        }
        long long jmax = nsc;
        if (jmax > lh_ll - 1) jmax = lh_ll - 1;
        if (jmax > jnz_hi) jmax = jnz_hi;
        for (long long j = jstart; j <= jmax; j += up) {
            long long t = (nsc - j) / (long long)up;
            if (t >= 0 && t < nin_ll) acc += hp[j] * x[t];
        }
        y[k] = acc;
    }
    free(hp);
    *out_p = y;
    *out_n_p = n_out;
    return 1;
}

/* 读取 WAV → 16k 单声道 int16（等价 Python read_wav_16k） */
static int vz_read_wav_16k(const char* path, int16_t** out_pcm, size_t* out_n,
                           char* err, int ecap) {
    *out_pcm = NULL;
    *out_n = 0;
    size_t flen = 0;
    unsigned char* file = vz_read_all(path, &flen);
    if (!file) {
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：无法打开文件");
        return 0;
    }
    if (flen < 12) {
        free(file);
        vz_seterr(err, ecap, "ValueError",
                  "无法解析 WAV 文件：Binary structure of wave file is not compliant");
        return 0;
    }
    int big = 0, rf64 = 0;
    if (memcmp(file, "RIFF", 4) == 0) big = 0;
    else if (memcmp(file, "RIFX", 4) == 0) big = 1;
    else if (memcmp(file, "RF64", 4) == 0) { big = 0; rf64 = 1; }
    else {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：File format not understood");
        return 0;
    }
    if (memcmp(file + 8, "WAVE", 4) != 0) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：File format not understood");
        return 0;
    }
    int have_fmt = 0, have_data = 0;
    int format_tag = 0, channels = 0, bit_depth = 0, block_align = 0;
    uint32_t fs = 0, bytes_per_second = 0;
    size_t data_off = 0, data_declared = 0;
    size_t pos = 12;
    int parse_err = 0;
    char parse_msg[256] = {0};
    while (pos + 8 <= flen) {
        const unsigned char* cid = file + pos;
        uint32_t csize = vz_rd32(file + pos + 4, big);
        size_t payload = pos + 8;
        if (memcmp(cid, "fmt ", 4) == 0) {
            if (csize < 16 || payload + 16 > flen) {
                parse_err = 1;
                snprintf(parse_msg, sizeof(parse_msg),
                         "Binary structure of wave file is not compliant");
                break;
            }
            format_tag = (int)vz_rd16(file + payload, big);
            channels = (int)vz_rd16(file + payload + 2, big);
            fs = vz_rd32(file + payload + 4, big);
            bytes_per_second = vz_rd32(file + payload + 8, big);
            block_align = (int)vz_rd16(file + payload + 12, big);
            bit_depth = (int)vz_rd16(file + payload + 14, big);
            if (format_tag == 0xFFFE && csize >= 18) {
                if (payload + 18 > flen) {
                    parse_err = 1;
                    snprintf(parse_msg, sizeof(parse_msg),
                             "Binary structure of wave file is not compliant");
                    break;
                }
                int ext = (int)vz_rd16(file + payload + 16, big);
                if (ext >= 22) {
                    if (payload + 40 > flen) {
                        parse_err = 1;
                        snprintf(parse_msg, sizeof(parse_msg),
                                 "Binary structure of wave file is not compliant");
                        break;
                    }
                    const unsigned char* raw_guid = file + payload + 18 + 6;
                    static const unsigned char tail_le[12] = {
                        0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                        0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
                    };
                    static const unsigned char tail_be[12] = {
                        0x00, 0x00, 0x00, 0x10, 0x80, 0x00,
                        0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71
                    };
                    const unsigned char* tail = big ? tail_be : tail_le;
                    if (memcmp(raw_guid + 4, tail, 12) == 0)
                        format_tag = (int)vz_rd32(raw_guid, big);
                } else {
                    parse_err = 1;
                    snprintf(parse_msg, sizeof(parse_msg),
                             "Binary structure of wave file is not compliant");
                    break;
                }
            }
            if (format_tag != 1 && format_tag != 3) {
                parse_err = 1;
                snprintf(parse_msg, sizeof(parse_msg),
                         "Unknown wave file format: %d. Supported formats: PCM, IEEE_FLOAT",
                         format_tag);
                break;
            }
            if (format_tag == 1) {
                if ((uint64_t)bytes_per_second != (uint64_t)fs * (uint64_t)block_align) {
                    parse_err = 1;
                    snprintf(parse_msg, sizeof(parse_msg),
                             "WAV header is invalid: nAvgBytesPerSec must equal product of "
                             "nSamplesPerSec and nBlockAlign");
                    break;
                }
            }
            have_fmt = 1;
            size_t skip = (size_t)csize + (csize & 1u);
            if (skip > flen - payload) { pos = flen; break; }
            pos = payload + skip;
        } else if (memcmp(cid, "data", 4) == 0) {
            if (rf64) {
                if (flen < 36) {
                    parse_err = 1;
                    snprintf(parse_msg, sizeof(parse_msg),
                             "Binary structure of wave file is not compliant");
                    break;
                }
                data_declared = (size_t)vz_rd64(file + 28, 0);
            } else {
                data_declared = csize;
            }
            if (!have_fmt) {
                parse_err = 1;
                snprintf(parse_msg, sizeof(parse_msg), "data chunk before fmt chunk");
                break;
            }
            data_off = payload;
            have_data = 1;
            break;
        } else {
            size_t skip = (size_t)csize + (csize & 1u);
            if (skip > flen - payload) { pos = flen; break; }
            pos = payload + skip;
        }
    }
    if (parse_err) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：%s", parse_msg);
        return 0;
    }
    if (!have_fmt || !have_data) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：Unexpected end of file");
        return 0;
    }
    if (channels <= 0) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：非法声道数");
        return 0;
    }
    int bps = block_align / channels;
    if (bps <= 0) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "无法解析 WAV 文件：非法采样位宽");
        return 0;
    }
    /* dtype 判定（与 scipy.io.wavfile 一致） */
    enum { VZ_DT_U8, VZ_DT_I16, VZ_DT_I32, VZ_DT_I64, VZ_DT_F32, VZ_DT_F64 };
    int dt;
    if (format_tag == 1) {
        if (bit_depth >= 1 && bit_depth <= 8) dt = VZ_DT_U8;
        else if (bps == 3 || bps == 5 || bps == 6 || bps == 7)
            dt = (bps == 3) ? VZ_DT_I32 : VZ_DT_I64;
        else if (bit_depth <= 64) {
            if (bps == 2) dt = VZ_DT_I16;
            else if (bps == 4) dt = VZ_DT_I32;
            else if (bps == 8) dt = VZ_DT_I64;
            else if (bps == 1) dt = VZ_DT_U8;
            else dt = VZ_DT_I64;
        } else {
            free(file);
            vz_seterr(err, ecap, "ValueError",
                      "无法解析 WAV 文件：Unsupported bit depth: the WAV file has %d-bit integer data.",
                      bit_depth);
            return 0;
        }
    } else {
        if (bit_depth == 32 && bps == 4) dt = VZ_DT_F32;
        else if (bit_depth == 64 && bps == 8) dt = VZ_DT_F64;
        else {
            free(file);
            vz_seterr(err, ecap, "ValueError",
                      "无法解析 WAV 文件：Unsupported bit depth: the WAV file has %d-bit floating-point data.",
                      bit_depth);
            return 0;
        }
    }
    size_t header_samples = data_declared / (size_t)bps;
    size_t avail_bytes = data_off < flen ? flen - data_off : 0;
    size_t read_bytes = data_declared < avail_bytes ? data_declared : avail_bytes;
    size_t n_samples = read_bytes / (size_t)bps;
    if (header_samples < n_samples) n_samples = header_samples;
    if (n_samples > 0 && (n_samples % (size_t)channels) != 0) {
        free(file);
        vz_seterr(err, ecap, "ValueError",
                  "无法解析 WAV 文件：cannot reshape array of size %llu into shape (-1,%d)",
                  (unsigned long long)n_samples, channels);
        return 0;
    }
    if (n_samples == 0) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "WAV 为空");
        return 0;
    }
    if (dt != VZ_DT_I16 || big) {
        const char* base = "int16";
        const char* bshort = "i2";
        switch (dt) {
        case VZ_DT_U8: base = "uint8"; bshort = "u1"; break;
        case VZ_DT_I32: base = "int32"; bshort = "i4"; break;
        case VZ_DT_I64: base = "int64"; bshort = "i8"; break;
        case VZ_DT_F32: base = "float32"; bshort = "f4"; break;
        case VZ_DT_F64: base = "float64"; bshort = "f8"; break;
        default: base = "int16"; bshort = "i2"; break;
        }
        char dtn[24];
        if (big && dt != VZ_DT_U8) snprintf(dtn, sizeof(dtn), ">%s", bshort);
        else snprintf(dtn, sizeof(dtn), "%s", base);
        free(file);
        vz_seterr(err, ecap, "ValueError", "仅支持 16-bit PCM WAV（当前 dtype=%s）", dtn);
        return 0;
    }
    size_t mono_len = n_samples / (size_t)channels;
    double* mono = (double*)malloc(mono_len * sizeof(double));
    if (!mono) {
        free(file);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    const unsigned char* dp = file + data_off;
    if (channels == 1) {
        for (size_t i = 0; i < mono_len; i++) {
            int16_t s = (int16_t)vz_rd16(dp + i * 2, big);
            mono[i] = (double)s;
        }
    } else {
        for (size_t i = 0; i < mono_len; i++) {
            double sum = 0.0;
            for (int c = 0; c < channels; c++) {
                int16_t s = (int16_t)vz_rd16(dp + (i * (size_t)channels + (size_t)c) * 2, big);
                sum += (double)s;
            }
            mono[i] = sum / (double)channels;
        }
    }
    free(file);
    file = NULL;

    if (fs != (uint32_t)VZ_SR) {
        int a = VZ_SR;
        int b = (int)fs;
        while (b != 0) { int t = a % b; a = b; b = t; }
        int g = a;
        int up = g > 0 ? VZ_SR / g : 0;
        int down = g > 0 ? (int)fs / g : 0;
        if (g <= 0 || up < 1 || down < 1) {
            free(mono);
            vz_seterr(err, ecap, "ValueError", "重采样失败（%u -> 16000）：up and down must be >= 1",
                      fs);
            return 0;
        }
        double* res = NULL;
        size_t res_n = 0;
        if (!vz_resample_poly(mono, mono_len, up, down, &res, &res_n)) {
            free(mono);
            vz_seterr(err, ecap, "ValueError", "重采样失败（%u -> 16000）：内存不足", fs);
            return 0;
        }
        free(mono);
        mono = res;
        mono_len = res_n;
    }

    int16_t* pcm = (int16_t*)malloc((mono_len ? mono_len : 1) * sizeof(int16_t));
    if (!pcm) {
        free(mono);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    for (size_t i = 0; i < mono_len; i++) {
        double r = nearbyint(mono[i]);
        if (r < -32768.0) r = -32768.0;
        if (r > 32767.0) r = 32767.0;
        pcm[i] = (int16_t)(int)r;
    }
    free(mono);
    if (mono_len < (size_t)(0.2 * VZ_SR)) {
        free(pcm);
        vz_seterr(err, ecap, "ValueError", "音频过短（需 >=0.2 秒）");
        return 0;
    }
    *out_pcm = pcm;
    *out_n = mono_len;
    return 1;
}

/* ---------------- 特征表 ---------------- */

typedef struct {
    double hamming[VZ_FRAME_LEN];
    double mel_fb[VZ_N_MEL][VZ_NBINS];
    double dct_mat[VZ_N_MFCC][VZ_N_MEL];
    double twr[VZ_NFFT / 2];
    double twi[VZ_NFFT / 2];
    int rev[VZ_NFFT];
    double feat_w[VZ_FEAT_DIM];
} VzTables;

static void vz_init_tables(VzTables* T) {
    /* Hamming（np.hamming，对称） */
    for (int n = 0; n < VZ_FRAME_LEN; n++) {
        double c = cos(2.0 * VZ_PI * (double)n / (double)(VZ_FRAME_LEN - 1));
        T->hamming[n] = 0.54 - 0.46 * c;
    }
    /* Mel 滤波器组 */
    double fmin = 20.0, fmax = 8000.0;
    double mmin = 2595.0 * log10(1.0 + fmin / 700.0);
    double mmax = 2595.0 * log10(1.0 + fmax / 700.0);
    int bins[VZ_N_MEL + 2];
    double step = (mmax - mmin) / (double)(VZ_N_MEL + 2 - 1);
    for (int i = 0; i < VZ_N_MEL + 2; i++) {
        double melv;
        if (i == VZ_N_MEL + 1) melv = mmax;
        else melv = (double)i * step + mmin;
        double hz = 700.0 * (pow(10.0, melv / 2595.0) - 1.0);
        double b = floor((double)(VZ_NFFT + 1) * hz / (double)VZ_SR);
        bins[i] = (int)b;
    }
    memset(T->mel_fb, 0, sizeof(T->mel_fb));
    for (int i = 0; i < VZ_N_MEL; i++) {
        int l = bins[i], c = bins[i + 1], r = bins[i + 2];
        if (c <= l || r <= c) continue;
        int jc = c < VZ_NBINS ? c : VZ_NBINS;
        int jr = r < VZ_NBINS ? r : VZ_NBINS;
        for (int j = l; j < jc; j++) {
            if (j < 0) continue;
            T->mel_fb[i][j] = (double)(j - l) / (double)(c - l);
        }
        for (int j = c; j < jr; j++) {
            if (j < 0) continue;
            T->mel_fb[i][j] = (double)(r - j) / (double)(r - c);
        }
    }
    for (int i = 0; i < VZ_N_MEL; i++) {
        double s = 0.0;
        for (int j = 0; j < VZ_NBINS; j++) s += T->mel_fb[i][j];
        if (s > 0.0)
            for (int j = 0; j < VZ_NBINS; j++) T->mel_fb[i][j] /= s;
    }
    /* DCT-II（正交归一）变换矩阵：
     * DCT_MAT = scipy.fftpack.dct(np.eye(N_MEL), type=2, norm="ortho")[:N_MFCC]，
     * mfcc[j] = sum_m logmel[m] * DCT_MAT.T[m][j]
     *         = sum_m logmel[m] * w_m * cos(pi*m*(2*j+1)/(2*N_MEL)),
     * 其中 w_0 = sqrt(1/N)，w_m = sqrt(2/N) (m>0)。 */
    for (int j = 0; j < VZ_N_MFCC; j++) {
        for (int m = 0; m < VZ_N_MEL; m++) {
            double wm = (m == 0) ? sqrt(1.0 / (double)VZ_N_MEL)
                                 : sqrt(2.0 / (double)VZ_N_MEL);
            double cs = cos(VZ_PI * (double)m * (2.0 * (double)j + 1.0)
                            / (2.0 * (double)VZ_N_MEL));
            T->dct_mat[j][m] = wm * cs;
        }
    }
    /* FFT 旋转因子与位反转表 */
    for (int k = 0; k < VZ_NFFT / 2; k++) {
        double ang = -2.0 * VZ_PI * (double)k / (double)VZ_NFFT;
        T->twr[k] = cos(ang);
        T->twi[k] = sin(ang);
    }
    for (int i = 0; i < VZ_NFFT; i++) {
        int r = 0;
        for (int b = 0; b < 9; b++) r |= ((i >> b) & 1) << (8 - b);
        T->rev[i] = r;
    }
    /* 逐维权重 */
    for (int i = 0; i < VZ_FEAT_DIM; i++) {
        int k = i % 15;
        T->feat_w[i] = (k == 0) ? 0.03 : (k >= 13 ? 0.15 : 1.0);
    }
}

static void vz_fft512(const VzTables* T, double* re, double* im) {
    for (int i = 0; i < VZ_NFFT; i++) {
        int j = T->rev[i];
        if (i < j) {
            double t = re[i]; re[i] = re[j]; re[j] = t;
            t = im[i]; im[i] = im[j]; im[j] = t;
        }
    }
    for (int len = 2; len <= VZ_NFFT; len <<= 1) {
        int half = len >> 1;
        int step = VZ_NFFT / len;
        for (int i = 0; i < VZ_NFFT; i += len) {
            for (int j = 0; j < half; j++) {
                double wr = T->twr[j * step];
                double wi = T->twi[j * step];
                int a = i + j, b = a + half;
                double br = re[b], bi = im[b];
                double tr = br * wr - bi * wi;
                double ti = br * wi + bi * wr;
                re[b] = re[a] - tr;
                im[b] = im[a] - ti;
                re[a] = re[a] + tr;
                im[a] = im[a] + ti;
            }
        }
    }
}

/*
 * 单窗口特征（30 维，已加权并 L2 归一化），等价 Python window_feature。
 * x16/x_len 为 16k 单声道 int16。
 */
static int vz_window_feature(const VzTables* T, const int16_t* x16, size_t x_len,
                             double start, double end, double out[VZ_FEAT_DIM]) {
    long long a = (long long)nearbyint(start * (double)VZ_SR);
    if (a < 0) a = 0;
    long long b = (long long)nearbyint(end * (double)VZ_SR);
    if (b > (long long)x_len) b = (long long)x_len;
    if (b - a < 1600)
        b = ((long long)x_len < a + 1600) ? (long long)x_len : a + 1600;
    size_t seg_len = b > a ? (size_t)(b - a) : 0;
    size_t L = seg_len < VZ_FRAME_LEN ? VZ_FRAME_LEN : seg_len;
    int frames = 1 + (int)((L - VZ_FRAME_LEN) / VZ_FRAME_HOP);

    double* segp = (double*)calloc(L, sizeof(double));
    double* xp = (double*)calloc(L, sizeof(double));
    double* feats = (double*)malloc((size_t)frames * 15 * sizeof(double));
    if (!segp || !xp || !feats) {
        free(segp); free(xp); free(feats);
        return 0;
    }
    if (seg_len > 0) {
        for (size_t i = 0; i < seg_len; i++) segp[i] = (double)x16[a + (long long)i];
        xp[0] = segp[0];
        for (size_t i = 1; i < seg_len; i++) xp[i] = segp[i] - 0.97 * segp[i - 1];
        /* 其余位置保持 0（与 preemphasis 后再零填充一致） */
    }

    double re[VZ_NFFT], im[VZ_NFFT], spec[VZ_NBINS], logmel[VZ_N_MEL];
    for (int fi = 0; fi < frames; fi++) {
        int base = fi * VZ_FRAME_HOP;
        const double* rf = segp + base;
        const double* xf = xp + base;
        double esum = 0.0;
        for (int i = 0; i < VZ_FRAME_LEN; i++) {
            double v = rf[i];
            esum += v * v;
        }
        double log_e = log(esum / (double)VZ_FRAME_LEN + 1e-10);
        int trans = 0;
        int prev = rf[0] < 0.0;
        for (int i = 1; i < VZ_FRAME_LEN; i++) {
            int cur = rf[i] < 0.0;
            if (cur != prev) trans++;
            prev = cur;
        }
        double zcr = (double)((float)trans / (float)(VZ_FRAME_LEN - 1));

        for (int i = 0; i < VZ_FRAME_LEN; i++) re[i] = xf[i] * T->hamming[i];
        for (int i = VZ_FRAME_LEN; i < VZ_NFFT; i++) re[i] = 0.0;
        for (int i = 0; i < VZ_NFFT; i++) im[i] = 0.0;
        vz_fft512(T, re, im);
        for (int k = 0; k < VZ_NBINS; k++) spec[k] = re[k] * re[k] + im[k] * im[k];
        for (int m = 0; m < VZ_N_MEL; m++) {
            const double* row = T->mel_fb[m];
            double acc = 0.0;
            for (int k = 0; k < VZ_NBINS; k++) acc += spec[k] * row[k];
            if (acc < 1e-10) acc = 1e-10;
            logmel[m] = log(acc);
        }
        double* frow = feats + (size_t)fi * 15;
        for (int j = 0; j < VZ_N_MFCC; j++) {
            const double* drow = T->dct_mat[j];
            double acc = 0.0;
            for (int m = 0; m < VZ_N_MEL; m++) acc += logmel[m] * drow[m];
            frow[j] = acc;
        }
        frow[13] = log_e;
        frow[14] = zcr;
    }

    double mean[15] = {0}, sdev[15] = {0};
    for (int fi = 0; fi < frames; fi++) {
        const double* frow = feats + (size_t)fi * 15;
        for (int j = 0; j < 15; j++) mean[j] += frow[j];
    }
    for (int j = 0; j < 15; j++) mean[j] /= (double)frames;
    for (int fi = 0; fi < frames; fi++) {
        const double* frow = feats + (size_t)fi * 15;
        for (int j = 0; j < 15; j++) {
            double d = frow[j] - mean[j];
            sdev[j] += d * d;
        }
    }
    for (int j = 0; j < 15; j++) sdev[j] = sqrt(sdev[j] / (double)frames);

    for (int j = 0; j < 15; j++) {
        out[j] = mean[j] * T->feat_w[j];
        out[15 + j] = sdev[j] * T->feat_w[15 + j];
    }
    vz_l2(out, VZ_FEAT_DIM);
    free(segp);
    free(xp);
    free(feats);
    return 1;
}

/* ---------------- VAD 与窗口切分 ---------------- */

typedef struct {
    double s, e;
} VzPair;

static double vz_percentile_linear(double* values, int n, double q) {
    qsort(values, (size_t)n, sizeof(double), vz_cmp_double);
    if (n <= 1) return n == 1 ? values[0] : 0.0;
    double h = (double)(n - 1) * (q / 100.0);
    int lo = (int)floor(h);
    int hi = (int)ceil(h);
    if (lo < 0) lo = 0;
    if (hi >= n) hi = n - 1;
    if (lo == hi) return values[lo];
    return values[lo] + (h - (double)lo) * (values[hi] - values[lo]);
}

static int vz_vad_segments(const int16_t* x16, size_t n, VzPair** segs_out, int* nseg_out) {
    *segs_out = NULL;
    *nseg_out = 0;
    int nf;
    if (n < VZ_FRAME_LEN) nf = 1;
    else nf = 1 + (int)((n - VZ_FRAME_LEN) / VZ_FRAME_HOP);
    double* e = (double*)malloc((size_t)nf * sizeof(double));
    double* z = (double*)malloc((size_t)nf * sizeof(double));
    double* esorted = (double*)malloc((size_t)nf * sizeof(double));
    unsigned char* active = (unsigned char*)malloc((size_t)nf);
    unsigned char* smooth = (unsigned char*)malloc((size_t)nf);
    int* rstart = (int*)malloc((size_t)nf * sizeof(int));
    int* rend = (int*)malloc((size_t)nf * sizeof(int));
    int* mstart = (int*)malloc((size_t)nf * sizeof(int));
    int* mend = (int*)malloc((size_t)nf * sizeof(int));
    if (!e || !z || !esorted || !active || !smooth || !rstart || !rend || !mstart || !mend) {
        free(e); free(z); free(esorted); free(active); free(smooth);
        free(rstart); free(rend); free(mstart); free(mend);
        return -1;
    }
    for (int f = 0; f < nf; f++) {
        size_t base = (size_t)f * VZ_FRAME_HOP;
        double esum = 0.0;
        for (int i = 0; i < VZ_FRAME_LEN; i++) {
            double v;
            if (base + (size_t)i < n) v = (double)x16[base + (size_t)i];
            else v = 0.0;
            esum += v * v;
        }
        e[f] = esum / (double)VZ_FRAME_LEN;
        int trans = 0;
        int prev = 0;
        for (int i = 0; i < VZ_FRAME_LEN; i++) {
            double v;
            if (base + (size_t)i < n) v = (double)x16[base + (size_t)i];
            else v = 0.0;
            int cur = v < 0.0;
            if (i > 0 && cur != prev) trans++;
            prev = cur;
        }
        z[f] = (double)((float)trans / (float)(VZ_FRAME_LEN - 1));
        esorted[f] = e[f];
    }
    double noise = vz_percentile_linear(esorted, nf, 15.0);
    /* esorted 已被排序，需重新拷贝供 90 分位 */
    for (int f = 0; f < nf; f++) esorted[f] = e[f];
    double high = vz_percentile_linear(esorted, nf, 90.0);
    double thr;
    if (high <= noise * 4.0 || noise <= 0.0)
        thr = (high * 0.10 > 1e-7) ? high * 0.10 : 1e-7;
    else {
        double t1 = noise * 4.0;
        double t2 = high * 0.03;
        thr = (t1 > t2 ? t1 : t2);
        if (thr < 1e-7) thr = 1e-7;
    }
    int cnt = 0;
    for (int f = 0; f < nf; f++) {
        active[f] = (e[f] > thr && z[f] < 0.60) ? 1 : 0;
        cnt += active[f];
    }
    if ((double)cnt / (double)nf < 0.02) {
        for (int f = 0; f < nf; f++) active[f] = (e[f] > thr) ? 1 : 0;
    }
    /* 5 帧平滑（np.convolve mode='same'，核 1/5）：cnt>=3 等价 smooth>0.4 */
    for (int f = 0; f < nf; f++) {
        int c = 0;
        for (int k = -2; k <= 2; k++) {
            int idx = f + k;
            if (idx >= 0 && idx < nf) c += active[idx] ? 1 : 0;
        }
        smooth[f] = (c >= 3) ? 1 : 0;
    }
    int nruns = 0;
    for (int i = 0; i < nf;) {
        if (!smooth[i]) { i++; continue; }
        int j = i;
        while (j + 1 < nf && smooth[j + 1]) j++;
        rstart[nruns] = i;
        rend[nruns] = j;
        nruns++;
        i = j + 1;
    }
    int nm = 0;
    for (int r = 0; r < nruns; r++) {
        if (nm > 0 && rstart[r] - mend[nm - 1] <= 30) {
            mend[nm - 1] = rend[r];
        } else {
            mstart[nm] = rstart[r];
            mend[nm] = rend[r];
            nm++;
        }
    }
    double dur = (double)n / (double)VZ_SR;
    VzPair* segs = (VzPair*)malloc((size_t)(nm > 0 ? nm : 1) * sizeof(VzPair));
    if (!segs) {
        free(e); free(z); free(esorted); free(active); free(smooth);
        free(rstart); free(rend); free(mstart); free(mend);
        return -1;
    }
    int ns = 0;
    for (int r = 0; r < nm; r++) {
        double t0 = (double)(mstart[r] * VZ_FRAME_HOP) / (double)VZ_SR;
        double t1raw = (double)(mend[r] * VZ_FRAME_HOP + VZ_FRAME_LEN) / (double)VZ_SR;
        double t1 = t1raw < dur ? t1raw : dur;
        if (t1 - t0 >= VZ_MIN_SEG_SEC) {
            segs[ns].s = t0;
            segs[ns].e = t1;
            ns++;
        }
    }
    free(e); free(z); free(esorted); free(active); free(smooth);
    free(rstart); free(rend); free(mstart); free(mend);
    *segs_out = segs;
    *nseg_out = ns;
    return 1;
}

static int vz_cmp_pair(const void* a, const void* b) {
    const VzPair* p = (const VzPair*)a;
    const VzPair* q = (const VzPair*)b;
    if (p->s < q->s) return -1;
    if (p->s > q->s) return 1;
    if (p->e < q->e) return -1;
    if (p->e > q->e) return 1;
    return 0;
}

/* 等价 Python windows_from_segments */
static int vz_windows_from_segments(const VzPair* segs, int nsegs, double dur,
                                    VzPair** out_w, int* out_n) {
    *out_w = NULL;
    *out_n = 0;
    int cap = nsegs * 4 + 16;
    VzPair* out = (VzPair*)malloc((size_t)cap * sizeof(VzPair));
    if (!out) return 0;
    int n = 0;
#define VZ_PUSH_W(ws, we) do { \
        if (n == cap) { \
            cap *= 2; \
            VzPair* np = (VzPair*)realloc(out, (size_t)cap * sizeof(VzPair)); \
            if (!np) { free(out); return 0; } \
            out = np; \
        } \
        out[n].s = (ws); out[n].e = (we); n++; \
    } while (0)
    for (int k = 0; k < nsegs; k++) {
        double s = segs[k].s;
        double e = segs[k].e;
        if (s < 0.0) s = 0.0;
        if (e > dur) e = dur;
        if (e - s <= VZ_WIN_SEC + 0.25) {
            VZ_PUSH_W(s, e);
            continue;
        }
        double t = s;
        while (t + VZ_WIN_SEC < e - 0.05) {
            VZ_PUSH_W(t, t + VZ_WIN_SEC);
            t += VZ_WIN_HOP_SEC;
        }
        double ls = s > (e - VZ_WIN_SEC) ? s : (e - VZ_WIN_SEC);
        double le = e;
        if (n == 0 || fabs(out[n - 1].s - ls) > 1e-6 || fabs(out[n - 1].e - le) > 1e-6) {
            VZ_PUSH_W(ls, le);
        }
    }
#undef VZ_PUSH_W
    if (n <= 0) { free(out); return 0; }
    qsort(out, (size_t)n, sizeof(VzPair), vz_cmp_pair);
    int nu = 0;
    for (int i = 0; i < n; i++) {
        if (nu > 0 && fabs(out[i].s - out[nu - 1].s) < 1e-6 &&
            fabs(out[i].e - out[nu - 1].e) < 1e-6)
            continue;
        out[nu++] = out[i];
    }
    *out_w = out;
    *out_n = nu;
    return 1;
}

/* ---------------- 层次聚类 ---------------- */

typedef struct {
    int n;
    int* left;
    int* right;
    double* dist;
} VzTree;

static void vz_tree_free(VzTree* t) {
    free(t->left);
    free(t->right);
    free(t->dist);
    memset(t, 0, sizeof(*t));
}

/* 平均链接层次聚类树（预计算对称距离矩阵 D，节点编号 n..2n-2 为合并节点） */
static int vz_build_tree(const double* D, int n, VzTree* t) {
    memset(t, 0, sizeof(*t));
    t->n = n;
    t->left = (int*)malloc((size_t)(n - 1) * sizeof(int));
    t->right = (int*)malloc((size_t)(n - 1) * sizeof(int));
    t->dist = (double*)malloc((size_t)(n - 1) * sizeof(double));
    int total = 2 * n - 1;
    double** rows = (double**)calloc((size_t)total, sizeof(double*));
    int* active = (int*)malloc((size_t)n * sizeof(int));
    double* sz = (double*)calloc((size_t)total, sizeof(double));
    if (!t->left || !t->right || !t->dist || !rows || !active || !sz) {
        free(t->left); free(t->right); free(t->dist);
        free(rows); free(active); free(sz);
        memset(t, 0, sizeof(*t));
        return 0;
    }
    for (int i = 0; i < n; i++) {
        rows[i] = (double*)malloc((size_t)total * sizeof(double));
        if (!rows[i]) {
            for (int k = 0; k < i; k++) free(rows[k]);
            free(rows); free(active); free(sz);
            free(t->left); free(t->right); free(t->dist);
            memset(t, 0, sizeof(*t));
            return 0;
        }
        for (int j = 0; j < n; j++) rows[i][j] = D[(size_t)i * (size_t)n + (size_t)j];
        active[i] = i;
        sz[i] = 1.0;
    }
    int na = n;
    for (int step = 0; step < n - 1; step++) {
        double best = 0.0;
        int bi = -1, bj = -1;
        for (int a = 0; a < na; a++) {
            int idA = active[a];
            const double* rowA = rows[idA];
            for (int b = a + 1; b < na; b++) {
                int idB = active[b];
                double d = rowA[idB];
                if (bi < 0 || d < best) {
                    best = d;
                    bi = idA;
                    bj = idB;
                }
            }
        }
        int newId = n + step;
        t->left[step] = bi;
        t->right[step] = bj;
        t->dist[step] = best;
        double sa = sz[bi], sb = sz[bj];
        double* rowNew = (double*)malloc((size_t)total * sizeof(double));
        if (!rowNew) {
            for (int a = 0; a < na; a++) {
                if (rows[active[a]]) { free(rows[active[a]]); rows[active[a]] = NULL; }
            }
            for (int k = 0; k < newId; k++) if (rows[k]) { free(rows[k]); rows[k] = NULL; }
            free(rows); free(active); free(sz);
            free(t->left); free(t->right); free(t->dist);
            memset(t, 0, sizeof(*t));
            return 0;
        }
        rows[newId] = rowNew;
        double denom = sa + sb;
        for (int a = 0; a < na; a++) {
            int id = active[a];
            if (id == bi || id == bj) continue;
            double nd = (sa * rows[bi][id] + sb * rows[bj][id]) / denom;
            rowNew[id] = nd;
            rows[id][newId] = nd;
        }
        sz[newId] = denom;
        int w = 0;
        for (int a = 0; a < na; a++) {
            int id = active[a];
            if (id != bi && id != bj) active[w++] = id;
        }
        active[w++] = newId;
        na = w;
        free(rows[bi]); rows[bi] = NULL;
        free(rows[bj]); rows[bj] = NULL;
    }
    for (int a = 0; a < na; a++) {
        if (rows[active[a]]) { free(rows[active[a]]); rows[active[a]] = NULL; }
    }
    for (int k = 0; k < total; k++) if (rows[k]) free(rows[k]);
    free(rows);
    free(active);
    free(sz);
    return 1;
}

/* 等价 sklearn _hc_cut：反复拆分编号最大的簇节点，直到剩 k 个簇 */
static int vz_cut_tree(const VzTree* t, int k, int* labels) {
    int n = t->n;
    if (k < 1) k = 1;
    if (k > n) k = n;
    int* frontier = (int*)malloc((size_t)n * sizeof(int));
    int* stack = (int*)malloc((size_t)(2 * n) * sizeof(int));
    if (!frontier || !stack) { free(frontier); free(stack); return 0; }
    frontier[0] = 2 * n - 2;
    int nf = 1;
    for (int step = 0; step < k - 1; step++) {
        int bestIdx = -1, bestId = -1;
        for (int i = 0; i < nf; i++) {
            if (frontier[i] >= n && frontier[i] > bestId) {
                bestId = frontier[i];
                bestIdx = i;
            }
        }
        if (bestIdx < 0) break;
        int node = frontier[bestIdx];
        int mi = node - n;
        frontier[bestIdx] = t->left[mi];
        frontier[nf++] = t->right[mi];
    }
    for (int fi = 0; fi < nf; fi++) {
        int sp = 0;
        stack[sp++] = frontier[fi];
        while (sp > 0) {
            int node = stack[--sp];
            if (node < n) {
                labels[node] = fi;
            } else {
                int mi = node - n;
                stack[sp++] = t->left[mi];
                stack[sp++] = t->right[mi];
            }
        }
    }
    free(frontier);
    free(stack);
    return 1;
}

/* 轮廓系数（metric='precomputed'，等价 sklearn silhouette_score） */
static double vz_silhouette(const double* dist, int n, const int* labels, int k) {
    if (n <= 1 || k < 2 || k >= n) return 0.0;
    int* cnt = (int*)calloc((size_t)k, sizeof(int));
    if (!cnt) return 0.0;
    for (int i = 0; i < n; i++) {
        int l = labels[i];
        if (l >= 0 && l < k) cnt[l]++;
    }
    double total = 0.0;
    for (int i = 0; i < n; i++) {
        int li = labels[i];
        if (li < 0 || li >= k || cnt[li] <= 1) continue;
        const double* row = dist + (size_t)i * (size_t)n;
        double asum = 0.0;
        for (int j = 0; j < n; j++) {
            if (j != i && labels[j] == li) asum += row[j];
        }
        double a = asum / (double)(cnt[li] - 1);
        double b = INFINITY;
        for (int c = 0; c < k; c++) {
            if (c == li || cnt[c] == 0) continue;
            double s = 0.0;
            for (int j = 0; j < n; j++) {
                if (labels[j] == c) s += row[j];
            }
            double m = s / (double)cnt[c];
            if (m < b) b = m;
        }
        double denom = a > b ? a : b;
        double sil = (denom > 0.0) ? (b - a) / denom : 0.0;
        total += sil;
    }
    free(cnt);
    return total / (double)n;
}

static int vz_cmp_int(const void* a, const void* b) {
    int x = *(const int*)a;
    int y = *(const int*)b;
    return (x > y) - (x < y);
}

static int vz_find(int* parent, int a) {
    int r = a;
    while (parent[r] != r) r = parent[r];
    while (parent[a] != r) {
        int p = parent[a];
        parent[a] = r;
        a = p;
    }
    return r;
}

/* 等价 Python cluster_windows：返回每个窗口的簇标签（0..簇数-1） */
static int vz_cluster_windows(const double* F, int n, int* labels_out) {
    if (n <= 1) {
        if (n == 1) labels_out[0] = 0;
        return 1;
    }
    double* sim = (double*)malloc((size_t)n * (size_t)n * sizeof(double));
    double* dist = (double*)malloc((size_t)n * (size_t)n * sizeof(double));
    if (!sim || !dist) { free(sim); free(dist); return 0; }
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double dot = 0.0;
            const double* fi = F + (size_t)i * VZ_FEAT_DIM;
            const double* fj = F + (size_t)j * VZ_FEAT_DIM;
            for (int d = 0; d < VZ_FEAT_DIM; d++) dot += fi[d] * fj[d];
            if (dot > 1.0) dot = 1.0;
            if (dot < -1.0) dot = -1.0;
            sim[(size_t)i * (size_t)n + (size_t)j] = dot;
        }
    }
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) {
            double d = 1.0 - sim[(size_t)i * (size_t)n + (size_t)j];
            if (d < 0.0) d = 0.0;
            if (d > 2.0) d = 2.0;
            dist[(size_t)i * (size_t)n + (size_t)j] = d;
        }
        dist[(size_t)i * (size_t)n + (size_t)i] = 0.0;
    }
    for (int i = 0; i < n; i++) {
        for (int j = i + 1; j < n; j++) {
            double avg = (dist[(size_t)i * (size_t)n + (size_t)j] +
                          dist[(size_t)j * (size_t)n + (size_t)i]) / 2.0;
            dist[(size_t)i * (size_t)n + (size_t)j] = avg;
            dist[(size_t)j * (size_t)n + (size_t)i] = avg;
        }
    }
    if (n == 2) {
        if (sim[1] >= VZ_SIM_MERGE) {
            labels_out[0] = 0;
            labels_out[1] = 0;
        } else {
            labels_out[0] = 0;
            labels_out[1] = 1;
        }
        free(sim);
        free(dist);
        return 1;
    }

    VzTree tree;
    if (!vz_build_tree(dist, n, &tree)) {
        free(sim);
        free(dist);
        return 0;
    }
    int maxk = n - 1 < VZ_MAX_CLUSTERS ? n - 1 : VZ_MAX_CLUSTERS;
    double bestSil = 0.0;
    int haveBest = 0;
    int* bestLabels = (int*)malloc((size_t)n * sizeof(int));
    int* tmpLabels = (int*)malloc((size_t)n * sizeof(int));
    if (!bestLabels || !tmpLabels) {
        free(bestLabels); free(tmpLabels);
        vz_tree_free(&tree);
        free(sim); free(dist);
        return 0;
    }
    for (int kk = 2; kk <= maxk; kk++) {
        if (!vz_cut_tree(&tree, kk, tmpLabels)) continue;
        /* 检查不同标签数（等价 len(set(lab)) < 2） */
        int uniq = 1;
        for (int i = 1; i < n; i++) {
            int seen = 0;
            for (int j = 0; j < i; j++) if (tmpLabels[j] == tmpLabels[i]) { seen = 1; break; }
            if (!seen) uniq++;
        }
        if (uniq < 2) continue;
        double sil = vz_silhouette(dist, n, tmpLabels, kk);
        if (!haveBest || sil > bestSil) {
            bestSil = sil;
            memcpy(bestLabels, tmpLabels, (size_t)n * sizeof(int));
            haveBest = 1;
        }
    }
    if (haveBest && bestSil >= 0.10) {
        memcpy(labels_out, bestLabels, (size_t)n * sizeof(int));
    } else {
        /* 回退：平均链接距离阈值 0.25（等价 distance_threshold=DIST_THRESHOLD） */
        int cnt = 0;
        for (int i = 0; i < n - 1; i++) if (tree.dist[i] >= VZ_DIST_THRESHOLD) cnt++;
        int ncl = cnt + 1;
        if (ncl < 1) ncl = 1;
        if (ncl > n) ncl = n;
        if (!vz_cut_tree(&tree, ncl, labels_out)) {
            memset(labels_out, 0, (size_t)n * sizeof(int));
        }
    }
    free(bestLabels);
    free(tmpLabels);
    vz_tree_free(&tree);

    /* 质心近似重复（>=0.90）的簇合并（union-find） */
    int* sorted = (int*)malloc((size_t)n * sizeof(int));
    if (!sorted) { free(sim); free(dist); return 0; }
    memcpy(sorted, labels_out, (size_t)n * sizeof(int));
    qsort(sorted, (size_t)n, sizeof(int), vz_cmp_int);
    int nu = 0;
    for (int i = 0; i < n; i++) {
        if (nu == 0 || sorted[i] != sorted[nu - 1]) sorted[nu++] = sorted[i];
    }
    double* cents = (double*)malloc((size_t)nu * VZ_FEAT_DIM * sizeof(double));
    int* parent = (int*)malloc((size_t)nu * sizeof(int));
    if (!cents || !parent) {
        free(sorted); free(cents); free(parent); free(sim); free(dist);
        return 0;
    }
    for (int u = 0; u < nu; u++) {
        double mean[VZ_FEAT_DIM];
        memset(mean, 0, sizeof(mean));
        int lab = sorted[u];
        int mc = 0;
        for (int i = 0; i < n; i++) {
            if (labels_out[i] != lab) continue;
            const double* fi = F + (size_t)i * VZ_FEAT_DIM;
            for (int d = 0; d < VZ_FEAT_DIM; d++) mean[d] += fi[d];
            mc++;
        }
        for (int d = 0; d < VZ_FEAT_DIM; d++) mean[d] /= (double)mc;
        vz_l2(mean, VZ_FEAT_DIM);
        memcpy(cents + (size_t)u * VZ_FEAT_DIM, mean, sizeof(mean));
        parent[u] = u;
    }
    for (int i = 0; i < nu; i++) {
        for (int j = i + 1; j < nu; j++) {
            double dot = 0.0;
            const double* ci = cents + (size_t)i * VZ_FEAT_DIM;
            const double* cj = cents + (size_t)j * VZ_FEAT_DIM;
            for (int d = 0; d < VZ_FEAT_DIM; d++) dot += ci[d] * cj[d];
            if (dot >= VZ_SIM_CENTROID) {
                int ra = vz_find(parent, i);
                int rb = vz_find(parent, j);
                if (ra != rb) parent[rb] = ra;
            }
        }
    }
    int* remap = (int*)malloc((size_t)nu * sizeof(int));
    if (remap) {
        for (int u = 0; u < nu; u++) remap[u] = -1;
        int next = 0;
        for (int u = 0; u < nu; u++) {
            int r = vz_find(parent, u);
            if (remap[r] < 0) remap[r] = next++;
            int lab = sorted[u];
            for (int i = 0; i < n; i++) {
                if (labels_out[i] == lab) labels_out[i] = remap[r];
            }
        }
        free(remap);
    }
    free(cents);
    free(parent);
    free(sorted);
    free(sim);
    free(dist);
    return 1;
}

/* ---------------- 分段 WAV ---------------- */

static char* vz_wav_b64(const int16_t* x16, size_t n, double start, double end) {
    long long a = (long long)nearbyint(start * (double)VZ_SR);
    if (a < 0) a = 0;
    long long b = (long long)nearbyint(end * (double)VZ_SR);
    if (b > (long long)n) b = (long long)n;
    if (b <= a) return vz_strdup("");
    size_t cnt = (size_t)(b - a);
    size_t data_bytes = cnt * 2;
    size_t total = 44 + data_bytes;
    unsigned char* buf = (unsigned char*)malloc(total);
    if (!buf) return NULL;
    /* 与 Python wave 模块写出的标准 44 字节头一致 */
    memcpy(buf, "RIFF", 4);
    uint32_t riff_sz = (uint32_t)(36 + data_bytes);
    buf[4] = (unsigned char)(riff_sz & 0xFF);
    buf[5] = (unsigned char)((riff_sz >> 8) & 0xFF);
    buf[6] = (unsigned char)((riff_sz >> 16) & 0xFF);
    buf[7] = (unsigned char)((riff_sz >> 24) & 0xFF);
    memcpy(buf + 8, "WAVEfmt ", 8);
    buf[16] = 16; buf[17] = 0; buf[18] = 0; buf[19] = 0;      /* fmt size */
    buf[20] = 1;  buf[21] = 0;                                 /* PCM */
    buf[22] = 1;  buf[23] = 0;                                 /* mono */
    buf[24] = 0x80; buf[25] = 0x3E; buf[26] = 0; buf[27] = 0;  /* 16000 */
    buf[28] = 0x00; buf[29] = 0x7D; buf[30] = 0; buf[31] = 0;  /* 32000 */
    buf[32] = 2; buf[33] = 0;                                  /* block align */
    buf[34] = 16; buf[35] = 0;                                 /* bits */
    memcpy(buf + 36, "data", 4);
    buf[40] = (unsigned char)(data_bytes & 0xFF);
    buf[41] = (unsigned char)((data_bytes >> 8) & 0xFF);
    buf[42] = (unsigned char)((data_bytes >> 16) & 0xFF);
    buf[43] = (unsigned char)((data_bytes >> 24) & 0xFF);
    for (size_t i = 0; i < cnt; i++) {
        uint16_t v = (uint16_t)x16[(size_t)a + i];
        buf[44 + i * 2] = (unsigned char)(v & 0xFF);
        buf[45 + i * 2] = (unsigned char)((v >> 8) & 0xFF);
    }
    char* b64 = vz_b64_encode(buf, total);
    free(buf);
    return b64;
}

/* ---------------- 档案加载 ---------------- */

typedef struct {
    char* id;
    char* person_id;
    char* name;
    double emb[VZ_FEAT_DIM];
} VzProfile;

static void vz_profiles_free(VzProfile* p, int n) {
    if (!p) return;
    for (int i = 0; i < n; i++) {
        free(p[i].id);
        free(p[i].person_id);
        free(p[i].name);
    }
    free(p);
}

static char* vz_val_pystr(const cJSON* it) {
    if (!it) return vz_strdup("");
    if (cJSON_IsString(it)) return vz_strdup(it->valuestring ? it->valuestring : "");
    if (cJSON_IsNull(it)) return vz_strdup("None");
    if (cJSON_IsTrue(it)) return vz_strdup("True");
    if (cJSON_IsFalse(it)) return vz_strdup("False");
    if (cJSON_IsNumber(it)) {
        double d = it->valuedouble;
        char buf[64];
        if (isfinite(d) && d == (double)(long long)d && fabs(d) <= 9e15)
            snprintf(buf, sizeof(buf), "%.0f", d);
        else
            snprintf(buf, sizeof(buf), "%.15g", d);
        return vz_strdup(buf);
    }
    return vz_strdup("");
}

static char* vz_obj_pystr(const cJSON* obj, const char* key) {
    const cJSON* it = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (!it) return vz_strdup("");
    return vz_val_pystr(it);
}

typedef struct {
    double* v;
    size_t n, cap;
    int bad;
} VzDblVec;

static void vz_dbl_push(VzDblVec* d, double x) {
    if (d->bad) return;
    if (d->n == d->cap) {
        size_t nc = d->cap ? d->cap * 2 : 64;
        double* nv = (double*)realloc(d->v, nc * sizeof(double));
        if (!nv) { d->bad = 1; return; }
        d->v = nv;
        d->cap = nc;
    }
    d->v[d->n++] = x;
}

static void vz_flatten_array(const cJSON* arr, VzDblVec* d, int depth) {
    if (depth > 32 || d->bad) { d->bad = 1; return; }
    for (const cJSON* it = arr->child; it; it = it->next) {
        if (cJSON_IsArray(it)) vz_flatten_array(it, d, depth + 1);
        else if (cJSON_IsNumber(it)) vz_dbl_push(d, it->valuedouble);
        else if (cJSON_IsTrue(it)) vz_dbl_push(d, 1.0);
        else if (cJSON_IsFalse(it)) vz_dbl_push(d, 0.0);
        else if (cJSON_IsNull(it)) vz_dbl_push(d, NAN);
        else if (cJSON_IsString(it)) {
            const char* s = it->valuestring ? it->valuestring : "";
            while (*s && isspace((unsigned char)*s)) s++;
            char* endp = NULL;
            double val = strtod(s, &endp);
            if (endp == s) { d->bad = 1; return; }
            while (*endp && isspace((unsigned char)*endp)) endp++;
            if (*endp != 0) { d->bad = 1; return; }
            vz_dbl_push(d, val);
        } else {
            d->bad = 1;
            return;
        }
        if (d->bad) return;
    }
}

static int vz_load_profiles(const char* path, VzProfile** out_p, int* out_n,
                            char* err, int ecap) {
    *out_p = NULL;
    *out_n = 0;
    size_t flen = 0;
    unsigned char* data = vz_read_all(path, &flen);
    if (!data) {
        vz_seterr(err, ecap, "FileNotFoundError",
                  "[Errno 2] No such file or directory: '%s'", path ? path : "");
        return 0;
    }
    cJSON* root = flen > 0 ? cJSON_ParseWithLength((const char*)data, flen) : NULL;
    free(data);
    if (!root) {
        vz_seterr(err, ecap, "JSONDecodeError", "无法解析档案 JSON");
        return 0;
    }
    const cJSON* raw = NULL;
    if (cJSON_IsObject(root)) {
        const cJSON* pj = cJSON_GetObjectItemCaseSensitive(root, "profiles");
        if (pj && cJSON_IsArray(pj)) raw = pj;
    } else if (cJSON_IsArray(root)) {
        raw = root;
    }
    int cap = 0, n = 0;
    VzProfile* list = NULL;
    if (raw) {
        for (const cJSON* p = raw->child; p; p = p->next) {
            if (!cJSON_IsObject(p)) continue;
            const cJSON* emb = cJSON_GetObjectItemCaseSensitive(p, "embedding");
            cJSON* owned = NULL;
            if (!emb || cJSON_IsNull(emb)) {
                emb = NULL;
                const cJSON* s = cJSON_GetObjectItemCaseSensitive(p, "embedding_json");
                if (s && cJSON_IsString(s) && s->valuestring) {
                    owned = cJSON_Parse(s->valuestring);
                    if (owned && cJSON_IsNull(owned)) {
                        cJSON_Delete(owned);
                        owned = NULL;
                    } else if (owned) {
                        emb = owned;
                    }
                }
            }
            if (!emb || !cJSON_IsArray(emb)) {
                if (owned) cJSON_Delete(owned);
                continue;
            }
            VzDblVec dv;
            memset(&dv, 0, sizeof(dv));
            vz_flatten_array(emb, &dv, 0);
            if (owned) cJSON_Delete(owned);
            if (dv.bad || dv.n != VZ_FEAT_DIM) {
                free(dv.v);
                continue;
            }
            int ok = 1;
            for (int k = 0; k < VZ_FEAT_DIM; k++) {
                if (!isfinite(dv.v[k])) { ok = 0; break; }
            }
            if (!ok) {
                free(dv.v);
                continue;
            }
            if (n == cap) {
                int nc = cap ? cap * 2 : 8;
                VzProfile* nl = (VzProfile*)realloc(list, (size_t)nc * sizeof(VzProfile));
                if (!nl) {
                    free(dv.v);
                    cJSON_Delete(root);
                    vz_profiles_free(list, n);
                    vz_seterr(err, ecap, "MemoryError", "加载声纹档案时内存不足");
                    *out_p = NULL;
                    *out_n = 0;
                    return 0;
                }
                list = nl;
                cap = nc;
            }
            VzProfile* pr = &list[n];
            memset(pr, 0, sizeof(*pr));
            pr->id = vz_obj_pystr(p, "id");
            pr->person_id = vz_obj_pystr(p, "person_id");
            pr->name = vz_obj_pystr(p, "name");
            for (int k = 0; k < VZ_FEAT_DIM; k++) pr->emb[k] = dv.v[k];
            vz_l2(pr->emb, VZ_FEAT_DIM);
            free(dv.v);
            if (!pr->id || !pr->person_id || !pr->name) {
                free(pr->id); free(pr->person_id); free(pr->name);
                memset(pr, 0, sizeof(*pr));
                continue;
            }
            n++;
        }
    }
    cJSON_Delete(root);
    *out_p = list;
    *out_n = n;
    return 1;
}

/* ---------------- 结果 JSON ---------------- */

static const char* vz_disclaimer(void) {
    return "声纹相似度仅为候选参考，需人工确认；不能作为同一性鉴定结论，也不能作为唯一证据。";
}

static const char* vz_level(double sim) {
    if (sim >= 0.80) return "高相似候选（需人工确认）";
    if (sim >= 0.65) return "需人工复核";
    return "低相似";
}

static char* vz_json_string(cJSON* root) {
    if (!root) return NULL;
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s;
}

static char* vz_error_json(const char* msg) {
    cJSON* root = cJSON_CreateObject();
    if (!root) return vz_strdup("{\"ok\":false,\"error\":\"内存不足\"}");
    cJSON_AddBoolToObject(root, "ok", 0);
    cJSON_AddStringToObject(root, "error", msg ? msg : "");
    char* s = vz_json_string(root);
    if (!s) s = vz_strdup("{\"ok\":false,\"error\":\"内存不足\"}");
    return s;
}

static cJSON* vz_dbl_array(const double* v, int n) {
    cJSON* arr = cJSON_CreateArray();
    if (!arr) return NULL;
    for (int i = 0; i < n; i++)
        cJSON_AddItemToArray(arr, cJSON_CreateNumber(vz_round_nd(v[i], 6)));
    return arr;
}

/* 计算所有窗口的 30 维特征 */
static int vz_compute_window_features(const VzTables* T, const int16_t* x16, size_t xlen,
                                      const VzPair* wins, int nw, double** out_F) {
    *out_F = NULL;
    if (nw <= 0) return 0;
    double* F = (double*)malloc((size_t)nw * VZ_FEAT_DIM * sizeof(double));
    if (!F) return 0;
    for (int i = 0; i < nw; i++) {
        if (!vz_window_feature(T, x16, xlen, wins[i].s, wins[i].e,
                               F + (size_t)i * VZ_FEAT_DIM)) {
            free(F);
            return 0;
        }
    }
    *out_F = F;
    return 1;
}

static int vz_do_enroll(const char* wav_path, char** out_json, char* err, int ecap) {
    *out_json = NULL;
    int16_t* x16 = NULL;
    size_t xlen = 0;
    if (!vz_read_wav_16k(wav_path, &x16, &xlen, err, ecap)) return 0;
    double dur = (double)xlen / (double)VZ_SR;
    VzPair* segs = NULL;
    int nsegs = 0;
    if (vz_vad_segments(x16, xlen, &segs, &nsegs) < 0) {
        free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    if (nsegs <= 0) {
        free(segs); free(x16);
        vz_seterr(err, ecap, "ValueError", "未检测到有效语音（VAD 结果为空）");
        return 0;
    }
    VzPair* wins = NULL;
    int nw = 0;
    if (!vz_windows_from_segments(segs, nsegs, dur, &wins, &nw) || nw <= 0) {
        free(wins); free(segs); free(x16);
        vz_seterr(err, ecap, "ValueError", "未得到可用分析窗口");
        return 0;
    }
    VzTables* T = (VzTables*)malloc(sizeof(VzTables));
    if (!T) {
        free(wins); free(segs); free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    vz_init_tables(T);
    double* F = NULL;
    if (!vz_compute_window_features(T, x16, xlen, wins, nw, &F)) {
        free(T); free(wins); free(segs); free(x16);
        vz_seterr(err, ecap, "ValueError", "特征计算失败（内存不足）");
        return 0;
    }
    double emb[VZ_FEAT_DIM];
    memset(emb, 0, sizeof(emb));
    for (int i = 0; i < nw; i++) {
        const double* fi = F + (size_t)i * VZ_FEAT_DIM;
        for (int d = 0; d < VZ_FEAT_DIM; d++) emb[d] += fi[d];
    }
    for (int d = 0; d < VZ_FEAT_DIM; d++) emb[d] /= (double)nw;
    vz_l2(emb, VZ_FEAT_DIM);
    double voiced = 0.0;
    for (int i = 0; i < nsegs; i++) voiced += segs[i].e - segs[i].s;

    cJSON* root = cJSON_CreateObject();
    if (!root) {
        free(F); free(T); free(wins); free(segs); free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddItemToObject(root, "embedding", vz_dbl_array(emb, VZ_FEAT_DIM));
    cJSON_AddNumberToObject(root, "dim", VZ_FEAT_DIM);
    cJSON_AddNumberToObject(root, "duration", vz_round_nd(dur, 3));
    cJSON_AddNumberToObject(root, "voiced_seconds", vz_round_nd(voiced, 3));
    cJSON_AddNumberToObject(root, "windows", (double)nw);
    cJSON_AddNumberToObject(root, "sample_rate", VZ_SR);
    cJSON_AddStringToObject(root, "disclaimer", vz_disclaimer());
    char* js = vz_json_string(root);
    free(F); free(T); free(wins); free(segs); free(x16);
    if (!js) {
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    *out_json = js;
    return 1;
}

/* 合并后的连续段 */
typedef struct {
    int lab;
    double s, e;
    int ord;
} VzMSeg;

static int vz_cmp_mseg(const void* a, const void* b) {
    const VzMSeg* x = (const VzMSeg*)a;
    const VzMSeg* y = (const VzMSeg*)b;
    if (x->s < y->s) return -1;
    if (x->s > y->s) return 1;
    if (x->e < y->e) return -1;
    if (x->e > y->e) return 1;
    return (x->ord > y->ord) - (x->ord < y->ord);
}

typedef struct {
    double s, e;
    int idx;
} VzWinIdx;

static int vz_cmp_winidx(const void* a, const void* b) {
    const VzWinIdx* x = (const VzWinIdx*)a;
    const VzWinIdx* y = (const VzWinIdx*)b;
    if (x->s < y->s) return -1;
    if (x->s > y->s) return 1;
    if (x->e < y->e) return -1;
    if (x->e > y->e) return 1;
    return (x->idx > y->idx) - (x->idx < y->idx);
}

/* 等价 Python _merge_windows_into_segments */
static int vz_merge_windows(const VzPair* wins, int nw, const int* labels,
                            VzMSeg** out_ms, int* out_n) {
    *out_ms = NULL;
    *out_n = 0;
    int* labs = (int*)malloc((size_t)nw * sizeof(int));
    VzWinIdx* ws = (VzWinIdx*)malloc((size_t)nw * sizeof(VzWinIdx));
    VzMSeg* segs = (VzMSeg*)malloc((size_t)nw * sizeof(VzMSeg));
    if (!labs || !ws || !segs) {
        free(labs); free(ws); free(segs);
        return 0;
    }
    memcpy(labs, labels, (size_t)nw * sizeof(int));
    qsort(labs, (size_t)nw, sizeof(int), vz_cmp_int);
    int nu = 0;
    for (int i = 0; i < nw; i++) {
        if (nu == 0 || labs[i] != labs[nu - 1]) labs[nu++] = labs[i];
    }
    int ns = 0;
    for (int li = 0; li < nu; li++) {
        int lab = labs[li];
        int cnt = 0;
        for (int i = 0; i < nw; i++) {
            if (labels[i] == lab) {
                ws[cnt].s = wins[i].s;
                ws[cnt].e = wins[i].e;
                ws[cnt].idx = i;
                cnt++;
            }
        }
        qsort(ws, (size_t)cnt, sizeof(VzWinIdx), vz_cmp_winidx);
        int have = 0;
        double cs = 0.0, ce = 0.0;
        for (int i = 0; i < cnt; i++) {
            double s = ws[i].s, e = ws[i].e;
            if (!have) { cs = s; ce = e; have = 1; continue; }
            double ne = ce > e ? ce : e;
            if (s <= ce + 0.05 && (ne - cs) <= VZ_MAX_MERGE_SEC + 0.01) {
                ce = ne;
            } else {
                segs[ns].lab = lab;
                segs[ns].s = cs;
                segs[ns].e = ce;
                segs[ns].ord = ns;
                ns++;
                cs = s; ce = e;
            }
        }
        if (have) {
            segs[ns].lab = lab;
            segs[ns].s = cs;
            segs[ns].e = ce;
            segs[ns].ord = ns;
            ns++;
        }
    }
    qsort(segs, (size_t)ns, sizeof(VzMSeg), vz_cmp_mseg);
    free(labs);
    free(ws);
    *out_ms = segs;
    *out_n = ns;
    return 1;
}

typedef struct {
    double first;
    int lab;
} VzOrder;

static int vz_cmp_order(const void* a, const void* b) {
    const VzOrder* x = (const VzOrder*)a;
    const VzOrder* y = (const VzOrder*)b;
    if (x->first < y->first) return -1;
    if (x->first > y->first) return 1;
    return (x->lab > y->lab) - (x->lab < y->lab);
}

static int vz_do_analyze(const char* wav_path, const char* profiles_path,
                         char** out_json, char* err, int ecap) {
    *out_json = NULL;
    int16_t* x16 = NULL;
    size_t xlen = 0;
    if (!vz_read_wav_16k(wav_path, &x16, &xlen, err, ecap)) return 0;
    double dur = (double)xlen / (double)VZ_SR;
    VzProfile* profiles = NULL;
    int nprof = 0;
    if (!vz_load_profiles(profiles_path, &profiles, &nprof, err, ecap)) {
        free(x16);
        return 0;
    }
    VzPair* segs = NULL;
    int nsegs = 0;
    if (vz_vad_segments(x16, xlen, &segs, &nsegs) < 0) {
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    if (nsegs <= 0) {
        free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "未检测到有效语音（VAD 结果为空）");
        return 0;
    }
    VzPair* wins = NULL;
    int nw = 0;
    if (!vz_windows_from_segments(segs, nsegs, dur, &wins, &nw) || nw <= 0) {
        free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "未得到可用分析窗口");
        return 0;
    }
    VzTables* T = (VzTables*)malloc(sizeof(VzTables));
    if (!T) {
        free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    vz_init_tables(T);
    double* F = NULL;
    if (!vz_compute_window_features(T, x16, xlen, wins, nw, &F)) {
        free(T); free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "特征计算失败（内存不足）");
        return 0;
    }
    int* labels = (int*)malloc((size_t)nw * sizeof(int));
    if (!labels || !vz_cluster_windows(F, nw, labels)) {
        free(labels); free(F); free(T); free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "聚类失败（内存不足）");
        return 0;
    }
    /* 按簇首次出现时间排序，稳定编号 S1..Sn */
    VzOrder* order = (VzOrder*)malloc((size_t)nw * sizeof(VzOrder));
    if (!order) {
        free(labels); free(F); free(T); free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    int nord = 0;
    for (int i = 0; i < nw; i++) {
        int lab = labels[i];
        int seen = 0;
        for (int k = 0; k < nord; k++) if (order[k].lab == lab) { seen = 1; break; }
        if (seen) continue;
        double first = wins[i].s;
        for (int j = i + 1; j < nw; j++) {
            if (labels[j] == lab && wins[j].s < first) first = wins[j].s;
        }
        order[nord].first = first;
        order[nord].lab = lab;
        nord++;
    }
    qsort(order, (size_t)nord, sizeof(VzOrder), vz_cmp_order);

    VzMSeg* msegs = NULL;
    int nms = 0;
    if (!vz_merge_windows(wins, nw, labels, &msegs, &nms)) {
        free(order); free(labels); free(F); free(T); free(wins); free(segs);
        vz_profiles_free(profiles, nprof);
        free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }

    cJSON* root = cJSON_CreateObject();
    cJSON* speakers = cJSON_CreateArray();
    cJSON* matches = cJSON_CreateArray();
    if (!root || !speakers || !matches) {
        if (root) cJSON_Delete(root);
        if (speakers) cJSON_Delete(speakers);
        if (matches) cJSON_Delete(matches);
        free(msegs); free(order); free(labels); free(F); free(T);
        free(wins); free(segs); vz_profiles_free(profiles, nprof); free(x16);
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddNumberToObject(root, "duration", vz_round_nd(dur, 3));
    cJSON_AddNumberToObject(root, "sample_rate", VZ_SR);
    cJSON_AddNumberToObject(root, "profiles", (double)nprof);

    for (int si = 0; si < nord; si++) {
        int lab = order[si].lab;
        char spname[32];
        snprintf(spname, sizeof(spname), "S%d", si + 1);
        double mean[VZ_FEAT_DIM];
        memset(mean, 0, sizeof(mean));
        int mcnt = 0;
        for (int i = 0; i < nw; i++) {
            if (labels[i] != lab) continue;
            const double* fi = F + (size_t)i * VZ_FEAT_DIM;
            for (int d = 0; d < VZ_FEAT_DIM; d++) mean[d] += fi[d];
            mcnt++;
        }
        if (mcnt > 0) for (int d = 0; d < VZ_FEAT_DIM; d++) mean[d] /= (double)mcnt;
        double cent[VZ_FEAT_DIM];
        memcpy(cent, mean, sizeof(cent));
        vz_l2(cent, VZ_FEAT_DIM);

        cJSON* spobj = cJSON_CreateObject();
        if (!spobj) continue;
        cJSON_AddStringToObject(spobj, "speaker", spname);
        cJSON_AddItemToObject(spobj, "centroid", vz_dbl_array(cent, VZ_FEAT_DIM));
        cJSON_AddNumberToObject(spobj, "windows", (double)mcnt);
        cJSON* segarr = cJSON_CreateArray();
        for (int k = 0; k < nms; k++) {
            if (msegs[k].lab != lab) continue;
            cJSON* so = cJSON_CreateObject();
            if (!so) continue;
            cJSON_AddNumberToObject(so, "start", vz_round_nd(msegs[k].s, 3));
            cJSON_AddNumberToObject(so, "end", vz_round_nd(msegs[k].e, 3));
            char* b64 = vz_wav_b64(x16, xlen, msegs[k].s, msegs[k].e);
            cJSON_AddStringToObject(so, "wav", b64 ? b64 : "");
            free(b64);
            cJSON_AddItemToArray(segarr, so);
        }
        cJSON_AddItemToObject(spobj, "segments", segarr);
        cJSON_AddItemToArray(speakers, spobj);

        if (nprof > 0) {
            int best = -1;
            double bestSim = 0.0;
            for (int p = 0; p < nprof; p++) {
                double sim = 0.0;
                for (int d = 0; d < VZ_FEAT_DIM; d++) sim += cent[d] * profiles[p].emb[d];
                if (best < 0 || sim > bestSim) {
                    best = p;
                    bestSim = sim;
                }
            }
            if (best >= 0) {
                cJSON* m = cJSON_CreateObject();
                if (m) {
                    cJSON_AddStringToObject(m, "speaker", spname);
                    cJSON_AddStringToObject(m, "profile_id", profiles[best].id ? profiles[best].id : "");
                    cJSON_AddStringToObject(m, "person_id", profiles[best].person_id ? profiles[best].person_id : "");
                    cJSON_AddStringToObject(m, "name", profiles[best].name ? profiles[best].name : "");
                    cJSON_AddNumberToObject(m, "similarity", vz_round_nd(bestSim, 6));
                    cJSON_AddStringToObject(m, "level", vz_level(bestSim));
                    cJSON_AddItemToArray(matches, m);
                }
            }
        }
    }
    cJSON_AddItemToObject(root, "speakers", speakers);
    cJSON_AddItemToObject(root, "matches", matches);
    cJSON_AddStringToObject(root, "disclaimer", vz_disclaimer());
    char* js = vz_json_string(root);
    free(msegs); free(order); free(labels); free(F); free(T);
    free(wins); free(segs);
    vz_profiles_free(profiles, nprof);
    free(x16);
    if (!js) {
        vz_seterr(err, ecap, "ValueError", "内存不足");
        return 0;
    }
    *out_json = js;
    return 1;
}

/* ---------------- 入口 ---------------- */

char* XzVoiceRunJson(const char* mode, const char* wav_path, const char* profiles_path) {
    char err[1024];
    err[0] = 0;
    if (!mode || !wav_path) return vz_error_json("ValueError: 用法不正确");
    char mlow[32];
    size_t ml = strlen(mode);
    if (ml >= sizeof(mlow)) ml = sizeof(mlow) - 1;
    for (size_t i = 0; i < ml; i++) mlow[i] = (char)tolower((unsigned char)mode[i]);
    mlow[ml] = 0;
    char* out = NULL;
    if (strcmp(mlow, "enroll") == 0) {
        if (!vz_do_enroll(wav_path, &out, err, (int)sizeof(err)))
            return vz_error_json(err[0] ? err : "ValueError: 声纹注册失败");
        return out;
    }
    if (strcmp(mlow, "analyze") == 0) {
        if (!profiles_path || !profiles_path[0]) {
            return vz_error_json("analyze 需要 profiles_json 文件参数");
        }
        if (!vz_do_analyze(wav_path, profiles_path, &out, err, (int)sizeof(err)))
            return vz_error_json(err[0] ? err : "ValueError: 声纹分析失败");
        return out;
    }
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "未知模式：%s", mode);
        return vz_error_json(msg);
    }
}
