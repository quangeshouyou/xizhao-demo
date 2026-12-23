/* 犀照·鸿蒙取证插件原生实现：公共基础设施（Ctx/JSON 输出/SHA256/CRC32/INFLATE/ZIP/编码/时间）
 * 纯 C 实现，不依赖 Python；JSON 输出使用 cJSON，与插件 Python 协议保持字段/顺序一致。 */
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 上下文 ---------------- */
typedef struct {
    char client_id[32];
    char* case_id;
    char* source_file;
    char* source_sha256;
    char* job_id;
    char* input_sha256;
    char* out_path;      /* 输出文件路径（用于定位同目录临时文件） */
    int max_entities;
    FILE* out;
    int write_error;
    int entity_count;
    int link_count;
    /* counts: 按首次出现顺序记录类型计数 */
    char** count_types;
    int* count_vals;
    int count_n, count_cap;
    int partial;
    int truncated;
    /* notes: 分号拼接 */
    char** notes;
    int notes_n, notes_cap;
    /* 已用实体 ID 集合（开放寻址哈希表） */
    char** id_slots;
    int id_cap;      /* 2 的幂 */
    int id_count;
    /* 截止时间（单调毫秒） */
    uint64_t deadline_ms;
    int has_deadline;
    int timed_out;
} XzFxCtx;

int  XzFxCtxOpen(XzFxCtx* c, const char* plugin_id, const char* plugin_version,
                 const char* job_id, const char* case_id, const char* source_file,
                 const char* source_sha256, const char* input_sha256,
                 int max_entities, const char* out_path,
                 int timeout_ms);
void XzFxCtxClose(XzFxCtx* c);

/* 基础记录（均写一行并追加 \n） */
void XzFxMeta(XzFxCtx* c, const char* fmt, cJSON* extra /*消费*/);
void XzFxFail(XzFxCtx* c, const char* code, const char* message);
/* 写入实体；attrs 消费；成功返回 1 并把最终唯一 id 写入 id_out；超上限返回 0 */
int  XzFxEntity(XzFxCtx* c, const char* etype, const char* eid,
                cJSON* attrs, const char* locator, const char* method,
                double confidence, const char* basis,
                const char* observed_at, const char* time_raw,
                char* id_out, int id_cap);
void XzFxLink(XzFxCtx* c, const char* from, const char* to, const char* rel,
              double confidence, const char* basis);
void XzFxSummary(XzFxCtx* c, cJSON* limitations /*消费，可 NULL*/, cJSON* extra /*消费，可 NULL*/);
void XzFxNote(XzFxCtx* c, const char* fmt, ...);
int  XzFxCheckDeadline(XzFxCtx* c);
uint64_t XzFxNowMs(void);
double XzFxRound3(double v);
/* 等价 Python repr(float)（最短往返；整数补 .0；科学计数法阈值同 CPython） */
char* XzFxPyFloatRepr(double r);
char* XzFxStrDup(const char* s);

/* ---------------- 哈希/校验 ---------------- */
void XzFxSha256(const unsigned char* data, size_t len, char hex[65]);
uint32_t XzFxCrc32(uint32_t crc, const unsigned char* data, size_t len);

/* ---------------- 字节缓冲 / 编码 ---------------- */
typedef struct {
    char* data;
    size_t len, cap;
    int oom;
} XzFxBuf;
void XzFxBufInit(XzFxBuf* b);
void XzFxBufFree(XzFxBuf* b);
void XzFxBufAppend(XzFxBuf* b, const void* p, size_t n);
void XzFxBufAppendc(XzFxBuf* b, char ch);
void XzFxBufAppendStr(XzFxBuf* b, const char* s);
void XzFxBufAppendCp(XzFxBuf* b, uint32_t cp);
char* XzFxBufTake(XzFxBuf* b);

/* 解码错误替换为 U+FFFD，输出 UTF-8（malloc；空输入返回 ""） */
char* XzFxUtf8DecodeReplace(const unsigned char* p, size_t n, size_t* outlen);
char* XzFxUtf16leDecodeReplace(const unsigned char* p, size_t n, size_t* outlen);
char* XzFxLatin1Decode(const unsigned char* p, size_t n);
size_t XzFxUtf8PrefixBytes(const char* s, size_t max_cp);
size_t XzFxUtf8Count(const char* s);
int  XzFxIsSpaceCp(uint32_t cp);
char* XzFxStripDup(const char* s);
char* XzFxStripDupN(const char* s, size_t n);
char* XzFxAsciiLowerDup(const char* s, size_t n);
void XzFxAsciiLowerInplace(char* s);
int  XzFxIsAllDigitsAscii(const char* s);

/* ---------------- 文件 ---------------- */
/* 读取整个文件；失败返回 NULL；超 maxlen 时 *too_large=1 返回 NULL */
unsigned char* XzFxReadFileAll(const char* path, size_t* outlen, size_t maxlen, int* too_large);
int XzFxPathIsDir(const char* path);

/* ---------------- 时间格式化 ---------------- */
/* 用总微秒数（UTC）格式化；ms_mode: 0=无毫秒, 1=毫秒取 us/1000, 2=毫秒用 ms_override。
 * 返回 1 成功，0 超出行范围。 */
int  XzFxFmtIsoFromUs(int64_t total_us, int ms_mode, int ms_override, char* out, int cap);
/* pcap 风格 iso_ts(sec, frac)：时间取 sec+frac，毫秒字段取 int(frac*1000) */
void XzFxPcapIsoTs(double sec, double frac, char* out, int cap);
/* Windows FILETIME -> ISO 毫秒字符串（与 Python filetime_to_iso 一致） */
void XzFxFiletimeToIso(uint64_t ft, char* out, int cap);
double XzFxDoubleNow(void);

/* ---------------- DEFLATE / GZIP ---------------- */
#define XZ_FX_INF_OK     0
#define XZ_FX_INF_ERR   -1
#define XZ_FX_INF_LIMIT -2
#define XZ_FX_INF_OOM   -3
/* 原始 deflate 解压；*consumed 返回消耗的输入字节数（流结束对齐到字节边界后） */
int XzFxInflateRaw(const unsigned char* src, size_t srclen,
                   unsigned char** out, size_t* outlen, size_t limit,
                   size_t* consumed);
/* gzip（支持多成员）；*limit_hit=1 表示超过 limit */
int XzFxGunzip(const unsigned char* src, size_t srclen,
               unsigned char** out, size_t* outlen, size_t limit, int* limit_hit);

/* ---------------- ZIP ---------------- */
typedef struct {
    char* name;          /* UTF-8 */
    uint32_t flags;
    uint32_t method;
    uint32_t crc;
    uint64_t comp_size;
    uint64_t uncomp_size;
    uint64_t local_off;
    int is_dir;
} XzFxZipEntry;

typedef struct {
    unsigned char* owned_data;   /* 整文件内容（若由 OpenBytes 提供则接管所有权） */
    size_t len;
    XzFxZipEntry* entries;
    int count;
} XzFxZip;

/* 打开 ZIP；失败返回 0 并写 err */
int  XzFxZipOpenBytes(unsigned char* owned_data, size_t len, XzFxZip* z, char* err, int ecap);
int  XzFxZipOpenFile(const char* path, XzFxZip* z, char* err, int ecap);
void XzFxZipClose(XzFxZip* z);
/* 查找条目名（重复名取最后一个，与 Python zipfile.NameToInfo 一致） */
int  XzFxZipFind(const XzFxZip* z, const char* name);
/* 解压读取条目；返回 0 成功，-1 损坏/不支持，-2 超上限，-3 加密 */
int  XzFxZipReadEntry(const XzFxZip* z, int idx, unsigned char** out, size_t* outlen,
                      size_t limit, char* err, int ecap);
/* 归档安全上限检查；返回 0 通过，1 超限（填 code/message） */
int  XzFxZipCheckLimits(const XzFxZip* z, char* code, int ccap, char* msg, int mcap);
int  XzFxZipIsZipfileFile(const char* path);

#ifdef __cplusplus
}
#endif
