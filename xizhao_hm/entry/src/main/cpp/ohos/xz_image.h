/* xz_image.h - 图片嗅探、尺寸、PNG/BMP 解码、缩放与 PNG 编码 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define XZ_IMG_MAX_VISION_EDGE 2500
#define XZ_IMG_MAX_VISION_BYTES (6u * 1024u * 1024u)
#define XZ_IMG_MAX_VISION_B64_INPUT (12u * 1024u * 1024u)
#define XZ_IMG_MAX_BYTES (64u * 1024u * 1024u)

/* 与 ocr_pages._sniff_mime 一致（ext 可为 NULL 或空） */
const char* xz_sniff_mime(const uint8_t* data, size_t len, const char* ext);
/* 与 ocr_pages.image_dims 一致：仅 PNG/GIF/BMP/JPEG 头部；失败 w/h 置 0 */
void xz_image_dims_mem(const uint8_t* data, size_t len, int* w, int* h);

typedef struct {
    int w, h;
    int ch;          /* 1=灰度, 3=RGB（4 表示 RGBA，仅 PNG color_type=6 解码保留以便判断） */
    uint8_t* px;
} XzImage;

/* 解码 PNG（8/16-bit 非隔行，灰度/RGB/调色板/灰度A/RGBA）与 BMP（24/32/8-bit）。
 * 0 成功；-1 不支持/损坏。ch 可能为 1、3 或 4（RGBA） */
int xz_image_decode(const uint8_t* data, size_t len, XzImage* out);
void xz_image_free(XzImage* img);

/* 双线性缩放到 dw x dh（ch 必须为 1 或 3），返回 malloc 像素 */
uint8_t* xz_image_resize(const uint8_t* src, int sw, int sh, int ch, int dw, int dh);

/* 编码为 8-bit PNG（ch 为 1 或 3）。0 成功，*out malloc */
int xz_png_encode(const uint8_t* pixels, int w, int h, int ch, uint8_t** out, size_t* outlen);

/* 复刻 ocr_pages._compress_image_bytes 的语义（限最长边 2500、≤6MB、转换非 RGB/L 模式）。
 * 由于鸿蒙端无 Pillow/JPEG 编码器，需要重编码时输出 PNG（mime=image/png）；
 * 无法解码的大 JPEG 等原样透传（不伪造，真实发送原图）。
 * 成功返回 0；*out_data 为 malloc 缓冲（调用方 free），*out_mime 为常量字符串指针。 */
int xz_image_compress_for_vision(const uint8_t* data, size_t len, const char* mime_in,
                                 uint8_t** out_data, size_t* out_len, const char** out_mime);

#ifdef __cplusplus
}
#endif
