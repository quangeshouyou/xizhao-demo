/* scripts/test_compliance.c - 证据合规链核心库自测
 * 覆盖：SHA-256/SM3 向量与文件流式哈希、Manifest 篡改检测、审计哈希链
 *       （数组/回调/JSON）、本地链式时间戳与 RFC3161 DER、OFD/ZIP 结构与 CRC、
 *       PDF/A 风格中文 PDF 结构与字体嵌入、卷宗目录生成。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "compliance.h"
#include "cJSON.h"
#include <windows.h>
#include <bcrypt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static const char* TEST_OUT = "scripts\\compliance_test_out";

static void JoinPath(char* out, size_t cap, const char* a, const char* b) {
    snprintf(out, cap, "%s\\%s", a, b);
}

static void MakeDir(const char* path) {
    CreateDirectoryA(path, NULL);
}

static void RemoveTreeA(const char* path) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof(pat), "%s\\*", path);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[2048];
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(child, sizeof(child), "%s\\%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTreeA(child);
            else DeleteFileA(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
}

static int TWriteFile(const char* path, const void* data, size_t len) {
    FILE* f = fopen(path, "wb");
    if (!f) return -1;
    if (len && fwrite(data, 1, len, f) != len) { fclose(f); return -1; }
    fclose(f);
    return 0;
}

static unsigned char* TReadFile(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    long n;
    unsigned char* b;
    *outLen = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    b = (unsigned char*)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    *outLen = (size_t)n;
    fclose(f);
    return b;
}

static int Contains(const unsigned char* hay, size_t n, const void* needle, size_t m) {
    size_t i;
    if (m == 0) return 1;
    if (m > n) return 0;
    for (i = 0; i + m <= n; i++) if (memcmp(hay + i, needle, m) == 0) return 1;
    return 0;
}

static int ContainsStr(const unsigned char* hay, size_t n, const char* needle) {
    return Contains(hay, n, needle, strlen(needle));
}

static const unsigned char* FindBytes(const unsigned char* hay, size_t n, const char* needle) {
    size_t m = strlen(needle), i;
    if (m > n) return NULL;
    for (i = 0; i + m <= n; i++) if (memcmp(hay + i, needle, m) == 0) return hay + i;
    return NULL;
}

static int ContainsInt(const unsigned char* hay, size_t n, int v) {
    return Contains(hay, n, &v, sizeof(v));
}

static uint16_t Rd16(const unsigned char* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t Rd32(const unsigned char* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t CrcSlow(const unsigned char* d, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    int k;
    for (i = 0; i < n; i++) {
        c ^= d[i];
        for (k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
    }
    return c ^ 0xFFFFFFFFu;
}

static void ToHexLower(const unsigned char* in, size_t n, char* out) {
    static const char* hx = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        out[i * 2] = hx[in[i] >> 4];
        out[i * 2 + 1] = hx[in[i] & 15];
    }
    out[n * 2] = 0;
}

static int HexBytes(const char* hex, unsigned char* out, size_t cap, size_t* outLen) {
    size_t n, i;
    if (!hex) return -1;
    n = strlen(hex);
    if (n % 2 != 0 || n / 2 > cap) return -1;
    for (i = 0; i < n / 2; i++) {
        int hi, lo;
        char a = hex[i * 2], b = hex[i * 2 + 1];
        hi = (a >= '0' && a <= '9') ? a - '0' : (a >= 'a' && a <= 'f') ? a - 'a' + 10 : (a >= 'A' && a <= 'F') ? a - 'A' + 10 : -1;
        lo = (b >= '0' && b <= '9') ? b - '0' : (b >= 'a' && b <= 'f') ? b - 'a' + 10 : (b >= 'A' && b <= 'F') ? b - 'A' + 10 : -1;
        if (hi < 0 || lo < 0) return -1;
        out[i] = (unsigned char)((hi << 4) | lo);
    }
    if (outLen) *outLen = n / 2;
    return 0;
}

/* 测试侧独立 HMAC-SHA256（BCrypt），用于构造旧格式链夹具 */
static int TestHmacSha256Hex(const unsigned char* key, size_t keyLen, const char* msg, char outHex[65]) {
    BCRYPT_ALG_HANDLE hAlg = NULL;
    BCRYPT_HASH_HANDLE hHash = NULL;
    unsigned char digest[32];
    NTSTATUS st;
    static const char* hx = "0123456789abcdef";
    int i, rc = -1;
    st = BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, NULL, BCRYPT_ALG_HANDLE_HMAC_FLAG);
    if (st != 0) return -1;
    st = BCryptCreateHash(hAlg, &hHash, NULL, 0, (PUCHAR)key, (ULONG)keyLen, 0);
    if (st == 0) {
        st = BCryptHashData(hHash, (PUCHAR)msg, (ULONG)strlen(msg), 0);
        if (st == 0) st = BCryptFinishHash(hHash, digest, sizeof(digest), 0);
        if (st == 0) {
            for (i = 0; i < 32; i++) {
                outHex[i * 2] = hx[digest[i] >> 4];
                outHex[i * 2 + 1] = hx[digest[i] & 15];
            }
            outHex[64] = 0;
            rc = 0;
        }
    }
    if (hHash) BCryptDestroyHash(hHash);
    if (hAlg) BCryptCloseAlgorithmProvider(hAlg, 0);
    return rc;
}

/* 构造一条与 compliance.c 规范化算法一致的已签名记录并追加到 recs 数组 */
static void BuildSignedRecord(cJSON* recs, const unsigned char key[32], int seq, const char* prev,
                              const char* hashHex, const char* utc, const char* bj, const char* tsa,
                              char outRecordHash[65]) {
    char canon[512], recHash[65], macHex[65];
    cJSON* rec;
    cJSON* sig;
    snprintf(canon, sizeof(canon), "%s|%d|%s|%s|%s|%s", prev, seq, hashHex, utc, bj, tsa);
    ComplianceSha256Buffer(canon, strlen(canon), recHash);
    TestHmacSha256Hex(key, 32, canon, macHex);
    rec = cJSON_CreateObject();
    sig = cJSON_CreateObject();
    cJSON_AddStringToObject(rec, "type", "LOCAL_CHAINED_TIMESTAMP");
    cJSON_AddNumberToObject(rec, "seq", seq);
    cJSON_AddStringToObject(rec, "hash", hashHex);
    cJSON_AddStringToObject(rec, "utc", utc);
    cJSON_AddStringToObject(rec, "beijing", bj);
    cJSON_AddStringToObject(rec, "tsa", tsa);
    cJSON_AddStringToObject(rec, "prev_hash", prev);
    cJSON_AddStringToObject(rec, "record_hash", recHash);
    cJSON_AddStringToObject(rec, "mac", macHex);
    cJSON_AddStringToObject(sig, "alg", "HMAC-SHA256");
    cJSON_AddStringToObject(sig, "key_id", "local-chain-v1");
    cJSON_AddStringToObject(sig, "value", macHex);
    cJSON_AddItemToObject(rec, "signature", sig);
    cJSON_AddItemToArray(recs, rec);
    if (outRecordHash) strcpy(outRecordHash, recHash);
}

/* ---------------- 测试用 ZIP 解析与校验 ---------------- */
typedef struct {
    char* name;
    unsigned char* data;
    size_t len;
    uint32_t crc;
} ZEntry;

typedef struct {
    ZEntry* e;
    int n;
} ZipArchive;

static void ZipFree(ZipArchive* za) {
    int i;
    for (i = 0; i < za->n; i++) { free(za->e[i].name); free(za->e[i].data); }
    free(za->e);
    za->e = NULL;
    za->n = 0;
}

static ZEntry* ZipFind(ZipArchive* za, const char* name) {
    int i;
    for (i = 0; i < za->n; i++) if (!strcmp(za->e[i].name, name)) return &za->e[i];
    return NULL;
}

/* 严格校验 stored ZIP：EOCD -> 中央目录 -> 本地头，逐项验证 CRC 与数据长度 */
static int ZipLoadAndVerify(const char* path, ZipArchive* za, char* why, size_t whyCap) {
    unsigned char* z = NULL;
    size_t len = 0, pos, eocd = 0, cdOff, cdSize, p;
    int total, i, found = 0;
    memset(za, 0, sizeof(*za));
    z = TReadFile(path, &len);
    if (!z) { snprintf(why, whyCap, "无法读取文件"); return -1; }
    if (len < 22) { snprintf(why, whyCap, "文件过短"); free(z); return -1; }
    pos = len - 22;
    for (;;) {
        if (Rd32(z + pos) == 0x06054b50u) {
            unsigned commentLen = Rd16(z + pos + 20);
            if (pos + 22 + commentLen == len) { eocd = pos; found = 1; break; }
        }
        if (pos == 0) break;
        pos--;
    }
    if (!found) { snprintf(why, whyCap, "找不到 EOCD"); free(z); return -1; }
    total = Rd16(z + eocd + 10);
    cdSize = Rd32(z + eocd + 12);
    cdOff = Rd32(z + eocd + 16);
    if (cdOff + cdSize > eocd) { snprintf(why, whyCap, "中央目录越界"); free(z); return -1; }
    za->e = (ZEntry*)calloc((size_t)(total > 0 ? total : 1), sizeof(ZEntry));
    if (!za->e) { free(z); return -1; }
    za->n = 0;
    p = cdOff;
    for (i = 0; i < total; i++) {
        unsigned method, crc, compSize, uncompSize, nameLen, extraLen, commentLen, localOff, flags;
        unsigned lmethod, lcrc, lcomp, luncomp, lnameLen, lextraLen;
        const unsigned char* local;
        size_t dataOff, dataLen;
        char* name;
        if (p + 46 > len || Rd32(z + p) != 0x02014b50u) { snprintf(why, whyCap, "中央目录项 %d 签名错误", i); goto fail; }
        flags = Rd16(z + p + 8);
        method = Rd16(z + p + 10);
        crc = Rd32(z + p + 16);
        compSize = Rd32(z + p + 20);
        uncompSize = Rd32(z + p + 24);
        nameLen = Rd16(z + p + 28);
        extraLen = Rd16(z + p + 30);
        commentLen = Rd16(z + p + 32);
        localOff = Rd32(z + p + 42);
        if (p + 46 + nameLen + extraLen + commentLen > len) { snprintf(why, whyCap, "中央目录项 %d 越界", i); goto fail; }
        name = (char*)malloc(nameLen + 1);
        if (!name) goto fail;
        memcpy(name, z + p + 46, nameLen);
        name[nameLen] = 0;
        za->e[za->n].name = name;
        za->e[za->n].crc = crc;
        za->n++;
        if (flags != 0x0800u) { snprintf(why, whyCap, "%s 标志位非 UTF-8(%04X)", name, flags); goto fail; }
        if (method != 0 || compSize != uncompSize) { snprintf(why, whyCap, "%s 非 stored 或长度不一致", name); goto fail; }
        if (localOff + 30 > len) { snprintf(why, whyCap, "%s 本地头越界", name); goto fail; }
        local = z + localOff;
        if (Rd32(local) != 0x04034b50u) { snprintf(why, whyCap, "%s 本地头签名错误", name); goto fail; }
        lmethod = Rd16(local + 8);
        lcrc = Rd32(local + 14);
        lcomp = Rd32(local + 18);
        luncomp = Rd32(local + 22);
        lnameLen = Rd16(local + 26);
        lextraLen = Rd16(local + 28);
        dataOff = localOff + 30 + lnameLen + lextraLen;
        dataLen = compSize;
        if (dataOff + dataLen > len) { snprintf(why, whyCap, "%s 数据越界", name); goto fail; }
        if (lmethod != method || lcrc != crc || lcomp != compSize || luncomp != uncompSize || lnameLen != nameLen ||
            memcmp(local + 30, name, nameLen) != 0) { snprintf(why, whyCap, "%s 本地头与中央目录不一致", name); goto fail; }
        {
            uint32_t calc = CrcSlow(z + dataOff, dataLen);
            if (calc != crc) { snprintf(why, whyCap, "%s CRC32 校验失败 (%08X != %08X)", name, calc, crc); goto fail; }
        }
        za->e[za->n - 1].data = (unsigned char*)malloc(dataLen + 1);
        if (!za->e[za->n - 1].data) goto fail;
        memcpy(za->e[za->n - 1].data, z + dataOff, dataLen);
        za->e[za->n - 1].data[dataLen] = 0;
        za->e[za->n - 1].len = dataLen;
        p += 46 + nameLen + extraLen + commentLen;
    }
    if (p != cdOff + cdSize) { snprintf(why, whyCap, "中央目录长度不符"); goto fail; }
    free(z);
    return 0;
fail:
    ZipFree(za);
    free(z);
    return -1;
}

/* ================================================================== */
/* 1. 哈希与国密                                                       */
/* ================================================================== */
static void TestHashes(void) {
    char h[65], h2[65];
    char file[1024];
    printf("\n[1] SHA-256 / SM3\n");
    ComplianceSha256Buffer("abc", 3, h);
    CHECK(!strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "SHA-256(\"abc\") 标准向量");
    ComplianceSha256Buffer("", 0, h);
    CHECK(!strcmp(h, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"), "SHA-256(\"\") 标准向量");
    Sm3Hex((const unsigned char*)"abc", 3, h);
    CHECK(!strcmp(h, "66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0"), "SM3(\"abc\") 标准向量");
    {
        const char* abcd16 = "abcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcdabcd";
        Sm3Hex((const unsigned char*)abcd16, 64, h);
        CHECK(!strcmp(h, "debe9ff92275b8a138604889c18e5a4d6fdb70e5387e5765293dcba39c0c5732"), "SM3(\"abcd\"x16) 标准向量");
    }
    Sm3Hex((const unsigned char*)"", 0, h);
    CHECK(!strcmp(h, "1ab21d8355cfa17f8e61194831e81a8f22bec8c728fefb747ed035eb5082aa2b"), "SM3(\"\") 标准向量");

    /* 大文件流式读取 vs 内存哈希（跨多个 64KB 块与 SHA/SM3 填充边界） */
    {
        size_t big = 200003, i;
        unsigned char* data = (unsigned char*)malloc(big);
        char memSha[65], memSm3[65], fileSha[65], fileSm3[65];
        for (i = 0; i < big; i++) data[i] = (unsigned char)((i * 37u + 11u) & 0xFF);
        JoinPath(file, sizeof(file), TEST_OUT, "big.bin");
        CHECK(TWriteFile(file, data, big) == 0, "写入 200003 字节测试文件");
        ComplianceSha256Buffer(data, big, memSha);
        Sm3Hex(data, big, memSm3);
        CHECK(FileSha256Hex(file, fileSha) == 0 && !strcmp(fileSha, memSha), "FileSha256Hex 与内存 SHA-256 一致（大文件流式）");
        CHECK(FileSm3Hex(file, fileSm3) == 0 && !strcmp(fileSm3, memSm3), "FileSm3Hex 与内存 SM3 一致（大文件流式）");
        free(data);
    }
    JoinPath(file, sizeof(file), TEST_OUT, "abc.txt");
    TWriteFile(file, "abc", 3);
    CHECK(FileSha256Hex(file, h) == 0 && !strcmp(h, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"), "FileSha256Hex(\"abc\")");
    CHECK(FileSm3Hex(file, h2) == 0 && !strcmp(h2, "66c7f0f462eeedd9d1f2d46bdc10e4e24167c4875cf2f7a2297da02b8f4ba8e0"), "FileSm3Hex(\"abc\")");
    CHECK(FileSha256Hex("scripts\\__no_such_file__.bin", h) != 0, "不存在文件 FileSha256Hex 返回失败");
}

/* ================================================================== */
/* 2. Manifest                                                         */
/* ================================================================== */
static void TestManifest(void) {
    char f1[1024], f2[1024], f3[1024];
    const char* paths[2];
    char* json = NULL;
    char* report = NULL;
    cJSON* root;
    int rc;
    printf("\n[2] 证据哈希清单 Manifest\n");
    JoinPath(f1, sizeof(f1), TEST_OUT, "m1.txt");
    JoinPath(f2, sizeof(f2), TEST_OUT, "m2.bin");
    JoinPath(f3, sizeof(f3), TEST_OUT, "m3_extra.txt");
    TWriteFile(f1, "证据文件一：alpha evidence 001", strlen("证据文件一：alpha evidence 001"));
    {
        unsigned char bin[512];
        int i;
        for (i = 0; i < 512; i++) bin[i] = (unsigned char)((i * 13 + 7) & 0xFF);
        TWriteFile(f2, bin, sizeof(bin));
    }
    TWriteFile(f3, "extra", 5);
    paths[0] = f1; paths[1] = f2;
    rc = HashManifestBuild(paths, 2, &json);
    CHECK(rc == 0 && json != NULL, "HashManifestBuild 生成成功");
    root = json ? cJSON_Parse(json) : NULL;
    CHECK(root != NULL && cJSON_IsArray(cJSON_GetObjectItemCaseSensitive(root, "files")) &&
          cJSON_GetArraySize(cJSON_GetObjectItemCaseSensitive(root, "files")) == 2, "清单含 2 个文件条目");
    if (root) {
        cJSON* files = cJSON_GetObjectItemCaseSensitive(root, "files");
        cJSON* it = cJSON_GetArrayItem(files, 0);
        char sha[65], sm3[65];
        FileSha256Hex(f1, sha);
        FileSm3Hex(f1, sm3);
        CHECK(it && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sha256")), sha) &&
              !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sm3")), sm3), "清单条目 sha256/sm3 与文件实际哈希一致");
        CHECK(strlen(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "total_sha256"))) == 64 &&
              strlen(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "total_sm3"))) == 64, "清单含 64 位 total_sha256/total_sm3");
        cJSON_Delete(root);
    }
    rc = HashManifestVerify(json, paths, 2, &report);
    CHECK(rc == HASH_MANIFEST_OK && report != NULL, "Verify 未篡改清单 -> 通过");
    if (report) {
        cJSON* rep = cJSON_Parse(report);
        CHECK(rep && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rep, "ok")), "校验报告 ok=true");
        if (rep) cJSON_Delete(rep);
        free(report);
        report = NULL;
    }
    /* 篡改内容 */
    TWriteFile(f2, "tampered-content", 16);
    rc = HashManifestVerify(json, paths, 2, &report);
    CHECK(rc == HASH_MANIFEST_MISMATCH && report != NULL, "篡改文件内容 -> Verify 失败");
    if (report) {
        cJSON* rep = cJSON_Parse(report);
        cJSON* changed = rep ? cJSON_GetObjectItemCaseSensitive(rep, "changed") : NULL;
        CHECK(rep && cJSON_IsFalse(cJSON_GetObjectItemCaseSensitive(rep, "ok")) && changed && cJSON_GetArraySize(changed) == 1 &&
              strstr(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(cJSON_GetArrayItem(changed, 0), "path")), "m2.bin") != NULL,
              "报告定位变更文件 m2.bin");
        if (rep) cJSON_Delete(rep);
        free(report);
        report = NULL;
    }
    /* 恢复内容 */
    {
        unsigned char bin[512];
        int i;
        for (i = 0; i < 512; i++) bin[i] = (unsigned char)((i * 13 + 7) & 0xFF);
        TWriteFile(f2, bin, sizeof(bin));
    }
    CHECK(HashManifestVerify(json, paths, 2, &report) == HASH_MANIFEST_OK, "恢复内容后校验重新通过");
    free(report); report = NULL;
    /* 缺失文件 */
    DeleteFileA(f1);
    rc = HashManifestVerify(json, paths, 2, &report);
    CHECK(rc == HASH_MANIFEST_MISMATCH && report && strstr(report, "\"missing\"") && strstr(report, "m1.txt"), "删除文件 -> 报告 missing 并列出 m1.txt");
    free(report); report = NULL;
    TWriteFile(f1, "证据文件一：alpha evidence 001", strlen("证据文件一：alpha evidence 001"));
    /* 额外文件 */
    {
        const char* p3[3] = { f1, f2, f3 };
        rc = HashManifestVerify(json, p3, 3, &report);
        CHECK(rc == HASH_MANIFEST_MISMATCH && report && strstr(report, "\"extra\"") && strstr(report, "m3_extra.txt"), "清单外文件 -> 报告 extra");
        free(report); report = NULL;
    }
    /* 篡改清单总哈希 */
    root = cJSON_Parse(json);
    if (root) {
        cJSON* ts = cJSON_GetObjectItemCaseSensitive(root, "total_sha256");
        if (ts) {
            char zeros[65];
            memset(zeros, '0', 64); zeros[64] = 0;
            cJSON_SetValuestring(ts, zeros);
        }
        {
            char* bad = cJSON_Print(root);
            rc = HashManifestVerify(bad, paths, 2, &report);
            CHECK(rc == HASH_MANIFEST_MISMATCH && report && strstr(report, "manifest_total_ok") && strstr(report, "false"), "篡改清单 total_sha256 -> 检出总哈希不符");
            free(bad); free(report); report = NULL;
        }
        cJSON_Delete(root);
    }
    {
        const char* badp[2] = { f1, "scripts\\__missing_for_manifest__.bin" };
        char* j2 = NULL;
        CHECK(HashManifestBuild(badp, 2, &j2) != 0 && j2 == NULL, "清单构建遇到不存在文件 -> 失败且输出为空");
    }
    /* 非法 JSON */
    CHECK(HashManifestVerify("{not-json", paths, 2, &report) == HASH_MANIFEST_ERROR && report != NULL, "非法清单 JSON -> 返回 ERROR 与报告");
    free(report);
    free(json);
}

/* ================================================================== */
/* 3. 审计哈希链                                                       */
/* ================================================================== */
static void TestAuditChain(void) {
    AuditChainRow rows[4];
    char hashes[4][65], prevs[4][65];
    char prev[65];
    int i;
    AuditChainVerifyResult res;
    char* json = NULL;
    AuditChainRowList list;
    printf("\n[3] 审计哈希链\n");
    memset(rows, 0, sizeof(rows));
    strcpy(prev, "GENESIS");
    for (i = 0; i < 4; i++) {
        static const char* actors[4] = { "alice", "bob", "alice", "system" };
        static const char* actions[4] = { "LOGIN", "CASE_CREATE", "EVIDENCE_INGEST", "EXPORT" };
        static const char* resources[4] = { "session", "case", "evidence", "report" };
        static const char* rids[4] = { "s1", "c1", "e1", "r1" };
        static const char* ats[4] = { "2026-01-01T00:00:00Z", "2026-01-01T00:01:00Z", "2026-01-01T00:02:00Z", "2026-01-01T00:03:00Z" };
        static const char* details[4] = { "ok", "case=1", "sha=abc", "pdf+ofd" };
        rows[i].seq = i + 1;
        rows[i].actor = actors[i];
        rows[i].action = actions[i];
        rows[i].resource = resources[i];
        rows[i].resource_id = rids[i];
        rows[i].at = ats[i];
        rows[i].detail = details[i];
        strcpy(prevs[i], prev);
        rows[i].prev_hash = prevs[i];
        AuditChainComputeHash(rows[i].seq, rows[i].actor, rows[i].action, rows[i].resource, rows[i].resource_id,
                              rows[i].at, rows[i].detail, prev, hashes[i]);
        rows[i].hash = hashes[i];
        strcpy(prev, hashes[i]);
    }
    /* 规范化格式与 db.c Audit() 一致 */
    {
        char literal[512], expect[65];
        snprintf(literal, sizeof(literal), "%s|%d|%s|%s|%s|%s|%s|%s", "GENESIS", 1, "alice", "LOGIN", "session", "s1", "2026-01-01T00:00:00Z", "ok");
        ComplianceSha256Buffer(literal, strlen(literal), expect);
        CHECK(!strcmp(rows[0].hash, expect), "规范化串 \"prev|seq|actor|action|resource|id|at|detail\" 与 db.c 一致");
    }
    CHECK(AuditChainVerifyRows(rows, 4, &res) == 0 && res.ok == 1 && res.checked == 4 && strstr(res.message, "4"), "VerifyRows 链完整（4 条）");
    CHECK(AuditChainRowsToJson(rows, 4, &json) == 0 && json != NULL, "RowsToJson 序列化成功");
    CHECK(AuditChainVerifyJson(json, &res) == 0 && res.checked == 4, "VerifyJson 完整链通过");
    CHECK(AuditChainRowsFromJson(json, &list) == 0 && list.count == 4 && list.rows[2].seq == 3 && !strcmp(list.rows[2].action, "EVIDENCE_INGEST"), "RowsFromJson 反序列化字段正确");
    AuditChainRowListFree(&list);
    CHECK(AuditChainVerifyCallback((AuditRowCallback)NULL, NULL, &res) == -1, "空回调返回参数错误(-1)");
    /* 篡改中间记录 detail */
    {
        AuditChainRow bad[4];
        memcpy(bad, rows, sizeof(rows));
        bad[2].detail = "TAMPERED";
        CHECK(AuditChainVerifyRows(bad, 4, &res) == 1 && res.ok == 0 && res.broken_seq == 3 && res.broken_index == 2 && strstr(res.message, "断裂"), "篡改第 3 条 detail -> 断裂于 seq 3");
        CHECK(strlen(res.expected_hash) == 64 && strcmp(res.expected_hash, rows[2].hash) != 0, "断裂结果给出期望哈希");
        memcpy(bad, rows, sizeof(rows));
        bad[1].prev_hash = "0000000000000000000000000000000000000000000000000000000000000000";
        CHECK(AuditChainVerifyRows(bad, 4, &res) == 1 && res.broken_seq == 2 && strstr(res.message, "prev_hash"), "篡改 prev_hash -> 断裂于 seq 2");
    }
    /* JSON 篡改（修改 detail 后重新序列化，不更新 hash） */
    {
        AuditChainRow bad[4];
        char* badJson = NULL;
        memcpy(bad, rows, sizeof(rows));
        bad[1].detail = "changed-in-json";
        AuditChainRowsToJson(bad, 4, &badJson);
        CHECK(AuditChainVerifyJson(badJson, &res) == 1 && res.broken_seq == 2, "篡改 JSON 行内容 -> 校验失败");
        free(badJson);
    }
    free(json);
}

static AuditChainRow g_cbRows[4];
static int g_cbN;

static int TestRowProvider(void* ctx, int index, AuditChainRow* out) {
    (void)ctx;
    if (index >= g_cbN) return 0;
    *out = g_cbRows[index];
    return 1;
}

static void TestAuditCallbackCtx(void) {
    AuditChainRow rows[4];
    char hashes[4][65], prevs[4][65];
    char prev[65];
    int i;
    AuditChainVerifyResult res;
    printf("\n[3b] 审计哈希链回调式校验\n");
    memset(rows, 0, sizeof(rows));
    strcpy(prev, "GENESIS");
    for (i = 0; i < 4; i++) {
        static const char* actors[4] = { "alice", "bob", "alice", "system" };
        static const char* actions[4] = { "LOGIN", "CASE_CREATE", "EVIDENCE_INGEST", "EXPORT" };
        static const char* resources[4] = { "session", "case", "evidence", "report" };
        static const char* rids[4] = { "s1", "c1", "e1", "r1" };
        static const char* ats[4] = { "2026-01-01T00:00:00Z", "2026-01-01T00:01:00Z", "2026-01-01T00:02:00Z", "2026-01-01T00:03:00Z" };
        static const char* details[4] = { "ok", "case=1", "sha=abc", "pdf+ofd" };
        rows[i].seq = i + 1;
        rows[i].actor = actors[i];
        rows[i].action = actions[i];
        rows[i].resource = resources[i];
        rows[i].resource_id = rids[i];
        rows[i].at = ats[i];
        rows[i].detail = details[i];
        strcpy(prevs[i], prev);
        rows[i].prev_hash = prevs[i];
        AuditChainComputeHash(rows[i].seq, rows[i].actor, rows[i].action, rows[i].resource, rows[i].resource_id,
                              rows[i].at, rows[i].detail, prev, hashes[i]);
        rows[i].hash = hashes[i];
        strcpy(prev, hashes[i]);
    }
    memcpy(g_cbRows, rows, sizeof(rows));
    g_cbN = 4;
    CHECK(AuditChainVerifyCallback(TestRowProvider, NULL, &res) == 0 && res.checked == 4 && res.ok == 1, "VerifyCallback 完整链通过（4 条）");
    g_cbRows[1].detail = "provider-tampered";
    CHECK(AuditChainVerifyCallback(TestRowProvider, NULL, &res) == 1 && res.broken_seq == 2, "VerifyCallback 检出回调数据篡改（seq 2）");
}

/* ================================================================== */
/* 4. 时间戳                                                           */
/* ================================================================== */
static void TestTimestamp(void) {
    char chain[1024];
    char keyPath[1024];
    char* resp1 = NULL;
    char* resp2 = NULL;
    char* resp3 = NULL;
    char* verify = NULL;
    char hash1[65], hash2[65];
    cJSON* r1 = NULL;
    cJSON* r2 = NULL;
    printf("\n[4] 本地链式可信时间戳 / RFC3161 DER\n");
    JoinPath(chain, sizeof(chain), TEST_OUT, "tsa_chain.json");
    JoinPath(keyPath, sizeof(keyPath), TEST_OUT, "tsa_chain.key");
    DeleteFileA(chain);
    DeleteFileA(keyPath);
    _putenv_s("XIZHAO_TSA_CHAIN", chain);
    ComplianceSha256Buffer("evidence-one", 12, hash1);
    ComplianceSha256Buffer("evidence-two", 12, hash2);

    CHECK(TimeStampRequest(hash1, &resp1) == 0 && resp1 != NULL, "TimeStampRequest #1 成功");
    CHECK(TimeStampRequest(hash2, &resp2) == 0 && resp2 != NULL, "TimeStampRequest #2 成功");
    r1 = resp1 ? cJSON_Parse(resp1) : NULL;
    r2 = resp2 ? cJSON_Parse(resp2) : NULL;
    if (r1 && r2) {
        const char* rh1 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r1, "record_hash"));
        const char* utc = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r1, "utc"));
        const char* bj = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r1, "beijing"));
        cJSON* sig = cJSON_GetObjectItemCaseSensitive(r2, "signature");
        CHECK((int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(r1, "seq")) == 1 &&
              !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r1, "prev_hash")), "GENESIS"), "首条 seq=1 且 prev_hash=GENESIS");
        CHECK(rh1 && strlen(rh1) == 64 && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r1, "hash")), hash1), "记录含被存证哈希与 64 位 record_hash");
        CHECK(utc && strchr(utc, 'Z') && bj && strstr(bj, "+08:00"), "记录同时含 UTC 与北京时间(+08:00)");
        CHECK((int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(r2, "seq")) == 2 &&
              !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r2, "prev_hash")), rh1), "第二条 seq=2 且对前一条 record_hash 链接");
        CHECK(sig && !strcmp(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(sig, "alg")), "HMAC-SHA256") &&
              strlen(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(sig, "value"))) == 64, "含真实 HMAC-SHA256 签名结构");
    } else {
        CHECK(0, "时间戳响应 JSON 解析");
    }
    CHECK(TimeStampVerifyChain(chain, &verify) == 0 && verify != NULL, "TimeStampVerifyChain 完整链通过");
    if (verify) {
        cJSON* vr = cJSON_Parse(verify);
        const char* ks = vr ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(vr, "key_source")) : NULL;
        CHECK(vr && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(vr, "ok")) &&
              (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(vr, "checked")) == 2, "链校验报告 ok=true, checked=2");
        CHECK(ks && !strcmp(ks, "keyfile-dpapi"), "校验报告含 key_source=keyfile-dpapi（独立密钥）");
        if (vr) cJSON_Delete(vr);
        free(verify); verify = NULL;
    }
    /* 新格式：链文件不含 key 字段；独立密钥文件存在且为 DPAPI 加密；key_id 一致 */
    {
        size_t clen = 0, klen = 0;
        unsigned char* cdata = TReadFile(chain, &clen);
        unsigned char* kdata = TReadFile(keyPath, &klen);
        cJSON* croot = cdata ? cJSON_Parse((const char*)cdata) : NULL;
        CHECK(croot != NULL && cJSON_GetObjectItemCaseSensitive(croot, "key") == NULL &&
              !ContainsStr(cdata, clen, "\"key\""), "新格式链文件不含 key 字段");
        {
            const char* keyId = croot ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(croot, "key_id")) : NULL;
            CHECK(keyId && !strcmp(keyId, "local-chain-v1"), "链文件记录 key_id=local-chain-v1");
        }
        CHECK(kdata != NULL && klen >= 16 && memcmp(kdata, "XZTSKEY1", 8) == 0 &&
              kdata[8] == 1 && kdata[9] == 1, "独立密钥文件 tsa_chain.key 存在且为 DPAPI 加密格式");
        if (croot) {
            const char* kv = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(croot, "key"));
            CHECK(kv == NULL, "链文件对象无 key 成员");
            cJSON_Delete(croot);
        }
        free(cdata);
        free(kdata);
    }
    /* 篡改链文件 */
    {
        size_t clen = 0;
        unsigned char* cdata = TReadFile(chain, &clen);
        cJSON* croot = cdata ? cJSON_Parse((const char*)cdata) : NULL;
        if (croot) {
            cJSON* recs = cJSON_GetObjectItemCaseSensitive(croot, "records");
            cJSON* rec0 = cJSON_GetArrayItem(recs, 0);
            cJSON* h = cJSON_GetObjectItemCaseSensitive(rec0, "hash");
            cJSON_SetValuestring(h, hash2);
            {
                char* bad = cJSON_Print(croot);
                TWriteFile(chain, bad, strlen(bad));
                free(bad);
            }
            cJSON_Delete(croot);
        }
        free(cdata);
        CHECK(TimeStampVerifyChain(chain, &verify) == 1 && verify && strstr(verify, "\"ok\":\tfalse"), "篡改链文件 -> VerifyChain 失败");
        free(verify); verify = NULL;
        CHECK(TimeStampRequest(hash1, &resp3) != 0 && resp3 == NULL, "链被篡改后拒绝追加新时间戳");
        CHECK(TimeStampLastError()[0] != 0, "拒绝追加时 TimeStampLastError 给出明确原因");
    }
    free(resp1); free(resp2); free(resp3);
    if (r1) cJSON_Delete(r1);
    if (r2) cJSON_Delete(r2);

    /* RFC 3161 TimeStampReq DER */
    {
        unsigned char* der = NULL;
        int dlen = 0;
        unsigned char digest[32];
        size_t i;
        int oidOk = 0, digestOk = 0;
        for (i = 0; i < 32; i++) {
            unsigned v = 0;
            sscanf(hash1 + i * 2, "%2x", &v);
            digest[i] = (unsigned char)v;
        }
        CHECK(TsrRequestBuild(hash1, &der, &dlen) == 0 && der && dlen > 50, "TsrRequestBuild 生成 DER");
        if (der) {
            static const unsigned char oid[11] = { 0x06, 0x09, 0x60, 0x86, 0x48, 0x01, 0x65, 0x03, 0x04, 0x02, 0x01 };
            unsigned char octet[34];
            octet[0] = 0x04; octet[1] = 0x20; memcpy(octet + 2, digest, 32);
            oidOk = Contains(der, (size_t)dlen, oid, sizeof(oid));
            digestOk = Contains(der, (size_t)dlen, octet, sizeof(octet));
            CHECK(der[0] == 0x30 && der[1] == (unsigned char)(dlen - 2) && oidOk, "TimeStampReq: SEQUENCE + SHA-256 OID");
            CHECK(digestOk, "TimeStampReq: 含 32 字节 messageImprint 哈希");
            free(der);
        }
        CHECK(TsrRequestBuild("not-a-hash", &der, &dlen) != 0, "TsrRequestBuild 非法哈希返回失败");
    }
    /* TimeStampResp 最小解析（构造合法 DER） */
    {
        static const unsigned char respOk[] = { 0x30, 0x0c, 0x30, 0x03, 0x02, 0x01, 0x00, 0x30, 0x05, 0x02, 0x01, 0x00, 0x05, 0x00 };
        static const unsigned char respReject[] = { 0x30, 0x05, 0x30, 0x03, 0x02, 0x01, 0x02 };
        static const unsigned char badDer[] = { 0x30, 0x7f, 0x00 };
        int status = -1;
        char* tok = NULL;
        CHECK(TsrResponseParse(respOk, sizeof(respOk), &status, &tok) == 0 && status == 0 && tok && !strncmp(tok, "3005", 4), "TimeStampResp 解析 status=0 并提取 token");
        free(tok); tok = NULL;
        CHECK(TsrResponseParse(respReject, sizeof(respReject), &status, &tok) == 0 && status == 2 && tok == NULL, "TimeStampResp 解析拒绝状态 status=2 且无 token");
        CHECK(TsrResponseParse(badDer, sizeof(badDer), &status, &tok) == -1, "TimeStampResp 非法 DER 返回失败");
    }
}

/* ================================================================== */
/* 4b. 时间戳密钥分离：旧格式迁移 / 密钥缺失拒绝 / 明文旧密钥兼容 / 默认路径 */
/* ================================================================== */
static void TestTimestampKeySecurity(void) {
    char dir[1024], dir2[1024], chainPath[1200], keyPath[1200];
    char hashA[65], hashB[65], recHash1[65];
    unsigned char key[32], key2[32];
    char keyHex[65], key2Hex[65];
    char* resp = NULL;
    char* report = NULL;
    int i, rc;
    printf("\n[4b] 时间戳 HMAC 密钥分离：迁移 / 缺失拒绝 / 兼容 / 默认路径\n");
    ComplianceSha256Buffer("legacy-evidence-one", strlen("legacy-evidence-one"), hashA);
    ComplianceSha256Buffer("legacy-evidence-two", strlen("legacy-evidence-two"), hashB);
    for (i = 0; i < 32; i++) key[i] = (unsigned char)(0x10 + i);
    for (i = 0; i < 32; i++) key2[i] = (unsigned char)(0xA0 + i);
    ToHexLower(key, 32, keyHex);
    ToHexLower(key2, 32, key2Hex);

    /* --- 旧格式迁移：链文件含内嵌 key，验证时应迁移 key 到 tsa_chain.key 并重写链 --- */
    JoinPath(dir, sizeof(dir), TEST_OUT, "legacy");
    RemoveTreeA(dir);
    MakeDir(dir);
    JoinPath(chainPath, sizeof(chainPath), dir, "tsa_chain.json");
    JoinPath(keyPath, sizeof(keyPath), dir, "tsa_chain.key");
    {
        cJSON* root = cJSON_CreateObject();
        cJSON* recs = cJSON_CreateArray();
        cJSON_AddNumberToObject(root, "version", 1);
        cJSON_AddStringToObject(root, "key", keyHex);
        cJSON_AddStringToObject(root, "key_id", "local-chain-v1");
        BuildSignedRecord(recs, key, 1, "GENESIS", hashA, "2026-01-02T03:04:05Z",
                          "2026-01-02T11:04:05+08:00", "XizhaoLocalTSA", recHash1);
        cJSON_AddItemToObject(root, "records", recs);
        {
            char* js = cJSON_Print(root);
            CHECK(js && TWriteFile(chainPath, js, strlen(js)) == 0, "构造旧格式链文件（含内嵌 key）");
            free(js);
        }
        cJSON_Delete(root);
    }
    DeleteFileA(keyPath);
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc == 0 && report != NULL, "旧格式链（内嵌 key）VerifyChain 通过");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        const char* ks = rj ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(rj, "key_source")) : NULL;
        CHECK(ks && !strcmp(ks, "chain-migrated"), "迁移校验报告 key_source=chain-migrated");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }
    {
        size_t klen = 0, clen = 0;
        unsigned char* kd = TReadFile(keyPath, &klen);
        unsigned char* cd = TReadFile(chainPath, &clen);
        cJSON* cr = cd ? cJSON_Parse((const char*)cd) : NULL;
        CHECK(kd != NULL && klen >= 16 && memcmp(kd, "XZTSKEY1", 8) == 0 && kd[9] == 1,
              "迁移后独立密钥文件已生成（DPAPI 加密）");
        CHECK(cr != NULL && cJSON_GetObjectItemCaseSensitive(cr, "key") == NULL &&
              !ContainsStr(cd, clen, "\"key\""), "迁移后链文件已去掉 key 字段");
        if (cr) {
            cJSON* recs = cJSON_GetObjectItemCaseSensitive(cr, "records");
            cJSON* r0 = recs ? cJSON_GetArrayItem(recs, 0) : NULL;
            const char* rh = r0 ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(r0, "record_hash")) : NULL;
            CHECK(recs && cJSON_GetArraySize(recs) == 1 && rh && !strcmp(rh, recHash1),
                  "迁移保留原 records 与 record_hash");
            cJSON_Delete(cr);
        }
        free(kd); free(cd);
    }
    /* 迁移后的链应可使用独立密钥继续追加并校验 */
    _putenv_s("XIZHAO_TSA_CHAIN", chainPath);
    resp = NULL;
    CHECK(TimeStampRequest(hashB, &resp) == 0 && resp != NULL, "迁移后链可继续追加新时间戳");
    free(resp); resp = NULL;
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc == 0 && report != NULL, "迁移并追加后链仍通过校验");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        CHECK(rj && (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(rj, "checked")) == 2,
              "迁移链追加后 checked=2");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }

    /* --- 密钥文件缺失但链存在：拒绝追加、不静默换新密钥 --- */
    JoinPath(dir2, sizeof(dir2), TEST_OUT, "missing_key");
    RemoveTreeA(dir2);
    MakeDir(dir2);
    {
        size_t clen = 0, clenAfter = 0;
        unsigned char* cd = TReadFile(chainPath, &clen);
        char dstChain[1200], mkey[1200];
        JoinPath(dstChain, sizeof(dstChain), dir2, "tsa_chain.json");
        JoinPath(mkey, sizeof(mkey), dir2, "tsa_chain.key");
        CHECK(cd != NULL && TWriteFile(dstChain, cd, clen) == 0, "复制无 key 字段链到无密钥目录");
        _putenv_s("XIZHAO_TSA_CHAIN", dstChain);
        resp = NULL;
        rc = TimeStampRequest(hashA, &resp);
        CHECK(rc != 0 && resp == NULL, "密钥文件缺失 -> 拒绝追加且无响应");
        CHECK(strstr(TimeStampLastError(), "密钥") != NULL, "密钥缺失错误信息明确提及密钥");
        {
            size_t kl2 = 0;
            unsigned char* kd2 = TReadFile(mkey, &kl2);
            CHECK(kd2 == NULL, "拒绝追加时不静默生成新密钥文件");
            free(kd2);
        }
        {
            unsigned char* cdAfter = TReadFile(dstChain, &clenAfter);
            CHECK(cdAfter != NULL && clenAfter == clen && memcmp(cdAfter, cd, clen) == 0,
                  "拒绝追加时链文件保持原样");
            free(cdAfter);
        }
        free(cd);
        report = NULL;
        rc = TimeStampVerifyChain(dstChain, &report);
        CHECK(rc != 0 && report != NULL, "密钥缺失时 VerifyChain 返回失败");
        if (report) {
            cJSON* rj = cJSON_Parse(report);
            cJSON* ok = rj ? cJSON_GetObjectItemCaseSensitive(rj, "ok") : NULL;
            const char* ks = rj ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(rj, "key_source")) : NULL;
            CHECK(ok && cJSON_IsFalse(ok) && ks && !strcmp(ks, "missing"),
                  "密钥缺失报告 ok=false 且 key_source=missing");
            if (rj) cJSON_Delete(rj);
            free(report); report = NULL;
        }
    }

    /* --- 未加密旧式明文密钥文件兼容 --- */
    JoinPath(dir, sizeof(dir), TEST_OUT, "plain_key");
    RemoveTreeA(dir);
    MakeDir(dir);
    JoinPath(chainPath, sizeof(chainPath), dir, "tsa_chain.json");
    JoinPath(keyPath, sizeof(keyPath), dir, "tsa_chain.key");
    TWriteFile(keyPath, key2Hex, strlen(key2Hex));
    {
        cJSON* root = cJSON_CreateObject();
        cJSON* recs = cJSON_CreateArray();
        cJSON_AddNumberToObject(root, "version", 1);
        cJSON_AddStringToObject(root, "key_id", "local-chain-v1");
        BuildSignedRecord(recs, key2, 1, "GENESIS", hashA, "2026-01-03T03:04:05Z",
                          "2026-01-03T11:04:05+08:00", "XizhaoLocalTSA", recHash1);
        cJSON_AddItemToObject(root, "records", recs);
        {
            char* js = cJSON_Print(root);
            CHECK(js && TWriteFile(chainPath, js, strlen(js)) == 0, "构造明文密钥 + 对应链文件");
            free(js);
        }
        cJSON_Delete(root);
    }
    /* 生产默认拒绝明文旧密钥文件 */
    report = NULL;
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc != 0 && report != NULL, "默认拒绝未加密明文密钥文件");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        cJSON* ok = rj ? cJSON_GetObjectItemCaseSensitive(rj, "ok") : NULL;
        CHECK(ok && cJSON_IsFalse(ok), "明文密钥默认拒绝报告 ok=false");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }
    /* 显式兼容开关：读取并立即迁移为 DPAPI 后重写 */
    _putenv_s("XIZHAO_ALLOW_PLAIN_TSKEY", "1");
    report = NULL;
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc == 0 && report != NULL, "显式开关下明文旧密钥读取成功并自动迁移");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        const char* ks = rj ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(rj, "key_source")) : NULL;
        CHECK(ks && !strcmp(ks, "keyfile-plaintext"), "明文旧密钥报告 key_source=keyfile-plaintext（迁移成功）");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }
    {
        size_t klen2 = 0;
        unsigned char* kd2 = TReadFile(keyPath, &klen2);
        CHECK(kd2 != NULL && klen2 >= 16 && memcmp(kd2, "XZTSKEY1", 8) == 0 && kd2[9] == 1,
              "兼容读取后密钥文件已立即重写为 DPAPI 加密格式");
        free(kd2);
    }
    _putenv_s("XIZHAO_ALLOW_PLAIN_TSKEY", "");
    /* 迁移后即使关闭兼容开关仍可正常校验 */
    report = NULL;
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc == 0 && report != NULL, "迁移为 DPAPI 后关闭开关校验通过");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        const char* ks = rj ? cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(rj, "key_source")) : NULL;
        CHECK(ks && !strcmp(ks, "keyfile-dpapi"), "迁移后报告 key_source=keyfile-dpapi");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }
    /* 密钥文件内容被破坏（解密/格式失败）应明确失败而非换新密钥 */
    TWriteFile(keyPath, "not-a-valid-key-file", 20);
    report = NULL;
    rc = TimeStampVerifyChain(chainPath, &report);
    CHECK(rc != 0 && report != NULL, "密钥文件损坏 -> VerifyChain 明确失败");
    if (report) {
        cJSON* rj = cJSON_Parse(report);
        cJSON* ok = rj ? cJSON_GetObjectItemCaseSensitive(rj, "ok") : NULL;
        CHECK(ok && cJSON_IsFalse(ok), "密钥损坏报告 ok=false");
        if (rj) cJSON_Delete(rj);
        free(report); report = NULL;
    }

    /* --- 默认路径：无 XIZHAO_TSA_CHAIN 时基于 exe 目录 data\tsa_chain.json --- */
    {
        char saved[1200];
        const char* old = getenv("XIZHAO_TSA_CHAIN");
        char exeA[1024], exeDir[1024], dataDir[1200], defChain[1200], defKey[1200];
        DWORD n;
        snprintf(saved, sizeof(saved), "%s", old ? old : "");
        n = GetModuleFileNameA(NULL, exeA, (DWORD)sizeof(exeA));
        if (n > 0 && n < sizeof(exeA)) {
            char* slash = strrchr(exeA, '\\');
            char* slash2 = strrchr(exeA, '/');
            if (slash2 && (!slash || slash2 > slash)) slash = slash2;
            if (slash) *slash = 0;
            snprintf(exeDir, sizeof(exeDir), "%s", exeA);
            snprintf(dataDir, sizeof(dataDir), "%s\\data", exeDir);
            snprintf(defChain, sizeof(defChain), "%s\\tsa_chain.json", dataDir);
            snprintf(defKey, sizeof(defKey), "%s\\tsa_chain.key", dataDir);
            DeleteFileA(defChain);
            DeleteFileA(defKey);
            _putenv_s("XIZHAO_TSA_CHAIN", "");
            resp = NULL;
            CHECK(TimeStampRequest(hashA, &resp) == 0 && resp != NULL,
                  "默认链路径基于 exe 目录（默认 XIZHAO_TSA_CHAIN 为空）TimeStampRequest 成功");
            free(resp); resp = NULL;
            {
                size_t l1 = 0, l2 = 0;
                unsigned char* d1 = TReadFile(defChain, &l1);
                unsigned char* d2 = TReadFile(defKey, &l2);
                CHECK(d1 != NULL && l1 > 0 && d2 != NULL && l2 >= 16,
                      "默认路径在 <exe目录>\\data 下生成链与独立密钥文件");
                free(d1); free(d2);
            }
            report = NULL;
            rc = TimeStampVerifyChain(NULL, &report);
            CHECK(rc == 0 && report != NULL, "默认路径 TimeStampVerifyChain(NULL) 通过");
            free(report); report = NULL;
            DeleteFileA(defChain);
            DeleteFileA(defKey);
            RemoveDirectoryA(dataDir);
            _putenv_s("XIZHAO_TSA_CHAIN", saved);
        } else {
            CHECK(0, "GetModuleFileNameA 获取测试 exe 路径");
        }
    }
    _putenv_s("XIZHAO_TSA_CHAIN", "");
}

/* ================================================================== */
/* 5. OFD                                                              */
/* ================================================================== */
static const unsigned char TINY_PNG[] = {
    0x89,0x50,0x4E,0x47,0x0D,0x0A,0x1A,0x0A,0x00,0x00,0x00,0x0D,0x49,0x48,0x44,0x52,
    0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x01,0x08,0x06,0x00,0x00,0x00,0x1F,0x15,0xC4,
    0x89,0x00,0x00,0x00,0x0D,0x49,0x44,0x41,0x54,0x78,0xDA,0x63,0xFC,0xFF,0x9F,0xA1,
    0x1E,0x00,0x07,0x82,0x02,0x7F,0x3F,0x35,0xAF,0x59,0x00,0x00,0x00,0x00,0x49,0x45,
    0x4E,0x44,0xAE,0x42,0x60,0x82
};

static void TestOfd(void) {
    char ofdPath[1024], noImgPath[1024];
    char body[8192];
    size_t off = 0;
    char* err = NULL;
    ZipArchive za;
    char why[256];
    ZEntry* e;
    int i;
    printf("\n[5] OFD 导出（自实现 stored ZIP/CRC32）\n");
    JoinPath(ofdPath, sizeof(ofdPath), TEST_OUT, "sample.ofd");
    snprintf(body, sizeof(body), "本报告用于验证证据合规链 OFD 导出功能：包含中文正文、ASCII text 与自动折行。\n");
    for (i = 0; i < 46; i++) {
        off = strlen(body);
        snprintf(body + off, sizeof(body) - off, "第 %02d 行：证据编号 EVD-2026-%04d，SHA-256 与 SM3 双重校验值已记录于清单，本行较长用于测试自动折行与分页能力。\n", i + 1, i + 1);
    }
    CHECK(OfdExport(ofdPath, "证据合规链测试报告", body, TINY_PNG, (int)sizeof(TINY_PNG), &err) == 0 && err == NULL, "OfdExport（含 PNG 图片）成功");
    if (err) { printf("    err=%s\n", err); free(err); err = NULL; }
    why[0] = 0;
    CHECK(ZipLoadAndVerify(ofdPath, &za, why, sizeof(why)) == 0, "测试侧 ZIP 解析：EOCD/中央目录/本地头/CRC32 全部通过");
    if (why[0]) printf("    zip why=%s\n", why);
    CHECK(za.n >= 7, "ZIP 条目数 >= 7（XML + 多页 Content + 图片）");
    CHECK(ZipFind(&za, "OFD.xml") != NULL && ZipFind(&za, "Doc_0/Document.xml") != NULL &&
          ZipFind(&za, "Doc_0/PublicRes.xml") != NULL && ZipFind(&za, "Doc_0/DocumentRes.xml") != NULL, "包含 OFD.xml / Document.xml / PublicRes.xml / DocumentRes.xml");
    e = ZipFind(&za, "OFD.xml");
    CHECK(e && ContainsStr(e->data, e->len, "<ofd:DocRoot>Doc_0/Document.xml</ofd:DocRoot>") && ContainsStr(e->data, e->len, "证据合规链测试报告"), "OFD.xml 指向 Doc_0/Document.xml 且含中文标题");
    e = ZipFind(&za, "Doc_0/Document.xml");
    CHECK(e && ContainsStr(e->data, e->len, "<ofd:PhysicalBox>0 0 210 297</ofd:PhysicalBox>") &&
          ContainsStr(e->data, e->len, "BaseLoc=\"Pages/Page_0/Content.xml\"") &&
          ContainsStr(e->data, e->len, "BaseLoc=\"Pages/Page_1/Content.xml\""), "Document.xml 含物理页面尺寸与多页引用");
    e = ZipFind(&za, "Doc_0/Pages/Page_0/Content.xml");
    CHECK(e && ContainsStr(e->data, e->len, "<ofd:TextObject") && ContainsStr(e->data, e->len, "<ofd:TextCode") &&
          ContainsStr(e->data, e->len, "证据合规链测试报告") && ContainsStr(e->data, e->len, "<ofd:ImageObject") &&
          ContainsStr(e->data, e->len, "ResourceID=\"3\"") && ContainsStr(e->data, e->len, "CTM="), "Page_0/Content.xml 含文本对象、中文标题与图片对象");
    CHECK(ZipFind(&za, "Doc_0/Pages/Page_1/Content.xml") != NULL, "生成 Page_1/Content.xml（自动分页）");
    e = ZipFind(&za, "Doc_0/DocumentRes.xml");
    CHECK(e && ContainsStr(e->data, e->len, "Type=\"Image\"") && ContainsStr(e->data, e->len, "MediaFile=\"Image_0.png\""), "DocumentRes.xml 声明图片资源");
    e = ZipFind(&za, "Doc_0/Res/Image_0.png");
    CHECK(e && e->len == sizeof(TINY_PNG) && memcmp(e->data, TINY_PNG, sizeof(TINY_PNG)) == 0, "Res/Image_0.png 字节与输入 PNG 完全一致");
    {
        const char* p = ZipFind(&za, "OFD.xml") ? (const char*)ZipFind(&za, "OFD.xml")->data : NULL;
        CHECK(p && strstr(p, "<ofd:OFD") != NULL, "OFD.xml 根元素命名空间正确");
    }
    ZipFree(&za);

    /* 无图片 + 单行正文 */
    JoinPath(noImgPath, sizeof(noImgPath), TEST_OUT, "noimg.ofd");
    CHECK(OfdExport(noImgPath, "无图文档", "单行正文测试。", NULL, 0, &err) == 0 && err == NULL, "OfdExport（无图片、短正文）成功");
    why[0] = 0;
    CHECK(ZipLoadAndVerify(noImgPath, &za, why, sizeof(why)) == 0 && ZipFind(&za, "Doc_0/Pages/Page_0/Content.xml") != NULL &&
          ZipFind(&za, "Doc_0/Res/Image_0.png") == NULL, "无图 OFD：ZIP/CRC 有效且不含图片资源");
    ZipFree(&za);
    err = NULL;
    CHECK(OfdExport(noImgPath, "坏图", "x", (const unsigned char*)"notpng", 6, &err) != 0 && err != NULL, "非法 PNG 被拒绝并返回错误信息");
    free(err);
}

/* ================================================================== */
/* 6. PDF/A                                                            */
/* ================================================================== */
static int CheckStartXref(const unsigned char* data, size_t len) {
    size_t i;
    for (i = len >= 10 ? len - 10 : 0; i-- > 0;) {
        if (i + 10 <= len && memcmp(data + i, "startxref\n", 10) == 0) {
            size_t off = (size_t)strtoull((const char*)data + i + 10, NULL, 10);
            return off < len && memcmp(data + off, "xref", 4) == 0;
        }
    }
    return 0;
}

static void TestPdf(void) {
    char pdfPath[1024], pdf1Path[1024];
    char body[8192];
    char* err = NULL;
    unsigned char* data = NULL;
    size_t len = 0, off = 0;
    int i;
    printf("\n[6] PDF/A-1b 风格中文 PDF 导出\n");
    JoinPath(pdfPath, sizeof(pdfPath), TEST_OUT, "sample_pdfa.pdf");
    snprintf(body, sizeof(body), "本文件由犀照证据合规链模块生成，用于验证中文 PDF/A 风格导出与 TrueType 字体嵌入。\n");
    for (i = 0; i < 70; i++) {
        off = strlen(body);
        snprintf(body + off, sizeof(body) - off, "第 %02d 段：证据材料编号 EVD-2026-%04d；校验算法包括 SHA-256 与 SM3（GB/T 32905），导出格式包括 OFD 与 PDF/A，Case No. 2026-001。\n", i + 1, i + 1);
    }
    CHECK(PdfAExport(pdfPath, "证据合规链测试报告", body, &err) == 0 && err == NULL, "PdfAExport 成功");
    if (err) { printf("    err=%s\n", err); free(err); err = NULL; }
    data = TReadFile(pdfPath, &len);
    CHECK(data != NULL && len > 1000000, "PDF 文件已生成且体积合理（含嵌入字体）");
    if (!data) return;
    CHECK(len > 8 && memcmp(data, "%PDF-1.4", 8) == 0, "文件头 %PDF-1.4");
    CHECK(ContainsStr(data, len, "/Type /Catalog") && ContainsStr(data, len, "/Type /Pages"), "含 Catalog 与 Pages 对象");
    CHECK(ContainsStr(data, len, "/Metadata") && ContainsStr(data, len, "/Type /Metadata /Subtype /XML"), "含 XMP Metadata 流");
    CHECK(ContainsStr(data, len, "<pdfaid:part>1</pdfaid:part>") && ContainsStr(data, len, "<pdfaid:conformance>B</pdfaid:conformance>"),
          "XMP 含 pdfaid:part=1 与 conformance=B");
    CHECK(ContainsStr(data, len, "/OutputIntents [5 0 R]") && ContainsStr(data, len, "/GTS_PDFA1") &&
          ContainsStr(data, len, "sRGB IEC61966-2.1") && ContainsStr(data, len, "/DestOutputProfile 6 0 R"), "含 OutputIntent sRGB + DestOutputProfile");
    CHECK(ContainsStr(data, len, "/Subtype /Type0") && ContainsStr(data, len, "/Encoding /Identity-H"), "字体为 Type0 + Identity-H");
    CHECK(ContainsStr(data, len, "/Subtype /CIDFontType2") && ContainsStr(data, len, "/CIDToGIDMap /Identity") && ContainsStr(data, len, "/W ["), "CIDFontType2 + CIDToGIDMap + Widths");
    CHECK(ContainsStr(data, len, "/ToUnicode 11 0 R") && ContainsStr(data, len, "beginbfchar") && ContainsStr(data, len, "/CIDInit /ProcSet"), "含 ToUnicode CMap（bfchar）");
    CHECK(ContainsStr(data, len, "/FontFile2 10 0 R") && ContainsStr(data, len, "/Length1 "), "FontDescriptor 引用 FontFile2 且含 /Length1");
    CHECK(ContainsStr(data, len, "/Title <FEFF8BC1636E") && ContainsStr(data, len, "/Producer"), "DocumentInfo 含 UTF-16BE 中文标题与 Producer");
    CHECK(ContainsStr(data, len, "/CreationDate (D:") && ContainsStr(data, len, "+08'00')"), "DocumentInfo 含北京时间日期");
    {
        const unsigned char* p = FindBytes(data, len, "/Type /Pages /Count ");
        CHECK(p && atoi((const char*)p + 20) >= 2, "自动分页：Pages /Count >= 2");
        p = FindBytes(data, len, "/Length1 ");
        if (p) {
            const unsigned char* q;
            long l1 = atol((const char*)p + 9);
            q = FindBytes(p, len - (size_t)(p - data), "stream\n");
            CHECK(l1 > 1000000 && q && memcmp(q + 7, "\x00\x01\x00\x00", 4) == 0, "FontFile2 内为完整 TrueType 字体数据（长度>1MB 且 sfnt 头正确）");
        } else CHECK(0, "找到 /Length1");
    }
    CHECK(CheckStartXref(data, len) && ContainsStr(data + (len > 20 ? len - 20 : 0), len > 20 ? 20 : len, "%%EOF"), "startxref 指向 xref 且以 %%EOF 结束");
    CHECK(ContainsStr(data, len, "/ID [<") && ContainsStr(data, len, "/Size "), "trailer 含 /Size 与文件 /ID");
    free(data);

    /* 单页短文本 */
    JoinPath(pdf1Path, sizeof(pdf1Path), TEST_OUT, "short.pdf");
    CHECK(PdfAExport(pdf1Path, "短文档", "只有一行正文。", &err) == 0 && err == NULL, "PdfAExport（单页短文本）成功");
    data = TReadFile(pdf1Path, &len);
    if (data) {
        const unsigned char* p = FindBytes(data, len, "/Type /Pages /Count ");
        CHECK(p && atoi((const char*)p + 20) == 1 && CheckStartXref(data, len), "单页 PDF：/Count 1 且 xref 正确");
        free(data);
    } else CHECK(0, "读取短 PDF");
}

/* ================================================================== */
/* 7. 卷宗目录                                                         */
/* ================================================================== */
static int WriteFileWide(const wchar_t* path, const void* data, size_t len) {
    HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD wrote = 0;
    if (h == INVALID_HANDLE_VALUE) return -1;
    if (len && (!WriteFile(h, data, (DWORD)len, &wrote, NULL) || wrote != len)) { CloseHandle(h); return -1; }
    CloseHandle(h);
    return 0;
}

static void TestCaseBundle(void) {
    char caseDir[1024], subDir[1024], bundleDir[1024], f[1024], outFile[1200];
    char* manifest = NULL;
    cJSON* root = NULL;
    size_t len = 0;
    unsigned char* data = NULL;
    ZipArchive za;
    char why[256];
    int i;
    printf("\n[7] 卷宗目录生成\n");
    JoinPath(caseDir, sizeof(caseDir), TEST_OUT, "case_src");
    MakeDir(caseDir);
    JoinPath(subDir, sizeof(subDir), caseDir, "sub");
    MakeDir(subDir);
    JoinPath(bundleDir, sizeof(bundleDir), TEST_OUT, "case_bundle");
    JoinPath(f, sizeof(f), caseDir, "alpha.txt");
    TWriteFile(f, "alpha evidence file", 19);
    JoinPath(f, sizeof(f), subDir, "beta.bin");
    {
        unsigned char bin[300];
        int k;
        for (k = 0; k < 300; k++) bin[k] = (unsigned char)(k * 7 + 3);
        TWriteFile(f, bin, sizeof(bin));
    }
    {
        wchar_t wf[2048];
        const char* content = "讯问笔录：证人陈述与现场核对记录。";
        MultiByteToWideChar(CP_UTF8, 0, caseDir, -1, wf, 2048);
        wcscat(wf, L"\\讯问笔录.txt");
        WriteFileWide(wf, content, strlen(content));
    }
    CHECK(CaseBundleGenerate(caseDir, bundleDir, &manifest) == 0 && manifest != NULL, "CaseBundleGenerate 成功");
    root = manifest ? cJSON_Parse(manifest) : NULL;
    CHECK(root && (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(root, "count")) == 3, "卷宗清单 count=3");
    if (root) {
        cJSON* items = cJSON_GetObjectItemCaseSensitive(root, "items");
        const char* totSha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(root, "total_sha256"));
        CHECK(items && cJSON_GetArraySize(items) == 3 && totSha && strlen(totSha) == 64, "含 3 个编号条目与 total_sha256");
        CHECK(ContainsStr((const unsigned char*)manifest, strlen(manifest), "讯问笔录.txt"), "UTF-8 中文文件名正确写入清单");
        for (i = 0; items && i < cJSON_GetArraySize(items); i++) {
            cJSON* it = cJSON_GetArrayItem(items, i);
            const char* dest = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "dest"));
            const char* esha = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sha256"));
            const char* esm3 = cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(it, "sm3"));
            char sha[65], sm3[65];
            int no = (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(it, "no"));
            CHECK(no == i + 1 && dest && !strncmp(dest, "evidence/", 9) && (int)cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(it, "size")) >= 0, "条目编号连续且副本路径规范");
            if (dest) {
                char rel[512];
                snprintf(rel, sizeof(rel), "%s", dest);
                for (char* p = rel; *p; p++) if (*p == '/') *p = '\\';
                snprintf(outFile, sizeof(outFile), "%s\\%s", bundleDir, rel);
                CHECK(FileSha256Hex(outFile, sha) == 0 && !strcmp(sha, esha) && FileSm3Hex(outFile, sm3) == 0 && !strcmp(sm3, esm3), "副本文件实际 SHA-256/SM3 与清单一致");
            }
        }
        CHECK(ContainsStr((const unsigned char*)manifest, strlen(manifest), "\"alpha.txt\"") &&
              ContainsStr((const unsigned char*)manifest, strlen(manifest), "\"sub/beta.bin\""), "清单记录相对路径 alpha.txt 与 sub/beta.bin");
        cJSON_Delete(root);
    }
    JoinPath(f, sizeof(f), bundleDir, "bundle_manifest.json");
    data = TReadFile(f, &len);
    CHECK(data && ContainsStr(data, len, "\"items\""), "bundle_manifest.json 已落盘");
    free(data);
    JoinPath(f, sizeof(f), bundleDir, "checksums.txt");
    data = TReadFile(f, &len);
    CHECK(data && len > 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF, "checksums.txt 为 UTF-8 BOM 文本");
    CHECK(data && ContainsStr(data, len, "SHA-256") && ContainsStr(data, len, "SM3") && ContainsStr(data, len, "总哈希") &&
          ContainsStr(data, len, "0001_alpha.txt") && ContainsStr(data, len, "讯问笔录.txt"), "checksums.txt 含编号、双重哈希、总哈希与中文文件名");
    free(data);
    JoinPath(f, sizeof(f), bundleDir, "cover.ofd");
    why[0] = 0;
    CHECK(ZipLoadAndVerify(f, &za, why, sizeof(why)) == 0 && ZipFind(&za, "Doc_0/Pages/Page_0/Content.xml") != NULL, "封面 cover.ofd 为合法 OFD/ZIP");
    {
        ZEntry* e = ZipFind(&za, "Doc_0/Pages/Page_0/Content.xml");
        CHECK(e && ContainsStr(e->data, e->len, "卷宗目录") && ContainsStr(e->data, e->len, "编号 0001") &&
              ContainsStr(e->data, e->len, "SHA-256"), "封面 OFD 含卷宗目录标题、编号与哈希字段");
    }
    ZipFree(&za);
    CHECK(CaseBundleGenerate("scripts\\__no_such_case_dir__", bundleDir, &manifest) != 0, "不存在案件目录 -> 返回失败");
    free(manifest);
}

int main(void) {
    const char* keep = getenv("COMPLIANCE_TEST_KEEP");
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 犀照 证据合规链核心库 测试 ===\n");
    RemoveTreeA(TEST_OUT);
    MakeDir("scripts");
    MakeDir(TEST_OUT);
    printf("测试输出目录：%s\n", TEST_OUT);

    TestHashes();
    TestManifest();
    TestAuditChain();
    TestAuditCallbackCtx();
    TestTimestamp();
    TestTimestampKeySecurity();
    TestOfd();
    TestPdf();
    TestCaseBundle();

    printf("\n=== 结果：PASS %d, FAIL %d ===\n", g_pass, g_fail);
    if (!keep || strcmp(keep, "1") != 0) {
        /* 仅清理测试生成物；保留脚本与核心文件 */
        RemoveTreeA(TEST_OUT);
        printf("已清理测试输出目录（设置 COMPLIANCE_TEST_KEEP=1 可保留）。\n");
    } else {
        printf("测试输出已保留：%s\n", TEST_OUT);
    }
    return g_fail == 0 ? 0 : 1;
}
