/* xz_pdf.h - 纯 C PDF 解析：页面树、文本层提取、扫描页图像 XObject 提取 */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 提取 PDF 文本层，每页一个 NUL 结尾字符串（与 pdftotext 类似，页内行以 \n 分隔）。
 * 成功返回 0，调用方用 xz_pdf_free_pages 释放；失败返回 -1 并在 err 写入原因。 */
int xz_pdf_extract_text(const uint8_t* data, size_t len, char*** pages_out, int* npages_out,
                        char* err, size_t ecap);
void xz_pdf_free_pages(char** pages, int npages);

/* 将 PDF 指定页渲染为图像（等价于 pypdfium2 300dpi 渲染的扫描页场景）：
 * 解析页面 /XObject 中的 Image 图像（FlateDecode / DCTDecode 等），按 MediaBox 300dpi
 * 目标尺寸缩放并输出 PNG（JPEG 原样透传）。最长边限制为 max_edge。
 * 成功返回 0，*out 为 malloc 数据；失败返回 -1 并在 err 写入原因。 */
int xz_pdf_render_page_image(const uint8_t* data, size_t len, int page_index, int dpi, int max_edge,
                             uint8_t** out, size_t* outlen, const char** out_mime,
                             int* out_w, int* out_h, char* err, size_t ecap);

#ifdef __cplusplus
}
#endif
