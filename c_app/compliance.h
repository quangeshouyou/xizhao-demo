/* compliance.h - 犀照「证据合规链」核心库
 *
 * 自包含实现（Windows / MSVC 或 MinGW，C99 及以上）：
 *   1. SHA-256 / SM3（GB/T 32905）内存与文件哈希，证据文件哈希清单 Manifest
 *   2. 审计哈希链校验（与 db.c Audit() 的规范化格式完全一致）、序列化/反序列化
 *   3. 本地链式可信时间戳（UTC + 北京时间、单调序号、前序哈希、HMAC 签名结构）
 *      以及 RFC 3161 TimeStampReq 生成 / TimeStampResp 最小解析 / 可选 WinHTTP TSA 客户端
 *   4. OFD（GB/T 33190）导出（自实现 stored ZIP + CRC32）
 *   5. 中文 PDF/A-1b 风格 PDF 导出（嵌入 TrueType Type0/CIDFontType2 + ToUnicode，
 *      XMP pdfaid、OutputIntent sRGB ICC、DocumentInfo）
 *   6. 卷宗目录生成（编号、复制证据、SHA-256/SM3 清单、封面 OFD）
 *
 * 约定：
 *   - 返回 0 表示成功；失败返回非 0（具体见各函数说明）。
 *   - 通过 char** / unsigned char** 返回的缓冲区均由 malloc 分配，调用方用 free()
 *     或 ComplianceFree() 释放；失败时保证置 NULL（除非另有说明）。
 *   - 以 _out 结尾的字符串在调用失败时置 NULL。
 */
#ifndef XIZHAO_COMPLIANCE_H
#define XIZHAO_COMPLIANCE_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. 哈希与国密                                                       */
/* ------------------------------------------------------------------ */

/* 内存 SHA-256，out 至少 65 字节，输出 64 位小写十六进制 + NUL */
void ComplianceSha256Buffer(const void* data, size_t len, char out[65]);
/* 文件 SHA-256（流式读取）。成功返回 0，打开/读取失败返回 -1 */
int FileSha256Hex(const char* path, char out[65]);

/* SM3（GB/T 32905）内存哈希，out 至少 65 字节 */
void Sm3Hex(const unsigned char* data, size_t len, char out[65]);
/* 与 Sm3Hex 等价，接受任意指针，便于与 SHA-256 接口对称使用 */
void ComplianceSm3Buffer(const void* data, size_t len, char out[65]);
/* 文件 SM3（流式读取）。成功返回 0，失败返回 -1 */
int FileSm3Hex(const char* path, char out[65]);

/* ---- 证据文件哈希清单 Manifest ----
 * JSON 结构（version=1）：
 * {
 *   "version": 1, "generated_at": "UTC...", "count": N,
 *   "canonical_rule": "sha256|sm3|size|path\\n",
 *   "files": [ {"path","size","mtime","sha256","sm3"} ... ],
 *   "total_sha256": "...", "total_sm3": "..."
 * }
 * 总哈希 = SHA256 / SM3( 按入参顺序拼接的 "<sha256>|<sm3>|<size>|<path>\n" )
 */
int HashManifestBuild(const char* const* paths, int n, char** json_out);

#define HASH_MANIFEST_OK        0   /* 全部一致 */
#define HASH_MANIFEST_MISMATCH  1   /* 存在缺失/变更/额外文件/总哈希不符 */
#define HASH_MANIFEST_ERROR    -1   /* 参数或内部错误 */

/* 校验清单。paths 可为 NULL（仅按清单校验）；非 NULL 时清单外路径记入 extra。
 * report_out 为 JSON 报告（始终尽量输出，调用方 free）。返回值见上。 */
int HashManifestVerify(const char* manifest_json, const char* const* paths, int n, char** report_out);

/* ------------------------------------------------------------------ */
/* 2. 审计哈希链                                                       */
/* ------------------------------------------------------------------ */

/* 与 db.c audit_events 一行对应；字符串字段可为 NULL（按 "" 处理） */
typedef struct AuditChainRow {
    int seq;
    const char* actor;
    const char* action;
    const char* resource;
    const char* resource_id;
    const char* at;
    const char* prev_hash;
    const char* hash;
    const char* detail;
} AuditChainRow;

typedef struct AuditChainVerifyResult {
    int ok;                 /* 1 完整，0 断裂/错误 */
    int checked;            /* 已成功校验的行数 */
    int broken_index;       /* 断裂行下标（0 起），-1 表示无 */
    int broken_seq;         /* 断裂行 seq（不可解析时为 -1） */
    char expected_hash[65]; /* 该行按规范化算法应得的哈希（断裂时有效） */
    char message[256];      /* UTF-8 说明 */
} AuditChainVerifyResult;

/* 按 db.c Audit() 的规范化格式计算哈希：
 * "<prev>|<seq>|<actor>|<action>|<resource>|<resource_id>|<at>|<detail>"
 * 取 SHA-256 小写十六进制。prev_hash 为 NULL/"" 时按 "GENESIS" 处理。
 * 与 db.c 不同，此处对任意长度的 detail 都不截断。 */
void AuditChainComputeHash(int seq, const char* actor, const char* action, const char* resource,
                           const char* resource_id, const char* at, const char* detail,
                           const char* prev_hash, char out[65]);

/* 校验结构体数组。第一行 prev_hash 必须为 "GENESIS"（大小写不敏感），
 * 后续行 prev_hash 必须等于上一行哈希；seq 必须严格递增；
 * hash 必须等于规范化重算结果。返回 0 完整，1 断裂。 */
int AuditChainVerifyRows(const AuditChainRow* rows, int n, AuditChainVerifyResult* res);

/* 回调式校验：cb(ctx, index, &row) 返回 1 表示给出第 index 行，0 表示结束，<0 表示读取失败。
 * 返回 0 完整，1 断裂，-1 回调/参数错误。 */
typedef int (*AuditRowCallback)(void* ctx, int index, AuditChainRow* out);
int AuditChainVerifyCallback(AuditRowCallback cb, void* ctx, AuditChainVerifyResult* res);

/* 接受顶层数组或 {"rows":[...]}；字段：seq,actor,action,resource,resource_id,at,prev_hash,hash,detail */
int AuditChainVerifyJson(const char* json, AuditChainVerifyResult* res);

/* 序列化：输出 JSON 数组（格式化）。 */
int AuditChainRowsToJson(const AuditChainRow* rows, int n, char** json_out);

/* 反序列化：rows 指向连续数组，字符串指向 storage（整体释放，勿单独 free 字段）。 */
typedef struct AuditChainRowList {
    AuditChainRow* rows;
    int count;
    char* storage;
} AuditChainRowList;
int AuditChainRowsFromJson(const char* json, AuditChainRowList* out);
void AuditChainRowListFree(AuditChainRowList* list);

/* ------------------------------------------------------------------ */
/* 3. 可信时间戳                                                       */
/* ------------------------------------------------------------------ */

/* 本地链式可信时间戳（离线可用、真实链式存证）：
 *   - 链文件路径：环境变量 XIZHAO_TSA_CHAIN；否则 <可执行文件目录>\data\tsa_chain.json
 *     （GetModuleFileNameW 取 exe 目录；无法取得时回退 "data/tsa_chain.json"）
 *   - HMAC 密钥与链分离保存：同目录 tsa_chain.key（Windows 上 DPAPI CryptProtectData
 *     加密；兼容解密失败的旧未加密密钥文件）；链文件只含 key_id，不含 key 字段。
 *     首次读取含内嵌 key 的旧格式链时自动迁移：key 写入 tsa_chain.key 并重写链文件去掉 key。
 *     若链存在而密钥文件缺失（且链中无内嵌 key），拒绝追加并返回错误，绝不静默换新密钥。
 *   - 每条记录含：seq（从 1 单调递增）、hash（被存证哈希）、utc、beijing（UTC+8）、
 *     prev_hash（上一条 record_hash，首条为 GENESIS）、record_hash、
 *     signature { alg:"HMAC-SHA256", key_id:"local-chain-v1", value:<hex> }
 *   - 追加前会完整校验已有链；链文件损坏/被篡改则拒绝追加。
 * hashHex 必须为 64 位十六进制（大小写均可，输出规范化为小写）。
 * 成功返回 0，*response_out 为新增记录 JSON（调用方 free）；失败返回非 0，
 * 可通过 TimeStampLastError() 获取明确失败原因。 */
int TimeStampRequest(const char* hashHex, char** response_out);

/* 最近一次 TimeStampRequest 的失败原因（成功时为空串）。返回内部静态缓冲区，勿 free。 */
const char* TimeStampLastError(void);

/* 校验链文件（chainPath 可为 NULL 表示默认路径）。report_out 为 JSON 报告（可 NULL），
 * 报告含 ok/checked/broken_seq/last_record_hash/key_source/message。
 * key_source: keyfile-dpapi / keyfile-plaintext / chain-migrated / missing / error 等。
 * 返回 0 完整，1 断裂/被篡改，-1 无法读取/格式错误/密钥缺失或不可用。 */
int TimeStampVerifyChain(const char* chainPath, char** report_out);

/* 生成 RFC 3161 TimeStampReq DER（SHA-256 messageImprint、version=1、随机 nonce、certReq=true）。
 * 成功返回 0，*der_out 由调用方 free，*der_len 为字节数。 */
int TsrRequestBuild(const char* hashHex, unsigned char** der_out, int* der_len);

/* 最小 ASN.1 解析 TimeStampResp：提取 PKIStatusInfo.status 与可选 timeStampToken 原始 DER。
 * 成功解析返回 0（即使 status 为拒绝），DER 非法返回 -1。
 * token_hex_out 可为 NULL；无 token 时置 NULL。 */
int TsrResponseParse(const unsigned char* der, int len, int* status, char** token_hex_out);

/* 可选 HTTP TSA 客户端（WinHTTP），默认不编译。定义 COMPLIANCE_ENABLE_TSA_HTTP 启用，
 * 并链接 winhttp.lib。向 tsaUrl POST application/timestamp-query，返回 application/timestamp-reply。 */
#ifdef COMPLIANCE_ENABLE_TSA_HTTP
int TsaHttpRequest(const char* tsaUrl, const unsigned char* req_der, int req_len,
                   unsigned char** resp_der, int* resp_len);
#endif

/* ------------------------------------------------------------------ */
/* 4. 导出格式                                                         */
/* ------------------------------------------------------------------ */

/* 生成 OFD（GB/T 33190）文件。ZIP 为自实现 stored 容器（CRC32 + LFH + CD + EOCD）。
 * 包含：OFD.xml、Doc_0/Document.xml、Doc_0/Pages/Page_N/Content.xml（自动分页）、
 *       Doc_0/PublicRes.xml、Doc_0/DocumentRes.xml、Doc_0/Res/Image_0.png（可选 PNG）。
 * 正文通过 ofd:TextObject/TextCode 表达；imgPng 非空且 imgLen>0 时嵌入 PNG 图片对象。
 * 成功返回 0（*err 置 NULL），失败返回非 0（*err 为可读错误，调用方 free）。 */
int OfdExport(const char* outPath, const char* title, const char* bodyText,
              const unsigned char* imgPng, int imgLen, char** err);

/* 生成中文 PDF（PDF 1.4，PDF/A-1b 风格）：
 *   - TrueType 整字体嵌入（Type0 / CIDFontType2 / Identity-H / ToUnicode CMap / Widths）
 *     字体查找顺序：环境变量 XIZHAO_PDF_FONT、C:\Windows\Fonts\simhei.ttf、
 *     程序目录 FZShouJinShu.ttf、C:\Windows\Fonts\simsun.ttc（从 TTC 重建首字体为
 *     独立 TTF 后嵌入）、C:\Windows\Fonts\msyh.ttc。
 *   - DocumentInfo（UTF-16BE 标题）、XMP（pdfaid:part=1, conformance=B）、
 *     OutputIntent(/GTS_PDFA1) + sRGB ICC 输出配置、自动分页与页脚。
 * 成功返回 0（*err 置 NULL），失败返回非 0（*err 由调用方 free）。 */
int PdfAExport(const char* outPath, const char* title, const char* bodyText, char** err);

/* 卷宗目录生成：递归扫描 caseDir 下普通文件（跳过 outDir 自身），按相对路径（UTF-8）排序，
 * 复制到 outDir/evidence/NNNN_原文件名，同时计算 SHA-256/SM3，输出（均为 UTF-8 内容）：
 *   outDir/bundle_manifest.json、outDir/checksums.txt（带 BOM，人读清单）、
 *   outDir/cover.ofd（封面与目录，调用 OfdExport）。
 * 所有路径按 UTF-8 解释并转 UTF-16 调用 Win32 Wide API，支持中文文件名。
 * manifest_out（可 NULL）返回完整清单 JSON，调用方 free。
 * 成功返回 0，失败返回非 0。 */
int CaseBundleGenerate(const char* caseDir, const char* outDir, char** manifest_out);

/* 释放本模块返回的堆内存（即 free 的包装）。 */
void ComplianceFree(void* p);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_COMPLIANCE_H */
