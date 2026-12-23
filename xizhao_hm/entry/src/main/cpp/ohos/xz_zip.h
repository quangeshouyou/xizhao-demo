/* xz_zip.h - ZIP 读取（中央目录解析 + stored/deflate 成员读取 + 炸弹防护） */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    char* name;
    uint32_t comp_size;
    uint32_t uncomp_size;
    uint32_t local_off;
    uint16_t method;
    uint16_t flags;
} XzZipEnt;

typedef struct {
    XzZipEnt* ents;
    int n;
    const uint8_t* data;
    size_t len;
} XzZip;

#define XZ_ZIP_MAX_MEMBER (64u * 1024u * 1024u)
#define XZ_ZIP_MAX_TOTAL  (256u * 1024u * 1024u)
#define XZ_ZIP_MAX_RATIO  100

/* 0 成功；-1 不是有效 ZIP 或结构不支持 */
int xz_zip_open(XzZip* z, const uint8_t* data, size_t len);
void xz_zip_close(XzZip* z);
/* 是否 zip（存在 EOCD 且可解析） */
int xz_zip_is_zip(const uint8_t* data, size_t len);
/* 查找成员索引，未找到返回 -1 */
int xz_zip_find(const XzZip* z, const char* name);
/* 炸弹防护：0 通过；-1 失败并在 err 写入原因（不含 "ZIP 安全校验失败：" 前缀） */
int xz_zip_check_safety(const XzZip* z, char* err, size_t ecap);
/* 读取成员数据：0 成功（*out malloc）；-1 炸弹防护（err 写入原因）；
 * -2 ZIP 损坏/不支持的压缩方式；-3 内存不足 */
int xz_zip_read(const XzZip* z, int idx, size_t limit, uint8_t** out, size_t* outlen,
                char* err, size_t ecap);
/* 是否以给定前缀开头的成员名存在 */
int xz_zip_has_prefix(const XzZip* z, const char* prefix);

#ifdef __cplusplus
}
#endif
