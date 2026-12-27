/* xz_zip.c - ZIP 中央目录解析与成员读取（纯 C） */
#include "xz_zip.h"
#include "xz_zlib.h"
#include "xz_util.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

static uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int find_eocd(const uint8_t* data, size_t len, size_t* out_off) {
    if (len < 22) return 0;
    size_t min = len > 65557 ? len - 65557 : 0;
    size_t i = len - 22;
    for (;;) {
        if (data[i] == 0x50 && data[i + 1] == 0x4B && data[i + 2] == 0x05 && data[i + 3] == 0x06) {
            uint16_t clen = rd16(data + i + 20);
            if (i + 22 + clen <= len) { *out_off = i; return 1; }
        }
        if (i == min) break;
        i--;
    }
    return 0;
}

int xz_zip_open(XzZip* z, const uint8_t* data, size_t len) {
    memset(z, 0, sizeof(*z));
    z->data = data;
    z->len = len;
    size_t eocd;
    if (!find_eocd(data, len, &eocd)) return -1;
    uint16_t total = rd16(data + eocd + 10);
    uint32_t cd_size = rd32(data + eocd + 12);
    uint32_t cd_off = rd32(data + eocd + 16);
    if (total == 0xFFFF || cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu) return -1; /* ZIP64 不支持 */
    if ((size_t)cd_off + cd_size > len) {
        /* 允许 cd_size 不精确，只要起点合法 */
        if (cd_off >= len) return -1;
    }
    z->ents = (XzZipEnt*)calloc(total ? total : 1, sizeof(XzZipEnt));
    if (!z->ents) return -1;
    size_t pos = cd_off;
    for (int i = 0; i < (int)total; i++) {
        if (pos + 46 > len) { xz_zip_close(z); return -1; }
        if (!(data[pos] == 0x50 && data[pos + 1] == 0x4B && data[pos + 2] == 0x01 && data[pos + 3] == 0x02)) {
            xz_zip_close(z);
            return -1;
        }
        XzZipEnt* e = &z->ents[i];
        e->flags = rd16(data + pos + 8);
        e->method = rd16(data + pos + 10);
        e->comp_size = rd32(data + pos + 20);
        e->uncomp_size = rd32(data + pos + 24);
        uint16_t nlen = rd16(data + pos + 28);
        uint16_t elen = rd16(data + pos + 30);
        uint16_t clen = rd16(data + pos + 32);
        e->local_off = rd32(data + pos + 42);
        size_t nstart = pos + 46;
        if (nstart + nlen > len) { xz_zip_close(z); return -1; }
        e->name = xz_strndup((const char*)data + nstart, nlen);
        if (!e->name) { xz_zip_close(z); return -1; }
        pos = nstart + nlen + elen + clen;
        z->n++;
    }
    return 0;
}

void xz_zip_close(XzZip* z) {
    if (!z) return;
    if (z->ents) {
        for (int i = 0; i < z->n; i++) free(z->ents[i].name);
        free(z->ents);
    }
    memset(z, 0, sizeof(*z));
}

int xz_zip_is_zip(const uint8_t* data, size_t len) {
    XzZip z;
    if (xz_zip_open(&z, data, len) != 0) return 0;
    xz_zip_close(&z);
    return 1;
}

int xz_zip_find(const XzZip* z, const char* name) {
    if (!z || !name) return -1;
    for (int i = 0; i < z->n; i++) {
        if (z->ents[i].name && strcmp(z->ents[i].name, name) == 0) return i;
    }
    return -1;
}

int xz_zip_has_prefix(const XzZip* z, const char* prefix) {
    if (!z || !prefix) return 0;
    size_t pl = strlen(prefix);
    for (int i = 0; i < z->n; i++) {
        if (z->ents[i].name && strncmp(z->ents[i].name, prefix, pl) == 0) return 1;
    }
    return 0;
}

/* 将名称截断到约 120 个 UTF-8 字符以内（用于错误消息） */
static void name_preview(const char* name, char* out, size_t cap) {
    if (!out || cap == 0) return;
    out[0] = 0;
    if (!name) return;
    size_t cps = 0, i = 0;
    while (name[i] && cps < 120) {
        const char* end = name + strlen(name);
        uint32_t cp;
        int k = xz_utf8_decode(name + i, end, &cp);
        if (k <= 0) break;
        size_t need = (size_t)k;
        if (i + need + 1 > cap) break;
        memcpy(out + i, name + i, need);
        i += need;
        cps++;
    }
    out[i] = 0;
}

int xz_zip_check_safety(const XzZip* z, char* err, size_t ecap) {
    uint64_t total = 0;
    for (int i = 0; i < z->n; i++) {
        const XzZipEnt* e = &z->ents[i];
        char prev[400];
        name_preview(e->name ? e->name : "", prev, sizeof(prev));
        uint64_t fs = e->uncomp_size;
        uint64_t cs = e->comp_size;
        if (fs > XZ_ZIP_MAX_MEMBER) {
            if (err && ecap) snprintf(err, ecap, "成员 %s 解压后超过 64MB（%llu 字节）", prev, (unsigned long long)fs);
            return -1;
        }
        total += fs;
        if (total > XZ_ZIP_MAX_TOTAL) {
            if (err && ecap) snprintf(err, ecap, "总解压大小超过 256MB");
            return -1;
        }
        if (fs > 0) {
            if (cs == 0) {
                if (err && ecap) snprintf(err, ecap, "成员 %s 压缩比异常（压缩后 0 字节）", prev);
                return -1;
            }
            double ratio = (double)fs / (double)cs;
            if (ratio > (double)XZ_ZIP_MAX_RATIO) {
                if (err && ecap) snprintf(err, ecap, "成员 %s 压缩比超过 100 倍（%.1f）", prev, ratio);
                return -1;
            }
        }
    }
    return 0;
}

int xz_zip_read(const XzZip* z, int idx, size_t limit, uint8_t** out, size_t* outlen,
                char* err, size_t ecap) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (!z || idx < 0 || idx >= z->n) return -2;
    const XzZipEnt* e = &z->ents[idx];
    const uint8_t* data = z->data;
    size_t len = z->len;
    size_t lo = e->local_off;
    if (lo + 30 > len) return -2;
    if (!(data[lo] == 0x50 && data[lo + 1] == 0x4B && data[lo + 2] == 0x03 && data[lo + 3] == 0x04)) return -2;
    uint16_t lnlen = rd16(data + lo + 26);
    uint16_t lelen = rd16(data + lo + 28);
    size_t dstart = lo + 30 + lnlen + lelen;
    if (dstart > len) return -2;
    size_t csize = e->comp_size;
    if (csize > len - dstart) return -2; /* 压缩数据被截断：不能静默返回部分内容 */
    char prev[400];
    name_preview(e->name ? e->name : "", prev, sizeof(prev));
    if (e->method == 0) {
        size_t take = csize;
        if (take > limit) take = limit + 1;
        if (take > limit) {
            if (err && ecap) snprintf(err, ecap, "成员 %s 实际读取超过 64MB", prev);
            return -1;
        }
        uint8_t* buf = (uint8_t*)malloc(take + 1);
        if (!buf) return -3;
        if (take) memcpy(buf, data + dstart, take);
        buf[take] = 0;
        if (out) *out = buf; else free(buf);
        if (outlen) *outlen = take;
        return 0;
    }
    if (e->method == 8) {
        uint8_t* buf = NULL;
        size_t blen = 0;
        size_t max_out = limit + 1;
        int rc = xz_inflate_raw(data + dstart, csize, &buf, &blen, max_out);
        if (rc != 0) {
            /* 无法区分“超过限制”和“数据损坏”：若输出溢出标记可能被 free 掉，
               这里保守视为损坏；对明显超出 limit 的声明大小提前报炸弹 */
            if ((size_t)e->uncomp_size > limit) {
                if (err && ecap) snprintf(err, ecap, "成员 %s 实际读取超过 64MB", prev);
                return -1;
            }
            free(buf);
            return -2;
        }
        if (blen > limit) {
            free(buf);
            if (err && ecap) snprintf(err, ecap, "成员 %s 实际读取超过 64MB", prev);
            return -1;
        }
        if (out) *out = buf; else free(buf);
        if (outlen) *outlen = blen;
        return 0;
    }
    return -2;
}
