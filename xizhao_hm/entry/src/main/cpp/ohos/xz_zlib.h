/* xz_zlib.h - 纯 C 实现的 DEFLATE/zlib 解压与压缩（不依赖外部 libz） */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint32_t xz_crc32(const uint8_t* data, size_t len);
uint32_t xz_adler32(const uint8_t* data, size_t len);

/* 解压。max_out==0 表示不限制（仍受内部 512MB 保护）。
 * 成功返回 0，*out 为 malloc 缓冲（调用方 free）；失败返回 -1。 */
int xz_inflate_raw(const uint8_t* in, size_t inlen, uint8_t** out, size_t* outlen, size_t max_out);
int xz_inflate_zlib(const uint8_t* in, size_t inlen, uint8_t** out, size_t* outlen, size_t max_out);

/* 压缩为 zlib 流（自动在固定 Huffman LZ77 与存储块之间选较小者）。
 * 成功返回 0，*out 为 malloc 缓冲。 */
int xz_zlib_compress(const uint8_t* in, size_t inlen, uint8_t** out, size_t* outlen);

#ifdef __cplusplus
}
#endif
