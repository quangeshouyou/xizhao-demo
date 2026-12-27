/* xz_ingest.h - 鸿蒙原生文件解析（等价 scripts/ingest_parse.py） */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/* 解析本地文件并返回与 ingest_parse.py stdout 一致的 JSON 字符串（调用方 free）。
 * 任何情况下都返回可解析 JSON（失败时 ok=false 并说明 error）。 */
char* XzIngestParseJson(const char* path);

#ifdef __cplusplus
}
#endif
