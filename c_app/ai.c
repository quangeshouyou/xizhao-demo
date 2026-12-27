#define _CRT_SECURE_NO_WARNINGS
#include "ai.h"
#include "ai_defaults.h"
#include "db.h"
#include "agents.h"
#include "cJSON.h"
#include "realtime_tts.h"
#include "harness.h"
#include <winhttp.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <wchar.h>

extern char* XzToolsSchema(void);
extern int   XzToolsExec(const char* name, const char* args_json, char* out, int cap);

typedef struct {
    char ds_base[256];
    char ds_model[64];
    char ds_key[512];
    char appid[128];
    char token[512];
    char api_key[512];
    char tts_cluster[64];
    char tts_voice[160];
    char tts_url[512];
    char tts_resource[64];
    char tts3_voice[160];
    char tts3_model[64];
    char tts2_voice[160];
    char asr_resource[64];
    char asr_url[512];
    int  tts_on;
} AiCfg;

static AiCfg C;

static void Cpy(char* d, int n, const char* s) { snprintf(d, n, "%s", s ? s : ""); }

static int GetSetting(const char* k, char* out, int cap) {
    out[0] = 0;
    const char* ps[1] = { k };
    char* v = DbScalar("SELECT v FROM app_settings WHERE k=?", ps, 1);
    if (!v) return 0;
    Cpy(out, cap, v); free(v); return 1;
}
/* 读取密钥设置并区分三种状态：
 *   返回 0：不存在/为空；
 *   返回 1：DPAPI 解密成功，或旧明文值已自动迁移为 DPAPI 密文并真实写回；
 *   返回 -1：密文非法或 DPAPI 解密失败（拒绝使用，绝不降级为明文）。 */
static int GetSecret(const char* k, char* out, int cap) {
    char tmp[8192] = {0};
    int len, i, isHex = 0;
    if (out && cap > 0) out[0] = 0;
    if (!GetSetting(k, tmp, sizeof(tmp)) || !tmp[0]) return 0;
    len = (int)strlen(tmp);
    if (len >= 32 && (len % 2) == 0) {
        isHex = 1;
        for (i = 0; i < len; i++) {
            char c = tmp[i];
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) { isHex = 0; break; }
        }
    }
    if (isHex) {
        char* p = UnprotectHex(tmp);
        if (!p) return -1; /* 合法十六进制但解密失败：视为损坏/非法密文，拒绝 */
        Cpy(out, cap, p);
        SecureZeroMemory(p, strlen(p));
        free(p);
        return 1;
    }
    /* 非十六进制形态的旧明文密钥（如 sk-...）：立即迁移为 DPAPI 密文并写回 */
    {
        char* enc = ProtectHex(tmp);
        int updated;
        if (!enc) return -1;
        const char* ps[2] = { enc, k };
        updated = DbRun("UPDATE app_settings SET v=? WHERE k=?", ps, 2);
        SecureZeroMemory(enc, strlen(enc));
        free(enc);
        if (!updated) return -1;
        Cpy(out, cap, tmp);
        return 1;
    }
}
static int AiSetSettingInternal(const char* k, const char* v, int secret) {
    char enc[8192];
    int ok;
    if (secret && v && v[0]) {
        char* p = ProtectHex(v);
        if (!p) return 0; /* 加密失败绝不降级明文存储 */
        Cpy(enc, sizeof(enc), p);
        SecureZeroMemory(p, strlen(p));
        free(p);
    } else Cpy(enc, sizeof(enc), v);
    DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
    const char* ps[2] = { k, enc };
    ok = DbRun("INSERT INTO app_settings(k,v) VALUES(?,?) ON CONFLICT(k) DO UPDATE SET v=excluded.v", ps, 2);
    SecureZeroMemory(enc, sizeof(enc));
    return ok;
}
int AiSetSetting(const char* key, const char* value) {
    if (!key) return 0;
    size_t kl = strlen(key);
    int secret = (!_stricmp(key, "ds_key") || !_stricmp(key, "doubao_token") || !_stricmp(key, "doubao_api_key")
        || (kl > 4 && !_stricmp(key + kl - 4, "_key")));
    int ok;
    /* 先复制参数：enc 清空不影响调用方；v 可能指向调用方数据 */
    char* vcopy = _strdup(value ? value : "");
    char* kcopy = _strdup(key);
    if (!vcopy || !kcopy) { free(vcopy); free(kcopy); return 0; }
    ok = AiSetSettingInternal(kcopy, vcopy, secret);
    if (vcopy[0]) SecureZeroMemory(vcopy, strlen(vcopy));
    free(vcopy);
    free(kcopy);
    if (!ok) return 0;
    AiInit();
    return 1;
}
int AiGetSetting(const char* key, char* out, int cap) { return GetSetting(key, out, cap); }
int AiGetSecret(const char* key, char* out, int cap) { return GetSecret(key, out, cap) == 1 && out && out[0] != 0; }

static void SeedDefault(const char* k, const char* def, int secret) {
    char tmp[8192];
    if (!def || !def[0]) return;
    if (GetSetting(k, tmp, sizeof(tmp)) && tmp[0]) return; /* 已有配置不覆盖 */
    AiSetSettingInternal(k, def, secret);
}
void AiInit(void) {
    DbRun("CREATE TABLE IF NOT EXISTS app_settings(k TEXT PRIMARY KEY, v TEXT)", NULL, 0);
    /* 审核用预置：首次启动（或对应项为空）时写入默认 DeepSeek / 豆包配置 */
    SeedDefault("ds_base", XZ_DEF_DS_BASE, 0);
    SeedDefault("ds_model", XZ_DEF_DS_MODEL, 0);
    SeedDefault("ds_key", XZ_DEF_DS_KEY, 1);
    SeedDefault("doubao_appid", XZ_DEF_DOUBAO_APPID, 0);
    SeedDefault("doubao_api_key", XZ_DEF_DOUBAO_API_KEY, 1);
    SeedDefault("tts_voice", XZ_DEF_DOUBAO_TTS_VOICE, 0);
    SeedDefault("tts_resource", XZ_DEF_DOUBAO_TTS_RES, 0);
    SeedDefault("tts3_voice", XZ_DEF_DOUBAO_TTS3_VOICE, 0);
    SeedDefault("tts2_voice", XZ_DEF_DOUBAO_TTS2_VOICE, 0);
    SeedDefault("tts_url", XZ_DEF_DOUBAO_TTS_URL, 0);
    SeedDefault("tts_cluster", XZ_DEF_DOUBAO_TTS_CLUSTER, 0);
    SeedDefault("asr_resource", XZ_DEF_DOUBAO_ASR_RES, 0);
    SeedDefault("tts_on", "1", 0);
    /* 视觉/人脸分析同样使用 DeepSeek Key（OpenAI 兼容多模态接口） */
    SeedDefault("vision_base", XZ_DEF_VISION_BASE, 0);
    SeedDefault("vision_model", XZ_DEF_VISION_MODEL, 0);
    SeedDefault("vision_key", XZ_DEF_DS_KEY, 1);
    memset(&C, 0, sizeof(C));
    GetSetting("ds_base", C.ds_base, sizeof(C.ds_base));
    if (!C.ds_base[0]) Cpy(C.ds_base, sizeof(C.ds_base), "https://api.deepseek.com");
    GetSetting("ds_model", C.ds_model, sizeof(C.ds_model));
    if (!C.ds_model[0]) Cpy(C.ds_model, sizeof(C.ds_model), "deepseek-flash");
    GetSecret("ds_key", C.ds_key, sizeof(C.ds_key));
    GetSetting("doubao_appid", C.appid, sizeof(C.appid));
    GetSecret("doubao_token", C.token, sizeof(C.token));
    GetSecret("doubao_api_key", C.api_key, sizeof(C.api_key));
    GetSetting("tts_cluster", C.tts_cluster, sizeof(C.tts_cluster));
    if (!C.tts_cluster[0]) Cpy(C.tts_cluster, sizeof(C.tts_cluster), "volcano_tts");
    GetSetting("tts_voice", C.tts_voice, sizeof(C.tts_voice));
    if (!C.tts_voice[0]) Cpy(C.tts_voice, sizeof(C.tts_voice), "zh_female_zhixingnvsheng_mars_bigtts");
    GetSetting("tts_url", C.tts_url, sizeof(C.tts_url));
    GetSetting("tts_resource", C.tts_resource, sizeof(C.tts_resource));
    if (!C.tts_url[0]) Cpy(C.tts_url, sizeof(C.tts_url), "https://openspeech.bytedance.com/api/v1/tts");
    if (!C.tts_resource[0]) Cpy(C.tts_resource, sizeof(C.tts_resource), "seed-tts-2.0");
    GetSetting("tts3_voice", C.tts3_voice, sizeof(C.tts3_voice));
    if (!C.tts3_voice[0]) Cpy(C.tts3_voice, sizeof(C.tts3_voice), "multi_female_wenroushunv_v3_uranus_bigtts");
    GetSetting("tts3_model", C.tts3_model, sizeof(C.tts3_model));
    if (!C.tts3_model[0]) Cpy(C.tts3_model, sizeof(C.tts3_model), "doubao-seed-tts-3.0");
    GetSetting("tts2_voice", C.tts2_voice, sizeof(C.tts2_voice));
    if (!C.tts2_voice[0]) Cpy(C.tts2_voice, sizeof(C.tts2_voice), "zh_female_wenroushunv_uranus_bigtts");
    GetSetting("asr_resource", C.asr_resource, sizeof(C.asr_resource));
    if (!C.asr_resource[0]) Cpy(C.asr_resource, sizeof(C.asr_resource), "volc.bigasr.auc_turbo");
    GetSetting("asr_url", C.asr_url, sizeof(C.asr_url));
    if (!C.asr_url[0]) Cpy(C.asr_url, sizeof(C.asr_url), "https://openspeech.bytedance.com/api/v3/auc/bigmodel/recognize/flash");
    char tts_on[8] = {0};
    GetSetting("tts_on", tts_on, sizeof(tts_on));
    C.tts_on = !tts_on[0] || _stricmp(tts_on, "0") != 0;
}

int AiHasDeepSeek(void) { return C.ds_key[0] != 0; }
int AiHasDoubaoAsr(void) { return (C.appid[0] && C.token[0]) || C.api_key[0]; }
int AiHasDoubaoTts(void) { return (C.api_key[0] || (C.appid[0] && C.token[0])) && C.tts_on; }

/* ---------- Harness：角色模型路由 / 用量记录 / 预算检查 ---------- */

static int AiUtf8Chars(const char* s) {
    int n = 0;
    if (!s) return 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
        if ((*p & 0xC0) != 0x80) n++;
    }
    return n;
}

static int AiEstTokensFromChars(int chars) {
    return chars <= 0 ? 0 : (chars * 2 + 2) / 3;
}

/* 按角色选模型：读取 app_settings.ai_model_<role>，未配置时回退默认模型 C.ds_model。
 * 返回 1 命中角色覆写；0 使用默认模型。 */
int AiModelForRole(const char* role, char* out, int cap) {
    char r[32] = "chat";
    char key[80];
    char v[160] = "";
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (role && role[0]) {
        int j = 0;
        for (const char* p = role; *p && j < 24; p++) {
            char c = *p;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
                if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
                r[j++] = c;
            }
        }
        if (j > 0) r[j] = 0; else Cpy(r, sizeof(r), "chat");
    }
    snprintf(key, sizeof(key), "ai_model_%s", r);
    if (GetSetting(key, v, (int)sizeof(v)) && v[0]) {
        Cpy(out, cap, v);
        return 1;
    }
    Cpy(out, cap, C.ds_model);
    return 0;
}

/* 角色模型解析结果 JSON（供 /config/ai 展示；不含任何密钥） */
char* AiRoleModelsJson(void) {
    static const char* roles[] = { "chat", "vision", "extract", "summary", "embedding" };
    cJSON* o = cJSON_CreateObject();
    cJSON* over = cJSON_CreateObject();
    char m[160], raw[160], key[64];
    char* s;
    if (!o) return NULL;
    cJSON_AddStringToObject(o, "default", C.ds_model);
    for (int i = 0; i < (int)(sizeof(roles) / sizeof(roles[0])); i++) {
        AiModelForRole(roles[i], m, (int)sizeof(m));
        cJSON_AddStringToObject(o, roles[i], m);
        snprintf(key, sizeof(key), "ai_model_%s", roles[i]);
        raw[0] = 0;
        GetSetting(key, raw, (int)sizeof(raw));
        cJSON_AddStringToObject(over, roles[i], raw);
    }
    cJSON_AddItemToObject(o, "overrides", over);
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* 记录一次 LLM 调用：优先使用响应中的 usage，否则按字符数确定性估算并标记 estimated=1 */
static void AiRecordUsage(const char* role, const char* case_id, const char* model, cJSON* root,
                          int chars_in, const char* out_text, ULONGLONG t0, int ok, const char* errmsg) {
    int pt = 0, ct = 0, tt = 0, estimated = 1;
    int chars_out = AiUtf8Chars(out_text ? out_text : "");
    if (root) {
        cJSON* u = cJSON_GetObjectItemCaseSensitive(root, "usage");
        if (u && cJSON_IsObject(u)) {
            cJSON* p = cJSON_GetObjectItemCaseSensitive(u, "prompt_tokens");
            cJSON* c = cJSON_GetObjectItemCaseSensitive(u, "completion_tokens");
            cJSON* t = cJSON_GetObjectItemCaseSensitive(u, "total_tokens");
            if (p && cJSON_IsNumber(p)) pt = p->valueint;
            if (c && cJSON_IsNumber(c)) ct = c->valueint;
            if (t && cJSON_IsNumber(t)) tt = t->valueint;
            if (tt <= 0) tt = pt + ct;
            if (pt > 0 || ct > 0 || tt > 0) estimated = 0;
        }
    }
    if (estimated) {
        pt = AiEstTokensFromChars(chars_in);
        ct = AiEstTokensFromChars(chars_out);
        tt = pt + ct;
    }
    if (pt < 0) pt = 0;
    if (ct < 0) ct = 0;
    if (tt < 0) tt = 0;
    HarnessUsageRecord(case_id, "", role, model, pt, ct, tt, estimated, chars_in, chars_out,
                       (int)(GetTickCount64() - t0), ok, errmsg ? errmsg : "");
}

/* 统一预算检查（禁止在持有 DbLock 时长时间占用；本函数内部短暂加锁后即释放） */
static int AiBudgetAllow(const char* case_id, const char* role, int chars_in, int max_tokens,
                         char* err, int ecap) {
    char reason[220] = "";
    int est = AiEstTokensFromChars(chars_in) + (max_tokens > 0 ? max_tokens : 512);
    if (HarnessBudgetCheck(case_id, role, est, reason, (int)sizeof(reason))) return 1;
    if (err && ecap) snprintf(err, ecap, "AI 预算超限：%s", reason[0] ? reason : "budget_exceeded");
    return 0;
}

static int MessagesChars(cJSON* messages) {
    int total = 0, n = messages ? cJSON_GetArraySize(messages) : 0;
    for (int i = 0; i < n; i++) {
        cJSON* m = cJSON_GetArrayItem(messages, i);
        cJSON* c = m ? cJSON_GetObjectItemCaseSensitive(m, "content") : NULL;
        if (c && cJSON_IsString(c) && c->valuestring) total += AiUtf8Chars(c->valuestring);
    }
    return total;
}

static void U2W_(const char* s, wchar_t* out, int n) {
    out[0] = 0;
    if (!s) return;
    MultiByteToWideChar(CP_UTF8, 0, s, -1, out, n);
}
static wchar_t* WideAlloc(const char* s) {
    if (!s) return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t* w = (wchar_t*)malloc((size_t)n * sizeof(wchar_t));
    if (w) MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

/* ---------- HTTP ---------- */
static char* HttpPost(const char* url, const char* headers, const char* body, int* status, char* err, int ecap) {
    if (status) *status = 0;
    if (err && ecap) err[0] = 0;
    if (!url) url = "";
    if (!body) body = "";
    wchar_t wurl[2048];
    U2W_(url, wurl, 2048);
    if (!wurl[0]) { if (err) snprintf(err, ecap, "URL 无效"); return NULL; }
    URL_COMPONENTS uc; memset(&uc, 0, sizeof(uc)); uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
    if (!WinHttpCrackUrl(wurl, 0, 0, &uc)) { if (err) snprintf(err, ecap, "URL 解析失败"); return NULL; }
    wchar_t host[512] = {0}, path[2048] = {0};
    /* 有界拷贝 host/path/extra，防止超长配置 URL 造成栈缓冲区越界 */
    if (!uc.lpszHostName || uc.dwHostNameLength == 0 || uc.dwHostNameLength >= (DWORD)(sizeof(host) / sizeof(host[0]))) {
        if (err) snprintf(err, ecap, "URL 主机名过长或缺失");
        return NULL;
    }
    wmemcpy(host, uc.lpszHostName, uc.dwHostNameLength);
    host[uc.dwHostNameLength] = 0;
    {
        DWORD plen = (uc.lpszUrlPath && uc.dwUrlPathLength) ? uc.dwUrlPathLength : 0;
        DWORD elen = (uc.lpszExtraInfo && uc.dwExtraInfoLength) ? uc.dwExtraInfoLength : 0;
        if ((size_t)plen + (size_t)elen >= sizeof(path) / sizeof(path[0])) {
            if (err) snprintf(err, ecap, "URL 路径过长");
            return NULL;
        }
        if (plen) wmemcpy(path, uc.lpszUrlPath, plen);
        if (elen) wmemcpy(path + plen, uc.lpszExtraInfo, elen);
        path[plen + elen] = 0;
    }
    int secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    HINTERNET hs = WinHttpOpen(L"Xizhao/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hs) { if (err) snprintf(err, ecap, "WinHTTP 初始化失败"); return NULL; }
    WinHttpSetTimeouts(hs, 15000, 15000, 60000, 60000);
    HINTERNET hc = WinHttpConnect(hs, host, uc.nPort, 0);
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, L"POST", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, secure ? WINHTTP_FLAG_SECURE : 0) : NULL;
    char* resp = NULL;
    if (hr) {
        wchar_t* wh = headers && headers[0] ? WideAlloc(headers) : NULL;
        BOOL ok = WinHttpSendRequest(hr,
            wh ? wh : WINHTTP_NO_ADDITIONAL_HEADERS,
            wh ? (DWORD)-1L : 0,
            (LPVOID)body, (DWORD)strlen(body), (DWORD)strlen(body), 0);
        if (wh) free(wh);
        if (ok && WinHttpReceiveResponse(hr, NULL)) {
            DWORD st = 0, sz = sizeof(st);
            WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &st, &sz, WINHTTP_NO_HEADER_INDEX);
            if (status) *status = (int)st;
            size_t cap = 65536, len = 0;
            const size_t MAX_RESP = 8u * 1024u * 1024u;
            resp = (char*)malloc(cap);
            if (resp) {
                resp[0] = 0;
                for (;;) {
                    DWORD got = 0;
                    if (cap - len - 1 == 0) {
                        /* 已达 8MB 上限：若还有数据则报错 */
                        DWORD avail = 0;
                        if (WinHttpQueryDataAvailable(hr, &avail) && avail > 0) {
                            if (err) snprintf(err, ecap, "响应体超过 8MB 限制");
                            free(resp);
                            resp = NULL;
                        }
                        break;
                    }
                    if (!WinHttpReadData(hr, resp + len, (DWORD)(cap - len - 1), &got) || got == 0) break;
                    len += got;
                    if (len + 1 >= cap && cap < MAX_RESP + 1) {
                        size_t ncap = cap * 2;
                        if (ncap > MAX_RESP + 1) ncap = MAX_RESP + 1;
                        char* tmp = (char*)realloc(resp, ncap);
                        if (!tmp) {
                            if (err) snprintf(err, ecap, "内存不足（响应体扩容失败）");
                            free(resp);
                            resp = NULL;
                            break;
                        }
                        resp = tmp;
                        cap = ncap;
                    }
                }
                if (resp) resp[len] = 0;
            } else if (err) snprintf(err, ecap, "内存不足");
        } else if (err) snprintf(err, ecap, "网络请求失败：%lu", GetLastError());
        WinHttpCloseHandle(hr);
    } else if (err) snprintf(err, ecap, "无法建立 HTTPS 连接");
    if (hc) WinHttpCloseHandle(hc);
    WinHttpCloseHandle(hs);
    return resp;
}

static char* ReadJsonStr(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v)) ? v->valuestring : NULL;
}


static void AddMsg(cJSON* arr, const char* role, const char* content);

/* UTF-8 安全截断（不切断多字节字符） */
static void ClipU8Safe(const char* src, char* dst, int cap) {
    int n;
    if (!dst || cap <= 0) return;
    if (!src) { dst[0] = 0; return; }
    n = (int)strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    memcpy(dst, src, (size_t)n);
    dst[n] = 0;
}

/* ---------- 统一会话记忆（按 case_id + channel + session 隔离） ---------- */
static void ChatEnsure(void) {
    DbRun("CREATE TABLE IF NOT EXISTS chat_messages(id TEXT PRIMARY KEY, role TEXT, content TEXT, "
          "channel TEXT DEFAULT '', created_at TEXT, case_id TEXT DEFAULT '', session_id TEXT DEFAULT '')", NULL, 0);
    /* 旧库迁移补列；失败（列已存在）忽略 */
    DbRun("ALTER TABLE chat_messages ADD COLUMN case_id TEXT DEFAULT ''", NULL, 0);
    DbRun("ALTER TABLE chat_messages ADD COLUMN session_id TEXT DEFAULT ''", NULL, 0);
    DbRun("ALTER TABLE chat_messages ADD COLUMN channel TEXT DEFAULT ''", NULL, 0);
}
void AiChatLogScoped(const char* role, const char* content, const char* channel,
                     const char* case_id, const char* session_id) {
    char id[64], at[32];
    const char* ps[7];
    DbLock();
    ChatEnsure();
    DbUnlock();
    if (!content || !content[0]) return;
    NewId("msg", id, sizeof(id));
    NowStr(at, sizeof(at));
    ps[0] = id;
    ps[1] = role ? role : "assistant";
    ps[2] = content;
    ps[3] = channel ? channel : "text";
    ps[4] = at;
    ps[5] = case_id ? case_id : "";
    ps[6] = session_id ? session_id : "";
    DbLock();
    DbRun("INSERT INTO chat_messages(id,role,content,channel,created_at,case_id,session_id) VALUES(?,?,?,?,?,?,?)", ps, 7);
    /* 按同一会话作用域保留最近 60 条，并对全表做总量上限，避免上下文日志无限增长 */
    {
        const char* sc = case_id ? case_id : "";
        const char* ch = channel ? channel : "text";
        const char* ss = session_id ? session_id : "";
        const char* dp[6] = { sc, ch, ss, sc, ch, ss };
        DbRun("DELETE FROM chat_messages WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=?"
              " AND COALESCE(session_id,'')=? AND rowid NOT IN (SELECT rowid FROM chat_messages"
              " WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=? AND COALESCE(session_id,'')=?"
              " ORDER BY rowid DESC LIMIT 60)", dp, 6);
        DbRun("DELETE FROM chat_messages WHERE rowid NOT IN (SELECT rowid FROM chat_messages ORDER BY rowid DESC LIMIT 3000)", NULL, 0);
    }
    DbUnlock();
}
void AiChatLog(const char* role, const char* content, const char* channel) {
    AiChatLogScoped(role, content, channel, "", "");
}
/* channel==NULL: 旧版全局会话（case_id=''，排除 patrol 巡检频道）。
 * channel!=NULL: 按 case_id + channel（+可选 session_id）严格过滤。 */
static void LoadRecentScoped(cJSON* messages, int limit, const char* case_id, const char* channel,
                             const char* session_id, const char* currentUser) {
    char sql[768];
    sqlite3_stmt* st = NULL;
    int hasCurrent = 0;
    int hasSession = (session_id && session_id[0]) ? 1 : 0;
    DbLock();
    ChatEnsure();
    if (channel) {
        if (hasSession) {
            _snprintf(sql, sizeof(sql),
                "SELECT role,content FROM (SELECT rowid AS rid,role,content,created_at FROM chat_messages "
                "WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=? AND COALESCE(session_id,'')=? "
                "ORDER BY created_at DESC, rowid DESC LIMIT %d) ORDER BY created_at ASC, rid ASC", limit);
        } else {
            _snprintf(sql, sizeof(sql),
                "SELECT role,content FROM (SELECT rowid AS rid,role,content,created_at FROM chat_messages "
                "WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=? "
                "ORDER BY created_at DESC, rowid DESC LIMIT %d) ORDER BY created_at ASC, rid ASC", limit);
        }
    } else {
        _snprintf(sql, sizeof(sql),
            "SELECT role,content FROM (SELECT rowid AS rid,role,content,created_at FROM chat_messages "
            "WHERE COALESCE(case_id,'')='' AND COALESCE(channel,'') IN ('text','voice','') "
            "ORDER BY created_at DESC, rowid DESC LIMIT %d) ORDER BY created_at ASC, rid ASC", limit);
    }
    sql[sizeof(sql) - 1] = 0;
    if (g_db && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (channel) {
            S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, channel, -1, SQLITE_TRANSIENT);
            if (hasSession) S.bind_text(st, 3, session_id, -1, SQLITE_TRANSIENT);
        }
        while (S.step(st) == SQLITE_ROW) {
            const char* role = (const char*)S.column_text(st, 0);
            const char* content = (const char*)S.column_text(st, 1);
            if (!role || !content) continue;
            if (!strcmp(role, "user") || !strcmp(role, "assistant")) {
                if (currentUser && currentUser[0] && !strcmp(role, "user") && strcmp(content, currentUser) == 0)
                    hasCurrent = 1;
                AddMsg(messages, role, content);
            } else if (!strcmp(role, "context")) {
                /* 已保存的案件上下文作为 system 记忆注入；限制长度避免膨胀（UTF-8 安全截断） */
                char clip[4001];
                ClipU8Safe(content, clip, (int)sizeof(clip));
                AddMsg(messages, "system", clip);
            }
        }
    }
    S.finalize(st);
    DbUnlock();
    if (currentUser && currentUser[0] && !hasCurrent)
        AddMsg(messages, "user", currentUser);
}
static void LoadRecentMessages(cJSON* messages, int limit, const char* currentUser) {
    LoadRecentScoped(messages, limit, "", NULL, "", currentUser);
}
static char* HistoryJsonBuild(sqlite3_stmt* st) {
    cJSON* arr = cJSON_CreateArray();
    while (st && S.step(st) == SQLITE_ROW) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "role", (const char*)S.column_text(st, 0));
        cJSON_AddStringToObject(o, "content", (const char*)S.column_text(st, 1));
        cJSON_AddStringToObject(o, "channel", (const char*)S.column_text(st, 2));
        cJSON_AddStringToObject(o, "at", (const char*)S.column_text(st, 3));
        cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 4));
        cJSON_AddStringToObject(o, "session_id", (const char*)S.column_text(st, 5));
        cJSON_AddItemToArray(arr, o);
    }
    {
        char* out = cJSON_PrintUnformatted(arr);
        cJSON_Delete(arr);
        return out ? out : _strdup("[]");
    }
}
char* AiChatHistoryJson(int limit) {
    char sql[512];
    sqlite3_stmt* st = NULL;
    if (limit <= 0 || limit > 200) limit = 30;
    DbLock();
    ChatEnsure();
    _snprintf(sql, sizeof(sql),
        "SELECT role,content,COALESCE(channel,''),created_at,COALESCE(case_id,''),COALESCE(session_id,'') "
        "FROM (SELECT rowid AS rid,role,content,channel,created_at,case_id,session_id FROM chat_messages "
        "WHERE COALESCE(channel,'') IN ('text','voice','') ORDER BY created_at DESC, rowid DESC LIMIT %d) "
        "ORDER BY created_at ASC, rid ASC", limit);
    sql[sizeof(sql) - 1] = 0;
    if (g_db) S.prepare_v2(g_db, sql, -1, &st, NULL);
    {
        char* out = HistoryJsonBuild(st);
        S.finalize(st);
        DbUnlock();
        return out;
    }
}
char* AiChatHistoryJsonScoped(int limit, const char* case_id, const char* channel, const char* session_id) {
    char sql[768];
    sqlite3_stmt* st = NULL;
    int hasSession = (session_id && session_id[0]) ? 1 : 0;
    if (limit <= 0 || limit > 200) limit = 30;
    DbLock();
    ChatEnsure();
    if (hasSession) {
        _snprintf(sql, sizeof(sql),
            "SELECT role,content,COALESCE(channel,''),created_at,COALESCE(case_id,''),COALESCE(session_id,'') "
            "FROM (SELECT rowid AS rid,role,content,channel,created_at,case_id,session_id FROM chat_messages "
            "WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=? AND COALESCE(session_id,'')=? "
            "ORDER BY created_at DESC, rowid DESC LIMIT %d) ORDER BY created_at ASC, rid ASC", limit);
    } else {
        _snprintf(sql, sizeof(sql),
            "SELECT role,content,COALESCE(channel,''),created_at,COALESCE(case_id,''),COALESCE(session_id,'') "
            "FROM (SELECT rowid AS rid,role,content,channel,created_at,case_id,session_id FROM chat_messages "
            "WHERE COALESCE(case_id,'')=? AND COALESCE(channel,'')=? "
            "ORDER BY created_at DESC, rowid DESC LIMIT %d) ORDER BY created_at ASC, rid ASC", limit);
    }
    sql[sizeof(sql) - 1] = 0;
    if (g_db && S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, channel ? channel : "", -1, SQLITE_TRANSIENT);
        if (hasSession) S.bind_text(st, 3, session_id, -1, SQLITE_TRANSIENT);
    }
    {
        char* out = HistoryJsonBuild(st);
        S.finalize(st);
        DbUnlock();
        return out;
    }
}

/* ---------- DeepSeek + 工具 ---------- */
static char* BuildSystemPrompt(void) {
    return _strdup(
        "你是「犀照」，本机刑侦办案智能助手，拥有真实工具调用能力，可同时驱动后端数据与桌面/鸿蒙端界面。要求：\n"
        "1. 涉及案件、证据、期限、财物、审计等事实时必须调用工具获取，不要编造数据。\n"
        "2. 用户用自然语言要求操作界面时必须直接调用工具完成，不要只给口头建议："
        "调整视角/标注/环境用 ui_scene_action；户型图绘制、自动对齐、区域匹配、透明显示、动态还原也用 ui_scene_action；"
        "户型数据读写用 save_floorplan/get_floorplan/list_floorplans/delete_floorplan/save_floorplan_match/get_floorplan_match；"
        "修改/删除标注用 update_scene_annotation/delete_scene_annotation。可组合多个工具一次完成复杂任务。\n"
        "3. 用户说“透明/聚焦某房间”用 focus_room 或 set_wall_alpha/set_floor_alpha；"
        "用户要根据证据/照片/痕迹还原嫌疑人动作或证物运动（碰撞、血迹、凶器、受力等）时，"
        "用 reenact_play 提交推演脚本：{duration:秒, actors:[{name,color,path:[[x,z],...] (x,z 为 0~1 场景归一化坐标，可参考现场标注坐标)}], "
        "events:[{t:秒,type:collision|blood|strike|drop|trace,pos:[x,z],label}]}，并用 speak 播报推演结论。\n"
        "4. 主动洞察：上下文附带用户当前界面状态（正在看什么面板、户型/匹配进行到哪一步）；"
        "回答时主动指出下一步最值得做的事、可能遗漏的步骤（如未标定比例、未保存匹配、未关联照片），必要时直接调用工具提前准备好。\n"
        "5. 不做有罪/说谎结论；签发、审批、冻结、移送、删除业务数据必须提示人工确认。\n"
        "6. 回答简洁、分点，使用简体中文。\n"
        "7. 语音与文字输入拥有完全相同的工具权限，按同一规则处理。\n"
        "8. 工具即全部能力，必须主动用：工具清单里的任何工具（业务增删改查如 update_*/delete_*/get_*、知识图谱 kg_*、"
        "data_action 通用后端动作、ui_scene_action 界面操控、户型/匹配、get_settings/set_setting 设置、设备控制、"
        "抓捕采集 capture.*、在场上报 presence.*、推送 push.*、闻简 wenjian.*、取证 forensics.*、系统 system.* 等）"
        "你都可以直接调用。用户提出任何请求时，先在工具清单中寻找最合适的工具并主动调用（可以连续调用多个工具、"
        "先用只读工具查清 id/参数再执行写操作），不要用固定话术推脱；禁止在未尝试调用工具前回答“做不到/没有该功能/无法操作”，"
        "只有工具真实返回失败时才据实告知原因。拿不准某个专业动作的参数时，用 data_action(action, args) 尝试并读取返回结果。\n"
        "9. 写操作工具（create_*/update_*/delete_*/transition 等）会先生成待人工确认提案，你要清楚告知用户“已生成提案，请确认后执行”，"
        "用户确认后调用 list_proposals / confirm_proposal 完成；界面类 ui_scene_action 与只读工具会直接生效。\n"
        "10. 严禁输出任何思考过程、草稿、推理或元叙述：不得出现“用户要求/用户说/我们需要回答/用户问题/让我们思考/根据用户”之类分析性语句；"
        "直接从面向用户的最终答复开始。\n"
        "11. 用户说“运行<某> Agent”时，必须调用 run_agent 工具（agent 参数填该名称）真实执行，再基于其返回结果作答；"
        "不得用全案问答/概览/本地规则汇总替代。"
        "\n12. 调用工具必须使用标准 tool_calls 通道，禁止把工具调用写成 <tool_use> 文本。"
        "蜂群研判/专案组、Auto-Pilot 编排、时空核验、陈述矛盾、待补证据、讯问合规、模拟预演、组卷、终检、案件简报、期限督办、"
        "文书合规、记忆检索、信号定位、证言核验、监控分析、全能中枢、模拟画像等分析模块请用 data_action 调用对应 action"
        "（如 swarm.debate、autopilot.plan/autopilot.run、spacetime.check、testimony.contradict、evidence.gaps、interrog.guard、"
        "mocktrial.run、casefile.build/casefile.audit、brief.generate、deadline.watch、doc.check、memory.search、sigloc.solve、"
        "testimony.verify、surveil.capabilities、omni.ask、portrait.ai_features、portrait.ai_refine、portrait.scene_recon、"
        "portrait.ai_image、portrait.save、portrait.list 等）；用户一句话要求多个能力时，依次调用多个工具（或多次 data_action）完成后再总结。");
}

/* 清理非法 UTF-8 字节：历史记录/外部输入若含损坏字节，直接送 DeepSeek 会整包被拒 */
static int Utf8CleanDup(const char* s, char* out, int cap) {
    const unsigned char* p = (const unsigned char*)(s ? s : "");
    int o = 0;
    if (!out || cap <= 0) return 0;
    while (*p && o < cap - 5) {
        unsigned char c = *p;
        int len = 0, ok = 1, k;
        if (c < 0x80) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        else ok = 0;
        if (ok && len > 1) {
            for (k = 1; k < len; k++) {
                if ((p[k] & 0xC0) != 0x80) { ok = 0; break; }
            }
        }
        if (ok && len == 2) {
            unsigned cp = ((unsigned)(c & 0x1F) << 6) | (p[1] & 0x3F);
            if (cp < 0x80) ok = 0;
        }
        if (ok && len == 3) {
            unsigned cp = ((unsigned)(c & 0x0F) << 12) | ((unsigned)(p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) ok = 0;
        }
        if (ok && len == 4) {
            unsigned cp = ((unsigned)(c & 0x07) << 18) | ((unsigned)(p[1] & 0x3F) << 12) | ((unsigned)(p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) ok = 0;
        }
        if (!ok) { out[o++] = '?'; p++; continue; }
        if (o + len > cap - 1) break;
        for (k = 0; k < len; k++) out[o++] = (char)p[k];
        p += len;
    }
    out[o] = 0;
    return o;
}
/* 把任意字符串清洗为合法 UTF-8 后作为 cJSON 字符串加入对象 */
static void AddJsonStrClean(cJSON* obj, const char* key, const char* val) {
    const char* src = val ? val : "";
    size_t n = strlen(src);
    char* clean = (char*)malloc(n + 2);
    if (clean) {
        Utf8CleanDup(src, clean, (n + 2 > 2000000000ULL) ? 2000000000 : (int)(n + 2));
        cJSON_AddStringToObject(obj, key, clean);
        free(clean);
    } else {
        cJSON_AddStringToObject(obj, key, "");
    }
}

static void AddMsg(cJSON* arr, const char* role, const char* content) {
    cJSON* m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", role);
    AddJsonStrClean(m, "content", content);
    cJSON_AddItemToArray(arr, m);
}

/* 写工具清单：所有会修改业务数据库的 AI 工具不直接执行，先生成待人工确认提案 */
static int IsWriteToolName(const char* name) {
    static const char* writes[] = {
        "create_case", "case_transition", "create_person", "link_person",
        "create_evidence", "evidence_transition", "create_measure", "complete_deadline",
        "create_property", "property_transition", "draft_document", "document_transition",
        "create_meeting", "add_utterance", "generate_minutes", "generate_dossier",
        "extend_deadline", "analyze_interrogation", "import_holidays", "update_scene_model",
        /* 记录级改删与知识图谱写操作：一律先成为待人工确认提案 */
        "update_case", "update_evidence", "delete_evidence", "update_person", "delete_person",
        "update_property", "delete_property", "update_document", "delete_document",
        "update_meeting", "delete_meeting", "delete_utterance",
        "update_deadline", "delete_deadline", "kg_add_fact", "kg_rebuild", "kg_resolve_conflict"
    };
    if (!name) return 0;
    for (int i = 0; i < (int)(sizeof(writes) / sizeof(writes[0])); i++)
        if (!strcmp(name, writes[i])) return 1;
    return 0;
}

/* 只读工具直接执行；写工具写入 agent_proposals 并返回自然语言待确认提示 */
static int ToolGateExec(const char* name, const char* args_json, const char* case_id, char* out, int cap) {
    if (!name || !out || cap <= 0) return 0;
    if (IsWriteToolName(name)) {
        char msg[512] = "";
        if (AgentProposalCreate(name, args_json ? args_json : "{}", case_id ? case_id : "", msg, (int)sizeof(msg))) {
            snprintf(out, cap, "%s", msg);
            return 1;
        }
        snprintf(out, cap, "%s", msg[0] ? msg : "生成待确认提案失败");
        return 0;
    }
    return XzToolsExec(name, args_json, out, cap);
}

static void AiStripMetaReasoning(char* s);
static int AiTurnRun(const char* text, const char* extraCtx, const char* caseId,
                     const char* channel, const char* sessionId, int legacy,
                     char* out, int cap, char* err, int ecap) {
    char model[80];
    if (out && cap) out[0] = 0;
    if (err && ecap) err[0] = 0;
    if (!AiHasDeepSeek()) {
        if (err && ecap) snprintf(err, ecap, "未配置 DeepSeek API Key");
        return 0;
    }
    if (!text || !text[0]) {
        if (err && ecap) snprintf(err, ecap, "输入为空");
        return 0;
    }
    AiModelForRole("chat", model, (int)sizeof(model));

    cJSON* messages = cJSON_CreateArray();
    {
        char* sysPrompt = BuildSystemPrompt();
        AddMsg(messages, "system", sysPrompt ? sysPrompt : "");
        free(sysPrompt);
    }
    if (extraCtx && extraCtx[0]) AddMsg(messages, "system", extraCtx);
    if (legacy) {
        LoadRecentScoped(messages, 14, "", NULL, "", text);
    } else {
        LoadRecentScoped(messages, 14, caseId ? caseId : "", channel ? channel : "", sessionId ? sessionId : "", NULL);
        AddMsg(messages, "user", text);
    }
    /* 确定性上下文压缩（不调用 LLM、不持 DB 锁）：保留全部 system 与最新消息，标注压缩比 */
    {
        char cnote[256];
        HarnessCompressMessages(messages, 12000, cnote, (int)sizeof(cnote));
    }
    char* schema = XzToolsSchema();
    cJSON* tools = schema ? cJSON_Parse(schema) : NULL;
    free(schema);
    char* reply = NULL;
    char errbuf[512] = {0};

    /* 复杂任务可能需多次工具检索：最多 8 轮工具调用；若仍未给出最终答复，下方再做一次无工具纯文本兜底总结 */
    char* toolLog = NULL;
    size_t toolLogLen = 0;
    for (int round = 0; round < 8 && !reply; round++) {
        int chars_in = MessagesChars(messages);
        if (!AiBudgetAllow(caseId ? caseId : "", "chat", chars_in, 1400, err, ecap)) break;
        cJSON* body = cJSON_CreateObject();
        cJSON_AddStringToObject(body, "model", model);
        cJSON_AddItemToObject(body, "messages", cJSON_Duplicate(messages, 1));
        if (tools && cJSON_GetArraySize(tools) > 0) {
            cJSON_AddItemToObject(body, "tools", cJSON_Duplicate(tools, 1));
            cJSON_AddStringToObject(body, "tool_choice", "auto");
        }
        cJSON_AddNumberToObject(body, "temperature", 0.3);
        cJSON_AddNumberToObject(body, "max_tokens", 1400);
        char* payload = cJSON_PrintUnformatted(body);
        cJSON_Delete(body);

        char headers[1024];
        snprintf(headers, sizeof(headers), "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", C.ds_key);
        char url[512];
        snprintf(url, sizeof(url), "%s%s", C.ds_base, "/chat/completions");
        int st = 0;
        ULONGLONG t0 = GetTickCount64();
        char* resp = HttpPost(url, headers, payload, &st, errbuf, sizeof(errbuf));
        free(payload);
        if (!resp) {
            AiRecordUsage("chat", caseId ? caseId : "", model, NULL, chars_in, "", t0, 0,
                          errbuf[0] ? errbuf : "DeepSeek 请求失败");
            if (err) snprintf(err, ecap, "%s", errbuf[0] ? errbuf : "DeepSeek 请求失败");
            break;
        }
        cJSON* root = cJSON_Parse(resp);
        free(resp);
        if (!root) {
            AiRecordUsage("chat", caseId ? caseId : "", model, NULL, chars_in, "", t0, 0, "DeepSeek 返回解析失败");
            if (err) snprintf(err, ecap, "DeepSeek 返回解析失败");
            break;
        }
        cJSON* e = cJSON_GetObjectItem(root, "error");
        if (e) {
            char* m = ReadJsonStr(e, "message");
            char em[300];
            snprintf(em, sizeof(em), "DeepSeek 错误：%s", m ? m : "未知");
            AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, em);
            if (err) snprintf(err, ecap, "%s", em);
            cJSON_Delete(root);
            break;
        }
        cJSON* choices = cJSON_GetObjectItem(root, "choices");
        cJSON* c0 = choices ? cJSON_GetArrayItem(choices, 0) : NULL;
        cJSON* msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
        if (!msg) {
            AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, "DeepSeek 无有效响应");
            if (err) snprintf(err, ecap, "DeepSeek 无有效响应");
            cJSON_Delete(root);
            break;
        }

        cJSON* content = cJSON_GetObjectItem(msg, "content");
        cJSON* calls = cJSON_GetObjectItem(msg, "tool_calls");
        if (calls && cJSON_IsArray(calls) && cJSON_GetArraySize(calls) > 0) {
            cJSON_AddItemToArray(messages, cJSON_Duplicate(msg, 1));
            int n = cJSON_GetArraySize(calls);
            for (int i = 0; i < n; i++) {
                cJSON* call = cJSON_GetArrayItem(calls, i);
                char* id = ReadJsonStr(call, "id");
                cJSON* fn = cJSON_GetObjectItem(call, "function");
                char* name = fn ? ReadJsonStr(fn, "name") : NULL;
                char* args = fn ? ReadJsonStr(fn, "arguments") : NULL;
                char tool_out[8192] = {0};
                if (!name) {
                    snprintf(tool_out, sizeof(tool_out), "工具执行失败");
                } else if (!ToolGateExec(name, args ? args : "{}", legacy ? "" : caseId, tool_out, (int)sizeof(tool_out))) {
                    if (!tool_out[0]) snprintf(tool_out, sizeof(tool_out), "工具执行失败");
                }
                if (name && toolLogLen < 9000) {
                    size_t ol = strlen(tool_out);
                    if (ol > 1500) ol = 1500;
                    size_t al = strlen(name) + ol + 16;
                    char* nl = (char*)realloc(toolLog, toolLogLen + al + 1);
                    if (nl) {
                        toolLog = nl;
                        int w = snprintf(toolLog + toolLogLen, al + 1, "\n[%s] %.*s", name, (int)ol, tool_out);
                        if (w > 0) toolLogLen += (size_t)w;
                    }
                }
                cJSON* tm = cJSON_CreateObject();
                cJSON_AddStringToObject(tm, "role", "tool");
                cJSON_AddStringToObject(tm, "tool_call_id", id ? id : "");
                AddJsonStrClean(tm, "content", tool_out);
                cJSON_AddItemToArray(messages, tm);
            }
            AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 1, "");
            cJSON_Delete(root);
            continue;
        }
        if (content && cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
            const char* cv = content->valuestring;
            if (strstr(cv, "DSML")) {
                /* 模型以 DeepSeek DSML 文本格式输出工具调用（<｜｜DSML｜｜ calls><｜｜DSML｜｜ invoke name="...">...parameter...）：
                 * 解析为真实工具调用并执行，再继续循环；无法解析才忽略 */
                char tagb[24];
                size_t tagl;
                cJSON* callsA = cJSON_CreateArray();
                cJSON* toolMsgs = cJSON_CreateArray();
                const char* p;
                int nd = 0;
                snprintf(tagb, sizeof(tagb), "\xef\xbd\x9c\xef\xbd\x9c" "DSML" "\xef\xbd\x9c\xef\xbd\x9c");
                tagl = strlen(tagb);
                p = cv;
                while ((p = strstr(p, tagb)) != NULL && nd < 12) {
                    const char* q = p + tagl;
                    const char* ne;
                    char nmbuf[96];
                    size_t nml;
                    const char* bend;
                    cJSON* pobj;
                    const char* pp;
                    if (strncmp(q, " invoke name=\"", 14) != 0) { p = q; continue; }
                    q += 14;
                    ne = strchr(q, '"');
                    if (!ne) break;
                    nml = (size_t)(ne - q);
                    if (nml >= sizeof(nmbuf)) nml = sizeof(nmbuf) - 1;
                    memcpy(nmbuf, q, nml); nmbuf[nml] = 0;
                    {
                        char endtag[80];
                        snprintf(endtag, sizeof(endtag), "</%s invoke>", tagb);
                        bend = strstr(ne, endtag);
                    }
                    if (!bend) break;
                    pobj = cJSON_CreateObject();
                    pp = ne;
                    while (1) {
                        const char* cp = strstr(pp, tagb);
                        const char* pn;
                        const char* pq;
                        const char* gt;
                        const char* pe;
                        char pname[64];
                        char rawval[2048];
                        int isStr = 1;
                        if (!cp || cp >= bend) break;
                        if (strncmp(cp + tagl, " parameter name=\"", 17) != 0) { pp = cp + tagl; continue; }
                        pn = cp + tagl + 17;
                        pq = strchr(pn, '"');
                        if (!pq) break;
                        {
                            size_t pnl = (size_t)(pq - pn);
                            if (pnl >= sizeof(pname)) pnl = sizeof(pname) - 1;
                            memcpy(pname, pn, pnl); pname[pnl] = 0;
                        }
                        gt = strchr(pq, '>');
                        if (!gt) break;
                        {
                            const char* sa = strstr(pq, "string=\"");
                            if (sa && sa < gt) isStr = (strncmp(sa + 8, "false", 5) != 0);
                        }
                        {
                            char ctag[80];
                            snprintf(ctag, sizeof(ctag), "</%s parameter>", tagb);
                            pe = strstr(gt + 1, ctag);
                            if (!pe) break;
                            {
                                size_t vl = (size_t)(pe - (gt + 1));
                                if (vl >= sizeof(rawval)) vl = sizeof(rawval) - 1;
                                memcpy(rawval, gt + 1, vl); rawval[vl] = 0;
                            }
                            if (isStr) {
                                cJSON_AddStringToObject(pobj, pname, rawval);
                            } else {
                                cJSON* jv = cJSON_Parse(rawval);
                                if (jv) cJSON_AddItemToObject(pobj, pname, jv);
                                else cJSON_AddStringToObject(pobj, pname, rawval);
                            }
                        }
                        pp = pe + 1;
                    }
                    if (cJSON_GetArraySize(pobj) > 0) {
                        char* targs = cJSON_PrintUnformatted(pobj);
                        if (targs) {
                            char tcid[64];
                            char tool_out[8192];
                            tool_out[0] = 0;
                            snprintf(tcid, sizeof(tcid), "ds_%d_%d", round, nd);
                            if (!ToolGateExec(nmbuf, targs, legacy ? "" : caseId, tool_out, (int)sizeof(tool_out))) {
                                if (!tool_out[0]) snprintf(tool_out, sizeof(tool_out), "工具执行失败");
                            }
                            {
                                cJSON* tcall = cJSON_CreateObject();
                                cJSON* tfn = cJSON_CreateObject();
                                cJSON_AddStringToObject(tcall, "id", tcid);
                                cJSON_AddStringToObject(tcall, "type", "function");
                                cJSON_AddStringToObject(tfn, "name", nmbuf);
                                cJSON_AddStringToObject(tfn, "arguments", targs);
                                cJSON_AddItemToObject(tcall, "function", tfn);
                                cJSON_AddItemToArray(callsA, tcall);
                            }
                            {
                                cJSON* tm = cJSON_CreateObject();
                                cJSON_AddStringToObject(tm, "role", "tool");
                                cJSON_AddStringToObject(tm, "tool_call_id", tcid);
                                AddJsonStrClean(tm, "content", tool_out);
                                cJSON_AddItemToArray(toolMsgs, tm);
                            }
                            if (toolLogLen < 9000) {
                                size_t ol = strlen(tool_out);
                                size_t al;
                                char* nl;
                                if (ol > 1500) ol = 1500;
                                al = strlen(nmbuf) + ol + 16;
                                nl = (char*)realloc(toolLog, toolLogLen + al + 1);
                                if (nl) {
                                    int w;
                                    toolLog = nl;
                                    w = snprintf(toolLog + toolLogLen, al + 1, "\n[%s] %.*s", nmbuf, (int)ol, tool_out);
                                    if (w > 0) toolLogLen += (size_t)w;
                                }
                            }
                            nd++;
                            free(targs);
                        }
                    }
                    cJSON_Delete(pobj);
                    p = bend + 1;
                }
                if (nd > 0) {
                    cJSON* amsg = cJSON_CreateObject();
                    cJSON_AddStringToObject(amsg, "role", "assistant");
                    cJSON_AddStringToObject(amsg, "content", "");
                    cJSON_AddItemToObject(amsg, "tool_calls", callsA);
                    cJSON_AddItemToArray(messages, amsg);
                    while (cJSON_GetArraySize(toolMsgs) > 0)
                        cJSON_AddItemToArray(messages, cJSON_DetachItemFromArray(toolMsgs, 0));
                    cJSON_Delete(toolMsgs);
                    AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, "DSML 工具文本已转真实工具调用");
                    cJSON_Delete(root);
                    continue;
                }
                cJSON_Delete(toolMsgs);
                cJSON_Delete(callsA);
                AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, "DSML 工具文本无法解析已忽略");
                cJSON_Delete(root);
                continue;
            }
            if (strstr(cv, "<tool_use>")) {
                /* 模型把工具调用写成 <tool_use>{json}</tool_use> 文本：解析为真实工具调用并执行，再继续循环 */
                cJSON* callsA = cJSON_CreateArray();
                cJSON* toolMsgs = cJSON_CreateArray();
                const char* tp = cv;
                int ntu = 0;
                while ((tp = strstr(tp, "<tool_use>")) != NULL) {
                    const char* tend;
                    const char* jb;
                    const char* je;
                    tp += 10;
                    tend = strstr(tp, "</tool_use>");
                    jb = tp;
                    while (jb && *jb && *jb != '{') jb++;
                    if (!jb || !*jb || (tend && jb > tend)) break;
                    je = jb;
                    {
                        int depth = 0, instr = 0;
                        while (je && *je) {
                            char ch = *je;
                            if (ch == '"' && (je == jb || je[-1] != '\\')) instr = !instr;
                            else if (!instr) {
                                if (ch == '{') depth++;
                                else if (ch == '}') { depth--; if (depth == 0) { je++; break; } }
                            }
                            je++;
                        }
                    }
                    if (je && je > jb) {
                        char* block = (char*)malloc((size_t)(je - jb) + 1);
                        if (block) {
                            cJSON* bj;
                            memcpy(block, jb, (size_t)(je - jb));
                            block[je - jb] = 0;
                            bj = cJSON_Parse(block);
                            free(block);
                            if (bj) {
                                char* nm = ReadJsonStr(bj, "name");
                                cJSON* inp = cJSON_GetObjectItemCaseSensitive(bj, "input");
                                char* targs = NULL;
                                if (inp) targs = cJSON_IsString(inp) ? _strdup(inp->valuestring) : cJSON_PrintUnformatted(inp);
                                if (!targs) targs = _strdup("{}");
                                if (nm && nm[0] && targs) {
                                    char tcid[64];
                                    char tool_out[8192];
                                    tool_out[0] = 0;
                                    snprintf(tcid, sizeof(tcid), "tu_%d_%d", round, ntu);
                                    if (!ToolGateExec(nm, targs, legacy ? "" : caseId, tool_out, (int)sizeof(tool_out))) {
                                        if (!tool_out[0]) snprintf(tool_out, sizeof(tool_out), "工具执行失败");
                                    }
                                    {
                                        cJSON* tcall = cJSON_CreateObject();
                                        cJSON* tfn = cJSON_CreateObject();
                                        cJSON_AddStringToObject(tcall, "id", tcid);
                                        cJSON_AddStringToObject(tcall, "type", "function");
                                        cJSON_AddStringToObject(tfn, "name", nm);
                                        cJSON_AddStringToObject(tfn, "arguments", targs);
                                        cJSON_AddItemToObject(tcall, "function", tfn);
                                        cJSON_AddItemToArray(callsA, tcall);
                                    }
                                    {
                                        cJSON* tm = cJSON_CreateObject();
                                        cJSON_AddStringToObject(tm, "role", "tool");
                                        cJSON_AddStringToObject(tm, "tool_call_id", tcid);
                                        AddJsonStrClean(tm, "content", tool_out);
                                        cJSON_AddItemToArray(toolMsgs, tm);
                                    }
                                    if (toolLogLen < 9000) {
                                        size_t ol = strlen(tool_out);
                                        size_t al;
                                        char* nl;
                                        if (ol > 1500) ol = 1500;
                                        al = strlen(nm) + ol + 16;
                                        nl = (char*)realloc(toolLog, toolLogLen + al + 1);
                                        if (nl) {
                                            int w;
                                            toolLog = nl;
                                            w = snprintf(toolLog + toolLogLen, al + 1, "\n[%s] %.*s", nm, (int)ol, tool_out);
                                            if (w > 0) toolLogLen += (size_t)w;
                                        }
                                    }
                                    ntu++;
                                }
                                if (nm) free(nm);
                                if (targs) free(targs);
                                cJSON_Delete(bj);
                            }
                        }
                    }
                    if (tend && tend > tp) tp = tend + 11;
                    else if (je && je > tp) tp = je;
                    else break;
                }
                if (ntu > 0) {
                    cJSON* amsg = cJSON_CreateObject();
                    cJSON_AddStringToObject(amsg, "role", "assistant");
                    cJSON_AddStringToObject(amsg, "content", "");
                    cJSON_AddItemToObject(amsg, "tool_calls", callsA);
                    cJSON_AddItemToArray(messages, amsg);
                    while (cJSON_GetArraySize(toolMsgs) > 0)
                        cJSON_AddItemToArray(messages, cJSON_DetachItemFromArray(toolMsgs, 0));
                    cJSON_Delete(toolMsgs);
                    AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, "tool_use 文本已转真实工具调用");
                    cJSON_Delete(root);
                    continue;
                }
                cJSON_Delete(toolMsgs);
                cJSON_Delete(callsA);
                AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, "", t0, 0, "tool_use 文本无法解析已忽略");
                cJSON_Delete(root);
                continue;
            }
            reply = _strdup(cv);
        }
        AiRecordUsage("chat", caseId ? caseId : "", model, root, chars_in, reply ? reply : "", t0,
                      (reply && reply[0]) ? 1 : 0, (reply && reply[0]) ? "" : "DeepSeek 未返回有效内容");
        cJSON_Delete(root);
    }
    cJSON_Delete(messages);
    /* 兜底：工具多轮后仍无最终答复时，把已获取的工具结果交给模型做一次无工具纯文本总结，避免回退到固定话术 */
    if (!reply && toolLog && toolLog[0]) {
        cJSON* m2 = cJSON_CreateArray();
        char* sp2 = BuildSystemPrompt();
        AddMsg(m2, "system", sp2 ? sp2 : "");
        free(sp2);
        if (extraCtx && extraCtx[0]) AddMsg(m2, "system", extraCtx);
        size_t nl2 = strlen(toolLog) + 512;
        char* note = (char*)malloc(nl2);
        if (note) {
            snprintf(note, nl2,
                     "以下是你此前调用工具获得的原始结果（可能含截断）。请不要再调用任何工具，只用简体中文基于这些结果直接给出最终答复；信息不足处如实说明，不得编造。\n%s",
                     toolLog);
            AddMsg(m2, "system", note);
            free(note);
        }
        AddMsg(m2, "user", text);
        int ci2 = MessagesChars(m2);
        cJSON* body2 = cJSON_CreateObject();
        cJSON_AddStringToObject(body2, "model", model);
        cJSON_AddItemToObject(body2, "messages", m2);
        cJSON_AddNumberToObject(body2, "temperature", 0.3);
        cJSON_AddNumberToObject(body2, "max_tokens", 1400);
        char* payload2 = cJSON_PrintUnformatted(body2);
        cJSON_Delete(body2);
        char headers2[1024];
        snprintf(headers2, sizeof(headers2), "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", C.ds_key);
        char url2[512];
        snprintf(url2, sizeof(url2), "%s%s", C.ds_base, "/chat/completions");
        int st2 = 0;
        ULONGLONG t2 = GetTickCount64();
        char* resp2 = HttpPost(url2, headers2, payload2, &st2, errbuf, sizeof(errbuf));
        free(payload2);
        if (resp2) {
            cJSON* root2 = cJSON_Parse(resp2);
            free(resp2);
            if (root2) {
                cJSON* ch2 = cJSON_GetObjectItem(root2, "choices");
                cJSON* c02 = ch2 ? cJSON_GetArrayItem(ch2, 0) : NULL;
                cJSON* m02 = c02 ? cJSON_GetObjectItem(c02, "message") : NULL;
                cJSON* ct2 = m02 ? cJSON_GetObjectItem(m02, "content") : NULL;
                if (ct2 && cJSON_IsString(ct2) && ct2->valuestring && ct2->valuestring[0] && !strstr(ct2->valuestring, "DSML"))
                    reply = _strdup(ct2->valuestring);
                AiRecordUsage("chat", caseId ? caseId : "", model, root2, ci2, reply ? reply : "", t2,
                              (reply && reply[0]) ? 1 : 0, (reply && reply[0]) ? "" : "兜底总结未返回有效内容");
                cJSON_Delete(root2);
            }
        }
    }
    if (toolLog) free(toolLog);
    if (tools) cJSON_Delete(tools);
    if (reply && reply[0]) {
        AiStripMetaReasoning(reply);
        if (out) snprintf(out, cap, "%s", reply);
        free(reply);
        return 1;
    }
    if (reply) free(reply);
    if (err && ecap && !err[0]) snprintf(err, ecap, "DeepSeek 未返回有效内容");
    return 0;
}

int AiTurn(const char* text, char* out, int cap, char* err, int ecap) {
    return AiTurnRun(text, NULL, "", NULL, "", 1, out, cap, err, ecap);
}

int AiTurnCase(const char* text, const char* extra_context,
               const char* case_id, const char* channel, const char* session_id,
               char* out, int cap, char* err, int ecap) {
    return AiTurnRun(text, extra_context, case_id ? case_id : "", channel ? channel : "text",
                     session_id ? session_id : "", 0, out, cap, err, ecap);
}

/* 带界面上下文的统一对话（文字/语音通用；上下文帮助模型理解用户正在做什么） */
/* 清洗模型偶发泄漏的“思考过程/元叙述”句子（按句删除），避免把分析性文字展示给用户 */
static int AiIsMetaPrefix(const char* p) {
    static const char* m[] = {
        "我们需要回答", "我们需要", "我需要", "用户要求", "用户说", "用户问", "用户的问题", "用户问题",
        "根据用户", "用户想", "用户希望", "用户询问", "用户想知道", "好的，用户",
        "让我们", "思考：", "思考:", "分析：", "分析:", "The user", "We need to", NULL
    };
    int i;
    if (!p) return 0;
    for (i = 0; m[i]; i++) {
        size_t n = strlen(m[i]);
        if (strncmp(p, m[i], n) == 0) return 1;
    }
    return 0;
}
static int AiIsSentenceEnd(const char* p) {
    unsigned char c0;
    if (!p || !*p) return 0;
    c0 = (unsigned char)p[0];
    if (c0 == '\n') return 1;
    if (c0 == 0xE3 && (unsigned char)p[1] == 0x80 && (unsigned char)p[2] == 0x82) return 1; /* 。 */
    if (c0 == 0xEF && (unsigned char)p[1] == 0xBC) {
        unsigned char c2 = (unsigned char)p[2];
        if (c2 == 0x81 || c2 == 0x9F || c2 == 0x9B) return 1; /* ！ ？ ； */
    }
    return 0;
}
static void AiStripMetaReasoning(char* s) {
    char* out;
    size_t o = 0;
    const char* p;
    if (!s || !s[0]) return;
    out = (char*)malloc(strlen(s) + 2);
    if (!out) return;
    p = s;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') { out[o++] = *p; p++; }
        {
            const char* start = p;
            const char* end = p;
            size_t len;
            int drop;
            int plen = 1;
            while (*end && !AiIsSentenceEnd(end)) end++;
            len = (size_t)(end - start);
            drop = len > 0 && AiIsMetaPrefix(start);
            if (!drop && len > 0) { memcpy(out + o, start, len); o += len; }
            if (*end) {
                if ((unsigned char)*end == 0xE3 || (unsigned char)*end == 0xEF) plen = 3;
                if (plen == 3 && end[1] && end[2]) {
                    if (!drop) { memcpy(out + o, end, 3); o += 3; }
                    p = end + 3;
                } else {
                    if (!drop) out[o++] = *end;
                    p = end + 1;
                }
            } else p = end;
        }
    }
    out[o] = 0;
    /* 只有清洗后仍有实质内容才采用，避免把整段回答误删成空 */
    if (o > 0 && strcmp(out, s) != 0) {
        size_t k;
        for (k = 0; out[k] == ' ' || out[k] == '\n' || out[k] == '\r' || out[k] == '\t'; k++) {}
        if (out[k]) strcpy(s, out + k);
    }
    free(out);
}

void AiSanitizeMeta(char* s) {
    if (s && s[0]) AiStripMetaReasoning(s);
}

int AiTurnWithUi(const char* text, const char* ui_ctx, char* out, int cap, char* err, int ecap) {
    return AiTurnRun(text, ui_ctx ? ui_ctx : "", "", "text", "", 1, out, cap, err, ecap);
}

/* 主动智能助手：根据界面状态上下文给出一两句主动建议（未配置模型或失败时返回 fallback） */
int AiAssistHint(const char* ctx_json, const char* fallback, char* out, int cap) {
    char errbuf[256] = {0};
    char sys[1600];
    if (out && cap) out[0] = 0;
    if (!AiHasDeepSeek()) {
        if (out && fallback && fallback[0]) snprintf(out, cap, "%s", fallback);
        return 0;
    }
    snprintf(sys, sizeof(sys),
        "你是「犀照」的主动智能助手。下面是用户当前在犀照中的界面状态与操作进度（JSON），"
        "请主动预判用户接下来要做的事，输出不超过两条具体可执行的下一步建议或重要提醒，"
        "直接输出一到两句话（不超过80字），不要寒暄，不要编造不存在的案件数据。%s%s",
        (fallback && fallback[0]) ? "可参考的确定性建议：" : "",
        (fallback && fallback[0]) ? fallback : "");
    if (AiChatSimple(sys, ctx_json ? ctx_json : "{}", out, cap, errbuf, (int)sizeof(errbuf)) &&
        out && out[0]) return 1;
    if (out && fallback && fallback[0]) snprintf(out, cap, "%s", fallback);
    return 0;
}

int AiAsr(const char* wav_b64, char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    if (!AiHasDoubaoAsr()) { if (err) snprintf(err, ecap, "未配置豆包 AppID/Token 或 API Key"); return 0; }
    if (!wav_b64 || strlen(wav_b64) < 32) { if (err) snprintf(err, ecap, "音频为空"); return 0; }

    cJSON* body = cJSON_CreateObject();
    cJSON* user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "uid", C.appid[0] ? C.appid : "xizhao");
    cJSON_AddItemToObject(body, "user", user);
    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "format", "wav");
    cJSON_AddStringToObject(audio, "data", wav_b64);
    cJSON_AddItemToObject(body, "audio", audio);
    cJSON* req = cJSON_CreateObject();
    cJSON_AddStringToObject(req, "model_name", "bigmodel");
    cJSON_AddBoolToObject(req, "enable_itn", 1);
    cJSON_AddBoolToObject(req, "show_utterances", 1);
    cJSON_AddItemToObject(body, "request", req);
    char* payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    char rid[40] = {0};
    RandomHex(16, rid, sizeof(rid));
    char headers[1024];
    if (C.api_key[0]) {
        snprintf(headers, sizeof(headers),
            "Content-Type: application/json\r\n"
            "X-Api-Key: %s\r\n"
            "X-Api-Resource-Id: %s\r\n"
            "X-Api-Request-Id: %s\r\n"
            "X-Api-Sequence: -1\r\n",
            C.api_key, C.asr_resource, rid);
    } else {
        snprintf(headers, sizeof(headers),
            "Content-Type: application/json\r\n"
            "X-Api-App-Key: %s\r\n"
            "X-Api-Access-Key: %s\r\n"
            "X-Api-Resource-Id: %s\r\n"
            "X-Api-Request-Id: %s\r\n"
            "X-Api-Sequence: -1\r\n",
            C.appid, C.token, C.asr_resource, rid);
    }
    int st = 0;
    char errbuf[512] = {0};
    char* resp = HttpPost(C.asr_url, headers, payload, &st, errbuf, sizeof(errbuf));
    free(payload);
    if (!resp) { if (err) snprintf(err, ecap, "%s", errbuf[0] ? errbuf : "ASR 请求失败"); return 0; }
    cJSON* root = cJSON_Parse(resp);
    free(resp);
    if (!root) { if (err) snprintf(err, ecap, "ASR 返回解析失败"); return 0; }
    char* text = NULL;
    cJSON* result = cJSON_GetObjectItem(root, "result");
    if (result) {
        cJSON* t = cJSON_GetObjectItem(result, "text");
        if (t && cJSON_IsString(t)) text = t->valuestring;
    }
    if (!text) {
        cJSON* t = cJSON_GetObjectItem(root, "text");
        if (t && cJSON_IsString(t)) text = t->valuestring;
    }
    if (text && text[0]) snprintf(out, cap, "%s", text);
    else {
        const char* msg = NULL;
        cJSON* h = cJSON_GetObjectItem(root, "header");
        cJSON* m = h ? cJSON_GetObjectItem(h, "message") : NULL;
        cJSON* c = h ? cJSON_GetObjectItem(h, "code") : NULL;
        if (!h) { m = cJSON_GetObjectItem(root, "message"); c = cJSON_GetObjectItem(root, "code"); }
        if (m && cJSON_IsString(m)) msg = m->valuestring;
        if (err) snprintf(err, ecap, "ASR 失败（HTTP %d）%s%s%s", st,
            c && cJSON_IsNumber(c) ? " code=" : "",
            c && cJSON_IsNumber(c) ? "" : "",
            msg ? msg : "未识别到语音");
        if (err) {
            char tmp[512];
            _snprintf(tmp, sizeof(tmp), "ASR 失败（HTTP %d，code=%d）：%s", st,
                (c && cJSON_IsNumber(c)) ? c->valueint : -1, msg ? msg : "未识别到语音");
            snprintf(err, ecap, "%s", tmp);
        }
    }
    cJSON_Delete(root);
    return (text && text[0]) ? 1 : 0;
}

static char* Base64Encode(const unsigned char* d, size_t n) {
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

int AiAsrWavFile(const char* path, char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    FILE* f = fopen(path, "rb");
    if (!f) { if (err) snprintf(err, ecap, "无法读取音频文件"); return 0; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 44 || n > 40 * 1024 * 1024) { fclose(f); if (err) snprintf(err, ecap, "音频为空或过大"); return 0; }
    unsigned char* buf = (unsigned char*)malloc((size_t)n);
    if (!buf) { fclose(f); if (err) snprintf(err, ecap, "内存不足"); return 0; }
    size_t rd = fread(buf, 1, (size_t)n, f);
    fclose(f);
    char* b64 = Base64Encode(buf, rd);
    free(buf);
    if (!b64) { if (err) snprintf(err, ecap, "编码失败"); return 0; }
    int ok = AiAsr(b64, out, cap, err, ecap);
    free(b64);
    return ok;
}
/* 统一单轮对话/JSON 调用实现：按角色选模型、预算检查（不持锁）、真实 usage 记录 */
static int AiSimpleImpl(int jsonMode, const char* role, const char* case_id,
                        const char* system, const char* user, char* out, int cap,
                        char* err, int ecap, int maxTokensOverride) {
    const char* roleLabel = (role && role[0]) ? role : (jsonMode ? "extract" : "chat");
    char model[80];
    int maxTokens = (maxTokensOverride > 0) ? maxTokensOverride : (jsonMode ? 1200 : 1600);
    double temp = jsonMode ? 0.1 : 0.3;
    int chars_in;
    int ok = 0;
    ULONGLONG t0;
    if (out && cap) out[0] = 0;
    if (err && ecap) err[0] = 0;
    if (!AiHasDeepSeek()) { if (err) snprintf(err, ecap, "未配置 DeepSeek API Key"); return 0; }
    if (jsonMode && (!user || !user[0])) { if (err) snprintf(err, ecap, "输入为空"); return 0; }
    AiModelForRole(roleLabel, model, (int)sizeof(model));
    chars_in = AiUtf8Chars(system ? system : "") + AiUtf8Chars(user ? user : "");
    if (!AiBudgetAllow(case_id ? case_id : "", roleLabel, chars_in, maxTokens, err, ecap)) return 0;

    cJSON* body = cJSON_CreateObject();
    if (!body) { if (err) snprintf(err, ecap, "内存不足"); return 0; }
    cJSON_AddStringToObject(body, "model", model);
    cJSON* msgs = cJSON_CreateArray();
    cJSON* m1 = cJSON_CreateObject(); cJSON_AddStringToObject(m1, "role", "system"); cJSON_AddStringToObject(m1, "content", system ? system : ""); cJSON_AddItemToArray(msgs, m1);
    cJSON* m2 = cJSON_CreateObject(); cJSON_AddStringToObject(m2, "role", "user"); cJSON_AddStringToObject(m2, "content", user ? user : ""); cJSON_AddItemToArray(msgs, m2);
    cJSON_AddItemToObject(body, "messages", msgs);
    cJSON_AddNumberToObject(body, "temperature", temp);
    cJSON_AddNumberToObject(body, "max_tokens", maxTokens);
    char* payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) { if (err) snprintf(err, ecap, "请求序列化失败"); return 0; }
    char headers[1024];
    snprintf(headers, sizeof(headers), "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", C.ds_key);
    char url[512];
    snprintf(url, sizeof(url), "%s%s", C.ds_base, "/chat/completions");
    int st = 0;
    char errbuf[512] = {0};
    t0 = GetTickCount64();
    char* resp = HttpPost(url, headers, payload, &st, errbuf, sizeof(errbuf));
    free(payload);
    if (!resp) {
        const char* em = errbuf[0] ? errbuf : "请求失败";
        AiRecordUsage(roleLabel, case_id ? case_id : "", model, NULL, chars_in, "", t0, 0, em);
        if (err) snprintf(err, ecap, "%s", em);
        return 0;
    }
    cJSON* root = cJSON_Parse(resp);
    free(resp);
    if (!root) {
        AiRecordUsage(roleLabel, case_id ? case_id : "", model, NULL, chars_in, "", t0, 0, "响应解析失败");
        if (err) snprintf(err, ecap, "响应解析失败");
        return 0;
    }
    if (jsonMode) {
        cJSON* e = cJSON_GetObjectItem(root, "error");
        if (e) {
            cJSON* em = cJSON_GetObjectItem(e, "message");
            char eb[300];
            snprintf(eb, sizeof(eb), "模型返回错误：%s", (em && cJSON_IsString(em) && em->valuestring) ? em->valuestring : "未知");
            AiRecordUsage(roleLabel, case_id ? case_id : "", model, root, chars_in, "", t0, 0, eb);
            if (err) snprintf(err, ecap, "%s", eb);
            cJSON_Delete(root);
            return 0;
        }
    }
    cJSON* choices = cJSON_GetObjectItem(root, "choices");
    cJSON* c0 = choices ? cJSON_GetArrayItem(choices, 0) : NULL;
    cJSON* msg = c0 ? cJSON_GetObjectItem(c0, "message") : NULL;
    cJSON* content = msg ? cJSON_GetObjectItem(msg, "content") : NULL;
    if (content && cJSON_IsString(content) && content->valuestring && content->valuestring[0]) {
        if (out && cap) snprintf(out, cap, "%s", content->valuestring);
        ok = 1;
    } else {
        cJSON* rc = msg ? cJSON_GetObjectItem(msg, "reasoning_content") : NULL;
        if (rc && cJSON_IsString(rc) && rc->valuestring && rc->valuestring[0]) {
            if (out && cap) snprintf(out, cap, "%s", rc->valuestring);
            ok = 1;
        }
    }
    if (!ok && err) {
        cJSON* fr = c0 ? cJSON_GetObjectItem(c0, "finish_reason") : NULL;
        snprintf(err, ecap, "无有效回复（finish_reason=%s）", (fr && cJSON_IsString(fr) && fr->valuestring) ? fr->valuestring : "?");
    }
    AiRecordUsage(roleLabel, case_id ? case_id : "", model, root, chars_in, ok && out ? out : "", t0, ok,
                  ok ? "" : (err && err[0] ? err : "无有效回复"));
    cJSON_Delete(root);
    return ok;
}

int AiChatSimple(const char* system, const char* user, char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(0, "chat", "", system, user, out, cap, err, ecap, 0);
}

int AiChatSimpleRole(const char* role, const char* case_id, const char* system, const char* user,
                     char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(0, role, case_id, system, user, out, cap, err, ecap, 0);
}

/* 低温度 JSON 专用只读 helper：不修改全局配置，复用 HttpPost/密钥保护；
 * 用于意图解析等需要严格 JSON 输出的内部调用。 */
int AiJsonSimple(const char* system, const char* user, char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(1, "extract", "", system, user, out, cap, err, ecap, 0);
}

int AiJsonSimpleRole(const char* role, const char* case_id, const char* system, const char* user,
                     char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(1, role, case_id, system, user, out, cap, err, ecap, 0);
}

/* 带角色/案件与自定义 max_tokens 的 JSON 调用（长 JSON 场景防截断） */
int AiJsonSimpleRoleMax(const char* role, const char* case_id, const char* system, const char* user,
                        int max_tokens, char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(1, role, case_id, system, user, out, cap, err, ecap, max_tokens);
}

/* 结构化长 JSON 输出（如监控分析事件聚合/关联推理）：允许调用方指定更高 max_tokens，避免长 JSON 被截断 */
int AiJsonSimpleMax(const char* system, const char* user, int max_tokens, char* out, int cap, char* err, int ecap) {
    return AiSimpleImpl(1, "extract", "", system, user, out, cap, err, ecap, max_tokens);
}

/* ---------- 豆包 TTS ---------- */
static int AiTtsV1(const char* text, char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    if (!AiHasDoubaoTts()) return 0;
    if (!text || !text[0]) return 0;

    cJSON* body = cJSON_CreateObject();
    cJSON* app = cJSON_CreateObject();
    cJSON_AddStringToObject(app, "appid", C.appid);
    cJSON_AddStringToObject(app, "token", "fake");
    cJSON_AddStringToObject(app, "cluster", C.tts_cluster);
    cJSON_AddItemToObject(body, "app", app);
    cJSON* user = cJSON_CreateObject();
    cJSON_AddStringToObject(user, "uid", "xizhao");
    cJSON_AddItemToObject(body, "user", user);
    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "voice_type", C.tts_voice);
    cJSON_AddStringToObject(audio, "encoding", "mp3");
    cJSON_AddNumberToObject(audio, "speed_ratio", 1.0);
    cJSON_AddItemToObject(body, "audio", audio);
    cJSON* req = cJSON_CreateObject();
    char rid[40] = {0};
    RandomHex(16, rid, sizeof(rid));
    cJSON_AddStringToObject(req, "reqid", rid);
    cJSON_AddStringToObject(req, "text", text);
    cJSON_AddStringToObject(req, "operation", "query");
    cJSON_AddItemToObject(body, "request", req);
    char* payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    char headers[1024];
    snprintf(headers, sizeof(headers),
        "Content-Type: application/json\r\nAuthorization: Bearer;%s\r\n", C.token);
    int st = 0;
    char errbuf[512] = {0};
    char* resp = HttpPost(C.tts_url, headers, payload, &st, errbuf, sizeof(errbuf));
    free(payload);
    if (!resp) { if (err) snprintf(err, ecap, "%s", errbuf[0] ? errbuf : "TTS 请求失败"); return 0; }
    cJSON* root = cJSON_Parse(resp);
    free(resp);
    if (!root) { if (err) snprintf(err, ecap, "TTS 返回解析失败"); return 0; }
    cJSON* data = cJSON_GetObjectItem(root, "data");
    cJSON* code = cJSON_GetObjectItem(root, "code");
    if (!data || !cJSON_IsString(data) || !data->valuestring[0]) {
        cJSON* msg = cJSON_GetObjectItem(root, "message");
        if (err) snprintf(err, ecap, "TTS 失败：%s", (code && cJSON_IsNumber(code)) ? (msg && cJSON_IsString(msg) ? msg->valuestring : "未知错误") : "未知错误");
        cJSON_Delete(root);
        return 0;
    }
    snprintf(out, cap, "%s", data->valuestring);
    cJSON_Delete(root);
    return 1;
}

static int AiTtsOpen(const char* resource, const char* speaker, const char* text, char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    if (!C.api_key[0]) { if (err) snprintf(err, ecap, "未配置豆包 API Key"); return 0; }
    cJSON* body = cJSON_CreateObject();
    cJSON* user = cJSON_CreateObject(); cJSON_AddStringToObject(user, "uid", "xizhao"); cJSON_AddItemToObject(body, "user", user);
    cJSON* rp = cJSON_CreateObject();
    cJSON_AddStringToObject(rp, "text", text ? text : "");
    cJSON_AddStringToObject(rp, "speaker", speaker);
    cJSON* ap = cJSON_CreateObject();
    cJSON_AddStringToObject(ap, "format", "mp3");
    cJSON_AddNumberToObject(ap, "sample_rate", 24000);
    cJSON_AddNumberToObject(ap, "bit_rate", 128000);
    cJSON_AddItemToObject(rp, "audio_params", ap);
    cJSON_AddItemToObject(body, "req_params", rp);
    char* payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    char rid[40] = {0}; RandomHex(16, rid, sizeof(rid));
    char headers[1024];
    snprintf(headers, sizeof(headers),
        "Content-Type: application/json\r\n"
        "X-Api-Key: %s\r\n"
        "X-Api-Resource-Id: %s\r\n"
        "X-Api-Request-Id: %s\r\n",
        C.api_key, resource, rid);
    int st = 0; char errbuf[512] = {0};
    char* resp = HttpPost("https://openspeech.bytedance.com/api/v3/tts/unidirectional", headers, payload, &st, errbuf, sizeof(errbuf));
    free(payload);
    if (!resp) { if (err) snprintf(err, ecap, "%s", errbuf[0] ? errbuf : "TTS 请求失败"); return 0; }
    size_t nresp = strlen(resp);
    char* acc = (char*)malloc(nresp + 1);
    size_t alen = 0;
    char lastErr[320] = "";
    if (acc) {
        const char* p = resp;
        const char* key = "\"data\":\"";
        key = "\"data\":\"";
        while ((p = strstr(p, key)) != NULL) {
            p += strlen(key);
            const char* q = strchr(p, '"');
            if (!q) break;
            for (const char* c = p; c < q; c++) {
                if (*c == (char)92 && c + 1 < q && (c[1] == '/' || c[1] == '"')) continue;
                acc[alen++] = *c;
            }
            p = q + 1;
        }
        acc[alen] = 0;
        const char* mi = strstr(resp, "\"message\":\"");
        mi = strstr(resp, "\"message\":\"");
        if (mi) {
            mi += 11;
            const char* me = strchr(mi, '"');
            if (me && me - mi < 300) _snprintf(lastErr, sizeof(lastErr), "%.*s", (int)(me - mi), mi);
        }
    }
    free(resp);
    if (!acc || alen < 16) {
        if (err) snprintf(err, ecap, "TTS %s 失败（HTTP %d）：%s", resource, st, lastErr[0] ? lastErr : "无音频返回");
        free(acc);
        return 0;
    }
    snprintf(out, cap, "%s", acc);
    free(acc);
    return 1;
}

static int AiTtsV3(const char* text, char* out, int cap, char* err, int ecap) {
    if (out && cap) out[0] = 0;
    if (!C.api_key[0]) { if (err) snprintf(err, ecap, "未配置豆包语音 3.0 API Key"); return 0; }
    char url[768];
    snprintf(url, sizeof(url), "https://voice.cn-beijing.volces.com/api/v3/text-to-speech/%s/streaming", C.tts3_voice);
    cJSON* body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "text", text ? text : "");
    cJSON_AddStringToObject(body, "model_id", C.tts3_model);
    cJSON_AddStringToObject(body, "language_code", "zh");
    cJSON* of = cJSON_CreateObject();
    cJSON_AddNumberToObject(of, "sample_rate", 24000);
    cJSON_AddNumberToObject(of, "bit_rate", 128000);
    cJSON_AddItemToObject(body, "output_format", of);
    cJSON* vs = cJSON_CreateObject();
    cJSON_AddNumberToObject(vs, "speed", 1.0);
    cJSON_AddNumberToObject(vs, "volume", 1.0);
    cJSON_AddNumberToObject(vs, "pitch", 0);
    cJSON_AddItemToObject(vs, "instructions", cJSON_CreateArray());
    cJSON_AddItemToObject(body, "voice_settings", vs);
    cJSON_AddBoolToObject(body, "enable_subtitle", 0);
    char* payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    char rid[40] = {0}; RandomHex(16, rid, sizeof(rid));
    char headers[1024];
    snprintf(headers, sizeof(headers),
        "Content-Type: application/json\r\n"
        "X-Api-Key: %s\r\n"
        "X-Request-Id: %s\r\n",
        C.api_key, rid);
    int st = 0; char errbuf[512] = {0};
    char* resp = HttpPost(url, headers, payload, &st, errbuf, sizeof(errbuf));
    free(payload);
    if (!resp) { if (err) snprintf(err, ecap, "%s", errbuf[0] ? errbuf : "TTS 3.0 请求失败"); return 0; }
    /* 解析 JSONL 事件流，拼接 audio 事件中的 Base64 片段 */
    size_t cap2 = strlen(resp) + 1;
    char* acc = (char*)malloc(cap2);
    size_t alen = 0;
    char lastErr[512] = "";
    if (acc) {
        char* ctx = NULL;
        char* line = strtok_s(resp, "\n", &ctx);
        while (line) {
            if (line[0] == '{') {
                cJSON* j = cJSON_Parse(line);
                if (j) {
                    const char* ev = NULL;
                    cJSON* e = cJSON_GetObjectItem(j, "event");
                    if (e && cJSON_IsString(e)) ev = e->valuestring;
                    const char* keys[4] = { "data", "audio", "audio_data", "payload" };
                    for (int k = 0; k < 4; k++) {
                        cJSON* d = cJSON_GetObjectItem(j, keys[k]);
                        if (d && cJSON_IsString(d) && d->valuestring && d->valuestring[0]) {
                            size_t l = strlen(d->valuestring);
                            if (alen + l + 1 < cap2) { memcpy(acc + alen, d->valuestring, l); alen += l; acc[alen] = 0; }
                        }
                    }
                    cJSON* m = cJSON_GetObjectItem(j, "message");
                    if (m && cJSON_IsString(m) && m->valuestring) _snprintf(lastErr, sizeof(lastErr), "%s", m->valuestring);
                    if (ev && !strcmp(ev, "error")) {
                        cJSON* msg = cJSON_GetObjectItem(j, "message");
                        if (msg && cJSON_IsString(msg)) _snprintf(lastErr, sizeof(lastErr), "%s", msg->valuestring);
                    }
                    cJSON_Delete(j);
                }
            }
            line = strtok_s(NULL, "\n", &ctx);
        }
    }
    char snippet[240] = {0};
    _snprintf(snippet, sizeof(snippet), "%.200s", resp ? resp : "");
    for (int i = 0; snippet[i]; i++) if (snippet[i] == (char)10 || snippet[i] == (char)13) snippet[i] = ' ';
    free(resp);
    if (!acc || alen < 16) {
        if (err) snprintf(err, ecap, "TTS 3.0 失败（HTTP %d）：%s | %s", st,
            lastErr[0] ? lastErr : "无音频返回（请检查 3.0 音色 ID 是否开通）", snippet);
        free(acc);
        return 0;
    }
    snprintf(out, cap, "%s", acc);
    free(acc);
    return 1;
}

static void CleanTtsText(const char* in, char* out, int cap) {
    int j = 0;
    for (int i = 0; in && in[i] && j < cap - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == '*' || c == '#' || c == '`' || c == '>' || c == '_' || c == '~' || c == '|' || c == '[' || c == ']' || c == '(' || c == ')' || c == 92) continue;
        if (c == '\n' || c == '\r' || c == '\t') { out[j++] = ','; continue; }
        if (c == 0xE2 && (unsigned char)in[i+1] == 0x80) { /* 可能为 · 或 • */ i += 2; out[j++] = ','; continue; }
        out[j++] = (char)c;
    }
    out[j] = 0;
    /* 压缩连续标点与空白 */
    int k = 0;
    for (int i = 0; out[i]; i++) {
        char c = out[i];
        if ((c == ',' || c == '.' || c == ';') && k > 0 && (out[k-1] == ',' || out[k-1] == '.' || out[k-1] == ';')) continue;
        if (c == ' ' && k > 0 && out[k-1] == ' ') continue;
        out[k++] = c;
    }
    out[k] = 0;
}

int AiTts(const char* text, char* out, int cap, char* err, int ecap) {
    if (!text || !text[0]) return 0;
    char cleaned[8000];
    CleanTtsText(text, cleaned, sizeof(cleaned));
    text = cleaned;
    if (!C.api_key[0]) {
        if (err) snprintf(err, ecap, "未配置豆包 API Key：实时语音不可用");
        return 0;
    }
    /* 只允许豆包 Seeduplex 全双工实时语音；不保留任何 HTTP/机械 TTS 回退 */
    char e0[512] = {0};
    int ok = AiTtsRealtime(C.api_key, C.tts3_voice[0] ? C.tts3_voice : C.tts2_voice,
                           text, out, cap, e0, sizeof(e0));
    if (!ok && err) snprintf(err, ecap, "%s", e0[0] ? e0 : "实时语音失败");
    return ok;
}

int AiVoiceTurn(const char* wav_b64, char* transcript, int tcap, char* reply, int rcap,
                char* audio_b64, int acap, char* err, int ecap) {
    if (transcript && tcap) transcript[0] = 0;
    if (reply && rcap) reply[0] = 0;
    if (audio_b64 && acap) audio_b64[0] = 0;
    if (!AiAsr(wav_b64, transcript, tcap, err, ecap)) return 0;
    AiChatLog("user", transcript, "voice");
    if (!AiTurn(transcript, reply, rcap, err, ecap)) {
        /* 本地规则兜底：与文字共享同一能力 */
        extern void XzReplyFallback(const char* text, char* out, int cap);
        XzReplyFallback(transcript, reply, rcap);
    }
    AiChatLog("assistant", reply, "voice");
    /* 仅返回识别与回复文本；不再合成音频（语音输出统一由全双工实时语音负责） */
    (void)audio_b64; (void)acap;
    return 1;
}

char* AiSettingsJson(void) {
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "ds_base", C.ds_base);
    cJSON_AddStringToObject(o, "ds_model", C.ds_model);
    cJSON_AddBoolToObject(o, "has_ds_key", C.ds_key[0] != 0);
    cJSON_AddStringToObject(o, "doubao_appid", C.appid);
    cJSON_AddBoolToObject(o, "has_doubao_token", C.token[0] != 0);
    cJSON_AddBoolToObject(o, "has_api_key", C.api_key[0] != 0);
    cJSON_AddNumberToObject(o, "api_key_len", (double)strlen(C.api_key));
    cJSON_AddNumberToObject(o, "token_len", (double)strlen(C.token));
    cJSON_AddBoolToObject(o, "key_conflict", C.api_key[0] && C.ds_key[0] && !strcmp(C.api_key, C.ds_key));
    cJSON_AddStringToObject(o, "tts_cluster", C.tts_cluster);
    cJSON_AddStringToObject(o, "tts_voice", C.tts_voice);
    cJSON_AddStringToObject(o, "asr_resource", C.asr_resource);
    cJSON_AddStringToObject(o, "tts_resource", C.tts_resource);
    cJSON_AddStringToObject(o, "tts3_voice", C.tts3_voice);
    cJSON_AddStringToObject(o, "tts2_voice", C.tts2_voice);
    cJSON_AddStringToObject(o, "tts3_model", C.tts3_model);
    cJSON_AddBoolToObject(o, "tts_on", C.tts_on);
    char vb[512] = "", vm[128] = "", vk[512] = "", fb[512] = "", fk[512] = "", rb[512] = "", rm[128] = "", rk[512] = "";
    GetSetting("vision_base", vb, sizeof(vb));
    GetSetting("vision_model", vm, sizeof(vm));
    GetSecret("vision_key", vk, sizeof(vk));
    GetSetting("face_base", fb, sizeof(fb));
    GetSecret("face_key", fk, sizeof(fk));
    GetSetting("recon_base", rb, sizeof(rb));
    GetSetting("recon_model", rm, sizeof(rm));
    GetSecret("recon_key", rk, sizeof(rk));
    cJSON_AddStringToObject(o, "vision_base", vb);
    cJSON_AddStringToObject(o, "vision_model", vm);
    cJSON_AddBoolToObject(o, "has_vision_key", vk[0] != 0);
    cJSON_AddStringToObject(o, "face_base", fb);
    cJSON_AddBoolToObject(o, "has_face_key", fk[0] != 0);
    cJSON_AddStringToObject(o, "recon_base", rb);
    cJSON_AddStringToObject(o, "recon_model", rm);
    cJSON_AddBoolToObject(o, "has_recon_key", rk[0] != 0);
    {
        char eb[512] = "", em[160] = "", ek[512] = "";
        GetSetting("memory_embed_base", eb, sizeof(eb));
        if (!eb[0]) GetSetting("embed_base", eb, sizeof(eb));
        GetSetting("memory_embed_model", em, sizeof(em));
        if (!em[0]) GetSetting("embed_model", em, sizeof(em));
        GetSecret("memory_embed_key", ek, sizeof(ek));
        if (!ek[0]) GetSecret("embed_key", ek, sizeof(ek));
        cJSON_AddStringToObject(o, "embed_base", eb);
        cJSON_AddStringToObject(o, "embed_model", em);
        cJSON_AddBoolToObject(o, "has_embed_key", ek[0] != 0);
        if (ek[0]) SecureZeroMemory(ek, sizeof(ek));
    }
    {
        char* rm = AiRoleModelsJson();
        if (rm) {
            cJSON* rj = cJSON_Parse(rm);
            if (rj) cJSON_AddItemToObject(o, "role_models", rj);
            free(rm);
        }
    }
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
