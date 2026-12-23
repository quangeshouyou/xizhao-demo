/* 犀照·鸿蒙取证插件原生实现：公共基础设施实现 */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#if !defined(XIZHAO_OHOS) && defined(_WIN32)
#include <windows.h>
#endif

/* ------------------------------------------------------------------ */
/* 基础字符串/缓冲                                                     */
/* ------------------------------------------------------------------ */
char* XzFxStrDup(const char* s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

void XzFxBufInit(XzFxBuf* b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

void XzFxBufFree(XzFxBuf* b) {
    free(b->data);
    b->data = NULL;
    b->len = b->cap = 0;
}

static int buf_reserve(XzFxBuf* b, size_t need) {
    if (b->oom) return 0;
    if (need <= b->cap) return 1;
    size_t ncap = b->cap ? b->cap : 64;
    while (ncap < need) {
        if (ncap > (size_t)-1 / 2) { b->oom = 1; return 0; }
        ncap *= 2;
    }
    char* nd = (char*)realloc(b->data, ncap);
    if (!nd) { b->oom = 1; return 0; }
    b->data = nd;
    b->cap = ncap;
    return 1;
}

void XzFxBufAppend(XzFxBuf* b, const void* p, size_t n) {
    if (!n) return;
    if (!buf_reserve(b, b->len + n)) return;
    memcpy(b->data + b->len, p, n);
    b->len += n;
}

void XzFxBufAppendc(XzFxBuf* b, char ch) {
    if (!buf_reserve(b, b->len + 1)) return;
    b->data[b->len++] = ch;
}

void XzFxBufAppendStr(XzFxBuf* b, const char* s) {
    if (!s) return;
    XzFxBufAppend(b, s, strlen(s));
}

void XzFxBufAppendCp(XzFxBuf* b, uint32_t cp) {
    if (cp == 0) cp = 0xFFFD;
    if (cp < 0x80) {
        XzFxBufAppendc(b, (char)cp);
    } else if (cp < 0x800) {
        char t[2];
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        XzFxBufAppend(b, t, 2);
    } else if (cp < 0x10000) {
        char t[3];
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        XzFxBufAppend(b, t, 3);
    } else {
        char t[4];
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        XzFxBufAppend(b, t, 4);
    }
}

char* XzFxBufTake(XzFxBuf* b) {
    if (!b->data) return XzFxStrDup("");
    if (!buf_reserve(b, b->len + 1)) return NULL;
    b->data[b->len] = 0;
    char* p = b->data;
    b->data = NULL;
    b->len = b->cap = 0;
    return p;
}

/* UTF-8 替换式解码（与 Python decode("utf-8","replace") 近似） */
void xzfx_utf8_dec_append(XzFxBuf* b, const unsigned char* p, size_t n) {
    size_t i = 0;
    while (i < n) {
        unsigned c = p[i];
        if (c < 0x80) {
            if (c == 0) XzFxBufAppendCp(b, 0xFFFD);
            else XzFxBufAppendc(b, (char)c);
            i++;
            continue;
        }
        int need = 0;
        uint32_t cp = 0, minv = 0;
        if (c >= 0xC2 && c <= 0xDF) { need = 1; cp = c & 0x1F; minv = 0x80; }
        else if (c >= 0xE0 && c <= 0xEF) { need = 2; cp = c & 0x0F; minv = 0x800; }
        else if (c >= 0xF0 && c <= 0xF4) { need = 3; cp = c & 0x07; minv = 0x10000; }
        else { XzFxBufAppendCp(b, 0xFFFD); i++; continue; }
        size_t j = i + 1;
        int ok = 1;
        for (int k = 0; k < need; k++) {
            if (j >= n) { ok = 0; break; }
            unsigned d = p[j];
            if ((d & 0xC0) != 0x80) { ok = 0; break; }
            if (k == 0) {
                if (c == 0xE0 && d < 0xA0) { ok = 0; break; }
                if (c == 0xED && d >= 0xA0) { ok = 0; break; }
                if (c == 0xF0 && d < 0x90) { ok = 0; break; }
                if (c == 0xF4 && d >= 0x90) { ok = 0; break; }
            }
            cp = (cp << 6) | (d & 0x3F);
            j++;
        }
        if (ok && cp >= minv && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF)) {
            XzFxBufAppendCp(b, cp);
            i = j;
        } else {
            /* 最大合法子部分替换 */
            size_t consume = 1;
            if (i + 1 < n) {
                unsigned d = p[i + 1];
                int v2 = (d & 0xC0) == 0x80;
                if (c == 0xE0 && d < 0xA0) v2 = 0;
                if (c == 0xED && d >= 0xA0) v2 = 0;
                if (c == 0xF0 && d < 0x90) v2 = 0;
                if (c == 0xF4 && d >= 0x90) v2 = 0;
                if (v2) {
                    consume = 2;
                    if (need >= 2 && i + 2 < n && (p[i + 2] & 0xC0) == 0x80) consume = 3;
                }
            }
            XzFxBufAppendCp(b, 0xFFFD);
            i += consume;
        }
    }
}

char* XzFxUtf8DecodeReplace(const unsigned char* p, size_t n, size_t* outlen) {
    XzFxBuf b;
    XzFxBufInit(&b);
    if (p && n) xzfx_utf8_dec_append(&b, p, n);
    if (outlen) *outlen = b.len;
    return XzFxBufTake(&b);
}

char* XzFxUtf16leDecodeReplace(const unsigned char* p, size_t n, size_t* outlen) {
    XzFxBuf b;
    XzFxBufInit(&b);
    size_t i = 0;
    while (i + 1 < n) {
        uint32_t u = (uint32_t)p[i] | ((uint32_t)p[i + 1] << 8);
        i += 2;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < n) {
                uint32_t v = (uint32_t)p[i] | ((uint32_t)p[i + 1] << 8);
                if (v >= 0xDC00 && v <= 0xDFFF) {
                    i += 2;
                    uint32_t cp = 0x10000 + ((u - 0xD800) << 10) + (v - 0xDC00);
                    XzFxBufAppendCp(&b, cp);
                    continue;
                }
            }
            XzFxBufAppendCp(&b, 0xFFFD);
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            XzFxBufAppendCp(&b, 0xFFFD);
        } else {
            XzFxBufAppendCp(&b, u);
        }
    }
    if (i < n) XzFxBufAppendCp(&b, 0xFFFD);
    if (outlen) *outlen = b.len;
    return XzFxBufTake(&b);
}

char* XzFxLatin1Decode(const unsigned char* p, size_t n) {
    XzFxBuf b;
    XzFxBufInit(&b);
    for (size_t i = 0; i < n; i++) XzFxBufAppendCp(&b, p[i]);
    return XzFxBufTake(&b);
}

/* 取 UTF-8 解码后的前 max_cp 个码点的字节长度 */
size_t XzFxUtf8PrefixBytes(const char* s, size_t max_cp) {
    if (!s) return 0;
    size_t i = 0, cp = 0;
    size_t n = strlen(s);
    while (i < n && cp < max_cp) {
        unsigned c = (unsigned char)s[i];
        int adv = 1;
        if (c < 0x80) adv = 1;
        else if ((c & 0xE0) == 0xC0) adv = 2;
        else if ((c & 0xF0) == 0xE0) adv = 3;
        else if ((c & 0xF8) == 0xF0) adv = 4;
        if (i + (size_t)adv > n) adv = 1;
        i += (size_t)adv;
        cp++;
    }
    return i;
}

size_t XzFxUtf8Count(const char* s) {
    if (!s) return 0;
    size_t i = 0, cp = 0, n = strlen(s);
    while (i < n) {
        unsigned c = (unsigned char)s[i];
        int adv = 1;
        if ((c & 0xE0) == 0xC0) adv = 2;
        else if ((c & 0xF0) == 0xE0) adv = 3;
        else if ((c & 0xF8) == 0xF0) adv = 4;
        if (i + (size_t)adv > n) adv = 1;
        i += (size_t)adv;
        cp++;
    }
    return cp;
}

static int utf8_next_cp(const char* s, size_t n, size_t i, uint32_t* cp) {
    unsigned c = (unsigned char)s[i];
    if (c < 0x80) { *cp = c; return 1; }
    if ((c & 0xE0) == 0xC0 && i + 1 < n && ((unsigned char)s[i+1] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x1F) << 6) | ((unsigned char)s[i+1] & 0x3F);
        return 2;
    }
    if ((c & 0xF0) == 0xE0 && i + 2 < n && ((unsigned char)s[i+1] & 0xC0) == 0x80 &&
        ((unsigned char)s[i+2] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x0F) << 12) | (((unsigned char)s[i+1] & 0x3F) << 6) |
              ((unsigned char)s[i+2] & 0x3F);
        return 3;
    }
    if ((c & 0xF8) == 0xF0 && i + 3 < n && ((unsigned char)s[i+1] & 0xC0) == 0x80 &&
        ((unsigned char)s[i+2] & 0xC0) == 0x80 && ((unsigned char)s[i+3] & 0xC0) == 0x80) {
        *cp = ((uint32_t)(c & 0x07) << 18) | (((unsigned char)s[i+1] & 0x3F) << 12) |
              (((unsigned char)s[i+2] & 0x3F) << 6) | ((unsigned char)s[i+3] & 0x3F);
        return 4;
    }
    *cp = 0xFFFD;
    return 1;
}

int XzFxIsSpaceCp(uint32_t cp) {
    if (cp == 0x20 || (cp >= 0x09 && cp <= 0x0D) || (cp >= 0x1C && cp <= 0x1F)) return 1;
    if (cp == 0x85 || cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A)) return 1;
    if (cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F || cp == 0x3000) return 1;
    return 0;
}

char* XzFxStripDupN(const char* s, size_t n) {
    if (!s) return XzFxStrDup("");
    size_t start = 0, end = n;
    /* 前导空白 */
    while (start < end) {
        uint32_t cp;
        int adv = utf8_next_cp(s, n, start, &cp);
        if (!XzFxIsSpaceCp(cp)) break;
        start += (size_t)adv;
    }
    /* 尾部空白：逐个回退码点起点 */
    while (end > start) {
        size_t j = end - 1;
        while (j > start && (((unsigned char)s[j] & 0xC0) == 0x80)) j--;
        uint32_t cp;
        int adv = utf8_next_cp(s, n, j, &cp);
        if (j + (size_t)adv != end) break;
        if (!XzFxIsSpaceCp(cp)) break;
        end = j;
    }
    size_t len = end - start;
    char* r = (char*)malloc(len + 1);
    if (!r) return NULL;
    memcpy(r, s + start, len);
    r[len] = 0;
    return r;
}

char* XzFxStripDup(const char* s) {
    return XzFxStripDupN(s ? s : "", s ? strlen(s) : 0);
}

char* XzFxAsciiLowerDup(const char* s, size_t n) {
    char* r = (char*)malloc(n + 1);
    if (!r) return NULL;
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        r[i] = c;
    }
    r[n] = 0;
    return r;
}

void XzFxAsciiLowerInplace(char* s) {
    if (!s) return;
    for (; *s; s++) {
        if (*s >= 'A' && *s <= 'Z') *s = (char)(*s - 'A' + 'a');
    }
}

int XzFxIsAllDigitsAscii(const char* s) {
    if (!s || !s[0]) return 0;
    for (const char* p = s; *p; p++)
        if (*p < '0' || *p > '9') return 0;
    return 1;
}

double XzFxRound3(double v) {
    char b[64];
    snprintf(b, sizeof(b), "%.3f", v);
    return strtod(b, NULL);
}

char* XzFxPyFloatRepr(double r) {
    char buf[96];
    if (isnan(r)) return XzFxStrDup("nan");
    if (isinf(r)) return XzFxStrDup(r < 0 ? "-inf" : "inf");
    if (r == 0.0) {
        snprintf(buf, sizeof(buf), "%.1f", r);
        return XzFxStrDup(buf);
    }
    double a = fabs(r);
    int exp10 = (int)floor(log10(a));
    if (exp10 >= -4 && exp10 < 16) {
        for (int p = 1; p <= 17; p++) {
            int dec = p - 1 - exp10;
            if (dec < 0) dec = 0;
            if (dec > 24) dec = 24;
            snprintf(buf, sizeof(buf), "%.*f", dec, r);
            if (strtod(buf, NULL) == r) {
                if (!strchr(buf, '.')) {
                    size_t l = strlen(buf);
                    if (l + 2 < sizeof(buf)) { buf[l] = '.'; buf[l + 1] = '0'; buf[l + 2] = 0; }
                }
                return XzFxStrDup(buf);
            }
        }
    } else {
        for (int p = 0; p <= 16; p++) {
            snprintf(buf, sizeof(buf), "%.*e", p, r);
            if (strtod(buf, NULL) == r) {
                /* 与 Python 一致：去掉指数前导零？Python 保留两位以上，C 也至少两位 */
                return XzFxStrDup(buf);
            }
        }
    }
    snprintf(buf, sizeof(buf), "%.17g", r);
    if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E')) {
        size_t l = strlen(buf);
        if (l + 2 < sizeof(buf)) { buf[l] = '.'; buf[l + 1] = '0'; buf[l + 2] = 0; }
    }
    return XzFxStrDup(buf);
}

/* ------------------------------------------------------------------ */
/* 时间                                                                */
/* ------------------------------------------------------------------ */
uint64_t XzFxNowMs(void) {
#if defined(XIZHAO_OHOS) || !defined(_WIN32)
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
#else
    return (uint64_t)GetTickCount64();
#endif
}

double XzFxDoubleNow(void) {
    return (double)XzFxNowMs() / 1000.0;
}

static int fx_gmtime(int64_t secs, struct tm* out) {
#if defined(XIZHAO_OHOS) || !defined(_WIN32)
    time_t t = (time_t)secs;
    struct tm* r = gmtime_r(&t, out);
    return r != NULL;
#else
    if (secs < -11644473600LL || secs > 253402300799LL) return 0;
    time_t t = (time_t)secs;
    return gmtime_s(out, &t) == 0;
#endif
}

int XzFxFmtIsoFromUs(int64_t total_us, int ms_mode, int ms_override, char* out, int cap) {
    if (!out || cap < 25) return 0;
    int64_t secs = total_us / 1000000LL;
    int64_t rem = total_us % 1000000LL;
    if (rem < 0) { rem += 1000000LL; secs -= 1; }
    struct tm tmv;
    if (!fx_gmtime(secs, &tmv)) { out[0] = 0; return 0; }
    int year = tmv.tm_year + 1900;
    if (year < 1 || year > 9999) { out[0] = 0; return 0; }
    if (ms_mode == 0) {
        snprintf(out, (size_t)cap, "%04d-%02d-%02dT%02d:%02d:%02dZ",
                 year, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    } else {
        int ms = ms_mode == 1 ? (int)(rem / 1000) : ms_override;
        if (ms < 0) ms = 0;
        snprintf(out, (size_t)cap, "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                 year, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec, ms);
    }
    return 1;
}

void XzFxPcapIsoTs(double sec, double frac, char* out, int cap) {
    if (!out || cap < 25) return;
    out[0] = 0;
    double total = (sec + frac) * 1000000.0;
    if (!isfinite(total) || total < (double)INT64_MIN || total > (double)INT64_MAX) return;
    int64_t us = (int64_t)llrint(total);
    int ms = (int)(frac * 1000.0);
    XzFxFmtIsoFromUs(us, 2, ms, out, cap);
}

void XzFxFiletimeToIso(uint64_t ft, char* out, int cap) {
    if (!out || cap < 25) return;
    out[0] = 0;
    if (ft == 0) return;
    double secs = (double)ft / 10000000.0 - 11644473600.0;
    if (secs < -11644473600.0 || secs > 4102444800.0) return;
    double total = secs * 1000000.0;
    if (!isfinite(total) || total < (double)INT64_MIN || total > (double)INT64_MAX) return;
    int64_t us = (int64_t)llrint(total);
    XzFxFmtIsoFromUs(us, 1, 0, out, cap);
}

/* ------------------------------------------------------------------ */
/* 文件                                                                */
/* ------------------------------------------------------------------ */
unsigned char* XzFxReadFileAll(const char* path, size_t* outlen, size_t maxlen, int* too_large) {
    if (outlen) *outlen = 0;
    if (too_large) *too_large = 0;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    if ((size_t)sz > maxlen) {
        if (too_large) *too_large = 1;
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    size_t n = (size_t)sz;
    unsigned char* buf = (unsigned char*)malloc(n + 1);
    if (!buf) { fclose(f); return NULL; }
    size_t got = 0;
    while (got < n) {
        size_t r = fread(buf + got, 1, n - got, f);
        if (r == 0) break;
        got += r;
    }
    fclose(f);
    if (got != n) { free(buf); return NULL; }
    buf[n] = 0;
    if (outlen) *outlen = n;
    return buf;
}

int XzFxPathIsDir(const char* path) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
    return (st.st_mode & S_IFMT) == S_IFDIR;
}

/* ------------------------------------------------------------------ */
/* SHA-256                                                             */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    unsigned char buf[64];
    size_t buflen;
} XzSha256;

static uint32_t rotr32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(XzSha256* s, const unsigned char* p) {
    static const uint32_t K[64] = {
        0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
        0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
        0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
        0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
        0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
        0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
        0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
        0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
    };
    uint32_t w[64];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)p[i*4] << 24) | ((uint32_t)p[i*4+1] << 16) |
               ((uint32_t)p[i*4+2] << 8) | (uint32_t)p[i*4+3];
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i-15],7) ^ rotr32(w[i-15],18) ^ (w[i-15] >> 3);
        uint32_t s1 = rotr32(w[i-2],17) ^ rotr32(w[i-2],19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    uint32_t a=s->h[0],b=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e,6) ^ rotr32(e,11) ^ rotr32(e,25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + K[i] + w[i];
        uint32_t S0 = rotr32(a,2) ^ rotr32(a,13) ^ rotr32(a,22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h=g; g=f; f=e; e=d+t1; d=c; c=b; b=a; a=t1+t2;
    }
    s->h[0]+=a; s->h[1]+=b; s->h[2]+=c; s->h[3]+=d;
    s->h[4]+=e; s->h[5]+=f; s->h[6]+=g; s->h[7]+=h;
}

void XzFxSha256(const unsigned char* data, size_t len, char hex[65]) {
    XzSha256 s;
    s.h[0]=0x6a09e667u; s.h[1]=0xbb67ae85u; s.h[2]=0x3c6ef372u; s.h[3]=0xa54ff53au;
    s.h[4]=0x510e527fu; s.h[5]=0x9b05688cu; s.h[6]=0x1f83d9abu; s.h[7]=0x5be0cd19u;
    s.bits = (uint64_t)len * 8ULL;
    s.buflen = 0;
    size_t off = 0;
    while (off + 64 <= len) { sha256_block(&s, data + off); off += 64; }
    if (off < len) {
        size_t rem = len - off;
        memcpy(s.buf, data + off, rem);
        s.buflen = rem;
    }
    s.buf[s.buflen++] = 0x80;
    if (s.buflen > 56) {
        memset(s.buf + s.buflen, 0, 64 - s.buflen);
        sha256_block(&s, s.buf);
        s.buflen = 0;
    }
    memset(s.buf + s.buflen, 0, 56 - s.buflen);
    for (int i = 0; i < 8; i++)
        s.buf[56 + i] = (unsigned char)(s.bits >> (56 - 8 * i));
    sha256_block(&s, s.buf);
    static const char* hx = "0123456789abcdef";
    for (int i = 0; i < 8; i++) {
        for (int j = 0; j < 4; j++) {
            unsigned char b = (unsigned char)(s.h[i] >> (24 - 8 * j));
            hex[(i * 4 + j) * 2] = hx[b >> 4];
            hex[(i * 4 + j) * 2 + 1] = hx[b & 15];
        }
    }
    hex[64] = 0;
}

/* ------------------------------------------------------------------ */
/* CRC32（IEEE）                                                       */
/* ------------------------------------------------------------------ */
uint32_t XzFxCrc32(uint32_t crc, const unsigned char* data, size_t len) {
    static uint32_t table[256];
    static int inited = 0;
    if (!inited) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        inited = 1;
    }
    crc = crc ^ 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ */
/* Ctx：NDJSON 输出                                                    */
/* ------------------------------------------------------------------ */
static uint64_t id_hash(const char* s) {
    uint64_t h = 1469598103934665603ULL;
    for (; *s; s++) {
        h ^= (unsigned char)*s;
        h *= 1099511628211ULL;
    }
    return h;
}

static int idset_contains(XzFxCtx* c, const char* s) {
    if (!c->id_slots || c->id_cap <= 0) return 0;
    uint64_t h = id_hash(s);
    int mask = c->id_cap - 1;
    int pos = (int)(h & (uint64_t)mask);
    while (1) {
        char* slot = c->id_slots[pos];
        if (!slot) return 0;
        if (strcmp(slot, s) == 0) return 1;
        pos = (pos + 1) & mask;
    }
}

static int idset_add(XzFxCtx* c, const char* s) {
    if (c->id_count + 1 > (c->id_cap * 7) / 10) {
        int ncap = c->id_cap ? c->id_cap * 2 : 1024;
        char** ns = (char**)calloc((size_t)ncap, sizeof(char*));
        if (!ns) return 0;
        int mask = ncap - 1;
        for (int i = 0; i < c->id_cap; i++) {
            char* slot = c->id_slots ? c->id_slots[i] : NULL;
            if (!slot) continue;
            int pos = (int)(id_hash(slot) & (uint64_t)mask);
            while (ns[pos]) pos = (pos + 1) & mask;
            ns[pos] = slot;
        }
        free(c->id_slots);
        c->id_slots = ns;
        c->id_cap = ncap;
    }
    int mask = c->id_cap - 1;
    int pos = (int)(id_hash(s) & (uint64_t)mask);
    while (c->id_slots[pos]) {
        if (strcmp(c->id_slots[pos], s) == 0) return 1;
        pos = (pos + 1) & mask;
    }
    char* cp = XzFxStrDup(s);
    if (!cp) return 0;
    c->id_slots[pos] = cp;
    c->id_count++;
    return 1;
}

static void ctx_write_line(XzFxCtx* c, cJSON* obj) {
    if (!obj) return;
    char* s = cJSON_PrintUnformatted(obj);
    if (s) {
        if (c->out) {
            fputs(s, c->out);
            fputc('\n', c->out);
        }
        free(s);
    } else {
        c->write_error = 1;
    }
    cJSON_Delete(obj);
}

int XzFxCtxOpen(XzFxCtx* c, const char* plugin_id, const char* plugin_version,
                const char* job_id, const char* case_id, const char* source_file,
                const char* source_sha256, const char* input_sha256,
                int max_entities, const char* out_path, int timeout_ms) {
    memset(c, 0, sizeof(*c));
    snprintf(c->client_id, sizeof(c->client_id), "%s", plugin_id ? plugin_id : "");
    c->case_id = XzFxStrDup(case_id ? case_id : "");
    c->source_file = XzFxStrDup(source_file ? source_file : "");
    c->source_sha256 = XzFxStrDup(source_sha256 ? source_sha256 : "");
    c->job_id = XzFxStrDup(job_id ? job_id : "");
    c->input_sha256 = XzFxStrDup(input_sha256 ? input_sha256 : "");
    c->out_path = XzFxStrDup(out_path ? out_path : "");
    /* plugin_version 仅由各插件内部固定使用，不影响 Ctx */
    if (job_id == NULL) { /* 未使用，避免误解 */ }
    (void)plugin_version;
    if (max_entities <= 0) max_entities = 100000;
    c->max_entities = max_entities;
    c->id_cap = 1024;
    c->id_slots = (char**)calloc((size_t)c->id_cap, sizeof(char*));
    c->out = fopen(out_path, "wb");
    if (!c->out || !c->id_slots) {
        if (c->out) { fclose(c->out); c->out = NULL; }
        XzFxCtxClose(c);
        return 0;
    }
    if (timeout_ms > 0) {
        c->has_deadline = 1;
        c->deadline_ms = XzFxNowMs() + (uint64_t)timeout_ms;
    }
    return 1;
}

void XzFxCtxClose(XzFxCtx* c) {
    if (!c) return;
    if (c->out) { fclose(c->out); c->out = NULL; }
    free(c->case_id); free(c->source_file); free(c->source_sha256);
    free(c->job_id); free(c->input_sha256);
    free(c->out_path);
    for (int i = 0; i < c->count_n; i++) free(c->count_types[i]);
    free(c->count_types); free(c->count_vals);
    for (int i = 0; i < c->notes_n; i++) free(c->notes[i]);
    free(c->notes);
    if (c->id_slots) {
        for (int i = 0; i < c->id_cap; i++) free(c->id_slots[i]);
        free(c->id_slots);
    }
    memset(c, 0, sizeof(*c));
}

void XzFxMeta(XzFxCtx* c, const char* fmt, cJSON* extra) {
    cJSON* o = cJSON_CreateObject();
    if (!o) { if (extra) cJSON_Delete(extra); return; }
    cJSON_AddStringToObject(o, "record", "meta");
    cJSON_AddStringToObject(o, "plugin_id", c->client_id);
    /* 插件版本由各插件固定为 1.0.0（与 manifest/脚本一致） */
    cJSON_AddStringToObject(o, "plugin_version", "1.0.0");
    cJSON_AddStringToObject(o, "job_id", c->job_id);
    cJSON_AddStringToObject(o, "input_sha256", c->input_sha256);
    cJSON_AddStringToObject(o, "source_file", c->source_file);
    cJSON_AddStringToObject(o, "format", fmt ? fmt : "");
    if (extra && cJSON_IsObject(extra)) {
        for (cJSON* ch = extra->child; ch; ch = ch->next) {
            cJSON* dup = cJSON_Duplicate(ch, 1);
            if (dup) cJSON_AddItemToObject(o, ch->string, dup);
        }
        cJSON_Delete(extra);
    } else if (extra) {
        cJSON_Delete(extra);
    }
    ctx_write_line(c, o);
}

void XzFxFail(XzFxCtx* c, const char* code, const char* message) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "record", "error");
    cJSON_AddStringToObject(o, "plugin_id", c->client_id);
    cJSON_AddStringToObject(o, "plugin_version", "1.0.0");
    cJSON_AddStringToObject(o, "code", code ? code : "E_INTERNAL");
    cJSON_AddStringToObject(o, "message", message ? message : "");
    ctx_write_line(c, o);
}

void XzFxNote(XzFxCtx* c, const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    buf[sizeof(buf) - 1] = 0;
    if (c->notes_n >= c->notes_cap) {
        int ncap = c->notes_cap ? c->notes_cap * 2 : 16;
        char** nn = (char**)realloc(c->notes, (size_t)ncap * sizeof(char*));
        if (!nn) return;
        c->notes = nn;
        c->notes_cap = ncap;
    }
    char* cp = XzFxStrDup(buf);
    if (!cp) return;
    c->notes[c->notes_n++] = cp;
}

int XzFxCheckDeadline(XzFxCtx* c) {
    if (!c->has_deadline) return 0;
    if (XzFxNowMs() > c->deadline_ms) {
        c->timed_out = 1;
        return 1;
    }
    return 0;
}

static void ctx_count_inc(XzFxCtx* c, const char* etype) {
    for (int i = 0; i < c->count_n; i++) {
        if (strcmp(c->count_types[i], etype) == 0) {
            c->count_vals[i]++;
            return;
        }
    }
    if (c->count_n >= c->count_cap) {
        int ncap = c->count_cap ? c->count_cap * 2 : 16;
        char** nt = (char**)realloc(c->count_types, (size_t)ncap * sizeof(char*));
        if (!nt) return;
        c->count_types = nt;
        int* nv = (int*)realloc(c->count_vals, (size_t)ncap * sizeof(int));
        if (!nv) return;
        c->count_vals = nv;
        c->count_cap = ncap;
    }
    char* cp = XzFxStrDup(etype);
    if (!cp) return;
    c->count_types[c->count_n] = cp;
    c->count_vals[c->count_n] = 1;
    c->count_n++;
}

int XzFxEntity(XzFxCtx* c, const char* etype, const char* eid,
               cJSON* attrs, const char* locator, const char* method,
               double confidence, const char* basis,
               const char* observed_at, const char* time_raw,
               char* id_out, int id_cap) {
    if (id_out && id_cap > 0) id_out[0] = 0;
    if (c->entity_count >= c->max_entities) {
        c->partial = 1;
        c->truncated = 1;
        if (attrs) cJSON_Delete(attrs);
        return 0;
    }
    const char* base = eid ? eid : "";
    char* final_id = NULL;
    if (!idset_contains(c, base)) {
        final_id = XzFxStrDup(base);
        if (!final_id || !idset_add(c, final_id)) { free(final_id); if (attrs) cJSON_Delete(attrs); return 0; }
    } else {
        int i = 2;
        for (;;) {
            size_t bl = strlen(base);
            char* cand = (char*)malloc(bl + 32);
            if (!cand) { if (attrs) cJSON_Delete(attrs); return 0; }
            snprintf(cand, bl + 32, "%s-%d", base, i);
            if (!idset_contains(c, cand)) {
                idset_add(c, cand);
                final_id = cand;
                break;
            }
            free(cand);
            i++;
        }
    }
    if (!final_id) { if (attrs) cJSON_Delete(attrs); return 0; }
    cJSON* o = cJSON_CreateObject();
    if (!o) { free(final_id); if (attrs) cJSON_Delete(attrs); return 0; }
    if (!attrs || !cJSON_IsObject(attrs)) {
        if (attrs) cJSON_Delete(attrs);
        attrs = cJSON_CreateObject();
    }
    cJSON_AddStringToObject(o, "record", "entity");
    cJSON_AddStringToObject(o, "id", final_id);
    cJSON_AddStringToObject(o, "type", etype ? etype : "");
    cJSON_AddStringToObject(o, "case_id", c->case_id);
    cJSON_AddStringToObject(o, "source_file", c->source_file);
    cJSON_AddStringToObject(o, "source_sha256", c->source_sha256);
    cJSON_AddNumberToObject(o, "confidence", XzFxRound3(confidence));
    cJSON_AddStringToObject(o, "confidence_basis", basis ? basis : "");
    cJSON_AddStringToObject(o, "observed_at", observed_at ? observed_at : "");
    cJSON_AddStringToObject(o, "time_raw", time_raw ? time_raw : "");
    cJSON_AddItemToObject(o, "attrs", attrs ? attrs : cJSON_CreateObject());
    cJSON* prov = cJSON_CreateObject();
    cJSON_AddStringToObject(prov, "plugin_id", c->client_id);
    cJSON_AddStringToObject(prov, "plugin_version", "1.0.0");
    cJSON_AddStringToObject(prov, "job_id", c->job_id);
    cJSON_AddStringToObject(prov, "input_sha256", c->input_sha256);
    cJSON_AddStringToObject(prov, "locator", locator ? locator : "");
    cJSON_AddStringToObject(prov, "method", method ? method : "");
    cJSON_AddItemToObject(o, "provenance", prov);
    ctx_write_line(c, o);
    c->entity_count++;
    ctx_count_inc(c, etype ? etype : "");
    if (id_out && id_cap > 0) snprintf(id_out, (size_t)id_cap, "%s", final_id);
    free(final_id);
    return 1;
}

void XzFxLink(XzFxCtx* c, const char* from, const char* to, const char* rel,
              double confidence, const char* basis) {
    if (!from || !from[0] || !to || !to[0]) return;
    if (c->link_count >= c->max_entities) return;
    cJSON* o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "record", "link");
    cJSON_AddStringToObject(o, "from", from);
    cJSON_AddStringToObject(o, "to", to);
    cJSON_AddStringToObject(o, "rel", rel ? rel : "");
    cJSON_AddNumberToObject(o, "confidence", XzFxRound3(confidence));
    cJSON_AddStringToObject(o, "basis", basis ? basis : "");
    ctx_write_line(c, o);
    c->link_count++;
}

void XzFxSummary(XzFxCtx* c, cJSON* limitations, cJSON* extra) {
    cJSON* o = cJSON_CreateObject();
    if (!o) { if (limitations) cJSON_Delete(limitations); if (extra) cJSON_Delete(extra); return; }
    cJSON_AddStringToObject(o, "record", "summary");
    cJSON_AddStringToObject(o, "plugin_id", c->client_id);
    cJSON_AddStringToObject(o, "plugin_version", "1.0.0");
    cJSON_AddBoolToObject(o, "partial", c->partial ? 1 : 0);
    cJSON_AddBoolToObject(o, "truncated", c->truncated ? 1 : 0);
    cJSON_AddNumberToObject(o, "entity_count", c->entity_count);
    cJSON_AddNumberToObject(o, "link_count", c->link_count);
    cJSON* counts = cJSON_CreateObject();
    for (int i = 0; i < c->count_n; i++)
        cJSON_AddNumberToObject(counts, c->count_types[i], c->count_vals[i]);
    cJSON_AddItemToObject(o, "counts", counts);
    if (limitations && cJSON_IsArray(limitations)) {
        cJSON_AddItemToObject(o, "limitations", limitations);
    } else {
        if (limitations) cJSON_Delete(limitations);
        cJSON_AddItemToObject(o, "limitations", cJSON_CreateArray());
    }
    XzFxBuf nb;
    XzFxBufInit(&nb);
    for (int i = 0; i < c->notes_n; i++) {
        if (i) XzFxBufAppendStr(&nb, "; ");
        XzFxBufAppendStr(&nb, c->notes[i]);
    }
    char* notes = XzFxBufTake(&nb);
    cJSON_AddStringToObject(o, "notes", notes ? notes : "");
    free(notes);
    if (extra && cJSON_IsObject(extra)) {
        for (cJSON* ch = extra->child; ch; ch = ch->next) {
            cJSON* dup = cJSON_Duplicate(ch, 1);
            if (dup) cJSON_AddItemToObject(o, ch->string, dup);
        }
        cJSON_Delete(extra);
    } else if (extra) {
        cJSON_Delete(extra);
    }
    ctx_write_line(c, o);
}
