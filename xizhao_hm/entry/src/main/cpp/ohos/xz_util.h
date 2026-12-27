/* xz_util.h - 鸿蒙原生模块公共工具（动态缓冲、UTF-8、文件、Base64、时间） */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 动态字节缓冲 */
typedef struct {
    char* p;
    size_t len;
    size_t cap;
    int oom;
} XzBuf;

void xz_buf_init(XzBuf* b);
void xz_buf_free(XzBuf* b);
void xz_buf_reserve(XzBuf* b, size_t extra);
void xz_buf_append(XzBuf* b, const void* data, size_t n);
void xz_buf_puts(XzBuf* b, const char* s);
void xz_buf_putc(XzBuf* b, char c);
void xz_buf_printf(XzBuf* b, const char* fmt, ...);
char* xz_buf_take(XzBuf* b);          /* 返回以 NUL 结尾的字符串（调用方 free），重置缓冲 */
const char* xz_buf_cstr(XzBuf* b);    /* 确保 NUL 结尾并返回内部指针 */

char* xz_strdup(const char* s);
char* xz_strndup(const char* s, size_t n);
void xz_str_free(char* s);

/* UTF-8 */
size_t xz_utf8_count(const char* s);
size_t xz_utf8_count_n(const char* s, size_t len);
/* 从 s 解码一个码点，返回消耗字节数（>=1）；非法序列返回 1 且 cp=0xFFFD */
int xz_utf8_decode(const char* s, const char* end, uint32_t* cp);
void xz_utf8_append_cp(XzBuf* b, uint32_t cp);
int xz_utf8_valid(const unsigned char* s, size_t len);
int xz_is_unicode_space(uint32_t cp);
/* 复刻 ocr_pages.clean_text：移除 NUL，控制字符(01-08,0b,0c,0e-1f,7f)替换为空格，
 * 按 Python 字符数（码点）截断到 max_cps（max_cps==0 表示不截断）。返回 malloc 字符串 */
char* xz_clean_text(const char* s, size_t len, size_t max_cps);
/* 有效字符数：非 Unicode 空白码点数（复刻 effective_len） */
size_t xz_effective_len(const char* s);
/* 去掉首尾指定 ASCII 字符集合（仅该集合字符） */
char* xz_strip_chars(const char* s, const char* chars);
char* xz_trim_ws(const char* s);      /* 去掉首尾空白（含制表换行空格及常见全角空格） */

/* 文件 */
unsigned char* xz_read_file(const char* path, size_t max_bytes, size_t* out_len, int* truncated);
int xz_write_file(const char* path, const void* data, size_t len);
int xz_file_exists(const char* path);
int xz_is_dir(const char* path);
void xz_ensure_parent_dir(const char* path);
void xz_get_ext_lower(const char* path, char* out, size_t cap); /* 小写扩展名，不含点 */
char* xz_path_basename_dup(const char* path);
int xz_file_size(const char* path, long long* out);

/* Base64 / 十六进制 */
char* xz_base64_encode(const unsigned char* data, size_t len);
unsigned char* xz_base64_decode(const char* s, size_t* out_len);
char* xz_hex_lower(const unsigned char* data, size_t n);

/* 时间 / 随机 */
void xz_now_str(char out[32]);          /* 本地时间 yyyy-mm-dd HH:MM:SS */
int64_t xz_now_ms_mono(void);
int64_t xz_now_ms_wall(void);
void xz_random_hex(int bytes, char* out, size_t cap);

/* 环境变量 */
const char* xz_env(const char* name);
char* xz_env_trim_dup(const char* name);

/* 文本编码：尝试 utf-8-sig -> utf-8 -> gb18030 -> utf-8(replace)。
 * 返回 malloc UTF-8 文本，enc_out 接收编码名（调用方提供至少 32 字节）。 */
char* xz_decode_text_bytes(const unsigned char* raw, size_t len, char* enc_out, size_t enc_cap);
/* Latin-1 字节流转 UTF-8 */
char* xz_latin1_to_utf8(const unsigned char* raw, size_t len);

#ifdef __cplusplus
}
#endif
