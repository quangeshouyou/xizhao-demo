/* 犀照·鸿蒙取证插件原生实现：INFLATE/GZIP/ZIP 解析与归档安全上限 */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

/* ------------------------------------------------------------------ */
/* DEFLATE (RFC 1951)                                                  */
/* ------------------------------------------------------------------ */
typedef struct {
    const unsigned char* src;
    size_t len;
    size_t byte_pos;
    int bit_pos;
    int eof;
} XzBitR;

static int br_bit(XzBitR* b, int* out) {
    if (b->byte_pos >= b->len) { b->eof = 1; return 0; }
    *out = (b->src[b->byte_pos] >> b->bit_pos) & 1;
    b->bit_pos++;
    if (b->bit_pos == 8) { b->bit_pos = 0; b->byte_pos++; }
    return 1;
}

static int br_bits(XzBitR* b, int n, unsigned* out) {
    unsigned v = 0;
    for (int i = 0; i < n; i++) {
        int bit;
        if (!br_bit(b, &bit)) return 0;
        v |= (unsigned)bit << i;
    }
    *out = v;
    return 1;
}

static void br_align(XzBitR* b) {
    if (b->bit_pos != 0) { b->bit_pos = 0; b->byte_pos++; }
}

#define FX_MAXBITS 15
typedef struct {
    short count[FX_MAXBITS + 1];
    short symbol[288];
} XzHuff;

static int huff_build(XzHuff* h, const unsigned char* lengths, int n) {
    if (n > 288) return -1;
    memset(h, 0, sizeof(*h));
    for (int i = 0; i < n; i++) {
        if (lengths[i] > FX_MAXBITS) return -1;
        h->count[lengths[i]]++;
    }
    h->count[0] = 0;
    int left = 1;
    for (int len = 1; len <= FX_MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;
    }
    short offs[FX_MAXBITS + 1];
    offs[1] = 0;
    for (int len = 1; len < FX_MAXBITS; len++)
        offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int sym = 0; sym < n; sym++) {
        if (lengths[sym]) h->symbol[offs[lengths[sym]]++] = (short)sym;
    }
    return 0;
}

static int huff_decode(XzBitR* b, const XzHuff* h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= FX_MAXBITS; len++) {
        int bit;
        if (!br_bit(b, &bit)) return -1;
        code |= bit;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

int XzFxInflateRaw(const unsigned char* src, size_t srclen,
                   unsigned char** out, size_t* outlen, size_t limit,
                   size_t* consumed) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (consumed) *consumed = 0;
    XzBitR br;
    br.src = src; br.len = srclen; br.byte_pos = 0; br.bit_pos = 0; br.eof = 0;
    XzFxBuf ob;
    XzFxBufInit(&ob);
    int final = 0;
    while (!final) {
        unsigned hdr;
        if (!br_bits(&br, 3, &hdr)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
        final = (int)(hdr & 1);
        unsigned btype = (hdr >> 1) & 3;
        if (btype == 3) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
        if (btype == 0) {
            br_align(&br);
            if (br.byte_pos + 4 > srclen) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            unsigned len = (unsigned)src[br.byte_pos] | ((unsigned)src[br.byte_pos + 1] << 8);
            unsigned nlen = (unsigned)src[br.byte_pos + 2] | ((unsigned)src[br.byte_pos + 3] << 8);
            br.byte_pos += 4;
            if ((len ^ 0xFFFFu) != nlen) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            if (br.byte_pos + len > srclen) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            if (ob.len + len > limit) { XzFxBufFree(&ob); return XZ_FX_INF_LIMIT; }
            XzFxBufAppend(&ob, src + br.byte_pos, len);
            if (ob.oom) { XzFxBufFree(&ob); return XZ_FX_INF_OOM; }
            br.byte_pos += len;
            continue;
        }
        XzHuff lit, dist;
        if (btype == 1) {
            unsigned char ll[288], dl[32];
            for (int i = 0; i < 144; i++) ll[i] = 8;
            for (int i = 144; i < 256; i++) ll[i] = 9;
            for (int i = 256; i < 280; i++) ll[i] = 7;
            for (int i = 280; i < 288; i++) ll[i] = 8;
            for (int i = 0; i < 32; i++) dl[i] = 5;
            if (huff_build(&lit, ll, 288) || huff_build(&dist, dl, 32)) {
                XzFxBufFree(&ob); return XZ_FX_INF_ERR;
            }
        } else {
            unsigned hlit, hdist, hclen;
            if (!br_bits(&br, 5, &hlit) || !br_bits(&br, 5, &hdist) || !br_bits(&br, 4, &hclen)) {
                XzFxBufFree(&ob); return XZ_FX_INF_ERR;
            }
            hlit += 257; hdist += 1; hclen += 4;
            if (hlit > 286 || hdist > 32) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            static const unsigned char ord[19] = {
                16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
            };
            unsigned char cl[19];
            memset(cl, 0, sizeof(cl));
            for (unsigned i = 0; i < hclen; i++) {
                unsigned v;
                if (!br_bits(&br, 3, &v)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                cl[ord[i]] = (unsigned char)v;
            }
            XzHuff clh;
            if (huff_build(&clh, cl, 19)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            unsigned char lengths[288 + 32];
            memset(lengths, 0, sizeof(lengths));
            int idx = 0, total = (int)(hlit + hdist);
            while (idx < total) {
                int sym = huff_decode(&br, &clh);
                if (sym < 0) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                if (sym < 16) {
                    lengths[idx++] = (unsigned char)sym;
                } else if (sym == 16) {
                    unsigned r;
                    if (idx == 0 || !br_bits(&br, 2, &r)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    r += 3;
                    if (idx + (int)r > total) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    unsigned char prev = lengths[idx - 1];
                    while (r--) lengths[idx++] = prev;
                } else if (sym == 17) {
                    unsigned r;
                    if (!br_bits(&br, 3, &r)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    r += 3;
                    if (idx + (int)r > total) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    while (r--) lengths[idx++] = 0;
                } else if (sym == 18) {
                    unsigned r;
                    if (!br_bits(&br, 7, &r)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    r += 11;
                    if (idx + (int)r > total) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
                    while (r--) lengths[idx++] = 0;
                } else {
                    XzFxBufFree(&ob); return XZ_FX_INF_ERR;
                }
            }
            if (lengths[256] == 0) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            if (huff_build(&lit, lengths, (int)hlit) ||
                huff_build(&dist, lengths + hlit, (int)hdist)) {
                XzFxBufFree(&ob); return XZ_FX_INF_ERR;
            }
        }
        static const short lbase[29] = {
            3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
        };
        static const short lext[29] = {
            0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
        };
        static const short dbase[30] = {
            1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
            1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
        };
        static const short dext[30] = {
            0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
        };
        for (;;) {
            int sym = huff_decode(&br, &lit);
            if (sym < 0) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            if (sym < 256) {
                if (ob.len + 1 > limit) { XzFxBufFree(&ob); return XZ_FX_INF_LIMIT; }
                XzFxBufAppendc(&ob, (char)sym);
                if (ob.oom) { XzFxBufFree(&ob); return XZ_FX_INF_OOM; }
                continue;
            }
            if (sym == 256) break;
            if (sym > 285) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            int li = sym - 257;
            unsigned extra = 0;
            if (lext[li] && !br_bits(&br, lext[li], &extra)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            unsigned len = (unsigned)lbase[li] + extra;
            int dsym = huff_decode(&br, &dist);
            if (dsym < 0 || dsym >= 30) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            unsigned dextra = 0;
            if (dext[dsym] && !br_bits(&br, dext[dsym], &dextra)) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            unsigned d = (unsigned)dbase[dsym] + dextra;
            if (d == 0 || d > ob.len) { XzFxBufFree(&ob); return XZ_FX_INF_ERR; }
            if (ob.len + len > limit) { XzFxBufFree(&ob); return XZ_FX_INF_LIMIT; }
            for (unsigned k = 0; k < len; k++) {
                char ch = ob.data[ob.len - d];
                XzFxBufAppendc(&ob, ch);
                if (ob.oom) { XzFxBufFree(&ob); return XZ_FX_INF_OOM; }
            }
        }
    }
    if (consumed) *consumed = br.byte_pos + (br.bit_pos ? 1 : 0);
    if (outlen) *outlen = ob.len;
    if (out) *out = (unsigned char*)XzFxBufTake(&ob);
    if (!out) XzFxBufFree(&ob);
    if (out && !*out) return XZ_FX_INF_OOM;
    return XZ_FX_INF_OK;
}

int XzFxGunzip(const unsigned char* src, size_t srclen,
               unsigned char** out, size_t* outlen, size_t limit, int* limit_hit) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (limit_hit) *limit_hit = 0;
    XzFxBuf total;
    XzFxBufInit(&total);
    size_t pos = 0;
    if (srclen < 10) return XZ_FX_INF_ERR;
    while (pos < srclen) {
        if (srclen - pos < 10 || src[pos] != 0x1F || src[pos + 1] != 0x8B || src[pos + 2] != 8) {
            XzFxBufFree(&total);
            return XZ_FX_INF_ERR;
        }
        unsigned flg = src[pos + 3];
        pos += 10;
        if (flg & 4) {
            if (pos + 2 > srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
            unsigned xlen = (unsigned)src[pos] | ((unsigned)src[pos + 1] << 8);
            pos += 2 + xlen;
            if (pos > srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
        }
        if (flg & 8) {
            while (pos < srclen && src[pos]) pos++;
            pos++;
            if (pos > srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
        }
        if (flg & 16) {
            while (pos < srclen && src[pos]) pos++;
            pos++;
            if (pos > srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
        }
        if (flg & 2) {
            pos += 2;
            if (pos > srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
        }
        if (pos >= srclen) { XzFxBufFree(&total); return XZ_FX_INF_ERR; }
        unsigned char* member = NULL;
        size_t mlen = 0, consumed = 0;
        size_t remain = limit - total.len;
        int r = XzFxInflateRaw(src + pos, srclen - pos, &member, &mlen, remain, &consumed);
        if (r == XZ_FX_INF_LIMIT) {
            free(member);
            XzFxBufFree(&total);
            if (limit_hit) *limit_hit = 1;
            return XZ_FX_INF_LIMIT;
        }
        if (r != XZ_FX_INF_OK) {
            free(member);
            XzFxBufFree(&total);
            return r;
        }
        pos += consumed;
        if (pos + 8 > srclen) {
            free(member);
            XzFxBufFree(&total);
            return XZ_FX_INF_ERR;
        }
        uint32_t crc = (uint32_t)src[pos] | ((uint32_t)src[pos + 1] << 8) |
                       ((uint32_t)src[pos + 2] << 16) | ((uint32_t)src[pos + 3] << 24);
        uint32_t isize = (uint32_t)src[pos + 4] | ((uint32_t)src[pos + 5] << 8) |
                         ((uint32_t)src[pos + 6] << 16) | ((uint32_t)src[pos + 7] << 24);
        if (XzFxCrc32(0, member, mlen) != crc || (uint32_t)mlen != isize) {
            free(member);
            XzFxBufFree(&total);
            return XZ_FX_INF_ERR;
        }
        XzFxBufAppend(&total, member, mlen);
        free(member);
        pos += 8;
    }
    if (outlen) *outlen = total.len;
    if (out) *out = (unsigned char*)XzFxBufTake(&total);
    if (!out) XzFxBufFree(&total);
    if (out && !*out) return XZ_FX_INF_OOM;
    return XZ_FX_INF_OK;
}

/* ------------------------------------------------------------------ */
/* ZIP                                                                 */
/* ------------------------------------------------------------------ */
static uint16_t rd16(const unsigned char* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const unsigned char* p) {
    return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

/* CP437 高 128 字节到 Unicode 映射 */
static const uint16_t cp437_map[128] = {
    0x00C7,0x00FC,0x00E9,0x00E2,0x00E4,0x00E0,0x00E5,0x00E7,0x00EA,0x00EB,0x00E8,0x00EF,0x00EE,0x00EC,0x00C4,0x00C5,
    0x00C9,0x00E6,0x00C6,0x00F4,0x00F6,0x00F2,0x00FB,0x00F9,0x00FF,0x00D6,0x00DC,0x00A2,0x00A3,0x00A5,0x20A7,0x0192,
    0x00E1,0x00ED,0x00F3,0x00FA,0x00F1,0x00D1,0x00AA,0x00BA,0x00BF,0x2310,0x00AC,0x00BD,0x00BC,0x00A1,0x00AB,0x00BB,
    0x2591,0x2592,0x2593,0x2502,0x2524,0x2561,0x2562,0x2556,0x2555,0x2563,0x2551,0x2557,0x255D,0x255C,0x255B,0x2510,
    0x2514,0x2534,0x252C,0x251C,0x2500,0x253C,0x255E,0x255F,0x255A,0x2554,0x2569,0x2566,0x2560,0x2550,0x256C,0x2567,
    0x2568,0x2564,0x2565,0x2559,0x2558,0x2552,0x2553,0x256B,0x256A,0x2518,0x250C,0x2588,0x2584,0x258C,0x2590,0x2580,
    0x03B1,0x00DF,0x0393,0x03C0,0x03A3,0x03C3,0x00B5,0x03C4,0x03A6,0x0398,0x03A9,0x03B4,0x221E,0x03C6,0x03B5,0x2229,
    0x2261,0x00B1,0x2265,0x2264,0x2320,0x2321,0x00F7,0x2248,0x00B0,0x2219,0x00B7,0x221A,0x207F,0x00B2,0x25A0,0x00A0
};

static char* zip_decode_name(const unsigned char* p, size_t n, int utf8_flag) {
    if (utf8_flag) {
        size_t outl = 0;
        return XzFxUtf8DecodeReplace(p, n, &outl);
    }
    XzFxBuf b;
    XzFxBufInit(&b);
    for (size_t i = 0; i < n; i++) {
        unsigned c = p[i];
        if (c < 0x80) XzFxBufAppendc(&b, (char)c);
        else XzFxBufAppendCp(&b, cp437_map[c - 0x80]);
    }
    return XzFxBufTake(&b);
}

static int zip_find_eocd(const unsigned char* d, size_t len) {
    if (len < 22) return -1;
    size_t minpos = 0;
    if (len > 65557) minpos = len - 65557;
    for (size_t pos = len - 22; ; pos--) {
        if (d[pos] == 'P' && d[pos + 1] == 'K' && d[pos + 2] == 5 && d[pos + 3] == 6) {
            /* 注释长度必须恰好延伸到文件末尾（与 Python zipfile 一致） */
            uint16_t clen = rd16(d + pos + 20);
            if (pos + 22 + clen == len) return (int)pos;
        }
        if (pos == minpos) break;
    }
    return -1;
}

int XzFxZipOpenBytes(unsigned char* owned_data, size_t len, XzFxZip* z, char* err, int ecap) {
    memset(z, 0, sizeof(*z));
    z->owned_data = owned_data;
    z->len = len;
    if (err && ecap) err[0] = 0;
    if (!owned_data || len < 22) {
        if (err) snprintf(err, (size_t)ecap, "File is not a zip file");
        if (owned_data) XzFxZipClose(z);
        return 0;
    }
    int eocd = zip_find_eocd(owned_data, len);
    if (eocd < 0) {
        if (err) snprintf(err, (size_t)ecap, "File is not a zip file");
        XzFxZipClose(z);
        return 0;
    }
    uint64_t total = rd16(owned_data + eocd + 10);
    uint64_t cd_size = rd32(owned_data + eocd + 12);
    uint64_t cd_off = rd32(owned_data + eocd + 16);
    if (total == 0xFFFF || cd_size == 0xFFFFFFFFULL || cd_off == 0xFFFFFFFFULL) {
        /* ZIP64 EOCD locator */
        if (eocd >= 20 &&
            owned_data[eocd - 20] == 'P' && owned_data[eocd - 19] == 'K' &&
            owned_data[eocd - 18] == 6 && owned_data[eocd - 17] == 7) {
            uint64_t z64off = rd64(owned_data + eocd - 20 + 8);
            if (z64off <= (uint64_t)len && (uint64_t)len - z64off >= 56 &&
                owned_data[z64off] == 'P' && owned_data[z64off + 1] == 'K' &&
                owned_data[z64off + 2] == 6 && owned_data[z64off + 3] == 6) {
                total = rd64(owned_data + z64off + 32);
                cd_size = rd64(owned_data + z64off + 40);
                cd_off = rd64(owned_data + z64off + 48);
            }
        }
    }
    if (cd_off > len || cd_size > len || cd_off + cd_size > len) {
        if (err) snprintf(err, (size_t)ecap, "Bad offset for central directory");
        XzFxZipClose(z);
        return 0;
    }
    if (total > 1000000) {
        if (err) snprintf(err, (size_t)ecap, "Bad central directory size");
        XzFxZipClose(z);
        return 0;
    }
    int cnt = (int)total;
    XzFxZipEntry* ents = NULL;
    if (cnt > 0) {
        ents = (XzFxZipEntry*)calloc((size_t)cnt, sizeof(XzFxZipEntry));
        if (!ents) {
            if (err) snprintf(err, (size_t)ecap, "out of memory");
            XzFxZipClose(z);
            return 0;
        }
    }
    size_t p = (size_t)cd_off;
    for (int i = 0; i < cnt; i++) {
        if (p + 46 > len || memcmp(owned_data + p, "PK\x01\x02", 4) != 0) {
            if (err) snprintf(err, (size_t)ecap, "Bad magic number for central directory");
            for (int k = 0; k < i; k++) free(ents[k].name);
            free(ents);
            XzFxZipClose(z);
            return 0;
        }
        const unsigned char* h = owned_data + p;
        XzFxZipEntry* e = &ents[i];
        e->flags = rd16(h + 8);
        e->method = rd16(h + 10);
        e->crc = rd32(h + 16);
        e->comp_size = rd32(h + 20);
        e->uncomp_size = rd32(h + 24);
        uint16_t nlen = rd16(h + 28);
        uint16_t xlen = rd16(h + 30);
        uint16_t clen = rd16(h + 32);
        e->local_off = rd32(h + 42);
        if (p + 46 + (size_t)nlen + xlen + clen > len) {
            if (err) snprintf(err, (size_t)ecap, "Truncated central directory");
            for (int k = 0; k <= i; k++) free(ents[k].name);
            free(ents);
            XzFxZipClose(z);
            return 0;
        }
        e->name = zip_decode_name(h + 46, nlen, (e->flags & 0x800) != 0);
        if (!e->name) e->name = XzFxStrDup("");
        /* ZIP64 extra */
        if (e->uncomp_size == 0xFFFFFFFFULL || e->comp_size == 0xFFFFFFFFULL ||
            e->local_off == 0xFFFFFFFFULL) {
            const unsigned char* xp = h + 46 + nlen;
            size_t xq = 0;
            while (xq + 4 <= (size_t)xlen) {
                uint16_t id = rd16(xp + xq);
                uint16_t sz = rd16(xp + xq + 2);
                xq += 4;
                if (xq + sz > (size_t)xlen) break;
                if (id == 1) {
                    size_t q = xq;
                    if (e->uncomp_size == 0xFFFFFFFFULL && q + 8 <= xq + sz) {
                        e->uncomp_size = rd64(xp + q); q += 8;
                    }
                    if (e->comp_size == 0xFFFFFFFFULL && q + 8 <= xq + sz) {
                        e->comp_size = rd64(xp + q); q += 8;
                    }
                    if (e->local_off == 0xFFFFFFFFULL && q + 8 <= xq + sz) {
                        e->local_off = rd64(xp + q); q += 8;
                    }
                    break;
                }
                xq += sz;
            }
        }
        size_t nl = strlen(e->name);
        e->is_dir = (nl > 0 && e->name[nl - 1] == '/');
        p += 46 + (size_t)nlen + xlen + clen;
    }
    z->entries = ents;
    z->count = cnt;
    return 1;
}

int XzFxZipOpenFile(const char* path, XzFxZip* z, char* err, int ecap) {
    memset(z, 0, sizeof(*z));
    if (err && ecap) err[0] = 0;
    size_t n = 0;
    unsigned char* data = XzFxReadFileAll(path, &n, (size_t)-1, NULL);
    if (!data) {
        if (err) snprintf(err, (size_t)ecap, "No such file or directory: %s", path ? path : "");
        return 0;
    }
    if (!XzFxZipOpenBytes(data, n, z, err, ecap)) {
        return 0;
    }
    return 1;
}

void XzFxZipClose(XzFxZip* z) {
    if (!z) return;
    if (z->entries) {
        for (int i = 0; i < z->count; i++) free(z->entries[i].name);
        free(z->entries);
    }
    free(z->owned_data);
    memset(z, 0, sizeof(*z));
}

int XzFxZipFind(const XzFxZip* z, const char* name) {
    if (!z || !name) return -1;
    for (int i = z->count - 1; i >= 0; i--) {
        if (strcmp(z->entries[i].name, name) == 0) return i;
    }
    return -1;
}

int XzFxZipReadEntry(const XzFxZip* z, int idx, unsigned char** out, size_t* outlen,
                     size_t limit, char* err, int ecap) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (err && ecap) err[0] = 0;
    if (!z || idx < 0 || idx >= z->count) {
        if (err) snprintf(err, (size_t)ecap, "bad entry index");
        return -1;
    }
    const XzFxZipEntry* e = &z->entries[idx];
    if (e->uncomp_size > (uint64_t)limit) {
        if (err) snprintf(err, (size_t)ecap, "ZIP member exceeds limit");
        return -2;
    }
    if (e->flags & 1u) {
        if (err) snprintf(err, (size_t)ecap, "File %s is encrypted", e->name);
        return -3;
    }
    if (e->local_off > z->len || e->local_off + 30 > z->len) {
        if (err) snprintf(err, (size_t)ecap, "Bad offset for local header");
        return -1;
    }
    const unsigned char* d = z->owned_data;
    const unsigned char* lh = d + e->local_off;
    if (memcmp(lh, "PK\x03\x04", 4) != 0) {
        if (err) snprintf(err, (size_t)ecap, "Bad magic number for file header");
        return -1;
    }
    uint16_t nlen = rd16(lh + 26);
    uint16_t xlen = rd16(lh + 28);
    uint64_t data_off = e->local_off + 30 + (uint64_t)nlen + (uint64_t)xlen;
    if (data_off > z->len || e->comp_size > z->len - data_off) {
        if (err) snprintf(err, (size_t)ecap, "Truncated file data");
        return -1;
    }
    if (e->method == 0) {
        uint64_t n = e->uncomp_size;
        if (n > e->comp_size || n > (uint64_t)limit || data_off + n > z->len) {
            if (err) snprintf(err, (size_t)ecap, "Bad stored member size");
            return -1;
        }
        unsigned char* buf = (unsigned char*)malloc((size_t)n + 1);
        if (!buf) return -1;
        if (n) memcpy(buf, d + data_off, (size_t)n);
        buf[n] = 0;
        uint32_t crc = XzFxCrc32(0, buf, (size_t)n);
        if (crc != e->crc) {
            free(buf);
            if (err) snprintf(err, (size_t)ecap, "Bad CRC-32 for file %s", e->name);
            return -1;
        }
        if (out) *out = buf; else free(buf);
        if (outlen) *outlen = (size_t)n;
        return 0;
    } else if (e->method == 8) {
        unsigned char* buf = NULL;
        size_t blen = 0, consumed = 0;
        int r = XzFxInflateRaw(d + data_off, (size_t)e->comp_size, &buf, &blen, limit, &consumed);
        if (r == XZ_FX_INF_LIMIT) {
            free(buf);
            if (err) snprintf(err, (size_t)ecap, "ZIP member exceeds limit");
            return -2;
        }
        if (r != XZ_FX_INF_OK) {
            free(buf);
            if (err) snprintf(err, (size_t)ecap, "Error -3 while decompressing data");
            return -1;
        }
        uint32_t crc = XzFxCrc32(0, buf, blen);
        if (crc != e->crc) {
            free(buf);
            if (err) snprintf(err, (size_t)ecap, "Bad CRC-32 for file %s", e->name);
            return -1;
        }
        if (out) *out = buf; else free(buf);
        if (outlen) *outlen = blen;
        return 0;
    }
    if (err) snprintf(err, (size_t)ecap, "That compression method is not supported");
    return -1;
}

int XzFxZipCheckLimits(const XzFxZip* z, char* code, int ccap, char* msg, int mcap) {
    if (ccap > 0) code[0] = 0;
    if (mcap > 0) msg[0] = 0;
    if (!z) return 0;
    if (z->count > 4096) {
        if (ccap) snprintf(code, (size_t)ccap, "E_LIMIT");
        if (mcap) snprintf(msg, (size_t)mcap, "ZIP 条目数超过上限 4096");
        return 1;
    }
    uint64_t total = 0;
    for (int i = 0; i < z->count; i++) {
        const XzFxZipEntry* e = &z->entries[i];
        if (e->is_dir) continue;
        uint64_t fs = e->uncomp_size;
        uint64_t cs = e->comp_size;
        char namebuf[160];
        size_t pb = XzFxUtf8PrefixBytes(e->name, 120);
        if (pb >= sizeof(namebuf)) pb = sizeof(namebuf) - 1;
        memcpy(namebuf, e->name, pb);
        namebuf[pb] = 0;
        if (fs > 64ULL * 1024ULL * 1024ULL) {
            if (ccap) snprintf(code, (size_t)ccap, "E_LIMIT");
            if (mcap) snprintf(msg, (size_t)mcap, "ZIP 成员 %s 超过 64MB 上限", namebuf);
            return 1;
        }
        total += fs;
        if (total > 256ULL * 1024ULL * 1024ULL) {
            if (ccap) snprintf(code, (size_t)ccap, "E_LIMIT");
            if (mcap) snprintf(msg, (size_t)mcap, "ZIP 解压总量超过 256MB 上限");
            return 1;
        }
        if (cs == 0) {
            if (fs > 0) {
                if (ccap) snprintf(code, (size_t)ccap, "E_LIMIT");
                if (mcap) snprintf(msg, (size_t)mcap, "ZIP 成员压缩数据异常（疑似压缩炸弹）");
                return 1;
            }
        } else if ((double)fs / (double)cs > 100.0) {
            if (ccap) snprintf(code, (size_t)ccap, "E_LIMIT");
            if (mcap) snprintf(msg, (size_t)mcap, "ZIP 成员 %s 压缩比超过 100 倍上限", namebuf);
            return 1;
        }
    }
    return 0;
}

int XzFxZipIsZipfileFile(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return 0; }
    long sz = ftell(f);
    if (sz < 22) { fclose(f); return 0; }
    long want = sz > 70000 ? 70000 : sz;
    unsigned char* buf = (unsigned char*)malloc((size_t)want);
    if (!buf) { fclose(f); return 0; }
    if (fseek(f, sz - want, SEEK_SET) != 0) { free(buf); fclose(f); return 0; }
    size_t got = fread(buf, 1, (size_t)want, f);
    fclose(f);
    int ok = 0;
    if (got >= 22) {
        int eocd = zip_find_eocd(buf, got);
        if (eocd >= 0) ok = 1;
    }
    free(buf);
    return ok;
}
