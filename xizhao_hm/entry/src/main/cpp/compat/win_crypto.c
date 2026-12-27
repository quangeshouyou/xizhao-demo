/* 鸿蒙兼容层：BCrypt(SHA-256/HMAC/PBKDF2/RNG) + wincrypt(Base64 / DPAPI 等价实现)
 * 全部为纯 C 原生实现，不依赖 Windows。DPAPI 等价：设备密钥（由数据目录派生）下的
 * HMAC-SHA256 流加密 + HMAC 认证，保证密钥/PII 不以明文落库。 */
#include "bcrypt.h"
#include "wincrypt.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>

/* ---------------- SHA-256 ---------------- */
typedef struct {
    uint32_t h[8];
    uint64_t len;
    unsigned char buf[64];
    size_t fill;
} Sha256;

static const uint32_t K256[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

static inline uint32_t ror32(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha256_block(Sha256* c, const unsigned char* p) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)p[i * 4] << 24) | ((uint32_t)p[i * 4 + 1] << 16) |
               ((uint32_t)p[i * 4 + 2] << 8) | (uint32_t)p[i * 4 + 3];
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = ror32(w[i - 15], 7) ^ ror32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = ror32(w[i - 2], 17) ^ ror32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], b = c->h[1], cc = c->h[2], d = c->h[3], e = c->h[4], f = c->h[5], g = c->h[6], hh = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22);
        uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += hh;
}

static void sha256_init(Sha256* c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->len = 0; c->fill = 0;
}

static void sha256_update(Sha256* c, const void* data, size_t len) {
    const unsigned char* p = (const unsigned char*)data;
    c->len += len;
    while (len > 0) {
        size_t take = 64 - c->fill;
        if (take > len) take = len;
        memcpy(c->buf + c->fill, p, take);
        c->fill += take; p += take; len -= take;
        if (c->fill == 64) { sha256_block(c, c->buf); c->fill = 0; }
    }
}

static void sha256_final(Sha256* c, unsigned char out[32]) {
    uint64_t bits = c->len * 8;
    unsigned char pad = 0x80;
    sha256_update(c, &pad, 1);
    unsigned char z = 0;
    while (c->fill != 56) sha256_update(c, &z, 1);
    unsigned char lenb[8];
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (56 - i * 8));
    sha256_update(c, lenb, 8);
    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(c->h[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(c->h[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(c->h[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(c->h[i]);
    }
}

static void sha256_oneshot(const void* data, size_t len, unsigned char out[32]) {
    Sha256 c;
    sha256_init(&c);
    sha256_update(&c, data, len);
    sha256_final(&c, out);
}

static void hmac_sha256(const unsigned char* key, size_t keylen, const unsigned char* data, size_t len, unsigned char out[32]) {
    unsigned char k[64];
    memset(k, 0, 64);
    if (keylen > 64) sha256_oneshot(key, keylen, k);
    else memcpy(k, key, keylen);
    unsigned char ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
    Sha256 c;
    unsigned char inner[32];
    sha256_init(&c);
    sha256_update(&c, ipad, 64);
    sha256_update(&c, data, len);
    sha256_final(&c, inner);
    sha256_init(&c);
    sha256_update(&c, opad, 64);
    sha256_update(&c, inner, 32);
    sha256_final(&c, out);
    memset(k, 0, sizeof(k)); memset(ipad, 0, sizeof(ipad)); memset(opad, 0, sizeof(opad));
}

/* ---------------- BCrypt ---------------- */
typedef struct {
    int is_hmac;
} BAlg;

typedef struct {
    Sha256 ctx;
    int hmac;
    unsigned char opad[64];
} BHash;

NTSTATUS BCryptOpenAlgorithmProvider(BCRYPT_ALG_HANDLE* phAlg, LPCWSTR alg, LPCWSTR impl, ULONG flags) {
    (void)impl;
    if (!phAlg || !alg) return (NTSTATUS)0xC000000D;
    if (wcscmp(alg, L"SHA256") != 0) return (NTSTATUS)0xC00000BB; /* 不支持 */
    BAlg* h = (BAlg*)calloc(1, sizeof(BAlg));
    if (!h) return (NTSTATUS)0xC0000017;
    h->is_hmac = (flags & BCRYPT_ALG_HANDLE_HMAC_FLAG) ? 1 : 0;
    *phAlg = h;
    return 0;
}

NTSTATUS BCryptCloseAlgorithmProvider(BCRYPT_ALG_HANDLE hAlg, ULONG flags) {
    (void)flags;
    free(hAlg);
    return 0;
}

NTSTATUS BCryptCreateHash(BCRYPT_ALG_HANDLE hAlg, BCRYPT_HASH_HANDLE* phHash, BYTE* obj, ULONG cbObj,
                          BYTE* secret, ULONG cbSecret, ULONG flags) {
    (void)obj; (void)cbObj; (void)flags;
    if (!phHash) return (NTSTATUS)0xC000000D;
    BAlg* a = (BAlg*)hAlg;
    BHash* h = (BHash*)calloc(1, sizeof(BHash));
    if (!h) return (NTSTATUS)0xC0000017;
    sha256_init(&h->ctx);
    if (secret && cbSecret > 0) {
        unsigned char k[64];
        memset(k, 0, 64);
        if (cbSecret > 64) sha256_oneshot(secret, cbSecret, k);
        else memcpy(k, secret, cbSecret);
        unsigned char ipad[64];
        for (int i = 0; i < 64; i++) { ipad[i] = k[i] ^ 0x36; h->opad[i] = k[i] ^ 0x5c; }
        sha256_update(&h->ctx, ipad, 64);
        h->hmac = 1;
        memset(k, 0, sizeof(k));
    } else if (a && a->is_hmac) {
        h->hmac = 1;
        memset(h->opad, 0x5c, 64);
        unsigned char ipad[64];
        memset(ipad, 0x36, 64);
        sha256_update(&h->ctx, ipad, 64);
    }
    *phHash = h;
    return 0;
}

NTSTATUS BCryptHashData(BCRYPT_HASH_HANDLE hHash, BYTE* data, ULONG len, ULONG flags) {
    (void)flags;
    BHash* h = (BHash*)hHash;
    if (!h) return (NTSTATUS)0xC000000D;
    if (data && len > 0) sha256_update(&h->ctx, data, len);
    return 0;
}

NTSTATUS BCryptFinishHash(BCRYPT_HASH_HANDLE hHash, BYTE* out, ULONG outLen, ULONG flags) {
    (void)flags;
    BHash* h = (BHash*)hHash;
    if (!h || !out || outLen < 32) return (NTSTATUS)0xC000000D;
    unsigned char inner[32];
    sha256_final(&h->ctx, inner);
    if (h->hmac) {
        Sha256 c2;
        sha256_init(&c2);
        sha256_update(&c2, h->opad, 64);
        sha256_update(&c2, inner, 32);
        sha256_final(&c2, out);
    } else {
        memcpy(out, inner, 32);
    }
    return 0;
}

NTSTATUS BCryptDestroyHash(BCRYPT_HASH_HANDLE hHash) { free(hHash); return 0; }

NTSTATUS BCryptGenRandom(BCRYPT_ALG_HANDLE hAlg, BYTE* buf, ULONG len, ULONG flags) {
    (void)hAlg; (void)flags;
    if (!buf) return (NTSTATUS)0xC000000D;
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0) return (NTSTATUS)0xC0000001;
    ULONG got = 0;
    while (got < len) {
        ssize_t r = read(fd, buf + got, len - got);
        if (r <= 0) break;
        got += (ULONG)r;
    }
    close(fd);
    return got == len ? 0 : (NTSTATUS)0xC0000001;
}

NTSTATUS BCryptDeriveKeyPBKDF2(BCRYPT_ALG_HANDLE hAlg, BYTE* pwd, ULONG pwdLen, BYTE* salt, ULONG saltLen,
                               ULONGLONG iter, BYTE* out, ULONG outLen, ULONG flags) {
    (void)hAlg; (void)flags;
    if (!out) return (NTSTATUS)0xC000000D;
    unsigned char key[64];
    memset(key, 0, 64);
    if (pwdLen > 64) sha256_oneshot(pwd, pwdLen, key);
    else if (pwd && pwdLen) memcpy(key, pwd, pwdLen);
    unsigned char ipad[64], opad[64];
    for (int i = 0; i < 64; i++) { ipad[i] = key[i] ^ 0x36; opad[i] = key[i] ^ 0x5c; }

    /* 预计算 ipad/opad 首块压缩后的中间状态，每次 HMAC 少做一次块压缩（迭代 12 万次时约省一半） */
    Sha256 inner_base, outer_base;
    sha256_init(&inner_base);
    sha256_update(&inner_base, ipad, 64);
    sha256_init(&outer_base);
    sha256_update(&outer_base, opad, 64);

    ULONG done = 0;
    uint32_t block = 1;
    unsigned char* in = (unsigned char*)malloc((size_t)saltLen + 4);
    if (!in) return (NTSTATUS)0xC0000017;
    while (done < outLen) {
        memcpy(in, salt, saltLen);
        in[saltLen] = (unsigned char)(block >> 24);
        in[saltLen + 1] = (unsigned char)(block >> 16);
        in[saltLen + 2] = (unsigned char)(block >> 8);
        in[saltLen + 3] = (unsigned char)(block);

        Sha256 c;
        unsigned char inner[32], u[32], t[32];
        c = inner_base;
        sha256_update(&c, in, saltLen + 4);
        sha256_final(&c, inner);
        c = outer_base;
        sha256_update(&c, inner, 32);
        sha256_final(&c, u);
        memcpy(t, u, 32);
        for (ULONGLONG it = 1; it < iter; it++) {
            c = inner_base;
            sha256_update(&c, u, 32);
            sha256_final(&c, inner);
            c = outer_base;
            sha256_update(&c, inner, 32);
            sha256_final(&c, u);
            for (int k = 0; k < 32; k++) t[k] ^= u[k];
        }
        ULONG take = outLen - done;
        if (take > 32) take = 32;
        memcpy(out + done, t, take);
        done += take;
        block++;
    }
    free(in);
    memset(key, 0, sizeof(key)); memset(ipad, 0, sizeof(ipad)); memset(opad, 0, sizeof(opad));
    memset(&inner_base, 0, sizeof(inner_base)); memset(&outer_base, 0, sizeof(outer_base));
    return 0;
}

/* ---------------- Base64 ---------------- */
static const char B64C[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

BOOL CryptBinaryToStringA(const BYTE* pbBinary, DWORD cbBinary, DWORD dwFlags, char* pszString, DWORD* pcchString) {
    if (!pcchString) return FALSE;
    int no_crlf = (dwFlags & CRYPT_STRING_NOCRLF) != 0;
    DWORD core = ((cbBinary + 2) / 3) * 4;
    DWORD need = core + 1;
    if (!no_crlf && core > 0) need += ((core + 63) / 64 - 1) * 2; /* 每 64 字符一组 CRLF */
    if (!pszString) { *pcchString = need; return TRUE; }
    if (*pcchString < need) { *pcchString = need; return FALSE; }
    DWORD o = 0;
    DWORD col = 0;
    for (DWORD i = 0; i < cbBinary; i += 3) {
        DWORD b0 = pbBinary[i];
        DWORD b1 = (i + 1 < cbBinary) ? pbBinary[i + 1] : 0;
        DWORD b2 = (i + 2 < cbBinary) ? pbBinary[i + 2] : 0;
        pszString[o++] = B64C[b0 >> 2];
        pszString[o++] = B64C[((b0 & 3) << 4) | (b1 >> 4)];
        pszString[o++] = (i + 1 < cbBinary) ? B64C[((b1 & 15) << 2) | (b2 >> 6)] : '=';
        pszString[o++] = (i + 2 < cbBinary) ? B64C[b2 & 63] : '=';
        col += 4;
        if (!no_crlf && col >= 64 && i + 3 < cbBinary) {
            pszString[o++] = '\r'; pszString[o++] = '\n';
            col = 0;
        }
    }
    pszString[o] = 0;
    *pcchString = o + 1;
    return TRUE;
}

static int b64val(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

BOOL CryptStringToBinaryA(const char* pszString, DWORD cchString, DWORD dwFlags, BYTE* pbBinary,
                          DWORD* pcbBinary, DWORD* pdwSkip, DWORD* pdwFlags) {
    (void)dwFlags; (void)pdwSkip; (void)pdwFlags;
    if (!pszString || !pcbBinary) return FALSE;
    if (cchString == 0) cchString = (DWORD)strlen(pszString);
    DWORD out = 0;
    int quad[4];
    int qn = 0;
    for (DWORD i = 0; i < cchString; i++) {
        char c = pszString[i];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        if (c == '=') {
            if (qn >= 2) {
                if (pbBinary) {
                    if (pbBinary && out < *pcbBinary) pbBinary[out] = (BYTE)((quad[0] << 2) | (quad[1] >> 4));
                    if (qn == 3 && out + 1 < *pcbBinary) pbBinary[out + 1] = (BYTE)(((quad[1] & 15) << 4) | (quad[2] >> 2));
                }
                out += (qn == 3) ? 2 : 1;
            }
            qn = 0;
            continue;
        }
        int v = b64val(c);
        if (v < 0) continue;
        quad[qn++] = v;
        if (qn == 4) {
            if (pbBinary) {
                if (out < *pcbBinary) pbBinary[out] = (BYTE)((quad[0] << 2) | (quad[1] >> 4));
                if (out + 1 < *pcbBinary) pbBinary[out + 1] = (BYTE)(((quad[1] & 15) << 4) | (quad[2] >> 2));
                if (out + 2 < *pcbBinary) pbBinary[out + 2] = (BYTE)(((quad[2] & 3) << 6) | quad[3]);
            }
            out += 3;
            qn = 0;
        }
    }
    if (!pbBinary) { *pcbBinary = out; return TRUE; }
    if (*pcbBinary < out) { *pcbBinary = out; return FALSE; }
    *pcbBinary = out;
    return TRUE;
}

/* ---------------- DPAPI 等价实现 ----------------
 * 桌面 DPAPI 以登录用户凭据保护密钥；鸿蒙端等价安全存储：
 *   1) 首选 OHOS HUKS 通用密钥库：生成不可导出的 HMAC-SHA256 密钥（别名 xizhao_dpapi_master_v1），
 *      以 HMAC("xizhao-dpapi-kdf-v2|<数据目录>") 派生设备主密钥（原始密钥永不出 HUKS）；
 *   2) HUKS 不可用时回退应用沙箱内 32 字节随机主密钥文件 dpapi_master.key（0600，仅首次生成），
 *      不再由数据目录路径直接推导密钥；
 *   3) 旧版 XZP1 密文（路径派生密钥）仅保留解密兼容，新写入一律 XZP2（HMAC-SHA256 流加密 + HMAC 认证）。 */
#include "huks/native_huks_api.h"
#include "huks/native_huks_param.h"
#include "huks/native_huks_type.h"
#include <hilog/log.h>
#define DPLOG(fmt, ...) OH_LOG_Print(LOG_APP, LOG_WARN, 0x0000, "XzDpapi", fmt, ##__VA_ARGS__)

static void dpapi_key_legacy(unsigned char key[32], const char* label) {
    char material[1200];
    snprintf(material, sizeof(material), "xizhao-dpapi-v1|%s|%s", XizhaoGetBaseDir(), label ? label : "");
    sha256_oneshot(material, strlen(material), key);
}

static void rand_bytes(unsigned char* p, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        size_t got = 0;
        while (got < n) {
            ssize_t r = read(fd, p + got, n - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
    }
}

#define DP_MAGIC "XZP1"
#define DP_MAGIC2 "XZP2"
#define DP_NONCE 16
#define DP_TAG 32

/* ---- HUKS HMAC 参数集 ---- */
static OH_Huks_ParamSet* dp_paramset(uint32_t purpose) {
    OH_Huks_ParamSet* ps = NULL;
    OH_Huks_Param params[6];
    int n = 0;
    memset(params, 0, sizeof(params));
    params[n].tag = OH_HUKS_TAG_ALGORITHM; params[n].uint32Param = OH_HUKS_ALG_HMAC; n++;
    params[n].tag = OH_HUKS_TAG_PURPOSE; params[n].uint32Param = purpose; n++;
    params[n].tag = OH_HUKS_TAG_KEY_SIZE; params[n].uint32Param = OH_HUKS_AES_KEY_SIZE_256; n++;
    params[n].tag = OH_HUKS_TAG_DIGEST; params[n].uint32Param = OH_HUKS_DIGEST_SHA256; n++;
    if (OH_Huks_InitParamSet(&ps).errorCode != 0) return NULL;
    if (OH_Huks_AddParams(ps, params, (uint32_t)n).errorCode != 0) { OH_Huks_FreeParamSet(&ps); return NULL; }
    if (OH_Huks_BuildParamSet(&ps).errorCode != 0) { OH_Huks_FreeParamSet(&ps); return NULL; }
    return ps;
}

static int dp_huks_sign(const char* alias, const unsigned char* msg, size_t mlen, unsigned char out32[32]) {
    OH_Huks_Blob keyAlias;
    OH_Huks_ParamSet* sp;
    OH_Huks_Blob handle;
    OH_Huks_Blob in;
    unsigned char obuf[64];
    OH_Huks_Blob out;
    int ok = 0;
    keyAlias.size = (uint32_t)strlen(alias); keyAlias.data = (uint8_t*)alias;
    sp = dp_paramset(OH_HUKS_KEY_PURPOSE_SIGN);
    if (!sp) return 0;
    handle.size = 0; handle.data = NULL;
    if (OH_Huks_InitSession(&keyAlias, sp, &handle, NULL).errorCode != 0) { OH_Huks_FreeParamSet(&sp); return 0; }
    memset(obuf, 0, sizeof(obuf));
    in.size = (uint32_t)mlen; in.data = (uint8_t*)msg;
    out.size = sizeof(obuf); out.data = obuf;
    {
        OH_Huks_Result r = OH_Huks_UpdateSession(&handle, sp, &in, &out);
        if (r.errorCode == 0 && out.size >= 32) {
            OH_Huks_Blob empty; OH_Huks_Blob dummy;
            empty.size = 0; empty.data = NULL; dummy.size = 0; dummy.data = NULL;
            (void)OH_Huks_FinishSession(&handle, sp, &empty, &dummy);
            ok = 1;
        } else {
            /* 部分实现要求整块数据在 Finish 阶段提交 */
            memset(obuf, 0, sizeof(obuf));
            out.size = sizeof(obuf); out.data = obuf;
            r = OH_Huks_FinishSession(&handle, sp, &in, &out);
            if (r.errorCode == 0 && out.size >= 32) ok = 1;
        }
    }
    OH_Huks_FreeParamSet(&sp);
    if (ok) memcpy(out32, obuf, 32);
    return ok;
}

/* HUKS 派生主密钥：失败返回 0（调用方回退随机密钥文件） */
static int dp_huks_master(unsigned char master[32]) {
    static const char* ALIAS = "xizhao_dpapi_master_v1";
    OH_Huks_Blob keyAlias;
    OH_Huks_ParamSet* gp;
    OH_Huks_Result gr;
    char msg[1400];
    unsigned char a[32], b[32];
    int nz = 0, i;
    keyAlias.size = (uint32_t)strlen(ALIAS); keyAlias.data = (uint8_t*)ALIAS;
    gp = dp_paramset(OH_HUKS_KEY_PURPOSE_SIGN);
    if (!gp) return 0;
    gr = OH_Huks_GenerateKeyItem(&keyAlias, gp, NULL);
    OH_Huks_FreeParamSet(&gp);
    DPLOG("huks gen rc=%{public}d", gr.errorCode);
    /* 0=新建成功；12000017=密钥已存在；12000001 兼容旧错误码 */
    if (gr.errorCode != 0 && gr.errorCode != 12000017 && gr.errorCode != 12000001) return 0;
    snprintf(msg, sizeof(msg), "xizhao-dpapi-kdf-v2|%s", XizhaoGetBaseDir());
    if (!dp_huks_sign(ALIAS, (const unsigned char*)msg, strlen(msg), a)) { DPLOG("huks sign1 fail"); return 0; }
    if (!dp_huks_sign(ALIAS, (const unsigned char*)msg, strlen(msg), b)) { DPLOG("huks sign2 fail"); return 0; }
    if (memcmp(a, b, 32) != 0) return 0; /* 非确定性输出不接受 */
    for (i = 0; i < 32; i++) if (a[i]) { nz = 1; break; }
    if (!nz) return 0;
    memcpy(master, a, 32);
    memset(a, 0, 32); memset(b, 0, 32);
    return 1;
}

/* 应用沙箱随机主密钥文件（0600）；create_if_missing=0 仅读取 */
static int dp_keyfile_bytes(unsigned char out[32], int create_if_missing) {
    char path[1300];
    int fd;
    snprintf(path, sizeof(path), "%s/dpapi_master.key", XizhaoGetBaseDir());
    fd = open(path, O_RDONLY);
    if (fd >= 0) {
        unsigned char buf[32];
        size_t got = 0;
        while (got < 32) {
            ssize_t r = read(fd, buf + got, 32 - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(fd);
        if (got == 32) { memcpy(out, buf, 32); return 1; }
        return 0;
    }
    if (!create_if_missing) return 0;
    {
        unsigned char k[32];
        int i, nz = 0;
        ssize_t w;
        memset(k, 0, sizeof(k));
        rand_bytes(k, 32);
        for (i = 0; i < 32; i++) if (k[i]) { nz = 1; break; }
        if (!nz) return 0;
        fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) {
            /* 并发创建：重新读取 */
            size_t got = 0;
            fd = open(path, O_RDONLY);
            if (fd < 0) return 0;
            while (got < 32) {
                ssize_t r = read(fd, k + got, 32 - got);
                if (r <= 0) break;
                got += (size_t)r;
            }
            close(fd);
            if (got != 32) return 0;
            memcpy(out, k, 32);
            return 1;
        }
        w = write(fd, k, 32);
        (void)fsync(fd);
        close(fd);
        chmod(path, 0600);
        if (w != 32) return 0;
        memcpy(out, k, 32);
    }
    return 1;
}

/* 当前设备主密钥（进程内缓存）：1=HUKS 派生 2=随机密钥文件 */
static int dp_master(unsigned char master[32], int* src) {
    static unsigned char g_m[32];
    static int g_state = 0;
    if (g_state == 0) {
        unsigned char m[32];
        if (dp_huks_master(m)) { memcpy(g_m, m, 32); g_state = 1; }
        else if (dp_keyfile_bytes(m, 1)) { memcpy(g_m, m, 32); g_state = 2; }
        else g_state = 3;
        memset(m, 0, sizeof(m));
    }
    if (g_state == 1 || g_state == 2) {
        memcpy(master, g_m, 32);
        if (src) *src = g_state;
        return 1;
    }
    return 0;
}

/* 由主密钥派生用途密钥（prefer_keyfile=1 时强制使用随机密钥文件来源，用于旧 XZP2 数据回退解密） */
static int dp_key_v2(unsigned char key[32], const char* label, int prefer_keyfile) {
    unsigned char m[32];
    char lb[64];
    int have = 0;
    if (prefer_keyfile) have = dp_keyfile_bytes(m, 0);
    else have = dp_master(m, NULL);
    if (!have) return 0;
    snprintf(lb, sizeof(lb), "xizhao-dpapi-v2|%s", label ? label : "");
    hmac_sha256(m, 32, (const unsigned char*)lb, strlen(lb), key);
    memset(m, 0, 32);
    return 1;
}

BOOL CryptProtectData(DATA_BLOB* pDataIn, LPCWSTR szDataDescr, DATA_BLOB* pOptionalEntropy,
                      LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut) {
    (void)szDataDescr; (void)pOptionalEntropy; (void)pvReserved; (void)pPromptStruct; (void)dwFlags;
    if (!pDataIn || !pDataOut) return FALSE;
    {
        unsigned char key[32], mkey[32];
        size_t total = 4 + DP_NONCE + pDataIn->cbData + (size_t)DP_TAG;
        BYTE* out;
        unsigned char* nonce;
        unsigned char* ct;
        uint32_t ctr = 0;
        size_t off = 0;
        unsigned char blk[DP_NONCE + 4];
        size_t mlen;
        unsigned char* tmp;
        if (!dp_key_v2(key, "enc", 0) || !dp_key_v2(mkey, "mac", 0)) {
            /* 主密钥不可用：拒绝加密，绝不降级明文（与桌面一致） */
            return FALSE;
        }
        out = (BYTE*)malloc(total);
        if (!out) { memset(key, 0, 32); memset(mkey, 0, 32); return FALSE; }
        memcpy(out, DP_MAGIC2, 4);
        nonce = out + 4;
        rand_bytes(nonce, DP_NONCE);
        ct = out + 4 + DP_NONCE;
        memcpy(blk, nonce, DP_NONCE);
        while (off < pDataIn->cbData) {
            unsigned char ks[32];
            size_t take = pDataIn->cbData - off;
            blk[DP_NONCE] = (unsigned char)(ctr >> 24);
            blk[DP_NONCE + 1] = (unsigned char)(ctr >> 16);
            blk[DP_NONCE + 2] = (unsigned char)(ctr >> 8);
            blk[DP_NONCE + 3] = (unsigned char)(ctr);
            hmac_sha256(key, 32, blk, sizeof(blk), ks);
            if (take > 32) take = 32;
            for (size_t i = 0; i < take; i++) ct[off + i] = pDataIn->pbData[off + i] ^ ks[i];
            off += take;
            ctr++;
        }
        mlen = 4 + DP_NONCE + pDataIn->cbData;
        tmp = (unsigned char*)malloc(mlen);
        if (!tmp) { free(out); memset(key, 0, 32); memset(mkey, 0, 32); return FALSE; }
        memcpy(tmp, out, mlen);
        hmac_sha256(mkey, 32, tmp, mlen, out + mlen);
        free(tmp);
        memset(key, 0, 32); memset(mkey, 0, 32);
        pDataOut->pbData = out;
        pDataOut->cbData = (DWORD)total;
        return TRUE;
    }
}

/* 用指定用途密钥校验认证标签并解密（成功返回 1） */
static int dp_try_open(const unsigned char key[32], const unsigned char mkey[32],
                       DATA_BLOB* pDataIn, DATA_BLOB* pDataOut) {
    size_t clen = pDataIn->cbData - 4 - DP_NONCE - (size_t)DP_TAG;
    size_t mlen = 4 + DP_NONCE + clen;
    unsigned char tag[32];
    BYTE* out;
    const unsigned char* nonce = pDataIn->pbData + 4;
    const unsigned char* ct = pDataIn->pbData + 4 + DP_NONCE;
    uint32_t ctr = 0;
    size_t off = 0;
    unsigned char blk[DP_NONCE + 4];
    hmac_sha256(mkey, 32, pDataIn->pbData, mlen, tag);
    if (memcmp(tag, pDataIn->pbData + mlen, DP_TAG) != 0) return 0;
    out = (BYTE*)malloc(clen ? clen : 1);
    if (!out) return 0;
    memcpy(blk, nonce, DP_NONCE);
    while (off < clen) {
        unsigned char ks[32];
        size_t take = clen - off;
        blk[DP_NONCE] = (unsigned char)(ctr >> 24);
        blk[DP_NONCE + 1] = (unsigned char)(ctr >> 16);
        blk[DP_NONCE + 2] = (unsigned char)(ctr >> 8);
        blk[DP_NONCE + 3] = (unsigned char)(ctr);
        hmac_sha256(key, 32, blk, sizeof(blk), ks);
        if (take > 32) take = 32;
        for (size_t i = 0; i < take; i++) out[off + i] = ct[off + i] ^ ks[i];
        off += take;
        ctr++;
    }
    pDataOut->pbData = out;
    pDataOut->cbData = (DWORD)clen;
    return 1;
}

BOOL CryptUnprotectData(DATA_BLOB* pDataIn, LPWSTR* ppszDataDescr, DATA_BLOB* pOptionalEntropy,
                        LPVOID pvReserved, LPVOID pPromptStruct, DWORD dwFlags, DATA_BLOB* pDataOut) {
    (void)pOptionalEntropy; (void)pvReserved; (void)pPromptStruct; (void)dwFlags;
    unsigned char key[32], mkey[32];
    if (ppszDataDescr) *ppszDataDescr = NULL;
    if (!pDataIn || !pDataOut) return FALSE;
    if (pDataIn->cbData < 4 + DP_NONCE + (DWORD)DP_TAG) return FALSE;
    if (memcmp(pDataIn->pbData, DP_MAGIC, 4) == 0) {
        /* 旧版 XZP1：仅解密兼容，不再用于新写入 */
        int ok;
        dpapi_key_legacy(key, "enc");
        dpapi_key_legacy(mkey, "mac");
        ok = dp_try_open(key, mkey, pDataIn, pDataOut);
        memset(key, 0, 32); memset(mkey, 0, 32);
        return ok ? TRUE : FALSE;
    }
    if (memcmp(pDataIn->pbData, DP_MAGIC2, 4) != 0) return FALSE;
    /* 当前主密钥（HUKS 或随机密钥文件） */
    if (dp_key_v2(key, "enc", 0) && dp_key_v2(mkey, "mac", 0) && dp_try_open(key, mkey, pDataIn, pDataOut)) {
        memset(key, 0, 32); memset(mkey, 0, 32);
        return TRUE;
    }
    /* 回退：历史 XZP2 由随机密钥文件加密（此后 HUKS 变为可用时仍可解密） */
    if (dp_key_v2(key, "enc", 1) && dp_key_v2(mkey, "mac", 1) && dp_try_open(key, mkey, pDataIn, pDataOut)) {
        memset(key, 0, 32); memset(mkey, 0, 32);
        return TRUE;
    }
    memset(key, 0, 32); memset(mkey, 0, 32);
    return FALSE;
}

void* LocalFree(void* p) { free(p); return NULL; }
