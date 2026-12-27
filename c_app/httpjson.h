#pragma once

/* 通用 JSON HTTP 客户端：返回 HTTP 状态码；-1 表示传输失败 */
int HttpJsonPost(const char* url, const char* headers, const char* body,
                 char* out, int cap, char* err, int ecap);
int HttpJsonGet(const char* url, const char* headers,
                char* out, int cap, char* err, int ecap);
