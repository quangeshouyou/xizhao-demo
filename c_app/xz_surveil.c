/* xz_surveil.c - 犀照「监控视频智能关联案件分析」公共后端模块（双端同源）
 *
 * 桌面端（Windows / XizhaoC.exe）与鸿蒙电脑版（libxizhao.so，OHOS）编译同一份源码。
 * 动作由 data_cmds.inc 的 XzDataAction 末尾分发到 XzSurveilAction（未命中返回 NULL）：
 *   surveil.capabilities     查询本机分析能力（Python/cv2 探测、协同桌面、视觉服务是否配置）
 *   surveil.list             案件/全部监控视频与分析列表
 *   surveil.get              单条分析详情（元信息/摘要/关键帧/事件/片段/车牌/关联/证据）
 *   surveil.import           导入视频（本地路径 / 入库文件 ingested_id）
 *   surveil.upload.begin|chunk|end  分块上传视频（前端文件选择，双端可用）
 *   surveil.analyze          启动分析（异步任务：元信息/抽帧 → 逐帧视觉AI → 聚合 → 关联案件）
 *   surveil.case_context     案件可关联实体（人员/证据/现场标注/案件摘要）
 *   surveil.event.update     编辑事件描述/时间/地点/标签/风险/确认状态
 *   surveil.event.delete     删除事件
 *   surveil.link.add|update|delete  关联/确认/取消关联/删除关联
 *   surveil.evidence.attach  关联已有证据
 *   surveil.anchor.confirm   人工确认后创建监控帧/空间标注锚点（不自动编造位置）
 *   surveil.export           导出报告（json/md/html）
 *   surveil.delete           删除分析及其派生数据
 *   surveil.video.delete     删除视频及其全部分析
 *   surveil.frame            读取单帧图像（data URL，供时间轴/大图展示）
 *   surveil.suggestions      主动建议（线索/跨视频关联/缺失时段/待办）
 *   surveil.cross            多路视频轨迹合并与时空碰撞
 *   surveil.config           保存协同桌面地址
 *
 * 鸿蒙端无本地 Python：分析任务自动把视频分块转发到协同桌面端（默认取设置 surveil_peer/photo3d_peer），
 * 由桌面端执行抽帧+视觉AI+聚合后拉回结果，在本机落库并执行同一套案件关联逻辑（不降级、结果持久化）。
 * 所有 AI 能力均真实调用已配置的视觉/文本模型（VisionAnalyze / AiJsonSimple），失败时诚实记录错误，
 * 绝不伪造分析结果。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <time.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include "vision_ai.h"
#include "httpjson.h"
#include "agent_api.h"
#ifdef XIZHAO_OHOS
#include <pthread.h>
#include <unistd.h>
#include "xz_video.h" /* 鸿蒙本机视频解析/抽帧（OHOS AVCodec/AVSource/ImagePacker） */
#endif

#ifndef CREATE_NO_WINDOW
#define CREATE_NO_WINDOW 0x08000000
#endif
#ifndef STARTF_USESTDHANDLES
#define STARTF_USESTDHANDLES 0x00000100
#endif

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static void SvCopy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}
static void SvClip(char* dst, size_t cap, const char* src, size_t maxBytes) {
    size_t slen, n;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    slen = strlen(src);
    n = slen < maxBytes ? slen : maxBytes;
    if (n >= cap) n = cap - 1;
    if (n < slen) {
        while (n > 0 && ((unsigned char)src[n] & 0xC0) == 0x80) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = 0;
    if (n < slen && n + 4 < cap) {
        dst[n++] = (char)0xE2; dst[n++] = (char)0x80; dst[n++] = (char)0xA6; dst[n] = 0;
    }
}
/* 压平换行/制表符并截断（用于单行 detail/todo 标题） */
static void SvSquash(char* dst, size_t cap, const char* src, size_t maxBytes) {
    char tmp[2048];
    size_t i, j = 0;
    if (!dst || cap == 0) return;
    dst[0] = 0;
    if (!src) return;
    SvClip(tmp, sizeof(tmp), src, maxBytes < sizeof(tmp) - 4 ? maxBytes : sizeof(tmp) - 4);
    for (i = 0; tmp[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)tmp[i];
        if (c == '\r' || c == '\n' || c == '\t') dst[j++] = ' ';
        else if (c < 0x20) continue;
        else dst[j++] = (char)c;
    }
    dst[j] = 0;
}
static const char* SvTxt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static cJSON* SvItem(cJSON* o, const char* k) {
    if (!o || !k) return NULL;
    return cJSON_GetObjectItemCaseSensitive(o, k);
}
/* 设置对象字段：存在则替换，不存在则新增（cJSON 自带 Replace 在键不存在时会失败并泄漏） */
static void SvJsonSet(cJSON* o, const char* k, cJSON* v) {
    if (!o || !k || !v) { if (v) cJSON_Delete(v); return; }
    if (SvItem(o, k)) {
        if (!cJSON_ReplaceItemInObjectCaseSensitive(o, k, v)) cJSON_Delete(v);
    } else {
        cJSON_AddItemToObject(o, k, v);
    }
}
static const char* SvJStr(cJSON* o, const char* k) {
    cJSON* it = SvItem(o, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}
static const char* SvJStr3(cJSON* o, const char* k1, const char* k2, const char* k3) {
    const char* v = SvJStr(o, k1);
    if (v && v[0]) return v;
    if (k2) { v = SvJStr(o, k2); if (v && v[0]) return v; }
    if (k3) { v = SvJStr(o, k3); if (v && v[0]) return v; }
    return "";
}
static double SvJNum(cJSON* o, const char* k, double def) {
    cJSON* it = SvItem(o, k);
    if (!it) return def;
    if (cJSON_IsNumber(it)) return cJSON_GetNumberValue(it);
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) return atof(it->valuestring);
    return def;
}
static int SvJBool(cJSON* o, const char* k, int def) {
    cJSON* it = SvItem(o, k);
    if (!it) return def;
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsNumber(it)) return cJSON_GetNumberValue(it) != 0.0 ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring) {
        const char* s = it->valuestring;
        if (!_stricmp(s, "false") || !strcmp(s, "0") || !_stricmp(s, "no")) return 0;
        if (!_stricmp(s, "true") || !strcmp(s, "1") || !_stricmp(s, "yes")) return 1;
    }
    return def;
}
/* 字符串/数字/数组 → 文本（数组按逗号拼接） */
static void SvJText(cJSON* o, const char* k, char* out, int cap) {
    cJSON* it = SvItem(o, k);
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!it) return;
    if (cJSON_IsString(it)) { SvCopy(out, (size_t)cap, it->valuestring); return; }
    if (cJSON_IsNumber(it)) { _snprintf(out, (size_t)cap, "%g", cJSON_GetNumberValue(it)); out[cap - 1] = 0; return; }
    if (cJSON_IsBool(it)) { SvCopy(out, (size_t)cap, cJSON_IsTrue(it) ? "true" : "false"); return; }
    if (cJSON_IsArray(it)) {
        int n = cJSON_GetArraySize(it), i;
        size_t used = 0;
        for (i = 0; i < n && used + 4 < (size_t)cap; i++) {
            cJSON* e = cJSON_GetArrayItem(it, i);
            const char* s = cJSON_IsString(e) && e->valuestring ? e->valuestring : "";
            int w;
            if (used > 0) { out[used++] = ','; out[used] = 0; }
            w = _snprintf(out + used, (size_t)cap - used, "%s", s);
            if (w < 0) { out[(size_t)cap - 1] = 0; break; }
            used += (size_t)w;
        }
        out[cap - 1] = 0;
        return;
    }
    if (cJSON_IsObject(it)) {
        char* js = cJSON_PrintUnformatted(it);
        if (js) { SvCopy(out, (size_t)cap, js); free(js); }
        return;
    }
}
static char* SvPrint(cJSON* root) {
    char* s;
    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
}
static char* SvFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return SvPrint(o);
}
static char* SvFailCode(const char* code, const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return SvPrint(o);
}
static char* SvOkMsg(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddStringToObject(o, "message", msg ? msg : "");
    return SvPrint(o);
}
static double SvClampD(double v, double lo, double hi) {
    if (v != v) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static void SvFormatSec(double sec, char* out, int cap) {
    int s = (int)(sec + 0.0005);
    if (s < 0) s = 0;
    _snprintf(out, (size_t)cap, "%02d:%02d", s / 60, s % 60);
    out[cap - 1] = 0;
}
static int SvIsIsoTime(const char* s) {
    /* 简单判断是否形如 YYYY-MM-DD HH:MM(:SS) 或 YYYY-MM-DDTHH:MM */
    int i;
    if (!s || strlen(s) < 16) return 0;
    for (i = 0; i < 10; i++) {
        if (i == 4 || i == 7) { if (s[i] != '-' && s[i] != '/' && s[i] != '.') return 0; }
        else if (!isdigit((unsigned char)s[i])) return 0;
    }
    if (s[10] != ' ' && s[10] != 'T') return 0;
    if (!isdigit((unsigned char)s[11]) || !isdigit((unsigned char)s[12])) return 0;
    if (s[13] != ':') return 0;
    if (!isdigit((unsigned char)s[14]) || !isdigit((unsigned char)s[15])) return 0;
    return 1;
}
/* 解析 "YYYY-MM-DD HH:MM:SS" 为 time_t（本地时间），失败返回 0 */
static time_t SvParseTime(const char* s) {
    int Y = 0, M = 0, D = 0, h = 0, m = 0, sec = 0;
    struct tm tmv;
    time_t t;
    if (!s || strlen(s) < 16) return 0;
    if (sscanf(s, "%d-%d-%d%*c%d:%d:%d", &Y, &M, &D, &h, &m, &sec) < 5) return 0;
    if (Y < 1970 || M < 1 || M > 12 || D < 1 || D > 31) return 0;
    memset(&tmv, 0, sizeof(tmv));
    tmv.tm_year = Y - 1900; tmv.tm_mon = M - 1; tmv.tm_mday = D;
    tmv.tm_hour = h; tmv.tm_min = m; tmv.tm_sec = sec;
    tmv.tm_isdst = -1;
    t = mktime(&tmv);
    return (t == (time_t)-1) ? 0 : t;
}

/* ---------------- Base64 ---------------- */
static char* SvB64Encode(const unsigned char* d, int n) {
    static const char* tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen, i = 0, j = 0;
    char* o;
    if (!d || n <= 0) return _strdup("");
    olen = ((n + 2) / 3) * 4;
    o = (char*)malloc((size_t)olen + 1);
    if (!o) return NULL;
    while (i + 2 < n) {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o[j++] = tab[(v >> 18) & 63]; o[j++] = tab[(v >> 12) & 63];
        o[j++] = tab[(v >> 6) & 63]; o[j++] = tab[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = ((unsigned)d[i] << 16);
        if (i + 1 < n) v |= ((unsigned)d[i + 1] << 8);
        o[j++] = tab[(v >> 18) & 63]; o[j++] = tab[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? tab[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}
static int SvB64Val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}
/* 解码 base64 到 malloc 缓冲；*outn 返回字节数，失败返回 NULL */
static unsigned char* SvB64Decode(const char* s, int slen, int* outn) {
    int n = 0, i, j = 0;
    unsigned char* out;
    int vals[4], vc = 0;
    if (outn) *outn = 0;
    if (!s) return NULL;
    if (slen < 0) slen = (int)strlen(s);
    out = (unsigned char*)malloc((size_t)(slen / 4 * 3 + 8));
    if (!out) return NULL;
    for (i = 0; i < slen; i++) {
        int c = (unsigned char)s[i];
        int v;
        if (c == '=' ) break;
        v = SvB64Val(c);
        if (v < 0) continue;
        vals[vc++] = v;
        if (vc == 4) {
            unsigned x = ((unsigned)vals[0] << 18) | ((unsigned)vals[1] << 12) | ((unsigned)vals[2] << 6) | (unsigned)vals[3];
            out[n++] = (unsigned char)((x >> 16) & 0xFF);
            out[n++] = (unsigned char)((x >> 8) & 0xFF);
            out[n++] = (unsigned char)(x & 0xFF);
            vc = 0;
        }
    }
    if (vc == 2) {
        out[n++] = (unsigned char)((vals[0] << 2) | (vals[1] >> 4));
    } else if (vc == 3) {
        out[n++] = (unsigned char)((vals[0] << 2) | (vals[1] >> 4));
        out[n++] = (unsigned char)(((vals[1] & 15) << 4) | (vals[2] >> 2));
    }
    (void)j;
    if (outn) *outn = n;
    return out;
}

/* ---------------- 路径与文件（宽字符 + 兼容层） ---------------- */
static int SvExistsW(const wchar_t* p) {
    DWORD a;
    if (!p || !p[0]) return 0;
    a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static int SvIsDirW(const wchar_t* p) {
    DWORD a;
    if (!p || !p[0]) return 0;
    a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
static void SvMkDirsW(const wchar_t* path) {
    wchar_t tmp[MAX_PATH * 2];
    size_t i, n;
    if (!path) return;
    n = wcslen(path);
    if (n >= MAX_PATH * 2) n = MAX_PATH * 2 - 1;
    wcsncpy(tmp, path, n);
    tmp[n] = 0;
    for (i = 1; i < n; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            wchar_t save = tmp[i];
            tmp[i] = 0;
            CreateDirectoryW(tmp, NULL);
            tmp[i] = save;
        }
    }
    CreateDirectoryW(tmp, NULL);
}
/* 清空目录内普通文件并删除目录（用于清理分析/视频临时目录） */
static void SvClearDirW(const wchar_t* dir) {
    wchar_t pat[MAX_PATH * 2];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (!dir || !dir[0]) return;
    _snwprintf(pat, MAX_PATH * 2, L"%s\\*", dir);
    pat[MAX_PATH * 2 - 1] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
                wchar_t fp[MAX_PATH * 2];
                _snwprintf(fp, MAX_PATH * 2, L"%s\\%s", dir, fd.cFileName);
                fp[MAX_PATH * 2 - 1] = 0;
                DeleteFileW(fp);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}
static void SvDataPathW(const char* relUtf8, wchar_t* out, int cap) {
    wchar_t relw[MAX_PATH * 2];
    char buf[2048];
    size_t i;
    if (out && cap > 0) out[0] = 0;
    if (!relUtf8 || !relUtf8[0] || cap <= 0) return;
    SvCopy(buf, sizeof(buf), relUtf8);
    for (i = 0; buf[i]; i++) if (buf[i] == '/') buf[i] = '\\';
    MultiByteToWideChar(CP_UTF8, 0, buf, -1, relw, MAX_PATH * 2);
    _snwprintf(out, (size_t)cap, L"%s\\%s", g_dataDir, relw);
    out[cap - 1] = 0;
}
static int SvPathUnderDirW(const wchar_t* base, const wchar_t* full) {
    wchar_t bf[MAX_PATH * 2], ff[MAX_PATH * 2];
    size_t bl;
    if (!base || !full) return 0;
    if (!GetFullPathNameW(base, MAX_PATH * 2, bf, NULL)) return 0;
    if (!GetFullPathNameW(full, MAX_PATH * 2, ff, NULL)) return 0;
    bl = wcslen(bf);
    while (bl > 0 && (bf[bl - 1] == L'\\' || bf[bl - 1] == L'/')) bf[--bl] = 0;
    if (_wcsnicmp(bf, ff, bl) != 0) return 0;
    return ff[bl] == 0 || ff[bl] == L'\\' || ff[bl] == L'/';
}
static unsigned char* SvReadAllW(const wchar_t* path, int* lenOut) {
    FILE* f;
    long sz;
    unsigned char* buf;
    size_t rd;
    if (lenOut) *lenOut = 0;
    if (!path) return NULL;
    f = _wfopen(path, L"rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 0 || sz > 64 * 1024 * 1024) { fclose(f); return NULL; }
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return NULL; }
    rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[rd] = 0;
    if (lenOut) *lenOut = (int)rd;
    return buf;
}
static int SvWriteAllW(const wchar_t* path, const void* data, int len) {
    FILE* f;
    size_t wr;
    if (!path) return 0;
    f = _wfopen(path, L"wb");
    if (!f) return 0;
    wr = len > 0 ? fwrite(data, 1, (size_t)len, f) : 0;
    fclose(f);
    return wr == (size_t)len;
}
static long long SvFileSizeW(const wchar_t* path) {
    FILE* f;
    long sz;
    if (!path) return -1;
    f = _wfopen(path, L"rb");
    if (!f) return -1;
    fseek(f, 0, SEEK_END);
    sz = ftell(f);
    fclose(f);
    return (long long)sz;
}
static void SvExeDirW(wchar_t* out, int cap) {
    wchar_t exe[MAX_PATH] = { 0 };
    wchar_t* s;
    if (!out || cap <= 0) return;
    out[0] = 0;
    GetModuleFileNameW(NULL, exe, MAX_PATH);
    s = wcsrchr(exe, L'\\');
    if (s) *s = 0;
    wcsncpy(out, exe, (size_t)cap - 1);
    out[cap - 1] = 0;
}

/* ================================================================== */
/* 建表（幂等，动作入口调用）                                           */
/* ================================================================== */
static void SvEnsureTables(void) {
    const char* sql =
        "CREATE TABLE IF NOT EXISTS surveil_videos("
        "id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, ingested_id TEXT, name TEXT, file_path TEXT,"
        "mime TEXT, size_bytes INTEGER DEFAULT 0, sha256 TEXT, duration REAL DEFAULT 0, fps REAL DEFAULT 0,"
        "width INTEGER DEFAULT 0, height INTEGER DEFAULT 0, codec TEXT, frame_count INTEGER DEFAULT 0,"
        "status TEXT DEFAULT 'imported', error TEXT, created_at TEXT, updated_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_videos_case ON surveil_videos(case_id);"
        "CREATE TABLE IF NOT EXISTS surveil_analyses("
        "id TEXT PRIMARY KEY, case_id TEXT, video_id TEXT, status TEXT, stage TEXT, progress REAL DEFAULT 0,"
        "video_name TEXT, file_path TEXT, mime TEXT, sha256 TEXT, size_bytes INTEGER DEFAULT 0,"
        "duration REAL DEFAULT 0, fps REAL DEFAULT 0, width INTEGER DEFAULT 0, height INTEGER DEFAULT 0,"
        "codec TEXT, frame_count INTEGER DEFAULT 0, summary TEXT, risk_score REAL DEFAULT 0, risk_level TEXT,"
        "keywords TEXT, scene_type TEXT, people_max INTEGER DEFAULT 0, vehicles_count INTEGER DEFAULT 0,"
        "plates_count INTEGER DEFAULT 0, evidence_id TEXT, engine TEXT, error TEXT, raw_ai TEXT, extra_json TEXT,"
        "run_count INTEGER DEFAULT 1, created_at TEXT, updated_at TEXT, finished_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_an_case ON surveil_analyses(case_id);"
        "CREATE INDEX IF NOT EXISTS ix_sv_an_video ON surveil_analyses(video_id);"
        "CREATE TABLE IF NOT EXISTS surveil_frames("
        "id TEXT PRIMARY KEY, analysis_id TEXT, case_id TEXT, idx INTEGER DEFAULT 0, sec REAL DEFAULT 0,"
        "file_path TEXT, rel_path TEXT, reason TEXT, width INTEGER DEFAULT 0, height INTEGER DEFAULT 0,"
        "ai_json TEXT, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_frames_an ON surveil_frames(analysis_id);"
        "CREATE TABLE IF NOT EXISTS surveil_segments("
        "id TEXT PRIMARY KEY, analysis_id TEXT, case_id TEXT, start_sec REAL DEFAULT 0, end_sec REAL DEFAULT 0,"
        "label TEXT, summary TEXT, kind TEXT, risk TEXT, frame_idx INTEGER DEFAULT 0, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_seg_an ON surveil_segments(analysis_id);"
        "CREATE TABLE IF NOT EXISTS surveil_events("
        "id TEXT PRIMARY KEY, analysis_id TEXT, case_id TEXT, start_sec REAL DEFAULT 0, end_sec REAL DEFAULT 0,"
        "occurred_at TEXT, location TEXT, persons_json TEXT DEFAULT '[]', vehicles_json TEXT DEFAULT '[]',"
        "objects_json TEXT DEFAULT '[]', actions TEXT, anomaly TEXT, visible_text TEXT, description TEXT,"
        "risk_level TEXT, confidence REAL DEFAULT 0, tags TEXT, linked_json TEXT, source_frame INTEGER DEFAULT 0,"
        "status TEXT DEFAULT 'confirmed', edited INTEGER DEFAULT 0, created_at TEXT, updated_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_ev_an ON surveil_events(analysis_id);"
        "CREATE TABLE IF NOT EXISTS surveil_plates("
        "id TEXT PRIMARY KEY, analysis_id TEXT, case_id TEXT, plate_no TEXT, vehicle_type TEXT, color TEXT,"
        "start_sec REAL DEFAULT 0, end_sec REAL DEFAULT 0, frame_idx INTEGER DEFAULT 0, confidence REAL DEFAULT 0, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_plates_an ON surveil_plates(analysis_id);"
        "CREATE TABLE IF NOT EXISTS surveil_links("
        "id TEXT PRIMARY KEY, analysis_id TEXT, case_id TEXT, event_id TEXT, video_id TEXT, entity_type TEXT,"
        "entity_id TEXT, entity_name TEXT, relation TEXT, confidence REAL DEFAULT 0, basis TEXT, source TEXT,"
        "status TEXT DEFAULT 'pending', created_at TEXT, updated_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_sv_links_an ON surveil_links(analysis_id);"
        "CREATE INDEX IF NOT EXISTS ix_sv_links_case ON surveil_links(case_id);";
    /* 多语句建表必须用 sqlite3_exec 一次性执行（prepare_v2 只编译第一条语句） */
    DbLock();
    if (g_db) {
        S.exec(g_db, sql, NULL, NULL, NULL);
        S.exec(g_db, "CREATE TABLE IF NOT EXISTS agent_todos(id TEXT PRIMARY KEY, case_id TEXT, run_id TEXT, agent TEXT,"
                     "title TEXT, status TEXT, priority INTEGER DEFAULT 2, created_at TEXT, updated_at TEXT, meta_json TEXT)", NULL, NULL, NULL);
        S.exec(g_db, "CREATE TABLE IF NOT EXISTS surveil_ai_cache(frame_sha256 TEXT, mode TEXT, model TEXT,"
                     "ai_json TEXT, cached_at TEXT, PRIMARY KEY(frame_sha256,mode,model))", NULL, NULL, NULL);
        /* 增量列（已存在时忽略错误） */
        S.exec(g_db, "ALTER TABLE surveil_frames ADD COLUMN sha256 TEXT DEFAULT ''", NULL, NULL, NULL);
        S.exec(g_db, "ALTER TABLE surveil_frames ADD COLUMN info_json TEXT DEFAULT ''", NULL, NULL, NULL);
        S.exec(g_db, "ALTER TABLE surveil_events ADD COLUMN review INTEGER DEFAULT 0", NULL, NULL, NULL);
        S.exec(g_db, "ALTER TABLE surveil_events ADD COLUMN evidence_frames TEXT DEFAULT '[]'", NULL, NULL, NULL);
    }
    DbUnlock();
}

/* ================================================================== */
/* JSON 提取（兼容模型在 JSON 前后输出推理文字）                          */
/* ================================================================== */
static cJSON* SvExtractJsonObj(const char* text) {
    cJSON* best = NULL;
    const char* p;
    size_t n;
    int tries = 0;
    if (!text) return NULL;
    n = strlen(text);
    p = text;
    while (*p && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == '`')) p++;
    if (*p == '{') {
        cJSON* tr = cJSON_Parse(p);
        if (tr) { if (!cJSON_IsObject(tr)) cJSON_Delete(tr); else return tr; }
    }
    /* 扫描所有 '{' 起始位置，保留最后一个可解析成功的 JSON 对象（应对推理文字 + 末尾 JSON） */
    for (p = text; *p && tries < 400; p++) {
        if (*p == '{') {
            cJSON* tr;
            tries++;
            tr = cJSON_Parse(p);
            if (tr) {
                if (cJSON_IsObject(tr)) {
                    if (best) cJSON_Delete(best);
                    best = tr;
                } else {
                    cJSON_Delete(tr);
                }
            }
        }
    }
    (void)n;
    return best;
}

/* ================================================================== */
/* 案件时间线 / 保管链（与 data_cmds.inc 同算法，保证可校验）             */
/* ================================================================== */
static void SvCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail) {
    char at[32];
    char* prev;
    char canon[2048], h[65];
    const char* ps[7];
    char detailClip[1600];
    if (!case_id || !case_id[0] || !g_db) return;
    SvClip(detailClip, sizeof(detailClip), detail ? detail : "", 1500);
    NowStr(at, sizeof(at));
    prev = DbScalar2("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", case_id, NULL);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id, kind ? kind : "", detailClip, at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    ps[0] = case_id; ps[1] = (actor && actor[0]) ? actor : "admin";
    ps[2] = kind ? kind : ""; ps[3] = detailClip; ps[4] = at; ps[5] = prev; ps[6] = h;
    DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
}
static void SvCustodyAdd(const char* evid, const char* action, const char* from, const char* to) {
    char at[32];
    char* prev;
    char canon[512], h[65];
    char id[64];
    const char* ps[8];
    if (!evid || !evid[0] || !g_db) return;
    NowStr(at, sizeof(at));
    prev = DbScalar2("SELECT hash FROM evidence_custody WHERE evidence_id=? ORDER BY rowid DESC LIMIT 1", evid, NULL);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s|%s", prev, evid, action ? action : "", from ? from : "", to ? to : "", at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    NewId("cust", id, sizeof(id));
    ps[0] = id; ps[1] = evid; ps[2] = action ? action : ""; ps[3] = from ? from : "";
    ps[4] = to ? to : ""; ps[5] = at; ps[6] = prev; ps[7] = h;
    DbRun("INSERT INTO evidence_custody(id,evidence_id,action,from_party,to_party,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?,?)", ps, 8);
    free(prev);
}

/* ================================================================== */
/* 视频文件探测（Python/cv2；仅桌面端可用）                              */
/* ================================================================== */
typedef struct SvMeta {
    char name[256];
    char sha256[65];
    long long size_bytes;
    double duration, fps;
    int width, height, frame_count;
    char codec[32];
    char container_created_at[32];
    char container_brand[32];
} SvMeta;

static void SvParseMetaJson(cJSON* meta, SvMeta* m) {
    if (!meta || !m) return;
    memset(m, 0, sizeof(*m));
    SvCopy(m->name, sizeof(m->name), SvJStr(meta, "name"));
    SvCopy(m->sha256, sizeof(m->sha256), SvJStr(meta, "sha256"));
    SvCopy(m->codec, sizeof(m->codec), SvJStr(meta, "codec"));
    m->size_bytes = (long long)SvJNum(meta, "size_bytes", 0);
    m->duration = SvJNum(meta, "duration", 0);
    m->fps = SvJNum(meta, "fps", 0);
    m->width = (int)SvJNum(meta, "width", 0);
    m->height = (int)SvJNum(meta, "height", 0);
    m->frame_count = (int)SvJNum(meta, "frame_count", 0);
    SvCopy(m->container_created_at, sizeof(m->container_created_at), SvJStr(meta, "container_created_at"));
    SvCopy(m->container_brand, sizeof(m->container_brand), SvJStr(meta, "container_brand"));
}

/* ================================================================== */
/* 时间轴 / OSD / 车牌模糊 / 缓存 / 护栏 / 并发与取消 等通用辅助       */
/* ================================================================== */
static void SvFormatEpoch(time_t t, char* out, int cap) {
    struct tm tmv;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (t <= 0) return;
    localtime_s(&tmv, &t);
    strftime(out, (size_t)cap, "%Y-%m-%d %H:%M:%S", &tmv);
}
/* 从 OCR 文本中提取 OSD 时间戳，支持 YYYY-MM-DD / YYYY/MM/DD / YYYY.MM.DD + HH:MM(:SS) */
static int SvOsdExtract(const char* text, char* isoOut, int cap) {
    int i, n;
    if (!text || !isoOut || cap < 21) return 0;
    isoOut[0] = 0;
    n = (int)strlen(text);
    for (i = 0; i + 16 < n; i++) {
        int k = i, Y, M, D, h, mi, se = 0;
        char sep;
        if (!(isdigit((unsigned char)text[k]) && isdigit((unsigned char)text[k+1]) &&
              isdigit((unsigned char)text[k+2]) && isdigit((unsigned char)text[k+3]))) continue;
        Y = (text[k]-'0')*1000 + (text[k+1]-'0')*100 + (text[k+2]-'0')*10 + (text[k+3]-'0');
        if (Y < 1970 || Y > 2100) continue;
        k += 4;
        sep = text[k];
        if (sep != '-' && sep != '/' && sep != '.') continue;
        k++;
        if (!(isdigit((unsigned char)text[k]) && isdigit((unsigned char)text[k+1]))) continue;
        M = (text[k]-'0')*10 + (text[k+1]-'0'); k += 2;
        if (text[k] != sep) continue;
        k++;
        if (!(isdigit((unsigned char)text[k]) && isdigit((unsigned char)text[k+1]))) continue;
        D = (text[k]-'0')*10 + (text[k+1]-'0'); k += 2;
        if (M < 1 || M > 12 || D < 1 || D > 31) continue;
        while (k < n && (text[k] == ' ' || text[k] == 'T')) k++;
        if (!(k + 4 < n && isdigit((unsigned char)text[k]) && isdigit((unsigned char)text[k+1]) &&
              text[k+2] == ':' && isdigit((unsigned char)text[k+3]) && isdigit((unsigned char)text[k+4]))) continue;
        h = (text[k]-'0')*10 + (text[k+1]-'0'); k += 3;
        mi = (text[k]-'0')*10 + (text[k+1]-'0'); k += 2;
        if (h > 23 || mi > 59) continue;
        if (k + 2 < n && text[k] == ':' && isdigit((unsigned char)text[k+1]) && isdigit((unsigned char)text[k+2])) {
            se = (text[k+1]-'0')*10 + (text[k+2]-'0');
            if (se > 59) se = 0;
        }
        _snprintf(isoOut, (size_t)cap, "%04d-%02d-%02d %02d:%02d:%02d", Y, M, D, h, mi, se);
        isoOut[cap - 1] = 0;
        return 1;
    }
    return 0;
}
static void SvAbsFromTimeline(cJSON* tl, double sec, char* out, int cap) {
    double ep;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!tl) return;
    ep = SvJNum(tl, "osd_start_epoch", 0);
    if (ep > 1000000000.0) SvFormatEpoch((time_t)(ep + sec + 0.5), out, cap);
}
/* 车牌归一化：保留中文与字母数字，去掉分隔符与空白，字母转大写 */
static void SvNormPlate(const char* in, char* out, int cap) {
    int i, j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in) return;
    for (i = 0; in[i] && j + 1 < cap; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c >= 0x80) out[j++] = (char)c;
        else if (c >= 'a' && c <= 'z') out[j++] = (char)(c - 32);
        else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) out[j++] = (char)c;
    }
    out[j] = 0;
}
/* OCR 易混字符映射（仅用于模糊比对，需人工复核） */
static void SvConfusePlate(const char* in, char* out, int cap) {
    int i, j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    for (i = 0; in[i] && j + 1 < cap; i++) {
        char c = in[i];
        if (c == 'O') c = '0';
        else if (c == 'I') c = '1';
        else if (c == 'L') c = '1';
        else if (c == 'B') c = '8';
        else if (c == 'S') c = '5';
        else if (c == 'Z') c = '2';
        else if (c == 'Q') c = '0';
        out[j++] = c;
    }
    out[j] = 0;
}
static int SvLevenshtein(const char* a, const char* b) {
    int la = (int)strlen(a), lb = (int)strlen(b), i, j;
    int dp[64];
    if (la > 62 || lb > 62) return 99;
    for (j = 0; j <= lb; j++) dp[j] = j;
    for (i = 1; i <= la; i++) {
        int prev = dp[0];
        dp[0] = i;
        for (j = 1; j <= lb; j++) {
            int tmp = dp[j];
            int cost = (a[i-1] == b[j-1]) ? 0 : 1;
            int v = prev + cost;
            if (dp[j] + 1 < v) v = dp[j] + 1;
            if (dp[j-1] + 1 < v) v = dp[j-1] + 1;
            dp[j] = v;
            prev = tmp;
        }
    }
    return dp[lb];
}
static int SvPlateFuzzy(const char* a, const char* b) {
    char na[40], nb[40], ma[40], mb[40];
    int la, lb;
    SvNormPlate(a, na, sizeof(na));
    SvNormPlate(b, nb, sizeof(nb));
    la = (int)strlen(na); lb = (int)strlen(nb);
    if (la < 5 || lb < 5) return 0;
    if (!strcmp(na, nb)) return 0; /* 完全相同由精确匹配处理 */
    SvConfusePlate(na, ma, sizeof(ma));
    SvConfusePlate(nb, mb, sizeof(mb));
    if (!strcmp(ma, mb)) return 1;
    if (la - lb <= 1 && lb - la <= 1 && SvLevenshtein(na, nb) <= 1) return 1;
    return 0;
}
/* 视觉模型缓存键（模型名 + 服务地址） */
static void SvVisionModelKey(char* out, int cap) {
    char m[128] = "", b[256] = "";
    if (!AiGetSetting("vision_model", m, sizeof(m)) || !m[0]) {
        if (!AiGetSetting("ds_model", m, sizeof(m))) m[0] = 0;
    }
    if (!AiGetSetting("vision_base", b, sizeof(b)) || !b[0]) AiGetSetting("ds_base", b, sizeof(b));
    if (!m[0]) SvCopy(m, sizeof(m), "default");
    _snprintf(out, (size_t)cap, "%s|%s", m, b);
    out[cap - 1] = 0;
}
static char* SvCacheGet(const char* sha, const char* mode) {
    char mk[300];
    if (!sha || !sha[0]) return NULL;
    SvVisionModelKey(mk, sizeof(mk));
    return DbScalar("SELECT ai_json FROM surveil_ai_cache WHERE frame_sha256=? AND mode=? AND model=?",
                    (const char*[]){ sha, mode ? mode : "surveil", mk }, 3);
}
static void SvCachePut(const char* sha, const char* mode, const char* val) {
    char mk[300], now[32];
    const char* ps[5];
    if (!sha || !sha[0] || !val || !val[0]) return;
    SvVisionModelKey(mk, sizeof(mk));
    NowStr(now, sizeof(now));
    ps[0] = sha; ps[1] = mode ? mode : "surveil"; ps[2] = mk; ps[3] = val; ps[4] = now;
    DbRun("INSERT OR REPLACE INTO surveil_ai_cache(frame_sha256,mode,model,ai_json,cached_at) VALUES(?,?,?,?,?)", ps, 5);
}
static int SvCancelled(const char* aid) {
    char* s;
    int c = 0;
    if (!aid || !aid[0]) return 0;
    s = DbScalar2("SELECT COALESCE(status,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (s) { if (!strcmp(s, "cancelled")) c = 1; free(s); }
    return c;
}
static void SvFinishCancelled(const char* aid, const char* user) {
    char now[32];
    NowStr(now, sizeof(now));
    DbRun("UPDATE surveil_analyses SET status='cancelled',stage='cancelled',error='用户已取消',updated_at=?,finished_at=? WHERE id=?",
          (const char*[]){ now, now, aid }, 3);
    Audit((user && user[0]) ? user : "admin", "SURVEIL_ANALYSIS_CANCEL", "surveil_analysis", aid, "用户取消");
}
/* 全局分析并发限制（最多 2 个任务并行，避免触发视觉 API 限流） */
static int g_svRunningJobs = 0;
static void SvSlotAcquire(void) {
    for (;;) {
        int got = 0;
        DbLock();
        if (g_svRunningJobs < 2) { g_svRunningJobs++; got = 1; }
        DbUnlock();
        if (got) return;
        Sleep(250);
    }
}
static void SvSlotRelease(void) {
    DbLock();
    if (g_svRunningJobs > 0) g_svRunningJobs--;
    DbUnlock();
}

#ifndef XIZHAO_OHOS
static void SvQuoteW(const wchar_t* in, wchar_t* out, int cap) {
    int j = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (j < cap - 1) out[j++] = L'"';
    while (in && *in && j < cap - 4) {
        if (*in == L'"') { out[j++] = L'\\'; out[j++] = L'"'; }
        else out[j++] = *in;
        in++;
    }
    if (j < cap - 2) { out[j++] = L'"'; }
    out[j] = 0;
}
static int SvFindScriptW(wchar_t* out, int cap) {
    wchar_t exeDir[MAX_PATH] = { 0 };
    wchar_t cand[MAX_PATH * 2];
    char env[1024];
    DWORD n;
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    n = GetEnvironmentVariableA("SURVEIL_SCRIPT", env, sizeof(env));
    if (n > 0 && n < sizeof(env)) {
        char* w = U82W_Alloc(env);
        if (w) {
            if (SvExistsW((wchar_t*)w)) {
                wcsncpy(out, (wchar_t*)w, (size_t)cap - 1);
                out[cap - 1] = 0;
                free(w);
                return 1;
            }
            free(w);
        }
    }
    SvExeDirW(exeDir, MAX_PATH);
    {
        const wchar_t* rels[] = {
            L"scripts\\surveil_extract.py",
            L"..\\scripts\\surveil_extract.py",
            L"..\\c_app\\scripts\\surveil_extract.py",
            L"..\\..\\c_app\\scripts\\surveil_extract.py",
            L"surveil_extract.py"
        };
        int i;
        for (i = 0; i < 5; i++) {
            _snwprintf(cand, MAX_PATH * 2, L"%s\\%s", exeDir, rels[i]);
            cand[MAX_PATH * 2 - 1] = 0;
            if (SvExistsW(cand)) {
                wcsncpy(out, cand, (size_t)cap - 1);
                out[cap - 1] = 0;
                return 1;
            }
        }
    }
    return 0;
}
/* 运行 Python 脚本（隐藏窗口，等待完成，超时终止）；返回脚本输出的 JSON（malloc 字符串，可能为 NULL） */
static char* SvRunScriptW(const wchar_t* pyExe, const wchar_t* script, const wchar_t* extraArgs,
                          const wchar_t* outJsonPath, int timeoutMs, char* err, int ecap) {
    wchar_t cmd[16384];
    wchar_t qpy[2048], qsc[2048];
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    HANDLE hLog;
    wchar_t logPath[MAX_PATH * 2];
    int ok = 0;
    DWORD waitRc = 0;
    if (err && ecap > 0) err[0] = 0;
    SvQuoteW(pyExe, qpy, 2048);
    SvQuoteW(script, qsc, 2048);
    _snwprintf(cmd, 16384, L"%s %s %s", qpy, qsc, extraArgs ? extraArgs : L"");
    cmd[16383] = 0;
    _snwprintf(logPath, MAX_PATH * 2, L"%s.log", outJsonPath);
    logPath[MAX_PATH * 2 - 1] = 0;
    hLog = CreateFileW(logPath, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (hLog != INVALID_HANDLE_VALUE) {
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = NULL;
    }
    if (!CreateProcessW(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        DWORD e = GetLastError();
        if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
        if (err) _snprintf(err, (size_t)ecap, "启动 Python 失败（错误码 %lu）", (unsigned long)e);
        return NULL;
    }
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    waitRc = WaitForSingleObject(pi.hProcess, (DWORD)(timeoutMs > 0 ? timeoutMs : 180000));
    if (waitRc == WAIT_TIMEOUT) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 3000);
        if (err) _snprintf(err, (size_t)ecap, "视频帧提取脚本超时");
    } else {
        DWORD code = 1;
        GetExitCodeProcess(pi.hProcess, &code);
        ok = (code == 0);
    }
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    {
        int len = 0;
        wchar_t* u8;
        char* js;
        if (!SvExistsW(outJsonPath)) {
            if (err && !err[0]) _snprintf(err, (size_t)ecap, "脚本未生成结果文件%s", ok ? "" : "（执行失败）");
            return NULL;
        }
        js = (char*)SvReadAllW(outJsonPath, &len);
        if (!js) { if (err && !err[0]) _snprintf(err, (size_t)ecap, "读取脚本结果失败"); return NULL; }
        /* 兼容本地化编码：确认 UTF-8 由脚本保证 */
        u8 = NULL;
        if (u8) free(u8);
        return js;
    }
}
static int SvContainsCI(const char* s, const char* sub) {
    size_t nl, ns, i;
    if (!s || !sub) return 0;
    nl = strlen(s); ns = strlen(sub);
    if (ns == 0 || ns > nl) return 0;
    for (i = 0; i + ns <= nl; i++) if (_strnicmp(s + i, sub, ns) == 0) return 1;
    return 0;
}
#endif /* !XIZHAO_OHOS (桌面 Python 抽帧辅助函数) */
/* 视频元信息/抽帧：
 *   桌面端 -> 依次尝试可用 Python+OpenCV 解释器执行 scripts/surveil_extract.py；
 *   鸿蒙端 -> 原生 C 调用 OHOS AVSource/AVImageGenerator/ImagePacker 完成同样契约的解析与抽帧（xz_video.c）。
 * 成功返回解析后的 JSON 根对象；失败返回 NULL 并在 err 写明真实原因。 */
static cJSON* SvRunPythonExtract(const char* videoPathUtf8, const wchar_t* outJsonPath, const wchar_t* framesDirW,
                                 int maxFrames, int maxEdge, int probe, char* err, int ecap) {
#ifdef XIZHAO_OHOS
    char* framesU8 = NULL;
    char* js;
    cJSON* root;
    cJSON* okIt;
    (void)outJsonPath;
    if (err && ecap > 0) err[0] = 0;
    if (framesDirW && framesDirW[0]) {
        framesU8 = W2U8_Alloc(framesDirW);
        if (!framesU8) { if (err) _snprintf(err, (size_t)ecap, "帧目录路径编码失败"); return NULL; }
    }
    js = XzVideoExtractJson(videoPathUtf8, framesU8 ? framesU8 : "", maxFrames, maxEdge, 0.22, probe);
    free(framesU8);
    if (!js) { if (err) _snprintf(err, (size_t)ecap, "原生视频解析内存不足"); return NULL; }
    root = cJSON_Parse(js);
    free(js);
    if (!root) { if (err) _snprintf(err, (size_t)ecap, "原生视频解析输出不是合法 JSON"); return NULL; }
    okIt = SvItem(root, "ok");
    if (!okIt || !cJSON_IsTrue(okIt)) {
        const char* code = SvJStr(root, "code");
        const char* emsg = SvJStr(root, "error");
        if (err) {
            if (code[0]) _snprintf(err, (size_t)ecap, "%s [%s]", emsg[0] ? emsg : "视频解析失败", code);
            else _snprintf(err, (size_t)ecap, "%s", emsg[0] ? emsg : "视频解析失败");
        }
        cJSON_Delete(root);
        return NULL;
    }
    return root;
#else
    wchar_t script[MAX_PATH * 2];
    wchar_t exeDir[MAX_PATH] = { 0 };
    wchar_t pys[10][1024];
    int npys = 0, i;
    char lastErr[512] = "";
    char vpathBuf[2048];
    wchar_t qv[MAX_PATH * 2], qo[MAX_PATH * 2], qf[MAX_PATH * 2];
    wchar_t args[8192];
    if (err && ecap > 0) err[0] = 0;
    if (!SvFindScriptW(script, MAX_PATH * 2)) {
        if (err) _snprintf(err, (size_t)ecap, "未找到抽帧脚本 scripts/surveil_extract.py（请确认已随程序部署）");
        return NULL;
    }
    SvExeDirW(exeDir, MAX_PATH);
    {
        char v1[1024], v2[1024];
        wchar_t tmpw[1024];
        if (AiGetSetting("surveil_python", v1, sizeof(v1)) && v1[0]) {
            MultiByteToWideChar(CP_UTF8, 0, v1, -1, tmpw, 1024); pys[npys++][0] = 0;
            wcsncpy(pys[npys - 1], tmpw, 1023); pys[npys - 1][1023] = 0;
        }
        if (AiGetSetting("photo3d_python", v2, sizeof(v2)) && v2[0]) {
            MultiByteToWideChar(CP_UTF8, 0, v2, -1, tmpw, 1024);
            wcsncpy(pys[npys], tmpw, 1023); pys[npys][1023] = 0; npys++;
        }
        _snwprintf(pys[npys], 1024, L"%s\\python\\python.exe", exeDir); npys++;
        _snwprintf(pys[npys], 1024, L"%s\\..\\python\\python.exe", exeDir); npys++;
        _snwprintf(pys[npys], 1024, L"%s\\..\\recon_research\\photo3dgs\\venv\\Scripts\\python.exe", exeDir); npys++;
        _snwprintf(pys[npys], 1024, L"%s\\..\\recon_venv\\Scripts\\python.exe", exeDir); npys++;
        _snwprintf(pys[npys], 1024, L"%s\\..\\..\\recon_research\\photo3dgs\\venv\\Scripts\\python.exe", exeDir); npys++;
        _snwprintf(pys[npys], 1024, L"python"); npys++;
    }
    SvCopy(vpathBuf, sizeof(vpathBuf), videoPathUtf8 ? videoPathUtf8 : "");
    {
        wchar_t vw[MAX_PATH * 2];
        MultiByteToWideChar(CP_UTF8, 0, vpathBuf, -1, vw, MAX_PATH * 2);
        SvQuoteW(vw, qv, MAX_PATH * 2);
    }
    SvQuoteW(outJsonPath, qo, MAX_PATH * 2);
    if (framesDirW && framesDirW[0]) SvQuoteW(framesDirW, qf, MAX_PATH * 2); else qf[0] = 0;
    if (probe) {
        _snwprintf(args, 8192, L"--video %s --out %s --probe", qv, qo);
    } else {
        _snwprintf(args, 8192, L"--video %s --out %s --frames-dir %s --max-frames %d --max-edge %d",
                   qv, qo, qf, maxFrames, maxEdge > 0 ? maxEdge : 1024);
    }
    args[8191] = 0;
    for (i = 0; i < npys; i++) {
        char* js;
        cJSON* root;
        char runErr[512] = "";
        int isDefaultPy = (wcslen(pys[i]) == 6 && _wcsicmp(pys[i], L"python") == 0);
        if (!isDefaultPy && !SvExistsW(pys[i])) continue;
        if (outJsonPath && outJsonPath[0]) DeleteFileW(outJsonPath);
        js = SvRunScriptW(pys[i], script, args, outJsonPath, probe ? 60000 : 240000, runErr, sizeof(runErr));
        if (!js) {
            SvCopy(lastErr, sizeof(lastErr), runErr[0] ? runErr : "脚本执行失败");
            continue;
        }
        root = cJSON_Parse(js);
        free(js);
        if (!root) { SvCopy(lastErr, sizeof(lastErr), "脚本输出不是合法 JSON"); continue; }
        if (SvJBool(root, "ok", 0)) return root;
        {
            const char* code = SvJStr(root, "code");
            const char* emsg = SvJStr(root, "error");
            _snprintf(lastErr, sizeof(lastErr), "%s", emsg[0] ? emsg : "视频解析失败");
            lastErr[sizeof(lastErr) - 1] = 0;
            cJSON_Delete(root);
            if (!strcmp(code, "NO_CV2") || !strcmp(code, "OPEN_FAIL")) {
                /* 该解释器缺 cv2 或无法解码，尝试下一个 */
                if (!strcmp(code, "OPEN_FAIL")) {
                    /* 无法解码与解释器无关，但仍有可能是该解释器缺少解码器，继续尝试下一个 */
                }
                continue;
            }
            if (!strcmp(code, "NO_FILE") || !strcmp(code, "BAD_ARGS")) break;
        }
    }
    if (err) _snprintf(err, (size_t)ecap, "%s", lastErr[0] ? lastErr : "未找到可用的 Python+OpenCV 环境（已尝试内置/协同/系统 python）");
    return NULL;
#endif /* XIZHAO_OHOS */
}

/* ================================================================== */
/* 协同桌面调用（鸿蒙端无 Python 时转发分析；桌面端亦可作为回退）          */
/* ================================================================== */
static void SvDefaultPeer(char* out, int cap) {
    char v[256] = "";
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (AiGetSetting("surveil_peer", v, sizeof(v)) && v[0]) { SvCopy(out, (size_t)cap, v); return; }
    v[0] = 0;
    if (AiGetSetting("photo3d_peer", v, sizeof(v)) && v[0]) { SvCopy(out, (size_t)cap, v); return; }
    SvCopy(out, (size_t)cap, "http://192.168.200.18:8766");
}
/* 去掉末尾斜杠 */
static void SvTrimPeer(char* peer) {
    size_t n;
    if (!peer) return;
    n = strlen(peer);
    while (n > 0 && (peer[n - 1] == '/' || peer[n - 1] == ' ')) peer[--n] = 0;
}
static char* SvPeerCall(const char* peer, const char* token, const char* act, const char* argsJson,
                         int maxBytes, int* httpStatus, char* err, int ecap) {
    char url[512], hdr[512], herr[256];
    char* body;
    size_t bl;
    char* out;
    int cap = (maxBytes > 0) ? maxBytes : (16 * 1024 * 1024);
    int st;
    if (err && ecap > 0) err[0] = 0;
    if (httpStatus) *httpStatus = 0;
    if (!peer || !peer[0]) { if (err) _snprintf(err, (size_t)ecap, "缺少协同桌面地址"); return NULL; }
    _snprintf(url, sizeof(url), "%s/data/action", peer);
    url[sizeof(url) - 1] = 0;
    bl = strlen(act) + (argsJson ? strlen(argsJson) : 2) + 64;
    body = (char*)malloc(bl);
    if (!body) { if (err) _snprintf(err, (size_t)ecap, "内存不足"); return NULL; }
    _snprintf(body, bl, "{\"name\":\"%s\",\"args\":%s}", act, (argsJson && argsJson[0]) ? argsJson : "{}");
    _snprintf(hdr, sizeof(hdr), "Content-Type: application/json\r\nX-Sync-Token: %s\r\n", token ? token : "");
    herr[0] = 0;
    out = (char*)malloc((size_t)cap);
    if (!out) { free(body); if (err) _snprintf(err, (size_t)ecap, "内存不足"); return NULL; }
    out[0] = 0;
    st = HttpJsonPost(url, hdr, body, out, cap, herr, sizeof(herr));
    free(body);
    if (httpStatus) *httpStatus = st;
    if (st <= 0) {
        if (err) _snprintf(err, (size_t)ecap, "协同桌面请求失败：%s", herr[0] ? herr : "网络不可达");
        free(out);
        return NULL;
    }
    return out;
}

/* ================================================================== */
/* 分析任务与进度                                                      */
/* ================================================================== */
typedef struct SvJob {
    char analysis_id[96];
    char case_id[160];
    char video_id[96];
    char file_path[1536];
    char name[256];
    char user[64];
    char peer[288];
    int max_frames;
    int no_link;
} SvJob;

typedef struct SvFrameData {
    char id[64];
    int idx;
    double sec;
    char file_path[1536];  /* UTF-8 本地绝对路径 */
    char rel_path[512];    /* 相对 data 目录 */
    char reason[32];
    int width, height;
    cJSON* ai;             /* 帧 AI 结构化结果（可为 NULL） */
    char* ai_raw;          /* 模型原始输出（malloc） */
    char ocr[8192];        /* OCR 提取文字 */
    char ai_err[256];
    char sha256[65];       /* 证据帧文件 SHA-256（缓存键/溯源） */
    char info_json[320];   /* 运动/清晰度/亮度等抽帧指标 JSON */
    int cached;            /* 1=命中帧级 AI 缓存 */
} SvFrameData;

static void SvSetProg(const char* aid, const char* status, const char* stage, double progress, const char* err) {
    char pb[32];
    char now[32];
    const char* ps[6];
    int n = 0;
    NowStr(now, sizeof(now));
    _snprintf(pb, sizeof(pb), "%.3f", SvClampD(progress, 0, 1));
    if (status && stage && err) {
        ps[0] = status; ps[1] = stage; ps[2] = pb; ps[3] = err; ps[4] = now; ps[5] = aid;
        n = 6;
        DbRun("UPDATE surveil_analyses SET status=?,stage=?,progress=?,error=?,updated_at=? WHERE id=?", ps, n);
    } else if (status && stage) {
        ps[0] = status; ps[1] = stage; ps[2] = pb; ps[3] = now; ps[4] = aid;
        DbRun("UPDATE surveil_analyses SET status=?,stage=?,progress=?,updated_at=? WHERE id=?", ps, 5);
    } else if (stage) {
        ps[0] = stage; ps[1] = pb; ps[2] = now; ps[3] = aid;
        DbRun("UPDATE surveil_analyses SET stage=?,progress=?,updated_at=? WHERE id=?", ps, 4);
    }
}
static void SvSetStage(const char* aid, const char* stage, double progress) {
    SvSetProg(aid, NULL, stage, progress, NULL);
}
static void SvFinishFail(const char* aid, const char* user, const char* msg) {
    char now[32];
    const char* ps[5];
    NowStr(now, sizeof(now));
    ps[0] = msg ? msg : "分析失败"; ps[1] = now; ps[2] = now; ps[3] = aid;
    DbRun("UPDATE surveil_analyses SET status='failed',stage='error',error=?,updated_at=?,finished_at=? WHERE id=?", ps, 4);
    Audit((user && user[0]) ? user : "admin", "SURVEIL_ANALYSIS_FAILED", "surveil_analysis", aid, msg ? msg : "");
}
static void SvFinishDone(const char* aid, const char* engine, const char* user) {
    char now[32];
    const char* ps[4];
    NowStr(now, sizeof(now));
    ps[0] = "done"; ps[1] = "done"; ps[2] = "1.0"; ps[3] = engine ? engine : "";
    DbRun("UPDATE surveil_analyses SET status='done',stage='done',progress=1.0,engine=?,error='',updated_at=?,finished_at=? WHERE id=?",
          (const char*[]){ engine ? engine : "", now, now, aid }, 4);
    (void)ps;
    Audit((user && user[0]) ? user : "admin", "SURVEIL_ANALYSIS_DONE", "surveil_analysis", aid, engine ? engine : "");
}

/* ---------------- 结果写入辅助（本地/远程共用） ---------------- */
static void SvJoinTags(cJSON* tags, char* out, int cap) {
    int i, n;
    size_t used = 0;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!tags) return;
    if (cJSON_IsString(tags)) { SvCopy(out, (size_t)cap, tags->valuestring); return; }
    if (!cJSON_IsArray(tags)) return;
    n = cJSON_GetArraySize(tags);
    for (i = 0; i < n && used + 3 < (size_t)cap; i++) {
        cJSON* e = cJSON_GetArrayItem(tags, i);
        const char* s = cJSON_IsString(e) && e->valuestring ? e->valuestring : "";
        int w;
        if (!s[0]) continue;
        if (used > 0) { out[used++] = ','; out[used] = 0; }
        w = _snprintf(out + used, (size_t)cap - used, "%s", s);
        if (w < 0) { out[(size_t)cap - 1] = 0; break; }
        used += (size_t)w;
    }
    out[cap - 1] = 0;
}
/* 把事件对象字段转成入库字符串（缺失字段用默认值） */
typedef struct SvEventFields {
    char start[32], end[32], occurred_at[64], location[256];
    char* persons_json; char* vehicles_json; char* objects_json; char* evidence_json;
    char actions[1024], anomaly[512], visible_text[1024], description[2048];
    char risk[32], confidence[32], tags[512];
    int source_frame;
    int review;
    char status[32];
} SvEventFields;
static void SvEventFieldsFree(SvEventFields* f) {
    if (!f) return;
    if (f->persons_json) free(f->persons_json);
    if (f->vehicles_json) free(f->vehicles_json);
    if (f->objects_json) free(f->objects_json);
    if (f->evidence_json) free(f->evidence_json);
    memset(f, 0, sizeof(*f));
}
static void SvJsonArrOrEmptyStr(cJSON* it, char** out) {
    char* s = NULL;
    if (it && (cJSON_IsArray(it) || cJSON_IsObject(it))) s = cJSON_PrintUnformatted(it);
    if (!s) s = _strdup("[]");
    *out = s;
}
static void SvEventFieldsFromJson(cJSON* ev, SvEventFields* f) {
    memset(f, 0, sizeof(*f));
    _snprintf(f->start, sizeof(f->start), "%.2f", SvJNum(ev, "start_sec", 0));
    _snprintf(f->end, sizeof(f->end), "%.2f", SvJNum(ev, "end_sec", SvJNum(ev, "start_sec", 0)));
    SvCopy(f->occurred_at, sizeof(f->occurred_at), SvJStr(ev, "occurred_at"));
    SvCopy(f->location, sizeof(f->location), SvJStr(ev, "location"));
    SvJsonArrOrEmptyStr(SvItem(ev, "persons"), &f->persons_json);
    SvJsonArrOrEmptyStr(SvItem(ev, "vehicles"), &f->vehicles_json);
    SvJsonArrOrEmptyStr(SvItem(ev, "objects"), &f->objects_json);
    SvJsonArrOrEmptyStr(SvItem(ev, "evidence_frames"), &f->evidence_json);
    SvJText(ev, "actions", f->actions, sizeof(f->actions));
    SvJText(ev, "anomaly", f->anomaly, sizeof(f->anomaly));
    SvJText(ev, "visible_text", f->visible_text, sizeof(f->visible_text));
    SvJText(ev, "description", f->description, sizeof(f->description));
    SvCopy(f->risk, sizeof(f->risk), SvJStr(ev, "risk_level"));
    if (!f->risk[0] || (strcmp(f->risk, "low") && strcmp(f->risk, "medium") && strcmp(f->risk, "high") && strcmp(f->risk, "严重") && strcmp(f->risk, "中") && strcmp(f->risk, "低"))) {
        SvCopy(f->risk, sizeof(f->risk), "low");
    }
    _snprintf(f->confidence, sizeof(f->confidence), "%.2f", SvClampD(SvJNum(ev, "confidence", 0.5), 0, 1));
    SvJoinTags(SvItem(ev, "tags"), f->tags, sizeof(f->tags));
    f->source_frame = (int)SvJNum(ev, "source_frame", -1);
    f->review = SvJBool(ev, "review", 0) ? 1 : 0;
    SvCopy(f->status, sizeof(f->status), SvJStr(ev, "status"));
    if (!f->status[0]) SvCopy(f->status, sizeof(f->status), "confirmed");
    f->status[sizeof(f->status) - 1] = 0;
    f->status[0] = f->status[0];
}
static char* SvInsertEventRow(const char* aid, const char* case_id, cJSON* ev, const char* forcedId) {
    SvEventFields f;
    char id[96], now[32];
    SvEventFieldsFromJson(ev, &f);
    if (forcedId && forcedId[0]) SvCopy(id, sizeof(id), forcedId); else NewId("sve", id, sizeof(id));
    NowStr(now, sizeof(now));
    {
        char sf[16];
        const char* ps[25];
        _snprintf(sf, sizeof(sf), "%d", f.source_frame);
        ps[0] = id; ps[1] = aid; ps[2] = case_id ? case_id : ""; ps[3] = f.start; ps[4] = f.end;
        ps[5] = f.occurred_at; ps[6] = f.location; ps[7] = f.persons_json; ps[8] = f.vehicles_json; ps[9] = f.objects_json;
        ps[10] = f.actions; ps[11] = f.anomaly; ps[12] = f.visible_text; ps[13] = f.description;
        ps[14] = f.risk; ps[15] = f.confidence; ps[16] = f.tags; ps[17] = ""; ps[18] = sf;
        ps[19] = f.status; ps[20] = "0"; ps[21] = now; ps[22] = now; ps[23] = f.review ? "1" : "0";
        ps[24] = f.evidence_json ? f.evidence_json : "[]";
        DbRun("INSERT INTO surveil_events(id,analysis_id,case_id,start_sec,end_sec,occurred_at,location,persons_json,"
              "vehicles_json,objects_json,actions,anomaly,visible_text,description,risk_level,confidence,tags,linked_json,"
              "source_frame,status,edited,created_at,updated_at,review,evidence_frames) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 25);
    }
    SvEventFieldsFree(&f);
    return _strdup(id);
}
static void SvInsertSegmentRow(const char* aid, const char* case_id, cJSON* seg, const char* forcedId) {
    char id[96], now[32], ss[32], es[32], fi[16];
    NowStr(now, sizeof(now));
    if (forcedId && forcedId[0]) SvCopy(id, sizeof(id), forcedId); else NewId("svseg", id, sizeof(id));
    _snprintf(ss, sizeof(ss), "%.2f", SvJNum(seg, "start_sec", 0));
    _snprintf(es, sizeof(es), "%.2f", SvJNum(seg, "end_sec", 0));
    _snprintf(fi, sizeof(fi), "%d", (int)SvJNum(seg, "frame_idx", -1));
    {
        const char* ps[11];
        ps[0] = id; ps[1] = aid; ps[2] = case_id ? case_id : ""; ps[3] = ss; ps[4] = es;
        ps[5] = SvJStr(seg, "label"); ps[6] = SvJStr(seg, "summary"); ps[7] = SvJStr(seg, "kind");
        ps[8] = SvJStr(seg, "risk"); ps[9] = fi; ps[10] = now;
        DbRun("INSERT INTO surveil_segments(id,analysis_id,case_id,start_sec,end_sec,label,summary,kind,risk,frame_idx,created_at)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
    }
}
static void SvInsertPlateRow(const char* aid, const char* case_id, cJSON* pl, const char* forcedId) {
    char id[96], now[32], ss[32], es[32], fi[16], cf[16];
    const char* plate = SvJStr3(pl, "plate_no", "plate", NULL);
    if (!plate[0]) return;
    NowStr(now, sizeof(now));
    if (forcedId && forcedId[0]) SvCopy(id, sizeof(id), forcedId); else NewId("svpl", id, sizeof(id));
    _snprintf(ss, sizeof(ss), "%.2f", SvJNum(pl, "start_sec", 0));
    _snprintf(es, sizeof(es), "%.2f", SvJNum(pl, "end_sec", SvJNum(pl, "start_sec", 0)));
    _snprintf(fi, sizeof(fi), "%d", (int)SvJNum(pl, "frame_idx", -1));
    _snprintf(cf, sizeof(cf), "%.2f", SvJNum(pl, "confidence", 0));
    {
        const char* ps[12];
        ps[0] = id; ps[1] = aid; ps[2] = case_id ? case_id : ""; ps[3] = plate;
        ps[4] = SvJStr(pl, "vehicle_type"); ps[5] = SvJStr(pl, "color"); ps[6] = ss; ps[7] = es;
        ps[8] = fi; ps[9] = cf; ps[10] = now;
        DbRun("INSERT INTO surveil_plates(id,analysis_id,case_id,plate_no,vehicle_type,color,start_sec,end_sec,frame_idx,confidence,created_at)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);
    }
}

/* ---------------- 帧 AI 与聚合 ---------------- */
static int SvJsonArrHasStr(cJSON* arr, const char* s) {
    int i, n;
    if (!arr || !cJSON_IsArray(arr) || !s) return 0;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsString(it) && it->valuestring && !strcmp(it->valuestring, s)) return 1;
    }
    return 0;
}
static void SvJsonArrAddUniqueStr(cJSON* arr, const char* s) {
    if (!arr || !s || !s[0]) return;
    if (!SvJsonArrHasStr(arr, s)) cJSON_AddItemToArray(arr, cJSON_CreateString(s));
}
static void SvJsonArrMergeUnique(cJSON* dst, cJSON* src) {
    int i, n;
    if (!dst || !cJSON_IsArray(dst) || !src || !cJSON_IsArray(src)) return;
    n = cJSON_GetArraySize(src);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(src, i);
        char* a = cJSON_PrintUnformatted(it);
        int dup = 0, j, m;
        if (!a) continue;
        m = cJSON_GetArraySize(dst);
        for (j = 0; j < m; j++) {
            char* b = cJSON_PrintUnformatted(cJSON_GetArrayItem(dst, j));
            if (b && !strcmp(a, b)) dup = 1;
            if (b) free(b);
            if (dup) break;
        }
        free(a);
        if (!dup) cJSON_AddItemToArray(dst, cJSON_Duplicate(it, 1));
    }
}
static int SvRiskRank(const char* r) {
    if (!r) return 0;
    if (!_stricmp(r, "high") || strstr(r, "高")) return 2;
    if (!_stricmp(r, "medium") || strstr(r, "中")) return 1;
    return 0;
}
static const char* SvRiskFromRank(int rk) { return rk >= 2 ? "high" : (rk >= 1 ? "medium" : "low"); }
static int SvTextLike(const char* a, const char* b) {
    size_t la, lb, n, i;
    if (!a || !b) return 0;
    while (*a == ' ') a++;
    while (*b == ' ') b++;
    la = strlen(a); lb = strlen(b);
    if (!la || !lb) return 1;
    if (strstr(a, b) || strstr(b, a)) return 1;
    n = la < lb ? la : lb;
    if (n > 24) n = 24;
    for (i = 0; i + 3 <= n; i += 3) {
        if (memcmp(a + i, b + i, 3) != 0) return 0;
    }
    return n >= 12;
}
static const char* SvFindFlag(cJSON* arr, const char* code) {
    int i, n;
    if (!arr || !cJSON_IsArray(arr)) return NULL;
    n = cJSON_GetArraySize(arr);
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (cJSON_IsString(it) && it->valuestring && !strcmp(it->valuestring, code)) return it->valuestring;
        if (cJSON_IsObject(it) && !strcmp(SvJStr(it, "code"), code)) return code;
    }
    return NULL;
}
static int SvVisionCallFile(const wchar_t* pathW, const char* mode, char* out, int cap, char* err, int ecap) {
    unsigned char* bytes;
    int n = 0;
    char* b64;
    int ok;
    if (err && ecap > 0) err[0] = 0;
    bytes = SvReadAllW(pathW, &n);
    if (!bytes || n <= 0) {
        if (err) _snprintf(err, (size_t)ecap, "读取证据帧失败");
        if (bytes) free(bytes);
        return 0;
    }
    b64 = SvB64Encode(bytes, n);
    free(bytes);
    if (!b64) { if (err) _snprintf(err, (size_t)ecap, "内存不足"); return 0; }
    ok = VisionAnalyze(b64, "image/jpeg", mode, out, cap, err, ecap);
    free(b64);
    return ok;
}
static char* SvBuildAggPrompt(const char* videoName, const SvMeta* meta, const char* caseBrief,
                              SvFrameData* frames, int nframes, const char* extraNote) {
    cJSON* root = cJSON_CreateObject();
    size_t cap = 16384 + (size_t)nframes * 4096 + (caseBrief ? strlen(caseBrief) : 0) + (extraNote ? strlen(extraNote) : 0);
    char* out;
    char buf[512];
    int i;
    if (!root) return NULL;
    cJSON_AddStringToObject(root, "video_name", videoName ? videoName : "");
    _snprintf(buf, sizeof(buf), "%.2f", meta ? meta->duration : 0); cJSON_AddStringToObject(root, "duration_sec", buf);
    _snprintf(buf, sizeof(buf), "%.2f", meta ? meta->fps : 0); cJSON_AddStringToObject(root, "fps", buf);
    _snprintf(buf, sizeof(buf), "%dx%d", meta ? meta->width : 0, meta ? meta->height : 0); cJSON_AddStringToObject(root, "resolution", buf);
    cJSON_AddStringToObject(root, "codec", meta ? meta->codec : "");
    cJSON_AddStringToObject(root, "sha256", meta ? meta->sha256 : "");
    if (caseBrief && caseBrief[0]) cJSON_AddStringToObject(root, "case_context", caseBrief);
    if (extraNote && extraNote[0]) cJSON_AddStringToObject(root, "extra_note", extraNote);
    if (meta && meta->container_created_at[0]) cJSON_AddStringToObject(root, "container_created_at", meta->container_created_at);
    {
        cJSON* arr = cJSON_CreateArray();
        for (i = 0; i < nframes; i++) {
            cJSON* fo = cJSON_CreateObject();
            char sec[32];
            _snprintf(sec, sizeof(sec), "%.2f", frames[i].sec);
            cJSON_AddNumberToObject(fo, "frame_no", i);
            cJSON_AddStringToObject(fo, "time_sec", sec);
            cJSON_AddNumberToObject(fo, "frame_index", frames[i].idx);
            if (frames[i].ai) {
                cJSON* vdup = cJSON_Duplicate(frames[i].ai, 1);
                if (vdup) {
                    cJSON_DeleteItemFromObjectCaseSensitive(vdup, "_ocr_text");
                    cJSON_AddItemToObject(fo, "vision", vdup);
                }
            }
            else if (frames[i].ai_err[0]) cJSON_AddStringToObject(fo, "vision_error", frames[i].ai_err);
            if (frames[i].ocr[0]) cJSON_AddStringToObject(fo, "ocr_text", frames[i].ocr);
            cJSON_AddItemToArray(arr, fo);
        }
        cJSON_AddItemToObject(root, "frames", arr);
    }
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    (void)cap;
    return out;
}
static const char* SvAggSystemPrompt(void) {
    return "你是刑侦监控视频智能分析助手。下面给出同一段监控视频按时间抽取的关键帧及其逐帧视觉分析与 OCR 结果。"
        "请仅依据给定数据聚合，严禁编造画面中不存在的人/车/车牌/时间/地点；无法确认的信息留空字符串。"
        "请只输出一个合法 JSON 对象（不要 markdown、不要代码块、不要多余文字），结构如下："
        "{\"summary\":\"视频整体摘要（时间地点线索、人员车辆活动、异常与侦查线索）\","
        "\"risk_score\":0,\"risk_level\":\"低|中|高\",\"scene_type\":\"场景类型\","
        "\"keywords\":[\"3-8 个检索关键词\"],"
        "\"segments\":[{\"start_sec\":0,\"end_sec\":2.5,\"label\":\"片段标题\",\"summary\":\"片段描述\",\"kind\":\"scene|person|vehicle|anomaly\",\"risk\":\"low|medium|high\"}],"
        "\"events\":[{\"start_sec\":0,\"end_sec\":2,\"occurred_at\":\"画面时间戳或推断的日期时间（无则空）\",\"location\":\"地点/机位\",\"evidence_frames\":[0],"
        "\"persons\":[{\"count\":1,\"clothing\":[{\"item\":\"上装\",\"color\":\"黑色\"}],\"features\":[\"可见外貌特征\"],\"actions\":[\"可见动作\"]}],"
        "\"person_count\":0,\"vehicles\":[{\"type\":\"车辆类型\",\"color\":\"颜色\",\"plate\":\"可读车牌否则空\"}],"
        "\"objects\":[\"可见物品\"],\"actions\":\"动作要点\",\"anomaly\":\"可疑/异常行为（无则空字符串）\","
        "\"visible_text\":\"画面文字/时间戳\",\"description\":\"完整中文描述：谁在何时何地做了什么\","
        "\"risk_level\":\"low|medium|high\",\"confidence\":0.0,\"tags\":[\"标签\"]}],"
        "\"plates\":[{\"plate_no\":\"车牌\",\"vehicle_type\":\"车辆类型\",\"color\":\"颜色\",\"start_sec\":0,\"confidence\":0.0}],"
        "\"clues\":[\"对案件侦查有价值的线索\"],\"suggestions\":[\"下一步核实建议\"],"
        "\"missing_periods\":[\"建议补充调取的监控时段（若视频时段不完整）\"]}。"
        "events 按时间段覆盖视频关键活动：相邻关键帧中同一地点/同一场景且无新变化的连续活动必须合并为一条事件（不要每帧一条），"
        "并用 evidence_frames 列出支撑该事件的关键帧序号（frame_no，0 起）；risk_score 取 0-100；无车辆/无异常时对应数组为空；"
        "若给定画质较低（模糊/夜间/低清/遮挡）或信息不足，必须降低 confidence 并在 tags 中加入“建议人工复核”，不得臆测。";
}
/* 规则聚合（大模型不可用时的真实兜底）：把逐帧结构化结果按连续帧/场景聚成时间段事件，不编造 */
static cJSON* SvRuleAggregate(SvFrameData* frames, int nframes, const SvMeta* meta) {
    cJSON* root = cJSON_CreateObject();
    cJSON* segments = cJSON_CreateArray();
    cJSON* events = cJSON_CreateArray();
    cJSON* plates = cJSON_CreateArray();
    cJSON* keywords = cJSON_CreateArray();
    cJSON* clues = cJSON_CreateArray();
    cJSON* suggestions = cJSON_CreateArray();
    cJSON* missing = cJSON_CreateArray();
    char summary[4096];
    size_t used = 0;
    int i, okFrames = 0, plateCnt = 0, maxPersons = 0;
    double riskScore = 15;
    double dur = (meta && meta->duration > 0) ? meta->duration : 0;
    int vidx[64], nv = 0;

    summary[0] = 0;
    for (i = 0; i < nframes && nv < 64; i++) if (frames[i].ai) vidx[nv++] = i;
    if (nv == 0) { cJSON_Delete(root); return NULL; }
    okFrames = nv;

    {
        int ci = 0;
        while (ci < nv) {
            int cj = ci;
            int startIdx = vidx[ci], endIdx = vidx[ci];
            cJSON* rai = frames[startIdx].ai;
            const char* sceneType = SvJStr(rai, "scene_type");
            char anom[512] = "", vtext[512] = "", desc[2048], tagbuf[512], tb[512];
            double startSec = frames[startIdx].sec, endSec, confSum = 0;
            int fc = 0, rep = startIdx, repPc, repVc, k;
            cJSON* persons = NULL, *vehicles = NULL, *objects = NULL, *evidenceFrames = NULL, *tagsA = NULL;
            int heavyPerson = 0;
            anom[0] = 0; vtext[0] = 0;
            while (cj + 1 < nv) {
                int ni = vidx[cj + 1];
                cJSON* nai = frames[ni].ai;
                const char* ns = SvJStr(nai, "scene_type");
                char na[512] = "", pa[512] = "";
                double gap = frames[ni].sec - frames[endIdx].sec;
                double maxGap = (dur > 0 && nframes > 1) ? (dur / nframes) * 2.2 : 2.5;
                if (maxGap < 1.2) maxGap = 1.2;
                SvJText(nai, "anomalies", na, sizeof(na));
                SvJText(frames[endIdx].ai, "anomalies", pa, sizeof(pa));
                if (gap > maxGap) break;
                if (strcmp(ns, sceneType) != 0) break;
                if (strcmp(na, pa) != 0) break;
                cj++;
                endIdx = vidx[cj];
            }
            for (k = ci; k <= cj; k++) {
                int fi = vidx[k];
                cJSON* fai = frames[fi].ai;
                char ab[384] = "", vb[384] = "";
                double conf = SvJNum(fai, "confidence", 0.5);
                fc++;
                confSum += conf;
                if (conf > SvJNum(frames[rep].ai, "confidence", 0.5)) rep = fi;
                SvJText(fai, "anomalies", ab, sizeof(ab));
                if (ab[0] && !strstr(anom, ab)) {
                    if (anom[0]) strncat(anom, "；", sizeof(anom) - strlen(anom) - 1);
                    strncat(anom, ab, sizeof(anom) - strlen(anom) - 1);
                }
                SvJText(fai, "visible_text", vb, sizeof(vb));
                if (vb[0] && !strstr(vtext, vb)) {
                    if (vtext[0]) strncat(vtext, " | ", sizeof(vtext) - strlen(vtext) - 1);
                    strncat(vtext, vb, sizeof(vtext) - strlen(vtext) - 1);
                }
                if ((int)SvJNum(fai, "person_count", 0) >= 6) heavyPerson = 1;
            }
            rai = frames[rep].ai;
            sceneType = SvJStr(rai, "scene_type");
            repPc = (int)SvJNum(rai, "person_count", 0);
            repVc = (int)SvJNum(rai, "vehicle_count", 0);
            if (repPc > maxPersons) maxPersons = repPc;
            {
                /* 聚类内最大人数 */
                for (k = ci; k <= cj; k++) {
                    int p = (int)SvJNum(frames[vidx[k]].ai, "person_count", 0);
                    if (p > repPc) repPc = p;
                    if (p > maxPersons) maxPersons = p;
                }
            }
            persons = SvItem(rai, "persons");
            vehicles = SvItem(rai, "vehicles");
            objects = SvItem(rai, "objects");
            endSec = (cj + 1 < nv) ? (frames[endIdx].sec + frames[vidx[cj + 1]].sec) / 2.0 : dur;
            if (endSec <= startSec) endSec = startSec + 0.5;
            if (anom[0]) riskScore += 15;
            _snprintf(desc, sizeof(desc), "[%s]%s%s%s%s（%d 个关键帧）画面中可见人员 %d 名、车辆 %d 辆。",
                      sceneType[0] ? sceneType : "监控片段", anom[0] ? "异常/可疑：" : "", anom[0] ? anom : "",
                      "", "", fc, repPc, repVc);
            desc[sizeof(desc) - 1] = 0;
            if (vtext[0]) { strncat(desc, " 画面文字：", sizeof(desc) - strlen(desc) - 1); strncat(desc, vtext, sizeof(desc) - strlen(desc) - 1); }
            evidenceFrames = cJSON_CreateArray();
            for (k = ci; k <= cj; k++) cJSON_AddItemToArray(evidenceFrames, cJSON_CreateNumber(vidx[k]));
            tagbuf[0] = 0;
            if (anom[0]) strncat(tagbuf, anom, sizeof(tagbuf) - strlen(tagbuf) - 1);
            if (sceneType[0]) { if (tagbuf[0]) strncat(tagbuf, ",", sizeof(tagbuf) - strlen(tagbuf) - 1); strncat(tagbuf, sceneType, sizeof(tagbuf) - strlen(tagbuf) - 1); }
            if (repPc > 0) { if (tagbuf[0]) strncat(tagbuf, ",", sizeof(tagbuf) - strlen(tagbuf) - 1); strncat(tagbuf, "人员", sizeof(tagbuf) - strlen(tagbuf) - 1); }
            if (repVc > 0) { if (tagbuf[0]) strncat(tagbuf, ",", sizeof(tagbuf) - strlen(tagbuf) - 1); strncat(tagbuf, "车辆", sizeof(tagbuf) - strlen(tagbuf) - 1); }
            tb[0] = 0; SvCopy(tb, sizeof(tb), tagbuf);
            tagsA = cJSON_CreateArray();
            {
                char* tok = strtok(tb, ",");
                while (tok) { if (tok[0]) cJSON_AddItemToArray(tagsA, cJSON_CreateString(tok)); tok = strtok(NULL, ","); }
            }
            {
                cJSON* ev = cJSON_CreateObject();
                double conf = fc > 0 ? confSum / fc : 0.5;
                cJSON_AddNumberToObject(ev, "start_sec", startSec > 0.3 ? startSec - 0.3 : 0);
                cJSON_AddNumberToObject(ev, "end_sec", endSec);
                cJSON_AddStringToObject(ev, "occurred_at", SvIsIsoTime(SvJStr(rai, "time_cue")) ? SvJStr(rai, "time_cue") : "");
                cJSON_AddStringToObject(ev, "location", (SvJStr(rai, "location_cue")[0] && strcmp(SvJStr(rai, "location_cue"), "无法确认")) ? SvJStr(rai, "location_cue") : sceneType);
                cJSON_AddItemToObject(ev, "persons", persons && cJSON_IsArray(persons) ? cJSON_Duplicate(persons, 1) : cJSON_CreateArray());
                cJSON_AddNumberToObject(ev, "person_count", repPc);
                cJSON_AddItemToObject(ev, "vehicles", vehicles && cJSON_IsArray(vehicles) ? cJSON_Duplicate(vehicles, 1) : cJSON_CreateArray());
                cJSON_AddItemToObject(ev, "objects", objects && cJSON_IsArray(objects) ? cJSON_Duplicate(objects, 1) : cJSON_CreateArray());
                cJSON_AddStringToObject(ev, "actions", "");
                cJSON_AddStringToObject(ev, "anomaly", anom);
                cJSON_AddStringToObject(ev, "visible_text", vtext);
                cJSON_AddStringToObject(ev, "description", desc);
                cJSON_AddStringToObject(ev, "risk_level", anom[0] ? "medium" : "low");
                cJSON_AddNumberToObject(ev, "confidence", conf);
                cJSON_AddItemToObject(ev, "tags", tagsA);
                cJSON_AddNumberToObject(ev, "source_frame", frames[rep].idx);
                cJSON_AddItemToObject(ev, "evidence_frames", evidenceFrames);
                if (heavyPerson) {
                    cJSON* t2 = SvItem(ev, "tags");
                    SvJsonArrAddUniqueStr(t2, "多人员遮挡，建议人工复核");
                    cJSON_AddBoolToObject(ev, "review", 1);
                }
                cJSON_AddItemToArray(events, ev);
            }
            {
                cJSON* sg = cJSON_CreateObject();
                cJSON_AddNumberToObject(sg, "start_sec", startSec > 0.3 ? startSec - 0.3 : 0);
                cJSON_AddNumberToObject(sg, "end_sec", endSec);
                cJSON_AddStringToObject(sg, "label", sceneType[0] ? sceneType : "监控片段");
                cJSON_AddStringToObject(sg, "summary", desc);
                cJSON_AddStringToObject(sg, "kind", anom[0] ? "anomaly" : "scene");
                cJSON_AddStringToObject(sg, "risk", anom[0] ? "medium" : "low");
                cJSON_AddNumberToObject(sg, "frame_idx", frames[rep].idx);
                cJSON_AddItemToArray(segments, sg);
            }
            /* 车牌（聚类内全部帧） */
            for (k = ci; k <= cj; k++) {
                int fi2 = vidx[k];
                cJSON* vt = SvItem(frames[fi2].ai, "vehicles");
                int vi, vn = (vt && cJSON_IsArray(vt)) ? cJSON_GetArraySize(vt) : 0;
                for (vi = 0; vi < vn; vi++) {
                    cJSON* v = cJSON_GetArrayItem(vt, vi);
                    const char* plate = SvJStr(v, "plate");
                    int pi, dup = 0;
                    if (!plate[0] || !strcmp(plate, "无法确认") || !strcmp(plate, "无")) continue;
                    for (pi = 0; pi < cJSON_GetArraySize(plates); pi++) {
                        if (!strcmp(SvJStr(cJSON_GetArrayItem(plates, pi), "plate_no"), plate)) { dup = 1; break; }
                    }
                    if (dup) continue;
                    {
                        cJSON* pj = cJSON_CreateObject();
                        cJSON_AddStringToObject(pj, "plate_no", plate);
                        cJSON_AddStringToObject(pj, "vehicle_type", SvJStr(v, "type"));
                        cJSON_AddStringToObject(pj, "color", SvJStr(v, "color"));
                        cJSON_AddNumberToObject(pj, "start_sec", startSec);
                        cJSON_AddNumberToObject(pj, "end_sec", endSec);
                        cJSON_AddNumberToObject(pj, "frame_idx", frames[fi2].idx);
                        cJSON_AddNumberToObject(pj, "confidence", 0.6);
                        cJSON_AddItemToArray(plates, pj);
                        plateCnt++;
                    }
                }
                {
                    cJSON* nt = SvItem(frames[fi2].ai, "evidence_notes");
                    if (nt && cJSON_IsArray(nt)) {
                        char nb[384];
                        SvJText(frames[fi2].ai, "evidence_notes", nb, sizeof(nb));
                        if (nb[0]) SvJsonArrAddUniqueStr(clues, nb);
                    }
                }
            }
            if (sceneType[0]) SvJsonArrAddUniqueStr(keywords, sceneType);
            if (used + strlen(desc) + 24 < sizeof(summary)) {
                if (used > 0) { summary[used++] = ';'; summary[used] = 0; }
                _snprintf(summary + used, sizeof(summary) - used, "[%.1f-%.1fs] %s", startSec, endSec, desc);
                summary[sizeof(summary) - 1] = 0;
                used += strlen(summary + used);
            }
            ci = cj + 1;
        }
    }
    riskScore += plateCnt * 8 + maxPersons * 3;
    if (riskScore > 95) riskScore = 95;
    cJSON_AddStringToObject(root, "summary", summary[0] ? summary : "监控视频逐帧分析结果已聚合");
    cJSON_AddNumberToObject(root, "risk_score", riskScore);
    cJSON_AddStringToObject(root, "risk_level", riskScore >= 70 ? "高" : (riskScore >= 40 ? "中" : "低"));
    cJSON_AddStringToObject(root, "scene_type", "");
    cJSON_AddItemToObject(root, "keywords", keywords);
    cJSON_AddItemToObject(root, "segments", segments);
    cJSON_AddItemToObject(root, "events", events);
    cJSON_AddItemToObject(root, "plates", plates);
    cJSON_AddItemToObject(root, "clues", clues);
    cJSON_AddItemToObject(root, "suggestions", suggestions);
    cJSON_AddItemToObject(root, "missing_periods", missing);
    (void)okFrames;
    return root;
}
/* 案件背景简报（供聚合提示与大模型关联；无锁外网络调用前调用） */
static char* SvCaseBrief(const char* case_id) {
    cJSON* root;
    char* out;
    char* v;
    if (!case_id || !case_id[0]) return NULL;
    root = cJSON_CreateObject();
    if (!root) return NULL;
    v = DbScalar2("SELECT COALESCE(title,'') FROM cases WHERE id=?", case_id, NULL);
    cJSON_AddStringToObject(root, "title", v ? v : ""); free(v);
    v = DbScalar2("SELECT COALESCE(summary,'') FROM cases WHERE id=?", case_id, NULL);
    cJSON_AddStringToObject(root, "summary", v ? v : ""); free(v);
    v = DbScalar2("SELECT COALESCE(occurred_at,'') FROM cases WHERE id=?", case_id, NULL);
    cJSON_AddStringToObject(root, "occurred_at", v ? v : ""); free(v);
    {
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,'') FROM case_persons cp LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "name", SvTxt(st, 1));
                cJSON_AddStringToObject(o, "role", SvTxt(st, 2));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(root, "persons", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(description,'') FROM evidence WHERE case_id=? LIMIT 40", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                char dbuf[400];
                SvClip(dbuf, sizeof(dbuf), SvTxt(st, 3), 160);
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "code", SvTxt(st, 1));
                cJSON_AddStringToObject(o, "type", SvTxt(st, 2));
                cJSON_AddStringToObject(o, "description", dbuf);
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(root, "evidence", arr);
    }
    {
        cJSON* arr = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(label,''),COALESCE(note,''),COALESCE(observed_at,'') FROM scene_annotations WHERE case_id=? LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                char nbuf[300];
                SvClip(nbuf, sizeof(nbuf), SvTxt(st, 2), 120);
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "label", SvTxt(st, 1));
                cJSON_AddStringToObject(o, "note", nbuf);
                cJSON_AddStringToObject(o, "observed_at", SvTxt(st, 3));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(root, "annotations", arr);
    }
    out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

/* 聚合结果后处理：时间排序/裁剪、连续事件合并、OSD 绝对时间补齐、低质/多人/低置信护栏 */
static int SvEvCmpStart(const void* a, const void* b) {
    const cJSON* ea = *(const cJSON* const*)a;
    const cJSON* eb = *(const cJSON* const*)b;
    double sa = SvJNum((cJSON*)ea, "start_sec", 0), sb = SvJNum((cJSON*)eb, "start_sec", 0);
    if (sa < sb) return -1;
    if (sa > sb) return 1;
    return 0;
}
static void SvMergeEventInto(cJSON* prev, cJSON* cur) {
    double pe = SvJNum(prev, "end_sec", 0), ce = SvJNum(cur, "end_sec", 0);
    double pc = SvJNum(prev, "confidence", 0.5), cc = SvJNum(cur, "confidence", 0.5);
    const char* pd = SvJStr(prev, "description");
    const char* cd = SvJStr(cur, "description");
    const char* pt = SvJStr(prev, "visible_text");
    const char* ct = SvJStr(cur, "visible_text");
    const char* pa = SvJStr(prev, "anomaly");
    const char* ca = SvJStr(cur, "anomaly");
    char merged[4096];
    if (ce > pe) SvJsonSet(prev, "end_sec", cJSON_CreateNumber(ce));
    if (cc > pc) SvJsonSet(prev, "confidence", cJSON_CreateNumber(cc));
    if (SvRiskRank(SvJStr(cur, "risk_level")) > SvRiskRank(SvJStr(prev, "risk_level")))
        SvJsonSet(prev, "risk_level", cJSON_CreateString(SvRiskFromRank(SvRiskRank(SvJStr(cur, "risk_level")))));
    if (cd[0] && !strstr(pd, cd)) {
        _snprintf(merged, sizeof(merged), "%s；%s", pd, cd);
        merged[sizeof(merged) - 1] = 0;
        SvJsonSet(prev, "description", cJSON_CreateString(merged));
    }
    if (ca[0] && !strstr(pa, ca)) {
        _snprintf(merged, sizeof(merged), "%s；%s", pa, ca);
        merged[sizeof(merged) - 1] = 0;
        SvJsonSet(prev, "anomaly", cJSON_CreateString(merged));
    }
    if (ct[0] && !strstr(pt, ct)) {
        _snprintf(merged, sizeof(merged), "%s | %s", pt, ct);
        merged[sizeof(merged) - 1] = 0;
        SvJsonSet(prev, "visible_text", cJSON_CreateString(merged));
    }
    {
        cJSON* a1 = SvItem(prev, "tags"), *a2 = SvItem(cur, "tags");
        cJSON* p1 = SvItem(prev, "persons"), *p2 = SvItem(cur, "persons");
        cJSON* v1 = SvItem(prev, "vehicles"), *v2 = SvItem(cur, "vehicles");
        cJSON* o1 = SvItem(prev, "objects"), *o2 = SvItem(cur, "objects");
        cJSON* e1 = SvItem(prev, "evidence_frames"), *e2 = SvItem(cur, "evidence_frames");
        if (a1 && a2) SvJsonArrMergeUnique(a1, a2);
        if (p1 && p2) SvJsonArrMergeUnique(p1, p2);
        if (v1 && v2) SvJsonArrMergeUnique(v1, v2);
        if (o1 && o2) SvJsonArrMergeUnique(o1, o2);
        if (e1 && e2) SvJsonArrMergeUnique(e1, e2);
    }
    if (SvJBool(prev, "review", 0) || SvJBool(cur, "review", 0))
        SvJsonSet(prev, "review", cJSON_CreateBool(1));
}
static int SvEventsSameGroup(cJSON* prev, cJSON* cur) {
    double pe = SvJNum(prev, "end_sec", 0), cs = SvJNum(cur, "start_sec", 0);
    const char* pl = SvJStr(prev, "location");
    const char* cl = SvJStr(cur, "location");
    const char* pa = SvJStr(prev, "anomaly");
    const char* ca = SvJStr(cur, "anomaly");
    int sameLoc = (!pl[0] && !cl[0]) || (pl[0] && cl[0] && (!strcmp(pl, cl) || strstr(pl, cl) || strstr(cl, pl)));
    int sameAn = !strcmp(pa, ca) || (pa[0] && ca[0] && (strstr(pa, ca) || strstr(ca, pa)));
    int sameTxt = SvTextLike(SvJStr(prev, "description"), SvJStr(cur, "description"));
    return (cs <= pe + 0.25 && sameLoc && sameAn && sameTxt) ? 1 : 0;
}
static void SvPostProcessAgg(cJSON* agg, cJSON* quality, cJSON* timeline, const SvMeta* meta, SvFrameData* fd, int nf) {
    cJSON* evs;
    int n, i;
    double dur = (meta && meta->duration > 0) ? meta->duration : 0;
    int lowQuality = 0;
    if (!agg) return;
    if (quality) {
        double qs = SvJNum(quality, "score", 100);
        cJSON* qflags = SvItem(quality, "flags");
        if (qs < 70) lowQuality = 1;
        if (SvFindFlag(qflags, "blur") || SvFindFlag(qflags, "night_lowlight") || SvFindFlag(qflags, "low_light") || SvFindFlag(qflags, "low_resolution")) lowQuality = 1;
    }
    evs = SvItem(agg, "events");
    if (!evs || !cJSON_IsArray(evs)) return;
    n = cJSON_GetArraySize(evs);
    if (n <= 0) return;
    for (i = 0; i < n; i++) {
        cJSON* ev = cJSON_GetArrayItem(evs, i);
        double ss = SvJNum(ev, "start_sec", 0), es = SvJNum(ev, "end_sec", ss);
        cJSON* tags = SvItem(ev, "tags");
        cJSON* pj = SvItem(ev, "persons");
        int pc = (int)SvJNum(ev, "person_count", 0);
        int personsArr = (pj && cJSON_IsArray(pj)) ? cJSON_GetArraySize(pj) : 0;
        double conf = SvJNum(ev, "confidence", 0.5);
        char absT[32] = "";
        if (ss < 0) ss = 0;
        if (dur > 0 && ss > dur) ss = dur;
        if (es < ss + 0.2) es = ss + 0.2;
        if (dur > 0 && es > dur) es = dur;
        SvJsonSet(ev, "start_sec", cJSON_CreateNumber(ss));
        SvJsonSet(ev, "end_sec", cJSON_CreateNumber(es));
        if (!SvJStr(ev, "occurred_at")[0]) {
            SvAbsFromTimeline(timeline, ss, absT, sizeof(absT));
            if (absT[0]) SvJsonSet(ev, "occurred_at", cJSON_CreateString(absT));
        }
        if (!tags || !cJSON_IsArray(tags)) {
            tags = cJSON_CreateArray();
            SvJsonSet(ev, "tags", tags);
        }
        if (!SvItem(ev, "evidence_frames")) {
            int bestIdx = -1, k;
            double bestD = 1e9;
            for (k = 0; k < nf; k++) {
                if (fd[k].sec >= ss - 0.75 && fd[k].sec <= es + 0.75) {
                    double dd = (fd[k].sec < ss) ? (ss - fd[k].sec) : (fd[k].sec > es ? fd[k].sec - es : 0);
                    if (dd < bestD) { bestD = dd; bestIdx = k; }
                }
            }
            if (bestIdx < 0) {
                for (k = 0; k < nf; k++) {
                    double dd = fd[k].sec - ss; if (dd < 0) dd = -dd;
                    if (dd < bestD) { bestD = dd; bestIdx = k; }
                }
            }
            if (bestIdx >= 0) {
                cJSON* ef = cJSON_CreateArray();
                cJSON_AddItemToArray(ef, cJSON_CreateNumber(bestIdx));
                cJSON_AddItemToObject(ev, "evidence_frames", ef);
                if ((int)SvJNum(ev, "source_frame", -1) < 0)
                    SvJsonSet(ev, "source_frame", cJSON_CreateNumber(fd[bestIdx].idx));
            }
        }
        if (!SvItem(ev, "evidence_frames")) {
            cJSON_AddItemToObject(ev, "evidence_frames", cJSON_CreateArray());
        }
        if (lowQuality) {
            if (conf > 0.55) conf = 0.55;
            SvJsonArrAddUniqueStr(tags, "建议人工复核");
            SvJsonSet(ev, "review", cJSON_CreateBool(1));
        }
        if (pc >= 6 || personsArr >= 6) {
            if (conf > 0.6) conf = 0.6;
            SvJsonArrAddUniqueStr(tags, "多人员遮挡，建议人工复核");
            SvJsonSet(ev, "review", cJSON_CreateBool(1));
        }
        if (conf < 0.4) {
            SvJsonArrAddUniqueStr(tags, "低置信，建议人工复核");
            SvJsonSet(ev, "review", cJSON_CreateBool(1));
        }
        SvJsonSet(ev, "confidence", cJSON_CreateNumber(conf));
    }
    /* 按开始时间排序并合并相邻同质事件 */
    {
        cJSON** arr = (cJSON**)calloc((size_t)n, sizeof(cJSON*));
        cJSON* sorted = cJSON_CreateArray();
        cJSON* mergedArr;
        int w = 0;
        if (!arr || !sorted) { if (arr) free(arr); if (sorted) cJSON_Delete(sorted); return; }
        for (i = 0; i < n; i++) arr[i] = cJSON_GetArrayItem(evs, i);
        qsort(arr, (size_t)n, sizeof(cJSON*), SvEvCmpStart);
        for (i = 0; i < n; i++) cJSON_AddItemToArray(sorted, cJSON_Duplicate(arr[i], 1));
        free(arr);
        mergedArr = cJSON_CreateArray();
        for (i = 0; i < n; i++) {
            cJSON* cur = cJSON_GetArrayItem(sorted, i);
            if (w > 0 && SvEventsSameGroup(cJSON_GetArrayItem(mergedArr, w - 1), cur)) {
                SvMergeEventInto(cJSON_GetArrayItem(mergedArr, w - 1), cur);
                continue;
            }
            cJSON_AddItemToArray(mergedArr, cJSON_Duplicate(cur, 1));
            w++;
        }
        SvJsonSet(agg, "events", mergedArr);
        cJSON_Delete(sorted);
    }
}

/* 把聚合结果写入 analyses 及派生表 */
static void SvPersistAgg(const char* aid, const char* case_id, cJSON* agg, SvFrameData* frames, int nframes,
                         const SvMeta* meta, const char* rawAi, const char* engine, const char* llmErr, cJSON* extraBase) {
    char summary[2048], riskLevel[32], keywords[1024], sceneType[128], extra[8192];
    double riskScore;
    int peopleMax = 0, vehCount = 0, plateCount = 0;
    cJSON* segs, *evs, *pls;
    int i, n;
    if (!agg) agg = cJSON_CreateObject();
    if (!agg) return;
    SvClip(summary, sizeof(summary), SvJStr(agg, "summary"), 1800);
    riskScore = SvClampD(SvJNum(agg, "risk_score", 30), 0, 100);
    SvCopy(riskLevel, sizeof(riskLevel), SvJStr(agg, "risk_level"));
    if (!riskLevel[0]) SvCopy(riskLevel, sizeof(riskLevel), riskScore >= 70 ? "高" : (riskScore >= 40 ? "中" : "低"));
    SvJoinTags(SvItem(agg, "keywords"), keywords, sizeof(keywords));
    SvCopy(sceneType, sizeof(sceneType), SvJStr(agg, "scene_type"));
    segs = SvItem(agg, "segments");
    evs = SvItem(agg, "events");
    pls = SvItem(agg, "plates");
    if (!pls || !cJSON_IsArray(pls)) pls = cJSON_CreateArray();

    /* 从事件统计人数/车辆 */
    if (evs && cJSON_IsArray(evs)) {
        n = cJSON_GetArraySize(evs);
        for (i = 0; i < n; i++) {
            cJSON* ev = cJSON_GetArrayItem(evs, i);
            int pc = (int)SvJNum(ev, "person_count", 0);
            cJSON* vh = SvItem(ev, "vehicles");
            if (pc > peopleMax) peopleMax = pc;
            if (vh && cJSON_IsArray(vh)) vehCount += cJSON_GetArraySize(vh);
        }
    }
    /* 合并事件中带车牌车辆到车牌表（去重） */
    if (evs && cJSON_IsArray(evs)) {
        n = cJSON_GetArraySize(evs);
        for (i = 0; i < n; i++) {
            cJSON* ev = cJSON_GetArrayItem(evs, i);
            cJSON* vh = SvItem(ev, "vehicles");
            int vi, vn;
            if (!vh || !cJSON_IsArray(vh)) continue;
            vn = cJSON_GetArraySize(vh);
            for (vi = 0; vi < vn; vi++) {
                cJSON* v = cJSON_GetArrayItem(vh, vi);
                const char* plate = SvJStr(v, "plate");
                int dup = 0, pi;
                if (!plate[0] || strcmp(plate, "无法确认") == 0) continue;
                for (pi = 0; pi < cJSON_GetArraySize(pls); pi++) {
                    cJSON* p = cJSON_GetArrayItem(pls, pi);
                    if (!strcmp(SvJStr(p, "plate_no"), plate)) { dup = 1; break; }
                }
                if (!dup) {
                    cJSON* pj = cJSON_CreateObject();
                    cJSON_AddStringToObject(pj, "plate_no", plate);
                    cJSON_AddStringToObject(pj, "vehicle_type", SvJStr(v, "type"));
                    cJSON_AddStringToObject(pj, "color", SvJStr(v, "color"));
                    cJSON_AddNumberToObject(pj, "start_sec", SvJNum(ev, "start_sec", 0));
                    cJSON_AddNumberToObject(pj, "end_sec", SvJNum(ev, "end_sec", 0));
                    cJSON_AddNumberToObject(pj, "confidence", 0.6);
                    cJSON_AddItemToArray(pls, pj);
                }
            }
        }
    }
    plateCount = (int)cJSON_GetArraySize(pls);

    /* 删除旧派生数据（重新分析时） */
    DbRun("DELETE FROM surveil_segments WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_events WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_plates WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_links WHERE analysis_id=?", (const char*[]){ aid }, 1);

    if (segs && cJSON_IsArray(segs)) {
        n = cJSON_GetArraySize(segs);
        for (i = 0; i < n; i++) SvInsertSegmentRow(aid, case_id, cJSON_GetArrayItem(segs, i), NULL);
    }
    if (evs && cJSON_IsArray(evs)) {
        n = cJSON_GetArraySize(evs);
        for (i = 0; i < n; i++) SvInsertEventRow(aid, case_id, cJSON_GetArrayItem(evs, i), NULL);
    }
    if (pls && cJSON_IsArray(pls)) {
        n = cJSON_GetArraySize(pls);
        for (i = 0; i < n; i++) SvInsertPlateRow(aid, case_id, cJSON_GetArrayItem(pls, i), NULL);
    }
    /* extra_json（在 extraBase 上合并线索/建议/缺失时段等） */
    {
        cJSON* ex = extraBase ? extraBase : cJSON_CreateObject();
        const char* keys[3];
        const char* outKeys[3];
        int k;
        keys[0] = "clues"; keys[1] = "suggestions"; keys[2] = "missing_periods";
        outKeys[0] = "clues"; outKeys[1] = "suggestions"; outKeys[2] = "missing_periods";
        for (k = 0; k < 3; k++) {
            cJSON* src = SvItem(agg, keys[k]);
            if (src && cJSON_IsArray(src)) SvJsonSet(ex, outKeys[k], cJSON_Duplicate(src, 1));
            else if (!SvItem(ex, outKeys[k])) cJSON_AddItemToObject(ex, outKeys[k], cJSON_CreateArray());
        }
        if (llmErr && llmErr[0]) SvJsonSet(ex, "llm_error", cJSON_CreateString(llmErr));
        if (!SvItem(ex, "frame_ai_ok")) cJSON_AddNumberToObject(ex, "frame_ai_ok", 0);
        {
            char* js = cJSON_PrintUnformatted(ex);
            if (js) { SvCopy(extra, sizeof(extra), js); free(js); }
            else extra[0] = 0;
        }
        if (extraBase) cJSON_Delete(ex);
    }
    {
        char rs[16], pm[16], vc[16], pc[16], dur[32], fpsb[32], wid[16], hei[16], fcn[16], szb[24];
        const char* ps[29];
        _snprintf(rs, sizeof(rs), "%.1f", riskScore);
        _snprintf(pm, sizeof(pm), "%d", peopleMax);
        _snprintf(vc, sizeof(vc), "%d", vehCount);
        _snprintf(pc, sizeof(pc), "%d", plateCount);
        _snprintf(dur, sizeof(dur), "%.3f", meta ? meta->duration : 0);
        _snprintf(fpsb, sizeof(fpsb), "%.3f", meta ? meta->fps : 0);
        _snprintf(wid, sizeof(wid), "%d", meta ? meta->width : 0);
        _snprintf(hei, sizeof(hei), "%d", meta ? meta->height : 0);
        _snprintf(fcn, sizeof(fcn), "%d", meta ? meta->frame_count : 0);
        _snprintf(szb, sizeof(szb), "%lld", meta ? meta->size_bytes : 0LL);
        {
            char rawsave[60000];
            SvClip(rawsave, sizeof(rawsave), rawAi ? rawAi : "", 58000);
            ps[0] = summary; ps[1] = rs; ps[2] = riskLevel; ps[3] = keywords; ps[4] = sceneType;
            ps[5] = pm; ps[6] = vc; ps[7] = pc; ps[8] = engine ? engine : "";
            ps[9] = extra; ps[10] = rawsave;
            ps[11] = dur; ps[12] = fpsb; ps[13] = wid; ps[14] = hei; ps[15] = fcn; ps[16] = szb;
            ps[17] = meta && meta->codec[0] ? meta->codec : "";
            ps[18] = aid;
            DbRun("UPDATE surveil_analyses SET summary=?,risk_score=?,risk_level=?,keywords=?,scene_type=?,people_max=?,"
                  "vehicles_count=?,plates_count=?,engine=?,extra_json=?,raw_ai=?,duration=?,fps=?,width=?,height=?,"
                  "frame_count=?,size_bytes=?,codec=? WHERE id=?", ps, 19);
        }
    }
    (void)nframes; (void)frames;
}

/* ================================================================== */
/* 智能关联案件：规则匹配 + AI 关联推理 + 跨视频关联 + 待办 + 时间线       */
/* ================================================================== */
typedef struct SvRef {
    char id[96];
    char name[256];
    char desc[400];
    char extra[96];
} SvRef;
typedef struct SvEvRow {
    char id[96], occurred_at[64], location[256], description[1024], anomaly[300], visible_text[400], tags[300], risk[24];
    double start_sec, end_sec;
} SvEvRow;
typedef struct SvPlRow {
    char plate_no[48], vtype[64], color[64];
} SvPlRow;
static void SvEventTextForMatch(const SvEvRow* r, char* out, int cap);

static int SvAddLink(const char* aid, const char* case_id, const char* event_id, const char* video_id,
                     const char* etype, const char* eid, const char* ename, const char* relation,
                     double confidence, const char* basis, const char* source, const char* status) {
    char cf[16], now[32], id[96];
    char* exist;
    int ok;
    if (!aid || !aid[0] || !etype || !etype[0]) return 0;
    NowStr(now, sizeof(now));
    exist = DbScalar("SELECT id FROM surveil_links WHERE analysis_id=? AND COALESCE(event_id,'')=? AND entity_type=?"
                     " AND COALESCE(entity_id,'')=? AND COALESCE(entity_name,'')=? AND relation=? LIMIT 1",
                     (const char*[]){ aid, event_id ? event_id : "", etype, eid ? eid : "", ename ? ename : "", relation ? relation : "" }, 6);
    if (exist && exist[0]) { free(exist); return 0; }
    free(exist);
    NewId("svl", id, sizeof(id));
    _snprintf(cf, sizeof(cf), "%.2f", SvClampD(confidence, 0, 1));
    {
        const char* ps[15];
        ps[0] = id; ps[1] = aid; ps[2] = case_id ? case_id : ""; ps[3] = event_id ? event_id : "";
        ps[4] = video_id ? video_id : ""; ps[5] = etype; ps[6] = eid ? eid : ""; ps[7] = ename ? ename : "";
        ps[8] = relation ? relation : ""; ps[9] = cf; ps[10] = basis ? basis : ""; ps[11] = source ? source : "rule";
        ps[12] = status ? status : "pending"; ps[13] = now; ps[14] = now;
        ok = DbRun("INSERT INTO surveil_links(id,analysis_id,case_id,event_id,video_id,entity_type,entity_id,entity_name,"
                   "relation,confidence,basis,source,status,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 15);
    }
    return ok ? 1 : 0;
}
static int SvAddTodo(const char* case_id, const char* aid, const char* vid, const char* event_id,
                     const char* kind, const char* titleIn, int priority) {
    char id[96], now[32], title[260], meta[512], likePat[160], pri[8];
    char* exist;
    if (!case_id || !case_id[0] || !titleIn || !titleIn[0]) return 0;
    SvSquash(title, sizeof(title), titleIn, 200);
    if (!title[0]) return 0;
    _snprintf(likePat, sizeof(likePat), "%%\"analysis_id\":\"%s\"%%", aid ? aid : "");
    exist = DbScalar("SELECT id FROM agent_todos WHERE case_id=? AND title=? AND COALESCE(meta_json,'') LIKE ? LIMIT 1",
                     (const char*[]){ case_id, title, likePat }, 3);
    if (exist && exist[0]) { free(exist); return 0; }
    free(exist);
    NewId("todo", id, sizeof(id));
    NowStr(now, sizeof(now));
    if (priority < 0) priority = 0;
    if (priority > 9) priority = 9;
    _snprintf(pri, sizeof(pri), "%d", priority);
    _snprintf(meta, sizeof(meta), "{\"source\":\"surveil\",\"analysis_id\":\"%s\",\"video_id\":\"%s\",\"event_id\":\"%s\",\"kind\":\"%s\"}",
              aid ? aid : "", vid ? vid : "", event_id ? event_id : "", kind ? kind : "");
    meta[sizeof(meta) - 1] = 0;
    {
        const char* ps[10];
        ps[0] = id; ps[1] = case_id; ps[2] = ""; ps[3] = "video"; ps[4] = title;
        ps[5] = "pending"; ps[6] = pri; ps[7] = now; ps[8] = now; ps[9] = meta;
        return DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json)"
                     " VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10) ? 1 : 0;
    }
}
static int SvLoadRefs(const char* case_id, SvRef** outPersons, int* np, SvRef** outEvidence, int* ne,
                      SvRef** outAnns, int* na) {
    SvRef* pp = (SvRef*)calloc(64, sizeof(SvRef));
    SvRef* pe = (SvRef*)calloc(64, sizeof(SvRef));
    SvRef* pa = (SvRef*)calloc(64, sizeof(SvRef));
    sqlite3_stmt* st = NULL;
    int cp = 0, ce = 0, ca = 0;
    if (!pp || !pe || !pa) { free(pp); free(pe); free(pa); return 0; }
    DbLock();
    if (S.prepare_v2(g_db, "SELECT COALESCE(p.id,''),COALESCE(p.name,''),COALESCE(cp.role,'') FROM case_persons cp "
                           "LEFT JOIN persons p ON p.id=cp.person_id WHERE cp.case_id=? LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && cp < 64) {
            SvCopy(pp[cp].id, sizeof(pp[cp].id), SvTxt(st, 0));
            SvCopy(pp[cp].name, sizeof(pp[cp].name), SvTxt(st, 1));
            SvCopy(pp[cp].extra, sizeof(pp[cp].extra), SvTxt(st, 2));
            cp++;
        }
    }
    S.finalize(st); st = NULL;
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(code,''),COALESCE(description,''),COALESCE(type,'') FROM evidence WHERE case_id=? LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && ce < 64) {
            SvCopy(pe[ce].id, sizeof(pe[ce].id), SvTxt(st, 0));
            SvCopy(pe[ce].name, sizeof(pe[ce].name), SvTxt(st, 1));
            SvCopy(pe[ce].desc, sizeof(pe[ce].desc), SvTxt(st, 2));
            SvCopy(pe[ce].extra, sizeof(pe[ce].extra), SvTxt(st, 3));
            ce++;
        }
    }
    S.finalize(st); st = NULL;
    if (S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(label,''),COALESCE(note,''),COALESCE(kind,'') FROM scene_annotations WHERE case_id=? LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && ca < 64) {
            SvCopy(pa[ca].id, sizeof(pa[ca].id), SvTxt(st, 0));
            SvCopy(pa[ca].name, sizeof(pa[ca].name), SvTxt(st, 1));
            SvCopy(pa[ca].desc, sizeof(pa[ca].desc), SvTxt(st, 2));
            SvCopy(pa[ca].extra, sizeof(pa[ca].extra), SvTxt(st, 3));
            ca++;
        }
    }
    S.finalize(st);
    DbUnlock();
    *outPersons = pp; *np = cp;
    *outEvidence = pe; *ne = ce;
    *outAnns = pa; *na = ca;
    return 1;
}
static int SvKeywordGeneric(const char* w) {
    static const char* gen[] = { "监控", "画面", "视频", "人员", "车辆", "人物", "物体", "场景", "环境", "室内", "室外",
        "街道", "建筑", "物品", "时间", "地点", "活动", "行走", "经过", "静止", "正常", "清晰", "模糊", "夜间", "白天", "无法确认" };
    int i;
    if (!w || strlen(w) < 2) return 1;
    for (i = 0; i < (int)(sizeof(gen) / sizeof(gen[0])); i++) if (!strcmp(w, gen[i])) return 1;
    return 0;
}
static int SvSplitKeywords(const char* kwText, char tokens[][64], int maxTok) {
    char buf[1024];
    int n = 0;
    char* p;
    if (!kwText || !kwText[0]) return 0;
    SvCopy(buf, sizeof(buf), kwText);
    p = strtok(buf, ",;");
    while (p && n < maxTok) {
        while (*p == ' ' || *p == '\t') p++;
        if (strlen(p) >= 2 && !SvKeywordGeneric(p)) SvCopy(tokens[n], 64, p), n++;
        p = strtok(NULL, ",;");
    }
    return n;
}

static void SvLinkAnalysis(const char* aid, const char* case_id, const char* video_id, const char* user) {
    char aname[256] = "", asha[66] = "", asummary[1600] = "", akw[1024] = "", ascene[128] = "", arisk[32] = "", aevid[96] = "";
    char actor[64];
    char* tmp;
    SvEvRow* evs = NULL;
    int nevs = 0, i, j;
    SvPlRow* plates = NULL;
    int nplates = 0;
    SvRef* rp = NULL; int np = 0;
    SvRef* re = NULL; int nev = 0;
    SvRef* ra = NULL; int nan = 0;
    char* brief = NULL;
    char ctitle[256] = "", csummary[1024] = "", coccurred[64] = "";
    int links_added = 0, todos_added = 0;
    int k;

    if (!case_id || !case_id[0] || !aid || !aid[0]) return;
    SvCopy(actor, sizeof(actor), (user && user[0]) ? user : "admin");

    tmp = DbScalar2("SELECT COALESCE(video_name,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(aname, sizeof(aname), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(sha256,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(asha, sizeof(asha), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(summary,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(asummary, sizeof(asummary), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(keywords,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(akw, sizeof(akw), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(scene_type,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(ascene, sizeof(ascene), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(risk_level,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(arisk, sizeof(arisk), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(evidence_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
    if (tmp) { SvCopy(aevid, sizeof(aevid), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(title,'') FROM cases WHERE id=?", case_id, NULL);
    if (tmp) { SvCopy(ctitle, sizeof(ctitle), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(summary,'') FROM cases WHERE id=?", case_id, NULL);
    if (tmp) { SvCopy(csummary, sizeof(csummary), tmp); free(tmp); }
    tmp = DbScalar2("SELECT COALESCE(occurred_at,'') FROM cases WHERE id=?", case_id, NULL);
    if (tmp) { SvCopy(coccurred, sizeof(coccurred), tmp); free(tmp); }

    /* 载入事件 */
    evs = (SvEvRow*)calloc(64, sizeof(SvEvRow));
    if (evs) {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(start_sec,0),COALESCE(end_sec,0),COALESCE(occurred_at,''),COALESCE(location,''),"
                               "COALESCE(description,''),COALESCE(anomaly,''),COALESCE(visible_text,''),COALESCE(tags,''),COALESCE(risk_level,'')"
                               " FROM surveil_events WHERE analysis_id=? ORDER BY start_sec LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nevs < 64) {
                SvEvRow* r = &evs[nevs];
                SvCopy(r->id, sizeof(r->id), SvTxt(st, 0));
                r->start_sec = atof(SvTxt(st, 1));
                r->end_sec = atof(SvTxt(st, 2));
                SvCopy(r->occurred_at, sizeof(r->occurred_at), SvTxt(st, 3));
                SvCopy(r->location, sizeof(r->location), SvTxt(st, 4));
                SvCopy(r->description, sizeof(r->description), SvTxt(st, 5));
                SvCopy(r->anomaly, sizeof(r->anomaly), SvTxt(st, 6));
                SvCopy(r->visible_text, sizeof(r->visible_text), SvTxt(st, 7));
                SvCopy(r->tags, sizeof(r->tags), SvTxt(st, 8));
                SvCopy(r->risk, sizeof(r->risk), SvTxt(st, 9));
                nevs++;
            }
        }
        S.finalize(st);
        DbUnlock();
    }
    plates = (SvPlRow*)calloc(32, sizeof(SvPlRow));
    if (plates) {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(plate_no,''),COALESCE(vehicle_type,''),COALESCE(color,'') FROM surveil_plates WHERE analysis_id=? LIMIT 32", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nplates < 32) {
                SvCopy(plates[nplates].plate_no, sizeof(plates[nplates].plate_no), SvTxt(st, 0));
                SvCopy(plates[nplates].vtype, sizeof(plates[nplates].vtype), SvTxt(st, 1));
                SvCopy(plates[nplates].color, sizeof(plates[nplates].color), SvTxt(st, 2));
                nplates++;
            }
        }
        S.finalize(st);
        DbUnlock();
    }

    /* ---------- 1. 证据：复用/新建视频证据 ---------- */
    if (aevid[0]) {
        char* evchk = DbScalar2("SELECT id FROM evidence WHERE id=? LIMIT 1", aevid, NULL);
        if (evchk && evchk[0]) {
            links_added += SvAddLink(aid, case_id, "", video_id, "evidence", aevid, aevid, "监控分析视频证据", 0.95, "分析记录已关联证据", "system", "confirmed");
        }
        free(evchk);
    }
    if (!aevid[0] && asha[0]) {
        char* found = DbScalar("SELECT id FROM evidence WHERE case_id=? AND hash=? LIMIT 1", (const char*[]){ case_id, asha }, 2);
        if (found && found[0]) {
            SvCopy(aevid, sizeof(aevid), found);
            DbRun("UPDATE surveil_analyses SET evidence_id=? WHERE id=?", (const char*[]){ aevid, aid }, 2);
            DbRun("UPDATE surveil_videos SET evidence_id=? WHERE id=?", (const char*[]){ aevid, video_id ? video_id : "" }, 2);
            links_added += SvAddLink(aid, case_id, "", video_id, "evidence", aevid, aevid, "相同哈希视频证据", 0.95, "案件内已有相同 SHA-256 的视频证据", "rule", "confirmed");
        }
        free(found);
    }
    if (!aevid[0]) {
        char evid[64], code[64], desc[2400], now[32];
        int k2;
        NewId("ev", evid, sizeof(evid));
        NowStr(now, sizeof(now));
        {
            char suf[16];
            if (strlen(asha) >= 8) SvCopy(suf, sizeof(suf), asha);
            else SvCopy(suf, sizeof(suf), aid);
            /* 取后 8 个字符作为编号后缀（两处来源均为 hex/ID，唯一性足够） */
            {
                size_t sl = strlen(suf);
                const char* tail = sl > 8 ? suf + sl - 8 : suf;
                _snprintf(code, sizeof(code), "SURV-%s", tail);
            }
            code[sizeof(code) - 1] = 0;
            for (k2 = 0; k2 < 20; k2++) {
                char* dup = DbScalar2("SELECT id FROM evidence WHERE code=? LIMIT 1", code, NULL);
                int isdup = (dup && dup[0]);
                free(dup);
                if (!isdup) break;
                _snprintf(code, sizeof(code), "SURV-%s-%d", (strlen(asha) >= 8 ? asha + strlen(asha) - 8 : aid), k2 + 2);
                code[sizeof(code) - 1] = 0;
            }
        }
        {
            char sclip[600];
            SvClip(sclip, sizeof(sclip), asummary, 420);
            _snprintf(desc, sizeof(desc), "监控视频《%s》智能分析证据：%s", aname[0] ? aname : "未命名视频", sclip);
            desc[sizeof(desc) - 1] = 0;
        }
        {
            const char* ps[9];
            ps[0] = evid; ps[1] = case_id; ps[2] = code; ps[3] = "监控视频"; ps[4] = "DISCOVERED";
            ps[5] = "监控智能分析"; ps[6] = asha; ps[7] = desc; ps[8] = now;
            if (DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9)) {
                SvCopy(aevid, sizeof(aevid), evid);
                SvCustodyAdd(evid, "DISCOVERED", "", actor);
                {
                    char det[400];
                    _snprintf(det, sizeof(det), "%s（监控智能分析 %s 自动登记视频证据，哈希=SHA256 原视频）", code, aid);
                    SvCaseEvent(case_id, actor, "证据登记", det);
                }
                DbRun("UPDATE surveil_analyses SET evidence_id=? WHERE id=?", (const char*[]){ aevid, aid }, 2);
                DbRun("UPDATE surveil_videos SET evidence_id=? WHERE id=?", (const char*[]){ aevid, video_id ? video_id : "" }, 2);
                links_added += SvAddLink(aid, case_id, "", video_id, "evidence", aevid, code, "分析生成的视频证据", 0.95, "由监控智能分析登记，哈希为原视频 SHA-256", "system", "confirmed");
            }
        }
    }

    /* ---------- 2. 写入案件时间线（来源=监控分析/视频ID/分析ID/时间段） ---------- */
    {
        char sumclip[600], det[1600];
        SvSquash(sumclip, sizeof(sumclip), asummary, 480);
        _snprintf(det, sizeof(det), "来源=监控分析 视频《%s》 视频ID=%s 分析ID=%s 风险=%s：%s",
                  aname[0] ? aname : "未命名", video_id ? video_id : "", aid, arisk[0] ? arisk : "低", sumclip);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, actor, "监控智能分析", det);
        for (i = 0; i < nevs && i < 10; i++) {
            char dsc[400];
            char tm1[16], tm2[16];
            SvSquash(dsc, sizeof(dsc), evs[i].description, 300);
            SvFormatSec(evs[i].start_sec, tm1, sizeof(tm1));
            SvFormatSec(evs[i].end_sec, tm2, sizeof(tm2));
            _snprintf(det, sizeof(det), "来源=监控分析 视频ID=%s 分析ID=%s 事件=%s [%s-%s (%.1fs-%.1fs) 发生时间=%s 地点=%s 风险=%s] %s",
                      video_id ? video_id : "", aid, evs[i].id, tm1, tm2, evs[i].start_sec, evs[i].end_sec,
                      evs[i].occurred_at[0] ? evs[i].occurred_at : "未知", evs[i].location[0] ? evs[i].location : "未知",
                      evs[i].risk[0] ? evs[i].risk : "low", dsc);
            det[sizeof(det) - 1] = 0;
            SvCaseEvent(case_id, actor, "监控事件", det);
        }
    }

    /* ---------- 3. 规则匹配案件实体 ---------- */
    if (SvLoadRefs(case_id, &rp, &np, &re, &nev, &ra, &nan)) {
        char kwTokens[32][64];
        int nkw = SvSplitKeywords(akw, kwTokens, 32);
        for (i = 0; i < nevs; i++) {
            char text[2600];
            SvEventTextForMatch(&evs[i], text, sizeof(text));
            for (j = 0; j < np; j++) {
                if (strlen(rp[j].name) >= 2 && strstr(text, rp[j].name)) {
                    char basis[300], rel[128];
                    _snprintf(basis, sizeof(basis), "事件描述出现案件人员姓名：%s（%s）", rp[j].name, rp[j].extra[0] ? rp[j].extra : "案件关联人员");
                    SvCopy(rel, sizeof(rel), "事件提及案件人员");
                    links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "person", rp[j].id, rp[j].name, rel, 0.75, basis, "rule", "pending");
                }
            }
            for (j = 0; j < nev; j++) {
                if (strlen(re[j].name) >= 3 && strstr(text, re[j].name)) {
                    char basis[360];
                    _snprintf(basis, sizeof(basis), "画面/描述出现证据编号：%s（%s）", re[j].name, re[j].extra[0] ? re[j].extra : "证据");
                    links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "evidence", re[j].id, re[j].name, "事件提及证据编号", 0.8, basis, "rule", "pending");
                }
            }
            for (j = 0; j < nan; j++) {
                if (strlen(ra[j].name) >= 2 && strstr(text, ra[j].name)) {
                    char basis[360];
                    _snprintf(basis, sizeof(basis), "事件描述与现场标注“%s”匹配", ra[j].name);
                    links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "annotation", ra[j].id, ra[j].name, "事件匹配现场标注", 0.65, basis, "rule", "pending");
                }
            }
            if (SvIsIsoTime(evs[i].occurred_at) && coccurred[0] && strlen(coccurred) >= 10 && strncmp(evs[i].occurred_at, coccurred, 10) == 0) {
                char basis[200];
                _snprintf(basis, sizeof(basis), "事件时间 %s 与案件发生日期 %s 同日", evs[i].occurred_at, coccurred);
                links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "case", case_id, ctitle, "发生时间与案件同日", 0.6, basis, "rule", "pending");
            }
            for (k = 0; k < nkw; k++) {
                if (strlen(kwTokens[k]) >= 2) {
                    if (ctitle[0] && strstr(ctitle, kwTokens[k])) {
                        char basis[260];
                        _snprintf(basis, sizeof(basis), "分析关键词“%s”出现在案件标题中", kwTokens[k]);
                        links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "case", case_id, ctitle, "关键词关联案件", 0.55, basis, "rule", "pending");
                    }
                    for (j = 0; j < nan; j++) {
                        if (strstr(ra[j].name, kwTokens[k]) || strstr(ra[j].desc, kwTokens[k])) {
                            char basis[260];
                            _snprintf(basis, sizeof(basis), "分析关键词“%s”与现场标注“%s”相关", kwTokens[k], ra[j].name);
                            links_added += SvAddLink(aid, case_id, evs[i].id, video_id, "annotation", ra[j].id, ra[j].name, "关键词匹配现场标注", 0.6, basis, "rule", "pending");
                        }
                    }
                }
            }
        }
        /* 车牌与案件材料匹配 */
        for (k = 0; k < nplates; k++) {
            if (strlen(plates[k].plate_no) >= 4) {
                char all[3600];
                int match = 0;
                _snprintf(all, sizeof(all), "%s %s", ctitle, csummary);
                for (j = 0; j < nev; j++) { strncat(all, " ", sizeof(all) - strlen(all) - 1); strncat(all, re[j].desc, sizeof(all) - strlen(all) - 1); }
                for (j = 0; j < nan; j++) { strncat(all, " ", sizeof(all) - strlen(all) - 1); strncat(all, ra[j].name, sizeof(all) - strlen(all) - 1); strncat(all, ra[j].desc, sizeof(all) - strlen(all) - 1); }
                if (strstr(all, plates[k].plate_no)) match = 1;
                if (match) {
                    char basis[260];
                    _snprintf(basis, sizeof(basis), "车牌 %s 出现在案件材料描述中", plates[k].plate_no);
                    links_added += SvAddLink(aid, case_id, "", video_id, "plate", "", plates[k].plate_no, "案件材料出现相同车牌", 0.7, basis, "rule", "pending");
                }
                {
                    char tt[180];
                    _snprintf(tt, sizeof(tt), "核查监控视频中出现车牌 %s（%s%s）的车辆轨迹与登记信息", plates[k].plate_no,
                              plates[k].vtype[0] ? plates[k].vtype : "车辆", plates[k].color[0] ? plates[k].color : "");
                    todos_added += SvAddTodo(case_id, aid, video_id, "", "plate", tt, 1);
                }
            }
        }
    }

    /* ---------- 4. 跨视频跨证据关联（同车牌/相似线索/时间衔接/同视频） ---------- */
    {
        sqlite3_stmt* st = NULL;
        char myTok[32][64];
        int myN = SvSplitKeywords(akw, myTok, 32);
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(video_id,''),COALESCE(video_name,''),COALESCE(sha256,''),COALESCE(keywords,''),COALESCE(scene_type,'') "
                               "FROM surveil_analyses WHERE case_id=? AND id<>? AND status='done' LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                char oid[96], ovid[96], oname[256], osha[66], okw[1024], oscene[128];
                char otok[32][64];
                int on;
                int shared = 0;
                char sharedList[512] = "";
                SvCopy(oid, sizeof(oid), SvTxt(st, 0));
                SvCopy(ovid, sizeof(ovid), SvTxt(st, 1));
                SvCopy(oname, sizeof(oname), SvTxt(st, 2));
                SvCopy(osha, sizeof(osha), SvTxt(st, 3));
                SvCopy(okw, sizeof(okw), SvTxt(st, 4));
                SvCopy(oscene, sizeof(oscene), SvTxt(st, 5));
                /* 同哈希 */
                if (osha[0] && asha[0] && !strcmp(osha, asha)) {
                    char basis[320];
                    _snprintf(basis, sizeof(basis), "与视频《%s》（分析 %s）具有相同 SHA-256，属于同一视频", oname, oid);
                    basis[sizeof(basis) - 1] = 0;
                    if (SvAddLink(aid, case_id, "", video_id, "video", oid, oname, "同一视频重复分析", 0.95, basis, "rule", "pending")) {
                        links_added++;
                        if (SvAddLink(oid, case_id, "", ovid, "video", aid, aname, "同一视频重复分析", 0.95, "同一 SHA-256 视频的多次分析", "rule", "pending")) links_added++;
                    }
                }
                /* 同车牌 */
                {
                    sqlite3_stmt* ps = NULL;
                    DbLock();
                    if (S.prepare_v2(g_db, "SELECT COALESCE(plate_no,''),COALESCE(vehicle_type,''),COALESCE(color,'') FROM surveil_plates WHERE analysis_id=? LIMIT 16", -1, &ps, NULL) == SQLITE_OK) {
                        S.bind_text(ps, 1, oid, -1, SQLITE_TRANSIENT);
                        while (S.step(ps) == SQLITE_ROW) {
                            const char* op = SvTxt(ps, 0);
                            int pk;
                            for (pk = 0; pk < nplates; pk++) {
                                if (op[0] && !strcmp(op, plates[pk].plate_no)) {
                                    char basis[360], tt[200];
                                    _snprintf(basis, sizeof(basis), "与视频《%s》（分析 %s）出现相同车牌 %s", oname, oid, op);
                                    basis[sizeof(basis) - 1] = 0;
                                    if (SvAddLink(aid, case_id, "", video_id, "plate", "", op, "跨视频同车牌", 0.85, basis, "rule", "pending")) {
                                        links_added++;
                                        if (SvAddLink(oid, case_id, "", ovid, "plate", "", op, "跨视频同车牌", 0.85, basis, "rule", "pending")) links_added++;
                                        _snprintf(tt, sizeof(tt), "跨视频同车牌核查：%s 同时出现在《%s》与《%s》", op, aname, oname);
                                        todos_added += SvAddTodo(case_id, aid, video_id, "", "cross_video", tt, 2);
                                    }
                                }
                            }
                        }
                    }
                    S.finalize(ps);
                    DbUnlock();
                }
                /* 共同关键词 + 场景类型 */
                on = SvSplitKeywords(okw, otok, 32);
                if (oscene[0] && ascene[0] && !_stricmp(oscene, ascene)) {
                    if (shared == 0) strncat(sharedList, oscene, sizeof(sharedList) - strlen(sharedList) - 1);
                    shared++;
                }
                {
                    int a, b;
                    for (a = 0; a < myN; a++) {
                        for (b = 0; b < on; b++) {
                            if (!strcmp(myTok[a], otok[b])) {
                                size_t sl = strlen(sharedList);
                                if (sl + strlen(myTok[a]) + 3 < sizeof(sharedList)) {
                                    if (sl > 0) strncat(sharedList, "、", sizeof(sharedList) - sl - 1);
                                    strncat(sharedList, myTok[a], sizeof(sharedList) - strlen(sharedList) - 1);
                                }
                                shared++;
                                break;
                            }
                        }
                    }
                }
                if (shared >= 2 || (shared == 1 && strlen(sharedList) >= 3)) {
                    char basis[420], tt[220];
                    _snprintf(basis, sizeof(basis), "与视频《%s》（分析 %s）共同线索：%s", oname, oid, sharedList);
                    basis[sizeof(basis) - 1] = 0;
                    if (SvAddLink(aid, case_id, "", video_id, "analysis", oid, oname, "跨视频相似线索", 0.6, basis, "rule", "pending")) {
                        links_added++;
                        if (SvAddLink(oid, case_id, "", ovid, "analysis", aid, aname, "跨视频相似线索", 0.6, basis, "rule", "pending")) links_added++;
                        _snprintf(tt, sizeof(tt), "跨视频关联核查：《%s》与《%s》共同线索：%s", aname, oname, sharedList);
                        todos_added += SvAddTodo(case_id, aid, video_id, "", "cross_video", tt, 2);
                    }
                }
                /* 时间衔接：比较两分析事件 occurred_at 最近时间 */
                {
                    char myTime[64] = "", oTime[64] = "";
                    sqlite3_stmt* ts = NULL;
                    int ti;
                    for (ti = 0; ti < nevs; ti++) {
                        if (SvIsIsoTime(evs[ti].occurred_at)) { SvCopy(myTime, sizeof(myTime), evs[ti].occurred_at); break; }
                    }
                    DbLock();
                    if (S.prepare_v2(g_db, "SELECT COALESCE(occurred_at,'') FROM surveil_events WHERE analysis_id=? AND occurred_at<>'' ORDER BY occurred_at LIMIT 1", -1, &ts, NULL) == SQLITE_OK) {
                        S.bind_text(ts, 1, oid, -1, SQLITE_TRANSIENT);
                        if (S.step(ts) == SQLITE_ROW) SvCopy(oTime, sizeof(oTime), SvTxt(ts, 0));
                    }
                    S.finalize(ts);
                    DbUnlock();
                    if (myTime[0] && oTime[0]) {
                        time_t t1 = SvParseTime(myTime), t2 = SvParseTime(oTime);
                        if (t1 > 0 && t2 > 0) {
                            long diff = (long)(t1 > t2 ? t1 - t2 : t2 - t1);
                            if (diff <= 24 * 3600) {
                                char basis[360];
                                _snprintf(basis, sizeof(basis), "与视频《%s》（分析 %s）事件时间相差约 %ld 分钟，存在时间衔接关系", oname, oid, diff / 60);
                                basis[sizeof(basis) - 1] = 0;
                                if (SvAddLink(aid, case_id, "", video_id, "analysis", oid, oname, "时间衔接", 0.55, basis, "rule", "pending")) links_added++;
                            }
                        }
                    }
                }
            }
        }
        S.finalize(st);
        DbUnlock();
    }

    /* ---------- 5. AI 关联推理（失败不影响规则结果） ---------- */
    {
        cJSON* ctx = cJSON_CreateObject();
        cJSON* outj = cJSON_CreateObject();
        char* ctxJs = NULL;
        char* outbuf = (char*)malloc(65536);
        char aierr[256] = "";
        const char* sysp = "你是刑侦案件关联分析助手。给定案件真实数据（案件摘要、人员、证据、现场标注）与一段监控视频的智能分析事件，"
            "请推理事件与案件实体之间的关联，并给出待核实事项与建议补充调取的监控时段。"
            "只能引用输入中真实存在的 id/名称/车牌/编号，不得编造不存在的实体或事实；无依据则不返回。"
            "只输出一个合法 JSON 对象（不要 markdown、不要代码块、不要多余文字）："
            "{\"links\":[{\"event_id\":\"输入中的事件id\",\"entity_type\":\"person|evidence|annotation|case|lead\","
            "\"entity_id\":\"对应实体id（lead 时为空）\",\"entity_name\":\"实体名称或线索对象\","
            "\"relation\":\"关联关系说明\",\"confidence\":0.0,\"basis\":\"判断依据\"}],"
            "\"suggestions\":[\"待核实建议\"],\"missing_periods\":[\"建议补充调取的监控时段\"]}。";
        if (ctx && outj && outbuf) {
            cJSON_AddStringToObject(ctx, "case_id", case_id);
            cJSON_AddStringToObject(ctx, "case_title", ctitle);
            cJSON_AddStringToObject(ctx, "case_summary", csummary);
            cJSON_AddStringToObject(ctx, "case_occurred_at", coccurred);
            {
                cJSON* arr = cJSON_CreateArray();
                for (j = 0; j < np; j++) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "id", rp[j].id);
                    cJSON_AddStringToObject(o, "name", rp[j].name);
                    cJSON_AddStringToObject(o, "role", rp[j].extra);
                    cJSON_AddItemToArray(arr, o);
                }
                cJSON_AddItemToObject(ctx, "persons", arr);
            }
            {
                cJSON* arr = cJSON_CreateArray();
                for (j = 0; j < nev; j++) {
                    cJSON* o = cJSON_CreateObject();
                    char db[400];
                    SvClip(db, sizeof(db), re[j].desc, 200);
                    cJSON_AddStringToObject(o, "id", re[j].id);
                    cJSON_AddStringToObject(o, "code", re[j].name);
                    cJSON_AddStringToObject(o, "type", re[j].extra);
                    cJSON_AddStringToObject(o, "description", db);
                    cJSON_AddItemToArray(arr, o);
                }
                cJSON_AddItemToObject(ctx, "evidence", arr);
            }
            {
                cJSON* arr = cJSON_CreateArray();
                for (j = 0; j < nan; j++) {
                    cJSON* o = cJSON_CreateObject();
                    char db[200];
                    SvClip(db, sizeof(db), ra[j].desc, 120);
                    cJSON_AddStringToObject(o, "id", ra[j].id);
                    cJSON_AddStringToObject(o, "label", ra[j].name);
                    cJSON_AddStringToObject(o, "note", db);
                    cJSON_AddStringToObject(o, "kind", ra[j].extra);
                    cJSON_AddItemToArray(arr, o);
                }
                cJSON_AddItemToObject(ctx, "annotations", arr);
            }
            {
                cJSON* arr = cJSON_CreateArray();
                for (i = 0; i < nevs; i++) {
                    cJSON* o = cJSON_CreateObject();
                    char db[600], ab[400];
                    SvClip(db, sizeof(db), evs[i].description, 400);
                    SvClip(ab, sizeof(ab), evs[i].anomaly, 200);
                    cJSON_AddStringToObject(o, "id", evs[i].id);
                    cJSON_AddNumberToObject(o, "start_sec", evs[i].start_sec);
                    cJSON_AddNumberToObject(o, "end_sec", evs[i].end_sec);
                    cJSON_AddStringToObject(o, "occurred_at", evs[i].occurred_at);
                    cJSON_AddStringToObject(o, "location", evs[i].location);
                    cJSON_AddStringToObject(o, "description", db);
                    cJSON_AddStringToObject(o, "anomaly", ab);
                    cJSON_AddStringToObject(o, "risk_level", evs[i].risk);
                    cJSON_AddStringToObject(o, "tags", evs[i].tags);
                    cJSON_AddItemToArray(arr, o);
                }
                cJSON_AddItemToObject(ctx, "events", arr);
            }
            {
                cJSON* arr = cJSON_CreateArray();
                for (i = 0; i < nplates; i++) {
                    cJSON* o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "plate_no", plates[i].plate_no);
                    cJSON_AddStringToObject(o, "vehicle_type", plates[i].vtype);
                    cJSON_AddStringToObject(o, "color", plates[i].color);
                    cJSON_AddItemToArray(arr, o);
                }
                cJSON_AddItemToObject(ctx, "plates", arr);
            }
            cJSON_AddStringToObject(ctx, "video_name", aname);
            cJSON_AddStringToObject(ctx, "video_summary", asummary);
            cJSON_AddStringToObject(ctx, "keywords", akw);
            ctxJs = cJSON_PrintUnformatted(ctx);
            if (ctxJs) {
                if (AiJsonSimpleMax(sysp, ctxJs, 4096, outbuf, 65536, aierr, sizeof(aierr))) {
                    cJSON* parsed = SvExtractJsonObj(outbuf);
                    if (parsed) {
                        cJSON* links = SvItem(parsed, "links");
                        if (links && cJSON_IsArray(links)) {
                            int ln = cJSON_GetArraySize(links);
                            for (i = 0; i < ln && i < 40; i++) {
                                cJSON* lk = cJSON_GetArrayItem(links, i);
                                const char* etype = SvJStr(lk, "entity_type");
                                const char* eid = SvJStr(lk, "entity_id");
                                const char* ename = SvJStr(lk, "entity_name");
                                const char* rel = SvJStr(lk, "relation");
                                const char* basis = SvJStr(lk, "basis");
                                const char* evid = SvJStr(lk, "event_id");
                                double conf = SvClampD(SvJNum(lk, "confidence", 0.5), 0, 1);
                                char realId[96] = "", realName[256] = "";
                                int okEnt = 0;
                                if (!strcmp(etype, "person")) {
                                    for (j = 0; j < np; j++) if (!strcmp(rp[j].id, eid) || (!eid[0] && ename[0] && !strcmp(rp[j].name, ename))) { SvCopy(realId, sizeof(realId), rp[j].id); SvCopy(realName, sizeof(realName), rp[j].name); okEnt = 1; break; }
                                } else if (!strcmp(etype, "evidence")) {
                                    for (j = 0; j < nev; j++) if (!strcmp(re[j].id, eid) || (!eid[0] && ename[0] && !strcmp(re[j].name, ename))) { SvCopy(realId, sizeof(realId), re[j].id); SvCopy(realName, sizeof(realName), re[j].name); okEnt = 1; break; }
                                } else if (!strcmp(etype, "annotation")) {
                                    for (j = 0; j < nan; j++) if (!strcmp(ra[j].id, eid) || (!eid[0] && ename[0] && !strcmp(ra[j].name, ename))) { SvCopy(realId, sizeof(realId), ra[j].id); SvCopy(realName, sizeof(realName), ra[j].name); okEnt = 1; break; }
                                } else if (!strcmp(etype, "case")) {
                                    SvCopy(realId, sizeof(realId), case_id); SvCopy(realName, sizeof(realName), ctitle); okEnt = 1;
                                } else if (!strcmp(etype, "lead") || !strcmp(etype, "vehicle") || !strcmp(etype, "location")) {
                                    SvCopy(realName, sizeof(realName), ename[0] ? ename : eid);
                                    okEnt = realName[0] ? 1 : 0;
                                } else {
                                    /* 未知类型：忽略虚构实体 */
                                    okEnt = 0;
                                }
                                if (!okEnt || !rel[0]) continue;
                                {
                                    /* 校验 event_id 属于本分析 */
                                    char validEv[96] = "";
                                    for (j = 0; j < nevs; j++) if (!strcmp(evs[j].id, evid)) { SvCopy(validEv, sizeof(validEv), evs[j].id); break; }
                                    if (evid[0] && !validEv[0]) continue;
                                    {
                                        char basis2[400];
                                        _snprintf(basis2, sizeof(basis2), "AI关联推理：%s", basis[0] ? basis : rel);
                                        basis2[sizeof(basis2) - 1] = 0;
                                        links_added += SvAddLink(aid, case_id, validEv, video_id, etype, realId, realName, rel, conf, basis2, "ai", "pending");
                                        if (!strcmp(etype, "lead")) {
                                            char tt[220];
                                            _snprintf(tt, sizeof(tt), "核实监控线索：%s（%s）", realName, rel);
                                            tt[sizeof(tt) - 1] = 0;
                                            todos_added += SvAddTodo(case_id, aid, video_id, validEv, "ai_lead", tt, 2);
                                        }
                                        (void)outj;
                                    }
                                }
                            }
                        }
                        /* suggestions / missing_periods 合并进 extra_json */
                        {
                            cJSON* ex = NULL;
                            char* exjs = DbScalar2("SELECT COALESCE(extra_json,'') FROM surveil_analyses WHERE id=?", aid, NULL);
                            if (exjs && exjs[0]) ex = cJSON_Parse(exjs);
                            free(exjs);
                            if (!ex) ex = cJSON_CreateObject();
                            {
                                cJSON* sug = SvItem(parsed, "suggestions");
                                cJSON* mis = SvItem(parsed, "missing_periods");
                                if (sug && cJSON_IsArray(sug)) {
                                    cJSON* old = SvItem(ex, "suggestions");
                                    if (!old || !cJSON_IsArray(old)) {
                                        if (old) cJSON_DeleteItemFromObjectCaseSensitive(ex, "suggestions");
                                        old = cJSON_CreateArray();
                                        cJSON_AddItemToObject(ex, "suggestions", old);
                                    }
                                    {
                                        int si, sn = cJSON_GetArraySize(sug);
                                        for (si = 0; si < sn; si++) {
                                            cJSON* s = cJSON_GetArrayItem(sug, si);
                                            const char* stxt = cJSON_IsString(s) && s->valuestring ? s->valuestring : "";
                                            char tt[240];
                                            if (!stxt[0]) continue;
                                            cJSON_AddItemToArray(old, cJSON_CreateString(stxt));
                                            SvClip(tt, sizeof(tt), stxt, 160);
                                            {
                                                char tt2[220];
                                                _snprintf(tt2, sizeof(tt2), "监控线索待核实：%s", tt);
                                                tt2[sizeof(tt2) - 1] = 0;
                                                todos_added += SvAddTodo(case_id, aid, video_id, "", "ai_suggestion", tt2, 2);
                                            }
                                        }
                                    }
                                }
                                if (mis && cJSON_IsArray(mis)) {
                                    cJSON* old = SvItem(ex, "missing_periods");
                                    if (!old || !cJSON_IsArray(old)) {
                                        if (old) cJSON_DeleteItemFromObjectCaseSensitive(ex, "missing_periods");
                                        old = cJSON_CreateArray();
                                        cJSON_AddItemToObject(ex, "missing_periods", old);
                                    }
                                    {
                                        int si, sn = cJSON_GetArraySize(mis);
                                        for (si = 0; si < sn; si++) {
                                            cJSON* s = cJSON_GetArrayItem(mis, si);
                                            const char* stxt = cJSON_IsString(s) && s->valuestring ? s->valuestring : "";
                                            char tt[240];
                                            if (!stxt[0]) continue;
                                            cJSON_AddItemToArray(old, cJSON_CreateString(stxt));
                                            SvClip(tt, sizeof(tt), stxt, 160);
                                            {
                                                char tt2[220];
                                                _snprintf(tt2, sizeof(tt2), "调取缺失时段监控：%s", tt);
                                                tt2[sizeof(tt2) - 1] = 0;
                                                todos_added += SvAddTodo(case_id, aid, video_id, "", "missing_period", tt2, 2);
                                            }
                                        }
                                    }
                                }
                            }
                            {
                                char* njs = cJSON_PrintUnformatted(ex);
                                if (njs) {
                                    DbRun("UPDATE surveil_analyses SET extra_json=? WHERE id=?", (const char*[]){ njs, aid }, 2);
                                    free(njs);
                                }
                            }
                            cJSON_Delete(ex);
                        }
                        cJSON_Delete(parsed);
                    }
                }
            }
        }
        if (ctxJs) free(ctxJs);
        if (ctx) cJSON_Delete(ctx);
        if (outj) cJSON_Delete(outj);
        if (outbuf) free(outbuf);
    }

    /* ---------- 6. 事件/异常生成待办 ---------- */
    for (i = 0; i < nevs; i++) {
        int isHigh = (!_stricmp(evs[i].risk, "high") || !strcmp(evs[i].risk, "高"));
        int isMed = (!_stricmp(evs[i].risk, "medium") || !strcmp(evs[i].risk, "中"));
        if (isHigh || isMed || evs[i].anomaly[0]) {
            char dsc[260], tt[340];
            SvSquash(dsc, sizeof(dsc), evs[i].description, 140);
            _snprintf(tt, sizeof(tt), "核查监控事件：%s", dsc);
            tt[sizeof(tt) - 1] = 0;
            todos_added += SvAddTodo(case_id, aid, video_id, evs[i].id, "event", tt, isHigh ? 1 : 2);
        }
    }
    /* 无车牌但有车辆时给出核查提醒 */
    if (nplates == 0) {
        /* 若摘要/关键词提示有车辆却无可读车牌，提示人工核看关键帧 */
        if (strstr(asummary, "车辆") || strstr(asummary, "轿车") || strstr(asummary, "面包车") || strstr(asummary, "电动车")) {
            todos_added += SvAddTodo(case_id, aid, video_id, "", "note", "监控画面疑似出现车辆但未读出车牌，建议人工放大关键帧核看车牌", 2);
        }
    }

    /* ---------- 7. 主动推送事件 ---------- */
    {
        cJSON* pl = cJSON_CreateObject();
        cJSON* pls = cJSON_CreateArray();
        char* js;
        int pi;
        cJSON_AddStringToObject(pl, "case_id", case_id);
        cJSON_AddStringToObject(pl, "analysis_id", aid);
        cJSON_AddStringToObject(pl, "video_id", video_id ? video_id : "");
        cJSON_AddStringToObject(pl, "video_name", aname);
        {
            char sc[600];
            SvClip(sc, sizeof(sc), asummary, 300);
            cJSON_AddStringToObject(pl, "summary", sc);
        }
        cJSON_AddStringToObject(pl, "risk_level", arisk);
        cJSON_AddNumberToObject(pl, "events", nevs);
        cJSON_AddNumberToObject(pl, "links_added", links_added);
        cJSON_AddNumberToObject(pl, "todos_added", todos_added);
        cJSON_AddStringToObject(pl, "evidence_id", aevid);
        for (pi = 0; pi < nplates; pi++) if (plates[pi].plate_no[0]) cJSON_AddItemToArray(pls, cJSON_CreateString(plates[pi].plate_no));
        cJSON_AddItemToObject(pl, "plates", pls);
        js = cJSON_PrintUnformatted(pl);
        cJSON_Delete(pl);
        if (js) {
            AgentApiPushEvent("surveil.analysis.done", js);
            free(js);
        }
    }

    free(evs);
    free(plates);
    if (rp) free(rp);
    if (re) free(re);
    if (ra) free(ra);
    if (brief) free(brief);
}

static void SvEventTextForMatch(const SvEvRow* r, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!r) return;
    _snprintf(out, (size_t)cap, "%s %s %s %s %s %s", r->description, r->location, r->anomaly, r->visible_text, r->tags, r->occurred_at);
    out[cap - 1] = 0;
}

static char* SvInsertFrameRow(const char* aid, const char* case_id, int idx, double sec, const char* file_path,
                              const char* rel_path, const char* reason, int w, int h, const char* ai_json,
                              const char* sha256, const char* info_json, const char* forcedId) {
    char id[96], now[32], sb[32], ib[16], wb[16], hb[16];
    NowStr(now, sizeof(now));
    if (forcedId && forcedId[0]) SvCopy(id, sizeof(id), forcedId); else NewId("svf", id, sizeof(id));
    _snprintf(sb, sizeof(sb), "%.3f", sec);
    _snprintf(ib, sizeof(ib), "%d", idx);
    _snprintf(wb, sizeof(wb), "%d", w);
    _snprintf(hb, sizeof(hb), "%d", h);
    {
        const char* ps[14];
        ps[0] = id; ps[1] = aid; ps[2] = case_id ? case_id : ""; ps[3] = ib; ps[4] = sb;
        ps[5] = file_path ? file_path : ""; ps[6] = rel_path ? rel_path : ""; ps[7] = reason ? reason : "";
        ps[8] = wb; ps[9] = hb; ps[10] = ai_json ? ai_json : "";
        ps[11] = sha256 ? sha256 : ""; ps[12] = info_json ? info_json : ""; ps[13] = now;
        DbRun("INSERT INTO surveil_frames(id,analysis_id,case_id,idx,sec,file_path,rel_path,reason,width,height,ai_json,sha256,info_json,created_at)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 14);
    }
    return _strdup(id);
}
static void SvUpdateVideoMeta(const char* vid, const SvMeta* meta, const char* nameUtf8) {
    char dur[32], fpsb[32], wid[16], hei[16], fcn[16], szb[24], now[32];
    const char* ps[15];
    if (!meta || !vid || !vid[0]) return;
    NowStr(now, sizeof(now));
    _snprintf(dur, sizeof(dur), "%.3f", meta->duration);
    _snprintf(fpsb, sizeof(fpsb), "%.3f", meta->fps);
    _snprintf(wid, sizeof(wid), "%d", meta->width);
    _snprintf(hei, sizeof(hei), "%d", meta->height);
    _snprintf(fcn, sizeof(fcn), "%d", meta->frame_count);
    _snprintf(szb, sizeof(szb), "%lld", meta->size_bytes);
    ps[0] = nameUtf8 && nameUtf8[0] ? nameUtf8 : meta->name;
    ps[1] = meta->sha256; ps[2] = dur; ps[3] = fpsb; ps[4] = wid; ps[5] = hei; ps[6] = meta->codec;
    ps[7] = fcn; ps[8] = szb; ps[9] = "imported"; ps[10] = now; ps[11] = vid;
    DbRun("UPDATE surveil_videos SET name=?,sha256=?,duration=?,fps=?,width=?,height=?,codec=?,frame_count=?,size_bytes=?,status=?,updated_at=? WHERE id=?", ps, 12);
    DbRun("UPDATE surveil_analyses SET video_name=COALESCE(NULLIF(?,''),video_name),sha256=?,duration=?,fps=?,width=?,height=?,codec=?,frame_count=?,size_bytes=? WHERE video_id=?",
          (const char*[]){ nameUtf8 && nameUtf8[0] ? nameUtf8 : meta->name, meta->sha256, dur, fpsb, wid, hei, meta->codec, fcn, szb, vid }, 10);
    (void)ps;
}

static void SvRunJobLocal(SvJob* j);
static void SvRunJobRemote(SvJob* j);
static void SvRunJob(void* pv) {
    SvJob* j = (SvJob*)pv;
    if (!j) return;
    SvSlotAcquire(); /* 全局并发上限 2：批量队列避免触发视觉 API 限流 */
#ifdef XIZHAO_OHOS
    /* 鸿蒙端默认本机完成抽帧+视觉分析+聚合关联（与桌面一致）；仅当调用方显式指定协同桌面地址时走远程协同 */
    if (j->peer[0]) SvRunJobRemote(j);
    else SvRunJobLocal(j);
#else
    SvRunJobLocal(j);
#endif
    SvSlotRelease();
    free(j);
}
#ifdef XIZHAO_OHOS
static void* SvTramp(void* pv) { SvRunJob(pv); return NULL; }
static void SvSpawn(SvJob* j) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, SvTramp, (void*)j) != 0) SvRunJob(j);
    pthread_attr_destroy(&a);
}
#else
static DWORD WINAPI SvTramp(LPVOID pv) { SvRunJob(pv); return 0; }
static void SvSpawn(SvJob* j) {
    HANDLE h = CreateThread(NULL, 0, SvTramp, (void*)j, 0, NULL);
    if (h) CloseHandle(h); else SvRunJob(j);
}
#endif

static void SvRunJobLocal(SvJob* j) {
    const char* aid = j->analysis_id;
    const char* case_id = j->case_id;
    const char* vid = j->video_id;
    wchar_t framesDirW[MAX_PATH * 2], outJsonW[MAX_PATH * 2], fpathW[MAX_PATH * 2], anDirW[MAX_PATH * 2];
    char relBase[256];
    char err[512] = "";
    cJSON* ext = NULL;
    cJSON* metaJ = NULL;
    cJSON* framesArr = NULL;
    SvMeta meta;
    SvFrameData* fd = NULL;
    int nf = 0, i, okFrames = 0;
    char* aggRaw = NULL;
    cJSON* agg = NULL;
    char* caseBrief = NULL;
    char engine[64] = "vision";
    char llmErr[300] = "";

    memset(&meta, 0, sizeof(meta));
    {
        char* wtmp = U82W_Alloc(aid);
        if (wtmp) {
            _snwprintf(anDirW, MAX_PATH * 2, L"%s\\surveil\\%s", g_dataDir, (wchar_t*)wtmp);
            free(wtmp);
        } else anDirW[0] = 0;
    }
    anDirW[MAX_PATH * 2 - 1] = 0;
    _snwprintf(framesDirW, MAX_PATH * 2, L"%s\\frames", anDirW);
    framesDirW[MAX_PATH * 2 - 1] = 0;
    _snwprintf(outJsonW, MAX_PATH * 2, L"%s\\extract.json", anDirW);
    outJsonW[MAX_PATH * 2 - 1] = 0;

    if (SvCancelled(aid)) { SvFinishCancelled(aid, j->user); return; }
    SvSetProg(aid, "running", "extract", 0.05, NULL);
    SvMkDirsW(framesDirW);
    ext = SvRunPythonExtract(j->file_path, outJsonW, framesDirW, j->max_frames, 1024, 0, err, sizeof(err));
    if (!ext) {
        SvFinishFail(aid, j->user, err[0] ? err : "视频解析失败");
        return;
    }
    metaJ = SvItem(ext, "meta");
    SvParseMetaJson(metaJ, &meta);
    if (j->name[0]) SvCopy(meta.name, sizeof(meta.name), j->name);
    SvUpdateVideoMeta(vid, &meta, j->name[0] ? j->name : NULL);

    framesArr = SvItem(ext, "frames");
    nf = (framesArr && cJSON_IsArray(framesArr)) ? cJSON_GetArraySize(framesArr) : 0;
    if (nf <= 0) {
        cJSON_Delete(ext);
        SvFinishFail(aid, j->user, "视频抽帧结果为空，无法继续分析");
        return;
    }
    if (nf > 12) nf = 12;
    fd = (SvFrameData*)calloc((size_t)nf, sizeof(SvFrameData));
    if (!fd) {
        cJSON_Delete(ext);
        SvFinishFail(aid, j->user, "内存不足");
        return;
    }
    _snprintf(relBase, sizeof(relBase), "surveil/%s/frames", aid);
    for (i = 0; i < nf; i++) {
        cJSON* fr = cJSON_GetArrayItem(framesArr, i);
        const char* name = SvJStr(fr, "name");
        const char* fpath = SvJStr(fr, "path");
        char absU8[1536] = "";
        SvFrameData* f = &fd[i];
        f->idx = (int)SvJNum(fr, "idx", 0);
        f->sec = SvJNum(fr, "sec", 0);
        f->width = (int)SvJNum(fr, "w", 0);
        f->height = (int)SvJNum(fr, "h", 0);
        SvCopy(f->reason, sizeof(f->reason), SvJStr(fr, "reason"));
        if (!f->reason[0]) SvCopy(f->reason, sizeof(f->reason), "uniform");
        if (fpath[0]) {
            wchar_t* wv = (wchar_t*)U82W_Alloc(fpath);
            if (wv) { _snwprintf(fpathW, MAX_PATH * 2, L"%s", wv); free(wv); } else fpathW[0] = 0;
        } else fpathW[0] = 0;
        if (!SvExistsW(fpathW)) {
            wchar_t nameW[512];
            MultiByteToWideChar(CP_UTF8, 0, name, -1, nameW, 512);
            _snwprintf(fpathW, MAX_PATH * 2, L"%s\\%s", framesDirW, nameW);
        }
        if (!SvExistsW(fpathW)) continue;
        {
            char* u8 = W2U8_Alloc(fpathW);
            SvCopy(absU8, sizeof(absU8), u8 ? u8 : "");
            if (u8) free(u8);
        }
        SvCopy(f->file_path, sizeof(f->file_path), absU8);
        _snprintf(f->rel_path, sizeof(f->rel_path), "%s/%s", relBase, name[0] ? name : "frame.jpg");
        SvCopy(f->sha256, sizeof(f->sha256), SvJStr(fr, "sha256"));
        {
            cJSON* ijo = cJSON_CreateObject();
            if (ijo) {
                char* ijs;
                cJSON_AddNumberToObject(ijo, "motion", SvJNum(fr, "motion", 0));
                cJSON_AddNumberToObject(ijo, "flow", SvJNum(fr, "flow", 0));
                cJSON_AddNumberToObject(ijo, "sharpness", SvJNum(fr, "sharpness", 0));
                cJSON_AddNumberToObject(ijo, "brightness", SvJNum(fr, "brightness", 0));
                cJSON_AddNumberToObject(ijo, "info", SvJNum(fr, "info", 0));
                ijs = cJSON_PrintUnformatted(ijo);
                if (ijs) {
                    SvCopy(f->info_json, sizeof(f->info_json), ijs);
                    free(ijs);
                }
                cJSON_Delete(ijo);
            }
        }
        f->id[0] = 0;
        {
            char* fid = SvInsertFrameRow(aid, case_id, f->idx, f->sec, f->file_path, f->rel_path, f->reason, f->width, f->height, "", f->sha256, f->info_json, NULL);
            if (fid) { SvCopy(f->id, sizeof(f->id), fid); free(fid); }
        }
    }

    cJSON* quality = NULL;
    cJSON* sheetsJ = NULL;
    cJSON* timeline = NULL;
    int visionCalls = 0, ocrCalls = 0, visionCached = 0, gridSheets = 0;
    {
        cJSON* qj = SvItem(ext, "quality");
        if (qj && cJSON_IsObject(qj)) quality = cJSON_Duplicate(qj, 1);
        sheetsJ = SvItem(ext, "sheets");
    }
    if (SvCancelled(aid)) {
        if (quality) cJSON_Delete(quality);
        cJSON_Delete(ext);
        SvFinishCancelled(aid, j->user);
        return;
    }
    SvSetStage(aid, "vision", 0.12);
    {
        char* vout = (char*)malloc(131072);
        char verr[512];
        if (vout) {
            /* A. 拼图网格单次视觉分析（>=3 帧且存在拼图）：一次调用返回多格结构化结果 */
            if (sheetsJ && cJSON_IsArray(sheetsJ) && nf >= 3) {
                int sn = cJSON_GetArraySize(sheetsJ), si;
                SvSetStage(aid, "vision_grid", 0.12);
                for (si = 0; si < sn; si++) {
                    cJSON* sh = cJSON_GetArrayItem(sheetsJ, si);
                    const char* shpath = SvJStr(sh, "path");
                    int start = (int)SvJNum(sh, "start", 0);
                    int count = (int)SvJNum(sh, "count", 0);
                    char* wu = U82W_Alloc(shpath);
                    wchar_t wf[2048];
                    if (!wu || count <= 0) { if (wu) free(wu); continue; }
                    _snwprintf(wf, 2048, L"%s", (wchar_t*)wu);
                    free(wu);
                    if (SvCancelled(aid)) break;
                    {
                        int pre = 0, q;
                        for (q = 0; q < count; q++) {
                            int fi = start + q;
                            char* cj;
                            if (fi < 0 || fi >= nf) continue;
                            if (fd[fi].ai) { pre++; continue; }
                            cj = SvCacheGet(fd[fi].sha256, "surveil");
                            if (cj && cj[0]) {
                                cJSON* pj = SvExtractJsonObj(cj);
                                if (pj) {
                                    cJSON_AddBoolToObject(pj, "_cached", 1);
                                    fd[fi].ai = pj;
                                    fd[fi].ai_raw = cj;
                                    cj = NULL;
                                    fd[fi].cached = 1;
                                    visionCached++;
                                    okFrames++;
                                    pre++;
                                }
                            }
                            if (cj) free(cj);
                        }
                        if (pre >= count) {
                            SvSetStage(aid, "vision_grid", 0.12 + 0.50 * (double)(si + 1) / (double)(sn > 0 ? sn : 1));
                            continue;
                        }
                    }
                    vout[0] = 0; verr[0] = 0;
                    visionCalls++;
                    if (SvVisionCallFile(wf, "surveil_grid", vout, 131072, verr, sizeof(verr))) {
                        cJSON* gj = SvExtractJsonObj(vout);
                        cJSON* gframes = gj ? SvItem(gj, "frames") : NULL;
                        int got = 0;
                        if (gframes && cJSON_IsArray(gframes)) {
                            int gn = cJSON_GetArraySize(gframes), gi;
                            for (gi = 0; gi < gn; gi++) {
                                cJSON* cell = cJSON_GetArrayItem(gframes, gi);
                                int cellno = (int)SvJNum(cell, "cell", gi + 1);
                                int local = cellno - 1;
                                int fi;
                                if (local < 0 || local >= count) local = gi;
                                if (local < 0 || local >= count) continue;
                                fi = start + local;
                                if (fi < 0 || fi >= nf || fd[fi].ai) continue;
                                {
                                    cJSON* dup = cJSON_Duplicate(cell, 1);
                                    if (!dup) continue;
                                    cJSON_DeleteItemFromObjectCaseSensitive(dup, "cell");
                                    cJSON_AddBoolToObject(dup, "_from_grid", 1);
                                    fd[fi].ai = dup;
                                    fd[fi].ai_raw = _strdup(vout);
                                    if (fd[fi].sha256[0]) {
                                        char* cjs = cJSON_PrintUnformatted(dup);
                                        if (cjs) { SvCachePut(fd[fi].sha256, "surveil", cjs); free(cjs); }
                                    }
                                    got++;
                                }
                            }
                        }
                        if (got > 0) { gridSheets++; okFrames += got; }
                        if (gj) cJSON_Delete(gj);
                    }
                    SvSetStage(aid, "vision_grid", 0.12 + 0.50 * (double)(si + 1) / (double)(sn > 0 ? sn : 1));
                }
                for (i = 0; i < nf; i++) {
                    if (fd[i].ai && fd[i].id[0]) {
                        char* aijs = cJSON_PrintUnformatted(fd[i].ai);
                        if (aijs) { DbRun("UPDATE surveil_frames SET ai_json=? WHERE id=?", (const char*[]){ aijs, fd[i].id }, 2); free(aijs); }
                    }
                }
                SvSetStage(aid, "vision", 0.62);
            }
            /* B. 未被网格覆盖的帧：帧级缓存优先，未命中再调用视觉模型 */
            for (i = 0; i < nf; i++) {
                SvFrameData* f = &fd[i];
                wchar_t wf[2048];
                char* wu;
                double pr;
                if (f->ai) continue;
                if (SvCancelled(aid)) break;
                {
                    char* cj = SvCacheGet(f->sha256, "surveil");
                    if (cj && cj[0]) {
                        cJSON* parsed = SvExtractJsonObj(cj);
                        if (parsed) {
                            cJSON_AddBoolToObject(parsed, "_cached", 1);
                            f->ai = parsed;
                            f->ai_raw = cj;
                            cj = NULL;
                            f->cached = 1;
                            visionCached++;
                            okFrames++;
                        }
                    }
                    if (cj) free(cj);
                    if (f->ai) {
                        if (f->id[0]) {
                            char* aijs = cJSON_PrintUnformatted(f->ai);
                            if (aijs) { DbRun("UPDATE surveil_frames SET ai_json=? WHERE id=?", (const char*[]){ aijs, f->id }, 2); free(aijs); }
                        }
                        pr = 0.12 + 0.58 * (double)(i + 1) / (double)(nf > 0 ? nf : 1);
                        SvSetStage(aid, "vision", pr);
                        continue;
                    }
                }
                wu = U82W_Alloc(f->file_path);
                if (!wu) continue;
                _snwprintf(wf, 2048, L"%s", (wchar_t*)wu);
                free(wu);
                vout[0] = 0; verr[0] = 0;
                visionCalls++;
                if (SvVisionCallFile(wf, "surveil", vout, 131072, verr, sizeof(verr))) {
                    cJSON* pj = SvExtractJsonObj(vout);
                    f->ai_raw = _strdup(vout);
                    if (pj) {
                        f->ai = pj;
                        okFrames++;
                        SvCachePut(f->sha256, "surveil", vout);
                    } else {
                        _snprintf(f->ai_err, sizeof(f->ai_err), "AI 输出非合法 JSON：%.200s", vout);
                    }
                } else {
                    _snprintf(f->ai_err, sizeof(f->ai_err), "%s", verr[0] ? verr : "视觉分析失败");
                }
                if (f->id[0]) {
                    char* aijs = f->ai ? cJSON_PrintUnformatted(f->ai) : NULL;
                    if (aijs) {
                        DbRun("UPDATE surveil_frames SET ai_json=? WHERE id=?", (const char*[]){ aijs, f->id }, 2);
                        free(aijs);
                    } else if (f->ai_err[0]) {
                        cJSON* ej = cJSON_CreateObject();
                        char* ejs;
                        cJSON_AddStringToObject(ej, "_error", f->ai_err);
                        ejs = cJSON_PrintUnformatted(ej);
                        cJSON_Delete(ej);
                        if (ejs) { DbRun("UPDATE surveil_frames SET ai_json=? WHERE id=?", (const char*[]){ ejs, f->id }, 2); free(ejs); }
                    }
                }
                pr = 0.12 + 0.58 * (double)(i + 1) / (double)(nf > 0 ? nf : 1);
                SvSetStage(aid, "vision", pr);
            }
            free(vout);
        }
    }
    if (SvCancelled(aid)) {
        for (i = 0; i < nf; i++) { if (fd[i].ai) cJSON_Delete(fd[i].ai); if (fd[i].ai_raw) free(fd[i].ai_raw); }
        free(fd);
        if (quality) cJSON_Delete(quality);
        cJSON_Delete(ext);
        SvFinishCancelled(aid, j->user);
        return;
    }
    if (okFrames == 0) {
        char emsg[600];
        char firstErr[300] = "";
        for (i = 0; i < nf; i++) if (fd[i].ai_err[0]) { SvCopy(firstErr, sizeof(firstErr), fd[i].ai_err); break; }
        _snprintf(emsg, sizeof(emsg), "视觉 AI 分析全部失败：%s（请检查视觉服务配置与网络）", firstErr[0] ? firstErr : "未知错误");
        emsg[sizeof(emsg) - 1] = 0;
        for (i = 0; i < nf; i++) { if (fd[i].ai) cJSON_Delete(fd[i].ai); if (fd[i].ai_raw) free(fd[i].ai_raw); }
        free(fd);
        if (quality) cJSON_Delete(quality);
        cJSON_Delete(ext);
        SvFinishFail(aid, j->user, emsg);
        return;
    }

    /* C. 首/末帧 OCR（用于 OSD 时间戳/绝对时间轴与时间跳变检测，命中缓存不重复调用） */
    SvSetStage(aid, "ocr", 0.71);
    {
        int oi;
        for (oi = 0; oi < 2; oi++) {
            int fi = (oi == 0) ? 0 : (nf - 1);
            SvFrameData* f;
            if (oi == 1 && fi == 0) continue;
            f = &fd[fi];
            if (!f->file_path[0]) continue;
            {
                char* ctext = SvCacheGet(f->sha256, "ocr");
                if (ctext && ctext[0]) {
                    SvClip(f->ocr, sizeof(f->ocr), ctext, sizeof(f->ocr) - 1);
                    free(ctext);
                } else {
                    char ocrbuf[8192];
                    char oerr[256] = "";
                    wchar_t wf[2048];
                    char* wu;
                    if (ctext) free(ctext);
                    ocrbuf[0] = 0;
                    if (SvCancelled(aid)) break;
                    wu = U82W_Alloc(f->file_path);
                    if (!wu) continue;
                    _snwprintf(wf, 2048, L"%s", (wchar_t*)wu);
                    free(wu);
                    ocrCalls++;
                    if (SvVisionCallFile(wf, "ocr", ocrbuf, (int)sizeof(ocrbuf) - 1, oerr, sizeof(oerr)) && ocrbuf[0]) {
                        SvClip(f->ocr, sizeof(f->ocr), ocrbuf, sizeof(f->ocr) - 1);
                        SvCachePut(f->sha256, "ocr", ocrbuf);
                    }
                }
            }
            if (f->ocr[0] && f->ai) {
                cJSON* curOcr = SvItem(f->ai, "_ocr_text");
                if (!curOcr || !cJSON_IsString(curOcr) || strcmp(curOcr->valuestring, f->ocr) != 0)
                    SvJsonSet(f->ai, "_ocr_text", cJSON_CreateString(f->ocr));
            }
        }
    }

    /* D. 构建 OSD 绝对时间轴（首/末帧 OSD 一致性、跳变检测、容器时间交叉参考） */
    timeline = cJSON_CreateObject();
    {
        char iso0[32] = "", iso1[32] = "", src[24] = "none";
        char tc0[256] = "", tc1[256] = "";
        time_t t0 = 0, t1 = 0;
        double s0 = fd[0].sec, s1 = fd[nf - 1].sec, osdStartEpoch = 0;
        int consistent = 0, haveJump = 0;
        double jump = 0;
        if (SvOsdExtract(fd[0].ocr, iso0, sizeof(iso0))) SvCopy(src, sizeof(src), "ocr");
        else if (fd[0].ai) {
            SvJText(fd[0].ai, "time_cue", tc0, sizeof(tc0));
            if (SvOsdExtract(tc0, iso0, sizeof(iso0))) SvCopy(src, sizeof(src), "ai_time_cue");
        }
        if (!iso0[0] && nf > 1 && fd[nf - 1].ai) {
            SvJText(fd[nf - 1].ai, "time_cue", tc1, sizeof(tc1));
            if (SvOsdExtract(tc1, iso0, sizeof(iso0))) { SvCopy(src, sizeof(src), "ai_time_cue_last"); s0 = s1; }
        }
        if (nf > 1) {
            if (!SvOsdExtract(fd[nf - 1].ocr, iso1, sizeof(iso1))) {
                if (fd[nf - 1].ai) {
                    if (!tc1[0]) SvJText(fd[nf - 1].ai, "time_cue", tc1, sizeof(tc1));
                    SvOsdExtract(tc1, iso1, sizeof(iso1));
                }
            }
        }
        if (iso0[0]) t0 = SvParseTime(iso0);
        if (iso1[0]) t1 = SvParseTime(iso1);
        if (t0 > 0) {
            osdStartEpoch = (double)t0 - s0;
            if (t1 > 0 && nf > 1) {
                double measured = difftime(t1, t0);
                double expected = s1 - s0;
                double tol = 2.0;
                jump = measured - expected;
                if (expected * 0.05 > tol) tol = expected * 0.05;
                if (jump < -tol || jump > tol) haveJump = 1; else consistent = 1;
            }
        }
        cJSON_AddBoolToObject(timeline, "osd_present", t0 > 0 ? 1 : 0);
        cJSON_AddStringToObject(timeline, "osd_source", src);
        cJSON_AddStringToObject(timeline, "osd_start", iso0);
        cJSON_AddStringToObject(timeline, "osd_last", iso1);
        cJSON_AddNumberToObject(timeline, "osd_start_epoch", osdStartEpoch);
        cJSON_AddBoolToObject(timeline, "osd_consistent", consistent ? 1 : 0);
        cJSON_AddBoolToObject(timeline, "osd_time_jump", haveJump ? 1 : 0);
        cJSON_AddNumberToObject(timeline, "osd_jump_sec", floor(jump * 100.0 + (jump >= 0 ? 0.5 : -0.5)) / 100.0);
        cJSON_AddStringToObject(timeline, "osd_anchor", (t0 > 0 && t1 > 0) ? "first_last" : (t0 > 0 ? "single" : "none"));
        cJSON_AddStringToObject(timeline, "container_created_at", meta.container_created_at);
        cJSON_AddStringToObject(timeline, "container_brand", meta.container_brand);
        if (t0 > 0 && meta.container_created_at[0]) {
            time_t tc = SvParseTime(meta.container_created_at);
            if (tc > 0) {
                double offSec = difftime(t0, tc);
                cJSON_AddNumberToObject(timeline, "container_offset_sec", offSec);
                if (offSec > 86400 || offSec < -86400) {
                    cJSON* flg = cJSON_CreateObject();
                    cJSON_AddStringToObject(flg, "code", "container_time_diff");
                    cJSON_AddNumberToObject(flg, "offset_minutes", floor(offSec / 60.0 + 0.5));
                    if (!SvItem(timeline, "flags")) cJSON_AddItemToObject(timeline, "flags", cJSON_CreateArray());
                    cJSON_AddItemToArray(SvItem(timeline, "flags"), flg);
                }
            }
        }
        {
            cJSON* tflags;
            if (!SvItem(timeline, "flags")) cJSON_AddItemToObject(timeline, "flags", cJSON_CreateArray());
            tflags = SvItem(timeline, "flags");
            if (!(t0 > 0)) cJSON_AddItemToArray(tflags, cJSON_CreateString("osd_missing"));
            else {
                if (t1 > 0 && nf > 1 && haveJump) {
                    cJSON* f2 = cJSON_CreateObject();
                    cJSON_AddStringToObject(f2, "code", "osd_time_jump");
                    cJSON_AddNumberToObject(f2, "jump_sec", floor(jump * 100.0 + 0.5) / 100.0);
                    cJSON_AddItemToArray(tflags, f2);
                }
                if (t1 > 0 && nf > 1 && consistent) cJSON_AddItemToArray(tflags, cJSON_CreateString("osd_consistent"));
            }
        }
        {
            cJSON* ft = cJSON_CreateArray();
            int k;
            for (k = 0; k < nf; k++) {
                cJSON* fo = cJSON_CreateObject();
                char absT[32] = "";
                cJSON_AddNumberToObject(fo, "frame_no", k);
                cJSON_AddNumberToObject(fo, "idx", fd[k].idx);
                cJSON_AddNumberToObject(fo, "sec", fd[k].sec);
                SvAbsFromTimeline(timeline, fd[k].sec, absT, sizeof(absT));
                cJSON_AddStringToObject(fo, "abs_time", absT);
                cJSON_AddItemToArray(ft, fo);
            }
            cJSON_AddItemToObject(timeline, "frame_times", ft);
        }
    }

    /* 聚合：优先大模型，失败使用规则聚合（基于真实逐帧结果） */
    SvSetStage(aid, "aggregate", 0.76);
    if (!j->no_link && case_id[0]) caseBrief = SvCaseBrief(case_id);
    {
        char noteBuf[1600];
        char qflags[256] = "";
        cJSON* qf = quality ? SvItem(quality, "flags") : NULL;
        if (qf && cJSON_IsArray(qf)) {
            int k, qn = cJSON_GetArraySize(qf);
            for (k = 0; k < qn; k++) {
                cJSON* it = cJSON_GetArrayItem(qf, k);
                const char* code = cJSON_IsObject(it) ? SvJStr(it, "code") : (cJSON_IsString(it) ? it->valuestring : "");
                if (code && code[0]) {
                    if (qflags[0]) strncat(qflags, ",", sizeof(qflags) - strlen(qflags) - 1);
                    strncat(qflags, code, sizeof(qflags) - strlen(qflags) - 1);
                }
            }
        }
        _snprintf(noteBuf, sizeof(noteBuf),
                  "画质评分=%.0f/100；画质标记=[%s]；OSD时间轴起=%s（来源=%s，首末一致=%s，时间跳变=%s）；"
                  "请把连续相同活动合并为事件并给出 evidence_frames（frame_no）；低质/夜间/模糊/多人遮挡时降低 confidence 并在 tags 写“建议人工复核”。",
                  quality ? SvJNum(quality, "score", 100) : 100.0, qflags,
                  SvJStr(timeline, "osd_start"), SvJStr(timeline, "osd_source"),
                  SvJBool(timeline, "osd_consistent", 0) ? "是" : "未校验",
                  SvJBool(timeline, "osd_time_jump", 0) ? "疑似跳变" : "无");
        noteBuf[sizeof(noteBuf) - 1] = 0;
        {
            char* prompt = SvBuildAggPrompt(meta.name, &meta, caseBrief, fd, nf, noteBuf);
            char* aout = (char*)malloc(131072);
            char aerr[256] = "";
            if (prompt && aout) {
                aout[0] = 0;
                if (AiJsonSimpleMax((char*)SvAggSystemPrompt(), prompt, 4096, aout, 131072, aerr, sizeof(aerr))) {
                    cJSON* parsed = SvExtractJsonObj(aout);
                    if (parsed && cJSON_IsObject(parsed)) {
                        agg = parsed;
                        SvCopy(engine, sizeof(engine), "vision+deepseek");
                    } else {
                        SvCopy(llmErr, sizeof(llmErr), "AI 聚合输出不是合法完整 JSON（可能被截断）");
                    }
                    aggRaw = _strdup(aout);
                } else {
                    SvCopy(llmErr, sizeof(llmErr), aerr[0] ? aerr : "AI 聚合请求失败");
                }
            }
            if (!agg) {
                if (!aggRaw) aggRaw = _strdup(llmErr);
                agg = SvRuleAggregate(fd, nf, &meta);
                SvCopy(engine, sizeof(engine), "vision+rule");
            }
            if (prompt) free(prompt);
            if (aout) free(aout);
        }
    }
    if (caseBrief) free(caseBrief);
    if (agg) {
        cJSON* extraBase = cJSON_CreateObject();
        char* fullRaw = NULL;
        SvPostProcessAgg(agg, quality, timeline, &meta, fd, nf);
        if (extraBase) {
            if (quality) cJSON_AddItemToObject(extraBase, "quality", cJSON_Duplicate(quality, 1));
            if (timeline) cJSON_AddItemToObject(extraBase, "timeline", cJSON_Duplicate(timeline, 1));
            cJSON_AddStringToObject(extraBase, "mesh_mode", gridSheets > 0 ? (gridSheets * 6 >= nf ? "grid" : "mixed") : "frame");
            cJSON_AddNumberToObject(extraBase, "vision_calls", visionCalls);
            cJSON_AddNumberToObject(extraBase, "vision_cached", visionCached);
            cJSON_AddNumberToObject(extraBase, "ocr_calls", ocrCalls);
            cJSON_AddNumberToObject(extraBase, "grid_sheets", gridSheets);
            cJSON_AddNumberToObject(extraBase, "frame_total", nf);
            cJSON_AddNumberToObject(extraBase, "frame_ai_ok", okFrames);
            cJSON_AddStringToObject(extraBase, "container_created_at", meta.container_created_at);
            cJSON_AddStringToObject(extraBase, "container_brand", meta.container_brand);
        }
        if (aggRaw) {
            size_t l1 = strlen(aggRaw) + 256;
            fullRaw = (char*)malloc(l1);
            if (fullRaw) _snprintf(fullRaw, l1, "%s", aggRaw);
        }
        SvPersistAgg(aid, case_id, agg, fd, nf, &meta, fullRaw ? fullRaw : (aggRaw ? aggRaw : ""), engine, llmErr, extraBase);
        if (fullRaw) free(fullRaw);
        cJSON_Delete(agg);
    }
    if (aggRaw) free(aggRaw);
    if (quality) { cJSON_Delete(quality); quality = NULL; }
    if (timeline) { cJSON_Delete(timeline); timeline = NULL; }
    /* extra_json 记录帧 AI 成功数/总数 */
    {
        char* exjs = DbScalar2("SELECT COALESCE(extra_json,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        if (exjs && exjs[0]) {
            cJSON* ex = cJSON_Parse(exjs);
            if (ex) {
                char* njs;
                SvJsonSet(ex, "frame_ai_ok", cJSON_CreateNumber(okFrames));
                SvJsonSet(ex, "frame_total", cJSON_CreateNumber(nf));
                njs = cJSON_PrintUnformatted(ex);
                if (njs) { DbRun("UPDATE surveil_analyses SET extra_json=? WHERE id=?", (const char*[]){ njs, aid }, 2); free(njs); }
                cJSON_Delete(ex);
            }
        }
        free(exjs);
    }
    for (i = 0; i < nf; i++) { if (fd[i].ai) cJSON_Delete(fd[i].ai); if (fd[i].ai_raw) free(fd[i].ai_raw); }
    free(fd);
    cJSON_Delete(ext);

    if (!j->no_link && case_id[0]) {
        SvSetStage(aid, "link", 0.93);
        SvLinkAnalysis(aid, case_id, vid, j->user);
    }
    SvFinishDone(aid, engine, j->user);
}

/* ---------------- 远程协同分析（鸿蒙端主路径；桌面端可回退） ---------------- */
static cJSON* SvPeerAction(const char* peer, const char* token, const char* act, cJSON* args, int maxBytes, char* err, int ecap) {
    char* aj = args ? cJSON_PrintUnformatted(args) : NULL;
    char* resp = SvPeerCall(peer, token, act, aj ? aj : "{}", maxBytes, NULL, err, ecap);
    cJSON* root;
    if (aj) free(aj);
    if (!resp) return NULL;
    root = cJSON_Parse(resp);
    free(resp);
    if (!root) { if (err) _snprintf(err, (size_t)ecap, "协同桌面返回非 JSON"); return NULL; }
    if (!SvJBool(root, "ok", 0)) {
        const char* msg = SvJStr(root, "message");
        if (err) _snprintf(err, (size_t)ecap, "协同桌面：%s", msg[0] ? msg : "操作失败");
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}
static void SvRunJobRemote(SvJob* j) {
    const char* aid = j->analysis_id;
    const char* case_id = j->case_id;
    const char* vid = j->video_id;
    char peer[300] = "", token[256] = "", err[512] = "";
    int st = 0;
    char upload_id[96] = "", remote_aid[96] = "", rvid[96] = "";
    wchar_t fpathW[MAX_PATH * 2], framesDirW[MAX_PATH * 2], anDirW[MAX_PATH * 2];
    char* wtmp;
    FILE* vf = NULL;
    char engine[96] = "remote";

    SvCopy(peer, sizeof(peer), j->peer[0] ? j->peer : "");
    if (!peer[0]) SvDefaultPeer(peer, sizeof(peer));
    SvTrimPeer(peer);
    AiGetSetting("sync_token", token, sizeof(token));

    SvSetProg(aid, "running", "remote_upload", 0.03, NULL);
    /* 1) 分块上传视频到协同桌面 */
    {
        cJSON* args = cJSON_CreateObject();
        char* resp;
        char* aj;
        cJSON* r;
        long long fsz = 0;
        {
            wchar_t* fw0 = (wchar_t*)U82W_Alloc(j->file_path);
            if (fw0) { fsz = SvFileSizeW(fw0); free(fw0); }
        }
        cJSON_AddStringToObject(args, "name", j->name[0] ? j->name : "video.mp4");
        cJSON_AddStringToObject(args, "case_id", "");
        cJSON_AddNumberToObject(args, "size", (double)fsz);
        aj = cJSON_PrintUnformatted(args);
        cJSON_Delete(args);
        resp = SvPeerCall(peer, token, "surveil.upload.begin", aj ? aj : "{}", 1024 * 1024, &st, err, sizeof(err));
        if (aj) free(aj);
        if (!resp) { SvFinishFail(aid, j->user, err[0] ? err : "无法连接协同桌面端（请确认桌面端在线、地址与同步令牌一致）"); return; }
        r = cJSON_Parse(resp);
        free(resp);
        if (!r || !SvJBool(r, "ok", 0)) {
            SvFinishFail(aid, j->user, (r && SvJStr(r, "message")[0]) ? SvJStr(r, "message") : "协同桌面上传初始化失败");
            if (r) cJSON_Delete(r);
            return;
        }
        SvCopy(upload_id, sizeof(upload_id), SvJStr(r, "upload_id"));
        cJSON_Delete(r);
        if (!upload_id[0]) { SvFinishFail(aid, j->user, "协同桌面未返回 upload_id"); return; }
    }
    {
        wchar_t* wf = (wchar_t*)U82W_Alloc(j->file_path);
        long long total = 0, sent = 0;
        unsigned char* chunk = (unsigned char*)malloc(300 * 1024);
        if (!wf || !chunk) { if (wf) free(wf); if (chunk) free(chunk); SvFinishFail(aid, j->user, "内存不足"); return; }
        _snwprintf(fpathW, MAX_PATH * 2, L"%s", wf);
        free(wf);
        vf = _wfopen(fpathW, L"rb");
        if (!vf) { free(chunk); SvFinishFail(aid, j->user, "读取本地视频失败"); return; }
        total = SvFileSizeW(fpathW);
        while (!feof(vf)) {
            size_t rd = fread(chunk, 1, 300 * 1024, vf);
            char* b64;
            cJSON* args;
            cJSON* r;
            char* resp;
            if (rd == 0) break;
            b64 = SvB64Encode(chunk, (int)rd);
            if (!b64) { fclose(vf); free(chunk); SvFinishFail(aid, j->user, "内存不足"); return; }
            args = cJSON_CreateObject();
            cJSON_AddStringToObject(args, "upload_id", upload_id);
            cJSON_AddStringToObject(args, "data", b64);
            {
                char* chunkAj = cJSON_PrintUnformatted(args);
                resp = SvPeerCall(peer, token, "surveil.upload.chunk", chunkAj ? chunkAj : "{}", 1024 * 1024, &st, err, sizeof(err));
                if (chunkAj) free(chunkAj);
            }
            free(b64);
            cJSON_Delete(args);
            if (!resp) { fclose(vf); free(chunk); SvFinishFail(aid, j->user, err[0] ? err : "上传视频到协同桌面失败"); return; }
            r = cJSON_Parse(resp);
            free(resp);
            if (!r || !SvJBool(r, "ok", 0)) {
                SvFinishFail(aid, j->user, (r && SvJStr(r, "message")[0]) ? SvJStr(r, "message") : "协同桌面上传分块失败");
                if (r) cJSON_Delete(r);
                fclose(vf); free(chunk); return;
            }
            cJSON_Delete(r);
            sent += (long long)rd;
            if (total > 0) SvSetStage(aid, "remote_upload", 0.03 + 0.25 * (double)sent / (double)total);
        }
        fclose(vf);
        free(chunk);
    }
    /* 2) 结束上传并启动远程分析 */
    {
        cJSON* args = cJSON_CreateObject();
        cJSON* r;
        cJSON_AddStringToObject(args, "upload_id", upload_id);
        cJSON_AddStringToObject(args, "case_id", "");
        cJSON_AddStringToObject(args, "name", j->name[0] ? j->name : "video.mp4");
        r = SvPeerAction(peer, token, "surveil.upload.end", args, 2 * 1024 * 1024, err, sizeof(err));
        cJSON_Delete(args);
        if (!r) { SvFinishFail(aid, j->user, err[0] ? err : "协同桌面导入视频失败"); return; }
        SvCopy(rvid, sizeof(rvid), SvJStr(r, "video_id"));
        if (!rvid[0]) {
            cJSON* vo = SvItem(r, "video");
            SvCopy(rvid, sizeof(rvid), SvJStr(vo, "id"));
        }
        cJSON_Delete(r);
        if (!rvid[0]) { SvFinishFail(aid, j->user, "协同桌面未返回视频ID"); return; }
    }
    SvSetStage(aid, "remote_analyze", 0.3);
    {
        cJSON* args = cJSON_CreateObject();
        cJSON* r;
        cJSON_AddStringToObject(args, "video_id", rvid);
        cJSON_AddNumberToObject(args, "max_frames", j->max_frames);
        cJSON_AddBoolToObject(args, "no_link", 1);
        r = SvPeerAction(peer, token, "surveil.analyze", args, 1024 * 1024, err, sizeof(err));
        cJSON_Delete(args);
        if (!r) { SvFinishFail(aid, j->user, err[0] ? err : "协同桌面启动分析失败"); return; }
        SvCopy(remote_aid, sizeof(remote_aid), SvJStr(r, "analysis_id"));
        if (!remote_aid[0]) {
            cJSON* an = SvItem(r, "analysis");
            SvCopy(remote_aid, sizeof(remote_aid), SvJStr(an, "id"));
        }
        cJSON_Delete(r);
        if (!remote_aid[0]) { SvFinishFail(aid, j->user, "协同桌面未返回分析ID"); return; }
    }
    /* 3) 轮询远程分析状态 */
    {
        cJSON* finalObj = NULL;
        int tries;
        for (tries = 0; tries < 240; tries++) {
            cJSON* args = cJSON_CreateObject();
            cJSON* r;
            cJSON* an;
            const char* stt;
            cJSON_AddStringToObject(args, "id", remote_aid);
            cJSON_AddBoolToObject(args, "include_ai", 1);
            cJSON_AddBoolToObject(args, "include_raw", 1);
            r = SvPeerAction(peer, token, "surveil.get", args, 16 * 1024 * 1024, err, sizeof(err));
            cJSON_Delete(args);
            if (!r) { SvFinishFail(aid, j->user, err[0] ? err : "轮询协同桌面分析失败"); return; }
            an = SvItem(r, "analysis");
            stt = SvJStr(an, "status");
            {
                double prog = SvJNum(an, "progress", 0);
                SvSetStage(aid, "remote_analyze", 0.3 + 0.6 * prog);
            }
            if (!strcmp(stt, "done")) { finalObj = r; break; }
            if (!strcmp(stt, "failed")) {
                const char* em = SvJStr(an, "error");
                SvFinishFail(aid, j->user, em[0] ? em : "协同桌面分析失败");
                cJSON_Delete(r);
                return;
            }
            cJSON_Delete(r);
            Sleep(2000);
        }
        if (!finalObj) { SvFinishFail(aid, j->user, "协同桌面分析超时"); return; }
        /* 4) 拉取证据帧并在本地保存 */
        {
            cJSON* an = SvItem(finalObj, "analysis");
            cJSON* fr = SvItem(finalObj, "frames");
            int nfr = (fr && cJSON_IsArray(fr)) ? cJSON_GetArraySize(fr) : 0;
            wchar_t* wtmp2 = (wchar_t*)U82W_Alloc(aid);
            if (wtmp2) { _snwprintf(anDirW, MAX_PATH * 2, L"%s\\surveil\\%s", g_dataDir, wtmp2); free(wtmp2); }
            anDirW[MAX_PATH * 2 - 1] = 0;
            _snwprintf(framesDirW, MAX_PATH * 2, L"%s\\frames", anDirW);
            framesDirW[MAX_PATH * 2 - 1] = 0;
            SvMkDirsW(framesDirW);
            {
                cJSON* segs = SvItem(finalObj, "segments");
                cJSON* evs = SvItem(finalObj, "events");
                cJSON* pls = SvItem(finalObj, "plates");
                int i;
                DbRun("DELETE FROM surveil_frames WHERE analysis_id=?", (const char*[]){ aid }, 1);
                DbRun("DELETE FROM surveil_segments WHERE analysis_id=?", (const char*[]){ aid }, 1);
                DbRun("DELETE FROM surveil_events WHERE analysis_id=?", (const char*[]){ aid }, 1);
                DbRun("DELETE FROM surveil_plates WHERE analysis_id=?", (const char*[]){ aid }, 1);
                DbRun("DELETE FROM surveil_links WHERE analysis_id=?", (const char*[]){ aid }, 1);
                for (i = 0; i < nfr; i++) {
                    cJSON* f = cJSON_GetArrayItem(fr, i);
                    int idx = (int)SvJNum(f, "idx", 0);
                    char fname[64], relp[512], absU8[1536] = "";
                    wchar_t fw[MAX_PATH * 2];
                    cJSON* args = cJSON_CreateObject();
                    cJSON* rf;
                    const char* dataUrl;
                    const char* comma;
                    unsigned char* bytes;
                    int bn = 0;
                    char* aijs = NULL;
                    cJSON* ai = SvItem(f, "ai");
                    _snprintf(fname, sizeof(fname), "frame_%02d.jpg", i);
                    {
                        wchar_t nw[64];
                        MultiByteToWideChar(CP_UTF8, 0, fname, -1, nw, 64);
                        _snwprintf(fw, MAX_PATH * 2, L"%s\\%s", framesDirW, nw);
                    }
                    fw[MAX_PATH * 2 - 1] = 0;
                    cJSON_AddStringToObject(args, "analysis_id", remote_aid);
                    cJSON_AddNumberToObject(args, "idx", idx);
                    rf = SvPeerAction(peer, token, "surveil.frame", args, 8 * 1024 * 1024, err, sizeof(err));
                    cJSON_Delete(args);
                    if (rf) {
                        dataUrl = SvJStr(rf, "data_url");
                        comma = strchr(dataUrl, ',');
                        if (comma) {
                            bytes = SvB64Decode(comma + 1, -1, &bn);
                            if (bytes && bn > 0) SvWriteAllW(fw, bytes, bn);
                            if (bytes) free(bytes);
                        }
                        cJSON_Delete(rf);
                    }
                    {
                        char* u8 = W2U8_Alloc(fw);
                        SvCopy(absU8, sizeof(absU8), u8 ? u8 : "");
                        if (u8) free(u8);
                    }
                    _snprintf(relp, sizeof(relp), "surveil/%s/frames/%s", aid, fname);
                    if (ai) aijs = cJSON_PrintUnformatted(ai);
                    {
                        cJSON* inf = SvItem(f, "info");
                        char* ijstr = NULL;
                        if (inf && cJSON_IsObject(inf)) ijstr = cJSON_PrintUnformatted(inf);
                        SvInsertFrameRow(aid, case_id, idx, SvJNum(f, "sec", 0), absU8, relp, SvJStr(f, "reason"), (int)SvJNum(f, "width", 0), (int)SvJNum(f, "height", 0), aijs ? aijs : "", SvJStr(f, "sha256"), ijstr ? ijstr : "", NULL);
                        if (ijstr) free(ijstr);
                    }
                    if (aijs) free(aijs);
                }
                if (segs && cJSON_IsArray(segs)) {
                    int n = cJSON_GetArraySize(segs);
                    for (i = 0; i < n; i++) {
                        cJSON* s = cJSON_GetArrayItem(segs, i);
                        SvInsertSegmentRow(aid, case_id, s, SvJStr(s, "id"));
                    }
                }
                if (evs && cJSON_IsArray(evs)) {
                    int n = cJSON_GetArraySize(evs);
                    for (i = 0; i < n; i++) {
                        cJSON* e = cJSON_GetArrayItem(evs, i);
                        SvInsertEventRow(aid, case_id, e, SvJStr(e, "id"));
                    }
                }
                if (pls && cJSON_IsArray(pls)) {
                    int n = cJSON_GetArraySize(pls);
                    for (i = 0; i < n; i++) {
                        cJSON* p = cJSON_GetArrayItem(pls, i);
                        SvInsertPlateRow(aid, case_id, p, SvJStr(p, "id"));
                    }
                }
            }
            /* 更新本地分析主记录（元信息/摘要/风险/关键词/extra/raw_ai/engine） */
            {
                char sbuf[2048], extra[8192], raw[60000], kw[1024];
                char rsb[16], durb[32], fpsb[32], widb[16], heib[16], fcb[16], szb[24], pmb[16], vcb[16], pcb[16];
                char eng[128];
                SvCopy(sbuf, sizeof(sbuf), SvJStr(an, "summary"));
                SvCopy(extra, sizeof(extra), SvJStr(an, "extra_json"));
                SvClip(raw, sizeof(raw), SvJStr(an, "raw_ai"), 58000);
                SvCopy(kw, sizeof(kw), SvJStr(an, "keywords"));
                _snprintf(rsb, sizeof(rsb), "%.1f", SvJNum(an, "risk_score", 0));
                _snprintf(durb, sizeof(durb), "%.3f", SvJNum(an, "duration", 0));
                _snprintf(fpsb, sizeof(fpsb), "%.3f", SvJNum(an, "fps", 0));
                _snprintf(widb, sizeof(widb), "%d", (int)SvJNum(an, "width", 0));
                _snprintf(heib, sizeof(heib), "%d", (int)SvJNum(an, "height", 0));
                _snprintf(fcb, sizeof(fcb), "%d", (int)SvJNum(an, "frame_count", 0));
                _snprintf(szb, sizeof(szb), "%.0f", SvJNum(an, "size_bytes", 0));
                _snprintf(pmb, sizeof(pmb), "%d", (int)SvJNum(an, "people_max", 0));
                _snprintf(vcb, sizeof(vcb), "%d", (int)SvJNum(an, "vehicles_count", 0));
                _snprintf(pcb, sizeof(pcb), "%d", (int)SvJNum(an, "plates_count", 0));
                _snprintf(eng, sizeof(eng), "remote+%s", SvJStr(an, "engine"));
                eng[sizeof(eng) - 1] = 0;
                SvCopy(engine, sizeof(engine), eng);
                {
                    const char* ps[20];
                    ps[0] = sbuf; ps[1] = rsb; ps[2] = SvJStr(an, "risk_level"); ps[3] = kw; ps[4] = SvJStr(an, "scene_type");
                    ps[5] = pmb; ps[6] = vcb; ps[7] = pcb; ps[8] = engine; ps[9] = extra; ps[10] = raw;
                    ps[11] = durb; ps[12] = fpsb; ps[13] = widb; ps[14] = heib; ps[15] = fcb; ps[16] = szb;
                    ps[17] = SvJStr(an, "codec"); ps[18] = SvJStr(an, "sha256"); ps[19] = aid;
                    DbRun("UPDATE surveil_analyses SET summary=?,risk_score=?,risk_level=?,keywords=?,scene_type=?,people_max=?,"
                          "vehicles_count=?,plates_count=?,engine=?,extra_json=?,raw_ai=?,duration=?,fps=?,width=?,height=?,"
                          "frame_count=?,size_bytes=?,codec=?,sha256=? WHERE id=?", ps, 20);
                }
                DbRun("UPDATE surveil_videos SET sha256=?,duration=?,fps=?,width=?,height=?,codec=?,frame_count=?,size_bytes=? WHERE id=?",
                      (const char*[]){ SvJStr(an, "sha256"), durb, fpsb, widb, heib, SvJStr(an, "codec"), fcb, szb, vid }, 9);
            }
        }
        cJSON_Delete(finalObj);
    }
    /* 5) 清理协同桌面临时分析/视频（失败不影响本地结果） */
    {
        cJSON* args = cJSON_CreateObject();
        cJSON* r;
        cJSON_AddStringToObject(args, "id", remote_aid);
        cJSON_AddBoolToObject(args, "delete_video", 1);
        r = SvPeerAction(peer, token, "surveil.delete", args, 1024 * 1024, err, sizeof(err));
        cJSON_Delete(args);
        if (r) cJSON_Delete(r);
    }
    if (!j->no_link && case_id[0]) {
        SvSetStage(aid, "link", 0.93);
        SvLinkAnalysis(aid, case_id, vid, j->user);
    }
    {
        char eng2[128];
        _snprintf(eng2, sizeof(eng2), "%s", engine);
        eng2[sizeof(eng2) - 1] = 0;
        SvFinishDone(aid, eng2, j->user);
    }
    (void)wtmp; (void)fpathW;
}

/* ================================================================== */
/* 查询组装                                                            */
/* ================================================================== */
static cJSON* SvBuildAnalysisObj(const char* aid, int includeChildren, int includeRaw, int includeFrameAi) {
    cJSON* an = NULL;
    sqlite3_stmt* st = NULL;
    char evidence_id[96] = "";
    DbLock();
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(video_id,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),"
            "COALESCE(video_name,''),COALESCE(file_path,''),COALESCE(mime,''),COALESCE(sha256,''),COALESCE(size_bytes,0),"
            "COALESCE(duration,0),COALESCE(fps,0),COALESCE(width,0),COALESCE(height,0),COALESCE(codec,''),COALESCE(frame_count,0),"
            "COALESCE(summary,''),COALESCE(risk_score,0),COALESCE(risk_level,''),COALESCE(keywords,''),COALESCE(scene_type,''),"
            "COALESCE(people_max,0),COALESCE(vehicles_count,0),COALESCE(plates_count,0),COALESCE(evidence_id,''),COALESCE(engine,''),"
            "COALESCE(error,''),COALESCE(raw_ai,''),COALESCE(extra_json,''),COALESCE(run_count,1),COALESCE(created_at,''),"
            "COALESCE(updated_at,''),COALESCE(finished_at,'') FROM surveil_analyses WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            an = cJSON_CreateObject();
            cJSON_AddStringToObject(an, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(an, "case_id", SvTxt(st, 1));
            cJSON_AddStringToObject(an, "video_id", SvTxt(st, 2));
            cJSON_AddStringToObject(an, "status", SvTxt(st, 3));
            cJSON_AddStringToObject(an, "stage", SvTxt(st, 4));
            cJSON_AddNumberToObject(an, "progress", atof(SvTxt(st, 5)));
            cJSON_AddStringToObject(an, "video_name", SvTxt(st, 6));
            cJSON_AddStringToObject(an, "file_path", SvTxt(st, 7));
            cJSON_AddStringToObject(an, "mime", SvTxt(st, 8));
            cJSON_AddStringToObject(an, "sha256", SvTxt(st, 9));
            cJSON_AddNumberToObject(an, "size_bytes", atof(SvTxt(st, 10)));
            cJSON_AddNumberToObject(an, "duration", atof(SvTxt(st, 11)));
            cJSON_AddNumberToObject(an, "fps", atof(SvTxt(st, 12)));
            cJSON_AddNumberToObject(an, "width", atoi(SvTxt(st, 13)));
            cJSON_AddNumberToObject(an, "height", atoi(SvTxt(st, 14)));
            cJSON_AddStringToObject(an, "codec", SvTxt(st, 15));
            cJSON_AddNumberToObject(an, "frame_count", atoi(SvTxt(st, 16)));
            cJSON_AddStringToObject(an, "summary", SvTxt(st, 17));
            cJSON_AddNumberToObject(an, "risk_score", atof(SvTxt(st, 18)));
            cJSON_AddStringToObject(an, "risk_level", SvTxt(st, 19));
            {
                cJSON* kws = cJSON_CreateArray();
                char kb[1024];
                char* tok;
                SvCopy(kb, sizeof(kb), SvTxt(st, 20));
                tok = strtok(kb, ",;");
                while (tok) {
                    while (*tok == ' ' || *tok == '\t') tok++;
                    if (*tok) cJSON_AddItemToArray(kws, cJSON_CreateString(tok));
                    tok = strtok(NULL, ",;");
                }
                cJSON_AddStringToObject(an, "keywords_text", SvTxt(st, 20));
                cJSON_AddItemToObject(an, "keywords", kws);
            }
            cJSON_AddStringToObject(an, "scene_type", SvTxt(st, 21));
            cJSON_AddNumberToObject(an, "people_max", atoi(SvTxt(st, 22)));
            cJSON_AddNumberToObject(an, "vehicles_count", atoi(SvTxt(st, 23)));
            cJSON_AddNumberToObject(an, "plates_count", atoi(SvTxt(st, 24)));
            SvCopy(evidence_id, sizeof(evidence_id), SvTxt(st, 25));
            cJSON_AddStringToObject(an, "evidence_id", evidence_id);
            cJSON_AddStringToObject(an, "engine", SvTxt(st, 26));
            cJSON_AddStringToObject(an, "error", SvTxt(st, 27));
            if (includeRaw) cJSON_AddStringToObject(an, "raw_ai", SvTxt(st, 28));
            {
                cJSON* ex = NULL;
                const char* exs = SvTxt(st, 29);
                if (exs && exs[0]) ex = cJSON_Parse(exs);
                if (ex && cJSON_IsObject(ex)) cJSON_AddItemToObject(an, "extra", ex);
                else { if (ex) cJSON_Delete(ex); cJSON_AddItemToObject(an, "extra", cJSON_CreateObject()); }
            }
            cJSON_AddNumberToObject(an, "run_count", atoi(SvTxt(st, 30)));
            cJSON_AddStringToObject(an, "created_at", SvTxt(st, 31));
            cJSON_AddStringToObject(an, "updated_at", SvTxt(st, 32));
            cJSON_AddStringToObject(an, "finished_at", SvTxt(st, 33));
        }
    }
    S.finalize(st);
    DbUnlock();
    if (!an) return NULL;
    if (!includeChildren) return an;
    /* frames */
    {
        cJSON* arr = cJSON_CreateArray();
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(idx,0),COALESCE(sec,0),COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(reason,''),"
                               "COALESCE(width,0),COALESCE(height,0),COALESCE(ai_json,''),COALESCE(sha256,''),COALESCE(info_json,'') FROM surveil_frames WHERE analysis_id=? ORDER BY sec,idx", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddNumberToObject(o, "idx", atoi(SvTxt(st, 1)));
                cJSON_AddNumberToObject(o, "sec", atof(SvTxt(st, 2)));
                cJSON_AddStringToObject(o, "file_path", SvTxt(st, 3));
                cJSON_AddStringToObject(o, "rel_path", SvTxt(st, 4));
                cJSON_AddStringToObject(o, "reason", SvTxt(st, 5));
                cJSON_AddNumberToObject(o, "width", atoi(SvTxt(st, 6)));
                cJSON_AddNumberToObject(o, "height", atoi(SvTxt(st, 7)));
                cJSON_AddStringToObject(o, "sha256", SvTxt(st, 9));
                if (SvTxt(st, 10)[0]) {
                    cJSON* ij = cJSON_Parse(SvTxt(st, 10));
                    if (ij) cJSON_AddItemToObject(o, "info", ij);
                }
                if (includeFrameAi) {
                    const char* aijs = SvTxt(st, 8);
                    cJSON* ai = (aijs && aijs[0]) ? cJSON_Parse(aijs) : NULL;
                    if (ai) cJSON_AddItemToObject(o, "ai", ai);
                }
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(an, "frames", arr);
    }
    /* segments */
    {
        cJSON* arr = cJSON_CreateArray();
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(start_sec,0),COALESCE(end_sec,0),COALESCE(label,''),COALESCE(summary,''),COALESCE(kind,''),COALESCE(risk,''),COALESCE(frame_idx,0),COALESCE(created_at,'') FROM surveil_segments WHERE analysis_id=? ORDER BY start_sec", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddNumberToObject(o, "start_sec", atof(SvTxt(st, 1)));
                cJSON_AddNumberToObject(o, "end_sec", atof(SvTxt(st, 2)));
                cJSON_AddStringToObject(o, "label", SvTxt(st, 3));
                cJSON_AddStringToObject(o, "summary", SvTxt(st, 4));
                cJSON_AddStringToObject(o, "kind", SvTxt(st, 5));
                cJSON_AddStringToObject(o, "risk", SvTxt(st, 6));
                cJSON_AddNumberToObject(o, "frame_idx", atoi(SvTxt(st, 7)));
                cJSON_AddStringToObject(o, "created_at", SvTxt(st, 8));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(an, "segments", arr);
    }
    /* events */
    {
        cJSON* arr = cJSON_CreateArray();
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(analysis_id,''),COALESCE(start_sec,0),COALESCE(end_sec,0),COALESCE(occurred_at,''),"
                               "COALESCE(location,''),COALESCE(persons_json,'[]'),COALESCE(vehicles_json,'[]'),COALESCE(objects_json,'[]'),"
                               "COALESCE(actions,''),COALESCE(anomaly,''),COALESCE(visible_text,''),COALESCE(description,''),"
                               "COALESCE(risk_level,''),COALESCE(confidence,0),COALESCE(tags,''),COALESCE(source_frame,-1),"
                               "COALESCE(status,'confirmed'),COALESCE(edited,0),COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(review,0),"
                               "COALESCE(evidence_frames,'[]')"
                               " FROM surveil_events WHERE analysis_id=? ORDER BY start_sec", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON* tmpj;
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "analysis_id", SvTxt(st, 1));
                cJSON_AddNumberToObject(o, "start_sec", atof(SvTxt(st, 2)));
                cJSON_AddNumberToObject(o, "end_sec", atof(SvTxt(st, 3)));
                cJSON_AddStringToObject(o, "occurred_at", SvTxt(st, 4));
                cJSON_AddStringToObject(o, "location", SvTxt(st, 5));
                tmpj = cJSON_Parse(SvTxt(st, 6));
                cJSON_AddItemToObject(o, "persons", (tmpj && cJSON_IsArray(tmpj)) ? tmpj : (tmpj ? (cJSON_Delete(tmpj), cJSON_CreateArray()) : cJSON_CreateArray()));
                tmpj = cJSON_Parse(SvTxt(st, 7));
                cJSON_AddItemToObject(o, "vehicles", (tmpj && cJSON_IsArray(tmpj)) ? tmpj : (tmpj ? (cJSON_Delete(tmpj), cJSON_CreateArray()) : cJSON_CreateArray()));
                tmpj = cJSON_Parse(SvTxt(st, 8));
                cJSON_AddItemToObject(o, "objects", (tmpj && cJSON_IsArray(tmpj)) ? tmpj : (tmpj ? (cJSON_Delete(tmpj), cJSON_CreateArray()) : cJSON_CreateArray()));
                cJSON_AddStringToObject(o, "actions", SvTxt(st, 9));
                cJSON_AddStringToObject(o, "anomaly", SvTxt(st, 10));
                cJSON_AddStringToObject(o, "visible_text", SvTxt(st, 11));
                cJSON_AddStringToObject(o, "description", SvTxt(st, 12));
                cJSON_AddStringToObject(o, "risk_level", SvTxt(st, 13));
                cJSON_AddNumberToObject(o, "confidence", atof(SvTxt(st, 14)));
                {
                    cJSON* tags = cJSON_CreateArray();
                    char tb[512];
                    char* tok;
                    SvCopy(tb, sizeof(tb), SvTxt(st, 15));
                    tok = strtok(tb, ",;");
                    while (tok) { if (*tok) cJSON_AddItemToArray(tags, cJSON_CreateString(tok)); tok = strtok(NULL, ",;"); }
                    cJSON_AddItemToObject(o, "tags", tags);
                    cJSON_AddStringToObject(o, "tags_text", SvTxt(st, 15));
                }
                cJSON_AddNumberToObject(o, "source_frame", atoi(SvTxt(st, 16)));
                cJSON_AddStringToObject(o, "status", SvTxt(st, 17));
                cJSON_AddNumberToObject(o, "edited", atoi(SvTxt(st, 18)));
                cJSON_AddStringToObject(o, "created_at", SvTxt(st, 19));
                cJSON_AddStringToObject(o, "updated_at", SvTxt(st, 20));
                cJSON_AddBoolToObject(o, "review", atoi(SvTxt(st, 21)) ? 1 : 0);
                {
                    cJSON* ef = cJSON_Parse(SvTxt(st, 22));
                    cJSON_AddItemToObject(o, "evidence_frames", (ef && cJSON_IsArray(ef)) ? ef : (ef ? (cJSON_Delete(ef), cJSON_CreateArray()) : cJSON_CreateArray()));
                }
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(an, "events", arr);
    }
    /* plates */
    {
        cJSON* arr = cJSON_CreateArray();
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(plate_no,''),COALESCE(vehicle_type,''),COALESCE(color,''),COALESCE(start_sec,0),"
                               "COALESCE(end_sec,0),COALESCE(frame_idx,-1),COALESCE(confidence,0),COALESCE(created_at,'') FROM surveil_plates WHERE analysis_id=? ORDER BY start_sec", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "plate_no", SvTxt(st, 1));
                cJSON_AddStringToObject(o, "vehicle_type", SvTxt(st, 2));
                cJSON_AddStringToObject(o, "color", SvTxt(st, 3));
                cJSON_AddNumberToObject(o, "start_sec", atof(SvTxt(st, 4)));
                cJSON_AddNumberToObject(o, "end_sec", atof(SvTxt(st, 5)));
                cJSON_AddNumberToObject(o, "frame_idx", atoi(SvTxt(st, 6)));
                cJSON_AddNumberToObject(o, "confidence", atof(SvTxt(st, 7)));
                cJSON_AddStringToObject(o, "created_at", SvTxt(st, 8));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(an, "plates", arr);
    }
    /* links */
    {
        cJSON* arr = cJSON_CreateArray();
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(analysis_id,''),COALESCE(case_id,''),COALESCE(event_id,''),COALESCE(video_id,''),"
                               "COALESCE(entity_type,''),COALESCE(entity_id,''),COALESCE(entity_name,''),COALESCE(relation,''),"
                               "COALESCE(confidence,0),COALESCE(basis,''),COALESCE(source,''),COALESCE(status,'pending'),"
                               "COALESCE(created_at,''),COALESCE(updated_at,'') FROM surveil_links WHERE analysis_id=? ORDER BY created_at,id", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(o, "analysis_id", SvTxt(st, 1));
                cJSON_AddStringToObject(o, "case_id", SvTxt(st, 2));
                cJSON_AddStringToObject(o, "event_id", SvTxt(st, 3));
                cJSON_AddStringToObject(o, "video_id", SvTxt(st, 4));
                cJSON_AddStringToObject(o, "entity_type", SvTxt(st, 5));
                cJSON_AddStringToObject(o, "entity_id", SvTxt(st, 6));
                cJSON_AddStringToObject(o, "entity_name", SvTxt(st, 7));
                cJSON_AddStringToObject(o, "relation", SvTxt(st, 8));
                cJSON_AddNumberToObject(o, "confidence", atof(SvTxt(st, 9)));
                cJSON_AddStringToObject(o, "basis", SvTxt(st, 10));
                cJSON_AddStringToObject(o, "source", SvTxt(st, 11));
                cJSON_AddStringToObject(o, "status", SvTxt(st, 12));
                cJSON_AddStringToObject(o, "created_at", SvTxt(st, 13));
                cJSON_AddStringToObject(o, "updated_at", SvTxt(st, 14));
                cJSON_AddItemToArray(arr, o);
            }
        }
        S.finalize(st);
        DbUnlock();
        cJSON_AddItemToObject(an, "links", arr);
    }
    /* evidence */
    if (evidence_id[0]) {
        cJSON* eo = NULL;
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT id,COALESCE(case_id,''),COALESCE(code,''),COALESCE(type,''),COALESCE(status,''),COALESCE(source,''),"
                               "COALESCE(hash,''),COALESCE(description,''),COALESCE(collected_at,'') FROM evidence WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, evidence_id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                eo = cJSON_CreateObject();
                cJSON_AddStringToObject(eo, "id", SvTxt(st, 0));
                cJSON_AddStringToObject(eo, "case_id", SvTxt(st, 1));
                cJSON_AddStringToObject(eo, "code", SvTxt(st, 2));
                cJSON_AddStringToObject(eo, "type", SvTxt(st, 3));
                cJSON_AddStringToObject(eo, "status", SvTxt(st, 4));
                cJSON_AddStringToObject(eo, "source", SvTxt(st, 5));
                cJSON_AddStringToObject(eo, "hash", SvTxt(st, 6));
                cJSON_AddStringToObject(eo, "description", SvTxt(st, 7));
                cJSON_AddStringToObject(eo, "collected_at", SvTxt(st, 8));
            }
        }
        S.finalize(st);
        DbUnlock();
        if (eo) cJSON_AddItemToObject(an, "evidence", eo);
        else cJSON_AddItemToObject(an, "evidence", cJSON_CreateNull());
    } else {
        cJSON_AddItemToObject(an, "evidence", cJSON_CreateNull());
    }
    return an;
}

/* ================================================================== */
/* 动作处理                                                            */
/* ================================================================== */
static void SvGetVideoRow(const char* vid, char* name, int ncap, char* path, int pcap, char* case_id, int ccap,
                          char* evidence_id, int ecap, char* sha, int scap, char* mime, int mcap, long long* sizeOut) {
    sqlite3_stmt* st = NULL;
    if (name) name[0] = 0;
    if (path) path[0] = 0;
    if (case_id) case_id[0] = 0;
    if (evidence_id) evidence_id[0] = 0;
    if (sha) sha[0] = 0;
    if (mime) mime[0] = 0;
    if (sizeOut) *sizeOut = 0;
    DbLock();
    if (S.prepare_v2(g_db, "SELECT COALESCE(name,''),COALESCE(file_path,''),COALESCE(case_id,''),COALESCE(evidence_id,''),"
                           "COALESCE(sha256,''),COALESCE(mime,''),COALESCE(size_bytes,0) FROM surveil_videos WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, vid, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            if (name) SvCopy(name, (size_t)ncap, SvTxt(st, 0));
            if (path) SvCopy(path, (size_t)pcap, SvTxt(st, 1));
            if (case_id) SvCopy(case_id, (size_t)ccap, SvTxt(st, 2));
            if (evidence_id) SvCopy(evidence_id, (size_t)ecap, SvTxt(st, 3));
            if (sha) SvCopy(sha, (size_t)scap, SvTxt(st, 4));
            if (mime) SvCopy(mime, (size_t)mcap, SvTxt(st, 5));
            if (sizeOut) *sizeOut = atoll(SvTxt(st, 6));
        }
    }
    S.finalize(st);
    DbUnlock();
}
static int SvIsVideoExt(const char* name) {
    const char* dot;
    static const char* exts[] = { ".mp4", ".mov", ".avi", ".mkv", ".flv", ".wmv", ".webm", ".m4v", ".ts", ".mpg", ".mpeg", ".3gp", ".mts", ".rmvb" };
    int i;
    if (!name) return 0;
    dot = strrchr(name, '.');
    if (!dot) return 0;
    for (i = 0; i < (int)(sizeof(exts) / sizeof(exts[0])); i++) if (!_stricmp(dot, exts[i])) return 1;
    return 0;
}
static const char* SvMimeFromName(const char* name) {
    const char* dot = name ? strrchr(name, '.') : NULL;
    if (!dot) return "video/mp4";
    if (!_stricmp(dot, ".mov")) return "video/quicktime";
    if (!_stricmp(dot, ".avi")) return "video/x-msvideo";
    if (!_stricmp(dot, ".mkv")) return "video/x-matroska";
    if (!_stricmp(dot, ".webm")) return "video/webm";
    if (!_stricmp(dot, ".flv")) return "video/x-flv";
    if (!_stricmp(dot, ".wmv")) return "video/x-ms-wmv";
    if (!_stricmp(dot, ".ts") || !_stricmp(dot, ".mts")) return "video/mp2t";
    return "video/mp4";
}
static char* SvImportInternal(cJSON* args, const char* user) {
    const char* case_id = SvJStr(args, "case_id");
    const char* ingested_id = SvJStr3(args, "ingested_id", "ingestedId", "ingest_id");
    const char* path_in = SvJStr3(args, "path", "file_path", "filePath");
    const char* name_in = SvJStr(args, "name");
    const char* evidence_in = SvJStr(args, "evidence_id");
    char srcU8[1536] = "", name[256] = "", mime[64] = "", sha[66] = "", ingested[96] = "";
    char cid[160] = "";
    long long size_bytes = 0;
    wchar_t srcW[MAX_PATH * 2], dstDirW[MAX_PATH * 2], dstW[MAX_PATH * 2];
    char vid[64], dstU8[1536] = "", now[32], err[512] = "";
    SvMeta meta;
    cJSON* resp;
    cJSON* vo;
    int probed = 0;

    SvCopy(cid, sizeof(cid), case_id);
    if (ingested_id[0]) {
        cJSON* q;
        char* js = DbScalar2("SELECT COALESCE(path,'')||'|'||COALESCE(name,'')||'|'||COALESCE(mime,'')||'|'||COALESCE(sha256,'')||'|'||COALESCE(case_id,'')||'|'||COALESCE(size,0) FROM ingested_files WHERE id=?", ingested_id, NULL);
        if (!js || !js[0]) { if (js) free(js); return SvFail("入库文件不存在（ingested_id 无效）"); }
        {
            char* p1 = js;
            char* p2 = strchr(p1, '|');
            if (p2) { *p2++ = 0; SvCopy(srcU8, sizeof(srcU8), p1); p1 = p2;
                p2 = strchr(p1, '|');
                if (p2) { *p2++ = 0; SvCopy(name, sizeof(name), p1); p1 = p2;
                    p2 = strchr(p1, '|');
                    if (p2) { *p2++ = 0; SvCopy(mime, sizeof(mime), p1); p1 = p2;
                        p2 = strchr(p1, '|');
                        if (p2) { *p2++ = 0; SvCopy(sha, sizeof(sha), p1); p1 = p2;
                            p2 = strchr(p1, '|');
                            if (p2) { *p2++ = 0; if (!cid[0]) SvCopy(cid, sizeof(cid), p1); size_bytes = atoll(p2); }
                        }
                    }
                }
            }
        }
        free(js);
        SvCopy(ingested, sizeof(ingested), ingested_id);
        (void)q;
    } else {
        if (!path_in[0]) return SvFail("请选择本地视频路径或入库文件");
        SvCopy(srcU8, sizeof(srcU8), path_in);
        const char* bn = strrchr(srcU8, '\\');
        const char* bn2 = strrchr(srcU8, '/');
        if (bn2 && (!bn || bn2 > bn)) bn = bn2;
        SvCopy(name, sizeof(name), bn ? bn + 1 : srcU8);
    }
    {
        wchar_t* w = (wchar_t*)U82W_Alloc(srcU8);
        if (!w) return SvFail("路径无效");
        _snwprintf(srcW, MAX_PATH * 2, L"%s", w);
        free(w);
    }
    if (!SvExistsW(srcW)) {
        /* 相对路径按数据目录解析 */
        wchar_t alt[MAX_PATH * 2];
        SvDataPathW(srcU8, alt, MAX_PATH * 2);
        if (SvExistsW(alt)) { wcsncpy(srcW, alt, MAX_PATH * 2); srcW[MAX_PATH * 2 - 1] = 0; }
    }
    if (!SvExistsW(srcW)) return SvFail("视频文件不存在或不可读");
    if (name_in[0]) SvCopy(name, sizeof(name), name_in);
    if (!name[0]) SvCopy(name, sizeof(name), "video.mp4");
    if (!SvIsVideoExt(name)) {
        wchar_t* tmpw = (wchar_t*)U82W_Alloc(srcU8);
        if (tmpw) {
            const wchar_t* dot = wcsrchr(tmpw, L'.');
            char* ext = dot ? W2U8_Alloc(dot) : NULL;
            if (ext) {
                if (strlen(name) + strlen(ext) < sizeof(name) - 2) strncat(name, ext, sizeof(name) - strlen(name) - 1);
                free(ext);
            }
            free(tmpw);
        }
    }
    if (!SvIsVideoExt(name)) return SvFail("仅支持视频文件（mp4/mov/avi/mkv/webm/flv/wmv/ts 等）");
    if (!mime[0]) SvCopy(mime, sizeof(mime), SvMimeFromName(name));

    NewId("svv", vid, sizeof(vid));
    NowStr(now, sizeof(now));
    {
        wchar_t nw[256];
        char* vw = U82W_Alloc(vid);
        if (vw) { _snwprintf(dstDirW, MAX_PATH * 2, L"%s\\surveil\\videos\\%s", g_dataDir, (wchar_t*)vw); free(vw); }
        else dstDirW[0] = 0;
        MultiByteToWideChar(CP_UTF8, 0, name, -1, nw, 256);
        _snwprintf(dstW, MAX_PATH * 2, L"%s\\%s", dstDirW, nw);
    }
    dstW[MAX_PATH * 2 - 1] = 0;
    SvMkDirsW(dstDirW);
    {
        /* 若源文件已在数据目录（上传临时文件/入库文件），仍复制到 surveil/videos 以便独立管理 */
        if (SvPathUnderDirW(dstDirW, srcW)) {
            wcsncpy(dstW, srcW, MAX_PATH * 2);
            dstW[MAX_PATH * 2 - 1] = 0;
        } else if (!CopyFileW(srcW, dstW, FALSE)) {
            /* 复制失败（磁盘/权限）：保留原路径继续（不伪造） */
            wcsncpy(dstW, srcW, MAX_PATH * 2);
            dstW[MAX_PATH * 2 - 1] = 0;
        }
    }
    if (SvExistsW(dstW)) {
        char* u8 = W2U8_Alloc(dstW);
        SvCopy(dstU8, sizeof(dstU8), u8 ? u8 : srcU8);
        if (u8) free(u8);
        size_bytes = SvFileSizeW(dstW);
    } else {
        SvCopy(dstU8, sizeof(dstU8), srcU8);
        size_bytes = SvFileSizeW(srcW);
    }

    memset(&meta, 0, sizeof(meta));
    {
        wchar_t probeOut[MAX_PATH * 2];
        char* wu = U82W_Alloc(vid);
        if (wu) {
            _snwprintf(probeOut, MAX_PATH * 2, L"%s\\surveil\\videos\\%s\\probe.json", g_dataDir, (wchar_t*)wu);
            free(wu);
        } else probeOut[0] = 0;
        if (probeOut[0]) {
            cJSON* pr = SvRunPythonExtract(dstU8, probeOut, NULL, 0, 1024, 1, err, sizeof(err));
            if (pr) {
                SvParseMetaJson(SvItem(pr, "meta"), &meta);
                probed = 1;
                cJSON_Delete(pr);
            }
        }
    }
    if (probed) {
        if (meta.name[0] && !name_in[0]) SvCopy(name, sizeof(name), meta.name);
        SvCopy(sha, sizeof(sha), meta.sha256);
        if (!mime[0]) SvCopy(mime, sizeof(mime), SvMimeFromName(name));
    }
    {
        char szb[24], durb[32], fpsb[32], wib[16], heb[16], fcb[16];
        _snprintf(szb, sizeof(szb), "%lld", meta.size_bytes > 0 ? meta.size_bytes : size_bytes);
        _snprintf(durb, sizeof(durb), "%.3f", meta.duration);
        _snprintf(fpsb, sizeof(fpsb), "%.3f", meta.fps);
        _snprintf(wib, sizeof(wib), "%d", meta.width);
        _snprintf(heb, sizeof(heb), "%d", meta.height);
        _snprintf(fcb, sizeof(fcb), "%d", meta.frame_count);
        {
            const char* ps[19];
            ps[0] = vid; ps[1] = cid; ps[2] = evidence_in; ps[3] = ingested; ps[4] = name; ps[5] = dstU8;
            ps[6] = mime; ps[7] = szb; ps[8] = sha; ps[9] = durb; ps[10] = fpsb; ps[11] = wib; ps[12] = heb;
            ps[13] = meta.codec; ps[14] = fcb; ps[15] = "imported"; ps[16] = probed ? "" : err;
            ps[17] = now; ps[18] = now;
            if (!DbRun("INSERT INTO surveil_videos(id,case_id,evidence_id,ingested_id,name,file_path,mime,size_bytes,sha256,"
                       "duration,fps,width,height,codec,frame_count,status,error,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 19))
                return SvFail("保存视频记录失败");
        }
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_IMPORT", "surveil_video", vid, name);
    if (cid[0]) {
        char det[400];
        _snprintf(det, sizeof(det), "监控视频导入：%s（%lld 字节，%s）", name, size_bytes, dstU8);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(cid, (user && user[0]) ? user : "admin", "监控视频导入", det);
    }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "video_id", vid);
    cJSON_AddStringToObject(resp, "message", probed ? "监控视频已导入并读取元信息" : "监控视频已导入（元信息将在分析时补全）");
    vo = cJSON_CreateObject();
    cJSON_AddStringToObject(vo, "id", vid);
    cJSON_AddStringToObject(vo, "case_id", cid);
    cJSON_AddStringToObject(vo, "name", name);
    cJSON_AddStringToObject(vo, "file_path", dstU8);
    cJSON_AddStringToObject(vo, "mime", mime);
    cJSON_AddStringToObject(vo, "sha256", sha);
    cJSON_AddNumberToObject(vo, "size_bytes", (double)size_bytes);
    cJSON_AddNumberToObject(vo, "duration", meta.duration);
    cJSON_AddNumberToObject(vo, "fps", meta.fps);
    cJSON_AddNumberToObject(vo, "width", meta.width);
    cJSON_AddNumberToObject(vo, "height", meta.height);
    cJSON_AddStringToObject(vo, "codec", meta.codec);
    cJSON_AddNumberToObject(vo, "frame_count", meta.frame_count);
    cJSON_AddNumberToObject(vo, "probed", probed);
    cJSON_AddItemToObject(resp, "video", vo);
    return SvPrint(resp);
}

/* ---------------- 视频分块上传（双端统一消息桥：base64 分块写入本地数据目录） ---------------- */
static char g_svUpId[96] = "";
static char g_svUpPath[1024] = "";
static char g_svUpCase[160] = "";
static char g_svUpName[256] = "";
static FILE* g_svUpFp = NULL;

static char* SvUploadBegin(cJSON* args) {
    const char* name = SvJStr(args, "name");
    char id[64], pathU8[1024] = "";
    wchar_t pathW[MAX_PATH * 2];
    if (g_svUpFp) { fclose(g_svUpFp); g_svUpFp = NULL; }
    NewId("svu", id, sizeof(id));
    SvCopy(g_svUpId, sizeof(g_svUpId), id);
    SvCopy(g_svUpCase, sizeof(g_svUpCase), SvJStr(args, "case_id"));
    SvCopy(g_svUpName, sizeof(g_svUpName), name[0] ? name : "upload.mp4");
    {
        wchar_t* w = U82W_Alloc(id);
        if (w) { _snwprintf(pathW, MAX_PATH * 2, L"%s\\surveil\\uploads\\%s.bin", g_dataDir, w); free(w); }
        else pathW[0] = 0;
    }
    {
        wchar_t dirW[MAX_PATH * 2];
        _snwprintf(dirW, MAX_PATH * 2, L"%s\\surveil\\uploads", g_dataDir);
        dirW[MAX_PATH * 2 - 1] = 0;
        SvMkDirsW(dirW);
    }
    g_svUpFp = _wfopen(pathW, L"wb");
    if (!g_svUpFp) return SvFail("无法创建上传临时文件（数据目录不可写）");
    {
        char* u8 = W2U8_Alloc(pathW);
        SvCopy(g_svUpPath, sizeof(g_svUpPath), u8 ? u8 : "");
        if (u8) free(u8);
    }
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "upload_id", id);
        return SvPrint(r);
    }
}
static char* SvUploadChunk(cJSON* args) {
    const char* uid = SvJStr(args, "upload_id");
    const char* data = SvJStr(args, "data");
    int n, wn;
    unsigned char* buf;
    if (!g_svUpFp) return SvFail("请先调用 surveil.upload.begin");
    if (!uid[0] || strcmp(uid, g_svUpId) != 0) return SvFail("upload_id 不匹配");
    buf = SvB64Decode(data, -1, &n);
    if (!buf) return SvFail("分块数据解码失败");
    wn = (int)fwrite(buf, 1, (size_t)n, g_svUpFp);
    free(buf);
    if (wn != n) return SvFail("写入上传临时文件失败");
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddNumberToObject(r, "received", wn);
        return SvPrint(r);
    }
}
static char* SvUploadEnd(cJSON* args, const char* user) {
    const char* uid = SvJStr(args, "upload_id");
    char name[256] = "", cid[160] = "", errMsg[256] = "";
    cJSON* iargs;
    char* res;
    if (!g_svUpFp) return SvFail("没有进行中的上传，请先调用 surveil.upload.begin");
    if (!uid[0] || strcmp(uid, g_svUpId) != 0) return SvFail("upload_id 不匹配");
    fclose(g_svUpFp);
    g_svUpFp = NULL;
    SvCopy(name, sizeof(name), SvJStr(args, "name"));
    if (!name[0]) SvCopy(name, sizeof(name), g_svUpName);
    SvCopy(cid, sizeof(cid), SvJStr(args, "case_id"));
    if (!cid[0]) SvCopy(cid, sizeof(cid), g_svUpCase);
    iargs = cJSON_CreateObject();
    cJSON_AddStringToObject(iargs, "case_id", cid);
    cJSON_AddStringToObject(iargs, "path", g_svUpPath);
    cJSON_AddStringToObject(iargs, "name", name);
    if (SvJStr(args, "evidence_id")[0]) cJSON_AddStringToObject(iargs, "evidence_id", SvJStr(args, "evidence_id"));
    res = SvImportInternal(iargs, user);
    cJSON_Delete(iargs);
    /* 清理上传临时文件 */
    {
        wchar_t* w = (wchar_t*)U82W_Alloc(g_svUpPath);
        if (w) { DeleteFileW(w); free(w); }
    }
    g_svUpId[0] = 0;
    (void)errMsg;
    return res;
}

static char* SvAnalyzeStart(cJSON* args, const char* user) {
    const char* inId = SvJStr3(args, "id", "analysis_id", "video_id");
    const char* vidArg = SvJStr(args, "video_id");
    const char* cidArg = SvJStr(args, "case_id");
    char aid[96] = "", vid[96] = "", cid[160] = "", name[256] = "", pathU8[1536] = "", mime[64] = "", sha[66] = "", evid[96] = "";
    long long fsz = 0;
    int reanalyze = 0, noLink = SvJBool(args, "no_link", 0);
    int maxFrames = (int)SvJNum(args, "max_frames", 0);
    char* act;
    char status[32] = "";
    SvJob* job;
    cJSON* r;

    if (maxFrames < 0) maxFrames = 0;
    if (maxFrames > 12) maxFrames = 12;
    /* 判断输入是分析ID还是视频ID */
    if (inId[0]) {
        act = DbScalar2("SELECT status FROM surveil_analyses WHERE id=?", inId, NULL);
        if (act) {
            SvCopy(status, sizeof(status), act);
            free(act);
            SvCopy(aid, sizeof(aid), inId);
            reanalyze = 1;
        }
    }
    if (reanalyze) {
        char* v = DbScalar2("SELECT COALESCE(video_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* c = DbScalar2("SELECT COALESCE(case_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        if (v) { SvCopy(vid, sizeof(vid), v); free(v); }
        if (c) { SvCopy(cid, sizeof(cid), c); free(c); }
        if (cidArg[0]) SvCopy(cid, sizeof(cid), cidArg);
        /* 重新分析：从视频记录（或分析记录本身）补齐路径与元信息 */
        if (vid[0]) SvGetVideoRow(vid, name, sizeof(name), pathU8, sizeof(pathU8), NULL, 0, evid, sizeof(evid), sha, sizeof(sha), mime, sizeof(mime), &fsz);
        if (!pathU8[0]) {
            char* fn = DbScalar2("SELECT COALESCE(file_path,'') FROM surveil_analyses WHERE id=?", aid, NULL);
            char* nm = DbScalar2("SELECT COALESCE(video_name,'') FROM surveil_analyses WHERE id=?", aid, NULL);
            char* sh = DbScalar2("SELECT COALESCE(sha256,'') FROM surveil_analyses WHERE id=?", aid, NULL);
            char* mi = DbScalar2("SELECT COALESCE(mime,'') FROM surveil_analyses WHERE id=?", aid, NULL);
            if (fn) { SvCopy(pathU8, sizeof(pathU8), fn); free(fn); }
            if (nm) { SvCopy(name, sizeof(name), nm); free(nm); }
            if (sh) { SvCopy(sha, sizeof(sha), sh); free(sh); }
            if (mi) { SvCopy(mime, sizeof(mime), mi); free(mi); }
        }
        if (!strcmp(status, "queued") || !strcmp(status, "running")) {
            r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "analysis_id", aid);
            cJSON_AddStringToObject(r, "status", status);
            cJSON_AddStringToObject(r, "message", "该分析正在进行中，请稍候");
            return SvPrint(r);
        }
    } else {
        if (!vidArg[0]) vidArg = inId;
        if (!vidArg[0]) return SvFail("缺少 video_id 或分析 id");
        SvCopy(vid, sizeof(vid), vidArg);
        SvGetVideoRow(vid, name, sizeof(name), pathU8, sizeof(pathU8), cid, sizeof(cid), evid, sizeof(evid), sha, sizeof(sha), mime, sizeof(mime), &fsz);
        if (!name[0] && !pathU8[0]) return SvFail("视频记录不存在");
        if (cidArg[0]) SvCopy(cid, sizeof(cid), cidArg);
        {
            char* active = DbScalar("SELECT id FROM surveil_analyses WHERE video_id=? AND status IN ('queued','running') LIMIT 1", (const char*[]){ vid }, 1);
            if (active && active[0]) {
                r = cJSON_CreateObject();
                cJSON_AddBoolToObject(r, "ok", 1);
                cJSON_AddStringToObject(r, "analysis_id", active);
                cJSON_AddStringToObject(r, "video_id", vid);
                cJSON_AddStringToObject(r, "status", "running");
                cJSON_AddStringToObject(r, "message", "该视频已有分析正在进行中");
                free(active);
                return SvPrint(r);
            }
            free(active);
        }
        NewId("sva", aid, sizeof(aid));
    }
    if (!pathU8[0]) return SvFail("视频文件路径为空，无法分析");
    if (reanalyze) {
        char rc[16], now[32];
        wchar_t* wpath = (wchar_t*)U82W_Alloc(pathU8);
        NowStr(now, sizeof(now));
        if (wpath) {
            if (!SvExistsW(wpath)) { free(wpath); return SvFail("视频源文件不存在（可能已被移动或删除）"); }
            free(wpath);
        }
        DbRun("DELETE FROM surveil_frames WHERE analysis_id=?", (const char*[]){ aid }, 1);
        DbRun("DELETE FROM surveil_segments WHERE analysis_id=?", (const char*[]){ aid }, 1);
        DbRun("DELETE FROM surveil_events WHERE analysis_id=?", (const char*[]){ aid }, 1);
        DbRun("DELETE FROM surveil_plates WHERE analysis_id=?", (const char*[]){ aid }, 1);
        DbRun("DELETE FROM surveil_links WHERE analysis_id=?", (const char*[]){ aid }, 1);
        {
            char rcbuf[16];
            int rcNow = DbInt("SELECT COALESCE(run_count,1) FROM surveil_analyses WHERE id=?", (const char*[]){ aid }, 1);
            _snprintf(rcbuf, sizeof(rcbuf), "%d", rcNow + 1);
            DbRun("UPDATE surveil_analyses SET status='queued',stage='queued',progress=0,error='',summary='',keywords='',extra_json='{}',raw_ai='',run_count=?,updated_at=?,finished_at='' WHERE id=?",
                  (const char*[]){ rcbuf, now, aid }, 3);
        }
        (void)rc;
    } else {
        char now[32];
        char szb[24], probf[8];
        const char* ps[19];
        NowStr(now, sizeof(now));
        _snprintf(szb, sizeof(szb), "%lld", fsz);
        _snprintf(probf, sizeof(probf), "%d", noLink);
        ps[0] = aid; ps[1] = cid; ps[2] = vid; ps[3] = "queued"; ps[4] = "queued"; ps[5] = "0";
        ps[6] = name; ps[7] = pathU8; ps[8] = mime; ps[9] = sha; ps[10] = szb;
        ps[11] = evid; ps[12] = now; ps[13] = now;
        DbRun("INSERT INTO surveil_analyses(id,case_id,video_id,status,stage,progress,video_name,file_path,mime,sha256,size_bytes,evidence_id,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 14);
        (void)probf;
    }
    if (cid[0]) {
        char nowUpd[32];
        NowStr(nowUpd, sizeof(nowUpd));
        DbRun("UPDATE surveil_videos SET case_id=?,updated_at=? WHERE id=?", (const char*[]){ cid, nowUpd, vid }, 3);
    }
    job = (SvJob*)calloc(1, sizeof(SvJob));
    if (!job) return SvFail("内存不足");
    SvCopy(job->analysis_id, sizeof(job->analysis_id), aid);
    SvCopy(job->case_id, sizeof(job->case_id), cid);
    SvCopy(job->video_id, sizeof(job->video_id), vid);
    SvCopy(job->file_path, sizeof(job->file_path), pathU8);
    SvCopy(job->name, sizeof(job->name), name);
    SvCopy(job->user, sizeof(job->user), (user && user[0]) ? user : "admin");
    SvCopy(job->peer, sizeof(job->peer), SvJStr3(args, "desktop_url", "peer", "peer_url"));
    job->max_frames = maxFrames;
    job->no_link = noLink;
    Audit((user && user[0]) ? user : "admin", reanalyze ? "SURVEIL_REANALYZE_START" : "SURVEIL_ANALYZE_START", "surveil_analysis", aid, name);
    SvSpawn(job);
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "analysis_id", aid);
    cJSON_AddStringToObject(r, "video_id", vid);
    cJSON_AddStringToObject(r, "status", "queued");
    cJSON_AddBoolToObject(r, "reanalyze", reanalyze);
#ifndef XIZHAO_OHOS
    cJSON_AddStringToObject(r, "engine_plan", "vision+deepseek (local cv2 extract)");
#else
    if (job->peer[0]) cJSON_AddStringToObject(r, "engine_plan", "remote desktop node (OHOS explicit peer)");
    else cJSON_AddStringToObject(r, "engine_plan", "vision+deepseek (local ohos avcodec extract)");
#endif
    cJSON_AddStringToObject(r, "message", reanalyze ? "已提交重新分析任务" : "已提交监控视频智能分析任务");
    return SvPrint(r);
}

static char* SvCapabilities(void) {
    cJSON* r = cJSON_CreateObject();
    char peer[300] = "";
    wchar_t scriptW[MAX_PATH * 2] = { 0 }; /* SvFindScriptW 写入宽字符路径，必须用 wchar_t 缓冲区 */
    int scriptFound = 0, pyFound = 0, visionCfg = 0;
    char key[1024], base[1024];
    cJSON* local;
    cJSON* remote;
#ifndef XIZHAO_OHOS
    wchar_t exeDir[MAX_PATH] = { 0 };
    SvExeDirW(exeDir, MAX_PATH);
    scriptFound = SvFindScriptW(scriptW, MAX_PATH * 2);
    {
        /* 快速判断是否存在任一候选 python（不实际启动） */
        wchar_t cand[1024];
        int i;
        const wchar_t* rels[] = {
            L"python\\python.exe", L"..\\python\\python.exe",
            L"..\\recon_research\\photo3dgs\\venv\\Scripts\\python.exe",
            L"..\\recon_venv\\Scripts\\python.exe",
            L"..\\..\\recon_research\\photo3dgs\\venv\\Scripts\\python.exe"
        };
        for (i = 0; i < 5 && !pyFound; i++) {
            _snwprintf(cand, 1024, L"%s\\%s", exeDir, rels[i]);
            cand[1023] = 0;
            if (SvExistsW(cand)) pyFound = 1;
        }
        if (!pyFound) {
            wchar_t found[MAX_PATH];
            if (SearchPathW(NULL, L"python.exe", NULL, MAX_PATH, found, NULL) > 0) pyFound = 1;
        }
    }
    {
        char sp[512] = "";
        if (AiGetSetting("surveil_python", sp, sizeof(sp)) && sp[0]) pyFound = 1;
    }
#else
    (void)scriptW; (void)scriptFound; (void)pyFound;
#endif
    SvDefaultPeer(peer, sizeof(peer));
    SvTrimPeer(peer);
    base[0] = 0; key[0] = 0;
    if ((AiGetSetting("vision_base", base, sizeof(base)) && base[0] && AiGetSecret("vision_key", key, sizeof(key)) && key[0]) ||
        (AiGetSetting("ds_base", base, sizeof(base)) && base[0] && AiGetSecret("ds_key", key, sizeof(key)) && key[0])) visionCfg = 1;

    cJSON_AddBoolToObject(r, "ok", 1);
#ifdef XIZHAO_OHOS
    cJSON_AddStringToObject(r, "platform", "ohos");
    cJSON_AddStringToObject(r, "platform_label", "鸿蒙电脑版");
#else
    cJSON_AddStringToObject(r, "platform", "windows");
    cJSON_AddStringToObject(r, "platform_label", "Windows 桌面版");
#endif
    cJSON_AddBoolToObject(r, "vision_configured", visionCfg);
    cJSON_AddNumberToObject(r, "default_max_frames", 0);
    cJSON_AddStringToObject(r, "peer_url", peer);
    local = cJSON_CreateObject();
#ifndef XIZHAO_OHOS
    cJSON_AddBoolToObject(local, "available", pyFound && scriptFound);
    cJSON_AddBoolToObject(local, "python_found", pyFound);
    cJSON_AddBoolToObject(local, "script_found", scriptFound);
    cJSON_AddStringToObject(local, "mode", "local_python_opencv");
    cJSON_AddStringToObject(local, "note", (pyFound && scriptFound) ? "本机使用 Python+OpenCV 读取元信息/抽帧，随后调用视觉大模型逐帧分析并聚合关联" :
        ((!scriptFound) ? "未找到 scripts/surveil_extract.py（请确认随程序部署）；可改用协同桌面端" : "未检测到可用 Python（需含 opencv）；可改用协同桌面端或在设置项 surveil_python 指定解释器"));
#else
    cJSON_AddBoolToObject(local, "available", 1);
    cJSON_AddBoolToObject(local, "python_found", 0);
    cJSON_AddBoolToObject(local, "script_found", 0);
    cJSON_AddStringToObject(local, "native_extractor", "ohos_avcodec");
    cJSON_AddStringToObject(local, "mode", "local_ohos_avcodec");
    cJSON_AddStringToObject(local, "note", "鸿蒙端由系统媒体框架（AVSource/AVImageGenerator/ImagePacker）本机解码视频、读取元信息与抽帧，随后调用视觉大模型逐帧分析并聚合关联；协同桌面仅作显式备选");
#endif
    cJSON_AddItemToObject(r, "local", local);
    remote = cJSON_CreateObject();
    cJSON_AddBoolToObject(remote, "available", 1);
    cJSON_AddStringToObject(remote, "peer_url", peer);
    cJSON_AddStringToObject(remote, "protocol", "POST <peer>/data/action {name:surveil.upload.begin|chunk|end|analyze|get|frame|delete}");
    cJSON_AddStringToObject(remote, "note", "桌面端也可配置 surveil_peer/photo3d_peer 在无 Python 时回退协同分析");
    cJSON_AddItemToObject(r, "remote", remote);
    return SvPrint(r);
}

static char* SvList(cJSON* args) {
    const char* cid = SvJStr(args, "case_id");
    int limit = (int)SvJNum(args, "limit", 100);
    cJSON* r = cJSON_CreateObject();
    cJSON* varr = cJSON_CreateArray();
    cJSON* aarr = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    if (limit <= 0) limit = 100;
    if (limit > 500) limit = 500;
    DbLock();
    st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT id,COALESCE(case_id,''),COALESCE(name,''),COALESCE(file_path,''),COALESCE(mime,''),COALESCE(size_bytes,0),"
            "COALESCE(sha256,''),COALESCE(duration,0),COALESCE(fps,0),COALESCE(width,0),COALESCE(height,0),COALESCE(codec,''),"
            "COALESCE(frame_count,0),COALESCE(evidence_id,''),COALESCE(status,'imported'),COALESCE(created_at,'')"
            " FROM surveil_videos WHERE (?='' OR case_id=?) ORDER BY created_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 3, (long long)limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "case_id", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "name", SvTxt(st, 2));
            cJSON_AddStringToObject(o, "file_path", SvTxt(st, 3));
            cJSON_AddStringToObject(o, "mime", SvTxt(st, 4));
            cJSON_AddNumberToObject(o, "size_bytes", atof(SvTxt(st, 5)));
            cJSON_AddStringToObject(o, "sha256", SvTxt(st, 6));
            cJSON_AddNumberToObject(o, "duration", atof(SvTxt(st, 7)));
            cJSON_AddNumberToObject(o, "fps", atof(SvTxt(st, 8)));
            cJSON_AddNumberToObject(o, "width", atoi(SvTxt(st, 9)));
            cJSON_AddNumberToObject(o, "height", atoi(SvTxt(st, 10)));
            cJSON_AddStringToObject(o, "codec", SvTxt(st, 11));
            cJSON_AddNumberToObject(o, "frame_count", atoi(SvTxt(st, 12)));
            cJSON_AddStringToObject(o, "evidence_id", SvTxt(st, 13));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 14));
            cJSON_AddStringToObject(o, "created_at", SvTxt(st, 15));
            cJSON_AddItemToArray(varr, o);
        }
    }
    S.finalize(st);
    st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT a.id,COALESCE(a.case_id,''),COALESCE(a.video_id,''),COALESCE(a.status,''),COALESCE(a.stage,''),COALESCE(a.progress,0),"
            "COALESCE(a.video_name,''),COALESCE(a.summary,''),COALESCE(a.risk_level,''),COALESCE(a.risk_score,0),COALESCE(a.duration,0),"
            "COALESCE(a.fps,0),COALESCE(a.width,0),COALESCE(a.height,0),COALESCE(a.codec,''),COALESCE(a.frames_count,0),"
            "(SELECT COUNT(*) FROM surveil_events e WHERE e.analysis_id=a.id),"
            "(SELECT COUNT(*) FROM surveil_segments s WHERE s.analysis_id=a.id),"
            "(SELECT COUNT(*) FROM surveil_plates p WHERE p.analysis_id=a.id),"
            "(SELECT COUNT(*) FROM surveil_links l WHERE l.analysis_id=a.id AND l.status='pending'),"
            "COALESCE(a.evidence_id,''),COALESCE(a.engine,''),COALESCE(a.error,''),COALESCE(a.created_at,''),COALESCE(a.finished_at,''),"
            "COALESCE(a.sha256,''),COALESCE(a.size_bytes,0),COALESCE(a.run_count,1),"
            "(SELECT COUNT(*) FROM surveil_events r WHERE r.analysis_id=a.id AND COALESCE(r.review,0)=1)"
            " FROM (SELECT id,case_id,video_id,status,stage,progress,video_name,summary,risk_level,risk_score,duration,fps,width,height,codec,"
            "       frame_count AS frames_count,evidence_id,engine,error,created_at,finished_at,sha256,size_bytes,run_count,updated_at"
            "       FROM surveil_analyses) a WHERE (?='' OR a.case_id=?) ORDER BY a.updated_at DESC LIMIT ?", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
        S.bind_int64(st, 3, (long long)limit);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "case_id", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "video_id", SvTxt(st, 2));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 3));
            cJSON_AddStringToObject(o, "stage", SvTxt(st, 4));
            cJSON_AddNumberToObject(o, "progress", atof(SvTxt(st, 5)));
            cJSON_AddStringToObject(o, "video_name", SvTxt(st, 6));
            cJSON_AddStringToObject(o, "summary", SvTxt(st, 7));
            cJSON_AddStringToObject(o, "risk_level", SvTxt(st, 8));
            cJSON_AddNumberToObject(o, "risk_score", atof(SvTxt(st, 9)));
            cJSON_AddNumberToObject(o, "duration", atof(SvTxt(st, 10)));
            cJSON_AddNumberToObject(o, "fps", atof(SvTxt(st, 11)));
            cJSON_AddNumberToObject(o, "width", atoi(SvTxt(st, 12)));
            cJSON_AddNumberToObject(o, "height", atoi(SvTxt(st, 13)));
            cJSON_AddStringToObject(o, "codec", SvTxt(st, 14));
            cJSON_AddNumberToObject(o, "frame_count", atoi(SvTxt(st, 15)));
            cJSON_AddNumberToObject(o, "event_count", atoi(SvTxt(st, 16)));
            cJSON_AddNumberToObject(o, "segment_count", atoi(SvTxt(st, 17)));
            cJSON_AddNumberToObject(o, "plate_count", atoi(SvTxt(st, 18)));
            cJSON_AddNumberToObject(o, "pending_links", atoi(SvTxt(st, 19)));
            cJSON_AddStringToObject(o, "evidence_id", SvTxt(st, 20));
            cJSON_AddStringToObject(o, "engine", SvTxt(st, 21));
            cJSON_AddStringToObject(o, "error", SvTxt(st, 22));
            cJSON_AddStringToObject(o, "created_at", SvTxt(st, 23));
            cJSON_AddStringToObject(o, "finished_at", SvTxt(st, 24));
            cJSON_AddStringToObject(o, "sha256", SvTxt(st, 25));
            cJSON_AddNumberToObject(o, "size_bytes", atof(SvTxt(st, 26)));
            cJSON_AddNumberToObject(o, "run_count", atoi(SvTxt(st, 27)));
            cJSON_AddNumberToObject(o, "review_count", atoi(SvTxt(st, 28)));
            cJSON_AddItemToArray(aarr, o);
        }
    }
    S.finalize(st);
    DbUnlock();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(r, "videos", varr);
    cJSON_AddItemToObject(r, "analyses", aarr);
    return SvPrint(r);
}

static char* SvGet(cJSON* args) {
    const char* id = SvJStr3(args, "id", "analysis_id", "video_id");
    int includeAi = SvJBool(args, "include_ai", 0);
    int includeRaw = SvJBool(args, "include_raw", 0);
    char aid[96] = "";
    cJSON* an;
    cJSON* r;
    if (!id[0]) return SvFail("缺少分析 id");
    {
        char* chk = DbScalar2("SELECT id FROM surveil_analyses WHERE id=? LIMIT 1", id, NULL);
        if (chk && chk[0]) SvCopy(aid, sizeof(aid), id);
        free(chk);
    }
    if (!aid[0]) {
        char* latest = DbScalar2("SELECT id FROM surveil_analyses WHERE video_id=? ORDER BY created_at DESC LIMIT 1", id, NULL);
        if (latest && latest[0]) SvCopy(aid, sizeof(aid), latest);
        free(latest);
    }
    if (!aid[0]) {
        char name[256] = "", path[512] = "";
        SvGetVideoRow(id, name, sizeof(name), path, sizeof(path), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL);
        if (!name[0] && !path[0]) return SvFail("分析记录不存在");
        r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddItemToObject(r, "analysis", cJSON_CreateNull());
        cJSON_AddItemToObject(r, "frames", cJSON_CreateArray());
        cJSON_AddItemToObject(r, "segments", cJSON_CreateArray());
        cJSON_AddItemToObject(r, "events", cJSON_CreateArray());
        cJSON_AddItemToObject(r, "plates", cJSON_CreateArray());
        cJSON_AddItemToObject(r, "links", cJSON_CreateArray());
        cJSON_AddItemToObject(r, "evidence", cJSON_CreateNull());
        cJSON_AddStringToObject(r, "video_id", id);
        cJSON_AddStringToObject(r, "message", "该视频尚未分析");
        return SvPrint(r);
    }
    an = SvBuildAnalysisObj(aid, 1, includeRaw, includeAi);
    if (!an) return SvFail("分析记录不存在或读取失败");
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    {
        cJSON* frames = cJSON_DetachItemFromObjectCaseSensitive(an, "frames");
        cJSON* segments = cJSON_DetachItemFromObjectCaseSensitive(an, "segments");
        cJSON* events = cJSON_DetachItemFromObjectCaseSensitive(an, "events");
        cJSON* plates = cJSON_DetachItemFromObjectCaseSensitive(an, "plates");
        cJSON* links = cJSON_DetachItemFromObjectCaseSensitive(an, "links");
        cJSON* ev = cJSON_DetachItemFromObjectCaseSensitive(an, "evidence");
        /* 为事件挂接关联列表 */
        if (events && links && cJSON_IsArray(events) && cJSON_IsArray(links)) {
            int i, j, en = cJSON_GetArraySize(events), ln = cJSON_GetArraySize(links);
            for (i = 0; i < en; i++) {
                cJSON* eo = cJSON_GetArrayItem(events, i);
                const char* eid = SvJStr(eo, "id");
                cJSON* el = cJSON_CreateArray();
                for (j = 0; j < ln; j++) {
                    cJSON* lk = cJSON_GetArrayItem(links, j);
                    if (!strcmp(SvJStr(lk, "event_id"), eid)) cJSON_AddItemToArray(el, cJSON_Duplicate(lk, 1));
                }
                cJSON_AddItemToObject(eo, "linked", el);
            }
        }
        cJSON_AddItemToObject(r, "analysis", an);
        if (frames) cJSON_AddItemToObject(r, "frames", frames);
        if (segments) cJSON_AddItemToObject(r, "segments", segments);
        if (events) cJSON_AddItemToObject(r, "events", events);
        if (plates) cJSON_AddItemToObject(r, "plates", plates);
        if (links) cJSON_AddItemToObject(r, "links", links);
        if (ev) cJSON_AddItemToObject(r, "evidence", ev);
    }
    return SvPrint(r);
}

static char* SvCaseContext(cJSON* args) {
    const char* cid = SvJStr(args, "case_id");
    char* brief;
    cJSON* r;
    cJSON* parsed;
    if (!cid[0]) return SvFail("缺少 case_id");
    brief = SvCaseBrief(cid);
    if (!brief) return SvFail("读取案件上下文失败");
    parsed = cJSON_Parse(brief);
    free(brief);
    if (!parsed) return SvFail("案件上下文序列化失败");
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "case_id", cid);
    {
        cJSON* p = cJSON_DetachItemFromObjectCaseSensitive(parsed, "persons");
        cJSON* e = cJSON_DetachItemFromObjectCaseSensitive(parsed, "evidence");
        cJSON* a = cJSON_DetachItemFromObjectCaseSensitive(parsed, "annotations");
        cJSON_AddItemToObject(r, "case", parsed);
        cJSON_AddItemToObject(r, "persons", p ? p : cJSON_CreateArray());
        cJSON_AddItemToObject(r, "evidence", e ? e : cJSON_CreateArray());
        cJSON_AddItemToObject(r, "annotations", a ? a : cJSON_CreateArray());
    }
    return SvPrint(r);
}

static char* SvJStrCopyCtx(cJSON* args, const char* k, char* out, int cap, int* present) {
    cJSON* it = SvItem(args, k);
    if (present) *present = it ? 1 : 0;
    if (!out || cap <= 0) return "";
    out[0] = 0;
    if (!it) return out;
    if (cJSON_IsString(it)) { SvCopy(out, (size_t)cap, it->valuestring); return out; }
    SvJText(args, k, out, cap);
    return out;
}
static char* SvEventUpdate(cJSON* args, const char* user) {
    const char* id = SvJStr(args, "id");
    char desc[2048] = "", occ[64] = "", loc[256] = "", tags[512] = "", risk[32] = "", anom[512] = "", actions[1024] = "", vtext[1024] = "", status[32] = "";
    char case_id[160] = "", aid[96] = "";
    char ss[32] = "", es[32] = "";
    int pres = 0, nfields = 0;
    char now[32];
    if (!id[0]) return SvFail("缺少事件 id");
    {
        /* 读取旧值 */
        sqlite3_stmt* st = NULL;
        int found = 0;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(description,''),COALESCE(occurred_at,''),COALESCE(location,''),COALESCE(tags,''),COALESCE(risk_level,''),"
                               "COALESCE(anomaly,''),COALESCE(actions,''),COALESCE(visible_text,''),COALESCE(status,'confirmed'),"
                               "COALESCE(case_id,''),COALESCE(analysis_id,''),COALESCE(start_sec,0),COALESCE(end_sec,0) FROM surveil_events WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                SvCopy(desc, sizeof(desc), SvTxt(st, 0));
                SvCopy(occ, sizeof(occ), SvTxt(st, 1));
                SvCopy(loc, sizeof(loc), SvTxt(st, 2));
                SvCopy(tags, sizeof(tags), SvTxt(st, 3));
                SvCopy(risk, sizeof(risk), SvTxt(st, 4));
                SvCopy(anom, sizeof(anom), SvTxt(st, 5));
                SvCopy(actions, sizeof(actions), SvTxt(st, 6));
                SvCopy(vtext, sizeof(vtext), SvTxt(st, 7));
                SvCopy(status, sizeof(status), SvTxt(st, 8));
                SvCopy(case_id, sizeof(case_id), SvTxt(st, 9));
                SvCopy(aid, sizeof(aid), SvTxt(st, 10));
                SvCopy(ss, sizeof(ss), SvTxt(st, 11));
                SvCopy(es, sizeof(es), SvTxt(st, 12));
                found = 1;
            }
        }
        S.finalize(st);
        DbUnlock();
        if (!found) return SvFail("事件不存在");
    }
    SvJStrCopyCtx(args, "description", desc, sizeof(desc), &pres); nfields += pres;
    SvJStrCopyCtx(args, "occurred_at", occ, sizeof(occ), &pres); nfields += pres;
    SvJStrCopyCtx(args, "location", loc, sizeof(loc), &pres); nfields += pres;
    SvJStrCopyCtx(args, "tags", tags, sizeof(tags), &pres); nfields += pres;
    SvJStrCopyCtx(args, "risk_level", risk, sizeof(risk), &pres); nfields += pres;
    SvJStrCopyCtx(args, "anomaly", anom, sizeof(anom), &pres); nfields += pres;
    SvJStrCopyCtx(args, "actions", actions, sizeof(actions), &pres); nfields += pres;
    SvJStrCopyCtx(args, "visible_text", vtext, sizeof(vtext), &pres); nfields += pres;
    SvJStrCopyCtx(args, "status", status, sizeof(status), &pres); nfields += pres;
    if (SvItem(args, "start_sec")) {
        double v = SvJNum(args, "start_sec", 0);
        if (v < 0) v = 0;
        _snprintf(ss, sizeof(ss), "%.2f", v);
        nfields++;
    }
    if (SvItem(args, "end_sec")) {
        double v = SvJNum(args, "end_sec", 0);
        if (v < 0) v = 0;
        _snprintf(es, sizeof(es), "%.2f", v);
        nfields++;
    }
    if (atof(es) < atof(ss)) { char tmp[32]; SvCopy(tmp, sizeof(tmp), ss); SvCopy(ss, sizeof(ss), es); SvCopy(es, sizeof(es), tmp); }
    if (nfields == 0) return SvFail("没有需要修改的字段");
    if (!risk[0]) SvCopy(risk, sizeof(risk), "low");
    if (!status[0]) SvCopy(status, sizeof(status), "confirmed");
    NowStr(now, sizeof(now));
    {
        const char* ps[13];
        ps[0] = desc; ps[1] = occ; ps[2] = loc; ps[3] = tags; ps[4] = risk; ps[5] = anom; ps[6] = actions; ps[7] = vtext;
        ps[8] = status; ps[9] = now; ps[10] = ss; ps[11] = es; ps[12] = id;
        if (!DbRun("UPDATE surveil_events SET description=?,occurred_at=?,location=?,tags=?,risk_level=?,anomaly=?,actions=?,visible_text=?,"
                   "status=?,edited=1,updated_at=?,start_sec=?,end_sec=? WHERE id=?", ps, 13)) return SvFail("保存事件修改失败");
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_EVENT_UPDATE", "surveil_event", id, desc);
    if (case_id[0]) {
        char det[1200];
        SvSquash(det, sizeof(det), desc, 400);
        {
            char det2[1400];
            _snprintf(det2, sizeof(det2), "人工修订监控事件[来源=监控分析 分析ID=%s 事件=%s 风险=%s/%s]：%s", aid, id, risk, status, det);
            det2[sizeof(det2) - 1] = 0;
            SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控事件修订", det2);
        }
    }
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "message", "事件已保存并标记为人工修订");
        cJSON_AddStringToObject(r, "id", id);
        return SvPrint(r);
    }
}
/* 事件合并：把多条事件合并为一条（起止取并集、描述/人员/车辆/物品/证据帧/标签合并去重） */
static char* SvEventMerge(cJSON* args, const char* user) {
    char ids[8][96];
    int nids = 0, i;
    cJSON* arr = SvItem(args, "ids");
    if (arr && cJSON_IsArray(arr)) {
        int n = cJSON_GetArraySize(arr), k;
        for (k = 0; k < n && nids < 8; k++) {
            cJSON* it = cJSON_GetArrayItem(arr, k);
            if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) SvCopy(ids[nids++], sizeof(ids[0]), it->valuestring);
        }
    } else {
        const char* a = SvJStr3(args, "id1", "id", "a");
        const char* b = SvJStr3(args, "id2", "other_id", "b");
        if (a[0]) SvCopy(ids[nids++], sizeof(ids[0]), a);
        if (b[0] && (!a[0] || strcmp(a, b))) SvCopy(ids[nids++], sizeof(ids[0]), b);
    }
    if (nids < 2) return SvFail("请选择至少两条事件进行合并");
    {
        char case_id[160] = "", aid[96] = "", occur[64] = "", loc[256] = "", desc[4096] = "", anom[1024] = "";
        char actions[1024] = "", vtext[1024] = "", tags[1024] = "", risk[32] = "low", conf[16] = "0.50";
        char pjson[8192] = "[]", vjson[8192] = "[]", ojson[8192] = "[]", efjson[2048] = "[]";
        int sf = -1, review = 0, primaryFound = 0, nEdited = 0;
        double startS = 1e9, endS = -1;
        cJSON* pArr = cJSON_CreateArray();
        cJSON* vArr = cJSON_CreateArray();
        cJSON* oArr = cJSON_CreateArray();
        cJSON* eArr = cJSON_CreateArray();
        char riskMax[32] = "low";
        double confMin = 1.0;
        for (i = 0; i < nids; i++) {
            sqlite3_stmt* st = NULL;
            int found = 0;
            DbLock();
            if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(analysis_id,''),COALESCE(start_sec,0),COALESCE(end_sec,0),"
                                   "COALESCE(occurred_at,''),COALESCE(location,''),COALESCE(persons_json,'[]'),COALESCE(vehicles_json,'[]'),"
                                   "COALESCE(objects_json,'[]'),COALESCE(actions,''),COALESCE(anomaly,''),COALESCE(visible_text,''),"
                                   "COALESCE(description,''),COALESCE(risk_level,'low'),COALESCE(confidence,0.5),COALESCE(tags,''),"
                                   "COALESCE(source_frame,-1),COALESCE(review,0),COALESCE(evidence_frames,'[]') FROM surveil_events WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, ids[i], -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    double s1 = atof(SvTxt(st, 2)), e1 = atof(SvTxt(st, 3)), c1 = atof(SvTxt(st, 14));
                    char tmp[1024];
                    int rank;
                    found = 1;
                    if (!primaryFound) { SvCopy(case_id, sizeof(case_id), SvTxt(st, 0)); SvCopy(aid, sizeof(aid), SvTxt(st, 1)); }
                    if (s1 < startS) startS = s1;
                    if (e1 > endS) endS = e1;
                    if (SvTxt(st, 4)[0] && (!occur[0] || strcmp(SvTxt(st, 4), occur) < 0)) SvCopy(occur, sizeof(occur), SvTxt(st, 4));
                    if (!loc[0] && SvTxt(st, 5)[0]) SvCopy(loc, sizeof(loc), SvTxt(st, 5));
                    if (SvTxt(st, 12)[0] && !strstr(desc, SvTxt(st, 12))) {
                        if (desc[0]) strncat(desc, "；", sizeof(desc) - strlen(desc) - 1);
                        strncat(desc, SvTxt(st, 12), sizeof(desc) - strlen(desc) - 1);
                    }
                    if (SvTxt(st, 10)[0] && !strstr(anom, SvTxt(st, 10))) {
                        if (anom[0]) strncat(anom, "；", sizeof(anom) - strlen(anom) - 1);
                        strncat(anom, SvTxt(st, 10), sizeof(anom) - strlen(anom) - 1);
                    }
                    if (SvTxt(st, 9)[0] && !strstr(actions, SvTxt(st, 9))) {
                        if (actions[0]) strncat(actions, "；", sizeof(actions) - strlen(actions) - 1);
                        strncat(actions, SvTxt(st, 9), sizeof(actions) - strlen(actions) - 1);
                    }
                    if (SvTxt(st, 11)[0] && !strstr(vtext, SvTxt(st, 11))) {
                        if (vtext[0]) strncat(vtext, " | ", sizeof(vtext) - strlen(vtext) - 1);
                        strncat(vtext, SvTxt(st, 11), sizeof(vtext) - strlen(vtext) - 1);
                    }
                    if ((int)atof(SvTxt(st, 15)) < 0) {}
                    {
                        /* 手工切分标签（避免嵌套 strtok 互相破坏静态游标），按 , ; 分隔去重追加 */
                        char tcopy[1024]; char* p;
                        SvCopy(tcopy, sizeof(tcopy), SvTxt(st, 15));
                        p = tcopy;
                        while (*p) {
                            char* tok;
                            char save;
                            size_t tl;
                            int exists = 0;
                            const char* q = tags;
                            while (*p == ',' || *p == ';' || *p == ' ' || *p == '\t') p++;
                            if (!*p) break;
                            tok = p;
                            while (*p && *p != ',' && *p != ';') p++;
                            save = *p; *p = 0;
                            tl = strlen(tok);
                            while (tl > 0 && (tok[tl - 1] == ' ' || tok[tl - 1] == '\t')) tok[--tl] = 0;
                            while (*q) {
                                const char* e;
                                while (*q == ',' || *q == ';') q++;
                                if (!*q) break;
                                e = q;
                                while (*e && *e != ',' && *e != ';') e++;
                                if ((size_t)(e - q) == tl && strncmp(q, tok, tl) == 0) { exists = 1; break; }
                                q = e;
                            }
                            if (!exists && tl > 0 && strlen(tags) + (tags[0] ? 1 : 0) + tl < sizeof(tags)) {
                                size_t ul = strlen(tags);
                                if (ul > 0) tags[ul++] = ',';
                                memcpy(tags + ul, tok, tl);
                                tags[ul + tl] = 0;
                            }
                            if (!save) break;
                            p++;
                        }
                    }
                    (void)tmp;
                    {
                        const char* r1 = SvTxt(st, 13);
                        if (SvRiskRank(r1) > SvRiskRank(riskMax)) SvCopy(riskMax, sizeof(riskMax), r1);
                    }
                    if (c1 < confMin) confMin = c1;
                    if (sf < 0 && atoi(SvTxt(st, 16)) >= 0) sf = atoi(SvTxt(st, 16));
                    if (atoi(SvTxt(st, 17))) review = 1;
                    {
                        cJSON* a1 = cJSON_Parse(SvTxt(st, 6));
                        cJSON* a2 = cJSON_Parse(SvTxt(st, 7));
                        cJSON* a3 = cJSON_Parse(SvTxt(st, 8));
                        cJSON* a4 = cJSON_Parse(SvTxt(st, 18));
                        if (a1 && cJSON_IsArray(a1)) SvJsonArrMergeUnique(pArr, a1);
                        if (a2 && cJSON_IsArray(a2)) SvJsonArrMergeUnique(vArr, a2);
                        if (a3 && cJSON_IsArray(a3)) SvJsonArrMergeUnique(oArr, a3);
                        if (a4 && cJSON_IsArray(a4)) SvJsonArrMergeUnique(eArr, a4);
                        if (a1) cJSON_Delete(a1);
                        if (a2) cJSON_Delete(a2);
                        if (a3) cJSON_Delete(a3);
                        if (a4) cJSON_Delete(a4);
                    }
                    primaryFound = 1;
                }
            }
            S.finalize(st);
            DbUnlock();
            if (found) nEdited++;
        }
        if (!primaryFound || nEdited < 2) {
            cJSON_Delete(pArr); cJSON_Delete(vArr); cJSON_Delete(oArr); cJSON_Delete(eArr);
            return SvFail("被合并的事件不存在或不足两条");
        }
        {
            char* js;
            js = cJSON_PrintUnformatted(pArr); if (js) { SvCopy(pjson, sizeof(pjson), js); free(js); }
            js = cJSON_PrintUnformatted(vArr); if (js) { SvCopy(vjson, sizeof(vjson), js); free(js); }
            js = cJSON_PrintUnformatted(oArr); if (js) { SvCopy(ojson, sizeof(ojson), js); free(js); }
            js = cJSON_PrintUnformatted(eArr); if (js) { SvCopy(efjson, sizeof(efjson), js); free(js); }
        }
        cJSON_Delete(pArr); cJSON_Delete(vArr); cJSON_Delete(oArr); cJSON_Delete(eArr);
        SvCopy(risk, sizeof(risk), riskMax[0] ? riskMax : "low");
        _snprintf(conf, sizeof(conf), "%.2f", confMin);
        {
            char sn[32], en[32], sfb[16], now[32];
            const char* ps[20];
            _snprintf(sn, sizeof(sn), "%.2f", startS < 0 ? 0 : startS);
            _snprintf(en, sizeof(en), "%.2f", endS < 0 ? startS : endS);
            _snprintf(sfb, sizeof(sfb), "%d", sf);
            NowStr(now, sizeof(now));
            ps[0] = sn; ps[1] = en; ps[2] = occur; ps[3] = loc; ps[4] = pjson; ps[5] = vjson; ps[6] = ojson;
            ps[7] = actions; ps[8] = anom; ps[9] = vtext; ps[10] = desc; ps[11] = risk; ps[12] = conf; ps[13] = tags;
            ps[14] = sfb; ps[15] = now; ps[16] = ids[0]; ps[17] = review ? "1" : "0";
            DbRun("UPDATE surveil_events SET start_sec=?,end_sec=?,occurred_at=?,location=?,persons_json=?,vehicles_json=?,objects_json=?,"
                  "actions=?,anomaly=?,visible_text=?,description=?,risk_level=?,confidence=?,tags=?,source_frame=?,edited=1,updated_at=?,review=?,evidence_frames=? WHERE id=?",
                  (const char*[]){ sn, en, occur, loc, pjson, vjson, ojson, actions, anom, vtext, desc, risk, conf, tags, sfb, now, review ? "1" : "0", efjson, ids[0] }, 19);
        }
        for (i = 1; i < nids; i++) {
            DbRun("UPDATE surveil_links SET event_id=? WHERE event_id=?", (const char*[]){ ids[0], ids[i] }, 2);
            DbRun("DELETE FROM surveil_events WHERE id=?", (const char*[]){ ids[i] }, 1);
        }
        Audit((user && user[0]) ? user : "admin", "SURVEIL_EVENT_MERGE", "surveil_event", ids[0], desc);
        if (case_id[0]) {
            char det[800];
            SvSquash(det, sizeof(det), desc, 300);
            {
                char det2[1200];
                _snprintf(det2, sizeof(det2), "人工合并 %d 条监控事件为 %s（来源=监控分析 分析ID=%s）：%s", nEdited, ids[0], aid, det);
                det2[sizeof(det2) - 1] = 0;
                SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控事件合并", det2);
            }
        }
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "id", ids[0]);
            cJSON_AddNumberToObject(r, "merged_count", nEdited);
            cJSON_AddStringToObject(r, "message", "事件已合并并标记为人工修订");
            return SvPrint(r);
        }
    }
}

/* 事件拆分：在 sec 秒处把一条事件拆成前后两条，便于人工修正事件边界 */
static char* SvEventSplit(cJSON* args, const char* user) {
    const char* id = SvJStr(args, "id");
    double sec = SvJNum(args, "sec", -1);
    char case_id[160] = "", aid[96] = "", desc[2048] = "", occ[64] = "", loc[256] = "", pjson[4096] = "[]", vjson[4096] = "[]", ojson[4096] = "[]";
    char actions[1024] = "", anom[512] = "", vtext[1024] = "", risk[32] = "low", tags[512] = "", status[32] = "confirmed", efjson[2048] = "[]";
    double ss = 0, es = 0, conf = 0.5;
    int sf = -1, review = 0, found = 0;
    if (!id[0]) return SvFail("缺少事件 id");
    {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(analysis_id,''),COALESCE(start_sec,0),COALESCE(end_sec,0),"
                               "COALESCE(occurred_at,''),COALESCE(location,''),COALESCE(persons_json,'[]'),COALESCE(vehicles_json,'[]'),"
                               "COALESCE(objects_json,'[]'),COALESCE(actions,''),COALESCE(anomaly,''),COALESCE(visible_text,''),"
                               "COALESCE(description,''),COALESCE(risk_level,'low'),COALESCE(confidence,0.5),COALESCE(tags,''),"
                               "COALESCE(source_frame,-1),COALESCE(status,'confirmed'),COALESCE(review,0),COALESCE(evidence_frames,'[]') FROM surveil_events WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                SvCopy(case_id, sizeof(case_id), SvTxt(st, 0));
                SvCopy(aid, sizeof(aid), SvTxt(st, 1));
                ss = atof(SvTxt(st, 2)); es = atof(SvTxt(st, 3));
                SvCopy(occ, sizeof(occ), SvTxt(st, 4));
                SvCopy(loc, sizeof(loc), SvTxt(st, 5));
                SvCopy(pjson, sizeof(pjson), SvTxt(st, 6));
                SvCopy(vjson, sizeof(vjson), SvTxt(st, 7));
                SvCopy(ojson, sizeof(ojson), SvTxt(st, 8));
                SvCopy(actions, sizeof(actions), SvTxt(st, 9));
                SvCopy(anom, sizeof(anom), SvTxt(st, 10));
                SvCopy(vtext, sizeof(vtext), SvTxt(st, 11));
                SvCopy(desc, sizeof(desc), SvTxt(st, 12));
                SvCopy(risk, sizeof(risk), SvTxt(st, 13));
                conf = atof(SvTxt(st, 14));
                SvCopy(tags, sizeof(tags), SvTxt(st, 15));
                sf = atoi(SvTxt(st, 16));
                SvCopy(status, sizeof(status), SvTxt(st, 17));
                review = atoi(SvTxt(st, 18));
                SvCopy(efjson, sizeof(efjson), SvTxt(st, 19));
                found = 1;
            }
        }
        S.finalize(st);
        DbUnlock();
    }
    if (!found) return SvFail("事件不存在");
    if (sec < 0 || (sec - ss) < 0.15 || (es - sec) < 0.15) {
        sec = (ss + es) / 2.0;
        if ((sec - ss) < 0.15 || (es - sec) < 0.15) return SvFail("事件时间范围太短，无法拆分");
    }
    {
        char sn[32], en[32], sfb[16], now[32], newId[96], newDesc[2200], newTags[600];
        const char* ps[25];
        _snprintf(sn, sizeof(sn), "%.2f", sec);
        _snprintf(en, sizeof(en), "%.2f", es);
        _snprintf(sfb, sizeof(sfb), "%d", sf);
        NowStr(now, sizeof(now));
        NewId("sve", newId, sizeof(newId));
        _snprintf(newDesc, sizeof(newDesc), "%s（拆分续段）", desc);
        newDesc[sizeof(newDesc) - 1] = 0;
        _snprintf(newTags, sizeof(newTags), "%s", tags);
        newTags[sizeof(newTags) - 1] = 0;
        DbRun("UPDATE surveil_events SET end_sec=?,edited=1,updated_at=? WHERE id=?",
              (const char*[]){ sn, now, id }, 3);
        ps[0] = newId; ps[1] = aid; ps[2] = case_id; ps[3] = sn; ps[4] = en; ps[5] = occ; ps[6] = loc;
        ps[7] = pjson; ps[8] = vjson; ps[9] = ojson; ps[10] = actions; ps[11] = anom; ps[12] = vtext; ps[13] = newDesc;
        ps[14] = risk; ps[15] = "0.50"; ps[16] = newTags; ps[17] = ""; ps[18] = sfb; ps[19] = status; ps[20] = "1";
        ps[21] = now; ps[22] = now; ps[23] = review ? "1" : "0";
        ps[24] = efjson;
        DbRun("INSERT INTO surveil_events(id,analysis_id,case_id,start_sec,end_sec,occurred_at,location,persons_json,vehicles_json,objects_json,"
              "actions,anomaly,visible_text,description,risk_level,confidence,tags,linked_json,source_frame,status,edited,created_at,updated_at,review,evidence_frames)"
              " VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 25);
        Audit((user && user[0]) ? user : "admin", "SURVEIL_EVENT_SPLIT", "surveil_event", id, newId);
        if (case_id[0]) {
            char det[800];
            SvSquash(det, sizeof(det), desc, 240);
            {
                char det2[1000];
                _snprintf(det2, sizeof(det2), "人工拆分事件 %s → %s（拆分点 %.2fs，来源=监控分析 分析ID=%s）：%s", id, newId, sec, aid, det);
                det2[sizeof(det2) - 1] = 0;
                SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控事件拆分", det2);
            }
        }
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "id", id);
            cJSON_AddStringToObject(r, "new_id", newId);
            cJSON_AddStringToObject(r, "message", "事件已拆分（原事件保留前半段，新建后半段）");
            return SvPrint(r);
        }
    }
}

/* 取消排队/运行中的分析 */
static char* SvCancelAction(cJSON* args, const char* user) {
    const char* id = SvJStr3(args, "id", "analysis_id", "video_id");
    char aid[96] = "", stt[32] = "";
    if (!id[0]) return SvFail("缺少分析 id");
    {
        char* st = DbScalar2("SELECT COALESCE(status,'') FROM surveil_analyses WHERE id=?", id, NULL);
        if (st && st[0]) { SvCopy(aid, sizeof(aid), id); SvCopy(stt, sizeof(stt), st); }
        if (st) free(st);
        if (!aid[0]) {
            char* a = DbScalar("SELECT id FROM surveil_analyses WHERE video_id=? AND status IN ('queued','running') ORDER BY created_at DESC LIMIT 1", (const char*[]){ id }, 1);
            if (a && a[0]) SvCopy(aid, sizeof(aid), a);
            if (a) free(a);
        }
    }
    if (!aid[0]) return SvFail("分析记录不存在");
    if (!strcmp(stt, "done") || !strcmp(stt, "failed") || !strcmp(stt, "cancelled")) {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "id", aid);
        cJSON_AddStringToObject(r, "status", stt[0] ? stt : "cancelled");
        cJSON_AddStringToObject(r, "message", "该分析已结束，无需取消");
        return SvPrint(r);
    }
    {
        char now[32];
        NowStr(now, sizeof(now));
        DbRun("UPDATE surveil_analyses SET status='cancelled',stage='cancelled',error='用户已取消',updated_at=?,finished_at=? WHERE id=?",
              (const char*[]){ now, now, aid }, 3);
        Audit((user && user[0]) ? user : "admin", "SURVEIL_ANALYSIS_CANCEL", "surveil_analysis", aid, "用户取消");
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "id", aid);
            cJSON_AddStringToObject(r, "status", "cancelled");
            cJSON_AddStringToObject(r, "message", "已取消分析任务（正在进行的单次模型调用返回后停止）");
            return SvPrint(r);
        }
    }
}

/* 批量提交分析（多视频队列：并发上限 2，自动跳过进行中/重复视频） */
static char* SvBatchAction(cJSON* args, const char* user) {
    const char* cid = SvJStr(args, "case_id");
    cJSON* vids = SvItem(args, "video_ids");
    int maxFrames = (int)SvJNum(args, "max_frames", 0);
    int noLink = SvJBool(args, "no_link", 0);
    cJSON* idsOut = cJSON_CreateArray();
    int added = 0, skipped = 0, i, n;
    if (!vids || !cJSON_IsArray(vids)) { if (idsOut) cJSON_Delete(idsOut); return SvFail("缺少 video_ids 数组"); }
    n = cJSON_GetArraySize(vids);
    if (n > 30) n = 30;
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(vids, i);
        const char* vid = cJSON_IsString(it) && it->valuestring ? it->valuestring : "";
        cJSON* a2;
        char* resp;
        cJSON* rj;
        if (!vid[0]) continue;
        a2 = cJSON_CreateObject();
        if (!a2) continue;
        cJSON_AddStringToObject(a2, "video_id", vid);
        if (cid[0]) cJSON_AddStringToObject(a2, "case_id", cid);
        if (maxFrames > 0) cJSON_AddNumberToObject(a2, "max_frames", maxFrames);
        if (noLink) cJSON_AddBoolToObject(a2, "no_link", 1);
        resp = SvAnalyzeStart(a2, user);
        cJSON_Delete(a2);
        if (!resp) { skipped++; continue; }
        rj = cJSON_Parse(resp);
        free(resp);
        if (rj && SvJBool(rj, "ok", 0)) {
            const char* aid = SvJStr(rj, "analysis_id");
            const char* stt = SvJStr(rj, "status");
            if (aid[0]) {
                cJSON_AddItemToArray(idsOut, cJSON_CreateString(aid));
                if (!strcmp(stt, "running")) skipped++; /* 已有分析进行中：跳过 */
                else added++;
            } else skipped++;
        } else skipped++;
        if (rj) cJSON_Delete(rj);
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_BATCH", "case", cid[0] ? cid : "-", "批量提交监控分析");
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddNumberToObject(r, "submitted", added);
        cJSON_AddNumberToObject(r, "skipped", skipped);
        cJSON_AddItemToObject(r, "analysis_ids", idsOut);
        cJSON_AddStringToObject(r, "message", "已批量提交分析（并发上限 2，其余排队执行）");
        return SvPrint(r);
    }
}

static char* SvEventDelete(cJSON* args, const char* user) {
    const char* id = SvJStr(args, "id");
    char case_id[160] = "", aid[96] = "", desc[300] = "";
    int ch = 0;
    if (!id[0]) return SvFail("缺少事件 id");
    {
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(analysis_id,''),COALESCE(description,'') FROM surveil_events WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                SvCopy(case_id, sizeof(case_id), SvTxt(st, 0));
                SvCopy(aid, sizeof(aid), SvTxt(st, 1));
                SvCopy(desc, sizeof(desc), SvTxt(st, 2));
            }
        }
        S.finalize(st);
        DbUnlock();
    }
    if (!DbRunEx("DELETE FROM surveil_events WHERE id=?", (const char*[]){ id }, 1, &ch) || ch < 1) return SvFail("事件不存在或删除失败");
    DbRun("DELETE FROM surveil_links WHERE event_id=?", (const char*[]){ id }, 1);
    Audit((user && user[0]) ? user : "admin", "SURVEIL_EVENT_DELETE", "surveil_event", id, desc);
    if (case_id[0]) {
        char det[500];
        SvSquash(det, sizeof(det), desc, 240);
        _snprintf(det + strlen(det), sizeof(det) - strlen(det), "（来源=监控分析 分析ID=%s 事件=%s）", aid, id);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控事件删除", det);
    }
    return SvOkMsg("事件已删除");
}

static char* SvLinkAdd(cJSON* args, const char* user) {
    const char* aid = SvJStr3(args, "analysis_id", "id", NULL);
    const char* etype = SvJStr(args, "entity_type");
    const char* eid = SvJStr(args, "entity_id");
    const char* ename = SvJStr(args, "entity_name");
    const char* rel = SvJStr(args, "relation");
    const char* basis = SvJStr(args, "basis");
    const char* status = SvJStr(args, "status");
    const char* event_id = SvJStr(args, "event_id");
    double conf = SvJNum(args, "confidence", 0.7);
    char case_id[160] = "", aidBuf[96] = "";
    int added;
    if (!aid[0]) return SvFail("缺少 analysis_id");
    {
        /* 兼容传入事件 id 作为 id 的情况 */
        char* chk = DbScalar2("SELECT id FROM surveil_analyses WHERE id=? LIMIT 1", aid, NULL);
        if (chk && chk[0]) SvCopy(aidBuf, sizeof(aidBuf), aid);
        free(chk);
        if (!aidBuf[0]) {
            char* an = DbScalar2("SELECT COALESCE(analysis_id,'') FROM surveil_events WHERE id=? LIMIT 1", aid, NULL);
            if (an && an[0]) SvCopy(aidBuf, sizeof(aidBuf), an);
            free(an);
        }
        if (!aidBuf[0]) return SvFail("分析记录不存在");
    }
    aid = aidBuf;
    {
        char* c = DbScalar2("SELECT COALESCE(case_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        if (c) { SvCopy(case_id, sizeof(case_id), c); free(c); }
    }
    if (SvJStr(args, "case_id")[0]) SvCopy(case_id, sizeof(case_id), SvJStr(args, "case_id"));
    if (!etype[0] || (!ename[0] && !eid[0])) return SvFail("缺少关联对象（entity_type / entity_name）");
    if (!rel[0]) rel = "人工关联";
    if (!status[0]) status = "pending";
    if (strcmp(status, "pending") && strcmp(status, "confirmed") && strcmp(status, "rejected")) return SvFail("status 必须为 pending/confirmed/rejected");
    added = SvAddLink(aid, case_id, event_id, "", etype, eid, ename, rel, conf, basis, "manual", status);
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddBoolToObject(r, "added", added);
        cJSON_AddStringToObject(r, "message", added ? "关联已添加" : "相同关联已存在，未重复添加");
        if (added) {
            Audit((user && user[0]) ? user : "admin", "SURVEIL_LINK_ADD", "surveil_analysis", aid, ename);
            if (case_id[0] && !strcmp(status, "confirmed")) {
                char det[500];
                _snprintf(det, sizeof(det), "监控关联确认[分析ID=%s]：%s %s（%s）", aid, etype, ename, rel);
                det[sizeof(det) - 1] = 0;
                SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控关联确认", det);
            }
        }
        return SvPrint(r);
    }
}
static char* SvLinkUpdate(cJSON* args, const char* user) {
    const char* id = SvJStr(args, "id");
    const char* st = SvJStr(args, "status");
    char aid[96] = "", case_id[160] = "", etype[32] = "", ename[256] = "", rel[256] = "", cas[160] = "";
    char now[32];
    if (!id[0] || !st[0]) return SvFail("缺少关联 id 或 status");
    if (!strcmp(st, "confirm") || !strcmp(st, "ok")) st = "confirmed";
    if (!strcmp(st, "cancel") || !strcmp(st, "reject")) st = "rejected";
    if (strcmp(st, "pending") && strcmp(st, "confirmed") && strcmp(st, "rejected")) return SvFail("status 必须为 pending/confirmed/rejected");
    {
        sqlite3_stmt* q = NULL;
        int found = 0;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(analysis_id,''),COALESCE(case_id,''),COALESCE(entity_type,''),COALESCE(entity_name,''),COALESCE(relation,'') FROM surveil_links WHERE id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(q) == SQLITE_ROW) {
                SvCopy(aid, sizeof(aid), SvTxt(q, 0));
                SvCopy(case_id, sizeof(case_id), SvTxt(q, 1));
                SvCopy(etype, sizeof(etype), SvTxt(q, 2));
                SvCopy(ename, sizeof(ename), SvTxt(q, 3));
                SvCopy(rel, sizeof(rel), SvTxt(q, 4));
                found = 1;
            }
        }
        S.finalize(q);
        DbUnlock();
        if (!found) return SvFail("关联记录不存在");
    }
    NowStr(now, sizeof(now));
    if (!DbRun("UPDATE surveil_links SET status=?,updated_at=? WHERE id=?", (const char*[]){ st, now, id }, 3)) return SvFail("更新关联状态失败");
    if (!strcmp(st, "confirmed")) {
        Audit((user && user[0]) ? user : "admin", "SURVEIL_LINK_CONFIRM", "surveil_link", id, ename);
        if (case_id[0]) {
            char det[600];
            _snprintf(det, sizeof(det), "监控关联确认[来源=监控分析 分析ID=%s]：%s「%s」 %s", aid, etype, ename, rel);
            det[sizeof(det) - 1] = 0;
            SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控关联确认", det);
        }
    } else if (!strcmp(st, "rejected")) {
        Audit((user && user[0]) ? user : "admin", "SURVEIL_LINK_REJECT", "surveil_link", id, ename);
    } else {
        Audit((user && user[0]) ? user : "admin", "SURVEIL_LINK_UPDATE", "surveil_link", id, ename);
    }
    (void)cas;
    return SvOkMsg(!strcmp(st, "confirmed") ? "关联已确认" : (!strcmp(st, "rejected") ? "关联已取消（驳回）" : "关联状态已重置"));
}
static char* SvLinkDelete(cJSON* args, const char* user) {
    const char* id = SvJStr(args, "id");
    char aid[96] = "", case_id[160] = "", ename[256] = "", rel[256] = "", etype[32] = "";
    int ch = 0;
    if (!id[0]) return SvFail("缺少关联 id");
    {
        sqlite3_stmt* q = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(analysis_id,''),COALESCE(case_id,''),COALESCE(entity_name,''),COALESCE(relation,''),COALESCE(entity_type,'') FROM surveil_links WHERE id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(q) == SQLITE_ROW) {
                SvCopy(aid, sizeof(aid), SvTxt(q, 0));
                SvCopy(case_id, sizeof(case_id), SvTxt(q, 1));
                SvCopy(ename, sizeof(ename), SvTxt(q, 2));
                SvCopy(rel, sizeof(rel), SvTxt(q, 3));
                SvCopy(etype, sizeof(etype), SvTxt(q, 4));
            }
        }
        S.finalize(q);
        DbUnlock();
    }
    if (!DbRunEx("DELETE FROM surveil_links WHERE id=?", (const char*[]){ id }, 1, &ch) || ch < 1) return SvFail("关联记录不存在");
    Audit((user && user[0]) ? user : "admin", "SURVEIL_LINK_DELETE", "surveil_link", id, ename);
    if (case_id[0]) {
        char det[500];
        _snprintf(det, sizeof(det), "监控关联删除[来源=监控分析 分析ID=%s]：%s「%s」 %s", aid, etype, ename, rel);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控关联删除", det);
    }
    return SvOkMsg("关联已删除");
}
static char* SvEvidenceAttach(cJSON* args, const char* user) {
    const char* aid = SvJStr(args, "analysis_id");
    const char* evid = SvJStr3(args, "evidence_id", "id", NULL);
    char case_id[160] = "", vid[96] = "", code[128] = "", now[32];
    int ch = 0;
    if (!aid[0] || !evid[0]) return SvFail("缺少 analysis_id 或 evidence_id");
    {
        char* c = DbScalar2("SELECT COALESCE(case_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* v = DbScalar2("SELECT COALESCE(video_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* ck = DbScalar2("SELECT COALESCE(code,'') FROM evidence WHERE id=?", evid, NULL);
        if (!ck || !ck[0]) { free(c); free(v); free(ck); return SvFail("证据不存在"); }
        SvCopy(code, sizeof(code), ck);
        free(ck);
        if (c) { SvCopy(case_id, sizeof(case_id), c); free(c); }
        if (v) { SvCopy(vid, sizeof(vid), v); free(v); }
    }
    NowStr(now, sizeof(now));
    DbRun("UPDATE surveil_analyses SET evidence_id=?,updated_at=? WHERE id=?", (const char*[]){ evid, now, aid }, 3);
    if (vid[0]) DbRun("UPDATE surveil_videos SET evidence_id=?,updated_at=? WHERE id=?", (const char*[]){ evid, now, vid }, 3);
    DbRunEx("UPDATE surveil_links SET status='confirmed',updated_at=? WHERE analysis_id=? AND entity_type='evidence' AND entity_id=?", (const char*[]){ now, aid, evid }, 3, &ch);
    if (ch == 0) {
        if (SvAddLink(aid, case_id, "", vid, "evidence", evid, code, "人工关联已有证据", 0.95, "用户手动关联该视频分析到已有证据", "manual", "confirmed") == 0) {
            /* 同 relation 已存在则更新为确认 */
            DbRun("UPDATE surveil_links SET status='confirmed',updated_at=? WHERE analysis_id=? AND entity_type='evidence' AND entity_id=?", (const char*[]){ now, aid, evid }, 3);
        }
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_EVIDENCE_ATTACH", "surveil_analysis", aid, code);
    if (case_id[0]) {
        char det[400];
        _snprintf(det, sizeof(det), "监控分析关联证据[来源=监控分析 分析ID=%s]：%s", aid, code);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控关联证据", det);
    }
    {
        cJSON* r = cJSON_CreateObject();
        char* an = DbScalar2("SELECT COALESCE(case_id,'') FROM evidence WHERE id=?", evid, NULL);
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "message", "已关联证据");
        if (an) { cJSON_AddStringToObject(r, "evidence_case_id", an); free(an); }
        return SvPrint(r);
    }
}
static char* SvAnchorConfirm(cJSON* args, const char* user) {
    const char* aid = SvJStr(args, "analysis_id");
    const char* eid = SvJStr(args, "event_id");
    const char* frameId = SvJStr(args, "frame_id");
    const char* labelIn = SvJStr(args, "label");
    const char* noteIn = SvJStr(args, "note");
    const char* obsIn = SvJStr(args, "observed_at");
    char case_id[160] = "", vid[96] = "", evid[96] = "", asha[66] = "", aname[256] = "";
    char ev_desc[1024] = "", ev_occ[64] = "", ev_loc[256] = "";
    char fpath[1536] = "", frel[512] = "";
    double fsec = 0, x = -1, y = -1, z = -1;
    int fidx = -1, placed = 0;
    char annId[64], now[32], media_url[1600], label[300], note[1200], status[24], meta[1200], evidenceOut[96];
    cJSON* metaJ;

    if (!aid[0]) return SvFail("缺少 analysis_id");
    {
        char* c = DbScalar2("SELECT COALESCE(case_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* v = DbScalar2("SELECT COALESCE(video_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* s = DbScalar2("SELECT COALESCE(sha256,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* n = DbScalar2("SELECT COALESCE(video_name,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* e = DbScalar2("SELECT COALESCE(evidence_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        if (c) { SvCopy(case_id, sizeof(case_id), c); free(c); }
        if (v) { SvCopy(vid, sizeof(vid), v); free(v); }
        if (s) { SvCopy(asha, sizeof(asha), s); free(s); }
        if (n) { SvCopy(aname, sizeof(aname), n); free(n); }
        if (e) { SvCopy(evid, sizeof(evid), e); free(e); }
    }
    if (SvJStr(args, "case_id")[0]) SvCopy(case_id, sizeof(case_id), SvJStr(args, "case_id"));
    if (SvJStr(args, "evidence_id")[0]) SvCopy(evid, sizeof(evid), SvJStr(args, "evidence_id"));
    if (!case_id[0]) return SvFail("分析未关联案件，无法创建标注");
    if (eid[0]) {
        sqlite3_stmt* q = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(description,''),COALESCE(occurred_at,''),COALESCE(location,''),COALESCE(source_frame,-1),COALESCE(start_sec,0) FROM surveil_events WHERE id=? AND analysis_id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, eid, -1, SQLITE_TRANSIENT);
            S.bind_text(q, 2, aid, -1, SQLITE_TRANSIENT);
            if (S.step(q) == SQLITE_ROW) {
                SvCopy(ev_desc, sizeof(ev_desc), SvTxt(q, 0));
                SvCopy(ev_occ, sizeof(ev_occ), SvTxt(q, 1));
                SvCopy(ev_loc, sizeof(ev_loc), SvTxt(q, 2));
                fidx = atoi(SvTxt(q, 3));
                fsec = atof(SvTxt(q, 4));
            }
        }
        S.finalize(q);
        DbUnlock();
    }
    if (SvItem(args, "x") && SvItem(args, "y") && SvItem(args, "z")) {
        double tx = SvJNum(args, "x", -1), ty = SvJNum(args, "y", -1), tz = SvJNum(args, "z", -1);
        if (tx >= 0 && ty >= 0 && tz >= 0 && tx <= 1.5 && ty <= 1.5 && tz <= 1.5) {
            x = SvClampD(tx, 0, 1); y = SvClampD(ty, 0, 1); z = SvClampD(tz, 0, 1); placed = 1;
        }
    }
    if (SvJStr(args, "frame_idx")[0] || SvItem(args, "frame_idx")) fidx = (int)SvJNum(args, "frame_idx", fidx);
    /* 查询证据帧 */
    {
        sqlite3_stmt* q = NULL;
        int found = 0;
        DbLock();
        if (frameId[0]) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0) FROM surveil_frames WHERE id=? AND analysis_id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, frameId, -1, SQLITE_TRANSIENT);
                S.bind_text(q, 2, aid, -1, SQLITE_TRANSIENT);
            }
        } else if (fidx >= 0) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0) FROM surveil_frames WHERE analysis_id=? AND idx=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
                S.bind_int64(q, 2, (long long)fidx);
            }
        } else {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0) FROM surveil_frames WHERE analysis_id=? ORDER BY sec LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
            }
        }
        if (q && S.step(q) == SQLITE_ROW) {
            SvCopy(fpath, sizeof(fpath), SvTxt(q, 0));
            SvCopy(frel, sizeof(frel), SvTxt(q, 1));
            fsec = atof(SvTxt(q, 2));
            fidx = atoi(SvTxt(q, 3));
            found = 1;
        }
        S.finalize(q);
        DbUnlock();
        if (!found) return SvFail("未找到可标注的证据帧（请先完成分析抽帧）");
    }
    NowStr(now, sizeof(now));
    if (labelIn[0]) SvCopy(label, sizeof(label), labelIn);
    else {
        char tm[16], dsc[120];
        SvFormatSec(fsec, tm, sizeof(tm));
        SvSquash(dsc, sizeof(dsc), ev_desc[0] ? ev_desc : aname, 80);
        _snprintf(label, sizeof(label), "监控帧 %s %s", tm, dsc);
        label[sizeof(label) - 1] = 0;
    }
    if (noteIn[0]) SvCopy(note, sizeof(note), noteIn);
    else SvCopy(note, sizeof(note), ev_desc[0] ? ev_desc : "人工确认的监控关键帧标注");
    SvCopy(media_url, sizeof(media_url), fpath[0] ? fpath : frel);
    SvCopy(status, sizeof(status), placed ? "confirmed" : "unplaced");
    SvCopy(evidenceOut, sizeof(evidenceOut), evid);

    metaJ = cJSON_CreateObject();
    cJSON_AddStringToObject(metaJ, "surveil_analysis", aid);
    if (eid[0]) cJSON_AddStringToObject(metaJ, "surveil_event", eid);
    cJSON_AddStringToObject(metaJ, "frame_id", frameId);
    cJSON_AddNumberToObject(metaJ, "frame_sec", fsec);
    cJSON_AddNumberToObject(metaJ, "frame_idx", fidx);
    {
        cJSON* pv = cJSON_CreateObject();
        cJSON_AddStringToObject(pv, "video_sha256", asha);
        cJSON_AddStringToObject(pv, "video_name", aname);
        cJSON_AddStringToObject(pv, "video_id", vid);
        cJSON_AddStringToObject(pv, "frame_rel_path", frel);
        cJSON_AddStringToObject(pv, "source", "surveil");
        cJSON_AddItemToObject(metaJ, "provenance", pv);
    }
    {
        char* mjs = cJSON_PrintUnformatted(metaJ);
        SvCopy(meta, sizeof(meta), mjs ? mjs : "{}");
        if (mjs) free(mjs);
    }
    cJSON_Delete(metaJ);
    NewId("ann", annId, sizeof(annId));
    {
        char xb[16], yb[16], zb[16];
        const char* ps[17];
        _snprintf(xb, sizeof(xb), "%.3f", x);
        _snprintf(yb, sizeof(yb), "%.3f", y);
        _snprintf(zb, sizeof(zb), "%.3f", z);
        ps[0] = annId; ps[1] = case_id; ps[2] = evidenceOut; ps[3] = "video"; ps[4] = label;
        ps[5] = xb; ps[6] = yb; ps[7] = zb; ps[8] = note; ps[9] = now;
        ps[10] = media_url; ps[11] = "image/jpeg"; ps[12] = ""; ps[13] = obsIn[0] ? obsIn : (ev_occ[0] ? ev_occ : now);
        ps[14] = "surveil"; ps[15] = status; ps[16] = meta;
        if (!DbRun("INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,media_url,media_type,"
                   "thumbnail_url,observed_at,source,status,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17))
            return SvFail("创建标注失败");
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_ANCHOR_CONFIRM", "scene_annotation", annId, label);
    {
        char det[500];
        _snprintf(det, sizeof(det), "监控帧标注[来源=监控分析 分析ID=%s 帧sec=%.2f %s]：%s", aid, fsec, placed ? "已落位" : "未落位(待人工放置)", label);
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控帧标注", det);
    }
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "annotation_id", annId);
        cJSON_AddStringToObject(r, "status", status);
        cJSON_AddStringToObject(r, "label", label);
        cJSON_AddStringToObject(r, "media_url", media_url);
        cJSON_AddStringToObject(r, "message", placed ? "已创建空间标注锚点" : "已创建监控帧标注（未指定空间位置，需在3D现场内人工落位确认）");
        return SvPrint(r);
    }
}

static char* SvHandleFrame(cJSON* args) {
    const char* aid = SvJStr3(args, "analysis_id", "id", NULL);
    const char* fid = SvJStr(args, "frame_id");
    int idx = -1, found = 0, hasIdx = 0;
    char fpath[1536] = "", frel[512] = "", reason[64] = "", fsha[72] = "";
    double sec = 0;
    int wid = 0, hei = 0;
    unsigned char* bytes;
    int bn = 0;
    char* b64;
    wchar_t baseW[MAX_PATH * 2], fw[MAX_PATH * 2];
    cJSON* r;
    if (!aid[0] && !fid[0]) return SvFail("缺少 analysis_id 或 frame_id");
    if (SvItem(args, "idx")) { idx = (int)SvJNum(args, "idx", -1); hasIdx = 1; }
    {
        sqlite3_stmt* q = NULL;
        DbLock();
        if (fid[0]) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0),COALESCE(width,0),COALESCE(height,0),COALESCE(reason,''),COALESCE(sha256,'') FROM surveil_frames WHERE id=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, fid, -1, SQLITE_TRANSIENT);
            }
        } else if (hasIdx) {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0),COALESCE(width,0),COALESCE(height,0),COALESCE(reason,''),COALESCE(sha256,'') FROM surveil_frames WHERE analysis_id=? AND idx=? LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
                S.bind_int64(q, 2, (long long)idx);
            }
        } else {
            if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,''),COALESCE(rel_path,''),COALESCE(sec,0),COALESCE(idx,0),COALESCE(width,0),COALESCE(height,0),COALESCE(reason,''),COALESCE(sha256,'') FROM surveil_frames WHERE analysis_id=? ORDER BY sec LIMIT 1", -1, &q, NULL) == SQLITE_OK) {
                S.bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
            }
        }
        if (q && S.step(q) == SQLITE_ROW) {
            SvCopy(fpath, sizeof(fpath), SvTxt(q, 0));
            SvCopy(frel, sizeof(frel), SvTxt(q, 1));
            sec = atof(SvTxt(q, 2));
            idx = atoi(SvTxt(q, 3));
            wid = atoi(SvTxt(q, 4));
            hei = atoi(SvTxt(q, 5));
            SvCopy(reason, sizeof(reason), SvTxt(q, 6));
            if (S.column_count(q) > 7) SvCopy(fsha, sizeof(fsha), SvTxt(q, 7));
            found = 1;
        }
        S.finalize(q);
        DbUnlock();
    }
    if (!found) return SvFail("指定证据帧不存在");
    {
        wchar_t* w = (wchar_t*)U82W_Alloc(fpath);
        if (w) { _snwprintf(fw, MAX_PATH * 2, L"%s", w); free(w); } else fw[0] = 0;
        w = (wchar_t*)U82W_Alloc(frel);
        if (w) {
            wchar_t relw[MAX_PATH * 2];
            _snwprintf(relw, MAX_PATH * 2, L"%s\\%s", g_dataDir, w);
            if (!SvExistsW(fw) && SvExistsW(relw)) wcsncpy(fw, relw, MAX_PATH * 2);
            free(w);
        }
    }
    fw[MAX_PATH * 2 - 1] = 0;
    _snwprintf(baseW, MAX_PATH * 2, L"%s\\surveil", g_dataDir);
    baseW[MAX_PATH * 2 - 1] = 0;
    if (!SvPathUnderDirW(baseW, fw)) return SvFailCode("E_FORBIDDEN", "证据帧路径不安全");
    bytes = SvReadAllW(fw, &bn);
    if (!bytes || bn <= 0) { if (bytes) free(bytes); return SvFailCode("E_NOT_FOUND", "证据帧文件不存在或读取失败"); }
    b64 = SvB64Encode(bytes, bn);
    free(bytes);
    if (!b64) return SvFail("内存不足");
    r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddStringToObject(r, "mime", "image/jpeg");
    cJSON_AddNumberToObject(r, "sec", sec);
    cJSON_AddNumberToObject(r, "idx", idx);
    cJSON_AddNumberToObject(r, "width", wid);
    cJSON_AddNumberToObject(r, "height", hei);
    cJSON_AddStringToObject(r, "reason", reason);
    cJSON_AddStringToObject(r, "sha256", fsha);
    {
        char* url = (char*)malloc((size_t)strlen(b64) + 32);
        if (url) {
            sprintf(url, "data:image/jpeg;base64,%s", b64);
            cJSON_AddStringToObject(r, "data_url", url);
            free(url);
        }
    }
    free(b64);
    return SvPrint(r);
}

/* ---------------- 字符串构建器（导出） ---------------- */
typedef struct SvBuf {
    char* p;
    size_t len, cap;
} SvBuf;
static void SvBufAdd(SvBuf* b, const char* s) {
    size_t n;
    if (!b || !s) return;
    n = strlen(s);
    if (b->len + n + 1 > b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 4096;
        char* np;
        while (nc < b->len + n + 1) nc *= 2;
        np = (char*)realloc(b->p, nc);
        if (!np) return;
        b->p = np; b->cap = nc;
    }
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = 0;
}
static void SvBufAddF(SvBuf* b, const char* fmt, ...) {
    char tmp[4096];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    tmp[sizeof(tmp) - 1] = 0;
    SvBufAdd(b, tmp);
}
static void SvHtmlEsc(SvBuf* b, const char* s) {
    if (!s) return;
    for (; *s; s++) {
        switch (*s) {
        case '&': SvBufAdd(b, "&amp;"); break;
        case '<': SvBufAdd(b, "&lt;"); break;
        case '>': SvBufAdd(b, "&gt;"); break;
        case '"': SvBufAdd(b, "&quot;"); break;
        default: { char t[2]; t[0] = *s; t[1] = 0; SvBufAdd(b, t); }
        }
    }
}
/* ---------- 报告纯文本（供 PDF 导出） ---------- */
static char* SvReportText(cJSON* an, cJSON* events, cJSON* plates, cJSON* links, cJSON* frames, const char* now, const char* user) {
    SvBuf b;
    char line[2400];
    int i, n;
    memset(&b, 0, sizeof(b));
    SvBufAdd(&b, "监控视频智能分析报告\n");
    SvBufAdd(&b, "====================\n\n");
    SvBufAdd(&b, "一、溯源与元信息\n");
    _snprintf(line, sizeof(line), "分析ID：%s\n视频名称：%s\n视频文件：%s\n视频 SHA-256：%s\n", SvJStr(an, "id"), SvJStr(an, "video_name"), SvJStr(an, "file_path"), SvJStr(an, "sha256"));
    line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    _snprintf(line, sizeof(line), "视频元信息：%.2f 秒 / %.2f fps / %dx%d / %s / %d 帧 / %s\n",
              SvJNum(an, "duration", 0), SvJNum(an, "fps", 0), (int)SvJNum(an, "width", 0), (int)SvJNum(an, "height", 0),
              SvJStr(an, "codec"), (int)SvJNum(an, "frame_count", 0), SvJStr(an, "engine"));
    line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    {
        cJSON* ex = SvItem(an, "extra");
        cJSON* q = ex ? SvItem(ex, "quality") : NULL;
        cJSON* tl = ex ? SvItem(ex, "timeline") : NULL;
        if (q) {
            char fstr[256] = "";
            cJSON* fl = SvItem(q, "flags");
            if (fl && cJSON_IsArray(fl)) {
                int k;
                for (k = 0; k < cJSON_GetArraySize(fl); k++) {
                    cJSON* it = cJSON_GetArrayItem(fl, k);
                    const char* code = cJSON_IsObject(it) ? SvJStr(it, "code") : (cJSON_IsString(it) ? it->valuestring : "");
                    if (code && code[0]) { if (fstr[0]) strncat(fstr, ",", sizeof(fstr) - strlen(fstr) - 1); strncat(fstr, code, sizeof(fstr) - strlen(fstr) - 1); }
                }
            }
            _snprintf(line, sizeof(line), "画质评分：%.0f/100（亮度 %.1f，清晰度 %.1f，标记：%s）\n", SvJNum(q, "score", 100), SvJNum(q, "avg_brightness", 0), SvJNum(q, "median_sharpness", 0), fstr);
            line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
        }
        if (tl) {
            _snprintf(line, sizeof(line), "OSD 时间轴：起=%s（来源 %s，首末一致=%s，时间跳变=%s，容器创建时间=%s）\n",
                      SvJStr(tl, "osd_start"), SvJStr(tl, "osd_source"),
                      SvJBool(tl, "osd_consistent", 0) ? "是" : "未校验",
                      SvJBool(tl, "osd_time_jump", 0) ? "疑似" : "无",
                      SvJStr(tl, "container_created_at"));
            line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
        }
        _snprintf(line, sizeof(line), "模型调用：视觉 %d 次（缓存命中 %d 帧）/ OCR %d 次 / 网格拼图 %d 张 / 模式 %s\n",
                  (int)SvJNum(ex, "vision_calls", 0), (int)SvJNum(ex, "vision_cached", 0),
                  (int)SvJNum(ex, "ocr_calls", 0), (int)SvJNum(ex, "grid_sheets", 0), SvJStr(ex, "mesh_mode"));
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    }
    _snprintf(line, sizeof(line), "分析时间：%s ~ %s\n导出时间/导出人：%s / %s\n\n", SvJStr(an, "created_at"), SvJStr(an, "finished_at"), now ? now : "", (user && user[0]) ? user : "admin");
    line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    SvBufAdd(&b, "二、分析摘要与风险\n");
    _snprintf(line, sizeof(line), "风险等级：%s（评分 %.0f/100）\n摘要：%s\n\n", SvJStr(an, "risk_level"), SvJNum(an, "risk_score", 0), SvJStr(an, "summary"));
    line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    {
        cJSON* kws = SvItem(an, "keywords");
        if (kws && cJSON_IsArray(kws) && cJSON_GetArraySize(kws) > 0) {
            int k;
            SvBufAdd(&b, "关键词：");
            for (k = 0; k < cJSON_GetArraySize(kws); k++) {
                cJSON* it = cJSON_GetArrayItem(kws, k);
                if (cJSON_IsString(it) && it->valuestring) { if (k) SvBufAdd(&b, "、"); SvBufAdd(&b, it->valuestring); }
            }
            SvBufAdd(&b, "\n\n");
        }
        {
            cJSON* ex = SvItem(an, "extra");
            cJSON* arr = ex ? SvItem(ex, "clues") : NULL;
            if (arr && cJSON_IsArray(arr) && cJSON_GetArraySize(arr) > 0) {
                int k;
                SvBufAdd(&b, "侦查线索：\n");
                for (k = 0; k < cJSON_GetArraySize(arr); k++) {
                    cJSON* it = cJSON_GetArrayItem(arr, k);
                    if (cJSON_IsString(it) && it->valuestring) { SvBufAdd(&b, "- "); SvBufAdd(&b, it->valuestring); SvBufAdd(&b, "\n"); }
                }
                SvBufAdd(&b, "\n");
            }
        }
    }
    SvBufAdd(&b, "三、时间段事件\n");
    n = events && cJSON_IsArray(events) ? cJSON_GetArraySize(events) : 0;
    if (n == 0) SvBufAdd(&b, "（无事件）\n");
    for (i = 0; i < n; i++) {
        cJSON* e = cJSON_GetArrayItem(events, i);
        char tm1[16], tm2[16];
        SvFormatSec(SvJNum(e, "start_sec", 0), tm1, sizeof(tm1));
        SvFormatSec(SvJNum(e, "end_sec", 0), tm2, sizeof(tm2));
        _snprintf(line, sizeof(line), "事件 %d [%s-%s | %.1fs-%.1fs] 风险=%s 置信=%.2f 状态=%s%s%s\n",
                  i + 1, tm1, tm2, SvJNum(e, "start_sec", 0), SvJNum(e, "end_sec", 0), SvJStr(e, "risk_level"),
                  SvJNum(e, "confidence", 0), SvJStr(e, "status"),
                  SvJNum(e, "edited", 0) ? "（人工修订）" : "", SvJBool(e, "review", 0) ? "（建议人工复核）" : "");
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
        _snprintf(line, sizeof(line), "  描述：%s\n  发生时间：%s  地点：%s\n", SvJStr(e, "description"),
                  SvJStr(e, "occurred_at")[0] ? SvJStr(e, "occurred_at") : "未知",
                  SvJStr(e, "location")[0] ? SvJStr(e, "location") : "未知");
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
        if (SvJStr(e, "anomaly")[0]) { SvBufAdd(&b, "  异常："); SvBufAdd(&b, SvJStr(e, "anomaly")); SvBufAdd(&b, "\n"); }
        if (SvJStr(e, "visible_text")[0]) { SvBufAdd(&b, "  画面文字："); SvBufAdd(&b, SvJStr(e, "visible_text")); SvBufAdd(&b, "\n"); }
        if (SvJStr(e, "tags_text")[0]) { SvBufAdd(&b, "  标签："); SvBufAdd(&b, SvJStr(e, "tags_text")); SvBufAdd(&b, "\n"); }
        {
            cJSON* ef = SvItem(e, "evidence_frames");
            if (ef && cJSON_IsArray(ef) && cJSON_GetArraySize(ef) > 0) {
                int k;
                SvBufAdd(&b, "  证据帧序号：");
                for (k = 0; k < cJSON_GetArraySize(ef); k++) {
                    cJSON* it = cJSON_GetArrayItem(ef, k);
                    _snprintf(line, sizeof(line), "%s%d", k ? "," : "", (it && cJSON_IsNumber(it)) ? (int)it->valuedouble : 0);
                    line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
                }
                SvBufAdd(&b, "\n");
            }
        }
        SvBufAdd(&b, "\n");
    }
    SvBufAdd(&b, "四、车辆与车牌\n");
    n = plates && cJSON_IsArray(plates) ? cJSON_GetArraySize(plates) : 0;
    if (n == 0) SvBufAdd(&b, "（未识别到可读车牌）\n");
    for (i = 0; i < n; i++) {
        cJSON* pl = cJSON_GetArrayItem(plates, i);
        char tm[16];
        SvFormatSec(SvJNum(pl, "start_sec", 0), tm, sizeof(tm));
        _snprintf(line, sizeof(line), "- 车牌 %s（%s %s） %s 置信 %.2f\n", SvJStr(pl, "plate_no"), SvJStr(pl, "vehicle_type"),
                  SvJStr(pl, "color"), tm, SvJNum(pl, "confidence", 0));
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    }
    SvBufAdd(&b, "\n五、案件关联与线索\n");
    n = links && cJSON_IsArray(links) ? cJSON_GetArraySize(links) : 0;
    if (n == 0) SvBufAdd(&b, "（无关联记录）\n");
    for (i = 0; i < n; i++) {
        cJSON* l = cJSON_GetArrayItem(links, i);
        _snprintf(line, sizeof(line), "- %s「%s」 %s（置信 %.2f，状态 %s，来源 %s）%s%s\n",
                  SvJStr(l, "entity_type"), SvJStr(l, "entity_name"), SvJStr(l, "relation"), SvJNum(l, "confidence", 0),
                  SvJStr(l, "status"), SvJStr(l, "source"), SvJStr(l, "basis")[0] ? " 依据：" : "", SvJStr(l, "basis"));
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    }
    SvBufAdd(&b, "\n六、证据帧清单（溯源）\n");
    n = frames && cJSON_IsArray(frames) ? cJSON_GetArraySize(frames) : 0;
    for (i = 0; i < n; i++) {
        cJSON* f = cJSON_GetArrayItem(frames, i);
        _snprintf(line, sizeof(line), "#%d %.2fs 帧%d %s SHA256=%s %s\n", i + 1, SvJNum(f, "sec", 0),
                  (int)SvJNum(f, "idx", 0), SvJStr(f, "reason"), SvJStr(f, "sha256"), SvJStr(f, "rel_path"));
        line[sizeof(line) - 1] = 0; SvBufAdd(&b, line);
    }
    SvBufAdd(&b, "\n本报告由犀照监控视频智能关联案件分析生成；证据帧与原始视频哈希（SHA-256）已记录，可回溯核验。\n");
    return b.p ? b.p : _strdup("");
}
/* 简易 PDF 生成：STSong-Light (Adobe-GB1 CID 字体，阅读器按系统 CJK 字体替换) + UTF-16BE 十六进制文本 */
static void SvPdfHexUtf8(const char* s, SvBuf* b) {
    const unsigned char* p = (const unsigned char*)s;
    SvBufAdd(b, "<");
    while (p && *p) {
        unsigned int cp;
        int len;
        if (*p < 0x80) { cp = *p; len = 1; }
        else if ((*p & 0xE0) == 0xC0) { cp = ((*p & 0x1F) << 6) | (p[1] & 0x3F); len = 2; }
        else if ((*p & 0xF0) == 0xE0) { cp = ((*p & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F); len = 3; }
        else if ((*p & 0xF8) == 0xF0) { cp = ((*p & 0x07) << 18) | ((p[1] & 0x3F) << 12) | ((p[2] & 0x3F) << 6) | (p[3] & 0x3F); len = 4; }
        else { cp = '?'; len = 1; }
        p += len;
        if (cp <= 0xFFFF) {
            char hx[8];
            _snprintf(hx, sizeof(hx), "%04X", cp);
            SvBufAdd(b, hx);
        } else {
            unsigned int v = cp - 0x10000;
            char hx[16];
            _snprintf(hx, sizeof(hx), "%04X%04X", 0xD800 + (v >> 10), 0xDC00 + (v & 0x3FF));
            SvBufAdd(b, hx);
        }
    }
    SvBufAdd(b, ">");
}
static char* SvPdfFromText(const char* text, size_t* outLen) {
    /* 按显示宽度换行（CJK 记 2，ASCII 记 1，行宽 84 半角单位），每页 52 行 */
    enum { MAXL = 3000, LPP = 52 };
    char* lines[MAXL];
    int nl = 0, pages, pi, li, objN;
    const char* p = text ? text : "";
    SvBuf out;
    int* offsets;
    memset(&out, 0, sizeof(out));
    memset(lines, 0, sizeof(lines));
    while (*p && nl < MAXL) {
        const char* e = strchr(p, '\n');
        int len = e ? (int)(e - p) : (int)strlen(p);
        if (len > 0 && p[len - 1] == '\r') len--;
        /* 逐码点切分，宽度超过 80 则换行；同时处理过长单行 */
        {
            const char* q = p;
            int width = 0;
            const char* segStart = p;
            const char* pend = p + len;
            while (q < pend) {
                unsigned char c = (unsigned char)*q;
                int clen = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
                int w = (c < 0x80) ? 1 : 2;
                if (q + clen > pend) clen = (int)(pend - q);
                if (width + w > 84 && q > segStart) {
                    char* ln = (char*)malloc((size_t)(q - segStart) + 1);
                    if (ln && nl < MAXL) { memcpy(ln, segStart, (size_t)(q - segStart)); ln[q - segStart] = 0; lines[nl++] = ln; }
                    else free(ln);
                    segStart = q; width = 0;
                }
                q += clen; width += w;
            }
            {
                char* ln = (char*)malloc((size_t)(pend - segStart) + 1);
                if (ln && nl < MAXL) { memcpy(ln, segStart, (size_t)(pend - segStart)); ln[pend - segStart] = 0; lines[nl++] = ln; }
                else free(ln);
            }
        }
        if (!e) break;
        p = e + 1;
    }
    if (nl == 0) { lines[nl] = _strdup(""); nl = 1; }
    pages = (nl + LPP - 1) / LPP;
    if (pages < 1) pages = 1;
    objN = 5 + pages * 2;
    offsets = (int*)calloc((size_t)objN + 1, sizeof(int));
    if (!offsets) {
        for (li = 0; li < nl; li++) free(lines[li]);
        return NULL;
    }
    SvBufAdd(&out, "%PDF-1.4\n%\xE2\xE3\xCF\xD3\n");
    offsets[1] = (int)out.len;
    SvBufAdd(&out, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offsets[2] = (int)out.len;
    SvBufAdd(&out, "2 0 obj\n<< /Type /Pages /Kids [");
    for (pi = 0; pi < pages; pi++) {
        char ref[32];
        _snprintf(ref, sizeof(ref), " %d 0 R", 5 + 2 + pi * 2);
        SvBufAdd(&out, ref);
    }
    {
        char cnt[64];
        _snprintf(cnt, sizeof(cnt), " ] /Count %d >>\nendobj\n", pages);
        SvBufAdd(&out, cnt);
    }
    offsets[3] = (int)out.len;
    SvBufAdd(&out, "3 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /STSong-Light /Encoding /UniGB-UCS2-H /DescendantFonts [4 0 R] >>\nendobj\n");
    offsets[4] = (int)out.len;
    SvBufAdd(&out, "4 0 obj\n<< /Type /Font /Subtype /CIDFontType0 /BaseFont /STSong-Light /CIDSystemInfo << /Registry (Adobe) /Ordering (GB1) /Supplement 2 >> /FontDescriptor 5 0 R /DW 1000 >>\nendobj\n");
    offsets[5] = (int)out.len;
    SvBufAdd(&out, "5 0 obj\n<< /Type /FontDescriptor /FontName /STSong-Light /Flags 6 /FontBBox [-25 -254 1000 880] /ItalicAngle 0 /Ascent 880 /Descent -120 /CapHeight 880 /StemV 80 >>\nendobj\n");
    for (pi = 0; pi < pages; pi++) {
        int contentNum = 6 + pi * 2, pageNum = contentNum + 1;
        SvBuf content;
        char hdr[128];
        memset(&content, 0, sizeof(content));
        SvBufAdd(&content, "BT\n/F1 10 Tf\n14 TL\n1 0 0 1 40 800 Tm\n");
        for (li = pi * LPP; li < nl && li < (pi + 1) * LPP; li++) {
            SvPdfHexUtf8(lines[li], &content);
            SvBufAdd(&content, " Tj\nT*\n");
        }
        SvBufAdd(&content, "ET\n");
        offsets[contentNum] = (int)out.len;
        _snprintf(hdr, sizeof(hdr), "%d 0 obj\n<< /Length %d >>\nstream\n", contentNum, (int)content.len);
        SvBufAdd(&out, hdr);
        if (content.p) SvBufAdd(&out, content.p);
        SvBufAdd(&out, "endstream\nendobj\n");
        if (content.p) free(content.p);
        offsets[pageNum] = (int)out.len;
        _snprintf(hdr, sizeof(hdr), "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 595 842] /Resources << /Font << /F1 3 0 R >> >> /Contents %d 0 R >>\nendobj\n", pageNum, contentNum);
        SvBufAdd(&out, hdr);
    }
    {
        int xrefOff = (int)out.len;
        char row[64];
        SvBufAdd(&out, "xref\n0 ");
        _snprintf(row, sizeof(row), "%d\n", objN + 1); SvBufAdd(&out, row);
        SvBufAdd(&out, "0000000000 65535 f \n");
        for (li = 1; li <= objN; li++) {
            _snprintf(row, sizeof(row), "%010d 00000 n \n", offsets[li]);
            SvBufAdd(&out, row);
        }
        SvBufAdd(&out, "trailer\n<< /Size ");
        _snprintf(row, sizeof(row), "%d /Root 1 0 R >>\nstartxref\n%d\n%%%%EOF\n", objN + 1, xrefOff);
        SvBufAdd(&out, row);
    }
    for (li = 0; li < nl; li++) free(lines[li]);
    free(offsets);
    if (!out.p) return NULL;
    if (outLen) *outLen = out.len;
    return out.p;
}
static char* SvExportReport(cJSON* args, const char* user, const char* outFilename, const char* outPathForReturn) {
    const char* aid = SvJStr3(args, "id", "analysis_id", NULL);
    char fmt[16] = "json";
    cJSON* full = NULL;
    cJSON* an = NULL, *events = NULL, *segs = NULL, *plates = NULL, *links = NULL, *frames = NULL, *evidence = NULL;
    cJSON* report = NULL;
    char* content = NULL;
    char now[32], fn[256] = "", fileHash[65] = "";
    wchar_t outDirW[MAX_PATH * 2], outFileW[MAX_PATH * 2];
    const char* mime = "application/json";
    int isPdf = 0;
    char* pdfB64 = NULL;
    size_t pdfLen = 0;
    if (!aid[0]) return SvFail("缺少分析 id");
    SvCopy(fmt, sizeof(fmt), SvJStr(args, "format"));
    if (!fmt[0]) SvCopy(fmt, sizeof(fmt), "json");
    if (!_stricmp(fmt, "markdown") || !_stricmp(fmt, "md")) { SvCopy(fmt, sizeof(fmt), "md"); mime = "text/markdown; charset=utf-8"; }
    else if (!_stricmp(fmt, "html") || !_stricmp(fmt, "htm")) { SvCopy(fmt, sizeof(fmt), "html"); mime = "text/html; charset=utf-8"; }
    else if (!_stricmp(fmt, "txt") || !_stricmp(fmt, "text")) { SvCopy(fmt, sizeof(fmt), "txt"); mime = "text/plain; charset=utf-8"; }
    else if (!_stricmp(fmt, "pdf")) { SvCopy(fmt, sizeof(fmt), "pdf"); mime = "application/pdf"; }
    else SvCopy(fmt, sizeof(fmt), "json");
    full = cJSON_CreateObject();
    {
        cJSON* obj = SvBuildAnalysisObj(aid, 1, 1, 1);
        if (!obj) { cJSON_Delete(full); return SvFail("分析记录不存在"); }
        an = cJSON_Duplicate(obj, 1);
        events = cJSON_DetachItemFromObjectCaseSensitive(obj, "events");
        segs = cJSON_DetachItemFromObjectCaseSensitive(obj, "segments");
        plates = cJSON_DetachItemFromObjectCaseSensitive(obj, "plates");
        links = cJSON_DetachItemFromObjectCaseSensitive(obj, "links");
        frames = cJSON_DetachItemFromObjectCaseSensitive(obj, "frames");
        evidence = cJSON_DetachItemFromObjectCaseSensitive(obj, "evidence");
        cJSON_Delete(obj);
    }
    NowStr(now, sizeof(now));
    if (!_stricmp(fmt, "pdf")) {
        char* txt = SvReportText(an, events, plates, links, frames, now, user ? user : "admin");
        content = SvPdfFromText(txt, &pdfLen);
        if (txt) free(txt);
        if (content) {
            pdfB64 = SvB64Encode((const unsigned char*)content, (int)pdfLen);
            isPdf = 1;
        }
    } else if (!_stricmp(fmt, "json")) {
        cJSON* prov;
        report = cJSON_CreateObject();
        cJSON_AddStringToObject(report, "schema", "xizhao.surveil.report.v1");
        cJSON_AddStringToObject(report, "exported_at", now);
        cJSON_AddStringToObject(report, "exporter", (user && user[0]) ? user : "admin");
        prov = cJSON_CreateObject();
        cJSON_AddStringToObject(prov, "analysis_id", aid);
        cJSON_AddStringToObject(prov, "video_id", SvJStr(an, "video_id"));
        cJSON_AddStringToObject(prov, "video_name", SvJStr(an, "video_name"));
        cJSON_AddStringToObject(prov, "video_file", SvJStr(an, "file_path"));
        cJSON_AddStringToObject(prov, "video_sha256", SvJStr(an, "sha256"));
        cJSON_AddNumberToObject(prov, "video_size_bytes", SvJNum(an, "size_bytes", 0));
        cJSON_AddNumberToObject(prov, "duration_sec", SvJNum(an, "duration", 0));
        cJSON_AddNumberToObject(prov, "fps", SvJNum(an, "fps", 0));
        cJSON_AddNumberToObject(prov, "width", SvJNum(an, "width", 0));
        cJSON_AddNumberToObject(prov, "height", SvJNum(an, "height", 0));
        cJSON_AddStringToObject(prov, "codec", SvJStr(an, "codec"));
        cJSON_AddStringToObject(prov, "engine", SvJStr(an, "engine"));
        cJSON_AddStringToObject(prov, "models", "VisionAnalyze(mode=surveil/ocr) + AiJsonSimple 聚合与关联推理");
        {
            cJSON* fa = cJSON_CreateArray();
            int i, n = frames && cJSON_IsArray(frames) ? cJSON_GetArraySize(frames) : 0;
            for (i = 0; i < n; i++) {
                cJSON* f = cJSON_GetArrayItem(frames, i);
                cJSON* fo = cJSON_CreateObject();
                cJSON_AddNumberToObject(fo, "idx", SvJNum(f, "idx", 0));
                cJSON_AddNumberToObject(fo, "sec", SvJNum(f, "sec", 0));
                cJSON_AddStringToObject(fo, "reason", SvJStr(f, "reason"));
                cJSON_AddStringToObject(fo, "rel_path", SvJStr(f, "rel_path"));
                cJSON_AddNumberToObject(fo, "width", SvJNum(f, "width", 0));
                cJSON_AddNumberToObject(fo, "height", SvJNum(f, "height", 0));
                cJSON_AddStringToObject(fo, "sha256", SvJStr(f, "sha256"));
                cJSON_AddItemToArray(fa, fo);
            }
            cJSON_AddItemToObject(prov, "evidence_frames", fa);
        }
        cJSON_AddItemToObject(report, "provenance", prov);
        cJSON_AddItemToObject(report, "analysis", an); an = NULL;
        cJSON_AddItemToObject(report, "events", events); events = NULL;
        cJSON_AddItemToObject(report, "segments", segs); segs = NULL;
        cJSON_AddItemToObject(report, "plates", plates); plates = NULL;
        cJSON_AddItemToObject(report, "links", links); links = NULL;
        cJSON_AddItemToObject(report, "evidence", evidence ? evidence : cJSON_CreateNull()); evidence = NULL;
        content = cJSON_Print(report);
    } else {
        SvBuf b;
        memset(&b, 0, sizeof(b));
        int i, n;
        int isHtml = !_stricmp(fmt, "html");
        int isMd = !_stricmp(fmt, "md");
        if (isHtml) {
            SvBufAdd(&b, "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\"><title>监控视频智能分析报告</title>"
                         "<style>body{font-family:-apple-system,'Microsoft YaHei',sans-serif;max-width:960px;margin:24px auto;padding:0 16px;color:#1b2233;line-height:1.6}"
                         "h1{font-size:22px}h2{font-size:17px;border-bottom:1px solid #dde3ee;padding-bottom:4px;margin-top:26px}"
                         "table{border-collapse:collapse;width:100%;font-size:13px}th,td{border:1px solid #d5dbe8;padding:6px 8px;text-align:left;vertical-align:top}"
                         "th{background:#f3f6fc}.kv td:first-child{width:150px;color:#5a6580}.risk-high{color:#b3261e}.risk-med{color:#a15c00}"
                         ".code{font-family:Consolas,monospace;font-size:12px;word-break:break-all}.muted{color:#6b7488;font-size:12px}</style></head><body>");
            SvBufAdd(&b, "<h1>监控视频智能分析报告</h1>");
        } else if (isMd) {
            SvBufAdd(&b, "# 监控视频智能分析报告\n\n");
        } else {
            SvBufAdd(&b, "监控视频智能分析报告\n====================\n\n");
        }
        /* 溯源信息 */
        if (isHtml) SvBufAdd(&b, "<h2>一、溯源与元信息</h2><table class=\"kv\">");
        else if (isMd) SvBufAdd(&b, "## 一、溯源与元信息\n\n| 项目 | 内容 |\n|---|---|\n");
        else SvBufAdd(&b, "一、溯源与元信息\n");
        {
            struct { const char* k; char v[1600]; } rows[18];
            int rc = 0;
            rows[0].k = "分析ID"; SvCopy(rows[0].v, sizeof(rows[0].v), aid); rc = 1;
            rows[rc].k = "视频名称"; SvCopy(rows[rc].v, sizeof(rows[rc].v), SvJStr(an, "video_name")); rc++;
            rows[rc].k = "视频文件"; SvCopy(rows[rc].v, sizeof(rows[rc].v), SvJStr(an, "file_path")); rc++;
            rows[rc].k = "视频 SHA-256"; SvCopy(rows[rc].v, sizeof(rows[rc].v), SvJStr(an, "sha256")); rc++;
            {
                char tb[128];
                _snprintf(tb, sizeof(tb), "%.2f 秒 / %.2f fps / %dx%d / %s / %d 帧", SvJNum(an, "duration", 0), SvJNum(an, "fps", 0),
                          (int)SvJNum(an, "width", 0), (int)SvJNum(an, "height", 0), SvJStr(an, "codec"), (int)SvJNum(an, "frame_count", 0));
                rows[rc].k = "视频元信息"; SvCopy(rows[rc].v, sizeof(rows[rc].v), tb); rc++;
            }
            rows[rc].k = "分析引擎"; SvCopy(rows[rc].v, sizeof(rows[rc].v), SvJStr(an, "engine")); rc++;
            rows[rc].k = "分析时间"; _snprintf(rows[rc].v, sizeof(rows[rc].v), "%s ~ %s", SvJStr(an, "created_at"), SvJStr(an, "finished_at")); rc++;
            rows[rc].k = "导出时间/导出人"; _snprintf(rows[rc].v, sizeof(rows[rc].v), "%s / %s", now, (user && user[0]) ? user : "admin"); rc++;
            {
                cJSON* ex = SvItem(an, "extra");
                cJSON* q = ex ? SvItem(ex, "quality") : NULL;
                cJSON* tl = ex ? SvItem(ex, "timeline") : NULL;
                if (q) {
                    char fstr[256] = "";
                    cJSON* fl = SvItem(q, "flags");
                    if (fl && cJSON_IsArray(fl)) {
                        int k2;
                        for (k2 = 0; k2 < cJSON_GetArraySize(fl); k2++) {
                            cJSON* it = cJSON_GetArrayItem(fl, k2);
                            const char* code = cJSON_IsObject(it) ? SvJStr(it, "code") : (cJSON_IsString(it) ? it->valuestring : "");
                            if (code && code[0]) { if (fstr[0]) strncat(fstr, ",", sizeof(fstr) - strlen(fstr) - 1); strncat(fstr, code, sizeof(fstr) - strlen(fstr) - 1); }
                        }
                    }
                    rows[rc].k = "画质评分/标记";
                    _snprintf(rows[rc].v, sizeof(rows[rc].v), "%.0f/100·亮度%.1f·清晰度%.1f·[%s]", SvJNum(q, "score", 100), SvJNum(q, "avg_brightness", 0), SvJNum(q, "median_sharpness", 0), fstr);
                    rc++;
                }
                if (tl) {
                    rows[rc].k = "OSD 时间轴";
                    _snprintf(rows[rc].v, sizeof(rows[rc].v), "起=%s 来源=%s 首末一致=%s 跳变=%s 容器创建=%s", SvJStr(tl, "osd_start"), SvJStr(tl, "osd_source"),
                              SvJBool(tl, "osd_consistent", 0) ? "是" : "未校验", SvJBool(tl, "osd_time_jump", 0) ? "疑似" : "无", SvJStr(tl, "container_created_at"));
                    rc++;
                }
                if (rc < 18) {
                    rows[rc].k = "模型调用";
                    _snprintf(rows[rc].v, sizeof(rows[rc].v), "视觉%d次(缓存%d帧) OCR%d次 网格拼图%d张 模式=%s", (int)SvJNum(ex, "vision_calls", 0), (int)SvJNum(ex, "vision_cached", 0),
                              (int)SvJNum(ex, "ocr_calls", 0), (int)SvJNum(ex, "grid_sheets", 0), SvJStr(ex, "mesh_mode"));
                    rc++;
                }
            }
            for (i = 0; i < rc && i < 18; i++) {
                if (isHtml) { SvBufAdd(&b, "<tr><td>"); SvHtmlEsc(&b, rows[i].k); SvBufAdd(&b, "</td><td class=\"code\">"); SvHtmlEsc(&b, rows[i].v); SvBufAdd(&b, "</td></tr>"); }
                else if (isMd) { SvBufAddF(&b, "| %s | %s |\n", rows[i].k, rows[i].v); }
                else SvBufAddF(&b, "%s：%s\n", rows[i].k, rows[i].v);
            }
        }
        if (isHtml) SvBufAdd(&b, "</table>");
        /* 摘要与风险 */
        if (isHtml) SvBufAdd(&b, "<h2>二、分析摘要与风险</h2>");
        else if (isMd) SvBufAdd(&b, "\n## 二、分析摘要与风险\n\n");
        else SvBufAdd(&b, "\n二、分析摘要与风险\n");
        if (isHtml) {
            SvBufAdd(&b, "<p class=\"risk-"); SvHtmlEsc(&b, SvJStr(an, "risk_level")[0] && (strstr(SvJStr(an, "risk_level"), "高")) ? "high" : "med");
            SvBufAddF(&b, "\"><b>风险等级：</b>%s（评分 %.0f/100）</p><p>", SvJStr(an, "risk_level"), SvJNum(an, "risk_score", 0));
            SvHtmlEsc(&b, SvJStr(an, "summary")); SvBufAdd(&b, "</p>");
        } else {
            SvBufAddF(&b, "风险等级：%s（评分 %.0f/100）\n\n摘要：%s\n\n", SvJStr(an, "risk_level"), SvJNum(an, "risk_score", 0), SvJStr(an, "summary"));
        }
        {
            cJSON* kws = SvItem(an, "keywords");
            if (kws && cJSON_IsArray(kws) && cJSON_GetArraySize(kws) > 0) {
                char kwline[1024] = "";
                int kn = cJSON_GetArraySize(kws), ki;
                for (ki = 0; ki < kn; ki++) {
                    cJSON* k = cJSON_GetArrayItem(kws, ki);
                    if (cJSON_IsString(k) && k->valuestring) {
                        if (kwline[0]) strncat(kwline, "、", sizeof(kwline) - strlen(kwline) - 1);
                        strncat(kwline, k->valuestring, sizeof(kwline) - strlen(kwline) - 1);
                    }
                }
                SvBufAddF(&b, "关键词：%s\n\n", kwline);
            }
        }
        /* 事件 */
        if (isHtml) SvBufAdd(&b, "<h2>三、时间段事件</h2>");
        else if (isMd) SvBufAdd(&b, "## 三、时间段事件\n\n");
        else SvBufAdd(&b, "三、时间段事件\n");
        n = events && cJSON_IsArray(events) ? cJSON_GetArraySize(events) : 0;
        if (n == 0) SvBufAdd(&b, "（无事件）\n");
        for (i = 0; i < n; i++) {
            cJSON* e = cJSON_GetArrayItem(events, i);
            char tm1[16], tm2[16], head[400];
            SvFormatSec(SvJNum(e, "start_sec", 0), tm1, sizeof(tm1));
            SvFormatSec(SvJNum(e, "end_sec", 0), tm2, sizeof(tm2));
            _snprintf(head, sizeof(head), "事件 %d [%s-%s | %.1fs-%.1fs] 风险=%s 置信=%.2f 状态=%s%s%s", i + 1, tm1, tm2,
                      SvJNum(e, "start_sec", 0), SvJNum(e, "end_sec", 0), SvJStr(e, "risk_level"), SvJNum(e, "confidence", 0),
                      SvJStr(e, "status"), SvJNum(e, "edited", 0) ? "（人工修订）" : "", SvJBool(e, "review", 0) ? "（建议人工复核）" : "");
            if (isHtml) {
                SvBufAdd(&b, "<div style=\"border:1px solid #dde3ee;border-radius:8px;padding:10px 12px;margin:10px 0\"><b>");
                SvHtmlEsc(&b, head); SvBufAdd(&b, "</b><div>");
                SvHtmlEsc(&b, SvJStr(e, "description")); SvBufAdd(&b, "</div><div class=\"muted\">");
                SvHtmlEsc(&b, SvJStr(e, "occurred_at")[0] ? SvJStr(e, "occurred_at") : "发生时间未知");
                SvBufAdd(&b, " · "); SvHtmlEsc(&b, SvJStr(e, "location")[0] ? SvJStr(e, "location") : "地点未知");
                if (SvJStr(e, "anomaly")[0]) { SvBufAdd(&b, " · 异常："); SvHtmlEsc(&b, SvJStr(e, "anomaly")); }
                if (SvJStr(e, "visible_text")[0]) { SvBufAdd(&b, " · 画面文字："); SvHtmlEsc(&b, SvJStr(e, "visible_text")); }
                if (SvJStr(e, "tags_text")[0]) { SvBufAdd(&b, " · 标签："); SvHtmlEsc(&b, SvJStr(e, "tags_text")); }
                SvBufAdd(&b, "</div></div>");
            } else if (isMd) {
                SvBufAddF(&b, "### %s\n\n- 描述：%s\n- 发生时间：%s\n- 地点：%s\n", head, SvJStr(e, "description"),
                          SvJStr(e, "occurred_at")[0] ? SvJStr(e, "occurred_at") : "未知", SvJStr(e, "location")[0] ? SvJStr(e, "location") : "未知");
                if (SvJStr(e, "anomaly")[0]) SvBufAddF(&b, "- 异常：%s\n", SvJStr(e, "anomaly"));
                if (SvJStr(e, "visible_text")[0]) SvBufAddF(&b, "- 画面文字：%s\n", SvJStr(e, "visible_text"));
                if (SvJStr(e, "tags_text")[0]) SvBufAddF(&b, "- 标签：%s\n", SvJStr(e, "tags_text"));
                SvBufAdd(&b, "\n");
            } else {
                SvBufAddF(&b, "%s\n  描述：%s\n  发生时间：%s 地点：%s\n", head, SvJStr(e, "description"),
                          SvJStr(e, "occurred_at")[0] ? SvJStr(e, "occurred_at") : "未知", SvJStr(e, "location")[0] ? SvJStr(e, "location") : "未知");
                if (SvJStr(e, "anomaly")[0]) SvBufAddF(&b, "  异常：%s\n", SvJStr(e, "anomaly"));
            }
        }
        /* 车牌 */
        n = plates && cJSON_IsArray(plates) ? cJSON_GetArraySize(plates) : 0;
        if (isHtml) SvBufAdd(&b, "<h2>四、车辆与车牌</h2>");
        else if (isMd) SvBufAdd(&b, "\n## 四、车辆与车牌\n\n");
        else SvBufAdd(&b, "\n四、车辆与车牌\n");
        if (n == 0) SvBufAdd(&b, "（未识别到可读车牌）\n");
        else {
            if (isHtml) SvBufAdd(&b, "<table><tr><th>车牌</th><th>车型</th><th>颜色</th><th>时间段</th><th>置信度</th></tr>");
            for (i = 0; i < n; i++) {
                cJSON* p = cJSON_GetArrayItem(plates, i);
                char tm[16];
                SvFormatSec(SvJNum(p, "start_sec", 0), tm, sizeof(tm));
                if (isHtml) {
                    SvBufAdd(&b, "<tr><td>"); SvHtmlEsc(&b, SvJStr(p, "plate_no")); SvBufAdd(&b, "</td><td>"); SvHtmlEsc(&b, SvJStr(p, "vehicle_type"));
                    SvBufAdd(&b, "</td><td>"); SvHtmlEsc(&b, SvJStr(p, "color")); SvBufAddF(&b, "</td><td>%s / %.1fs</td><td>%.2f</td></tr>", tm, SvJNum(p, "start_sec", 0), SvJNum(p, "confidence", 0));
                } else if (isMd) {
                    SvBufAddF(&b, "- 车牌 %s（%s %s） %s 置信 %.2f\n", SvJStr(p, "plate_no"), SvJStr(p, "vehicle_type"), SvJStr(p, "color"), tm, SvJNum(p, "confidence", 0));
                } else {
                    SvBufAddF(&b, "车牌 %s（%s %s） %s 置信 %.2f\n", SvJStr(p, "plate_no"), SvJStr(p, "vehicle_type"), SvJStr(p, "color"), tm, SvJNum(p, "confidence", 0));
                }
            }
            if (isHtml) SvBufAdd(&b, "</table>");
        }
        /* 关联 */
        n = links && cJSON_IsArray(links) ? cJSON_GetArraySize(links) : 0;
        if (isHtml) SvBufAdd(&b, "<h2>五、案件关联与线索</h2>");
        else if (isMd) SvBufAdd(&b, "\n## 五、案件关联与线索\n\n");
        else SvBufAdd(&b, "\n五、案件关联与线索\n");
        if (n == 0) SvBufAdd(&b, "（无关联记录）\n");
        for (i = 0; i < n; i++) {
            cJSON* l = cJSON_GetArrayItem(links, i);
            char line[1400];
            _snprintf(line, sizeof(line), "%s「%s」 %s（置信 %.2f，状态 %s，来源 %s）%s%s", SvJStr(l, "entity_type"), SvJStr(l, "entity_name"),
                      SvJStr(l, "relation"), SvJNum(l, "confidence", 0), SvJStr(l, "status"), SvJStr(l, "source"),
                      SvJStr(l, "basis")[0] ? " 依据：" : "", SvJStr(l, "basis"));
            line[sizeof(line) - 1] = 0;
            if (isHtml) { SvBufAdd(&b, "<div>• "); SvHtmlEsc(&b, line); SvBufAdd(&b, "</div>"); }
            else SvBufAddF(&b, "%s%s\n", isMd ? "- " : "  ", line);
        }
        /* 证据帧 */
        n = frames && cJSON_IsArray(frames) ? cJSON_GetArraySize(frames) : 0;
        if (isHtml) SvBufAdd(&b, "<h2>六、证据帧清单（溯源）</h2><table><tr><th>#</th><th>时间秒</th><th>视频帧号</th><th>采样原因</th><th>帧 SHA-256</th><th>路径</th></tr>");
        else if (isMd) SvBufAdd(&b, "\n## 六、证据帧清单（溯源）\n\n| # | 时间(秒) | 帧号 | 采样原因 | 帧 SHA-256 | 相对路径 |\n|---|---|---|---|---|---|\n");
        else SvBufAdd(&b, "\n六、证据帧清单（溯源）\n");
        for (i = 0; i < n; i++) {
            cJSON* f = cJSON_GetArrayItem(frames, i);
            if (isHtml) {
                SvBufAddF(&b, "<tr><td>%d</td><td>%.2f</td><td>%d</td><td>", i + 1, SvJNum(f, "sec", 0), (int)SvJNum(f, "idx", 0));
                SvHtmlEsc(&b, SvJStr(f, "reason")); SvBufAdd(&b, "</td><td class=\"code\">"); SvHtmlEsc(&b, SvJStr(f, "sha256")); SvBufAdd(&b, "</td><td class=\"code\">"); SvHtmlEsc(&b, SvJStr(f, "rel_path")); SvBufAdd(&b, "</td></tr>");
            } else if (isMd) {
                SvBufAddF(&b, "| %d | %.2f | %d | %s | %s | %s |\n", i + 1, SvJNum(f, "sec", 0), (int)SvJNum(f, "idx", 0), SvJStr(f, "reason"), SvJStr(f, "sha256"), SvJStr(f, "rel_path"));
            } else {
                SvBufAddF(&b, "#%d %.2fs 帧%d %s sha256=%s %s\n", i + 1, SvJNum(f, "sec", 0), (int)SvJNum(f, "idx", 0), SvJStr(f, "reason"), SvJStr(f, "sha256"), SvJStr(f, "rel_path"));
            }
        }
        if (isHtml) SvBufAdd(&b, "</table><p class=\"muted\">本报告由犀照监控视频智能关联案件分析生成；证据帧与原始视频哈希（SHA-256）已记录于溯源信息，可回溯核验。</p></body></html>");
        content = b.p ? b.p : _strdup("");
    }
    if (!content) { if (report) cJSON_Delete(report); if (an) cJSON_Delete(an); return SvFail("生成报告失败"); }
    Sha256Hex(content, fileHash);
    /* 写入导出文件（保留磁盘副本） */
    {
        _snwprintf(outDirW, MAX_PATH * 2, L"%s\\surveil\\exports", g_dataDir);
        outDirW[MAX_PATH * 2 - 1] = 0;
        SvMkDirsW(outDirW);
        {
            char stamp[32];
            time_t tt = time(NULL);
            struct tm tmv;
            localtime_s(&tmv, &tt);
            strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);
            _snprintf(fn, sizeof(fn), "%s_%s.%s", aid, stamp, fmt);
            fn[sizeof(fn) - 1] = 0;
        }
        {
            wchar_t fw[256];
            MultiByteToWideChar(CP_UTF8, 0, fn, -1, fw, 256);
            _snwprintf(outFileW, MAX_PATH * 2, L"%s\\%s", outDirW, fw);
        }
        outFileW[MAX_PATH * 2 - 1] = 0;
        SvWriteAllW(outFileW, content, isPdf ? (int)pdfLen : (int)strlen(content));
    }
    Audit((user && user[0]) ? user : "admin", "SURVEIL_EXPORT", "surveil_analysis", aid, fmt);
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddStringToObject(r, "format", fmt);
        cJSON_AddStringToObject(r, "filename", fn);
        cJSON_AddStringToObject(r, "mime", mime);
        cJSON_AddStringToObject(r, "sha256", fileHash);
        if (isPdf) {
            if (pdfB64) cJSON_AddStringToObject(r, "data_base64", pdfB64);
            cJSON_AddNumberToObject(r, "bytes", (double)pdfLen);
            cJSON_AddStringToObject(r, "content", "");
        } else {
            cJSON_AddStringToObject(r, "content", content);
        }
        if (pdfB64) free(pdfB64);
        free(content);
        if (report) cJSON_Delete(report);
        if (an) cJSON_Delete(an);
        if (events) cJSON_Delete(events);
        if (segs) cJSON_Delete(segs);
        if (plates) cJSON_Delete(plates);
        if (links) cJSON_Delete(links);
        if (frames) cJSON_Delete(frames);
        if (evidence) cJSON_Delete(evidence);
        (void)outPathForReturn;
        return SvPrint(r);
    }
}

static int SvDeleteAnalysisInternal(const char* aid, const char* user, int deleteVideo, int doAudit) {
    char case_id[160] = "", vid[96] = "", aname[256] = "", vpath[1536] = "", evid[96] = "";
    int deleted = 0;
    if (!aid || !aid[0]) return 0;
    {
        char* c = DbScalar2("SELECT COALESCE(case_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* v = DbScalar2("SELECT COALESCE(video_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* n = DbScalar2("SELECT COALESCE(video_name,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* e = DbScalar2("SELECT COALESCE(evidence_id,'') FROM surveil_analyses WHERE id=?", aid, NULL);
        char* chk = DbScalar2("SELECT id FROM surveil_analyses WHERE id=? LIMIT 1", aid, NULL);
        if (!chk || !chk[0]) { free(c); free(v); free(n); free(e); free(chk); return 0; }
        if (c) { SvCopy(case_id, sizeof(case_id), c); free(c); }
        if (v) { SvCopy(vid, sizeof(vid), v); free(v); }
        if (n) { SvCopy(aname, sizeof(aname), n); free(n); }
        if (e) { SvCopy(evid, sizeof(evid), e); free(e); }
        free(chk);
    }
    /* 删除证据帧文件（仅数据目录内） */
    {
        sqlite3_stmt* q = NULL;
        wchar_t baseW[MAX_PATH * 2];
        _snwprintf(baseW, MAX_PATH * 2, L"%s\\surveil", g_dataDir);
        baseW[MAX_PATH * 2 - 1] = 0;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(file_path,'') FROM surveil_frames WHERE analysis_id=?", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, aid, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW) {
                wchar_t* w = (wchar_t*)U82W_Alloc(SvTxt(q, 0));
                if (w) {
                    if (SvPathUnderDirW(baseW, w)) DeleteFileW(w);
                    free(w);
                }
            }
        }
        S.finalize(q);
        DbUnlock();
    }
    DbRun("DELETE FROM surveil_links WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_events WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_segments WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_plates WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRun("DELETE FROM surveil_frames WHERE analysis_id=?", (const char*[]){ aid }, 1);
    DbRunEx("DELETE FROM surveil_analyses WHERE id=?", (const char*[]){ aid }, 1, &deleted);
    /* 删除分析目录（含抽帧脚本输出 extract.json 等） */
    {
        wchar_t* w = U82W_Alloc(aid);
        if (w) {
            wchar_t dirW[MAX_PATH * 2], frW[MAX_PATH * 2];
            _snwprintf(frW, MAX_PATH * 2, L"%s\\surveil\\%s\\frames", g_dataDir, w);
            _snwprintf(dirW, MAX_PATH * 2, L"%s\\surveil\\%s", g_dataDir, w);
            frW[MAX_PATH * 2 - 1] = 0; dirW[MAX_PATH * 2 - 1] = 0;
            SvClearDirW(frW);
            SvClearDirW(dirW);
            free(w);
        }
    }
    if (deleteVideo && vid[0]) {
        SvGetVideoRow(vid, NULL, 0, vpath, sizeof(vpath), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL);
        DbRun("DELETE FROM surveil_links WHERE video_id=?", (const char*[]){ vid }, 1);
        DbRun("DELETE FROM surveil_videos WHERE id=?", (const char*[]){ vid }, 1);
        if (vpath[0]) {
            wchar_t vw[MAX_PATH * 2], vbase[MAX_PATH * 2];
            wchar_t* w = (wchar_t*)U82W_Alloc(vpath);
            _snwprintf(vbase, MAX_PATH * 2, L"%s\\surveil\\videos", g_dataDir);
            vbase[MAX_PATH * 2 - 1] = 0;
            if (w) {
                _snwprintf(vw, MAX_PATH * 2, L"%s", w);
                vw[MAX_PATH * 2 - 1] = 0;
                if (SvPathUnderDirW(vbase, vw)) {
                    wchar_t* sl = wcsrchr(vw, L'\\');
                    DeleteFileW(vw);
                    if (sl) { *sl = 0; SvClearDirW(vw); }
                }
                free(w);
            }
        }
    }
    if (case_id[0]) {
        char det[400];
        _snprintf(det, sizeof(det), "监控分析删除[来源=监控分析 分析ID=%s 视频《%s》 视频ID=%s]%s", aid, aname, vid, deleteVideo ? "（含视频记录）" : "");
        det[sizeof(det) - 1] = 0;
        SvCaseEvent(case_id, (user && user[0]) ? user : "admin", "监控分析删除", det);
    }
    if (doAudit) Audit((user && user[0]) ? user : "admin", "SURVEIL_DELETE", "surveil_analysis", aid, aname);
    (void)evid;
    return deleted;
}
static char* SvDeleteAction(cJSON* args, const char* user) {
    const char* id = SvJStr3(args, "id", "analysis_id", NULL);
    int delVideo = SvJBool(args, "delete_video", 0);
    int ch;
    if (!id[0]) return SvFail("缺少分析 id");
    ch = SvDeleteAnalysisInternal(id, user, delVideo, 1);
    if (ch < 1) return SvFail("分析记录不存在");
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddNumberToObject(r, "deleted", ch);
        cJSON_AddStringToObject(r, "message", delVideo ? "分析记录与视频记录已删除" : "分析记录已删除（视频保留）");
        return SvPrint(r);
    }
}
static char* SvVideoDeleteAction(cJSON* args, const char* user) {
    const char* vid = SvJStr3(args, "id", "video_id", NULL);
    char name[256] = "";
    int i, n = 0, delCount = 0;
    char ids[32][96];
    if (!vid[0]) return SvFail("缺少视频 id");
    SvGetVideoRow(vid, name, sizeof(name), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL);
    if (!name[0]) return SvFail("视频记录不存在");
    {
        sqlite3_stmt* q = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT id FROM surveil_analyses WHERE video_id=? LIMIT 32", -1, &q, NULL) == SQLITE_OK) {
            S.bind_text(q, 1, vid, -1, SQLITE_TRANSIENT);
            while (S.step(q) == SQLITE_ROW && n < 32) {
                SvCopy(ids[n], sizeof(ids[n]), SvTxt(q, 0));
                n++;
            }
        }
        S.finalize(q);
        DbUnlock();
    }
    for (i = 0; i < n; i++) delCount += SvDeleteAnalysisInternal(ids[i], user, 0, 1);
    /* 删除视频记录及复制的文件（仅 surveil/videos 下） */
    {
        char vpath[1536] = "";
        wchar_t vw[MAX_PATH * 2], vbase[MAX_PATH * 2];
        SvGetVideoRow(vid, NULL, 0, vpath, sizeof(vpath), NULL, 0, NULL, 0, NULL, 0, NULL, 0, NULL);
        if (vpath[0]) {
            wchar_t* w = (wchar_t*)U82W_Alloc(vpath);
            _snwprintf(vbase, MAX_PATH * 2, L"%s\\surveil\\videos", g_dataDir);
            vbase[MAX_PATH * 2 - 1] = 0;
            if (w) {
                _snwprintf(vw, MAX_PATH * 2, L"%s", w);
                vw[MAX_PATH * 2 - 1] = 0;
                if (SvPathUnderDirW(vbase, vw)) {
                    wchar_t* sl = wcsrchr(vw, L'\\');
                    DeleteFileW(vw);
                    if (sl) { *sl = 0; SvClearDirW(vw); }
                }
                free(w);
            }
        }
    }
    DbRun("DELETE FROM surveil_videos WHERE id=?", (const char*[]){ vid }, 1);
    Audit((user && user[0]) ? user : "admin", "SURVEIL_VIDEO_DELETE", "surveil_video", vid, name);
    {
        cJSON* r = cJSON_CreateObject();
        cJSON_AddBoolToObject(r, "ok", 1);
        cJSON_AddNumberToObject(r, "deleted_analyses", delCount);
        cJSON_AddStringToObject(r, "message", "视频及其全部分析已删除");
        return SvPrint(r);
    }
}

static char* SvSuggestions(cJSON* args) {
    const char* cid = SvJStr(args, "case_id");
    cJSON* r = cJSON_CreateObject();
    cJSON* links = cJSON_CreateArray();
    cJSON* cross = cJSON_CreateArray();
    cJSON* todos = cJSON_CreateArray();
    cJSON* clues = cJSON_CreateArray();
    cJSON* sugs = cJSON_CreateArray();
    cJSON* miss = cJSON_CreateArray();
    cJSON* stats = cJSON_CreateObject();
    sqlite3_stmt* st = NULL;
    if (!cid[0]) return SvFail("缺少 case_id");
    DbLock();
    st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT l.id,l.analysis_id,COALESCE(l.event_id,''),COALESCE(a.video_name,''),COALESCE(e.description,''),l.entity_type,"
            "COALESCE(l.entity_id,''),COALESCE(l.entity_name,''),COALESCE(l.relation,''),COALESCE(l.confidence,0),COALESCE(l.basis,''),"
            "COALESCE(l.source,''),COALESCE(l.status,'pending'),COALESCE(l.created_at,'')"
            " FROM surveil_links l LEFT JOIN surveil_analyses a ON a.id=l.analysis_id LEFT JOIN surveil_events e ON e.id=l.event_id"
            " WHERE l.case_id=? AND l.status='pending' ORDER BY l.created_at DESC, l.id DESC LIMIT 100", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "analysis_id", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "event_id", SvTxt(st, 2));
            cJSON_AddStringToObject(o, "video_name", SvTxt(st, 3));
            cJSON_AddStringToObject(o, "event_description", SvTxt(st, 4));
            cJSON_AddStringToObject(o, "entity_type", SvTxt(st, 5));
            cJSON_AddStringToObject(o, "entity_id", SvTxt(st, 6));
            cJSON_AddStringToObject(o, "entity_name", SvTxt(st, 7));
            cJSON_AddStringToObject(o, "relation", SvTxt(st, 8));
            cJSON_AddNumberToObject(o, "confidence", atof(SvTxt(st, 9)));
            cJSON_AddStringToObject(o, "basis", SvTxt(st, 10));
            cJSON_AddStringToObject(o, "source", SvTxt(st, 11));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 12));
            cJSON_AddStringToObject(o, "created_at", SvTxt(st, 13));
            cJSON_AddItemToArray(links, o);
        }
    }
    S.finalize(st);
    st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT l.id,l.analysis_id,COALESCE(a.video_name,''),COALESCE(l.entity_name,''),COALESCE(l.relation,''),COALESCE(l.basis,''),"
            "COALESCE(l.status,'pending'),COALESCE(l.confidence,0),COALESCE(l.created_at,'')"
            " FROM surveil_links l LEFT JOIN surveil_analyses a ON a.id=l.analysis_id"
            " WHERE l.case_id=? AND (l.relation LIKE '跨视频%' OR l.relation IN ('时间衔接','同一视频重复分析')) ORDER BY l.created_at DESC LIMIT 60", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "analysis_id", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "video_name", SvTxt(st, 2));
            cJSON_AddStringToObject(o, "entity_name", SvTxt(st, 3));
            cJSON_AddStringToObject(o, "relation", SvTxt(st, 4));
            cJSON_AddStringToObject(o, "basis", SvTxt(st, 5));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 6));
            cJSON_AddNumberToObject(o, "confidence", atof(SvTxt(st, 7)));
            cJSON_AddStringToObject(o, "created_at", SvTxt(st, 8));
            cJSON_AddItemToArray(cross, o);
        }
    }
    S.finalize(st);
    st = NULL;
    if (S.prepare_v2(g_db, "SELECT id,COALESCE(agent,''),COALESCE(title,''),COALESCE(status,'pending'),COALESCE(priority,2),COALESCE(meta_json,'{}'),COALESCE(created_at,'')"
                           " FROM agent_todos WHERE case_id=? AND COALESCE(meta_json,'') LIKE '%\"source\":\"surveil\"%' AND status<>'done' ORDER BY priority, created_at DESC LIMIT 100", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON* mj;
            cJSON_AddStringToObject(o, "id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "agent", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "title", SvTxt(st, 2));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 3));
            cJSON_AddNumberToObject(o, "priority", atoi(SvTxt(st, 4)));
            mj = cJSON_Parse(SvTxt(st, 5));
            if (mj) cJSON_AddItemToObject(o, "meta", mj);
            cJSON_AddStringToObject(o, "created_at", SvTxt(st, 6));
            cJSON_AddItemToArray(todos, o);
        }
    }
    S.finalize(st);
    /* 汇总各分析 extra_json 中的 clues / suggestions / missing_periods */
    {
        char* exs[64];
        int nex = 0, ei;
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(extra_json,'') FROM surveil_analyses WHERE case_id=? AND status='done' ORDER BY created_at DESC LIMIT 64", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nex < 64) {
                char* s = _strdup(SvTxt(st, 0));
                if (s) exs[nex++] = s;
            }
        }
        S.finalize(st);
        DbUnlock();
        for (ei = 0; ei < nex; ei++) {
            cJSON* ex = exs[ei][0] ? cJSON_Parse(exs[ei]) : NULL;
            const char* keys[3];
            cJSON* dst[3];
            int ki;
            keys[0] = "clues"; keys[1] = "suggestions"; keys[2] = "missing_periods";
            dst[0] = clues; dst[1] = sugs; dst[2] = miss;
            if (ex) {
                for (ki = 0; ki < 3; ki++) {
                    cJSON* arr = SvItem(ex, keys[ki]);
                    if (arr && cJSON_IsArray(arr)) {
                        int ai, an = cJSON_GetArraySize(arr);
                        for (ai = 0; ai < an && cJSON_GetArraySize(dst[ki]) < 60; ai++) {
                            cJSON* s = cJSON_GetArrayItem(arr, ai);
                            if (cJSON_IsString(s) && s->valuestring && s->valuestring[0]) cJSON_AddItemToArray(dst[ki], cJSON_CreateString(s->valuestring));
                        }
                    }
                }
                cJSON_Delete(ex);
            }
            free(exs[ei]);
        }
    }
    cJSON_AddNumberToObject(stats, "analyses", DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE case_id=?", (const char*[]){ cid }, 1));
    cJSON_AddNumberToObject(stats, "done", DbInt("SELECT COUNT(*) FROM surveil_analyses WHERE case_id=? AND status='done'", (const char*[]){ cid }, 1));
    cJSON_AddNumberToObject(stats, "high_risk_events", DbInt("SELECT COUNT(*) FROM surveil_events WHERE case_id=? AND (risk_level='high' OR risk_level='高')", (const char*[]){ cid }, 1));
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddItemToObject(r, "links", links);
    cJSON_AddItemToObject(r, "cross_links", cross);
    cJSON_AddItemToObject(r, "todos", todos);
    cJSON_AddItemToObject(r, "clues", clues);
    cJSON_AddItemToObject(r, "suggestions", sugs);
    cJSON_AddItemToObject(r, "missing_periods", miss);
    cJSON_AddNumberToObject(stats, "pending_links", cJSON_GetArraySize(links));
    cJSON_AddNumberToObject(stats, "pending_todos", cJSON_GetArraySize(todos));
    cJSON_AddNumberToObject(stats, "cross_links", cJSON_GetArraySize(cross));
    cJSON_AddItemToObject(r, "stats", stats);
    return SvPrint(r);
}

/* 多路视频：轨迹合并 + 时空碰撞（跨视频同车牌/共同关键词/时间衔接/重复视频） */
/* ---------- 跨视频碰撞升级所需的数据结构与辅助 ---------- */
typedef struct { char an[96]; char plate[48]; char vtype[64]; char color[64]; double sec; } SvXVeh;
typedef struct { char an[96]; char tokens[320]; double sec; } SvXPer;
typedef struct { char an[96]; double sec; char occurred[64]; char location[256]; } SvXEv;
static int SvTokHas(const char* list, const char* tok) {
    int tl;
    const char* p;
    if (!tok || !tok[0]) return 0;
    tl = (int)strlen(tok);
    p = list;
    while (p && *p) {
        const char* c = strchr(p, ',');
        int len = c ? (int)(c - p) : (int)strlen(p);
        if (len == tl && !strncmp(p, tok, (size_t)tl)) return 1;
        if (!c) break;
        p = c + 1;
    }
    return 0;
}
static void SvTokAdd(char* list, int cap, const char* tok) {
    int l;
    if (!tok || !tok[0] || !list || cap <= 1) return;
    while (*tok == ' ') tok++;
    l = (int)strlen(tok);
    if (l <= 0 || l > 40) return;
    if (SvTokHas(list, tok)) return;
    if (strlen(list) + (size_t)l + 2 >= (size_t)cap) return;
    if (list[0]) { strncat(list, ",", (size_t)cap - strlen(list) - 1); }
    strncat(list, tok, (size_t)cap - strlen(list) - 1);
}
static int SvTokListLen(const char* list) {
    int n = 0; const char* p = list;
    if (!list || !list[0]) return 0;
    while (*p) { if (*p == ',') n++; p++; }
    return n + 1;
}
static int SvTokOverlap(const char* a, const char* b, char* matched, int mcap) {
    int na, nb, m = 0; const char* p; char tok[64];
    if (matched && mcap > 0) matched[0] = 0;
    na = SvTokListLen(a); nb = SvTokListLen(b);
    if (na <= 0 || nb <= 0) return 0;
    p = a;
    while (p && *p) {
        const char* c = strchr(p, ',');
        int len = c ? (int)(c - p) : (int)strlen(p);
        if (len > 0 && len < (int)sizeof(tok)) {
            memcpy(tok, p, (size_t)len); tok[len] = 0;
            if (SvTokHas(b, tok)) {
                m++;
                if (matched && mcap > 0) {
                    if (matched[0]) strncat(matched, "、", (size_t)mcap - strlen(matched) - 1);
                    strncat(matched, tok, (size_t)mcap - strlen(matched) - 1);
                }
            }
        }
        if (!c) break;
        p = c + 1;
    }
    return m;
}
static void SvCrossFindAn(const char anIds[16][96], int nAn, const char* aid) {
    (void)anIds; (void)nAn; (void)aid;
}
static void SvReviewAdd(cJSON* arr, const char* type, const char* basis, const char* suggestion, double conf, cJSON* videos) {
    cJSON* o;
    if (!arr) return;
    o = cJSON_CreateObject();
    if (!o) return;
    cJSON_AddStringToObject(o, "type", type ? type : "");
    cJSON_AddStringToObject(o, "basis", basis ? basis : "");
    cJSON_AddStringToObject(o, "suggestion", suggestion ? suggestion : "");
    cJSON_AddNumberToObject(o, "confidence", conf);
    if (videos) cJSON_AddItemToObject(o, "videos", cJSON_Duplicate(videos, 1));
    else cJSON_AddItemToObject(o, "videos", cJSON_CreateArray());
    cJSON_AddItemToArray(arr, o);
}
static char* SvCrossAction(cJSON* args, const char* user) {
    const char* cid = SvJStr(args, "case_id");
    cJSON* r = cJSON_CreateObject();
    cJSON* collisions = cJSON_CreateArray();
    cJSON* timeline = cJSON_CreateArray();
    cJSON* miss = cJSON_CreateArray();
    cJSON* review_items = cJSON_CreateArray();
    cJSON* tracks = cJSON_CreateArray();
    sqlite3_stmt* st = NULL;
    char anIds[16][96], anVid[16][96], anName[16][256], anSha[16][66], anKw[16][1024], anScene[16][128];
    int nAn = 0, i, j;
    int linksAdded = 0;
    if (!cid[0]) return SvFail("缺少 case_id");
    DbLock();
    if (S.prepare_v2(g_db, "SELECT id,COALESCE(video_id,''),COALESCE(video_name,''),COALESCE(sha256,''),COALESCE(keywords,''),COALESCE(scene_type,'') "
                           "FROM surveil_analyses WHERE case_id=? AND status='done' ORDER BY created_at LIMIT 16", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && nAn < 16) {
            SvCopy(anIds[nAn], sizeof(anIds[nAn]), SvTxt(st, 0));
            SvCopy(anVid[nAn], sizeof(anVid[nAn]), SvTxt(st, 1));
            SvCopy(anName[nAn], sizeof(anName[nAn]), SvTxt(st, 2));
            SvCopy(anSha[nAn], sizeof(anSha[nAn]), SvTxt(st, 3));
            SvCopy(anKw[nAn], sizeof(anKw[nAn]), SvTxt(st, 4));
            SvCopy(anScene[nAn], sizeof(anScene[nAn]), SvTxt(st, 5));
            nAn++;
        }
    }
    S.finalize(st);
    DbUnlock();
    /* 1) 同车牌碰撞 */
    {
        typedef struct { char plate[48], vtype[64], color[64]; int an; double sec; } PlHit;
        PlHit hits[512];
        int nh = 0, a, b;
        DbLock();
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(plate_no,''),COALESCE(vehicle_type,''),COALESCE(color,''),analysis_id,COALESCE(start_sec,0) "
                               "FROM surveil_plates WHERE case_id=? AND COALESCE(plate_no,'')<>'' ORDER BY plate_no LIMIT 512", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nh < 512) {
                int ai;
                SvCopy(hits[nh].plate, sizeof(hits[nh].plate), SvTxt(st, 0));
                SvCopy(hits[nh].vtype, sizeof(hits[nh].vtype), SvTxt(st, 1));
                SvCopy(hits[nh].color, sizeof(hits[nh].color), SvTxt(st, 2));
                hits[nh].sec = atof(SvTxt(st, 4));
                hits[nh].an = -1;
                for (ai = 0; ai < nAn; ai++) if (!strcmp(anIds[ai], SvTxt(st, 3))) { hits[nh].an = ai; break; }
                nh++;
            }
        }
        S.finalize(st);
        DbUnlock();
        for (a = 0; a < nh; a++) {
            int first = 1;
            cJSON* col = NULL;
            cJSON* vids = NULL;
            for (b = 0; b < nh; b++) {
                if (!strcmp(hits[a].plate, hits[b].plate) && hits[b].an >= 0) {
                    if (first) {
                        col = cJSON_CreateObject();
                        char pbasis[300];
                        cJSON_AddStringToObject(col, "type", "plate");
                        cJSON_AddStringToObject(col, "plate_no", hits[a].plate);
                        cJSON_AddStringToObject(col, "detail", hits[a].vtype[0] ? hits[a].vtype : "车辆");
                        _snprintf(pbasis, sizeof(pbasis), "跨视频同车牌 %s（共多路视频出现）", hits[a].plate);
                        pbasis[sizeof(pbasis) - 1] = 0;
                        cJSON_AddStringToObject(col, "basis", pbasis);
                        cJSON_AddNumberToObject(col, "confidence", 0.85);
                        cJSON_AddBoolToObject(col, "review", 0);
                        vids = cJSON_CreateArray();
                        cJSON_AddItemToObject(col, "videos", vids);
                        first = 0;
                    }
                    {
                        int dup = 0, vi, vn = cJSON_GetArraySize(vids);
                        for (vi = 0; vi < vn; vi++) {
                            cJSON* vo = cJSON_GetArrayItem(vids, vi);
                            if (!strcmp(SvJStr(vo, "analysis_id"), anIds[hits[b].an])) { dup = 1; break; }
                        }
                        if (!dup) {
                            cJSON* vo = cJSON_CreateObject();
                            cJSON* occur = NULL;
                            cJSON_AddStringToObject(vo, "analysis_id", anIds[hits[b].an]);
                            cJSON_AddStringToObject(vo, "video_name", anName[hits[b].an]);
                            cJSON_AddNumberToObject(vo, "start_sec", hits[b].sec);
                            if (anVid[hits[b].an][0]) occur = NULL;
                            cJSON_AddItemToArray(vids, vo);
                        }
                    }
                }
            }
            if (col) {
                if (cJSON_GetArraySize(vids) >= 2) {
                    cJSON_AddItemToArray(collisions, col);
                    /* 持久化跨视频同车牌关联 */
                    {
                        int vi, vn = cJSON_GetArraySize(vids);
                        for (vi = 0; vi < vn; vi++) {
                            cJSON* vo = cJSON_GetArrayItem(vids, vi);
                            char basis[360];
                            _snprintf(basis, sizeof(basis), "跨视频同车牌 %s（共 %d 路视频出现）", hits[a].plate, vn);
                            basis[sizeof(basis) - 1] = 0;
                            linksAdded += SvAddLink(SvJStr(vo, "analysis_id"), cid, "", "", "plate", "", hits[a].plate, "跨视频同车牌", 0.85, basis, "rule", "pending");
                        }
                    }
                } else {
                    cJSON_Delete(col);
                }
                /* 跳过同 plate 的后续项 */
                for (b = a + 1; b < nh; b++) if (!strcmp(hits[a].plate, hits[b].plate)) hits[b].an = -1;
            }
        }
    }
    /* 2) 共同关键词碰撞 */
    {
        char toks[16][32][64];
        int nt[16];
        for (i = 0; i < nAn; i++) nt[i] = SvSplitKeywords(anKw[i], toks[i], 32);
        for (i = 0; i < nAn; i++) {
            int t;
            for (t = 0; t < nt[i]; t++) {
                int cnt = 0, seen = 0;
                cJSON* col;
                cJSON* vids;
                for (j = 0; j < i; j++) {
                    int u, has = 0;
                    for (u = 0; u < nt[j]; u++) if (!strcmp(toks[j][u], toks[i][t])) { has = 1; break; }
                    if (has) seen = 1;
                }
                if (seen) continue; /* 只在首次出现的分析上生成 */
                for (j = 0; j < nAn; j++) {
                    int u, has = 0;
                    for (u = 0; u < nt[j]; u++) if (!strcmp(toks[j][u], toks[i][t])) { has = 1; break; }
                    if (has) cnt++;
                }
                if (cnt >= 2 && strlen(toks[i][t]) >= 3) {
                    col = cJSON_CreateObject();
                    cJSON_AddStringToObject(col, "type", "keyword");
                    cJSON_AddStringToObject(col, "keyword", toks[i][t]);
                    vids = cJSON_CreateArray();
                    for (j = 0; j < nAn; j++) {
                        int u, has = 0;
                        for (u = 0; u < nt[j]; u++) if (!strcmp(toks[j][u], toks[i][t])) { has = 1; break; }
                        if (has) {
                            cJSON* vo = cJSON_CreateObject();
                            cJSON_AddStringToObject(vo, "analysis_id", anIds[j]);
                            cJSON_AddStringToObject(vo, "video_name", anName[j]);
                            cJSON_AddItemToArray(vids, vo);
                        }
                    }
                    cJSON_AddItemToObject(col, "videos", vids);
                    cJSON_AddItemToArray(collisions, col);
                    for (j = 0; j < nAn; j++) {
                        int u, has = 0;
                        for (u = 0; u < nt[j]; u++) if (!strcmp(toks[j][u], toks[i][t])) { has = 1; break; }
                        if (has) {
                            char basis[300];
                            _snprintf(basis, sizeof(basis), "多路视频共同关键词：%s（共 %d 路）", toks[i][t], cnt);
                            basis[sizeof(basis) - 1] = 0;
                            linksAdded += SvAddLink(anIds[j], cid, "", anVid[j], "analysis", anIds[i], anName[i], "跨视频相似线索", 0.6, basis, "rule", "pending");
                        }
                    }
                }
            }
        }
    }
    /* 3) 时间衔接 + 重复视频 */
    for (i = 0; i < nAn; i++) {
        for (j = i + 1; j < nAn; j++) {
            if (anSha[i][0] && anSha[j][0] && !strcmp(anSha[i], anSha[j])) {
                cJSON* col = cJSON_CreateObject();
                cJSON* vids = cJSON_CreateArray();
                cJSON* v1 = cJSON_CreateObject();
                cJSON* v2 = cJSON_CreateObject();
                cJSON_AddStringToObject(v1, "analysis_id", anIds[i]);
                cJSON_AddStringToObject(v1, "video_name", anName[i]);
                cJSON_AddStringToObject(v2, "analysis_id", anIds[j]);
                cJSON_AddStringToObject(v2, "video_name", anName[j]);
                cJSON_AddItemToArray(vids, v1);
                cJSON_AddItemToArray(vids, v2);
                cJSON_AddStringToObject(col, "type", "duplicate_video");
                cJSON_AddStringToObject(col, "sha256", anSha[i]);
                cJSON_AddItemToObject(col, "videos", vids);
                cJSON_AddItemToArray(collisions, col);
                linksAdded += SvAddLink(anIds[i], cid, "", anVid[i], "video", anIds[j], anName[j], "同一视频重复分析", 0.95, "相同 SHA-256 的视频", "rule", "pending");
                linksAdded += SvAddLink(anIds[j], cid, "", anVid[j], "video", anIds[i], anName[i], "同一视频重复分析", 0.95, "相同 SHA-256 的视频", "rule", "pending");
            }
            /* 时间衔接：取两分析最早事件时间 */
            {
                char t1[64] = "", t2[64] = "";
                char* x;
                x = DbScalar("SELECT COALESCE(occurred_at,'') FROM surveil_events WHERE analysis_id=? AND occurred_at<>'' ORDER BY occurred_at LIMIT 1", (const char*[]){ anIds[i] }, 1);
                if (x) { SvCopy(t1, sizeof(t1), x); free(x); }
                x = DbScalar("SELECT COALESCE(occurred_at,'') FROM surveil_events WHERE analysis_id=? AND occurred_at<>'' ORDER BY occurred_at LIMIT 1", (const char*[]){ anIds[j] }, 1);
                if (x) { SvCopy(t2, sizeof(t2), x); free(x); }
                if (t1[0] && t2[0]) {
                    time_t a = SvParseTime(t1), b = SvParseTime(t2);
                    if (a > 0 && b > 0) {
                        long diff = (long)(a > b ? a - b : b - a);
                        if (diff <= 24 * 3600) {
                            cJSON* col = cJSON_CreateObject();
                            cJSON* vids = cJSON_CreateArray();
                            cJSON* v1 = cJSON_CreateObject();
                            cJSON* v2 = cJSON_CreateObject();
                            cJSON_AddStringToObject(col, "type", "time");
                            cJSON_AddStringToObject(col, "detail", diff / 60 < 60 ? "两路视频事件时间相近（存在时空衔接可能）" : "两路视频事件时间相差在 24 小时内");
                            cJSON_AddNumberToObject(col, "diff_minutes", diff / 60);
                            cJSON_AddStringToObject(v1, "analysis_id", anIds[i]);
                            cJSON_AddStringToObject(v1, "video_name", anName[i]);
                            cJSON_AddStringToObject(v1, "occurred_at", t1);
                            cJSON_AddStringToObject(v2, "analysis_id", anIds[j]);
                            cJSON_AddStringToObject(v2, "video_name", anName[j]);
                            cJSON_AddStringToObject(v2, "occurred_at", t2);
                            cJSON_AddItemToArray(vids, v1);
                            cJSON_AddItemToArray(vids, v2);
                            cJSON_AddItemToObject(col, "videos", vids);
                            cJSON_AddItemToArray(collisions, col);
                            linksAdded += SvAddLink(anIds[i], cid, "", anVid[i], "analysis", anIds[j], anName[j], "时间衔接", 0.55, "两路视频事件发生时间相差在 24 小时内", "rule", "pending");
                            linksAdded += SvAddLink(anIds[j], cid, "", anVid[j], "analysis", anIds[i], anName[i], "时间衔接", 0.55, "两路视频事件发生时间相差在 24 小时内", "rule", "pending");
                        }
                    }
                }
            }
        }
    }
    /* 3.5) 升级碰撞：近似车牌 / 车辆属性 / 人员衣着特征 / 相同地点机位 / 待核查项 / 轨迹链 */
    {
        char anLocs[16][600];
        char anOcc[16][64];
        char anLoc0[16][256];
        SvXVeh* vh = (SvXVeh*)calloc(1200, sizeof(SvXVeh));
        SvXPer* pe = (SvXPer*)calloc(800, sizeof(SvXPer));
        int nvh = 0, npe = 0;
        int a, b, k;
        for (i = 0; i < 16; i++) { anLocs[i][0] = 0; anOcc[i][0] = 0; anLoc0[i][0] = 0; }
        if (vh && pe) {
            DbLock();
            st = NULL;
            if (S.prepare_v2(g_db,
                    "SELECT COALESCE(e.analysis_id,''),COALESCE(e.start_sec,0),COALESCE(e.occurred_at,''),COALESCE(e.location,''),"
                    "COALESCE(e.persons_json,'[]'),COALESCE(e.vehicles_json,'[]') FROM surveil_events e "
                    "JOIN surveil_analyses a ON a.id=e.analysis_id WHERE e.case_id=? AND a.status='done' ORDER BY e.start_sec LIMIT 600", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                while (S.step(st) == SQLITE_ROW) {
                    int ai = -1;
                    const char* aid2 = SvTxt(st, 0);
                    for (a = 0; a < nAn; a++) if (!strcmp(anIds[a], aid2)) { ai = a; break; }
                    if (ai < 0) continue;
                    {
                        const char* occ = SvTxt(st, 2);
                        const char* loc = SvTxt(st, 3);
                        if (!anOcc[ai][0] && occ[0]) SvCopy(anOcc[ai], sizeof(anOcc[ai]), occ);
                        if (!anLoc0[ai][0] && loc[0] && strcmp(loc, "无法确认")) SvCopy(anLoc0[ai], sizeof(anLoc0[ai]), loc);
                        if (loc[0] && strcmp(loc, "无法确认") && !strstr(anLocs[ai], loc)) {
                            if (anLocs[ai][0]) strncat(anLocs[ai], "|", sizeof(anLocs[ai]) - strlen(anLocs[ai]) - 1);
                            strncat(anLocs[ai], loc, sizeof(anLocs[ai]) - strlen(anLocs[ai]) - 1);
                        }
                    }
                    {
                        cJSON* varr = cJSON_Parse(SvTxt(st, 5));
                        if (varr && cJSON_IsArray(varr)) {
                            int vn = cJSON_GetArraySize(varr), vi;
                            for (vi = 0; vi < vn && nvh < 1200; vi++) {
                                cJSON* vo = cJSON_GetArrayItem(varr, vi);
                                const char* plate = SvJStr(vo, "plate");
                                SvXVeh* v = &vh[nvh];
                                SvCopy(v->an, sizeof(v->an), anIds[ai]);
                                SvCopy(v->plate, sizeof(v->plate), plate);
                                SvCopy(v->vtype, sizeof(v->vtype), SvJStr3(vo, "type", "vehicle_type", NULL));
                                SvCopy(v->color, sizeof(v->color), SvJStr(vo, "color"));
                                v->sec = atof(SvTxt(st, 1));
                                if (v->plate[0] || v->vtype[0] || v->color[0]) nvh++;
                            }
                        }
                        if (varr) cJSON_Delete(varr);
                    }
                    {
                        cJSON* parr = cJSON_Parse(SvTxt(st, 4));
                        if (parr && cJSON_IsArray(parr)) {
                            int pn = cJSON_GetArraySize(parr), pi;
                            for (pi = 0; pi < pn && npe < 800; pi++) {
                                cJSON* po = cJSON_GetArrayItem(parr, pi);
                                cJSON* cl = SvItem(po, "clothing");
                                cJSON* ft = SvItem(po, "features");
                                SvXPer* pr = &pe[npe];
                                int ci;
                                pr->tokens[0] = 0;
                                if (cl && cJSON_IsArray(cl)) {
                                    int cn = cJSON_GetArraySize(cl);
                                    for (ci = 0; ci < cn; ci++) {
                                        cJSON* c = cJSON_GetArrayItem(cl, ci);
                                        const char* color = SvJStr(c, "color");
                                        if (color[0] && strlen(color) >= 2) SvTokAdd(pr->tokens, sizeof(pr->tokens), color);
                                    }
                                }
                                if (ft && cJSON_IsArray(ft)) {
                                    int fn = cJSON_GetArraySize(ft), fi;
                                    for (fi = 0; fi < fn; fi++) {
                                        cJSON* fstr = cJSON_GetArrayItem(ft, fi);
                                        if (cJSON_IsString(fstr) && fstr->valuestring && strlen(fstr->valuestring) >= 3 && strlen(fstr->valuestring) <= 24)
                                            SvTokAdd(pr->tokens, sizeof(pr->tokens), fstr->valuestring);
                                    }
                                }
                                if (SvTokListLen(pr->tokens) >= 2) {
                                    SvCopy(pr->an, sizeof(pr->an), anIds[ai]);
                                    pr->sec = atof(SvTxt(st, 1));
                                    npe++;
                                }
                            }
                        }
                        if (parr) cJSON_Delete(parr);
                    }
                }
            }
            S.finalize(st);
            DbUnlock();

            /* (a) 近似车牌（OCR 易混字符/1 位差异，需人工复核） */
            for (a = 0; a < nvh; a++) {
                if (!vh[a].plate[0]) continue;
                for (b = a + 1; b < nvh; b++) {
                    cJSON* col, *vids, *v1, *v2;
                    char basis[400], sne[64], snd[64];
                    int ai2, bi2;
                    if (!vh[b].plate[0] || !strcmp(vh[a].an, vh[b].an)) continue;
                    if (!SvPlateFuzzy(vh[a].plate, vh[b].plate)) continue;
                    for (ai2 = 0; ai2 < nAn; ai2++) if (!strcmp(anIds[ai2], vh[a].an)) break;
                    for (bi2 = 0; bi2 < nAn; bi2++) if (!strcmp(anIds[bi2], vh[b].an)) break;
                    if (ai2 >= nAn || bi2 >= nAn) continue;
                    SvCopy(sne, sizeof(sne), vh[a].plate); SvCopy(snd, sizeof(snd), vh[b].plate);
                    col = cJSON_CreateObject();
                    cJSON_AddStringToObject(col, "type", "plate_fuzzy");
                    cJSON_AddStringToObject(col, "plate_no", sne);
                    cJSON_AddStringToObject(col, "plate_other", snd);
                    cJSON_AddNumberToObject(col, "confidence", 0.7);
                    cJSON_AddBoolToObject(col, "review", 1);
                    _snprintf(basis, sizeof(basis), "近似车牌：%s ↔ %s（OCR 易混字符或 1 位差异，需人工核对原视频）", sne, snd);
                    basis[sizeof(basis) - 1] = 0;
                    cJSON_AddStringToObject(col, "basis", basis);
                    vids = cJSON_CreateArray();
                    v1 = cJSON_CreateObject();
                    cJSON_AddStringToObject(v1, "analysis_id", anIds[ai2]);
                    cJSON_AddStringToObject(v1, "video_name", anName[ai2]);
                    cJSON_AddNumberToObject(v1, "sec", vh[a].sec);
                    cJSON_AddStringToObject(v1, "occurred_at", anOcc[ai2]);
                    cJSON_AddStringToObject(v1, "location", anLoc0[ai2]);
                    cJSON_AddItemToArray(vids, v1);
                    v2 = cJSON_CreateObject();
                    cJSON_AddStringToObject(v2, "analysis_id", anIds[bi2]);
                    cJSON_AddStringToObject(v2, "video_name", anName[bi2]);
                    cJSON_AddNumberToObject(v2, "sec", vh[b].sec);
                    cJSON_AddStringToObject(v2, "occurred_at", anOcc[bi2]);
                    cJSON_AddStringToObject(v2, "location", anLoc0[bi2]);
                    cJSON_AddItemToArray(vids, v2);
                    cJSON_AddItemToObject(col, "videos", vids);
                    cJSON_AddItemToArray(collisions, col);
                    SvReviewAdd(review_items, "plate_fuzzy", basis, "调取两路原视频逐帧核对车牌字符/是否同一车辆", 0.7, vids);
                    linksAdded += SvAddLink(anIds[ai2], cid, "", anVid[ai2], "plate", "", sne, "跨视频近似车牌（待核查）", 0.7, basis, "rule", "pending");
                    linksAdded += SvAddLink(anIds[bi2], cid, "", anVid[bi2], "plate", "", snd, "跨视频近似车牌（待核查）", 0.7, basis, "rule", "pending");
                }
            }
            /* (b) 车辆属性相似（车型+颜色一致） */
            for (a = 0; a < nvh; a++) {
                if (!vh[a].vtype[0] || !vh[a].color[0]) continue;
                for (b = a + 1; b < nvh; b++) {
                    cJSON* col, *vids, *v1, *v2;
                    char basis[400];
                    int ai2, bi2;
                    if (!vh[b].vtype[0] || !vh[b].color[0]) continue;
                    if (!strcmp(vh[a].an, vh[b].an)) continue;
                    if (_stricmp(vh[a].vtype, vh[b].vtype) != 0 || _stricmp(vh[a].color, vh[b].color) != 0) continue;
                    if (vh[a].plate[0] && vh[b].plate[0] && !strcmp(vh[a].plate, vh[b].plate)) continue;
                    for (ai2 = 0; ai2 < nAn; ai2++) if (!strcmp(anIds[ai2], vh[a].an)) break;
                    for (bi2 = 0; bi2 < nAn; bi2++) if (!strcmp(anIds[bi2], vh[b].an)) break;
                    if (ai2 >= nAn || bi2 >= nAn) continue;
                    col = cJSON_CreateObject();
                    cJSON_AddStringToObject(col, "type", "vehicle_attribute");
                    cJSON_AddStringToObject(col, "vehicle", vh[a].vtype);
                    cJSON_AddStringToObject(col, "color", vh[a].color);
                    cJSON_AddNumberToObject(col, "confidence", 0.5);
                    cJSON_AddBoolToObject(col, "review", 1);
                    if (vh[a].plate[0] && vh[b].plate[0]) {
                        _snprintf(basis, sizeof(basis), "两路视频出现同车型同颜色车辆（%s/%s），但车牌不同（%s ↔ %s），需核查是否套牌/误识别/遮挡",
                                  vh[a].vtype, vh[a].color, vh[a].plate, vh[b].plate);
                    } else {
                        _snprintf(basis, sizeof(basis), "两路视频出现同车型同颜色车辆（%s/%s），车牌未同时读出，需人工核查",
                                  vh[a].vtype, vh[a].color);
                    }
                    basis[sizeof(basis) - 1] = 0;
                    cJSON_AddStringToObject(col, "basis", basis);
                    vids = cJSON_CreateArray();
                    v1 = cJSON_CreateObject();
                    cJSON_AddStringToObject(v1, "analysis_id", anIds[ai2]);
                    cJSON_AddStringToObject(v1, "video_name", anName[ai2]);
                    cJSON_AddNumberToObject(v1, "sec", vh[a].sec);
                    cJSON_AddStringToObject(v1, "occurred_at", anOcc[ai2]);
                    cJSON_AddStringToObject(v1, "location", anLoc0[ai2]);
                    cJSON_AddItemToArray(vids, v1);
                    v2 = cJSON_CreateObject();
                    cJSON_AddStringToObject(v2, "analysis_id", anIds[bi2]);
                    cJSON_AddStringToObject(v2, "video_name", anName[bi2]);
                    cJSON_AddNumberToObject(v2, "sec", vh[b].sec);
                    cJSON_AddStringToObject(v2, "occurred_at", anOcc[bi2]);
                    cJSON_AddStringToObject(v2, "location", anLoc0[bi2]);
                    cJSON_AddItemToArray(vids, v2);
                    cJSON_AddItemToObject(col, "videos", vids);
                    cJSON_AddItemToArray(collisions, col);
                    SvReviewAdd(review_items, "vehicle_attribute", basis, "核查车辆细部特征（划痕/贴纸/年检标）与原视频", 0.5, vids);
                    linksAdded += SvAddLink(anIds[ai2], cid, "", anVid[ai2], "vehicle", "", vh[a].vtype, "跨视频车辆属性相似", 0.5, basis, "rule", "pending");
                    linksAdded += SvAddLink(anIds[bi2], cid, "", anVid[bi2], "vehicle", "", vh[b].vtype, "跨视频车辆属性相似", 0.5, basis, "rule", "pending");
                }
            }
            /* (c) 人员衣着/特征相似 */
            {
                int pairSeen = 0;
                for (a = 0; a < npe && pairSeen < 60; a++) {
                    for (b = a + 1; b < npe && pairSeen < 60; b++) {
                        char matched[200] = "";
                        int m, na, nb, ai2, bi2;
                        double score;
                        cJSON* col, *vids, *v1, *v2;
                        char basis[400];
                        if (!strcmp(pe[a].an, pe[b].an)) continue;
                        na = SvTokListLen(pe[a].tokens); nb = SvTokListLen(pe[b].tokens);
                        m = SvTokOverlap(pe[a].tokens, pe[b].tokens, matched, sizeof(matched));
                        if (m < 2) continue;
                        score = 2.0 * m / (double)(na + nb);
                        if (score < 0.6) continue;
                        for (ai2 = 0; ai2 < nAn; ai2++) if (!strcmp(anIds[ai2], pe[a].an)) break;
                        for (bi2 = 0; bi2 < nAn; bi2++) if (!strcmp(anIds[bi2], pe[b].an)) break;
                        if (ai2 >= nAn || bi2 >= nAn) continue;
                        col = cJSON_CreateObject();
                        cJSON_AddStringToObject(col, "type", "person_attribute");
                        cJSON_AddNumberToObject(col, "confidence", 0.45);
                        cJSON_AddBoolToObject(col, "review", 1);
                        _snprintf(basis, sizeof(basis), "人员衣着/特征相似：%s（相似度 %.2f，仅为属性线索，须人工辨别）", matched, score);
                        basis[sizeof(basis) - 1] = 0;
                        cJSON_AddStringToObject(col, "basis", basis);
                        vids = cJSON_CreateArray();
                        v1 = cJSON_CreateObject();
                        cJSON_AddStringToObject(v1, "analysis_id", anIds[ai2]);
                        cJSON_AddStringToObject(v1, "video_name", anName[ai2]);
                        cJSON_AddNumberToObject(v1, "sec", pe[a].sec);
                        cJSON_AddStringToObject(v1, "occurred_at", anOcc[ai2]);
                        cJSON_AddStringToObject(v1, "location", anLoc0[ai2]);
                        cJSON_AddItemToArray(vids, v1);
                        v2 = cJSON_CreateObject();
                        cJSON_AddStringToObject(v2, "analysis_id", anIds[bi2]);
                        cJSON_AddStringToObject(v2, "video_name", anName[bi2]);
                        cJSON_AddNumberToObject(v2, "sec", pe[b].sec);
                        cJSON_AddStringToObject(v2, "occurred_at", anOcc[bi2]);
                        cJSON_AddStringToObject(v2, "location", anLoc0[bi2]);
                        cJSON_AddItemToArray(vids, v2);
                        cJSON_AddItemToObject(col, "videos", vids);
                        cJSON_AddItemToArray(collisions, col);
                        SvReviewAdd(review_items, "person_attribute", basis, "对比两路视频中人员衣着细节/随身物品/步态，必要时人工辨认", 0.45, vids);
                        linksAdded += SvAddLink(anIds[ai2], cid, "", anVid[ai2], "person", "", matched, "跨视频人员属性相似（待核查）", 0.45, basis, "rule", "pending");
                        linksAdded += SvAddLink(anIds[bi2], cid, "", anVid[bi2], "person", "", matched, "跨视频人员属性相似（待核查）", 0.45, basis, "rule", "pending");
                        pairSeen++;
                    }
                }
            }
            /* (d) 相同地点/机位 */
            for (a = 0; a < nAn; a++) {
                for (b = a + 1; b < nAn; b++) {
                    int foundSame = 0;
                    char sameLoc[128] = "";
                    const char* p1;
                    if (!anLocs[a][0] || !anLocs[b][0]) continue;
                    p1 = anLocs[a];
                    while (p1 && *p1 && !foundSame) {
                        const char* e1 = strchr(p1, '|');
                        int l1 = e1 ? (int)(e1 - p1) : (int)strlen(p1);
                        char ta[160];
                        const char* p2;
                        if (l1 >= (int)sizeof(ta)) l1 = (int)sizeof(ta) - 1;
                        memcpy(ta, p1, (size_t)l1); ta[l1] = 0;
                        p2 = anLocs[b];
                        while (p2 && *p2) {
                            const char* e2 = strchr(p2, '|');
                            int l2 = e2 ? (int)(e2 - p2) : (int)strlen(p2);
                            char tb2[160];
                            if (l2 >= (int)sizeof(tb2)) l2 = (int)sizeof(tb2) - 1;
                            memcpy(tb2, p2, (size_t)l2); tb2[l2] = 0;
                            if (l1 >= 2 && l2 >= 2 && (!strcmp(ta, tb2) || strstr(ta, tb2) || strstr(tb2, ta))) {
                                SvCopy(sameLoc, sizeof(sameLoc), ta);
                                foundSame = 1;
                                break;
                            }
                            p2 = e2 ? e2 + 1 : NULL;
                        }
                        p1 = e1 ? e1 + 1 : NULL;
                    }
                    if (foundSame) {
                        cJSON* col = cJSON_CreateObject();
                        cJSON* vids = cJSON_CreateArray();
                        cJSON* v1 = cJSON_CreateObject();
                        cJSON* v2 = cJSON_CreateObject();
                        char basis[400];
                        double timescore = 0.55;
                        if (anOcc[a][0] && anOcc[b][0]) {
                            time_t ta = SvParseTime(anOcc[a]), tb = SvParseTime(anOcc[b]);
                            if (ta > 0 && tb > 0) {
                                long diff = (long)(ta > tb ? ta - tb : tb - ta);
                                if (diff <= 24 * 3600) timescore = 0.65;
                            }
                        }
                        cJSON_AddStringToObject(col, "type", "location");
                        cJSON_AddStringToObject(col, "location", sameLoc);
                        cJSON_AddNumberToObject(col, "confidence", timescore);
                        cJSON_AddBoolToObject(col, "review", 1);
                        _snprintf(basis, sizeof(basis), "两路视频地点/机位线索相同：%s（需人工确认是否同一位置/相邻机位）", sameLoc);
                        basis[sizeof(basis) - 1] = 0;
                        cJSON_AddStringToObject(col, "basis", basis);
                        cJSON_AddStringToObject(v1, "analysis_id", anIds[a]);
                        cJSON_AddStringToObject(v1, "video_name", anName[a]);
                        cJSON_AddStringToObject(v1, "occurred_at", anOcc[a]);
                        cJSON_AddStringToObject(v1, "location", anLoc0[a]);
                        cJSON_AddStringToObject(v2, "analysis_id", anIds[b]);
                        cJSON_AddStringToObject(v2, "video_name", anName[b]);
                        cJSON_AddStringToObject(v2, "occurred_at", anOcc[b]);
                        cJSON_AddStringToObject(v2, "location", anLoc0[b]);
                        cJSON_AddItemToArray(vids, v1);
                        cJSON_AddItemToArray(vids, v2);
                        cJSON_AddItemToObject(col, "videos", vids);
                        cJSON_AddItemToArray(collisions, col);
                        SvReviewAdd(review_items, "location", basis, "核对机位朝向、参照物与案发地点是否一致", timescore, vids);
                        linksAdded += SvAddLink(anIds[a], cid, "", anVid[a], "location", "", sameLoc, "相同地点/机位（待核查）", timescore, basis, "rule", "pending");
                        linksAdded += SvAddLink(anIds[b], cid, "", anVid[b], "location", "", sameLoc, "相同地点/机位（待核查）", timescore, basis, "rule", "pending");
                    }
                }
            }
        }
        if (vh) free(vh);
        if (pe) free(pe);

        /* 从碰撞结果生成待核查项（含已有时间衔接/关键词/同车牌）与轨迹链 */
        {
            int ncol = cJSON_GetArraySize(collisions), ci;
            for (ci = 0; ci < ncol; ci++) {
                cJSON* c = cJSON_GetArrayItem(collisions, ci);
                const char* ctype = SvJStr(c, "type");
                cJSON* vids = SvItem(c, "videos");
                int vn = (vids && cJSON_IsArray(vids)) ? cJSON_GetArraySize(vids) : 0;
                if (!strcmp(ctype, "time")) {
                    char basis[300], sug[300];
                    int mins = (int)SvJNum(c, "diff_minutes", 0);
                    _snprintf(basis, sizeof(basis), "两路视频事件时间相差约 %d 分钟（24小时内）", mins);
                    _snprintf(sug, sizeof(sug), "核查两处监控之间可行的移动路线与路程时间，判断是否具备时空衔接可能");
                    SvReviewAdd(review_items, "time", basis, sug, 0.55, vids);
                }
                if (vn >= 2 && (!strcmp(ctype, "plate") || !strcmp(ctype, "plate_fuzzy") || !strcmp(ctype, "vehicle_attribute") ||
                                !strcmp(ctype, "person_attribute") || !strcmp(ctype, "keyword") || !strcmp(ctype, "location"))) {
                    cJSON* tr = cJSON_CreateObject();
                    cJSON* pts = cJSON_CreateArray();
                    char label[300], key[200], basis[400];
                    double conf = SvJNum(c, "confidence", 0);
                    int vi;
                    char* tstr;
                    if (conf <= 0) conf = !strcmp(ctype, "plate") ? 0.85 : (!strcmp(ctype, "keyword") ? 0.6 : 0.5);
                    if (!strcmp(ctype, "plate")) _snprintf(key, sizeof(key), "plate:%s", SvJStr(c, "plate_no"));
                    else if (!strcmp(ctype, "plate_fuzzy")) _snprintf(key, sizeof(key), "plate_fuzzy:%s~%s", SvJStr(c, "plate_no"), SvJStr(c, "plate_other"));
                    else if (!strcmp(ctype, "vehicle_attribute")) _snprintf(key, sizeof(key), "vehicle:%s/%s", SvJStr(c, "vehicle"), SvJStr(c, "color"));
                    else if (!strcmp(ctype, "person_attribute")) _snprintf(key, sizeof(key), "person:%s", SvJStr(c, "basis"));
                    else if (!strcmp(ctype, "location")) _snprintf(key, sizeof(key), "location:%s", SvJStr(c, "location"));
                    else _snprintf(key, sizeof(key), "keyword:%s", SvJStr(c, "keyword"));
                    if (!strcmp(ctype, "plate")) _snprintf(label, sizeof(label), "同车牌 %s 跨视频轨迹", SvJStr(c, "plate_no"));
                    else if (!strcmp(ctype, "plate_fuzzy")) _snprintf(label, sizeof(label), "近似车牌 %s ↔ %s 跨视频轨迹（待核查）", SvJStr(c, "plate_no"), SvJStr(c, "plate_other"));
                    else if (!strcmp(ctype, "vehicle_attribute")) _snprintf(label, sizeof(label), "同车型同颜色车辆（%s/%s）轨迹（待核查）", SvJStr(c, "vehicle"), SvJStr(c, "color"));
                    else if (!strcmp(ctype, "person_attribute")) _snprintf(label, sizeof(label), "衣着特征相似人员轨迹（待核查）");
                    else if (!strcmp(ctype, "location")) _snprintf(label, sizeof(label), "相同地点/机位 %s 关联轨迹（待核查）", SvJStr(c, "location"));
                    else _snprintf(label, sizeof(label), "共同关键词「%s」关联轨迹", SvJStr(c, "keyword"));
                    label[sizeof(label) - 1] = 0;
                    if (SvJStr(c, "basis")[0]) SvCopy(basis, sizeof(basis), SvJStr(c, "basis"));
                    else if (SvJStr(c, "detail")[0]) SvCopy(basis, sizeof(basis), SvJStr(c, "detail"));
                    else _snprintf(basis, sizeof(basis), "%s", label);
                    basis[sizeof(basis) - 1] = 0;
                    cJSON_AddStringToObject(tr, "key", key);
                    cJSON_AddStringToObject(tr, "type", ctype);
                    cJSON_AddStringToObject(tr, "label", label);
                    cJSON_AddStringToObject(tr, "basis", basis);
                    cJSON_AddNumberToObject(tr, "confidence", conf);
                    cJSON_AddBoolToObject(tr, "review", (SvJBool(c, "review", 0) || !strcmp(ctype, "plate_fuzzy") || !strcmp(ctype, "location") || !strcmp(ctype, "vehicle_attribute") || !strcmp(ctype, "person_attribute")) ? 1 : 0);
                    for (vi = 0; vi < vn; vi++) {
                        cJSON* v = cJSON_GetArrayItem(vids, vi);
                        cJSON* pt = cJSON_CreateObject();
                        const char* vid2 = SvJStr(v, "analysis_id");
                        const char* occ = SvJStr(v, "occurred_at");
                        const char* loc = SvJStr(v, "location");
                        int ai3 = -1;
                        for (k = 0; k < nAn; k++) if (!strcmp(anIds[k], vid2)) { ai3 = k; break; }
                        cJSON_AddStringToObject(pt, "analysis_id", vid2);
                        cJSON_AddStringToObject(pt, "video_name", SvJStr(v, "video_name"));
                        cJSON_AddNumberToObject(pt, "sec", SvJNum(v, "start_sec", 0));
                        if (!occ[0] && ai3 >= 0) {
                            char* x = DbScalar("SELECT COALESCE(occurred_at,'') FROM surveil_events WHERE analysis_id=? AND occurred_at<>'' ORDER BY occurred_at LIMIT 1", (const char*[]){ anIds[ai3] }, 1);
                            if (x) { cJSON_AddStringToObject(pt, "occurred_at", x); free(x); }
                            else cJSON_AddStringToObject(pt, "occurred_at", "");
                        } else cJSON_AddStringToObject(pt, "occurred_at", occ);
                        if (!loc[0] && ai3 >= 0) {
                            char* x = DbScalar("SELECT COALESCE(location,'') FROM surveil_events WHERE analysis_id=? AND location<>'' LIMIT 1", (const char*[]){ anIds[ai3] }, 1);
                            if (x) { cJSON_AddStringToObject(pt, "location", x); free(x); }
                            else cJSON_AddStringToObject(pt, "location", "");
                        } else cJSON_AddStringToObject(pt, "location", loc);
                        cJSON_AddItemToArray(pts, pt);
                    }
                    cJSON_AddItemToObject(tr, "points", pts);
                    tstr = cJSON_PrintUnformatted(pts);
                    (void)tstr;
                    if (tstr) free(tstr);
                    if (cJSON_GetArraySize(tracks) < 30) cJSON_AddItemToArray(tracks, tr);
                    else cJSON_Delete(tr);
                }
            }
        }
    }
    /* 4) 合并轨迹时间线（按发生时间/视频内秒数排序） */
    DbLock();
    st = NULL;
    if (S.prepare_v2(g_db,
            "SELECT e.id,e.analysis_id,COALESCE(a.video_name,''),COALESCE(e.start_sec,0),COALESCE(e.end_sec,0),COALESCE(e.occurred_at,''),"
            "COALESCE(e.location,''),COALESCE(e.description,''),COALESCE(e.risk_level,''),COALESCE(e.status,'confirmed'),COALESCE(e.source_frame,-1)"
            " FROM surveil_events e JOIN surveil_analyses a ON a.id=e.analysis_id WHERE e.case_id=? AND a.status='done'"
            " ORDER BY CASE WHEN COALESCE(e.occurred_at,'')='' THEN '9999-99-99' ELSE e.occurred_at END, e.start_sec LIMIT 200", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "event_id", SvTxt(st, 0));
            cJSON_AddStringToObject(o, "analysis_id", SvTxt(st, 1));
            cJSON_AddStringToObject(o, "video_name", SvTxt(st, 2));
            cJSON_AddNumberToObject(o, "start_sec", atof(SvTxt(st, 3)));
            cJSON_AddNumberToObject(o, "end_sec", atof(SvTxt(st, 4)));
            cJSON_AddStringToObject(o, "occurred_at", SvTxt(st, 5));
            cJSON_AddStringToObject(o, "location", SvTxt(st, 6));
            cJSON_AddStringToObject(o, "description", SvTxt(st, 7));
            cJSON_AddStringToObject(o, "risk_level", SvTxt(st, 8));
            cJSON_AddStringToObject(o, "status", SvTxt(st, 9));
            cJSON_AddNumberToObject(o, "source_frame", atoi(SvTxt(st, 10)));
            cJSON_AddItemToArray(timeline, o);
        }
    }
    S.finalize(st);
    /* 缺失时段汇总 */
    {
        char* exs[32];
        int nex = 0, ei;
        st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(extra_json,'') FROM surveil_analyses WHERE case_id=? AND status='done' ORDER BY created_at DESC LIMIT 32", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW && nex < 32) {
                char* s = _strdup(SvTxt(st, 0));
                if (s) exs[nex++] = s;
            }
        }
        S.finalize(st);
        DbUnlock();
        for (ei = 0; ei < nex; ei++) {
            cJSON* ex = exs[ei][0] ? cJSON_Parse(exs[ei]) : NULL;
            if (ex) {
                cJSON* arr = SvItem(ex, "missing_periods");
                if (arr && cJSON_IsArray(arr)) {
                    int ai, an = cJSON_GetArraySize(arr);
                    for (ai = 0; ai < an && cJSON_GetArraySize(miss) < 40; ai++) {
                        cJSON* s = cJSON_GetArrayItem(arr, ai);
                        if (cJSON_IsString(s) && s->valuestring && s->valuestring[0]) cJSON_AddItemToArray(miss, cJSON_CreateString(s->valuestring));
                    }
                }
                cJSON_Delete(ex);
            }
            free(exs[ei]);
        }
        DbLock();
    }
    DbUnlock();
    Audit((user && user[0]) ? user : "admin", "SURVEIL_CROSS", "case", cid, "跨视频轨迹与碰撞分析");
    cJSON_AddBoolToObject(r, "ok", 1);
    cJSON_AddNumberToObject(r, "analysis_count", nAn);
    cJSON_AddNumberToObject(r, "links_added", linksAdded);
    cJSON_AddItemToObject(r, "collisions", collisions);
    cJSON_AddItemToObject(r, "timeline", timeline);
    cJSON_AddItemToObject(r, "missing_periods", miss);
    cJSON_AddItemToObject(r, "review_items", review_items);
    cJSON_AddItemToObject(r, "tracks", tracks);
    return SvPrint(r);
}

static char* SvConfigAction(cJSON* args, const char* user) {
    const char* peer = SvJStr3(args, "peer_url", "desktop_url", "peer");
    if (!peer[0]) {
        char cur[256] = "";
        SvDefaultPeer(cur, sizeof(cur));
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "peer_url", cur);
            return SvPrint(r);
        }
    }
    if (AiSetSetting("surveil_peer", peer)) {
        Audit((user && user[0]) ? user : "admin", "SURVEIL_CONFIG", "setting", "surveil_peer", peer);
        {
            cJSON* r = cJSON_CreateObject();
            cJSON_AddBoolToObject(r, "ok", 1);
            cJSON_AddStringToObject(r, "peer_url", peer);
            cJSON_AddStringToObject(r, "message", "已保存协同桌面地址");
            return SvPrint(r);
        }
    }
    return SvFail("保存协同桌面地址失败");
}

/* ---------------- 动作分发 ---------------- */
char* XzSurveilAction(const char* name, cJSON* args, const char* user) {
    const char* u = (user && user[0]) ? user : "admin";
    if (!name) return NULL;
    if (strncmp(name, "surveil.", 8) != 0) return NULL;
    SvEnsureTables();
    /* 调用方（XzDataAction 的 action 分发、HTTP 接口）在返回后仍会读取并释放 args；
     * 本模块内部按惯例释放传入的 args，因此这里先复制一份自有参数，避免双重释放/悬空指针。 */
    {
        cJSON* ownArgs = args ? cJSON_Duplicate(args, 1) : cJSON_CreateObject();
        if (!ownArgs) return SvFail("内存不足");
        args = ownArgs;
    }
    if (!strcmp(name, "surveil.capabilities")) { char* r = SvCapabilities(); if (args) cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.list")) { char* r = SvList(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.get")) { char* r = SvGet(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.import")) { char* r = SvImportInternal(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.upload.begin")) { char* r = SvUploadBegin(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.upload.chunk")) { char* r = SvUploadChunk(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.upload.end")) { char* r = SvUploadEnd(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.analyze")) { char* r = SvAnalyzeStart(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.case_context")) { char* r = SvCaseContext(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.event.update")) { char* r = SvEventUpdate(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.event.delete")) { char* r = SvEventDelete(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.event.merge")) { char* r = SvEventMerge(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.event.split")) { char* r = SvEventSplit(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.cancel")) { char* r = SvCancelAction(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.batch")) { char* r = SvBatchAction(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.link.add")) { char* r = SvLinkAdd(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.link.update")) { char* r = SvLinkUpdate(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.link.confirm")) {
        /* 兼容简写：id + status 默认 confirmed */
        cJSON_AddStringToObject(args, "status", "confirmed");
        {
            char* r = SvLinkUpdate(args, u);
            cJSON_Delete(args);
            return r;
        }
    }
    if (!strcmp(name, "surveil.link.reject")) {
        cJSON_AddStringToObject(args, "status", "rejected");
        {
            char* r = SvLinkUpdate(args, u);
            cJSON_Delete(args);
            return r;
        }
    }
    if (!strcmp(name, "surveil.link.delete")) { char* r = SvLinkDelete(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.evidence.attach")) { char* r = SvEvidenceAttach(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.anchor.confirm")) { char* r = SvAnchorConfirm(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.export")) { char* r = SvExportReport(args, u, NULL, NULL); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.delete")) { char* r = SvDeleteAction(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.video.delete")) { char* r = SvVideoDeleteAction(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.frame")) { char* r = SvHandleFrame(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.suggestions")) { char* r = SvSuggestions(args); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.cross")) { char* r = SvCrossAction(args, u); cJSON_Delete(args); return r; }
    if (!strcmp(name, "surveil.config")) { char* r = SvConfigAction(args, u); cJSON_Delete(args); return r; }
    cJSON_Delete(args);
    return NULL;
}







