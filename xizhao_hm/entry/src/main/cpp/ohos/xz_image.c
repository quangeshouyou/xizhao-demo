/* xz_image.c - 图片嗅探、尺寸读取、PNG/BMP 解码、缩放、PNG 编码、视觉压缩等价实现 */
#include "xz_image.h"
#include "xz_zlib.h"
#include "xz_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>

static uint32_t be32(const uint8_t* p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t le16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }

const char* xz_sniff_mime(const uint8_t* data, size_t len, const char* ext) {
    if (data && len >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) return "image/png";
    if (data && len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) return "image/jpeg";
    if (data && len >= 4 && memcmp(data, "GIF8", 4) == 0) return "image/gif";
    if (data && len >= 2 && memcmp(data, "BM", 2) == 0) return "image/bmp";
    if (data && len >= 4 && ((data[0] == 'I' && data[1] == 'I' && data[2] == 0x2A && data[3] == 0) ||
                             (data[0] == 'M' && data[1] == 'M' && data[2] == 0 && data[3] == 0x2A)))
        return "image/tiff";
    if (data && len >= 12 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0) return "image/webp";
    char e[16] = { 0 };
    if (ext) {
        size_t n = 0;
        const char* p = ext;
        if (*p == '.') p++;
        while (*p && n + 1 < sizeof(e)) {
            char c = *p++;
            if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
            e[n++] = c;
        }
        e[n] = 0;
    }
    if (strcmp(e, "png") == 0) return "image/png";
    if (strcmp(e, "jpg") == 0 || strcmp(e, "jpeg") == 0) return "image/jpeg";
    if (strcmp(e, "gif") == 0) return "image/gif";
    if (strcmp(e, "bmp") == 0) return "image/bmp";
    if (strcmp(e, "webp") == 0) return "image/webp";
    if (strcmp(e, "tif") == 0 || strcmp(e, "tiff") == 0) return "image/tiff";
    return "image/png";
}

void xz_image_dims_mem(const uint8_t* head, size_t n, int* w, int* h) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (!head) return;
    if (n >= 24 && memcmp(head, "\x89PNG\r\n\x1a\n", 8) == 0) {
        if (w) *w = (int)be32(head + 16);
        if (h) *h = (int)be32(head + 20);
        return;
    }
    if (n >= 10 && memcmp(head, "GIF8", 4) == 0) {
        if (w) *w = le16(head + 6);
        if (h) *h = le16(head + 8);
        return;
    }
    if (n >= 26 && head[0] == 'B' && head[1] == 'M') {
        int32_t ww = (int32_t)le32(head + 18);
        int32_t hh = (int32_t)le32(head + 22);
        if (ww < 0) ww = -ww;
        if (hh < 0) hh = -hh;
        if (w) *w = ww;
        if (h) *h = hh;
        return;
    }
    if (n >= 4 && head[0] == 0xFF && head[1] == 0xD8) {
        size_t i = 2;
        while (i + 9 < n) {
            if (head[i] != 0xFF) { i++; continue; }
            unsigned char marker = head[i + 1];
            if (marker == 0xD8 || marker == 0xD9 || marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7)) {
                i += 2;
                continue;
            }
            unsigned seg = be16(head + i + 2);
            if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2 || marker == 0xC3 ||
                marker == 0xC5 || marker == 0xC6 || marker == 0xC7 ||
                marker == 0xC9 || marker == 0xCA || marker == 0xCB ||
                marker == 0xCD || marker == 0xCE || marker == 0xCF) {
                if (i + 9 <= n) {
                    int hh = be16(head + i + 5);
                    int ww = be16(head + i + 7);
                    if (w) *w = ww;
                    if (h) *h = hh;
                }
                return;
            }
            if (seg < 2) break;
            i += 2 + seg;
        }
    }
}

void xz_image_free(XzImage* img) {
    if (!img) return;
    free(img->px);
    img->px = NULL;
    img->w = img->h = img->ch = 0;
}

/* ---------------- PNG 解码 ---------------- */
static int paeth(int a, int b, int c) {
    int p = a + b - c;
    int pa = p > a ? p - a : a - p;
    int pb = p > b ? p - b : b - p;
    int pc = p > c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static int decode_png(const uint8_t* data, size_t len, XzImage* out) {
    memset(out, 0, sizeof(*out));
    if (len < 8 || memcmp(data, "\x89PNG\r\n\x1a\n", 8) != 0) return -1;
    size_t pos = 8;
    uint32_t width = 0, height = 0;
    int bit_depth = 0, color_type = -1, interlace = -1;
    int seen = 0;
    uint8_t palette[256 * 3];
    int pal_n = 0;
    XzBuf idat;
    xz_buf_init(&idat);
    int has_crc = 0;
    while (pos + 8 <= len) {
        uint32_t clen = be32(data + pos);
        const uint8_t* ctype = data + pos + 4;
        pos += 8;
        if (clen > len - pos || pos + clen + 4 > len) {
            /* 有些流可能缺少末尾 CRC 或截断 */
            if (pos + clen > len) { xz_buf_free(&idat); return -1; }
        }
        const uint8_t* chunk = data + pos;
        size_t adv = (size_t)clen + (pos + clen + 4 <= len ? 4 : 0);
        if (memcmp(ctype, "IHDR", 4) == 0) {
            if (clen < 13) { xz_buf_free(&idat); return -1; }
            width = be32(chunk);
            height = be32(chunk + 4);
            bit_depth = chunk[8];
            color_type = chunk[9];
            interlace = chunk[12];
            seen = 1;
            if (width == 0 || height == 0 || (uint64_t)width * height > 100000000ULL) { xz_buf_free(&idat); return -1; }
            if (chunk[10] != 0 || chunk[11] != 0 || interlace != 0) { xz_buf_free(&idat); return -1; }
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            if (clen > sizeof(palette)) clen = sizeof(palette);
            memcpy(palette, chunk, clen);
            pal_n = (int)(clen / 3);
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            xz_buf_append(&idat, chunk, clen);
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            has_crc = 1;
            break;
        }
        pos += adv;
    }
    (void)has_crc;
    if (!seen || idat.len == 0) { xz_buf_free(&idat); return -1; }
    if (!((color_type == 0 || color_type == 2 || color_type == 3 || color_type == 4 || color_type == 6) &&
          (bit_depth == 8 || bit_depth == 16)) ||
        (color_type == 3 && bit_depth != 8)) {
        xz_buf_free(&idat);
        return -1;
    }
    int channels = 1;
    if (color_type == 2) channels = 3;
    else if (color_type == 3) channels = 1;
    else if (color_type == 4) channels = 2;
    else if (color_type == 6) channels = 4;
    size_t bytes_pp = (size_t)channels * (size_t)(bit_depth / 8);
    size_t row_bytes = (size_t)width * bytes_pp;
    size_t expect = (size_t)height * (row_bytes + 1);
    uint8_t* raw = NULL;
    size_t rawlen = 0;
    if (xz_inflate_zlib((const uint8_t*)idat.p, idat.len, &raw, &rawlen, expect + 16) != 0) {
        xz_buf_free(&idat);
        return -1;
    }
    xz_buf_free(&idat);
    if (rawlen < expect) { free(raw); return -1; }
    int bpp = (int)bytes_pp;
    uint8_t* prev = (uint8_t*)calloc(1, row_bytes ? row_bytes : 1);
    int out_ch = (color_type == 0) ? 1 : (color_type == 2 ? 3 : (color_type == 6 ? 4 : 3));
    uint8_t* px = (uint8_t*)malloc((size_t)width * height * (size_t)out_ch);
    if (!prev || !px) { free(prev); free(px); free(raw); return -1; }
    size_t off = 0;
    for (uint32_t y = 0; y < height; y++) {
        uint8_t ftype = raw[off++];
        uint8_t* cur = raw + off;
        off += row_bytes;
        if (ftype == 1) {
            for (size_t i = (size_t)bpp; i < row_bytes; i++) cur[i] = (uint8_t)(cur[i] + cur[i - bpp]);
        } else if (ftype == 2) {
            for (size_t i = 0; i < row_bytes; i++) cur[i] = (uint8_t)(cur[i] + prev[i]);
        } else if (ftype == 3) {
            for (size_t i = 0; i < row_bytes; i++) {
                int a = i >= (size_t)bpp ? cur[i - bpp] : 0;
                cur[i] = (uint8_t)(cur[i] + ((a + prev[i]) >> 1));
            }
        } else if (ftype == 4) {
            for (size_t i = 0; i < row_bytes; i++) {
                int a = i >= (size_t)bpp ? cur[i - bpp] : 0;
                int b = prev[i];
                int c = i >= (size_t)bpp ? prev[i - bpp] : 0;
                cur[i] = (uint8_t)(cur[i] + paeth(a, b, c));
            }
        } else if (ftype != 0) {
            free(prev); free(px); free(raw);
            return -1;
        }
        size_t step = (size_t)(bit_depth / 8);
        uint8_t* dst = px + (size_t)y * width * (size_t)out_ch;
        if (color_type == 0) {
            for (uint32_t x = 0; x < width; x++) dst[x] = cur[x * bytes_pp];
        } else if (color_type == 2) {
            for (uint32_t x = 0; x < width; x++) {
                const uint8_t* s = cur + (size_t)x * bytes_pp;
                dst[x * 3] = s[0]; dst[x * 3 + 1] = s[step]; dst[x * 3 + 2] = s[step * 2];
            }
        } else if (color_type == 3) {
            for (uint32_t x = 0; x < width; x++) {
                int idx = cur[x];
                if (idx >= pal_n) idx = pal_n > 0 ? pal_n - 1 : 0;
                dst[x * 3] = pal_n > 0 ? palette[idx * 3] : 0;
                dst[x * 3 + 1] = pal_n > 0 ? palette[idx * 3 + 1] : 0;
                dst[x * 3 + 2] = pal_n > 0 ? palette[idx * 3 + 2] : 0;
            }
        } else if (color_type == 4) {
            for (uint32_t x = 0; x < width; x++) {
                uint8_t g = cur[(size_t)x * bytes_pp];
                dst[x * 3] = g; dst[x * 3 + 1] = g; dst[x * 3 + 2] = g;
            }
        } else {
            for (uint32_t x = 0; x < width; x++) {
                const uint8_t* s = cur + (size_t)x * bytes_pp;
                dst[x * 4] = s[0];
                dst[x * 4 + 1] = s[step];
                dst[x * 4 + 2] = s[step * 2];
                dst[x * 4 + 3] = s[step * 3];
            }
        }
        memcpy(prev, cur, row_bytes);
    }
    free(prev);
    free(raw);
    out->w = (int)width;
    out->h = (int)height;
    out->ch = out_ch;
    out->px = px;
    return 0;
}

/* ---------------- BMP 解码 ---------------- */
static int decode_bmp(const uint8_t* data, size_t len, XzImage* out) {
    memset(out, 0, sizeof(*out));
    if (len < 54 || data[0] != 'B' || data[1] != 'M') return -1;
    uint32_t pixel_off = le32(data + 10);
    uint32_t hdr_size = le32(data + 14);
    if (hdr_size < 40 || 14 + hdr_size > len) return -1;
    int32_t width = (int32_t)le32(data + 18);
    int32_t height_signed = (int32_t)le32(data + 22);
    uint16_t bpp = le16(data + 28);
    uint32_t compression = le32(data + 30);
    if (width <= 0 || height_signed == 0 || compression != 0) return -1;
    if (bpp != 24 && bpp != 32 && bpp != 8) return -1;
    int height = height_signed;
    int top_down = 0;
    if (height < 0) { height = -height; top_down = 1; }
    if ((uint64_t)width * (uint64_t)height > 100000000ULL) return -1;
    uint8_t palette[256 * 3];
    int pal_n = 0;
    if (bpp == 8) {
        size_t pal_off = 14 + hdr_size;
        int cnt = (int)((pixel_off - pal_off) / 4);
        if (cnt < 0) return -1;
        if (cnt > 256) cnt = 256;
        for (int i = 0; i < cnt; i++) {
            if (pal_off + (size_t)i * 4 + 3 > len) return -1;
            palette[i * 3] = data[pal_off + i * 4 + 2];
            palette[i * 3 + 1] = data[pal_off + i * 4 + 1];
            palette[i * 3 + 2] = data[pal_off + i * 4];
        }
        pal_n = cnt;
    }
    size_t stride = ((size_t)width * bpp + 31) / 32 * 4;
    if (pixel_off > len || (uint64_t)stride * (uint64_t)height > len - pixel_off) return -1;
    uint8_t* px = (uint8_t*)malloc((size_t)width * height * 3);
    if (!px) return -1;
    for (int y = 0; y < height; y++) {
        int src_y = top_down ? y : (height - 1 - y);
        const uint8_t* row = data + pixel_off + (size_t)src_y * stride;
        uint8_t* dst = px + (size_t)y * width * 3;
        for (int x = 0; x < width; x++) {
            if (bpp == 24) {
                const uint8_t* s = row + (size_t)x * 3;
                dst[x * 3] = s[2]; dst[x * 3 + 1] = s[1]; dst[x * 3 + 2] = s[0];
            } else if (bpp == 32) {
                const uint8_t* s = row + (size_t)x * 4;
                dst[x * 3] = s[2]; dst[x * 3 + 1] = s[1]; dst[x * 3 + 2] = s[0];
            } else {
                int idx = row[x];
                if (idx >= pal_n) idx = pal_n > 0 ? pal_n - 1 : 0;
                dst[x * 3] = pal_n > 0 ? palette[idx * 3] : 0;
                dst[x * 3 + 1] = pal_n > 0 ? palette[idx * 3 + 1] : 0;
                dst[x * 3 + 2] = pal_n > 0 ? palette[idx * 3 + 2] : 0;
            }
        }
    }
    out->w = width;
    out->h = height;
    out->ch = 3;
    out->px = px;
    return 0;
}

/* PGM/PPM（P5/P6/P2/P3）解码为灰度/RGB（供测试与扩展） */
static int pnm_next_token(const uint8_t* d, size_t n, size_t* pos, const uint8_t** tok, size_t* tlen) {
    while (*pos < n) {
        uint8_t c = d[*pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f') (*pos)++;
        else if (c == '#') { while (*pos < n && d[*pos] != '\n' && d[*pos] != '\r') (*pos)++; }
        else break;
    }
    if (*pos >= n) return 0;
    size_t s = *pos;
    while (*pos < n && !(d[*pos] == ' ' || d[*pos] == '\t' || d[*pos] == '\r' || d[*pos] == '\n' || d[*pos] == '#')) (*pos)++;
    *tok = d + s;
    *tlen = *pos - s;
    return 1;
}

static int pnm_token_int(const uint8_t* tok, size_t tl, int* out) {
    if (!tok || tl == 0 || tl > 10) return 0;
    long v = 0;
    for (size_t i = 0; i < tl; i++) {
        if (tok[i] < '0' || tok[i] > '9') return 0;
        v = v * 10 + (tok[i] - '0');
        if (v > 2147483647L) return 0;
    }
    *out = (int)v;
    return 1;
}

static int decode_pnm(const uint8_t* d, size_t n, XzImage* out) {
    memset(out, 0, sizeof(*out));
    if (n < 2 || d[0] != 'P') return -1;
    int magic = d[1];
    if (magic != '2' && magic != '3' && magic != '5' && magic != '6') return -1;
    size_t pos = 0;
    const uint8_t* tok;
    size_t tl;
    if (!pnm_next_token(d, n, &pos, &tok, &tl)) return -1;
    if (!pnm_next_token(d, n, &pos, &tok, &tl)) return -1;
    int w = 0, h = 0, maxval = 0;
    if (!pnm_token_int(tok, tl, &w)) return -1;
    if (!pnm_next_token(d, n, &pos, &tok, &tl)) return -1;
    if (!pnm_token_int(tok, tl, &h)) return -1;
    if (w <= 0 || h <= 0 || (uint64_t)w * h > 100000000ULL) return -1;
    if (!pnm_next_token(d, n, &pos, &tok, &tl)) return -1;
    if (!pnm_token_int(tok, tl, &maxval)) return -1;
    if (maxval < 1 || maxval > 255) return -1;
    int ch = (magic == '2' || magic == '5') ? 1 : 3;
    size_t total = (size_t)w * h * (size_t)ch;
    uint8_t* vals = (uint8_t*)malloc(total);
    if (!vals) return -1;
    if (magic == '5' || magic == '6') {
        if (pos >= n) { free(vals); return -1; }
        if (d[pos] == '\r' && pos + 1 < n && d[pos + 1] == '\n') pos += 2;
        else pos++;
        if (pos + total > n) { free(vals); return -1; }
        for (size_t i = 0; i < total; i++) {
            int v = d[pos + i];
            if (maxval != 255) v = maxval == 1 ? (v ? 255 : 0) : (v * 255 + maxval / 2) / maxval;
            vals[i] = (uint8_t)v;
        }
    } else {
        for (size_t i = 0; i < total; i++) {
            if (!pnm_next_token(d, n, &pos, &tok, &tl)) { free(vals); return -1; }
            int v = 0;
            if (!pnm_token_int(tok, tl, &v)) { free(vals); return -1; }
            if (v < 0 || v > maxval) { free(vals); return -1; }
            if (maxval != 255) v = maxval == 255 ? v : (maxval == 1 ? (v ? 255 : 0) : (v * 255 + maxval / 2) / maxval);
            vals[i] = (uint8_t)v;
        }
    }
    uint8_t* px = vals;
    if (ch == 3) {
        uint8_t* gray = (uint8_t*)malloc((size_t)w * h);
        if (!gray) { free(vals); return -1; }
        for (size_t i = 0, p = 0; p < (size_t)w * h; p++, i += 3) {
            gray[p] = (uint8_t)((299 * vals[i] + 587 * vals[i + 1] + 114 * vals[i + 2] + 500) / 1000);
        }
        free(vals);
        px = gray;
        ch = 1;
    }
    out->w = w; out->h = h; out->ch = ch; out->px = px;
    return 0;
}

int xz_image_decode(const uint8_t* data, size_t len, XzImage* out) {
    memset(out, 0, sizeof(*out));
    if (!data || len < 2) return -1;
    if (len >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0) return decode_png(data, len, out);
    if (data[0] == 'B' && data[1] == 'M') return decode_bmp(data, len, out);
    if (data[0] == 'P' && len >= 2 && (data[1] >= '2' && data[1] <= '6')) return decode_pnm(data, len, out);
    return -1;
}

uint8_t* xz_image_resize(const uint8_t* src, int sw, int sh, int ch, int dw, int dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0 || (ch != 1 && ch != 3)) return NULL;
    uint8_t* dst = (uint8_t*)malloc((size_t)dw * dh * (size_t)ch);
    if (!dst) return NULL;
    for (int ty = 0; ty < dh; ty++) {
        double sy = ((double)ty + 0.5) * (double)sh / (double)dh - 0.5;
        if (sy < 0) sy = 0;
        if (sy > sh - 1) sy = (double)(sh - 1);
        int y0 = (int)floor(sy);
        double fy = sy - y0;
        int y1 = y0 + 1 < sh ? y0 + 1 : y0;
        for (int tx = 0; tx < dw; tx++) {
            double sx = ((double)tx + 0.5) * (double)sw / (double)dw - 0.5;
            if (sx < 0) sx = 0;
            if (sx > sw - 1) sx = (double)(sw - 1);
            int x0 = (int)floor(sx);
            double fx = sx - x0;
            int x1 = x0 + 1 < sw ? x0 + 1 : x0;
            for (int c = 0; c < ch; c++) {
                double p00 = src[((size_t)y0 * sw + x0) * ch + c];
                double p01 = src[((size_t)y0 * sw + x1) * ch + c];
                double p10 = src[((size_t)y1 * sw + x0) * ch + c];
                double p11 = src[((size_t)y1 * sw + x1) * ch + c];
                double top = p00 * (1.0 - fx) + p01 * fx;
                double bot = p10 * (1.0 - fx) + p11 * fx;
                double v = top * (1.0 - fy) + bot * fy;
                int iv = (int)(v + 0.5);
                if (iv < 0) iv = 0;
                if (iv > 255) iv = 255;
                dst[((size_t)ty * dw + tx) * ch + c] = (uint8_t)iv;
            }
        }
    }
    return dst;
}

/* ---------------- PNG 编码 ---------------- */
static void png_chunk(XzBuf* b, const char type[4], const uint8_t* data, size_t len) {
    uint8_t hdr[4];
    hdr[0] = (uint8_t)((len >> 24) & 0xFF);
    hdr[1] = (uint8_t)((len >> 16) & 0xFF);
    hdr[2] = (uint8_t)((len >> 8) & 0xFF);
    hdr[3] = (uint8_t)(len & 0xFF);
    xz_buf_append(b, hdr, 4);
    xz_buf_append(b, type, 4);
    if (len && data) xz_buf_append(b, data, len);
    XzBuf crcb;
    xz_buf_init(&crcb);
    xz_buf_append(&crcb, type, 4);
    if (len && data) xz_buf_append(&crcb, data, len);
    uint32_t crc = xz_crc32((const uint8_t*)crcb.p, crcb.len);
    xz_buf_free(&crcb);
    uint8_t cb[4];
    cb[0] = (uint8_t)((crc >> 24) & 0xFF);
    cb[1] = (uint8_t)((crc >> 16) & 0xFF);
    cb[2] = (uint8_t)((crc >> 8) & 0xFF);
    cb[3] = (uint8_t)(crc & 0xFF);
    xz_buf_append(b, cb, 4);
}

int xz_png_encode(const uint8_t* pixels, int w, int h, int ch, uint8_t** out, size_t* outlen) {
    if (!out || !pixels || w <= 0 || h <= 0 || (ch != 1 && ch != 3)) return -1;
    *out = NULL;
    if (outlen) *outlen = 0;
    size_t row = (size_t)w * (size_t)ch;
    size_t rawlen = (row + 1) * (size_t)h;
    uint8_t* raw = (uint8_t*)malloc(rawlen);
    if (!raw) return -1;
    for (int y = 0; y < h; y++) {
        uint8_t* r = raw + (size_t)y * (row + 1);
        r[0] = 0;
        memcpy(r + 1, pixels + (size_t)y * row, row);
    }
    uint8_t* z = NULL;
    size_t zlen = 0;
    if (xz_zlib_compress(raw, rawlen, &z, &zlen) != 0) { free(raw); return -1; }
    free(raw);
    XzBuf b;
    xz_buf_init(&b);
    xz_buf_append(&b, "\x89PNG\r\n\x1a\n", 8);
    uint8_t ihdr[13];
    ihdr[0] = (uint8_t)((w >> 24) & 0xFF); ihdr[1] = (uint8_t)((w >> 16) & 0xFF);
    ihdr[2] = (uint8_t)((w >> 8) & 0xFF); ihdr[3] = (uint8_t)(w & 0xFF);
    ihdr[4] = (uint8_t)((h >> 24) & 0xFF); ihdr[5] = (uint8_t)((h >> 16) & 0xFF);
    ihdr[6] = (uint8_t)((h >> 8) & 0xFF); ihdr[7] = (uint8_t)(h & 0xFF);
    ihdr[8] = 8;
    ihdr[9] = ch == 1 ? 0 : 2;
    ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    png_chunk(&b, "IHDR", ihdr, 13);
    png_chunk(&b, "IDAT", z, zlen);
    png_chunk(&b, "IEND", NULL, 0);
    free(z);
    if (b.oom) { xz_buf_free(&b); return -1; }
    size_t total = b.len;
    *out = (uint8_t*)xz_buf_take(&b);
    if (outlen) *outlen = total;
    return 0;
}

/* ---------------- 视觉压缩 ---------------- */
int xz_image_compress_for_vision(const uint8_t* data, size_t len, const char* mime_in,
                                 uint8_t** out_data, size_t* out_len, const char** out_mime) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0;
    if (!out_data || !out_len) return -1;
    if (!mime_in || !mime_in[0]) mime_in = "image/png";
    if (out_mime) *out_mime = mime_in;
    uint8_t* copy = (uint8_t*)malloc(len ? len : 1);
    if (!copy) return -1;
    if (len) memcpy(copy, data, len);
    *out_data = copy;
    *out_len = len;

    int is_png = (len >= 8 && memcmp(data, "\x89PNG\r\n\x1a\n", 8) == 0);
    int is_bmp = (len >= 2 && data[0] == 'B' && data[1] == 'M');
    int is_jpeg = (len >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF);
    int w = 0, h = 0;
    xz_image_dims_mem(data, len > 65536 ? 65536 : len, &w, &h);
    int maxside = w > h ? w : h;

    if (is_jpeg) {
        /* 无 JPEG 解码器：尺寸与大小均在限制内时原样返回（与脚本未变更分支一致）；
           超出时仍原样透传（真实调用视觉 API，不伪造结果） */
        if (out_mime) *out_mime = "image/jpeg";
        return 0;
    }
    if (is_png) {
        int color_type = (len >= 26) ? data[25] : -1;
        int bit_depth = (len >= 26) ? data[24] : 0;
        int interlace = (len >= 29) ? data[28] : 1;
        int mode_ok = (color_type == 0 || color_type == 2);
        int need = !mode_ok || bit_depth != 8 || interlace != 0 || maxside > XZ_IMG_MAX_VISION_EDGE ||
                   len > XZ_IMG_MAX_VISION_BYTES || strcmp(mime_in, "image/png") != 0;
        if (!need && w > 0 && h > 0) {
            if (out_mime) *out_mime = "image/png";
            return 0;
        }
        XzImage img;
        if (xz_image_decode(data, len, &img) != 0) {
            /* 无法解码：与 Pillow 失败分支一致返回原数据 */
            return 0;
        }
        int ch = img.ch;
        uint8_t* px = img.px;
        int cur_w = img.w, cur_h = img.h;
        if (ch == 2) {
            /* 灰度+Alpha -> RGB（丢弃 alpha） */
            uint8_t* rgb = (uint8_t*)malloc((size_t)cur_w * cur_h * 3);
            if (rgb) {
                for (size_t i = 0; i < (size_t)cur_w * cur_h; i++) {
                    uint8_t g = px[i * 2];
                    rgb[i * 3] = g; rgb[i * 3 + 1] = g; rgb[i * 3 + 2] = g;
                }
                free(px);
                px = rgb;
                ch = 3;
            } /* OOM：保持 ch=2，走下方不支持通道分支返回原图 */
        } else if (ch == 4) {
            uint8_t* rgb = (uint8_t*)malloc((size_t)cur_w * cur_h * 3);
            if (rgb) {
                for (size_t i = 0; i < (size_t)cur_w * cur_h; i++) {
                    rgb[i * 3] = px[i * 4]; rgb[i * 3 + 1] = px[i * 4 + 1]; rgb[i * 3 + 2] = px[i * 4 + 2];
                }
                free(px);
                px = rgb;
                ch = 3;
            } /* 极端 OOM：保持 ch=4，后续按未支持通道放弃重编码并返回原图 */
        }
        if (ch != 1 && ch != 3) {
            /* 解码色彩未支持：返回原图 */
            free(px);
            img.px = NULL;
            return 0;
        }
        int m = cur_w > cur_h ? cur_w : cur_h;
        if (m > XZ_IMG_MAX_VISION_EDGE) {
            double sc = (double)XZ_IMG_MAX_VISION_EDGE / (double)m;
            int nw = (int)(cur_w * sc);
            int nh = (int)(cur_h * sc);
            if (nw < 1) nw = 1;
            if (nh < 1) nh = 1;
            if (nw > XZ_IMG_MAX_VISION_EDGE) nw = XZ_IMG_MAX_VISION_EDGE;
            if (nh > XZ_IMG_MAX_VISION_EDGE) nh = XZ_IMG_MAX_VISION_EDGE;
            uint8_t* np = xz_image_resize(px, cur_w, cur_h, ch, nw, nh);
            if (np) {
                free(px);
                px = np;
                cur_w = nw;
                cur_h = nh;
            }
        }
        uint8_t* png = NULL;
        size_t pnglen = 0;
        if (xz_png_encode(px, cur_w, cur_h, ch, &png, &pnglen) == 0) {
            free(copy);
            *out_data = png;
            *out_len = pnglen;
            if (out_mime) *out_mime = "image/png";
        }
        free(px);
        return 0;
    }
    if (is_bmp) {
        XzImage img;
        if (xz_image_decode(data, len, &img) == 0) {
            int ch = img.ch;
            int cur_w = img.w, cur_h = img.h;
            uint8_t* px = img.px;
            if (ch != 1 && ch != 3) { free(px); return 0; }
            int m = cur_w > cur_h ? cur_w : cur_h;
            if (m > XZ_IMG_MAX_VISION_EDGE) {
                double sc = (double)XZ_IMG_MAX_VISION_EDGE / (double)m;
                int nw = (int)(cur_w * sc), nh = (int)(cur_h * sc);
                if (nw < 1) nw = 1;
                if (nh < 1) nh = 1;
                if (nw > XZ_IMG_MAX_VISION_EDGE) nw = XZ_IMG_MAX_VISION_EDGE;
                if (nh > XZ_IMG_MAX_VISION_EDGE) nh = XZ_IMG_MAX_VISION_EDGE;
                uint8_t* np = xz_image_resize(px, cur_w, cur_h, ch, nw, nh);
                if (np) { free(px); px = np; cur_w = nw; cur_h = nh; }
            }
            uint8_t* png = NULL;
            size_t pnglen = 0;
            if (xz_png_encode(px, cur_w, cur_h, ch, &png, &pnglen) == 0) {
                free(copy);
                *out_data = png;
                *out_len = pnglen;
                if (out_mime) *out_mime = "image/png";
            }
            free(px);
        }
        return 0;
    }
    return 0;
}
