/* origin_guard.h - HTTP 服务统一 Origin / Host 防护（防 DNS rebinding 与跨站简单请求）
 *
 * 接入方式（4 个 HTTP 服务在读入请求头、分发路由之前调用）：
 *   const char* host = <请求头 Host，可为 NULL/"" 表示缺失>;
 *   const char* origin = <请求头 Origin，可为 NULL/"" 表示缺失>;
 *   const char* cookie = <请求头 Cookie，可为 NULL/"" 表示缺失>;
 *   int rc = OriginGuardCheck(method, path, host, origin, cookie);
 *   if (rc != 0) { 返回 HTTP 403（JSON: {"ok":false,"code":"E_ORIGIN_FORBIDDEN",...}）；}
 *
 * 规则：
 *   - Origin 头存在时，必须严格等于 https://app.local（大小写不敏感）；
 *     "null"、http:// 或任何其他来源一律拒绝。Origin 缺失（本机原生客户端/curl）允许。
 *   - Host 头必须存在（HTTP/1.1 必带），且主机部分必须是以下之一：
 *       localhost / 127.0.0.1 / [::1] / app.local / 本机网卡上的 IPv4 地址
 *     （可带 :端口，端口 1..65535）。缺失 Host、带用户信息、非法端口、外部域名/IP 一律拒绝。
 *   - Cookie 头保留参数：仅做 CR/LF 控制字符检查（防响应拆分/注入），其余不参与判定。
 *
 * 返回 0 = 放行；403 = 拒绝。OriginGuardCheckEx 额外输出拒绝原因（便于日志/调试）。
 */
#ifndef XIZHAO_ORIGIN_GUARD_H
#define XIZHAO_ORIGIN_GUARD_H

#ifdef __cplusplus
extern "C" {
#endif

/* 返回 0 放行；403 拒绝。 */
int OriginGuardCheck(const char* method, const char* path, const char* hostHeader,
                     const char* originHeader, const char* cookieHeader);

/* 同上，并在 reason/reasonCap 非空时写入人类可读拒绝原因。 */
int OriginGuardCheckEx(const char* method, const char* path, const char* hostHeader,
                       const char* originHeader, const char* cookieHeader,
                       char* reason, int reasonCap);

/* 供接入方/单元测试使用的分解检查：返回 1 允许 / 0 拒绝。 */
int OriginGuardOriginAllowed(const char* originHeader);
int OriginGuardHostAllowed(const char* hostHeader);

#ifdef __cplusplus
}
#endif

#endif /* XIZHAO_ORIGIN_GUARD_H */
