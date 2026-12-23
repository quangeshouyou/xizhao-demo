/* xz_ocr.h - 鸿蒙原生 OCR 页面解析（等价 scripts/ocr_pages.py） */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char* ocr;          /* "api" | "offline" | "off"；NULL 默认 */
    const char* engine;       /* "auto" | "rapidocr" | "tesseract" | "pdfium_rapidocr"；NULL 默认 auto */
    const char* token;        /* 显式同步令牌；NULL 自动解析 */
    const char* db;           /* sqlite 数据库路径（读取 app_settings.sync_token）；NULL 自动探测 */
    const char* vision_url;   /* 视觉 OCR 服务地址；NULL 使用 XIZHAO_VISION_URL/默认 */
    double vision_timeout;    /* 请求超时秒；<=0 使用环境变量/默认 60 */
    const char* case_id;      /* 可选 */
    const char* evidence_id;  /* 可选 */
} XzOcrOpts;

/* 解析文件并返回与 ocr_pages.py 输出 JSON 结构一致的字符串（调用方 free）。
 * 传入 in_path=NULL 或 opts=NULL 时按默认（api/auto）处理。 */
char* XzOcrPagesJson(const char* in_path, const XzOcrOpts* opts);

#ifdef __cplusplus
}
#endif
