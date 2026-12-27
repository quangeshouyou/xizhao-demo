#define _CRT_SECURE_NO_WARNINGS
#include "realtime_tts.h"
#include <windows.h>
#include <winhttp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"

static wchar_t* W(const char* s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char* B64Enc(const unsigned char* d, size_t n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t olen = ((n + 2) / 3) * 4;
    char* o = (char*)malloc(olen + 1);
    if (!o) return NULL;
    size_t i = 0, j = 0;
    while (i + 2 < n) {
        unsigned v = (d[i] << 16) | (d[i + 1] << 8) | d[i + 2];
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = t[(v >> 6) & 63]; o[j++] = t[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = d[i] << 16;
        if (i + 1 < n) v |= d[i + 1] << 8;
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}

static int B64Dec(const char* s, unsigned char* out, int cap) {
    int v = 0, bits = 0, n = 0;
    if (!s) return 0;
    for (const char* p = s; *p; p++) {
        int c = *p;
        if (c >= 'A' && c <= 'Z') c -= 'A';
        else if (c >= 'a' && c <= 'z') c = c - 'a' + 26;
        else if (c >= '0' && c <= '9') c = c - '0' + 52;
        else if (c == '+') c = 62;
        else if (c == '/') c = 63;
        else continue;
        v = (v << 6) | c; bits += 6;
        if (bits >= 8) { bits -= 8; if (n < cap) out[n++] = (unsigned char)((v >> bits) & 0xFF); }
    }
    return n;
}

static void JsonEsc(const char* in, char* out, int cap) {
    int j = 0;
    for (int i = 0; in && in[i] && j < cap - 2; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '"' || c == '\\') { out[j++] = '\\'; out[j++] = (char)c; }
        else if (c == '\n') { out[j++] = '\\'; out[j++] = 'n'; }
        else if (c == '\r' || c == '\t') { out[j++] = ' '; }
        else if (c < 0x20) { out[j++] = ' '; }
        else out[j++] = (char)c;
    }
    out[j] = 0;
}

static int WsRecv(HINTERNET ws, char* buf, int cap) {
    int total = 0;
    for (;;) {
        DWORD got = 0;
        WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
        DWORD r = WinHttpWebSocketReceive(ws, buf + total, (DWORD)(cap - total - 1), &got, &type);
        if (r != ERROR_SUCCESS) return -1;
        total += (int)got;
        if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE || type == WINHTTP_WEB_SOCKET_BINARY_MESSAGE_BUFFER_TYPE) break;
        if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) return -1;
        if (total >= cap - 2) break;
    }
    buf[total] = 0;
    return total;
}

static int WsSend(HINTERNET ws, const char* json) {
    return WinHttpWebSocketSend(ws, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
        (PVOID)json, (DWORD)strlen(json)) == ERROR_SUCCESS;
}

static const char* CJStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItem(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
}

/* UTF-8 句读边界判断（用于按句拆分 ≤30 字，避免单次 commit 超长被服务端截断） */
static int IsBoundaryChar(const char* p, size_t adv) {
    if (adv == 1) { char c = *p; return strchr(".,!?;\n", c) != NULL; }
    if (adv == 3 && (unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC) {
        unsigned char c = (unsigned char)p[2];
        return c == 0x8C || c == 0x9B || c == 0x9F || c == 0x81 || c == 0x9A; /* 全角逗号分号问号叹号冒号 */
    }
    if (adv == 3 && (unsigned char)p[0] == 0xE3 && (unsigned char)p[1] == 0x80) {
        unsigned char c = (unsigned char)p[2];
        return c == 0x82 || c == 0x81; /* 句号 顿号 */
    }
    return 0;
}

static size_t NextChunkEnd(const char* s, size_t start, size_t len, size_t maxChars) {
    size_t p = start, lastPunct = 0, cnt = 0;
    while (p < len && cnt < maxChars) {
        unsigned char c = (unsigned char)s[p];
        size_t adv = c < 0x80 ? 1 : ((c >> 5) == 6 ? 2 : ((c >> 4) == 14 ? 3 : 4));
        if (p + adv > len) adv = len - p;
        if (IsBoundaryChar(s + p, adv)) lastPunct = p + adv;
        p += adv;
        cnt++;
    }
    if (p < len && lastPunct > start + (p - start) / 2) return lastPunct;
    return p;
}

/* 豆包 Seeduplex 3.0 实时语音一次性合成（协议对齐康护 agent：model 1.2.6.0、jupiter 音色、
 * speech_text_buffer.commit 按不超过 30 字分句提交、response.output_audio.delta/done 收流）。 */
int AiTtsRealtime(const char* api_key, const char* voice, const char* text,
                  char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    if (err && ecap) err[0] = 0;
    if (!api_key || !api_key[0]) { if (err) snprintf(err, ecap, "未配置 API Key"); return 0; }
    if (!text || !text[0]) { if (err) snprintf(err, ecap, "文本为空"); return 0; }
    /* Seeduplex 3.0 仅支持 jupiter 系列音色（uranus 等会被服务端拒绝） */
    if (!voice || !voice[0] || !strstr(voice, "jupiter_bigtts"))
        voice = "zh_female_vv_jupiter_bigtts";

    HINTERNET hs = WinHttpOpen(L"XizhaoRT/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) { if (err) snprintf(err, ecap, "WinHTTP 初始化失败"); return 0; }
    WinHttpSetTimeouts(hs, 10000, 10000, 30000, 30000);
    HINTERNET hc = WinHttpConnect(hs, L"openspeech.bytedance.com", 443, 0);
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, L"GET", L"/api/v3/duplex/realtime/dialogue",
        NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : NULL;
    HINTERNET ws = NULL;
    if (hr) {
        wchar_t* kw = W(api_key);
        wchar_t hdr[1200];
        _snwprintf(hdr, 1200, L"X-Api-Key: %s\r\n", kw ? kw : L"");
        if (kw) free(kw);
        WinHttpAddRequestHeaders(hr, hdr, (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        WinHttpSetOption(hr, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, NULL, 0);
        BOOL ok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, NULL, 0, 0, 0);
        if (ok) ok = WinHttpReceiveResponse(hr, NULL);
        if (ok) ws = WinHttpWebSocketCompleteUpgrade(hr, 0);
        WinHttpCloseHandle(hr);
    }
    if (hc) WinHttpCloseHandle(hc);
    if (!ws) { WinHttpCloseHandle(hs); if (err) snprintf(err, ecap, "实时语音 WebSocket 连接失败"); return 0; }

    char* mb = (char*)malloc(1024 * 1024);
    unsigned char* pcm = NULL;
    size_t pcmLen = 0, pcmCap = 0;
    int ok = 1;

    if (!mb) {
        ok = 0;
        if (err) snprintf(err, ecap, "内存不足");
    } else {
        char j1[1600];
        _snprintf(j1, sizeof(j1),
            "{\"type\":\"session.create\",\"session\":{\"model\":\"1.2.6.0\","
            "\"instructions\":\"你是犀照，用自然、专业、有感情的中文语气朗读。\","
            "\"audio\":{\"input\":{\"format\":{\"type\":\"pcm\",\"rate\":16000}},"
            "\"output\":{\"format\":{\"type\":\"pcm_s16le\",\"rate\":24000},\"voice\":\"%s\"}}}}",
            voice);
        int created = 0;
        if (!WsSend(ws, j1)) { ok = 0; if (err) snprintf(err, ecap, "发送会话创建失败"); }
        for (int i = 0; i < 12 && ok && !created; i++) {
            int len = WsRecv(ws, mb, 1024 * 1024);
            if (len <= 0) { ok = 0; if (err) snprintf(err, ecap, "等待会话创建失败"); break; }
            cJSON* root = cJSON_Parse(mb);
            const char* type = root ? CJStr(root, "type") : NULL;
            if (type && !strcmp(type, "session.created")) created = 1;
            else if (type && (!strcmp(type, "error") || !strcmp(type, "session.error"))) {
                if (err) snprintf(err, ecap, "实时语音错误：%.300s", mb);
                ok = 0;
            } else if (!root && strstr(mb, "\"session.created\"")) created = 1;
            if (root) cJSON_Delete(root);
        }
        if (ok && !created) { ok = 0; if (err) snprintf(err, ecap, "会话创建未成功：%.300s", mb); }

        size_t tlen = text ? strlen(text) : 0;
        size_t pos = 0;
        while (ok && pos < tlen) {
            size_t cend = NextChunkEnd(text, pos, tlen, 30);
            char chunk[256];
            size_t clen = cend - pos;
            if (clen > sizeof(chunk) - 1) clen = sizeof(chunk) - 1;
            memcpy(chunk, text + pos, clen);
            chunk[clen] = 0;
            pos += clen;
            char esc[1024];
            JsonEsc(chunk, esc, sizeof(esc));
            char j2[1400];
            _snprintf(j2, sizeof(j2), "{\"type\":\"speech_text_buffer.commit\",\"text\":\"%s\"}", esc);
            if (!WsSend(ws, j2)) { ok = 0; if (err) snprintf(err, ecap, "发送朗读文本失败"); break; }
            int chunkDone = 0;
            for (int i = 0; i < 1200 && ok && !chunkDone; i++) {
                int len = WsRecv(ws, mb, 1024 * 1024);
                if (len <= 0) { ok = 0; if (err) snprintf(err, ecap, "等待朗读音频失败"); break; }
                cJSON* root = cJSON_Parse(mb);
                const char* type = root ? CJStr(root, "type") : NULL;
                if (type && (!strcmp(type, "error") || !strcmp(type, "session.error"))) {
                    if (err) snprintf(err, ecap, "实时语音错误：%.300s", mb);
                    ok = 0;
                } else if (type && (!strcmp(type, "response.output_audio.delta") || !strcmp(type, "response.audio.delta"))) {
                    const char* d = CJStr(root, "delta");
                    if (d && d[0]) {
                        int ncap = (int)(strlen(d) / 4 * 3 + 8);
                        unsigned char* tmp = (unsigned char*)malloc((size_t)ncap);
                        if (tmp) {
                            int n = B64Dec(d, tmp, ncap);
                            /* 个别分片解出奇数字节会导致 16bit 样本错位产生噪声 */
                            if (n & 1) n--;
                            if (n > 0) {
                                if (pcmLen + (size_t)n > pcmCap) {
                                    size_t nc = (pcmLen + (size_t)n) * 2 + 4096;
                                    if (nc > 24000u * 2u * 60u) nc = 24000u * 2u * 60u;
                                    unsigned char* np = (size_t)(pcmLen + (size_t)n) <= nc ? (unsigned char*)realloc(pcm, nc) : NULL;
                                    if (np) { pcm = np; pcmCap = nc; }
                                }
                                if (pcm && pcmLen + (size_t)n <= pcmCap) { memcpy(pcm + pcmLen, tmp, (size_t)n); pcmLen += (size_t)n; }
                            }
                            free(tmp);
                        }
                    }
                } else if (type && !strcmp(type, "response.output_audio.done")) {
                    chunkDone = 1;
                }
                if (root) cJSON_Delete(root);
            }
            if (ok && !chunkDone) { ok = 0; if (err) snprintf(err, ecap, "朗读合成超时"); }
        }
    }
    WinHttpWebSocketClose(ws, WINHTTP_WEB_SOCKET_SUCCESS_CLOSE_STATUS, NULL, 0);
    WinHttpCloseHandle(ws);
    WinHttpCloseHandle(hs);
    free(mb);

    if (!ok || pcmLen < 800) {
        if (ok && err && !err[0]) snprintf(err, ecap, "实时语音未返回有效音频（%zu 字节）", pcmLen);
        free(pcm);
        return 0;
    }
    if (pcmLen > 24000 * 2 * 40) pcmLen = 24000 * 2 * 40; /* 最长 40 秒 */
    size_t total = 44 + pcmLen;
    unsigned char* wav = (unsigned char*)malloc(total);
    if (!wav) { free(pcm); if (err) snprintf(err, ecap, "内存不足"); return 0; }
    unsigned char* h = wav;
    memcpy(h, "RIFF", 4);
    unsigned int v32 = (unsigned int)(36 + pcmLen); memcpy(h + 4, &v32, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    v32 = 16; memcpy(h + 16, &v32, 4);
    unsigned short v16 = 1; memcpy(h + 20, &v16, 2);
    v16 = 1; memcpy(h + 22, &v16, 2);
    v32 = 24000; memcpy(h + 24, &v32, 4);
    v32 = 48000; memcpy(h + 28, &v32, 4);
    v16 = 2; memcpy(h + 32, &v16, 2);
    v16 = 16; memcpy(h + 34, &v16, 2);
    memcpy(h + 36, "data", 4);
    v32 = (unsigned int)pcmLen; memcpy(h + 40, &v32, 4);
    memcpy(wav + 44, pcm, pcmLen);
    free(pcm);
    char* b64 = B64Enc(wav, total);
    free(wav);
    if (!b64) { if (err) snprintf(err, ecap, "编码失败"); return 0; }
    if ((int)strlen(b64) + 5 > cap) {
        if (err) snprintf(err, ecap, "音频过大（%zu 字节）", total);
        free(b64);
        return 0;
    }
    snprintf(out, cap, "WAV:%s", b64);
    free(b64);
    return 1;
}
