/* xz_util.c - 公共工具实现（纯标准 C11 + POSIX） */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "xz_util.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include <sys/stat.h>
#include <errno.h>
#ifdef XIZHAO_OHOS
#include <unistd.h>
#else
#include <direct.h>
#endif

/* ---------------- XzBuf ---------------- */
void xz_buf_init(XzBuf* b) { b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }
void xz_buf_free(XzBuf* b) { free(b->p); b->p = NULL; b->len = 0; b->cap = 0; b->oom = 0; }

void xz_buf_reserve(XzBuf* b, size_t extra) {
    if (b->oom) return;
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap : 64;
    while (nc < need) {
        if (nc > (size_t)1 << 30) { nc = need; break; }
        nc *= 2;
    }
    char* np = (char*)realloc(b->p, nc);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = nc;
}

void xz_buf_append(XzBuf* b, const void* data, size_t n) {
    if (!n || b->oom) return;
    xz_buf_reserve(b, n);
    if (b->oom) return;
    memcpy(b->p + b->len, data, n);
    b->len += n;
    b->p[b->len] = 0;
}

void xz_buf_puts(XzBuf* b, const char* s) {
    if (!s) return;
    xz_buf_append(b, s, strlen(s));
}

void xz_buf_putc(XzBuf* b, char c) {
    xz_buf_reserve(b, 1);
    if (b->oom) return;
    b->p[b->len++] = c;
    b->p[b->len] = 0;
}

void xz_buf_printf(XzBuf* b, const char* fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof(tmp)) {
        xz_buf_append(b, tmp, (size_t)n);
        return;
    }
    char* big = (char*)malloc((size_t)n + 1);
    if (!big) { b->oom = 1; return; }
    va_start(ap, fmt);
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    va_end(ap);
    xz_buf_append(b, big, (size_t)n);
    free(big);
}

char* xz_buf_take(XzBuf* b) {
    if (!b->p) {
        char* s = (char*)malloc(1);
        if (s) s[0] = 0;
        return s;
    }
    char* r = b->p;
    b->p = NULL;
    r[b->len] = 0;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
    return r;
}

const char* xz_buf_cstr(XzBuf* b) {
    if (!b->p) {
        xz_buf_reserve(b, 0);
        if (b->p) b->p[0] = 0;
    } else {
        b->p[b->len] = 0;
    }
    return b->p ? b->p : "";
}

char* xz_strdup(const char* s) {
    if (!s) s = "";
    size_t n = strlen(s);
    char* p = (char*)malloc(n + 1);
    if (p) memcpy(p, s, n + 1);
    return p;
}

char* xz_strndup(const char* s, size_t n) {
    if (!s) return xz_strdup("");
    size_t l = 0;
    while (l < n && s[l]) l++;
    char* p = (char*)malloc(l + 1);
    if (p) { memcpy(p, s, l); p[l] = 0; }
    return p;
}

void xz_str_free(char* s) { free(s); }

/* ---------------- UTF-8 ---------------- */
int xz_utf8_decode(const char* s, const char* end, uint32_t* cp) {
    const unsigned char* p = (const unsigned char*)s;
    const unsigned char* e = (const unsigned char*)end;
    if (p >= e) { if (cp) *cp = 0; return 0; }
    unsigned char c = p[0];
    if (c < 0x80) { if (cp) *cp = c; return 1; }
    int need = 0;
    uint32_t v = 0;
    if ((c & 0xE0) == 0xC0) { need = 1; v = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; }
    else { if (cp) *cp = 0xFFFD; return 1; }
    if (p + need >= e) { if (cp) *cp = 0xFFFD; return 1; }
    for (int i = 1; i <= need; i++) {
        unsigned char cc = p[i];
        if ((cc & 0xC0) != 0x80) { if (cp) *cp = 0xFFFD; return 1; }
        v = (v << 6) | (cc & 0x3F);
    }
    /* 过长编码/非法码点 */
    if ((need == 1 && v < 0x80) || (need == 2 && v < 0x800) ||
        (need == 3 && v < 0x10000) || v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) {
        if (cp) *cp = 0xFFFD;
        return 1;
    }
    if (cp) *cp = v;
    return need + 1;
}

void xz_utf8_append_cp(XzBuf* b, uint32_t cp) {
    if (cp == 0) return;
    if (cp > 0x10FFFF) cp = 0xFFFD;
    char tmp[4];
    if (cp < 0x80) {
        tmp[0] = (char)cp;
        xz_buf_append(b, tmp, 1);
    } else if (cp < 0x800) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        xz_buf_append(b, tmp, 2);
    } else if (cp < 0x10000) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        xz_buf_append(b, tmp, 3);
    } else {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        xz_buf_append(b, tmp, 4);
    }
}

size_t xz_utf8_count_n(const char* s, size_t len) {
    size_t n = 0, i = 0;
    while (i < len) {
        const char* end = s + len;
        uint32_t cp;
        int k = xz_utf8_decode(s + i, end, &cp);
        if (k <= 0) break;
        i += (size_t)k;
        n++;
    }
    return n;
}

size_t xz_utf8_count(const char* s) {
    if (!s) return 0;
    return xz_utf8_count_n(s, strlen(s));
}

int xz_utf8_valid(const unsigned char* s, size_t len) {
    size_t i = 0;
    while (i < len) {
        unsigned char c = s[i];
        if (c < 0x80) { i++; continue; }
        int need;
        uint32_t v;
        if ((c & 0xE0) == 0xC0) { need = 1; v = c & 0x1F; if (v < 2) return 0; }
        else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; if (v > 4) return 0; }
        else return 0;
        if (i + (size_t)need >= len) return 0;
        for (int k = 1; k <= need; k++) {
            unsigned char cc = s[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) return 0;
            v = (v << 6) | (cc & 0x3F);
        }
        if ((need == 1 && v < 0x80) || (need == 2 && v < 0x800) || (need == 3 && v < 0x10000)) return 0;
        if (v > 0x10FFFF || (v >= 0xD800 && v <= 0xDFFF)) return 0;
        i += (size_t)need + 1;
    }
    return 1;
}

int xz_is_unicode_space(uint32_t cp) {
    if (cp == ' ' || cp == '\t' || cp == '\n' || cp == '\r' || cp == '\f' || cp == '\v') return 1;
    if (cp == 0x85 || cp == 0xA0 || cp == 0x1680 || cp == 0x2028 || cp == 0x2029 ||
        cp == 0x202F || cp == 0x205F || cp == 0x3000) return 1;
    if (cp >= 0x2000 && cp <= 0x200A) return 1;
    return 0;
}

char* xz_clean_text(const char* s, size_t len, size_t max_cps) {
    XzBuf b;
    xz_buf_init(&b);
    if (!s) return xz_strdup("");
    size_t i = 0;
    size_t cps = 0;
    while (i < len) {
        const char* end = s + len;
        uint32_t cp;
        int k = xz_utf8_decode(s + i, end, &cp);
        if (k <= 0) break;
        if (cp == 0) { i += (size_t)k; continue; }
        if (max_cps && cps >= max_cps) break;
        if ((cp >= 0x01 && cp <= 0x08) || cp == 0x0B || cp == 0x0C ||
            (cp >= 0x0E && cp <= 0x1F) || cp == 0x7F) {
            xz_buf_putc(&b, ' ');
        } else if (k == 1) {
            /* 非法字节替换为 U+FFFD 属于 clean 不改变；原样保留字节 */
            xz_buf_putc(&b, s[i]);
        } else {
            xz_buf_append(&b, s + i, (size_t)k);
        }
        cps++;
        i += (size_t)k;
    }
    return xz_buf_take(&b);
}

size_t xz_effective_len(const char* s) {
    if (!s) return 0;
    size_t n = 0;
    const char* p = s;
    const char* end = s + strlen(s);
    while (p < end) {
        uint32_t cp;
        int k = xz_utf8_decode(p, end, &cp);
        if (k <= 0) break;
        if (!xz_is_unicode_space(cp)) n++;
        p += k;
    }
    return n;
}

char* xz_strip_chars(const char* s, const char* chars) {
    if (!s) return xz_strdup("");
    size_t len = strlen(s);
    if (!chars) return xz_strndup(s, len);
    size_t a = 0, b = len;
    while (a < b && strchr(chars, s[a])) a++;
    while (b > a && strchr(chars, s[b - 1])) b--;
    return xz_strndup(s + a, b - a);
}

char* xz_trim_ws(const char* s) {
    if (!s) return xz_strdup("");
    const char* p = s;
    const char* end = s + strlen(s);
    while (p < end) {
        uint32_t cp;
        int k = xz_utf8_decode(p, end, &cp);
        if (k <= 0 || !xz_is_unicode_space(cp)) break;
        p += k;
    }
    const char* q = end;
    while (q > p) {
        /* 回退一个 UTF-8 字符 */
        const char* r = q - 1;
        while (r > p && ((*r & 0xC0) == 0x80)) r--;
        uint32_t cp;
        int k = xz_utf8_decode(r, end, &cp);
        if (k <= 0 || r + k != q || !xz_is_unicode_space(cp)) break;
        q = r;
    }
    return xz_strndup(p, (size_t)(q - p));
}

/* ---------------- 文件 ---------------- */
unsigned char* xz_read_file(const char* path, size_t max_bytes, size_t* out_len, int* truncated) {
    if (out_len) *out_len = 0;
    if (truncated) *truncated = 0;
    if (!path) return NULL;
    FILE* f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 65536;
    size_t len = 0;
    unsigned char* buf = (unsigned char*)malloc(cap);
    if (!buf) { fclose(f); return NULL; }
    for (;;) {
        if (len == cap) {
            if (max_bytes && len >= max_bytes + 1) break;
            size_t ncap = cap * 2;
            if (max_bytes && ncap > max_bytes + 1) ncap = max_bytes + 1;
            if (ncap <= cap) break;
            unsigned char* nb = (unsigned char*)realloc(buf, ncap);
            if (!nb) { free(buf); fclose(f); return NULL; }
            buf = nb;
            cap = ncap;
        }
        size_t want = cap - len;
        if (max_bytes && want > max_bytes + 1 - len) want = max_bytes + 1 - len;
        if (!want) break;
        size_t got = fread(buf + len, 1, want, f);
        len += got;
        if (got < want) break;
        if (max_bytes && len > max_bytes) break;
    }
    fclose(f);
    if (max_bytes && len > max_bytes) {
        len = max_bytes;
        if (truncated) *truncated = 1;
    }
    if (len >= cap) {
        unsigned char* nb = (unsigned char*)realloc(buf, len + 1);
        if (!nb) { free(buf); return NULL; }
        buf = nb;
        cap = len + 1;
    }
    buf[len] = 0;
    if (out_len) *out_len = len;
    return buf;
}

int xz_write_file(const char* path, const void* data, size_t len) {
    if (!path) return 0;
    xz_ensure_parent_dir(path);
    FILE* f = fopen(path, "wb");
    if (!f) return 0;
    int ok = 1;
    if (len && data) {
        if (fwrite(data, 1, len, f) != len) ok = 0;
    }
    fclose(f);
    return ok;
}

int xz_file_exists(const char* path) {
    if (!path || !path[0]) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
#ifdef _MSC_VER
    return (st.st_mode & _S_IFDIR) == 0;
#else
    return !S_ISDIR(st.st_mode);
#endif
}

int xz_is_dir(const char* path) {
    if (!path || !path[0]) return 0;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
#ifdef _MSC_VER
    return (st.st_mode & _S_IFDIR) != 0;
#else
    return S_ISDIR(st.st_mode);
#endif
}

int xz_file_size(const char* path, long long* out) {
    struct stat st;
    if (!path || stat(path, &st) != 0) return 0;
    if (out) *out = (long long)st.st_size;
    return 1;
}

void xz_ensure_parent_dir(const char* path) {
    if (!path) return;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    char* slash = strrchr(tmp, '/');
    char* bslash = strrchr(tmp, '\\');
    if (bslash > slash) slash = bslash;
    if (!slash) return;
    *slash = 0;
    if (!tmp[0]) return;
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char saved = *p;
            *p = 0;
#ifdef XIZHAO_OHOS
            mkdir(tmp, 0777);
#else
            _mkdir(tmp);
#endif
            *p = saved;
        }
    }
#ifdef XIZHAO_OHOS
    mkdir(tmp, 0777);
#else
    _mkdir(tmp);
#endif
}

void xz_get_ext_lower(const char* path, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!path) return;
    const char* base = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    const char* dot = strrchr(base, '.');
    /* Python os.path.splitext：开头的点不算扩展名分隔符 */
    if (!dot || dot == base) return;
    const char* s = dot + 1;
    size_t n = 0;
    while (s[n] && n + 1 < cap) {
        char c = s[n];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[n] = c;
        n++;
    }
    out[n] = 0;
}

char* xz_path_basename_dup(const char* path) {
    if (!path) return xz_strdup("");
    const char* base = path;
    for (const char* p = path; *p; p++) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    return xz_strdup(base);
}

/* ---------------- Base64 ---------------- */
static const char B64C[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
char* xz_base64_encode(const unsigned char* data, size_t len) {
    size_t outlen = ((len + 2) / 3) * 4;
    char* out = (char*)malloc(outlen + 1);
    if (!out) return NULL;
    size_t i = 0, o = 0;
    while (i + 3 <= len) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | data[i + 2];
        out[o++] = B64C[(v >> 18) & 63];
        out[o++] = B64C[(v >> 12) & 63];
        out[o++] = B64C[(v >> 6) & 63];
        out[o++] = B64C[v & 63];
        i += 3;
    }
    if (i < len) {
        unsigned v = (unsigned)data[i] << 16;
        int rem = (int)(len - i);
        if (rem == 2) v |= (unsigned)data[i + 1] << 8;
        out[o++] = B64C[(v >> 18) & 63];
        out[o++] = B64C[(v >> 12) & 63];
        out[o++] = rem == 2 ? B64C[(v >> 6) & 63] : '=';
        out[o++] = '=';
    }
    out[o] = 0;
    return out;
}

static int b64val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

unsigned char* xz_base64_decode(const char* s, size_t* out_len) {
    if (out_len) *out_len = 0;
    if (!s) return NULL;
    size_t len = strlen(s);
    unsigned char* out = (unsigned char*)malloc(len / 4 * 3 + 4);
    if (!out) return NULL;
    size_t o = 0;
    unsigned v = 0;
    int bits = 0;
    for (size_t i = 0; i < len; i++) {
        char c = s[i];
        if (c == '=') break;
        int x = b64val(c);
        if (x < 0) continue;
        v = (v << 6) | (unsigned)x;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (unsigned char)((v >> bits) & 0xFF);
        }
    }
    out[o] = 0;
    if (out_len) *out_len = o;
    return out;
}

char* xz_hex_lower(const unsigned char* data, size_t n) {
    static const char* h = "0123456789abcdef";
    char* out = (char*)malloc(n * 2 + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        out[i * 2] = h[data[i] >> 4];
        out[i * 2 + 1] = h[data[i] & 15];
    }
    out[n * 2] = 0;
    return out;
}

/* ---------------- 时间 / 随机 ---------------- */
void xz_now_str(char out[32]) {
    if (!out) return;
    time_t t = time(NULL);
    struct tm tmv;
#ifdef _MSC_VER
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    snprintf(out, 32, "%04d-%02d-%02d %02d:%02d:%02d",
             tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
}

int64_t xz_now_ms_mono(void) {
#ifdef _MSC_VER
    return (int64_t)clock() * 1000 / CLOCKS_PER_SEC;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

int64_t xz_now_ms_wall(void) {
#ifdef _MSC_VER
    return (int64_t)time(NULL) * 1000;
#else
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

void xz_random_hex(int bytes, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (bytes < 0) bytes = 0;
    if ((size_t)bytes * 2 + 1 > cap) bytes = (int)((cap - 1) / 2);
    static const char* h = "0123456789abcdef";
    unsigned char buf[64];
    if (bytes > 64) bytes = 64;
    FILE* f = fopen("/dev/urandom", "rb");
    int got = 0;
    if (f) {
        got = (int)fread(buf, 1, (size_t)bytes, f);
        fclose(f);
    }
    if (got < bytes) {
        /* 退化：以时间、地址与计数器混合填充（确保同毫秒内多次调用不重复） */
        static unsigned long long counter = 0;
        unsigned long long seed = (unsigned long long)xz_now_ms_wall() ^
                                  ((unsigned long long)(uintptr_t)out << 13) ^
                                  (counter++ * 0x9E3779B97F4A7C15ULL);
        for (int i = 0; i < bytes; i++) {
            seed = seed * 6364136223846793005ULL + 1442695040888963407ULL;
            buf[i] = (unsigned char)(seed >> 33);
        }
    }
    for (int i = 0; i < bytes; i++) {
        out[i * 2] = h[buf[i] >> 4];
        out[i * 2 + 1] = h[buf[i] & 15];
    }
    out[bytes * 2] = 0;
}

const char* xz_env(const char* name) {
    if (!name) return NULL;
    const char* v = getenv(name);
    return v ? v : NULL;
}

char* xz_env_trim_dup(const char* name) {
    const char* v = xz_env(name);
    if (!v) return NULL;
    char* t = xz_trim_ws(v);
    if (!t || !t[0]) { free(t); return NULL; }
    return t;
}

/* ---------------- 文本解码 ---------------- */
char* xz_latin1_to_utf8(const unsigned char* raw, size_t len) {
    XzBuf b;
    xz_buf_init(&b);
    for (size_t i = 0; i < len; i++) xz_utf8_append_cp(&b, raw[i]);
    return xz_buf_take(&b);
}

/* GB18030 -> UTF-8（内置映射表，不依赖系统 iconv；表由 Python gb18030 编解码器生成） */
#include "xz_gb18030.inc"
static int xz_gb18030_decode(const unsigned char* raw, size_t len, XzBuf* out) {
    size_t i = 0;
    while (i < len) {
        unsigned c = raw[i];
        if (c < 0x80) { xz_buf_putc(out, (char)c); i++; continue; }
        if (c >= 0x81 && c <= 0xFE && i + 1 < len) {
            unsigned t = raw[i + 1];
            if (t >= 0x40 && t <= 0xFE && t != 0x7F) {
                int ti = (t < 0x7F) ? (int)(t - 0x40) : (int)(t - 0x41);
                unsigned cp = xz_gb2[(c - 0x81) * 190 + (unsigned)ti];
                if (cp) {
                    xz_utf8_append_cp(out, cp);
                    i += 2;
                    continue;
                }
            }
        }
        if (c >= 0x81 && c <= 0xFE && i + 3 < len) {
            unsigned b2 = raw[i + 1], b3 = raw[i + 2], b4 = raw[i + 3];
            if (b2 >= 0x30 && b2 <= 0x39 && b3 >= 0x81 && b3 <= 0xFE && b4 >= 0x30 && b4 <= 0x39) {
                unsigned seq = ((((c - 0x81) * 10u + (b2 - 0x30)) * 126u + (b3 - 0x81)) * 10u) + (b4 - 0x30);
                int lo = 0, hi = (int)(sizeof(xz_gb4) / sizeof(xz_gb4[0])) - 1;
                int found = -1;
                while (lo <= hi) {
                    int mid = (lo + hi) / 2;
                    if (seq < xz_gb4[mid].seq) hi = mid - 1;
                    else if (seq >= xz_gb4[mid].seq + xz_gb4[mid].len) lo = mid + 1;
                    else { found = mid; break; }
                }
                if (found >= 0) {
                    unsigned cp = xz_gb4[found].cp + (seq - xz_gb4[found].seq);
                    xz_utf8_append_cp(out, cp);
                    i += 4;
                    continue;
                }
            }
        }
        return 0;
    }
    return 1;
}

/* 将无效 UTF-8 序列替换为 U+FFFD（Python decode('utf-8','replace') 语义） */
static char* xz_utf8_replace(const unsigned char* raw, size_t len) {
    XzBuf b;
    xz_buf_init(&b);
    size_t i = 0;
    while (i < len) {
        unsigned char c = raw[i];
        if (c < 0x80) { xz_buf_putc(&b, (char)c); i++; continue; }
        int need;
        uint32_t v;
        if ((c & 0xE0) == 0xC0) { need = 1; v = c & 0x1F; }
        else if ((c & 0xF0) == 0xE0) { need = 2; v = c & 0x0F; }
        else if ((c & 0xF8) == 0xF0) { need = 3; v = c & 0x07; }
        else { xz_utf8_append_cp(&b, 0xFFFD); i++; continue; }
        int ok = 1;
        if (i + (size_t)need >= len) ok = 0;
        uint32_t vv = v;
        for (int k = 1; ok && k <= need; k++) {
            unsigned char cc = raw[i + (size_t)k];
            if ((cc & 0xC0) != 0x80) { ok = 0; break; }
            vv = (vv << 6) | (cc & 0x3F);
        }
        if (ok) {
            if ((need == 1 && vv < 0x80) || (need == 2 && vv < 0x800) || (need == 3 && vv < 0x10000)) ok = 0;
            else if (vv > 0x10FFFF || (vv >= 0xD800 && vv <= 0xDFFF)) ok = 0;
        }
        if (ok) {
            xz_buf_append(&b, raw + i, (size_t)need + 1);
            i += (size_t)need + 1;
        } else {
            xz_utf8_append_cp(&b, 0xFFFD);
            i++;
        }
    }
    return xz_buf_take(&b);
}

char* xz_decode_text_bytes(const unsigned char* raw, size_t len, char* enc_out, size_t enc_cap) {
    if (enc_out && enc_cap) enc_out[0] = 0;
    if (!raw) raw = (const unsigned char*)"";
    /* 1) utf-8-sig：有 BOM 去 BOM；无 BOM 时与 utf-8 等价（Python utf-8-sig 接受无 BOM） */
    size_t off = 0;
    if (len >= 3 && raw[0] == 0xEF && raw[1] == 0xBB && raw[2] == 0xBF) off = 3;
    if (xz_utf8_valid(raw + off, len - off)) {
        if (enc_out && enc_cap) snprintf(enc_out, enc_cap, "utf-8-sig");
        char* out = (char*)malloc(len - off + 1);
        if (!out) return NULL;
        memcpy(out, raw + off, len - off);
        out[len - off] = 0;
        return out;
    }
    {
        XzBuf gb;
        xz_buf_init(&gb);
        if (xz_gb18030_decode(raw, len, &gb)) {
            if (enc_out && enc_cap) snprintf(enc_out, enc_cap, "gb18030");
            return xz_buf_take(&gb);
        }
        xz_buf_free(&gb);
    }
    if (enc_out && enc_cap) snprintf(enc_out, enc_cap, "utf-8(replace)");
    return xz_utf8_replace(raw, len);
}
