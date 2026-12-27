/* captures.c - 移动现场采集入库（真实实现）
 *
 * 流程：
 *   1. 校验 case / kind / base64 / mime / sha256（客户端提供则比对，不一致 400 E_SHA_MISMATCH）
 *   2. 原子落盘 data\captures\<case_id>\<capture_id>.<ext>（临时文件 + MoveFileEx）
 *   3. 单事务写入 mobile_captures + evidence + evidence_custody + case_events(哈希链)
 *      + event_stream(evidence.created，供后台调度异步消费)
 *   4. 提交后审计 CAPTURE_SAVED（detail 不含 base64），释放锁后重建知识图谱
 */
#define _CRT_SECURE_NO_WARNINGS
#include "db.h"
#include "captures.h"
#include "compliance.h"
#include "path_guard.h"
#include "kg.h"
#include "capture_platform.h"
#include "cJSON.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <wchar.h>
#include <time.h>
#include <wincrypt.h>

#define CAPTURE_B64_MAX_CHARS (44LL * 1024LL * 1024LL + 64LL)

/* ---- 基础小工具 ---------------------------------------------------------- */

static void CapCopy(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

static char* CapErrJson(const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"code\":\"E_INTERNAL\",\"message\":\"内存不足\"}");
}

static void CapAppend(char* buf, int cap, const char* fmt, ...) {
    int n;
    va_list ap;
    if (!buf || cap <= 0) return;
    n = (int)strlen(buf);
    if (n >= cap - 1) return;
    va_start(ap, fmt);
    _vsnprintf(buf + n, (size_t)(cap - n), fmt, ap);
    va_end(ap);
    buf[cap - 1] = 0;
}

static const char* CapTxt(sqlite3_stmt* st, int i) {
    const unsigned char* t = S.column_text(st, i);
    return t ? (const char*)t : "";
}

static const char* CapJStr(cJSON* o, const char* k) {
    cJSON* it = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

static int CapNumFrom(cJSON* it, double* out) {
    if (!it) return 0;
    if (cJSON_IsNumber(it)) { *out = cJSON_GetNumberValue(it); return 1; }
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        *out = atof(it->valuestring);
        return 1;
    }
    return 0;
}

static int CapGetNum(cJSON* o, const char* k, double* out) {
    return CapNumFrom(o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL, out);
}

/* 去除控制字符并裁剪首尾空白 */
static void CapCleanText(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    if (!in) { out[0] = 0; return; }
    while (*in == ' ' || *in == '\t') in++;
    for (int i = 0; in[i] && j < cap - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c < 0x20 || c == 0x7f) {
            if ((c == '\n' || c == '\r' || c == '\t') && j > 0 && out[j - 1] != ' ')
                out[j++] = ' ';
            continue;
        }
        out[j++] = (char)c;
    }
    while (j > 0 && out[j - 1] == ' ') j--;
    out[j] = 0;
}

/* UTF-8 安全截断 */
static void CapClipUtf8(const char* src, char* dst, int cap) {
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

static void CapSafeName(const char* in, char* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    for (int i = 0; in && in[i] && j < cap - 1; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '_' || c == '-') out[j++] = (char)c;
        else out[j++] = '_';
    }
    if (j == 0) out[j++] = '_';
    out[j] = 0;
}

static void CapWidenAscii(const char* s, wchar_t* out, int cap) {
    int i = 0;
    if (!out || cap <= 0) return;
    for (; s && s[i] && i < cap - 1; i++) out[i] = (wchar_t)(unsigned char)s[i];
    out[i] = 0;
}

static void CapEnsureDirTreeW(const wchar_t* path) {
    wchar_t tmp[MAX_PATH * 2];
    if (!path) return;
    wcsncpy(tmp, path, MAX_PATH * 2 - 1);
    tmp[MAX_PATH * 2 - 1] = 0;
    for (wchar_t* p = tmp + 1; *p; p++) {
        if (*p == L'\\' || *p == L'/') {
            wchar_t c = *p;
            *p = 0;
            CreateDirectoryW(tmp, NULL);
            *p = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
}

static unsigned char* CapReadFileAllW(const wchar_t* path, int* outLen) {
    *outLen = 0;
    FILE* fp = _wfopen(path, L"rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    long sz = ftell(fp);
    if (sz < 0) { fclose(fp); return NULL; }
    rewind(fp);
    unsigned char* buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    size_t rd = (sz > 0) ? fread(buf, 1, (size_t)sz, fp) : 0;
    fclose(fp);
    if ((long)rd != sz) { free(buf); return NULL; }
    buf[sz] = 0;
    *outLen = (int)sz;
    return buf;
}

/* ---- base64 -------------------------------------------------------------- */

static char* CapB64Encode(const unsigned char* data, int len) {
    DWORD need = 0;
    if (!CryptBinaryToStringA(data, (DWORD)len,
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, NULL, &need))
        return NULL;
    if (need == 0) need = 1;
    char* out = (char*)malloc((size_t)need);
    if (!out) return NULL;
    if (!CryptBinaryToStringA(data, (DWORD)len,
            CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF, out, &need)) {
        free(out);
        return NULL;
    }
    return out;
}

static unsigned char* CapB64Decode(const char* s, int slen, int* outlen) {
    DWORD need = 0;
    *outlen = 0;
    if (!CryptStringToBinaryA(s, (DWORD)slen, CRYPT_STRING_BASE64,
            NULL, &need, NULL, NULL))
        return NULL;
    if (need == 0) return NULL;
    unsigned char* out = (unsigned char*)malloc((size_t)need);
    if (!out) return NULL;
    if (!CryptStringToBinaryA(s, (DWORD)slen, CRYPT_STRING_BASE64,
            out, &need, NULL, NULL)) {
        free(out);
        return NULL;
    }
    *outlen = (int)need;
    return out;
}

/* ---- 表结构 -------------------------------------------------------------- */

void CaptureEnsureTables(void) {
    if (!g_db) return;
    DbRun("CREATE TABLE IF NOT EXISTS mobile_captures("
          "id TEXT PRIMARY KEY, case_id TEXT, kind TEXT, capture_type TEXT, title TEXT, "
          "mime TEXT, size INTEGER, sha256 TEXT, file_path TEXT, evidence_id TEXT, "
          "evidence_code TEXT, meta_json TEXT, source TEXT, created_by TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_mobile_captures_case ON mobile_captures(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_mobile_captures_ev ON mobile_captures(evidence_id)", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN client_id TEXT", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN manifest_hash TEXT", NULL, 0);
    DbRun("ALTER TABLE mobile_captures ADD COLUMN session_id TEXT", NULL, 0);
    DbRun("CREATE UNIQUE INDEX IF NOT EXISTS ux_mobile_captures_case_client "
          "ON mobile_captures(case_id, client_id) WHERE client_id IS NOT NULL AND client_id<>''", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS event_stream("
          "seq INTEGER PRIMARY KEY AUTOINCREMENT, type TEXT, payload TEXT, created_at TEXT)", NULL, 0);
    CapturePlatformEnsureTables();
}

static char* CapResolveCase(const char* case_in) {
    char* id;
    if (!case_in || !case_in[0]) return NULL;
    id = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_in }, 1);
    if (id && id[0]) return id;
    free(id);
    id = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                  (const char*[]){ case_in }, 1);
    if (id && id[0]) return id;
    free(id);
    return NULL;
}

/* ---- kind / mime / evidence 类型映射 -------------------------------------- */

static int CapKindValid(const char* k) {
    static const char* kinds[] = {
        "photo", "document", "portrait", "vehicle", "evidence",
        "footprint", "video", "barcode", "other"
    };
    if (!k || !k[0]) return 0;
    for (int i = 0; i < (int)(sizeof(kinds) / sizeof(kinds[0])); i++)
        if (_stricmp(k, kinds[i]) == 0) return 1;
    return 0;
}

static const char* CapKindEvidenceType(const char* kind) {
    if (_stricmp(kind, "photo") == 0)    return "现场照片";
    if (_stricmp(kind, "document") == 0) return "书证";
    if (_stricmp(kind, "portrait") == 0) return "人像照片";
    if (_stricmp(kind, "vehicle") == 0)  return "车辆照片";
    if (_stricmp(kind, "evidence") == 0) return "物证";
    if (_stricmp(kind, "footprint") == 0) return "足迹";
    if (_stricmp(kind, "video") == 0)    return "视听资料";
    if (_stricmp(kind, "barcode") == 0)  return "电子数据";
    return "其他";
}

static void CapInferMime(const char* fileName, char* out, int cap) {
    const char* dot = fileName ? strrchr(fileName, '.') : NULL;
    out[0] = 0;
    if (dot) {
        if (_stricmp(dot, ".jpg") == 0 || _stricmp(dot, ".jpeg") == 0) { CapCopy(out, cap, "image/jpeg"); return; }
        if (_stricmp(dot, ".png") == 0) { CapCopy(out, cap, "image/png"); return; }
        if (_stricmp(dot, ".webp") == 0) { CapCopy(out, cap, "image/webp"); return; }
        if (_stricmp(dot, ".mp4") == 0) { CapCopy(out, cap, "video/mp4"); return; }
        if (_stricmp(dot, ".pdf") == 0) { CapCopy(out, cap, "application/pdf"); return; }
    }
    CapCopy(out, cap, "application/octet-stream");
}

/* 去除控制字符、参数与空白；仅允许白名单，否则降级 octet-stream */
static void CapSanitizeMime(const char* in, char* out, int cap) {
    char tmp[128];
    int j = 0;
    static const char* allowed[] = {
        "image/jpeg", "image/png", "image/webp", "video/mp4",
        "application/pdf", "application/octet-stream"
    };
    tmp[0] = 0;
    if (in) {
        for (int i = 0; in[i] && j < (int)sizeof(tmp) - 1; i++) {
            unsigned char c = (unsigned char)in[i];
            if (c < 0x20 || c == 0x7f) continue;
            if (c == ';') break;
            if (c == ' ' || c == '\t') continue;
            if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32);
            tmp[j++] = (char)c;
        }
    }
    tmp[j] = 0;
    for (int i = 0; i < (int)(sizeof(allowed) / sizeof(allowed[0])); i++) {
        if (strcmp(tmp, allowed[i]) == 0) { CapCopy(out, cap, allowed[i]); return; }
    }
    CapCopy(out, cap, "application/octet-stream");
}

static const char* CapExtForMime(const char* mime) {
    if (strcmp(mime, "image/jpeg") == 0) return "jpg";
    if (strcmp(mime, "image/png") == 0) return "png";
    if (strcmp(mime, "image/webp") == 0) return "webp";
    if (strcmp(mime, "video/mp4") == 0) return "mp4";
    if (strcmp(mime, "application/pdf") == 0) return "pdf";
    return "bin";
}

/* 证据编号：CAP-YYYYMMDD-<8位随机hex>，保证唯一 */
static void CapGenEvidenceCode(char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    char date[16];
    localtime_s(&tmv, &t);
    strftime(date, sizeof(date), "%Y%m%d", &tmv);
    for (int attempt = 0; attempt < 12; attempt++) {
        char rnd[16];
        char* dup;
        int exists;
        RandomHex(4, rnd, sizeof(rnd));
        _snprintf(out, (size_t)cap, "CAP-%s-%s", date, rnd);
        if (cap > 0) out[cap - 1] = 0;
        dup = DbScalar("SELECT id FROM evidence WHERE code=? LIMIT 1", (const char*[]){ out }, 1);
        exists = (dup && dup[0]);
        free(dup);
        if (!exists) return;
    }
}

static void CapDefaultTitle(const char* kind, char* out, int cap) {
    time_t t = time(NULL);
    struct tm tmv;
    char ts[32];
    localtime_s(&tmv, &t);
    strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tmv);
    _snprintf(out, (size_t)cap, "现场采集-%s-%s", kind, ts);
    if (cap > 0) out[cap - 1] = 0;
}

/* 严格 64 位 hex 规范化（小写）；合法返回 1 */
static int CapNormalizeSha(const char* in, char out[65]) {
    char buf[80];
    int j = 0;
    if (!in) return 0;
    while (*in == ' ' || *in == '\t') in++;
    for (; *in && j < (int)sizeof(buf) - 1; in++) {
        char c = *in;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c >= 'A' && c <= 'F') c = (char)(c + 32);
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
        buf[j++] = c;
    }
    while (j > 0 && (buf[j - 1] == ' ' || buf[j - 1] == '\t')) j--;
    buf[j] = 0;
    if (j != 64) return 0;
    memcpy(out, buf, 65);
    return 1;
}

/* ---- 原子落盘 ------------------------------------------------------------ */

/* 写 data\captures\<case>\<capture_id>.<ext>：临时文件 + MoveFileEx；路径白名单 + path_guard 防穿越 */
static int CapWriteFileAtomic(const char* cid, const char* capId, const char* ext,
                              const unsigned char* data, int len,
                              wchar_t* outFull, int outCap, char* err, int errCap) {
    char scase[160], sid[96];
    wchar_t wcase[176], wid[112], wext[16];
    wchar_t baseW[MAX_PATH * 2], caseDir[MAX_PATH * 2], fileW[MAX_PATH * 2], fullW[MAX_PATH * 2], tmpW[MAX_PATH * 2];
    FILE* fp;
    size_t wr;

    if (!g_dataDir[0]) { CapCopy(err, errCap, "数据目录未初始化"); return 0; }
    CapSafeName(cid, scase, (int)sizeof(scase));
    CapSafeName(capId, sid, (int)sizeof(sid));
    CapWidenAscii(scase, wcase, 176);
    CapWidenAscii(sid, wid, 112);
    CapWidenAscii(ext, wext, 16);

    _snwprintf(baseW, MAX_PATH * 2, L"%s\\captures", g_dataDir);
    baseW[MAX_PATH * 2 - 1] = 0;
    CapEnsureDirTreeW(baseW);
    if (PgPathHasReparseW(baseW)) { CapCopy(err, errCap, "存储目录不安全（包含重解析点）"); return 0; }

    _snwprintf(caseDir, MAX_PATH * 2, L"%s\\%s", baseW, wcase);
    caseDir[MAX_PATH * 2 - 1] = 0;
    CapEnsureDirTreeW(caseDir);
    if (PgPathHasReparseW(caseDir)) { CapCopy(err, errCap, "存储目录不安全（包含重解析点）"); return 0; }

    _snwprintf(fileW, MAX_PATH * 2, L"%s\\%s.%s", caseDir, wid, wext);
    fileW[MAX_PATH * 2 - 1] = 0;
    if (!PgSafeWithinW(baseW, fileW, 0, fullW, MAX_PATH * 2)) {
        CapCopy(err, errCap, "采集文件路径不允许写入");
        return 0;
    }
    _snwprintf(tmpW, MAX_PATH * 2, L"%s.tmp", fullW);
    tmpW[MAX_PATH * 2 - 1] = 0;

    fp = _wfopen(tmpW, L"wb");
    if (!fp) { CapCopy(err, errCap, "采集文件写入失败"); return 0; }
    wr = (len > 0) ? fwrite(data, 1, (size_t)len, fp) : 0;
    fflush(fp);
    fclose(fp);
    if ((int)wr != len) {
        DeleteFileW(tmpW);
        CapCopy(err, errCap, "采集文件写入不完整");
        return 0;
    }
    if (!MoveFileExW(tmpW, fullW, MOVEFILE_REPLACE_EXISTING)) {
        DeleteFileW(tmpW);
        CapCopy(err, errCap, "采集文件落盘失败");
        return 0;
    }
    wcsncpy(outFull, fullW, (size_t)outCap - 1);
    outFull[outCap - 1] = 0;
    return 1;
}

/* ---- 证据描述组装 -------------------------------------------------------- */

static void CapBuildDescription(cJSON* meta, const char* title, const char* captureType,
                                char* out, int cap) {
    char tmp[512];
    out[0] = 0;
    CapAppend(out, cap, "%s", title ? title : "");
    if (captureType && captureType[0]) CapAppend(out, cap, "（%s）", captureType);

    {
        const char* wm = CapJStr(meta, "watermark_text");
        if (wm[0]) {
            CapClipUtf8(wm, tmp, 160);
            CapCleanText(tmp, tmp, (int)sizeof(tmp));
            CapAppend(out, cap, " 水印：%s", tmp);
        }
    }
    {
        cJSON* gps = cJSON_GetObjectItemCaseSensitive(meta, "gps");
        double lat = 0, lng = 0, acc = 0;
        if (gps && cJSON_IsObject(gps) && CapGetNum(gps, "lat", &lat) && CapGetNum(gps, "lng", &lng)) {
            if (CapGetNum(gps, "acc", &acc) && acc > 0)
                CapAppend(out, cap, " GPS：(%.6f,%.6f) 精度±%.1fm", lat, lng, acc);
            else
                CapAppend(out, cap, " GPS：(%.6f,%.6f)", lat, lng);
        }
    }
    {
        cJSON* meas = cJSON_GetObjectItemCaseSensitive(meta, "measured");
        if (meas && cJSON_IsArray(meas)) {
            int n = cJSON_GetArraySize(meas), shown = 0;
            for (int i = 0; i < n && shown < 8; i++) {
                cJSON* it = cJSON_GetArrayItem(meas, i);
                const char* label;
                double len_cm = 0;
                if (!it || !cJSON_IsObject(it)) continue;
                label = CapJStr(it, "label");
                if (!CapGetNum(it, "length_cm", &len_cm)) {
                    if (!label[0]) continue;
                    CapAppend(out, cap, "%s%s", shown == 0 ? " 测量：" : "，", label);
                } else {
                    CapAppend(out, cap, "%s%s=%.6gcm", shown == 0 ? " 测量：" : "，",
                              label[0] ? label : "长度", len_cm);
                }
                shown++;
            }
        }
    }
    {
        const char* ocr = CapJStr(meta, "ocr_text");
        if (ocr[0]) {
            CapClipUtf8(ocr, tmp, 180);
            CapCleanText(tmp, tmp, (int)sizeof(tmp));
            CapAppend(out, cap, " OCR：%s", tmp);
        }
    }
    {
        const char* bc = CapJStr(meta, "barcode_text");
        if (bc[0]) {
            CapClipUtf8(bc, tmp, 120);
            CapCleanText(tmp, tmp, (int)sizeof(tmp));
            CapAppend(out, cap, " 条码：%s", tmp);
        }
    }
}

static int CapKnownTopKey(const char* k) {
    static const char* keys[] = {
        "case_id", "kind", "title", "file_base64", "mime", "file_name", "sha256", "meta",
        "client_id", "session_id", "client_time_ms", "time_offset_ms", "contract_version",
        "ocr_fields", "fields_confirmed", "seal_codes", "task_id", "review"
    };
    if (!k) return 0;
    for (int i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++)
        if (strcmp(k, keys[i]) == 0) return 1;
    return 0;
}

static void CapBadField(const char* field, const char* why, char* errCode, int ecap,
                        char* errMsg, int mcap, int* http) {
    if (http) *http = 400;
    CapCopy(errCode, ecap, "E_BAD_FIELD");
    _snprintf(errMsg, (size_t)mcap, "%s %s", field ? field : "", why ? why : "无效");
    errMsg[mcap - 1] = 0;
}

/* ---- 保存（HTTP 与 data_cmds 共用） -------------------------------------- */

char* CaptureSaveJson(cJSON* root, int* http_status) {
    const char* case_in;
    const char* kind_in;
    const char* title_in;
    const char* b64;
    const char* mime_in;
    const char* fname_in;
    const char* sha_in;
    char kind[32] = {0};
    char title[320] = {0};
    char mime[64] = {0};
    char source[16] = "desktop";
    const char* actor = "桌面";
    char capture_type[160] = {0};
    char sha[65] = {0};
    char evcode[64] = {0};
    char evid[96] = {0}, capId[96] = {0}, custid[96] = {0};
    char at[32] = {0};
    char desc[2400] = {0};
    char evdetail[800] = {0};
    char auditDetail[512] = {0};
    char sizeBuf[32] = {0};
    cJSON* metaObj = NULL;
    char* meta_json = NULL;
    unsigned char* data = NULL;
    int datalen = 0;
    char* cid = NULL;
    char* pathU8 = NULL;
    wchar_t fullW[MAX_PATH * 2] = {0};
    char errMsg[256] = {0};
    char errCode[48] = "E_ERROR";
    const char* client_id_in;
    const char* session_id_in;
    char clientId[160] = {0};
    char sessId[160] = {0};
    char effSession[160] = {0};
    char manifestHash[65] = {0};
    char* respText = NULL;
    int http = 500;

    if (http_status) *http_status = 500;
    if (!root || !cJSON_IsObject(root)) {
        if (http_status) *http_status = 400;
        return CapErrJson("E_INVALID_JSON", "请求体不是有效 JSON 对象");
    }

    case_in = CapJStr(root, "case_id");
    kind_in = CapJStr(root, "kind");
    title_in = CapJStr(root, "title");
    b64 = CapJStr(root, "file_base64");
    mime_in = CapJStr(root, "mime");
    fname_in = CapJStr(root, "file_name");
    sha_in = CapJStr(root, "sha256");
    client_id_in = CapJStr(root, "client_id");
    session_id_in = CapJStr(root, "session_id");
    if (strlen(client_id_in) > 128) {
        if (http_status) *http_status = 400;
        return CapErrJson("E_BAD_REQUEST", "client_id 过长（最多128字节）");
    }
    if (strlen(session_id_in) > 128) {
        if (http_status) *http_status = 400;
        return CapErrJson("E_BAD_REQUEST", "session_id 过长（最多128字节）");
    }
    if (client_id_in[0]) {
        CapClipUtf8(client_id_in, clientId, (int)sizeof(clientId));
        CapCleanText(clientId, clientId, (int)sizeof(clientId));
    }
    if (session_id_in[0]) {
        CapClipUtf8(session_id_in, sessId, (int)sizeof(sessId));
        CapCleanText(sessId, sessId, (int)sizeof(sessId));
    }

    if (!case_in[0]) { http = 400; goto fail_code; }
    if (!kind_in[0] || !CapKindValid(kind_in)) { http = 400; goto fail_kind; }
    if (!b64[0]) { http = 400; goto fail_b64; }

    /* base64 长度预检 + 解码（上限 32MB 解码后） */
    {
        size_t bl = strlen(b64);
        if ((long long)bl > CAPTURE_B64_MAX_CHARS) { http = 413; goto fail_too_large; }
        data = CapB64Decode(b64, (int)bl, &datalen);
        if (!data || datalen <= 0) {
            free(data);
            data = NULL;
            http = 400;
            goto fail_b64;
        }
        if ((long long)datalen > CAPTURE_MAX_BYTES) { http = 413; goto fail_too_large; }
    }

    /* kind 规范化（小写） */
    {
        int i = 0;
        for (; kind_in[i] && i < (int)sizeof(kind) - 1; i++) {
            char c = kind_in[i];
            if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
            kind[i] = c;
        }
        kind[i] = 0;
    }

    /* 服务端真实 SHA-256；客户端提供则做规范化比对 */
    ComplianceSha256Buffer(data, (size_t)datalen, sha);
    if (sha_in[0]) {
        char given[65];
        if (!CapNormalizeSha(sha_in, given) || _stricmp(given, sha) != 0) {
            http = 400;
            if (http_status) *http_status = 400;
            free(data);
            data = NULL;
            return CapErrJson("E_SHA_MISMATCH", "sha256 校验不一致");
        }
    }

    /* meta 解析（对象或 JSON 字符串）；source 规范化写入 meta */
    {
        cJSON* mi = cJSON_GetObjectItemCaseSensitive(root, "meta");
        if (mi && cJSON_IsObject(mi)) {
            metaObj = cJSON_Duplicate(mi, 1);
        } else if (mi && cJSON_IsString(mi) && mi->valuestring && mi->valuestring[0]) {
            cJSON* p = cJSON_Parse(mi->valuestring);
            if (p && cJSON_IsObject(p)) metaObj = p;
            else cJSON_Delete(p);
        }
        if (!metaObj) metaObj = cJSON_CreateObject();
        if (!metaObj) { http = 500; CapCopy(errMsg, sizeof(errMsg), "内存不足"); goto fail_msg; }
        {
            const char* srcIn = CapJStr(metaObj, "source");
            if (srcIn[0] && _stricmp(srcIn, "harmony") == 0) CapCopy(source, sizeof(source), "harmony");
            else CapCopy(source, sizeof(source), "desktop");
            cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "source");
            cJSON_AddStringToObject(metaObj, "source", source);
        }
        {
            char ctRaw[512];
            CapClipUtf8(CapJStr(metaObj, "capture_type"), ctRaw, (int)sizeof(ctRaw));
            CapCleanText(ctRaw, capture_type, (int)sizeof(capture_type));
        }
        /* ---- 采集契约 v1 可选字段合并进 meta + 未知顶层字段保留 ---- */
        {
            cJSON* of = cJSON_GetObjectItemCaseSensitive(root, "ocr_fields");
            if (of && !cJSON_IsNull(of)) {
                if (!cJSON_IsObject(of)) {
                    CapBadField("ocr_fields", "必须为对象", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                    goto fail_msg;
                }
                cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "ocr_fields");
                cJSON_AddItemToObject(metaObj, "ocr_fields", cJSON_Duplicate(of, 1));
            }
            {
                cJSON* rv = cJSON_GetObjectItemCaseSensitive(root, "review");
                if (rv && !cJSON_IsNull(rv)) {
                    if (!cJSON_IsObject(rv)) {
                        CapBadField("review", "必须为对象", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                    cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "review");
                    cJSON_AddItemToObject(metaObj, "review", cJSON_Duplicate(rv, 1));
                }
            }
            {
                cJSON* fc = cJSON_GetObjectItemCaseSensitive(root, "fields_confirmed");
                if (fc && !cJSON_IsNull(fc)) {
                    if (!cJSON_IsBool(fc)) {
                        CapBadField("fields_confirmed", "必须为布尔值", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                    cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "fields_confirmed");
                    cJSON_AddBoolToObject(metaObj, "fields_confirmed", cJSON_IsTrue(fc) ? 1 : 0);
                }
            }
            {
                cJSON* sc = cJSON_GetObjectItemCaseSensitive(root, "seal_codes");
                if (sc && !cJSON_IsNull(sc)) {
                    if (!cJSON_IsArray(sc) && !cJSON_IsString(sc)) {
                        CapBadField("seal_codes", "必须为数组或字符串", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                    cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "seal_codes");
                    cJSON_AddItemToObject(metaObj, "seal_codes", cJSON_Duplicate(sc, 1));
                }
            }
            {
                cJSON* tk = cJSON_GetObjectItemCaseSensitive(root, "task_id");
                if (tk && !cJSON_IsNull(tk)) {
                    if (!cJSON_IsString(tk)) {
                        CapBadField("task_id", "必须为字符串", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                    if (strlen(tk->valuestring) > 128) {
                        CapBadField("task_id", "过长（最多128字节）", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                    cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "task_id");
                    cJSON_AddStringToObject(metaObj, "task_id", tk->valuestring);
                }
            }
            {
                static const char* numOrStrKeys[3] = { "client_time_ms", "time_offset_ms", "contract_version" };
                for (int ki = 0; ki < 3; ki++) {
                    cJSON* it = cJSON_GetObjectItemCaseSensitive(root, numOrStrKeys[ki]);
                    if (!it || cJSON_IsNull(it)) continue;
                    if (cJSON_IsNumber(it)) {
                        cJSON_DeleteItemFromObjectCaseSensitive(metaObj, numOrStrKeys[ki]);
                        cJSON_AddNumberToObject(metaObj, numOrStrKeys[ki], cJSON_GetNumberValue(it));
                    } else if (cJSON_IsString(it) && it->valuestring) {
                        char vbuf[64];
                        if (strlen(it->valuestring) > 60) {
                            CapBadField(numOrStrKeys[ki], "过长", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                            goto fail_msg;
                        }
                        CapCopy(vbuf, sizeof(vbuf), it->valuestring);
                        cJSON_DeleteItemFromObjectCaseSensitive(metaObj, numOrStrKeys[ki]);
                        cJSON_AddStringToObject(metaObj, numOrStrKeys[ki], vbuf);
                    } else {
                        CapBadField(numOrStrKeys[ki], "必须为数字或字符串", errCode, sizeof(errCode), errMsg, sizeof(errMsg), &http);
                        goto fail_msg;
                    }
                }
            }
            if (clientId[0]) {
                cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "client_id");
                cJSON_AddStringToObject(metaObj, "client_id", clientId);
            }
            if (sessId[0]) {
                cJSON_DeleteItemFromObjectCaseSensitive(metaObj, "session_id");
                cJSON_AddStringToObject(metaObj, "session_id", sessId);
            }
            for (cJSON* ch = root->child; ch; ch = ch->next) {
                if (!ch->string) continue;
                if (CapKnownTopKey(ch->string)) continue;
                if (cJSON_GetObjectItemCaseSensitive(metaObj, ch->string)) continue;
                cJSON_AddItemToObject(metaObj, ch->string, cJSON_Duplicate(ch, 1));
            }
        }
        meta_json = cJSON_PrintUnformatted(metaObj);
        if (!meta_json) { http = 500; CapCopy(errMsg, sizeof(errMsg), "meta 序列化失败"); goto fail_msg; }
    }
    actor = (strcmp(source, "harmony") == 0) ? "闻简" : "桌面";

    /* mime 白名单 / 安全化；未提供时按 file_name 推断 */
    {
        char raw[128];
        if (mime_in[0]) {
            CapCopy(raw, sizeof(raw), mime_in);
        } else {
            CapInferMime(fname_in, raw, (int)sizeof(raw));
        }
        CapSanitizeMime(raw, mime, (int)sizeof(mime));
    }

    /* title：去控制字符，空则自动生成 */
    {
        char tmp[512];
        CapClipUtf8(title_in, tmp, (int)sizeof(tmp));
        CapCleanText(tmp, title, (int)sizeof(title));
        if (!title[0]) CapDefaultTitle(kind, title, (int)sizeof(title));
    }

    /* 解析案件 + 会话校验 + 客户端幂等判定（持锁短临界区） */
    DbLock();
    if (!g_db) {
        DbUnlock();
        http = 500;
        CapCopy(errMsg, sizeof(errMsg), "数据库未就绪");
        goto fail_msg;
    }
    CaptureEnsureTables();
    cid = CapResolveCase(case_in);
    if (cid && cid[0] && sessId[0]) {
        char* owner = DbScalar("SELECT case_id FROM capture_sessions WHERE id=? LIMIT 1",
                               (const char*[]){ sessId }, 1);
        if (!owner || _stricmp(owner, cid) != 0) {
            free(owner);
            DbUnlock();
            free(cid);
            cid = NULL;
            if (http_status) *http_status = 404;
            /* 走统一收尾释放 data / metaObj / meta_json，避免大缓冲泄漏 */
            respText = CapErrJson("E_SESSION_NOT_FOUND", "采集会话不存在或不属于该案件");
            goto done;
        }
        free(owner);
    }
    if (cid && cid[0] && clientId[0]) {
        sqlite3_stmt* ist = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(evidence_id,''),COALESCE(evidence_code,''),COALESCE(sha256,''),"
                "COALESCE(size,0),COALESCE(meta_json,'{}'),COALESCE(manifest_hash,''),"
                "COALESCE(session_id,'') FROM mobile_captures "
                "WHERE case_id=? AND client_id=? LIMIT 1", -1, &ist, NULL) == SQLITE_OK) {
            S.bind_text(ist, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(ist, 2, clientId, -1, SQLITE_TRANSIENT);
            if (S.step(ist) == SQLITE_ROW) {
                char eid[96], evstr[96], ecode[96], esha[65], ehash[65], esess[160];
                long long esize = S.column_int64(ist, 4);
                char* emeta = _strdup(CapTxt(ist, 5));
                CapCopy(eid, sizeof(eid), CapTxt(ist, 0));
                CapCopy(evstr, sizeof(evstr), CapTxt(ist, 1));
                CapCopy(ecode, sizeof(ecode), CapTxt(ist, 2));
                CapCopy(esha, sizeof(esha), CapTxt(ist, 3));
                CapCopy(ehash, sizeof(ehash), CapTxt(ist, 6));
                CapCopy(esess, sizeof(esess), CapTxt(ist, 7));
                S.finalize(ist);
                DbUnlock();
                {
                    cJSON* mo = (emeta && emeta[0]) ? cJSON_Parse(emeta) : NULL;
                    cJSON* resp = cJSON_CreateObject();
                    char* outjs = NULL;
                    if (resp) {
                        cJSON_AddBoolToObject(resp, "ok", 1);
                        cJSON_AddBoolToObject(resp, "idempotent", 1);
                        cJSON_AddStringToObject(resp, "capture_id", eid);
                        cJSON_AddStringToObject(resp, "evidence_id", evstr);
                        cJSON_AddStringToObject(resp, "code", ecode);
                        cJSON_AddStringToObject(resp, "sha256", esha);
                        cJSON_AddNumberToObject(resp, "size", (double)esize);
                        cJSON_AddItemToObject(resp, "meta", (mo && cJSON_IsObject(mo)) ? mo : cJSON_CreateObject());
                        if (mo && !cJSON_IsObject(mo)) cJSON_Delete(mo);
                        cJSON_AddStringToObject(resp, "client_id", clientId);
                        cJSON_AddStringToObject(resp, "session_id", esess);
                        cJSON_AddStringToObject(resp, "manifest_hash", ehash);
                        cJSON_AddNumberToObject(resp, "contract_version", 1);
                        cJSON_AddStringToObject(resp, "message", "已存在（幂等）");
                        outjs = cJSON_PrintUnformatted(resp);
                        cJSON_Delete(resp);
                    }
                    free(emeta);
                    free(data);
                    free(cid);
                    if (metaObj) cJSON_Delete(metaObj);
                    free(meta_json);
                    if (http_status) *http_status = 200;
                    return outjs ? outjs : CapErrJson("E_INTERNAL", "序列化失败");
                }
            }
            S.finalize(ist);
        }
    }
    DbUnlock();
    if (!cid || !cid[0]) {
        http = 404;
        if (http_status) *http_status = 404;
        free(cid);
        cid = NULL;
        /* 走统一收尾释放 data / metaObj / meta_json（此前直接 return 会泄漏） */
        respText = CapErrJson("E_CASE_NOT_FOUND", "案件不存在");
        goto done;
    }

    /* 生成 ID 并原子落盘（不持 DB 锁） */
    NewId("cap", capId, sizeof(capId));
    if (!CapWriteFileAtomic(cid, capId, CapExtForMime(mime), data, datalen,
                            fullW, MAX_PATH * 2, errMsg, (int)sizeof(errMsg))) {
        http = 500;
        goto fail_msg;
    }
    pathU8 = W2U8_Alloc(fullW);
    if (!pathU8 || !pathU8[0]) { http = 500; CapCopy(errMsg, sizeof(errMsg), "内存不足"); goto fail_delete; }

    NewId("ev", evid, sizeof(evid));
    NowStr(at, sizeof(at));

    /* 事务化写入：captures + evidence + custody + case_events + event_stream */
    {
        int ok1 = 0, ok2 = 0, ok3 = 0, ok4 = 0, ok5 = 0, committed = 0;
        int exist = 0;

        desc[0] = 0;
        CapBuildDescription(metaObj, title, capture_type, desc, (int)sizeof(desc));
        _snprintf(evdetail, sizeof(evdetail), "%s %s", evcode, title);
        evdetail[sizeof(evdetail) - 1] = 0;
        _snprintf(sizeBuf, sizeof(sizeBuf), "%d", datalen);
        sizeBuf[sizeof(sizeBuf) - 1] = 0;

        DbLock();
        if (!g_db) { DbUnlock(); http = 500; CapCopy(errMsg, sizeof(errMsg), "数据库未就绪"); goto fail_delete; }
        CaptureEnsureTables();
        exist = DbInt("SELECT COUNT(*) FROM cases WHERE id=?", (const char*[]){ cid }, 1);
        if (exist <= 0) {
            DbUnlock();
            http = 404;
            CapCopy(errMsg, sizeof(errMsg), "案件不存在");
            goto fail_delete;
        }
        if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
            DbUnlock();
            http = 500;
            CapCopy(errMsg, sizeof(errMsg), "数据库忙，请稍后重试");
            goto fail_delete;
        }

        CapGenEvidenceCode(evcode, (int)sizeof(evcode));
        evdetail[0] = 0;
        _snprintf(evdetail, sizeof(evdetail), "%s %s", evcode, title);
        evdetail[sizeof(evdetail) - 1] = 0;

        /* 会话挂接：显式 session_id 优先；否则自动挂接案件最近 open 会话 */
        if (sessId[0]) {
            CapCopy(effSession, sizeof(effSession), sessId);
        } else {
            char* openId = DbScalar("SELECT id FROM capture_sessions WHERE case_id=? AND status='open' "
                                    "ORDER BY created_at DESC, rowid DESC LIMIT 1",
                                    (const char*[]){ cid }, 1);
            if (openId && openId[0]) CapCopy(effSession, sizeof(effSession), openId);
            free(openId);
        }
        /* manifest_hash：核心字段规范化 SHA-256 */
        {
            char mcanon[1600];
            _snprintf(mcanon, sizeof(mcanon), "capture-manifest-v1|%s|%s|%s|%s|%s|%d|%s|%s|%s",
                      cid, kind, capture_type, title, mime, datalen, sha, clientId, effSession);
            mcanon[sizeof(mcanon) - 1] = 0;
            Sha256Hex(mcanon, manifestHash);
        }

        /* 1) mobile_captures */
        {
            const char* ps[18] = {
                capId, cid, kind, capture_type, title, mime, sizeBuf, sha,
                pathU8, evid, evcode, meta_json, source, actor, at,
                clientId, manifestHash, effSession
            };
            ok1 = DbRun("INSERT INTO mobile_captures("
                        "id,case_id,kind,capture_type,title,mime,size,sha256,file_path,"
                        "evidence_id,evidence_code,meta_json,source,created_by,created_at,"
                        "client_id,manifest_hash,session_id) "
                        "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 18);
        }
        /* 2) evidence */
        {
            const char* eps[9] = {
                evid, cid, evcode, CapKindEvidenceType(kind), "DISCOVERED",
                "移动采集", sha, desc, at
            };
            ok2 = DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) "
                        "VALUES(?,?,?,?,?,?,?,?,?)", eps, 9);
        }
        /* 3) evidence_custody 初始保管链（与 DCustodyVerify 规范一致） */
        {
            char ccanon[1024], chash[65];
            NewId("cust", custid, sizeof(custid));
            _snprintf(ccanon, sizeof(ccanon), "GENESIS|%s|DISCOVERED||%s|%s", evid, actor, at);
            ccanon[sizeof(ccanon) - 1] = 0;
            Sha256Hex(ccanon, chash);
            const char* cps[8] = { custid, evid, "DISCOVERED", "", actor, at, "GENESIS", chash };
            ok3 = DbRun("INSERT INTO evidence_custody("
                        "id,evidence_id,action,from_party,to_party,at,prev_hash,hash) "
                        "VALUES(?,?,?,?,?,?,?,?)", cps, 8);
        }
        /* 4) case_events 哈希链续接 */
        {
            const char* pps[1] = { cid };
            char* prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
            char canon[2400], h[65];
            if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
            _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS", cid, "移动采集", evdetail, at);
            canon[sizeof(canon) - 1] = 0;
            Sha256Hex(canon, h);
            const char* ces[7] = { cid, actor, "移动采集", evdetail, at, prev ? prev : "GENESIS", h };
            ok4 = DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) "
                        "VALUES(?,?,?,?,?,?,?)", ces, 7);
            free(prev);
        }
        /* 5) event_stream：evidence.created（后台调度异步消费自动编排） */
        {
            cJSON* ep = cJSON_CreateObject();
            char* eps = NULL;
            if (ep) {
                cJSON_AddStringToObject(ep, "case_id", cid);
                cJSON_AddStringToObject(ep, "capture_id", capId);
                cJSON_AddStringToObject(ep, "evidence_id", evid);
                cJSON_AddStringToObject(ep, "code", evcode);
                cJSON_AddStringToObject(ep, "kind", kind);
                cJSON_AddStringToObject(ep, "source", source);
                eps = cJSON_PrintUnformatted(ep);
                cJSON_Delete(ep);
            }
            ok5 = DbRun("INSERT INTO event_stream(type,payload,created_at) VALUES(?,?,?)",
                        (const char*[]){ "evidence.created", eps ? eps : "{}", at }, 3);
            free(eps);
        }
        /* 6) 会话事件 capture_added */
        {
            int ok6 = 1;
            if (effSession[0]) {
                cJSON* sv = cJSON_CreateObject();
                char* svjs = NULL;
                if (sv) {
                    cJSON_AddStringToObject(sv, "capture_id", capId);
                    cJSON_AddStringToObject(sv, "evidence_id", evid);
                    cJSON_AddStringToObject(sv, "code", evcode);
                    cJSON_AddStringToObject(sv, "kind", kind);
                    cJSON_AddStringToObject(sv, "capture_type", capture_type);
                    svjs = cJSON_PrintUnformatted(sv);
                    cJSON_Delete(sv);
                }
                ok6 = CaptureSessionEventInsert(effSession, cid, "capture_added", capId, title,
                                                svjs ? svjs : "{}", actor, at);
                free(svjs);
            }
            ok5 = ok5 && ok6;
        }

        if (ok1 && ok2 && ok3 && ok4 && ok5 &&
            S.exec(g_db, "COMMIT", NULL, NULL, NULL) == SQLITE_OK) {
            committed = 1;
        } else {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
        }
        if (committed) {
            _snprintf(auditDetail, sizeof(auditDetail), "%s|%s|%s|%s|%s|%s",
                      cid, kind, sizeBuf, evcode, source, title);
            auditDetail[sizeof(auditDetail) - 1] = 0;
            Audit(actor, "CAPTURE_SAVED", "capture", capId, auditDetail);
        }
        DbUnlock();
        if (!committed) {
            http = 500;
            CapCopy(errMsg, sizeof(errMsg), "采集入库失败");
            goto fail_delete;
        }
    }

    http = 200;

    /* 释放锁后刷新知识图谱（KgRebuildCase 内部自行加锁） */
    {
        char* kgjs = NULL;
        KgRebuildCase(cid, &kgjs);
        if (kgjs) free(kgjs);
    }

    /* 成功响应 */
    {
        cJSON* resp = cJSON_CreateObject();
        if (!resp) { respText = CapErrJson("E_INTERNAL", "内存不足"); http = 500; if (http_status) *http_status = 500; goto done; }
        cJSON_AddBoolToObject(resp, "ok", 1);
        cJSON_AddBoolToObject(resp, "idempotent", 0);
        cJSON_AddStringToObject(resp, "capture_id", capId);
        cJSON_AddStringToObject(resp, "evidence_id", evid);
        cJSON_AddStringToObject(resp, "code", evcode);
        cJSON_AddStringToObject(resp, "sha256", sha);
        cJSON_AddNumberToObject(resp, "size", (double)datalen);
        cJSON_AddStringToObject(resp, "client_id", clientId);
        cJSON_AddStringToObject(resp, "session_id", effSession);
        cJSON_AddStringToObject(resp, "manifest_hash", manifestHash);
        cJSON_AddNumberToObject(resp, "contract_version", 1);
        cJSON_AddItemToObject(resp, "meta", cJSON_Duplicate(metaObj, 1));
        cJSON_AddStringToObject(resp, "message", "已入库");
        respText = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (!respText) { respText = CapErrJson("E_INTERNAL", "序列化失败"); http = 500; }
    }
    if (http_status) *http_status = http;
    goto done;

fail_code:
    if (http_status) *http_status = 400;
    respText = CapErrJson("E_BAD_REQUEST", "缺少 case_id");
    goto done;
fail_kind:
    if (http_status) *http_status = 400;
    respText = CapErrJson("E_BAD_KIND",
        "kind 必须为 photo/document/portrait/vehicle/evidence/footprint/video/barcode/other");
    goto done;
fail_b64:
    if (http_status) *http_status = 400;
    respText = CapErrJson("E_BAD_BASE64", "缺少 file_base64 或 base64 解码失败");
    goto done;
fail_too_large:
    if (http_status) *http_status = 413;
    respText = CapErrJson("E_TOO_LARGE", "采集文件超过 32MB 限制");
    goto done;
fail_delete:
    if (fullW[0]) DeleteFileW(fullW);
fail_msg:
    if (http_status) *http_status = http;
    respText = CapErrJson(http == 404 ? "E_CASE_NOT_FOUND" : errCode,
                          errMsg[0] ? errMsg : "采集保存失败");
done:
    free(data);
    free(cid);
    free(pathU8);
    if (metaObj) cJSON_Delete(metaObj);
    free(meta_json);
    return respText ? respText : CapErrJson("E_INTERNAL", "内存不足");
}

/* ---- GET /captures 列表 --------------------------------------------------- */

char* CapturesListJson(const char* case_id, const char* kind, int limit, int* http_status) {
    char* cid = NULL;
    cJSON* resp = NULL;
    cJSON* arr = NULL;
    char msg[128] = {0};
    int http = 500;
    int count = 0;

    if (http_status) *http_status = 500;
    if (!case_id || !case_id[0]) {
        if (http_status) *http_status = 400;
        return CapErrJson("E_BAD_REQUEST", "缺少 case_id");
    }
    if (limit <= 0) limit = 50;
    if (limit > 200) limit = 200;

    DbLock();
    if (!g_db) {
        DbUnlock();
        CapCopy(msg, sizeof(msg), "数据库未就绪");
        return CapErrJson("E_ERROR", msg);
    }
    CaptureEnsureTables();
    cid = CapResolveCase(case_id);
    if (!cid) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CapErrJson("E_CASE_NOT_FOUND", "案件不存在");
    }
    arr = cJSON_CreateArray();
    if (!arr) {
        DbUnlock();
        free(cid);
        return CapErrJson("E_INTERNAL", "内存不足");
    }
    {
        char sql[768];
        sqlite3_stmt* st = NULL;
        _snprintf(sql, sizeof(sql),
                  "SELECT id,COALESCE(case_id,''),COALESCE(kind,''),COALESCE(capture_type,''),"
                  "COALESCE(title,''),COALESCE(mime,''),COALESCE(size,0),COALESCE(sha256,''),"
                  "COALESCE(evidence_id,''),COALESCE(evidence_code,''),COALESCE(meta_json,'{}'),"
                  "COALESCE(source,''),COALESCE(created_at,''),COALESCE(client_id,''),"
                  "COALESCE(session_id,''),COALESCE(manifest_hash,'') FROM mobile_captures "
                  "WHERE case_id=?%s ORDER BY created_at DESC, rowid DESC LIMIT %d",
                  (kind && kind[0]) ? " AND kind=?" : "", limit);
        sql[sizeof(sql) - 1] = 0;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            int bi = 1;
            S.bind_text(st, bi++, cid, -1, SQLITE_TRANSIENT);
            if (kind && kind[0]) S.bind_text(st, bi++, kind, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON* mo;
                const char* mj;
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", CapTxt(st, 0));
                cJSON_AddStringToObject(o, "case_id", CapTxt(st, 1));
                cJSON_AddStringToObject(o, "kind", CapTxt(st, 2));
                cJSON_AddStringToObject(o, "capture_type", CapTxt(st, 3));
                cJSON_AddStringToObject(o, "title", CapTxt(st, 4));
                cJSON_AddStringToObject(o, "mime", CapTxt(st, 5));
                cJSON_AddNumberToObject(o, "size", (double)S.column_int64(st, 6));
                cJSON_AddStringToObject(o, "sha256", CapTxt(st, 7));
                cJSON_AddStringToObject(o, "evidence_id", CapTxt(st, 8));
                cJSON_AddStringToObject(o, "evidence_code", CapTxt(st, 9));
                mj = CapTxt(st, 10);
                mo = (mj && mj[0]) ? cJSON_Parse(mj) : NULL;
                /* 兼容字段：time_offset_ms 始终输出（缺省 0）；client_time_ms/contract_version 存在则输出 */
                {
                    double tos = 0;
                    cJSON* tj = mo ? cJSON_GetObjectItemCaseSensitive(mo, "time_offset_ms") : NULL;
                    if (tj && cJSON_IsNumber(tj)) tos = cJSON_GetNumberValue(tj);
                    else if (tj && cJSON_IsString(tj) && tj->valuestring) tos = atof(tj->valuestring);
                    cJSON_AddNumberToObject(o, "time_offset_ms", tos);
                    if (mo) {
                        cJSON* ct = cJSON_GetObjectItemCaseSensitive(mo, "client_time_ms");
                        if (ct && cJSON_IsNumber(ct)) cJSON_AddNumberToObject(o, "client_time_ms", cJSON_GetNumberValue(ct));
                        else if (ct && cJSON_IsString(ct) && ct->valuestring) cJSON_AddNumberToObject(o, "client_time_ms", atof(ct->valuestring));
                        {
                            cJSON* cv = cJSON_GetObjectItemCaseSensitive(mo, "contract_version");
                            if (cv) cJSON_AddItemToObject(o, "contract_version", cJSON_Duplicate(cv, 1));
                        }
                    }
                }
                if (mo) cJSON_AddItemToObject(o, "meta", mo);
                else cJSON_AddItemToObject(o, "meta", cJSON_CreateObject());
                cJSON_AddStringToObject(o, "source", CapTxt(st, 11));
                cJSON_AddStringToObject(o, "created_at", CapTxt(st, 12));
                cJSON_AddStringToObject(o, "client_id", CapTxt(st, 13));
                cJSON_AddStringToObject(o, "session_id", CapTxt(st, 14));
                cJSON_AddStringToObject(o, "manifest_hash", CapTxt(st, 15));
                cJSON_AddItemToArray(arr, o);
                count++;
            }
            S.finalize(st);
        } else {
            CapCopy(msg, sizeof(msg), "采集记录查询失败");
        }
    }
    DbUnlock();

    if (msg[0]) {
        cJSON_Delete(arr);
        free(cid);
        return CapErrJson("E_ERROR", msg);
    }
    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(arr);
        free(cid);
        return CapErrJson("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddNumberToObject(resp, "count", count);
    cJSON_AddItemToObject(resp, "captures", arr);
    http = 200;
    {
        char* s = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (http_status) *http_status = http;
        free(cid);
        return s ? s : CapErrJson("E_INTERNAL", "序列化失败");
    }
}

/* ---- GET /capture/image 读取原始字节 -------------------------------------- */

int CaptureReadImage(const char* id, unsigned char** data_out, int* len_out,
                     char* mime_out, int mime_cap, int* http_status,
                     char* msg, int msg_cap) {
    char pathBuf[MAX_PATH * 4] = {0};
    char mimeBuf[64] = {0};
    wchar_t baseW[MAX_PATH * 2], wpath[MAX_PATH * 2], fullW[MAX_PATH * 2];
    unsigned char* buf = NULL;
    int flen = 0;

    if (data_out) *data_out = NULL;
    if (len_out) *len_out = 0;
    if (mime_out && mime_cap > 0) mime_out[0] = 0;
    if (http_status) *http_status = 500;
    if (msg && msg_cap > 0) msg[0] = 0;

    if (!id || !id[0]) {
        if (http_status) *http_status = 400;
        CapCopy(msg, msg_cap, "缺少 id");
        return 0;
    }

    DbLock();
    if (!g_db) {
        DbUnlock();
        CapCopy(msg, msg_cap, "数据库未就绪");
        return 0;
    }
    CaptureEnsureTables();
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(file_path,''),COALESCE(mime,'') FROM mobile_captures WHERE id=? LIMIT 1",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                CapCopy(pathBuf, (int)sizeof(pathBuf), CapTxt(st, 0));
                CapCopy(mimeBuf, (int)sizeof(mimeBuf), CapTxt(st, 1));
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    if (!pathBuf[0]) {
        if (http_status) *http_status = 404;
        CapCopy(msg, msg_cap, "采集记录不存在");
        return 0;
    }
    if (!g_dataDir[0]) {
        if (http_status) *http_status = 500;
        CapCopy(msg, msg_cap, "数据目录未初始化");
        return 0;
    }
    _snwprintf(baseW, MAX_PATH * 2, L"%s\\captures", g_dataDir);
    baseW[MAX_PATH * 2 - 1] = 0;
    if (PgPathHasReparseW(baseW)) {
        if (http_status) *http_status = 403;
        CapCopy(msg, msg_cap, "采集目录不安全（包含重解析点）");
        return 0;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, pathBuf, -1, wpath, MAX_PATH * 2) <= 0) {
        if (http_status) *http_status = 400;
        CapCopy(msg, msg_cap, "采集文件路径无效");
        return 0;
    }
    if (!PgSafeWithinW(baseW, wpath, 1, fullW, MAX_PATH * 2)) {
        if (http_status) *http_status = 403;
        CapCopy(msg, msg_cap, "采集文件路径不允许访问");
        return 0;
    }
    {
        DWORD attr = GetFileAttributesW(fullW);
        if (attr == INVALID_FILE_ATTRIBUTES || (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            if (http_status) *http_status = 404;
            CapCopy(msg, msg_cap, "采集文件不存在");
            return 0;
        }
    }
    buf = CapReadFileAllW(fullW, &flen);
    if (!buf) {
        if (http_status) *http_status = 404;
        CapCopy(msg, msg_cap, "采集文件读取失败");
        return 0;
    }
    if (mime_out && mime_cap > 0) {
        CapSanitizeMime(mimeBuf, mime_out, mime_cap);
    }
    if (data_out) *data_out = buf; else free(buf);
    if (len_out) *len_out = flen;
    if (http_status) *http_status = 200;
    return 1;
}

char* CaptureImageActionJson(const char* id) {
    unsigned char* data = NULL;
    int len = 0, http = 500;
    char mime[64] = {0};
    char msg[256] = {0};
    char* b64 = NULL;
    cJSON* r = NULL;
    char* out = NULL;

    if (!id || !id[0]) return CapErrJson("E_BAD_REQUEST", "缺少 id");
    if (!CaptureReadImage(id, &data, &len, mime, (int)sizeof(mime), &http, msg, (int)sizeof(msg))) {
        return CapErrJson(http == 404 ? "E_NOT_FOUND" : "E_ERROR",
                          msg[0] ? msg : "采集文件读取失败");
    }
    if ((long long)len > CAPTURE_ACTION_MAX_BYTES) {
        free(data);
        return CapErrJson("E_TOO_LARGE", "文件过大（超过 8MB），请通过 /capture/image 获取");
    }
    b64 = CapB64Encode(data, len);
    free(data);
    if (!b64) return CapErrJson("E_INTERNAL", "base64 编码失败");
    r = cJSON_CreateObject();
    if (!r) { free(b64); return CapErrJson("E_INTERNAL", "内存不足"); }
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "mime", mime);
    cJSON_AddNumberToObject(r, "size", (double)len);
    cJSON_AddStringToObject(r, "base64", b64);
    free(b64);
    out = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    return out ? out : CapErrJson("E_INTERNAL", "序列化失败");
}

/* ---- 动作 capture.summary ------------------------------------------------- */

char* CapturesSummaryJson(const char* case_id, int* http_status) {
    char* cid = NULL;
    cJSON* byKind = NULL;
    cJSON* byType = NULL;
    cJSON* cl = NULL;
    cJSON* sugg = NULL;
    cJSON* resp = NULL;
    int total = 0;
    int complete = 1;
    char tplId[80] = {0};
    char tplName[200] = {0};
    int tplVer = 1;
    char* out = NULL;

    if (http_status) *http_status = 500;
    if (!case_id || !case_id[0]) {
        if (http_status) *http_status = 400;
        return CapErrJson("E_BAD_REQUEST", "缺少 case_id");
    }

    DbLock();
    if (!g_db) {
        DbUnlock();
        return CapErrJson("E_ERROR", "数据库未就绪");
    }
    CaptureEnsureTables();
    cid = CapResolveCase(case_id);
    if (!cid) {
        DbUnlock();
        if (http_status) *http_status = 404;
        return CapErrJson("E_CASE_NOT_FOUND", "案件不存在");
    }
    byKind = cJSON_CreateObject();
    byType = cJSON_CreateObject();
    if (!byKind || !byType) {
        if (byKind) cJSON_Delete(byKind);
        if (byType) cJSON_Delete(byType);
        DbUnlock();
        free(cid);
        return CapErrJson("E_INTERNAL", "内存不足");
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(kind,''),COUNT(*) FROM mobile_captures WHERE case_id=? GROUP BY kind",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* k = CapTxt(st, 0);
                int n = S.column_int(st, 1);
                total += n;
                cJSON_AddNumberToObject(byKind, (k && k[0]) ? k : "other", (double)n);
            }
            S.finalize(st);
        }
        st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT COALESCE(capture_type,''),COUNT(*) FROM mobile_captures "
                "WHERE case_id=? AND COALESCE(capture_type,'')<>'' GROUP BY capture_type",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON_AddNumberToObject(byType, CapTxt(st, 0), (double)S.column_int(st, 1));
            }
            S.finalize(st);
        }
    }
    DbUnlock();

    cl = cJSON_CreateArray();
    sugg = cJSON_CreateArray();
    if (!cl || !sugg) {
        if (cl) cJSON_Delete(cl);
        if (sugg) cJSON_Delete(sugg);
        cJSON_Delete(byKind);
        cJSON_Delete(byType);
        free(cid);
        return CapErrJson("E_INTERNAL", "内存不足");
    }
    CaptureTemplateChecklistBuild(cid, cl, sugg, &complete,
                                  tplId, (int)sizeof(tplId), tplName, (int)sizeof(tplName), &tplVer);

    resp = cJSON_CreateObject();
    if (!resp) {
        cJSON_Delete(cl);
        cJSON_Delete(sugg);
        cJSON_Delete(byKind);
        cJSON_Delete(byType);
        free(cid);
        return CapErrJson("E_INTERNAL", "内存不足");
    }
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "case_id", cid);
    cJSON_AddNumberToObject(resp, "total", total);
    cJSON_AddBoolToObject(resp, "complete", complete ? 1 : 0);
    cJSON_AddItemToObject(resp, "by_kind", byKind);
    cJSON_AddItemToObject(resp, "by_capture_type", byType);
    cJSON_AddItemToObject(resp, "checklist", cl);
    cJSON_AddItemToObject(resp, "suggestions", sugg);
    {
        cJSON* tpl = cJSON_CreateObject();
        cJSON_AddStringToObject(tpl, "id", tplId);
        cJSON_AddStringToObject(tpl, "name", tplName);
        cJSON_AddNumberToObject(tpl, "version", tplVer);
        cJSON_AddItemToObject(resp, "template", tpl);
    }
    out = cJSON_PrintUnformatted(resp);
    cJSON_Delete(resp);
    if (http_status) *http_status = 200;
    free(cid);
    return out ? out : CapErrJson("E_INTERNAL", "序列化失败");
}
