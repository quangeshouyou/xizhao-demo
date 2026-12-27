/* 犀照 · 照片真实三维重建（photo3d）公共后端模块（PART1：基础工具 / PNG / 线程 / 位姿与照片）
 * 双端同源：Windows 桌面端（XizhaoC.exe，MSVC）与鸿蒙电脑版（libxizhao.so，NDK/CMake）编译同一份 C 源码。
 * 动作（由 data_cmds.inc 的 XzDataAction 末尾分派调用 XzPhoto3DAction，未命中返回 NULL）：
 *   scene.photo3d.engines        查询本机可用重建引擎 / 位姿资产 / 训练工具链 / 协同桌面地址
 *   scene.photo3d.train          通用真实 3DGS 训练（桌面：启动 scripts/photo3d_recon.py；鸿蒙：自动转远程协同桌面训练并拉回）
 *   scene.photo3d.cancel         取消正在运行的重建/训练任务
 *   scene.photo3d.reconstruct    兼容入口：mode=local 快速本地投影；mode=remote 协同（method=photo3dgs 时走真实 3DGS 训练）
 *   scene.photo3d.job_status     查询任务状态 / 进度 / 日志尾部 / 结果
 *   scene.photo3d.list           案件重建结果列表
 *   scene.photo3d.get            单条重建结果详情
 *   scene.photo3d.apply          把某次重建结果挂载为实景世界（投影结果挂 photoRoom；训练结果设 splats 指向新模型并清旧房间字段）
 *   scene.photo3d.export         导出结果与资产（训练任务附带模型 PLY base64，供协同拉取）
 *   scene.photo3d.delete         清理任务及其资产/模型/新建世界（不删除用户已有模型与世界）
 *   scene.photo3d.config         保存协同桌面地址
 *
 * 通用真实 3DGS 管线（photo3dgs）：
 *   C 端负责收集任意来源照片（dataURL 原图 / 案件资产 / 本地路径 / 照片目录）写入任务目录并启动
 *   scripts/photo3d_recon.py（COLMAP SfM → gsplat 训练 → 对齐导出），轮询 progress.json 更新任务进度与日志，
 *   完成后把 photo_3dgs.ply 注册为 scene_models 并新建/更新实景世界（splats 指向新模型，保留照片相册，清旧 photoRoom/roomModel）。
 *   鸿蒙端无本地 Python 训练能力，scene.photo3d.train / reconstruct(mode=remote, method=photo3dgs) 会把照片转发到
 *   桌面端同一动作执行，轮询桌面任务并在完成后拉回 PLY 与结果，本地注册模型/世界（等效不降级）。
 *
 * 快速本地投影（保留作为无桌面算力时的降级，不依赖固定路径）：
 *   读取传入的 SfM 位姿（poses 内联/路径，或 data/room_recon/sfm_result.json、data/photo3d/sfm_result.json）与照片，
 *   按重力/包围盒/俯视占据相关性对齐 3DGS 扫描并多视烘焙六面照片贴图（photoRoom 挂载渲染）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <time.h>
#include <stdarg.h>
#include "cJSON.h"
#include "db.h"
#include "ai.h"
#include "httpjson.h"
#include "xz_p3native.h"
#ifdef XIZHAO_OHOS
#include <pthread.h>
/* 鸿蒙端未编译 avatar.c（stb_image 实现所在），由本模块提供实现；桌面端复用 avatar.obj 中的实现 */
#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_NO_GIF
#endif
#include "stb_image.h"

#define P3_MAX_CAMS 64
#define P3_MAX_PHOTOS 256
#define P3_GRID 32

/* ================= 基础工具 ================= */
static void P3Copy(char* dst, size_t cap, const char* src) {
    if (!dst || cap == 0) return;
    if (!src) src = "";
    _snprintf(dst, cap, "%s", src);
    dst[cap - 1] = 0;
}
static const char* P3Txt(sqlite3_stmt* st, int i) {
    const unsigned char* u = S.column_text(st, i);
    return u ? (const char*)u : "";
}
static double P3ColD(sqlite3_stmt* st, int i) { return atof(P3Txt(st, i)); }
static double P3Clamp(double v, double lo, double hi) {
    if (v != v) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}
static cJSON* P3Item(cJSON* o, const char* k) { return (o && k) ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL; }
static const char* P3JStr(cJSON* o, const char* k) {
    cJSON* it = P3Item(o, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}
static const char* P3JStr3(cJSON* o, const char* k1, const char* k2, const char* k3) {
    const char* v = P3JStr(o, k1);
    if (v && v[0]) return v;
    if (k2) { v = P3JStr(o, k2); if (v && v[0]) return v; }
    if (k3) { v = P3JStr(o, k3); if (v && v[0]) return v; }
    return "";
}
static double P3JNum(cJSON* o, const char* k, double def) {
    cJSON* it = P3Item(o, k);
    if (!it) return def;
    if (cJSON_IsNumber(it)) { double v = cJSON_GetNumberValue(it); return (v == v) ? v : def; }
    if (cJSON_IsString(it) && it->valuestring && it->valuestring[0]) {
        char* e = NULL; double v = strtod(it->valuestring, &e);
        if (e != it->valuestring && v == v) return v;
    }
    return def;
}
static int P3JBool(cJSON* o, const char* k, int def) {
    cJSON* it = P3Item(o, k);
    if (!it) return def;
    if (cJSON_IsBool(it)) return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsNumber(it)) return cJSON_GetNumberValue(it) != 0.0 ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring) {
        const char* s = it->valuestring;
        if (!_stricmp(s, "false") || !strcmp(s, "0") || !_stricmp(s, "no") || !_stricmp(s, "off")) return 0;
        if (!_stricmp(s, "true") || !strcmp(s, "1") || !_stricmp(s, "yes") || !_stricmp(s, "on")) return 1;
    }
    return def;
}
static char* P3Print(cJSON* root) {
    char* js;
    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return _strdup("{\"ok\":false,\"message\":\"序列化失败\"}");
    return js;
}
static char* P3Fail(const char* msg) {
    cJSON* r = cJSON_CreateObject();
    if (!r) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(r, "ok", 0);
    cJSON_AddStringToObject(r, "message", msg ? msg : "操作失败");
    return P3Print(r);
}
static double P3NowMs(void) {
#ifdef XIZHAO_OHOS
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
#else
    return (double)GetTickCount64();
#endif
}
/* 文件基名（去目录） */
static const char* P3BaseName(const char* path) {
    const char* b = path ? path : "";
    const char* p;
    for (p = b; *p; p++) if (*p == '/' || *p == '\\') b = p + 1;
    return b;
}
/* 文件名主干（去目录、去扩展名、转小写），用于与 SfM 相机 file 字段匹配 */
static void P3Stem(const char* s, char* out, int cap) {
    const char* b = P3BaseName(s);
    int n = 0;
    if (!out || cap <= 0) return;
    while (b[n] && b[n] != '.' && n < cap - 1) {
        char c = b[n];
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        out[n] = c;
        n++;
    }
    out[n] = 0;
}

/* ================= base64 ================= */
static int P3B64Val(int c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}
static unsigned char* P3B64Decode(const char* s, int* outLen) {
    size_t n, i;
    unsigned char* out;
    int j = 0, acc = 0, bits = 0;
    if (outLen) *outLen = 0;
    if (!s) return NULL;
    n = strlen(s);
    out = (unsigned char*)malloc(n / 4 * 3 + 8);
    if (!out) return NULL;
    for (i = 0; i < n; i++) {
        int c = (unsigned char)s[i];
        int v;
        if (c <= 32 || c == '"') continue;
        if (c == '=') break;
        v = P3B64Val(c);
        if (v < 0) continue;
        acc = (acc << 6) | v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[j++] = (unsigned char)((acc >> bits) & 0xFF);
        }
    }
    if (outLen) *outLen = j;
    if (j == 0) { free(out); return NULL; }
    return out;
}
static char* P3B64Encode(const unsigned char* d, int n) {
    static const char* tb = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((n + 2) / 3) * 4;
    char* out = (char*)malloc((size_t)olen + 1);
    int i = 0, o = 0;
    if (!out) return NULL;
    while (i < n) {
        int a = d[i++], b = 0, c = 0, hasb = 0, hasc = 0, t;
        if (i < n) { b = d[i++]; hasb = 1; }
        if (i < n) { c = d[i++]; hasc = 1; }
        t = (a << 16) | (b << 8) | c;
        out[o++] = tb[(t >> 18) & 63];
        out[o++] = tb[(t >> 12) & 63];
        out[o++] = hasb ? tb[(t >> 6) & 63] : '=';
        out[o++] = hasc ? tb[t & 63] : '=';
    }
    out[o] = 0;
    return out;
}

/* ================= 路径 / 文件 ================= */
static int P3DataPathW(const char* rel_utf8, wchar_t* out, int cap) {
    wchar_t* rel;
    if (!g_dataDir[0] || !rel_utf8 || !rel_utf8[0]) return 0;
    rel = (wchar_t*)U82W_Alloc(rel_utf8);
    if (!rel) return 0;
    _snwprintf(out, (size_t)cap, L"%s/%s", g_dataDir, rel);
    out[cap - 1] = 0;
    free(rel);
    return 1;
}
static int P3FileExistsW(const wchar_t* p) {
    FILE* f;
    if (!p || !p[0]) return 0;
    f = _wfopen(p, L"rb");
    if (!f) return 0;
    fclose(f);
    return 1;
}
static unsigned char* P3ReadFileW(const wchar_t* path, int* outLen, int maxBytes) {
    FILE* fp;
    long sz;
    unsigned char* buf;
    size_t rd;
    if (outLen) *outLen = 0;
    fp = _wfopen(path, L"rb");
    if (!fp) return NULL;
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return NULL; }
    sz = ftell(fp);
    if (sz < 0 || (maxBytes > 0 && sz > maxBytes)) { fclose(fp); return NULL; }
    if (fseek(fp, 0, SEEK_SET) != 0) { fclose(fp); return NULL; }
    buf = (unsigned char*)malloc((size_t)sz + 1);
    if (!buf) { fclose(fp); return NULL; }
    rd = fread(buf, 1, (size_t)sz, fp);
    fclose(fp);
    buf[rd] = 0;
    if (outLen) *outLen = (int)rd;
    return buf;
}
/* 读取 UTF-8 路径文件（Windows 端支持中文路径，鸿蒙端为设备绝对路径） */
static unsigned char* P3ReadPathUtf8(const char* path_utf8, int* outLen, int maxBytes) {
    wchar_t* wp;
    unsigned char* r;
    if (!path_utf8 || !path_utf8[0]) return NULL;
    wp = (wchar_t*)U82W_Alloc(path_utf8);
    if (!wp) return NULL;
    r = P3ReadFileW(wp, outLen, maxBytes);
    free(wp);
    return r;
}

/* ================= PNG 编码（zlib stored 块，无外部依赖） ================= */
static unsigned int p3_crc_tab[256];
static int p3_crc_ready = 0;
static void p3_crc_make(void) {
    unsigned int n;
    for (n = 0; n < 256; n++) {
        unsigned int c = n;
        int k;
        for (k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        p3_crc_tab[n] = c;
    }
    p3_crc_ready = 1;
}
static unsigned int p3_crc32(const unsigned char* d, int n, unsigned int crc) {
    int i;
    if (!p3_crc_ready) p3_crc_make();
    crc ^= 0xFFFFFFFFu;
    for (i = 0; i < n; i++) crc = p3_crc_tab[(crc ^ d[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}
static unsigned int p3_adler32(const unsigned char* d, int n) {
    unsigned int a = 1, b = 0;
    int i;
    for (i = 0; i < n; i++) { a = (a + d[i]) % 65521u; b = (b + a) % 65521u; }
    return (b << 16) | a;
}
typedef struct P3Buf { unsigned char* p; int n, cap; } P3Buf;
static int P3BufReserve(P3Buf* b, int extra) {
    int nc;
    unsigned char* np;
    if (b->n + extra <= b->cap) return 1;
    nc = b->cap ? b->cap : 8192;
    while (nc < b->n + extra) nc *= 2;
    np = (unsigned char*)realloc(b->p, (size_t)nc);
    if (!np) return 0;
    b->p = np;
    b->cap = nc;
    return 1;
}
static void P3BufAppend(P3Buf* b, const void* d, int n) {
    if (n <= 0 || !d) return;
    if (!P3BufReserve(b, n)) return;
    memcpy(b->p + b->n, d, (size_t)n);
    b->n += n;
}
static void P3BufBE32(P3Buf* b, unsigned int v) {
    unsigned char t[4];
    t[0] = (unsigned char)(v >> 24); t[1] = (unsigned char)(v >> 16);
    t[2] = (unsigned char)(v >> 8); t[3] = (unsigned char)v;
    P3BufAppend(b, t, 4);
}
static void P3PngChunk(P3Buf* b, const char* type, const unsigned char* data, int len) {
    unsigned int crc;
    int start;
    P3BufBE32(b, (unsigned int)len);
    start = b->n;
    P3BufAppend(b, type, 4);
    P3BufAppend(b, data, len);
    crc = p3_crc32(b->p + start, 4 + len, 0);
    P3BufBE32(b, crc);
}
/* RGB(3 字节/像素) -> PNG（无压缩 deflate 存储块，浏览器/WebView 均可解码） */
static unsigned char* P3PngEncode(const unsigned char* rgb, int w, int h, int* outLen) {
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
    P3Buf out, z;
    unsigned char ihdr[13];
    unsigned char zh[2];
    unsigned char* raw;
    int row, rawLen, y, off;
    unsigned int ad;
    unsigned char ab[4];
    if (outLen) *outLen = 0;
    if (!rgb || w <= 0 || h <= 0) return NULL;
    memset(&out, 0, sizeof(out));
    memset(&z, 0, sizeof(z));
    P3BufAppend(&out, sig, 8);
    ihdr[0] = (unsigned char)(w >> 24); ihdr[1] = (unsigned char)(w >> 16); ihdr[2] = (unsigned char)(w >> 8); ihdr[3] = (unsigned char)w;
    ihdr[4] = (unsigned char)(h >> 24); ihdr[5] = (unsigned char)(h >> 16); ihdr[6] = (unsigned char)(h >> 8); ihdr[7] = (unsigned char)h;
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
    P3PngChunk(&out, "IHDR", ihdr, 13);
    row = 1 + w * 3;
    rawLen = row * h;
    raw = (unsigned char*)malloc((size_t)rawLen);
    if (!raw) { free(out.p); return NULL; }
    for (y = 0; y < h; y++) {
        raw[y * row] = 0;
        memcpy(raw + y * row + 1, rgb + (size_t)y * w * 3, (size_t)w * 3);
    }
    zh[0] = 0x78; zh[1] = 0x01;
    P3BufAppend(&z, zh, 2);
    off = 0;
    while (off < rawLen) {
        int chunk = rawLen - off;
        unsigned char hd[5];
        if (chunk > 65535) chunk = 65535;
        hd[0] = (off + chunk >= rawLen) ? 1 : 0;
        hd[1] = (unsigned char)(chunk & 255);
        hd[2] = (unsigned char)((chunk >> 8) & 255);
        hd[3] = (unsigned char)((~chunk) & 255);
        hd[4] = (unsigned char)(((~chunk) >> 8) & 255);
        P3BufAppend(&z, hd, 5);
        P3BufAppend(&z, raw + off, chunk);
        off += chunk;
    }
    ad = p3_adler32(raw, rawLen);
    ab[0] = (unsigned char)(ad >> 24); ab[1] = (unsigned char)(ad >> 16);
    ab[2] = (unsigned char)(ad >> 8); ab[3] = (unsigned char)ad;
    P3BufAppend(&z, ab, 4);
    P3PngChunk(&out, "IDAT", z.p, z.n);
    P3PngChunk(&out, "IEND", NULL, 0);
    free(z.p);
    free(raw);
    if (outLen) *outLen = out.n;
    return out.p;
}

/* ================= 数据库助手 ================= */
static void P3EnsureCol(const char* table, const char* col, const char* decl) {
    char sql[256];
    _snprintf(sql, sizeof(sql), "ALTER TABLE %s ADD COLUMN %s %s", table, col, decl);
    sql[sizeof(sql) - 1] = 0;
    DbRun(sql, NULL, 0); /* 已存在时报错忽略 */
}
static void P3EnsureTables(void) {
    static int p3_boot_done = 0;
    DbRun("CREATE TABLE IF NOT EXISTS scene_worlds(id TEXT PRIMARY KEY, case_id TEXT, title TEXT, "
          "scene_json TEXT, source TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_world_assets(id TEXT PRIMARY KEY, case_id TEXT, mime TEXT, "
          "data_b64 TEXT, name TEXT, created_at TEXT)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS photo3d_jobs(id TEXT PRIMARY KEY, case_id TEXT, status TEXT, stage TEXT, "
          "progress REAL, mode TEXT, message TEXT, result_json TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_photo3d_jobs_case ON photo3d_jobs(case_id)", NULL, 0);
    /* 升级字段（任务名称/参数快照/操作者/错误/输入指纹/缓存来源/任务类型） */
    P3EnsureCol("photo3d_jobs", "title", "TEXT");
    P3EnsureCol("photo3d_jobs", "params_json", "TEXT");
    P3EnsureCol("photo3d_jobs", "actor", "TEXT");
    P3EnsureCol("photo3d_jobs", "error", "TEXT");
    P3EnsureCol("photo3d_jobs", "input_hash", "TEXT");
    P3EnsureCol("photo3d_jobs", "cache_of", "TEXT");
    P3EnsureCol("photo3d_jobs", "kind", "TEXT");
    if (!p3_boot_done) {
        /* 进程启动后首次访问：把上次应用退出时仍标记为 running 的遗留任务标记为中断（状态持久化且不糊弄） */
        p3_boot_done = 1;
        DbRun("UPDATE photo3d_jobs SET status='failed', stage='interrupted', "
              "message='应用重启导致任务中断（已完成缓存保留，可点击重试/断点续训）', "
              "error='interrupted' WHERE status='running'", NULL, 0);
    }
    DbRun("CREATE TABLE IF NOT EXISTS case_events(seq INTEGER PRIMARY KEY AUTOINCREMENT, case_id TEXT, actor TEXT, "
          "kind TEXT, detail TEXT, at TEXT, prev_hash TEXT, hash TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_case_events_case ON case_events(case_id)", NULL, 0);
    DbRun("CREATE TABLE IF NOT EXISTS scene_models(id TEXT PRIMARY KEY, case_id TEXT, name TEXT, model_path TEXT, "
          "real_length REAL, real_width REAL, real_height REAL, scale_x REAL, scale_y REAL, scale_z REAL, "
          "rotation_x REAL, rotation_y REAL, rotation_z REAL, offset_x REAL, offset_y REAL, offset_z REAL, "
          "environment TEXT, weather TEXT, source TEXT, metadata TEXT, created_at TEXT, updated_at TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_scene_models_case ON scene_models(case_id)", NULL, 0);
}
/* 调用方已持有 DbLock：执行参数化写语句，返回受影响行数 */
static int P3RunLocked(const char* sql, const char** params, int n, int* changes) {
    sqlite3_stmt* st = NULL;
    int i, rc, ch;
    if (changes) *changes = 0;
    if (!g_db) return 0;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return 0;
    for (i = 0; i < n; i++) S.bind_text(st, i + 1, params[i] ? params[i] : "", -1, SQLITE_TRANSIENT);
    rc = S.step(st);
    ch = S.changes ? S.changes(g_db) : 0;
    S.finalize(st);
    if (changes) *changes = ch;
    return (rc == SQLITE_DONE || rc == SQLITE_ROW) ? 1 : 0;
}
static int P3LoadAsset(const char* id, char* mime, int mcap, char* name, int ncap, char** b64_out) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (b64_out) *b64_out = NULL;
    if (!id || !id[0]) return 0;
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(mime,''),COALESCE(name,''),COALESCE(data_b64,'') FROM scene_world_assets WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            if (mime && mcap) P3Copy(mime, (size_t)mcap, P3Txt(st, 0));
            if (name && ncap) P3Copy(name, (size_t)ncap, P3Txt(st, 1));
            if (b64_out) *b64_out = _strdup(P3Txt(st, 2));
            found = 1;
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}
static int P3SaveAssetForced(const char* id, const char* case_id, const char* mime, const char* name, const char* b64) {
    char at[32];
    const char* ps[6];
    int ch = 0, ok;
    if (!id || !id[0] || !b64 || !b64[0]) return 0;
    NowStr(at, sizeof(at));
    ps[0] = id; ps[1] = case_id ? case_id : ""; ps[2] = mime ? mime : "application/octet-stream";
    ps[3] = b64; ps[4] = name ? name : ""; ps[5] = at;
    DbLock();
    ok = P3RunLocked("INSERT OR REPLACE INTO scene_world_assets(id,case_id,mime,data_b64,name,created_at) VALUES(?,?,?,?,?,?)", ps, 6, &ch);
    DbUnlock();
    return (ok && ch >= 1) ? 1 : 0;
}
static int P3JobInsertEx(const char* job_id, const char* case_id, const char* mode, const char* title,
                         const char* params_json, const char* actor, const char* input_hash, const char* kind,
                         const char* cache_of) {
    char at[32];
    const char* ps[18];
    int ch = 0, ok;
    NowStr(at, sizeof(at));
    ps[0] = job_id; ps[1] = case_id ? case_id : ""; ps[2] = "running"; ps[3] = "queued";
    ps[4] = "0.05"; ps[5] = mode ? mode : "local"; ps[6] = title ? title : ""; ps[7] = ""; ps[8] = at; ps[9] = at;
    ps[10] = title ? title : ""; ps[11] = params_json ? params_json : "";
    ps[12] = actor ? actor : ""; ps[13] = input_hash ? input_hash : "";
    ps[14] = kind ? kind : "train"; ps[15] = cache_of ? cache_of : "";
    DbLock();
    ok = P3RunLocked("INSERT INTO photo3d_jobs(id,case_id,status,stage,progress,mode,message,result_json,created_at,updated_at,"
                     "title,params_json,actor,input_hash,kind,cache_of) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 16, &ch);
    DbUnlock();
    return (ok && ch >= 1) ? 1 : 0;
}
static int P3JobInsert(const char* job_id, const char* case_id, const char* mode, const char* title) {
    return P3JobInsertEx(job_id, case_id, mode, title, "", "", "", !strcmp(mode ? mode : "", "train") ||
                         !strcmp(mode ? mode : "", "remote_train") || !strcmp(mode ? mode : "", "native") ? "train" : "project", "");
}
static void P3JobUpdate(const char* job_id, const char* status, const char* stage, double progress, const char* message);
static void P3JobUpdateResult(const char* job_id, const char* status, const char* stage, double progress, const char* message, const char* result_json);
static void P3JobSetError(const char* job_id, const char* errmsg) {
    const char* ps[2];
    int ch = 0;
    ps[0] = errmsg ? errmsg : "";
    ps[1] = job_id;
    DbLock();
    P3RunLocked("UPDATE photo3d_jobs SET error=? WHERE id=?", ps, 2, &ch);
    DbUnlock();
}
/* 失败结果持久化：保留真实错误/分类/可重试提示，供详情/重试与追溯 */
static void P3JobFailResult(const char* job_id, const char* stage, const char* message,
                            const char* category, int retryable, const char* hint) {
    cJSON* o = cJSON_CreateObject();
    char* js = NULL;
    if (!o) { P3JobUpdate(job_id, "failed", stage ? stage : "error", 1.0, message ? message : "失败"); return; }
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddBoolToObject(o, "failed", 1);
    cJSON_AddStringToObject(o, "error", message ? message : "未知错误");
    cJSON_AddStringToObject(o, "error_category", category ? category : "other");
    cJSON_AddStringToObject(o, "stage", stage ? stage : "error");
    cJSON_AddBoolToObject(o, "retryable", retryable ? 1 : 0);
    if (hint && hint[0]) cJSON_AddStringToObject(o, "hint", hint);
    js = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    P3JobUpdateResult(job_id, "failed", stage ? stage : "error", 1.0, message ? message : "失败", js ? js : "");
    P3JobSetError(job_id, message ? message : "失败");
    free(js);
}
static void P3JobUpdate(const char* job_id, const char* status, const char* stage, double progress, const char* message) {
    char at[32], pbuf[32];
    const char* ps[6];
    int ch = 0;
    NowStr(at, sizeof(at));
    _snprintf(pbuf, sizeof(pbuf), "%.3f", progress);
    ps[0] = status ? status : ""; ps[1] = stage ? stage : ""; ps[2] = pbuf;
    ps[3] = message ? message : ""; ps[4] = at; ps[5] = job_id;
    DbLock();
    P3RunLocked("UPDATE photo3d_jobs SET status=?,stage=?,progress=?,message=?,updated_at=? WHERE id=?", ps, 6, &ch);
    DbUnlock();
}
static void P3JobUpdateResult(const char* job_id, const char* status, const char* stage, double progress, const char* message, const char* result_json) {
    char at[32], pbuf[32];
    const char* ps[7];
    int ch = 0;
    NowStr(at, sizeof(at));
    _snprintf(pbuf, sizeof(pbuf), "%.3f", progress);
    ps[0] = status ? status : ""; ps[1] = stage ? stage : ""; ps[2] = pbuf;
    ps[3] = message ? message : ""; ps[4] = result_json ? result_json : "";
    ps[5] = at; ps[6] = job_id;
    DbLock();
    P3RunLocked("UPDATE photo3d_jobs SET status=?,stage=?,progress=?,message=?,result_json=?,updated_at=? WHERE id=?", ps, 7, &ch);
    DbUnlock();
}

/* ================= 线程 ================= */
typedef struct P3Job P3Job;
static void P3RunJob(void* pv);
#ifdef XIZHAO_OHOS
static void* P3Tramp(void* pv) { P3RunJob(pv); return NULL; }
static void P3Spawn(P3Job* j) {
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&t, &a, P3Tramp, (void*)j) != 0) P3RunJob((void*)j);
    pthread_attr_destroy(&a);
}
#else
static DWORD WINAPI P3Tramp(LPVOID pv) { P3RunJob(pv); return 0; }
static void P3Spawn(P3Job* j) {
    HANDLE h = CreateThread(NULL, 0, P3Tramp, (void*)j, 0, NULL);
    if (h) CloseHandle(h); else P3RunJob((void*)j);
}
#endif

/* ================= 位姿 / 照片 / 作业结构 ================= */
typedef struct P3Cam {
    char file[200];
    double R[9], t[3], C[3], up[3];
    int used;
    int w, h;
    double fx, fy, cx, cy;
    unsigned char* rgb;
} P3Cam;

typedef struct P3Poses {
    int ncam;
    P3Cam cams[P3_MAX_CAMS];
    int npts;
    double* pts;      /* 3*npts */
    double sfmW, sfmH;
    double fx, fy, cx, cy;
} P3Poses;

typedef struct P3PhotoIn {
    int kind;          /* 0=raw RGB base64；1=资产 id（asset:<id> 去前缀）；2=文件路径；3=原始图片字节的 base64（mime 见 mime 字段） */
    char name[200];
    char mime[48];
    char* data;
    int w, h;          /* kind=0 时的原始 RGB 尺寸 */
} P3PhotoIn;

typedef struct P3Job {
    char job_id[64];
    char case_id[160];
    char model_id[128];
    char world_id[128];
    char title[200];
    char mode[20];      /* local / remote / train / remote_train */
    char peer[288];
    char actor[64];
    char* poses_inline;
    int nphotos;
    P3PhotoIn* photos;
    int tex_w, tex_h, max_side;
    int apply, create_world;
    /* 通用真实 3DGS 训练 / 远程训练参数 */
    char photos_dir[1024];
    char quality[16];
    int steps, width, height, cap_max, max_images;
    int use_video_frames;
    int frames_per_video;
    int use_max_side;
    int resume, no_icp;
    double assumed_height_m;
    double timeout_s;
    char target_model_id[128];
    char target_ply[1024];
    char reuse_sparse_dir[1024];
    char reuse_train_dir[1024];
    char reuse_images_dir[1024];
    char script[1024];
    char venv_python[1024];
    char colmap_exe[1024];
    /* 智能选帧/质量检测/缓存复用/任务元信息 */
    char manifest_in[1024];   /* 已有 inputs.json 清单（重试/重跑复用） */
    char input_hash[72];
    char cache_of[64];
    char kind[16];
    char params_extra[2048];  /* 任务参数 JSON 快照（用于详情/重跑） */
    int drop_low_quality;
    double min_sharpness;
    char select_mode[16];
    int auto_target;
    char err[600];
} P3Job;

static void P3PosesFree(P3Poses* pp) {
    int i;
    if (!pp) return;
    for (i = 0; i < pp->ncam; i++) { free(pp->cams[i].rgb); pp->cams[i].rgb = NULL; }
    free(pp->pts); pp->pts = NULL;
    pp->ncam = 0; pp->npts = 0;
}
static void P3JobFree(P3Job* j) {
    int i;
    if (!j) return;
    for (i = 0; i < j->nphotos; i++) free(j->photos[i].data);
    free(j->photos);
    free(j->poses_inline);
    free(j);
}

/* ================= 通用照片输入解析 / 文件与工具链辅助 ================= */
/* 解析 photos 数组（支持字符串路径 / asset:<id> / data:image/...;base64, / 对象 {name,w,h,rgb_b64} /
 * {name,data_url} / {name,b64,mime} / {asset_id} / {path}）。返回 1 成功并输出数组与数量。 */
static int P3ParsePhotoList(cJSON* pa, P3PhotoIn** outList, int* outN, char* err, int ecap) {
    int n, i, np = 0;
    P3PhotoIn* photos;
    if (outList) *outList = NULL;
    if (outN) *outN = 0;
    if (!pa || !cJSON_IsArray(pa)) {
        if (err) _snprintf(err, (size_t)ecap, "缺少 photos（可传 dataURL 原图、asset:<id>、本地文件路径或 {name,w,h,rgb_b64}）");
        return 0;
    }
    n = cJSON_GetArraySize(pa);
    if (n <= 0) { if (err) _snprintf(err, (size_t)ecap, "photos 为空"); return 0; }
    if (n > P3_MAX_PHOTOS) n = P3_MAX_PHOTOS;
    photos = (P3PhotoIn*)calloc((size_t)n, sizeof(P3PhotoIn));
    if (!photos) { if (err) _snprintf(err, (size_t)ecap, "内存不足"); return 0; }
    for (i = 0; i < n && np < P3_MAX_PHOTOS; i++) {
        cJSON* it = cJSON_GetArrayItem(pa, i);
        P3PhotoIn* ph = &photos[np];
        if (cJSON_IsString(it) && it->valuestring) {
            const char* s = it->valuestring;
            if (!s[0]) continue;
            if (!strncmp(s, "data:", 5)) {
                const char* comma = strchr(s, ',');
                if (!comma) continue;
                ph->kind = 3;
                {
                    const char* semi = (const char*)memchr(s + 5, ';', (size_t)(comma - (s + 5)));
                    int ml = semi ? (int)(semi - (s + 5)) : (int)(comma - (s + 5));
                    if (ml > 47) ml = 47;
                    if (ml > 0) { memcpy(ph->mime, s + 5, (size_t)ml); ph->mime[ml] = 0; }
                }
                ph->data = _strdup(comma + 1);
                _snprintf(ph->name, sizeof(ph->name), "photo_%d.jpg", np + 1);
                ph->name[sizeof(ph->name) - 1] = 0;
            } else if (!strncmp(s, "asset:", 6)) {
                ph->kind = 1; ph->data = _strdup(s + 6);
                P3Copy(ph->name, sizeof(ph->name), P3BaseName(s));
            } else if (strchr(s, '/') || strchr(s, '\\') || strstr(s, ".jpg") || strstr(s, ".jpeg") || strstr(s, ".png") ||
                       strstr(s, ".JPG") || strstr(s, ".JPEG") || strstr(s, ".PNG") || strstr(s, ".webp") || strstr(s, ".mp4")) {
                ph->kind = 2; ph->data = _strdup(s);
                P3Copy(ph->name, sizeof(ph->name), P3BaseName(s));
            } else {
                ph->kind = 1; ph->data = _strdup(s);
                P3Copy(ph->name, sizeof(ph->name), P3BaseName(s));
            }
            if (!ph->data) continue;
            np++;
        } else if (cJSON_IsObject(it)) {
            const char* rgbv = P3JStr(it, "rgb_b64");
            const char* du = P3JStr(it, "data_url");
            const char* b64 = P3JStr(it, "b64");
            const char* aid, *pathv, *nmv, *mimev;
            int w, h;
            if (!du[0]) du = P3JStr(it, "dataUrl");
            if (!du[0]) du = P3JStr(it, "dataURL");
            if (!rgbv[0]) rgbv = P3JStr(it, "rgb_base64");
            if (!rgbv[0]) rgbv = P3JStr(it, "rgb");
            if (!b64[0]) b64 = P3JStr(it, "base64");
            aid = P3JStr(it, "asset_id");
            if (!aid[0]) aid = P3JStr(it, "assetId");
            if (!aid[0]) aid = P3JStr(it, "asset");
            if (!aid[0]) aid = P3JStr(it, "src");
            if (!aid[0]) aid = P3JStr(it, "id");
            pathv = P3JStr(it, "path");
            if (!pathv[0]) pathv = P3JStr(it, "file");
            if (!pathv[0]) pathv = P3JStr(it, "filepath");
            nmv = P3JStr(it, "name");
            if (!nmv[0]) nmv = P3JStr(it, "filename");
            mimev = P3JStr(it, "mime");
            if (!mimev[0]) mimev = P3JStr(it, "type");
            w = (int)P3JNum(it, "w", 0);
            h = (int)P3JNum(it, "h", 0);
            if (du[0] && !strncmp(du, "data:", 5)) {
                const char* comma = strchr(du, ',');
                if (!comma) continue;
                ph->kind = 3;
                {
                    const char* semi = (const char*)memchr(du + 5, ';', (size_t)(comma - (du + 5)));
                    int ml = semi ? (int)(semi - (du + 5)) : (int)(comma - (du + 5));
                    if (ml > 47) ml = 47;
                    if (ml > 0) { memcpy(ph->mime, du + 5, (size_t)ml); ph->mime[ml] = 0; }
                }
                ph->data = _strdup(comma + 1);
                P3Copy(ph->name, sizeof(ph->name), nmv[0] ? nmv : (pathv[0] ? P3BaseName(pathv) : "photo.jpg"));
            } else if (b64[0]) {
                ph->kind = 3;
                P3Copy(ph->mime, sizeof(ph->mime), mimev[0] ? mimev : "image/jpeg");
                ph->data = _strdup(b64);
                P3Copy(ph->name, sizeof(ph->name), nmv[0] ? nmv : "photo.jpg");
            } else if (rgbv[0] && w > 0 && h > 0) {
                ph->kind = 0; ph->data = _strdup(rgbv); ph->w = w; ph->h = h;
                P3Copy(ph->name, sizeof(ph->name), nmv[0] ? nmv : (pathv[0] ? P3BaseName(pathv) : ""));
            } else if (aid[0]) {
                ph->kind = 1; ph->data = _strdup(!strncmp(aid, "asset:", 6) ? aid + 6 : aid);
                P3Copy(ph->name, sizeof(ph->name), nmv[0] ? nmv : "");
            } else if (pathv[0]) {
                ph->kind = 2; ph->data = _strdup(pathv);
                P3Copy(ph->name, sizeof(ph->name), nmv[0] ? nmv : P3BaseName(pathv));
            } else continue;
            if (!ph->data) continue;
            np++;
        }
    }
    if (np == 0) {
        free(photos);
        if (err) _snprintf(err, (size_t)ecap, "photos 中没有有效照片项（支持 dataURL 原图 / asset:<id> / 文件路径 / {name,w,h,rgb_b64}）");
        return 0;
    }
    if (outList) *outList = photos;
    if (outN) *outN = np;
    return 1;
}

static int P3ExistsFileW(const wchar_t* p) {
    DWORD a;
    if (!p || !p[0]) return 0;
    a = GetFileAttributesW(p);
    return (a != 0xFFFFFFFFu && !(a & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}
static int P3ExistsDirW(const wchar_t* p) {
    DWORD a;
    if (!p || !p[0]) return 0;
    a = GetFileAttributesW(p);
    return (a != 0xFFFFFFFFu && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 1 : 0;
}
static int P3MkdirsW(const wchar_t* path) {
    wchar_t tmp[2048];
    int i, len;
    if (!path || !path[0]) return 0;
    len = (int)wcslen(path);
    if (len <= 0 || len >= 2047) return 0;
    memcpy(tmp, path, ((size_t)len + 1) * sizeof(wchar_t));
    for (i = 0; i < len; i++) {
        if (tmp[i] == L'\\' || tmp[i] == L'/') {
            wchar_t c = tmp[i];
            if (i == 0) continue;
            if (i == 2 && tmp[1] == L':') continue;
            tmp[i] = 0;
            CreateDirectoryW(tmp, NULL);
            tmp[i] = c;
        }
    }
    CreateDirectoryW(tmp, NULL);
    return P3ExistsDirW(tmp);
}
static int P3MkdirsU8(const char* dir_utf8) {
    wchar_t* wp;
    int ok;
    if (!dir_utf8 || !dir_utf8[0]) return 0;
    wp = (wchar_t*)U82W_Alloc(dir_utf8);
    if (!wp) return 0;
    ok = P3MkdirsW(wp);
    free(wp);
    return ok;
}
static int P3WriteFileU8(const char* path_utf8, const void* data, size_t len) {
    wchar_t* wp;
    FILE* f;
    size_t wr = 0;
    if (!path_utf8 || !path_utf8[0]) return 0;
    wp = (wchar_t*)U82W_Alloc(path_utf8);
    if (!wp) return 0;
    f = _wfopen(wp, L"wb");
    free(wp);
    if (!f) return 0;
    if (data && len > 0) wr = fwrite(data, 1, len, f);
    fclose(f);
    return wr == len ? 1 : 0;
}
static char* P3ReadTextU8(const char* path_utf8, int maxBytes, int* outLen) {
    wchar_t* wp;
    unsigned char* buf;
    int len = 0;
    if (outLen) *outLen = 0;
    if (!path_utf8 || !path_utf8[0]) return NULL;
    wp = (wchar_t*)U82W_Alloc(path_utf8);
    if (!wp) return NULL;
    buf = P3ReadFileW(wp, &len, maxBytes);
    free(wp);
    if (!buf) return NULL;
    if (outLen) *outLen = len;
    return (char*)buf;
}
static void P3ExeDirW(wchar_t* out, int cap) {
    wchar_t buf[2048];
    wchar_t* sl;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if ((int)(sizeof(buf) / sizeof(buf[0])) <= cap) {
        GetModuleFileNameW(NULL, buf, 2048);
    } else {
        GetModuleFileNameW(NULL, out, (DWORD)cap);
        sl = wcsrchr(out, L'\\');
        if (sl) sl[0] = 0;
        return;
    }
    buf[2047] = 0;
    sl = wcsrchr(buf, L'\\');
    if (sl) sl[0] = 0;
    _snwprintf(out, (size_t)cap, L"%s", buf);
    out[cap - 1] = 0;
}
/* 规范化路径（消除 .. 与重复分隔符），CreateProcessW 要求规范可执行路径 */
static void P3NormalizeW(const wchar_t* in, wchar_t* out, int cap) {
    wchar_t tmp[2048];
    DWORD n;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!in || !in[0]) return;
    n = GetFullPathNameW(in, 2048, tmp, NULL);
    if (n == 0 || n >= 2048) {
        wcsncpy(out, in, (size_t)cap - 1);
        out[cap - 1] = 0;
        return;
    }
    tmp[2047] = 0;
    _snwprintf(out, (size_t)cap, L"%s", tmp);
    out[cap - 1] = 0;
}
/* 判断 python 解释器所在环境是否带 torch（venv: <root>/Scripts/python.exe，标准: <root>/python.exe） */
static int P3PythonHasTorchW(const wchar_t* pyExe) {
    wchar_t root[1024], cand[1200];
    wchar_t* sl;
    size_t l;
    wcscpy(root, pyExe);
    sl = wcsrchr(root, L'\\');
    if (sl) *sl = 0;          /* 去掉 python.exe */
    l = wcslen(root);
    if (l > 8 && !_wcsicmp(root + l - 8, L"\\Scripts")) root[l - 8] = 0;
    if (l > 4 && !_wcsicmp(root + l - 4, L"\\bin")) root[l - 4] = 0;
    _snwprintf(cand, sizeof(cand) / sizeof(cand[0]), L"%s\\Lib\\site-packages\\torch\\__init__.py", root);
    cand[(sizeof(cand) / sizeof(cand[0])) - 1] = 0;
    if (P3ExistsFileW(cand)) return 1;
    _snwprintf(cand, sizeof(cand) / sizeof(cand[0]), L"%s\\lib\\site-packages\\torch\\__init__.py", root);
    cand[(sizeof(cand) / sizeof(cand[0])) - 1] = 0;
    return P3ExistsFileW(cand);
}
static int P3FindPythonW(P3Job* j, wchar_t* out, int cap, char* err, int ecap) {
    wchar_t exe[1024], cand[1024], envv[1024];
    wchar_t tried[512] = L"";
    int i;
    if (out && cap) out[0] = 0;
    P3ExeDirW(exe, 1024);
    /* 1) 显式参数（信任调用方，只要文件存在） */
    if (j && j->venv_python[0]) {
        wchar_t* wp = (wchar_t*)U82W_Alloc(j->venv_python);
        if (wp) {
            wchar_t nw[1024];
            P3NormalizeW(wp, nw, 1024);
            if (P3ExistsFileW(nw)) { _snwprintf(out, (size_t)cap, L"%s", nw); free(wp); return 1; }
            _snwprintf(tried, sizeof(tried) / sizeof(tried[0]), L"%s ", nw);
            free(wp);
        }
    }
    for (i = 0; i < 8; i++) {
        cand[0] = 0;
        if (i == 0) {
            char sv[900] = "";
            AiGetSetting("photo3d_python", sv, sizeof(sv));
            if (sv[0]) { wchar_t* wp = (wchar_t*)U82W_Alloc(sv); if (wp) { _snwprintf(cand, 1024, L"%s", wp); free(wp); } }
        } else if (i == 1) {
            DWORD n = GetEnvironmentVariableW(L"PHOTO3D_PYTHON", envv, 1024);
            if (n > 0 && n < 1024) _snwprintf(cand, 1024, L"%s", envv);
        } else if (i == 2) _snwprintf(cand, 1024, L"%s\\recon_venv\\Scripts\\python.exe", exe);
        else if (i == 3) _snwprintf(cand, 1024, L"%s\\..\\recon_research\\photo3dgs\\venv\\Scripts\\python.exe", exe);
        else if (i == 4) _snwprintf(cand, 1024, L"%s\\..\\photo3dgs\\venv\\Scripts\\python.exe", exe);
        else if (i == 5) _snwprintf(cand, 1024, L"%s\\python\\python.exe", exe);
        else if (i == 6) _snwprintf(cand, 1024, L"%s\\venv\\Scripts\\python.exe", exe);
        else {
            wchar_t found[1024];
            DWORD n = SearchPathW(NULL, L"python.exe", NULL, 1024, found, NULL);
            if (n > 0 && n < 1024) _snwprintf(cand, 1024, L"%s", found);
        }
        cand[1023] = 0;
        if (!cand[0]) continue;
        {
            wchar_t nw[1024];
            P3NormalizeW(cand, nw, 1024);
            if (!P3ExistsFileW(nw)) continue;
            if (P3PythonHasTorchW(nw)) { _snwprintf(out, (size_t)cap, L"%s", nw); return 1; }
            if (wcslen(tried) + wcslen(nw) + 2 < sizeof(tried) / sizeof(tried[0])) { wcscat(tried, nw); wcscat(tried, L" "); }
        }
    }
    if (err) {
        char* t8 = W2U8_Alloc(tried);
        _snprintf(err, (size_t)ecap,
                  "未找到带 torch+gsplat 的 Python 训练环境（桌面端需要安装 torch/gsplat 的 venv）。"
                  "已尝试：%s。请在设置项 photo3d_python 或任务参数 venv_python 指定 python.exe 路径",
                  t8 ? t8 : "");
        free(t8);
    }
    return 0;
}
static int P3FindColmapW(P3Job* j, wchar_t* out, int cap, char* err, int ecap) {
    wchar_t exe[1024], cand[1024], envv[1024];
    int i;
    if (out && cap) out[0] = 0;
    P3ExeDirW(exe, 1024);
    for (i = 0; i < 8; i++) {
        cand[0] = 0;
        if (i == 0) {
            if (j && j->colmap_exe[0]) { wchar_t* wp = (wchar_t*)U82W_Alloc(j->colmap_exe); if (wp) { _snwprintf(cand, 1024, L"%s", wp); free(wp); } }
        } else if (i == 1) {
            char sv[900] = "";
            AiGetSetting("photo3d_colmap", sv, sizeof(sv));
            if (sv[0]) { wchar_t* wp = (wchar_t*)U82W_Alloc(sv); if (wp) { _snwprintf(cand, 1024, L"%s", wp); free(wp); } }
        } else if (i == 2) {
            DWORD n = GetEnvironmentVariableW(L"PHOTO3D_COLMAP", envv, 1024);
            if (n > 0 && n < 1024) _snwprintf(cand, 1024, L"%s", envv);
        } else if (i == 3) _snwprintf(cand, 1024, L"%s\\tools\\colmap.exe", exe);
        else if (i == 4) _snwprintf(cand, 1024, L"%s\\..\\recon_research\\tools\\colmap313\\bin\\colmap.exe", exe);
        else if (i == 5) _snwprintf(cand, 1024, L"%s\\..\\tools\\colmap313\\bin\\colmap.exe", exe);
        else {
            wchar_t found[1024];
            DWORD n = SearchPathW(NULL, L"colmap.exe", NULL, 1024, found, NULL);
            if (n > 0 && n < 1024) _snwprintf(cand, 1024, L"%s", found);
        }
        cand[1023] = 0;
        if (cand[0]) {
            wchar_t nw[1024];
            P3NormalizeW(cand, nw, 1024);
            if (P3ExistsFileW(nw)) { _snwprintf(out, (size_t)cap, L"%s", nw); return 1; }
        }
    }
    if (err) _snprintf(err, (size_t)ecap, "未找到 COLMAP 可执行文件。请通过任务参数 colmap_exe 或设置项 photo3d_colmap 指定（或安装到 exe 目录 tools\\colmap.exe）");
    return 0;
}
static int P3FindScriptW(P3Job* j, wchar_t* out, int cap, char* err, int ecap) {
    wchar_t exe[1024], cand[1024];
    int i;
    if (out && cap) out[0] = 0;
    P3ExeDirW(exe, 1024);
    for (i = 0; i < 4; i++) {
        cand[0] = 0;
        if (i == 0 && j && j->script[0]) {
            wchar_t* wp = (wchar_t*)U82W_Alloc(j->script);
            if (wp) { _snwprintf(cand, 1024, L"%s", wp); free(wp); }
        } else if (i == 1) {
            char sv[900] = "";
            AiGetSetting("photo3d_script", sv, sizeof(sv));
            if (sv[0]) { wchar_t* wp = (wchar_t*)U82W_Alloc(sv); if (wp) { _snwprintf(cand, 1024, L"%s", wp); free(wp); } }
        } else if (i == 2) _snwprintf(cand, 1024, L"%s\\scripts\\photo3d_recon.py", exe);
        else _snwprintf(cand, 1024, L"%s\\..\\scripts\\photo3d_recon.py", exe);
        cand[1023] = 0;
        if (cand[0]) {
            wchar_t nw[1024];
            P3NormalizeW(cand, nw, 1024);
            if (P3ExistsFileW(nw)) { _snwprintf(out, (size_t)cap, L"%s", nw); return 1; }
        }
    }
    if (err) _snprintf(err, (size_t)ecap, "未找到通用重建管线脚本 scripts\\photo3d_recon.py（可在设置项 photo3d_script 指定）");
    return 0;
}
/* 递归统计/删除目录（用于清理任务工作目录；双端通用兼容层已提供 FindFirstFileW/RemoveDirectoryW） */
static void P3DeleteDirW(const wchar_t* dir) {
    wchar_t pat[2048], full[2048];
    WIN32_FIND_DATAW fd;
    HANDLE h;
    if (!P3ExistsDirW(dir)) return;
    _snwprintf(pat, 2048, L"%s\\*", dir);
    pat[2047] = 0;
    h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
            _snwprintf(full, 2048, L"%s\\%s", dir, fd.cFileName);
            full[2047] = 0;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) P3DeleteDirW(full);
            else {
                DeleteFileW(full);
            }
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir);
}
static void P3DeleteDirU8(const char* dir_utf8) {
    wchar_t* wp;
    if (!dir_utf8 || !dir_utf8[0]) return;
    wp = (wchar_t*)U82W_Alloc(dir_utf8);
    if (!wp) return;
    P3DeleteDirW(wp);
    free(wp);
}
/* 任务工作目录（data/photo3d/jobs/<job_id>）宽字符/UTF-8 路径 */
static int P3JobDirW(const char* job_id, wchar_t* out, int cap) {
    wchar_t* jw;
    if (!g_dataDir[0] || !job_id || !job_id[0]) return 0;
    jw = (wchar_t*)U82W_Alloc(job_id);
    if (!jw) return 0;
    _snwprintf(out, (size_t)cap, L"%s\\photo3d\\jobs\\%s", g_dataDir, jw);
    out[cap - 1] = 0;
    free(jw);
    return 1;
}
static char* P3JobDirU8(const char* job_id) {
    wchar_t wd[2048];
    if (!P3JobDirW(job_id, wd, 2048)) return NULL;
    return W2U8_Alloc(wd);
}
/* 读取管线日志尾部（UTF-8，最多 maxBytes） */
static void P3ReadLogTail(const char* log_path_utf8, char* out, int cap, int maxBytes) {
    wchar_t* wp;
    FILE* f;
    long sz;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!log_path_utf8 || !log_path_utf8[0]) return;
    wp = (wchar_t*)U82W_Alloc(log_path_utf8);
    if (!wp) return;
    f = _wfopen(wp, L"rb");
    free(wp);
    if (!f) return;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return; }
    sz = ftell(f);
    if (sz < 0) { fclose(f); return; }
    {
        long start = sz > maxBytes ? sz - maxBytes : 0;
        long n;
        if (fseek(f, start, SEEK_SET) != 0) { fclose(f); return; }
        n = (long)fread(out, 1, (size_t)(cap - 1), f);
        if (n < 0) n = 0;
        if (n >= cap) n = cap - 1;
        out[n] = 0;
        /* 去掉可能的半个 UTF-8 首字节，保证前端显示不乱码 */
        {
            long k = 0;
            if (start > 0) {
                while (k < n && ((unsigned char)out[k] & 0xC0) == 0x80) k++;
                if (k > 0 && k < n) memmove(out, out + k, (size_t)(n - k) + 1);
            }
        }
    }
    fclose(f);
}

/* ================= 案件时间线 / 模型注册 / 实景世界挂载（通用训练） ================= */
static void P3AddCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail) {
    char at[32], canon[2048], hash[65];
    const char* pps[1];
    const char* ces[7];
    char* prev;
    int ch = 0;
    if (!case_id || !case_id[0]) return;
    P3EnsureTables();
    NowStr(at, sizeof(at));
    pps[0] = case_id;
    prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", pps, 1);
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    if (!prev) prev = _strdup("GENESIS");
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev ? prev : "GENESIS", case_id, kind ? kind : "", detail ? detail : "", at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, hash);
    ces[0] = case_id; ces[1] = (actor && actor[0]) ? actor : "photo3d"; ces[2] = kind ? kind : "";
    ces[3] = detail ? detail : ""; ces[4] = at; ces[5] = prev ? prev : "GENESIS"; ces[6] = hash;
    DbLock();
    P3RunLocked("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ces, 7, &ch);
    DbUnlock();
    free(prev);
}

/* 新建/更新实景世界：splats 指向新模型，保留照片相册 media，清空旧房间 photoRoom/roomModel */
static int P3ApplyTrainedWorld(const char* job_id, const char* case_id, const char* title, const char* model_id,
                               const char* model_name, const char* world_id_in, int create_world,
                               char* out_world_id, int wcap, char* created_world_id, int ccap, char* msg, int mcap) {
    char wid[160] = "", created[160] = "", at[40];
    char* scene_json = NULL;
    char* sj = NULL;
    cJSON* scene = NULL;
    int found = 0, ok = 0, ch = 0;
    int isNative = 0;
    if (job_id && job_id[0]) {
        const char* jp[1];
        char* jm;
        jp[0] = job_id;
        jm = DbScalar("SELECT COALESCE(mode,'') FROM photo3d_jobs WHERE id=? LIMIT 1", jp, 1);
        if (jm && !strcmp(jm, "native")) isNative = 1;
        free(jm);
    }
    if (msg && mcap) msg[0] = 0;
    if (out_world_id && wcap) out_world_id[0] = 0;
    if (created_world_id && ccap) created_world_id[0] = 0;
    if (!model_id || !model_id[0]) { if (msg) _snprintf(msg, (size_t)mcap, "缺少模型 id"); return 0; }
    if (world_id_in && world_id_in[0]) {
        const char* ps[1];
        ps[0] = world_id_in;
        scene_json = DbScalar("SELECT COALESCE(scene_json,'') FROM scene_worlds WHERE id=? LIMIT 1", ps, 1);
        if (!scene_json || !scene_json[0]) {
            free(scene_json);
            if (msg) _snprintf(msg, (size_t)mcap, "指定的实景世界不存在：%s", world_id_in);
            return 0;
        }
        found = 1;
        P3Copy(wid, sizeof(wid), world_id_in);
        scene = cJSON_Parse(scene_json);
        free(scene_json);
    } else {
        if (!create_world) {
            if (msg) _snprintf(msg, (size_t)mcap, "未指定 world_id 且未允许新建世界");
            return 0;
        }
        if (case_id && case_id[0]) {
            const char* ps[1];
            char* base;
            ps[0] = case_id;
            base = DbScalar("SELECT COALESCE(scene_json,'') FROM scene_worlds WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", ps, 1);
            if (base && base[0]) scene = cJSON_Parse(base);
            free(base);
        }
        {
            char nid[96];
            NewId("world", nid, sizeof(nid));
            P3Copy(wid, sizeof(wid), nid);
            P3Copy(created, sizeof(created), nid);
        }
    }
    if (!scene) {
        cJSON* env, *bnd;
        scene = cJSON_CreateObject();
        cJSON_AddNumberToObject(scene, "version", 1);
        cJSON_AddStringToObject(scene, "case_id", case_id ? case_id : "");
        env = cJSON_CreateObject();
        cJSON_AddStringToObject(env, "time_of_day", "day");
        cJSON_AddStringToObject(env, "weather", "clear");
        cJSON_AddNumberToObject(env, "wind", 0.2);
        cJSON_AddNumberToObject(env, "fog", 0.06);
        cJSON_AddNumberToObject(env, "exposure", 1.05);
        cJSON_AddItemToObject(scene, "environment", env);
        bnd = cJSON_CreateObject();
        cJSON_AddNumberToObject(bnd, "x", 1);
        cJSON_AddNumberToObject(bnd, "y", 1);
        cJSON_AddNumberToObject(bnd, "z", 1);
        cJSON_AddItemToObject(scene, "bounds", bnd);
        cJSON_AddItemToObject(scene, "media", cJSON_CreateArray());
        cJSON_AddItemToObject(scene, "structures", cJSON_CreateArray());
        cJSON_AddItemToObject(scene, "actors", cJSON_CreateArray());
        cJSON_AddItemToObject(scene, "events", cJSON_CreateArray());
        cJSON_AddItemToObject(scene, "anchors", cJSON_CreateArray());
    }
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "id");
    cJSON_AddStringToObject(scene, "id", wid);
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "case_id");
    cJSON_AddStringToObject(scene, "case_id", case_id ? case_id : "");
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "title");
    cJSON_AddStringToObject(scene, "title", (title && title[0]) ? title : ((model_name && model_name[0]) ? model_name : "照片3DGS真实重建"));
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "indoor");
    cJSON_AddBoolToObject(scene, "indoor", 1);
    if (isNative) {
        const char* mp[1];
        char* dims;
        mp[0] = model_id;
        dims = DbScalar("SELECT COALESCE(real_length,'0')||'|'||COALESCE(real_width,'0')||'|'||COALESCE(real_height,'0') FROM scene_models WHERE id=? LIMIT 1", mp, 1);
        if (dims && dims[0]) {
            double dl, dw, dh;
            if (sscanf(dims, "%lf|%lf|%lf", &dl, &dw, &dh) == 3 && dl > 0.05 && dw > 0.05 && dh > 0.05) {
                cJSON* bnd = cJSON_CreateObject();
                cJSON_AddNumberToObject(bnd, "x", dl);
                cJSON_AddNumberToObject(bnd, "y", dh);
                cJSON_AddNumberToObject(bnd, "z", dw);
                cJSON_DeleteItemFromObjectCaseSensitive(scene, "bounds");
                cJSON_AddItemToObject(scene, "bounds", bnd);
            }
        }
        free(dims);
    }
    /* 来源标记：photo3dgs 训练/端侧重建模型（渲染器按 realroom 模型做照片去絮状清理） */
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "source");
    {
        cJSON* src = cJSON_CreateObject();
        cJSON_AddStringToObject(src, "mode", "realroom");
        cJSON_AddStringToObject(src, "model_id", model_id);
        cJSON_AddStringToObject(src, "prompt", isNative
                                ? "多角度照片端侧真实重建（多尺度特征 + 增量 SfM + 多视图稠密 + 体素高斯 3DGS PLY）"
                                : "多角度照片 3DGS 真实重建（COLMAP SfM + gsplat 训练）");
        cJSON_AddItemToObject(scene, "source", src);
    }
    /* splats 指向新模型（保持数组结构供渲染器加载） */
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "splats");
    {
        cJSON* arr = cJSON_CreateArray();
        cJSON* so = cJSON_CreateObject();
        cJSON* cl = cJSON_CreateObject();
        cJSON_AddStringToObject(so, "id", "splat_main");
        cJSON_AddStringToObject(so, "model_id", model_id);
        if (model_name && model_name[0]) cJSON_AddStringToObject(so, "name", model_name);
        cJSON_AddNumberToObject(so, "opacity", 0.94);
        cJSON_AddBoolToObject(cl, "enabled", 1);
        cJSON_AddNumberToObject(cl, "min_opacity", isNative ? 0.05 : 0.35);
        cJSON_AddNumberToObject(cl, "max_splat_size", isNative ? 0.30 : 0.018);
        cJSON_AddNumberToObject(cl, "outlier_k", 2.2);
        cJSON_AddNumberToObject(cl, "max_points", 260000);
        cJSON_AddNumberToObject(cl, "_sizeMul", isNative ? 1.0 : 0.30);
        cJSON_AddItemToObject(so, "clean", cl);
        cJSON_AddItemToArray(arr, so);
        cJSON_AddItemToObject(scene, "splats", arr);
    }
    /* 清空绑定旧房间的字段，避免渲染器优先画旧贴图/旧网格 */
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "photoRoom");
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "roomModel");
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "photo3d");
    {
        cJSON* p3 = cJSON_CreateObject();
        cJSON_AddStringToObject(p3, "job_id", job_id ? job_id : "");
        cJSON_AddStringToObject(p3, "engine", isNative ? "xizhao-ondevice-photo3d" : "photo3dgs");
        cJSON_AddStringToObject(p3, "model_id", model_id);
        cJSON_AddStringToObject(p3, "method", isNative ? "multi-scale-sift-lite+incremental-sfm+plane-sweep-mvs+voxel-gaussians(3dgs-ply)" : "colmap-sfm+gsplat-3dgs");
        cJSON_AddItemToObject(scene, "photo3d", p3);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "summary");
    cJSON_AddStringToObject(scene, "summary", isNative
        ? "多角度照片经端侧离线真实重建（增量 SfM + 平面扫描稠密 + 体素高斯 3DGS PLY，真实照片几何与纹理）得到的实景模型；照片相册作为资料墙保留。"
        : "多角度照片经 COLMAP SfM + 3DGS 训练得到的真实重建模型；与案件 3DGS 扫描叠加显示，照片相册作为资料墙保留。");
    {
        cJSON* notes = P3Item(scene, "notes");
        char note[300];
        _snprintf(note, sizeof(note), "照片3DGS真实训练完成：模型 %s（任务 %s）", model_id, job_id ? job_id : "");
        note[sizeof(note) - 1] = 0;
        if (!notes || !cJSON_IsArray(notes)) {
            notes = cJSON_CreateArray();
            cJSON_AddItemToObject(scene, "notes", notes);
        }
        if (cJSON_GetArraySize(notes) < 60) cJSON_AddItemToArray(notes, cJSON_CreateString(note));
    }
    NowStr(at, sizeof(at));
    sj = cJSON_PrintUnformatted(scene);
    cJSON_Delete(scene);
    if (!sj) { if (msg) _snprintf(msg, (size_t)mcap, "场景序列化失败（内存不足）"); return 0; }
    if (found) {
        const char* ps[3];
        ps[0] = sj; ps[1] = at; ps[2] = wid;
        DbLock();
        ok = P3RunLocked("UPDATE scene_worlds SET scene_json=?, updated_at=? WHERE id=?", ps, 3, &ch);
        DbUnlock();
    } else {
        char ttl[220];
        const char* ps[7];
        P3Copy(ttl, sizeof(ttl), (title && title[0]) ? title : ((model_name && model_name[0]) ? model_name : "照片3DGS真实重建"));
        ps[0] = wid; ps[1] = case_id ? case_id : ""; ps[2] = ttl; ps[3] = sj;
        ps[4] = "photo3d_train"; ps[5] = at; ps[6] = at;
        DbLock();
        ok = P3RunLocked("INSERT INTO scene_worlds(id,case_id,title,scene_json,source,created_at,updated_at) VALUES(?,?,?,?,?,?,?)", ps, 7, &ch);
        DbUnlock();
    }
    free(sj);
    if (!ok || ch < 1) { if (msg) _snprintf(msg, (size_t)mcap, "写入实景世界失败"); return 0; }
    if (out_world_id && wcap) P3Copy(out_world_id, (size_t)wcap, wid);
    if (created_world_id && ccap) P3Copy(created_world_id, (size_t)ccap, created);
    if (msg && mcap) _snprintf(msg, (size_t)mcap, "%s", created[0] ? "已新建实景世界并挂载照片3DGS模型" : "已更新实景世界：splats 指向照片3DGS模型并清空旧房间字段");
    return 1;
}

/* 把训练产出的 PLY 复制到 data/models/<case>/<model_id>.ply 并写入 scene_models 行 */
static int P3RegisterTrainedPly(const char* job_id, const char* case_id, const char* model_id, const char* model_name,
                                const char* ply_src_utf8, double dimsX, double dimsY, double dimsZ,
                                const char* metadata_json, char* out_model_path, int pcap, char* err, int ecap) {
    wchar_t dirW[2048], srcW[2048], dstW[2048];
    wchar_t* tmp;
    char* destU8 = NULL;
    char rl[64], rw[64], rh[64], at[32];
    const char* ps[11];
    int ch = 0, ok;
    if (out_model_path && pcap) out_model_path[0] = 0;
    if (!case_id || !case_id[0]) { if (err) _snprintf(err, (size_t)ecap, "缺少 case_id，无法注册模型"); return 0; }
    if (!ply_src_utf8 || !ply_src_utf8[0]) { if (err) _snprintf(err, (size_t)ecap, "模型 PLY 路径为空"); return 0; }
    {
        wchar_t* cw = (wchar_t*)U82W_Alloc(case_id);
        wchar_t* mw = (wchar_t*)U82W_Alloc(model_id);
        if (!cw || !mw) { free(cw); free(mw); if (err) _snprintf(err, (size_t)ecap, "内存不足"); return 0; }
        if (g_dataDir[0]) _snwprintf(dirW, 2048, L"%s\\models\\%s", g_dataDir, cw);
        else _snwprintf(dirW, 2048, L"models\\%s", cw);
        dirW[2047] = 0;
        _snwprintf(dstW, 2048, L"%s\\%s.ply", dirW, mw);
        dstW[2047] = 0;
        free(cw);
        free(mw);
    }
    if (!P3MkdirsW(dirW)) {
        char* d8 = W2U8_Alloc(dirW);
        if (err) _snprintf(err, (size_t)ecap, "创建模型目录失败：%s", d8 ? d8 : "");
        free(d8);
        return 0;
    }
    tmp = (wchar_t*)U82W_Alloc(ply_src_utf8);
    if (!tmp) { if (err) _snprintf(err, (size_t)ecap, "内存不足"); return 0; }
    wcsncpy(srcW, tmp, 2047); srcW[2047] = 0;
    free(tmp);
    if (!P3ExistsFileW(srcW)) {
        if (err) _snprintf(err, (size_t)ecap, "训练产出的 PLY 不存在：%s", ply_src_utf8);
        return 0;
    }
    DeleteFileW(dstW);
    if (!CopyFileW(srcW, dstW, TRUE)) {
        if (err) _snprintf(err, (size_t)ecap, "复制模型 PLY 到 data/models 失败（错误码 %lu）", (unsigned long)GetLastError());
        return 0;
    }
    destU8 = W2U8_Alloc(dstW);
    if (!destU8 || !destU8[0]) { free(destU8); if (err) _snprintf(err, (size_t)ecap, "模型路径转换失败"); return 0; }
    _snprintf(rl, sizeof(rl), "%.6f", dimsX);
    _snprintf(rw, sizeof(rw), "%.6f", dimsZ);
    _snprintf(rh, sizeof(rh), "%.6f", dimsY);
    rl[sizeof(rl) - 1] = 0; rw[sizeof(rw) - 1] = 0; rh[sizeof(rh) - 1] = 0;
    NowStr(at, sizeof(at));
    ps[0] = model_id; ps[1] = case_id; ps[2] = (model_name && model_name[0]) ? model_name : "照片3DGS真实重建";
    ps[3] = destU8; ps[4] = rl; ps[5] = rw; ps[6] = rh;
    ps[7] = "photo3dgs"; ps[8] = metadata_json ? metadata_json : ""; ps[9] = at; ps[10] = at;
    DbLock();
    ok = P3RunLocked("INSERT OR REPLACE INTO scene_models(id,case_id,name,model_path,real_length,real_width,real_height,"
                     "source,metadata,created_at,updated_at) VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11, &ch);
    DbUnlock();
    if (!ok || ch < 1) {
        DeleteFileW(dstW);
        free(destU8);
        if (err) _snprintf(err, (size_t)ecap, "模型入库失败（scene_models）");
        return 0;
    }
    if (out_model_path && pcap) P3Copy(out_model_path, (size_t)pcap, destU8);
    free(destU8);
    return 1;
}

/* 解析结果 JSON 中的模型尺寸（优先 result.model.dims_m，其次 result.room.dimensions_3dgs_m） */
static int P3DimsFromResult(cJSON* r, double dims[3]) {
    cJSON* m, *dm;
    int i;
    dims[0] = dims[1] = dims[2] = 0;
    if (!r) return 0;
    m = P3Item(r, "model");
    dm = m ? P3Item(m, "dims_m") : NULL;
    if (!dm || !cJSON_IsArray(dm) || cJSON_GetArraySize(dm) < 3) {
        cJSON* room = P3Item(r, "room");
        dm = room ? P3Item(room, "dimensions_3dgs_m") : NULL;
    }
    if (!dm || !cJSON_IsArray(dm) || cJSON_GetArraySize(dm) < 3) return 0;
    for (i = 0; i < 3; i++) {
        cJSON* it = cJSON_GetArrayItem(dm, i);
        if (it && cJSON_IsNumber(it)) dims[i] = cJSON_GetNumberValue(it);
    }
    return (dims[0] > 0 && dims[1] > 0 && dims[2] > 0) ? 1 : 0;
}

/* 案件默认对齐目标：最近一个非照片训练（id 不含 photo3dgs）且模型文件存在的 scene_models */
static int P3PickDefaultTarget(const char* case_id, char* mid_out, int mcap, char* ply_out, int pcap) {
    char* id = NULL;
    char* path = NULL;
    char* orsql = NULL;
    int i;
    if (mid_out && mcap) mid_out[0] = 0;
    if (ply_out && pcap) ply_out[0] = 0;
    if (!case_id || !case_id[0]) return 0;
    {
        sqlite3_stmt* st = NULL;
        P3EnsureTables();
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(id,''),COALESCE(model_path,'') FROM scene_models WHERE case_id=? AND COALESCE(model_path,'')<>'' "
                                        "ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 30", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                const char* idv = P3Txt(st, 0);
                const char* pv = P3Txt(st, 1);
                int lower_has_p3 = 0;
                const char* q;
                for (q = idv; q && *q; q++) {
                    if ((q[0] == 'p' || q[0] == 'P') && !_strnicmp(q, "photo3dgs", 9)) { lower_has_p3 = 1; break; }
                }
                if (lower_has_p3) continue;
                id = _strdup(idv);
                path = _strdup(pv);
                break;
            }
            S.finalize(st);
        }
        DbUnlock();
        (void)orsql; (void)i;
        if (id && id[0] && path && path[0]) {
            wchar_t* wp = (wchar_t*)U82W_Alloc(path);
            int ex = wp ? P3ExistsFileW(wp) : 0;
            if (wp) free(wp);
            if (ex) {
                if (mid_out) P3Copy(mid_out, (size_t)mcap, id);
                if (ply_out) P3Copy(ply_out, (size_t)pcap, path);
                free(id); free(path);
                return 1;
            }
        }
        free(id); free(path);
    }
    return 0;
}

/* 把任务输入照片物化为本地文件并生成 manifest JSON（供 Python 管线 --photos-json 使用）。
 * 返回 manifest 路径（UTF-8，写入 out 缓冲）与有效照片数；outCount 可为 NULL。 */
static int P3MaterializePhotos(P3Job* j, char* manifest_path_out, int mcap, int* outCount) {
    wchar_t jobW[2048], inW[2048];
    char jobU8[2048] = "", inU8[2048] = "";
    cJSON* root = NULL;
    cJSON* arr = NULL;
    char* js = NULL;
    int i, written = 0;
    if (outCount) *outCount = 0;
    if (manifest_path_out && mcap) manifest_path_out[0] = 0;
    if (!P3JobDirW(j->job_id, jobW, 2048)) return 0;
    _snwprintf(inW, 2048, L"%s\\inputs", jobW);
    inW[2047] = 0;
    P3MkdirsW(jobW);
    P3MkdirsW(inW);
    {
        char* t1 = W2U8_Alloc(jobW);
        char* t2 = W2U8_Alloc(inW);
        if (t1) { P3Copy(jobU8, sizeof(jobU8), t1); free(t1); }
        if (t2) { P3Copy(inU8, sizeof(inU8), t2); free(t2); }
    }
    root = cJSON_CreateObject();
    arr = cJSON_CreateArray();
    cJSON_AddStringToObject(root, "case_id", j->case_id);
    cJSON_AddItemToObject(root, "photos", arr);
    for (i = 0; i < j->nphotos; i++) {
        P3PhotoIn* ph = &j->photos[i];
        char name[200] = "", ext[16] = ".jpg", base[120], safe[160], fname[220] = "", fpath[2300] = "";
        const char* nm;
        int k;
        if (!ph->data || !ph->data[0]) continue;
        nm = ph->name[0] ? ph->name : "photo.jpg";
        P3Copy(name, sizeof(name), nm);
        if (ph->kind == 2) {
            /* 本地文件路径：直接写入清单（Python 统一转码/缩放） */
            {
                wchar_t* wp = (wchar_t*)U82W_Alloc(ph->data);
                int ex = wp ? P3ExistsFileW(wp) : 0;
                if (wp) free(wp);
                if (!ex) continue;
            }
            {
                cJSON* o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "name", name);
                cJSON_AddStringToObject(o, "path", ph->data);
                cJSON_AddItemToArray(arr, o);
                written++;
            }
            continue;
        }
        /* 生成安全文件名（保留原 ASCII 文件名便于稀疏模型命名匹配/复用） */
        P3Copy(base, sizeof(base), P3BaseName(name));
        for (k = 0; base[k]; k++) {
            unsigned char c = (unsigned char)base[k];
            if (!(isalnum(c) || c == '.' || c == '_' || c == '-')) base[k] = '_';
        }
        if (!base[0] || !strcmp(base, ".")) P3Copy(base, sizeof(base), "photo");
        /* 扩展名 */
        {
            const char* dot = strrchr(base, '.');
            if (dot && strlen(dot) <= 8) {
                P3Copy(ext, sizeof(ext), dot);
                base[dot - base] = 0;
            } else if (strstr(ph->mime, "png")) P3Copy(ext, sizeof(ext), ".png");
            else if (strstr(ph->mime, "webp")) P3Copy(ext, sizeof(ext), ".webp");
            if (!base[0]) P3Copy(base, sizeof(base), "photo");
        }
        _snprintf(safe, sizeof(safe), "%04d_%s", i + 1, base);
        safe[sizeof(safe) - 1] = 0;
        _snprintf(fname, sizeof(fname), "%s%s", safe, ext);
        fname[sizeof(fname) - 1] = 0;
        _snprintf(fpath, sizeof(fpath), "%s\\%s", inU8, fname);
        fpath[sizeof(fpath) - 1] = 0;
        if (ph->kind == 3) {
            int blen = 0;
            unsigned char* bytes = P3B64Decode(ph->data, &blen);
            if (!bytes || blen <= 0) {
                if (bytes) free(bytes);
                continue;
            }
            if (!P3WriteFileU8(fpath, bytes, (size_t)blen)) { free(bytes); continue; }
            free(bytes);
        } else if (ph->kind == 1) {
            char mime[48] = "", aname[200] = "", *b64 = NULL;
            int blen = 0;
            unsigned char* bytes;
            if (!P3LoadAsset(ph->data, mime, sizeof(mime), aname, sizeof(aname), &b64) || !b64) { free(b64); continue; }
            bytes = P3B64Decode(b64, &blen);
            free(b64);
            if (!bytes || blen <= 0) { if (bytes) free(bytes); continue; }
            if (!P3WriteFileU8(fpath, bytes, (size_t)blen)) { free(bytes); continue; }
            free(bytes);
        } else if (ph->kind == 0) {
            int blen = 0;
            unsigned char* rgb = P3B64Decode(ph->data, &blen);
            unsigned char* png;
            int pngLen = 0;
            if (!rgb || ph->w <= 0 || ph->h <= 0 || (long long)blen < (long long)ph->w * ph->h * 3) { free(rgb); continue; }
            png = P3PngEncode(rgb, ph->w, ph->h, &pngLen);
            free(rgb);
            if (!png) continue;
            if (!P3WriteFileU8(fpath, png, (size_t)pngLen)) { free(png); continue; }
            free(png);
        } else continue;
        {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", name);
            cJSON_AddStringToObject(o, "path", fpath);
            cJSON_AddItemToArray(arr, o);
            written++;
        }
    }
    js = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!js) return 0;
    {
        char mp[2300];
        _snprintf(mp, sizeof(mp), "%s\\inputs.json", jobU8);
        mp[sizeof(mp) - 1] = 0;
        if (!P3WriteFileU8(mp, js, strlen(js))) { free(js); return 0; }
        if (manifest_path_out && mcap) P3Copy(manifest_path_out, (size_t)mcap, mp);
    }
    free(js);
    if (outCount) *outCount = written;
    return written > 0;
}

static int P3Arr3J(cJSON* arr, double out[3]) {
    int i;
    if (!arr || !cJSON_IsArray(arr) || cJSON_GetArraySize(arr) < 3) return 0;
    for (i = 0; i < 3; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        if (!it || !cJSON_IsNumber(it)) return 0;
        out[i] = cJSON_GetNumberValue(it);
    }
    return 1;
}
static double P3Mat3At(cJSON* m, int r, int c) {
    cJSON* row, *v;
    if (!m || !cJSON_IsArray(m)) return 0.0;
    row = cJSON_GetArrayItem(m, r);
    v = row ? cJSON_GetArrayItem(row, c) : NULL;
    return (v && cJSON_IsNumber(v)) ? cJSON_GetNumberValue(v) : 0.0;
}
static int P3FillPoses(cJSON* root, P3Poses* pp) {
    cJSON* intr, *K, *imgs, *pj;
    int n, i;
    memset(pp, 0, sizeof(*pp));
    if (!root || !cJSON_IsObject(root)) return 0;
    intr = P3Item(root, "intrinsics_feature");
    K = intr ? P3Item(intr, "K") : NULL;
    if (K && cJSON_IsArray(K)) {
        pp->fx = P3Mat3At(K, 0, 0); pp->cx = P3Mat3At(K, 0, 2);
        pp->fy = P3Mat3At(K, 1, 1); pp->cy = P3Mat3At(K, 1, 2);
        pp->sfmW = P3JNum(intr, "width", 0);
        pp->sfmH = P3JNum(intr, "height", 0);
    }
    if (pp->sfmW <= 0 || pp->sfmH <= 0) { pp->sfmW = 1600; pp->sfmH = 1200; }
    if (pp->fx <= 0 || pp->fy <= 0) { pp->fx = 1066.796875; pp->fy = 1066.796875; pp->cx = pp->sfmW * 0.5; pp->cy = pp->sfmH * 0.5; }
    imgs = P3Item(root, "images");
    if (!imgs || !cJSON_IsArray(imgs)) return 0;
    n = cJSON_GetArraySize(imgs);
    for (i = 0; i < n && pp->ncam < P3_MAX_CAMS; i++) {
        cJSON* im = cJSON_GetArrayItem(imgs, i);
        cJSON* R, *t, *C, *U, *reg, *fj;
        P3Cam* c;
        int r, k;
        int okR, okT, okC, okU;
        if (!im || !cJSON_IsObject(im)) continue;
        reg = P3Item(im, "registered");
        if (reg && cJSON_IsBool(reg) && !cJSON_IsTrue(reg)) continue;
        R = P3Item(im, "R_world_to_cam");
        t = P3Item(im, "t_world_to_cam");
        C = P3Item(im, "center_world");
        U = P3Item(im, "up_world");
        if (!R || !cJSON_IsArray(R)) continue;
        c = &pp->cams[pp->ncam];
        memset(c, 0, sizeof(*c));
        fj = P3Item(im, "file");
        P3Copy(c->file, sizeof(c->file), (fj && cJSON_IsString(fj)) ? fj->valuestring : "");
        okT = t && P3Arr3J(t, c->t);
        okC = C && P3Arr3J(C, c->C);
        okU = U && P3Arr3J(U, c->up);
        if (!okT) continue;
        for (r = 0; r < 3; r++) for (k = 0; k < 3; k++) c->R[r * 3 + k] = P3Mat3At(R, r, k);
        if (!okC) { /* C = -R^T t */ for (k = 0; k < 3; k++) c->C[k] = -(c->R[0 * 3 + k] * c->t[0] + c->R[1 * 3 + k] * c->t[1] + c->R[2 * 3 + k] * c->t[2]); }
        if (!okU) { /* camera up = -R[1,:] */ c->up[0] = -c->R[3]; c->up[1] = -c->R[4]; c->up[2] = -c->R[5]; }
        pp->ncam++;
    }
    pj = P3Item(root, "points");
    if (pj && cJSON_IsArray(pj)) {
        int pn = cJSON_GetArraySize(pj);
        pp->pts = (double*)malloc(sizeof(double) * 3 * (size_t)(pn > 0 ? pn : 1));
        if (pp->pts) {
            for (i = 0; i < pn && pp->npts < 60000; i++) {
                cJSON* p = cJSON_GetArrayItem(pj, i);
                cJSON* xyz = p ? P3Item(p, "xyz") : NULL;
                double q[3];
                if (!xyz || !P3Arr3J(xyz, q)) continue;
                if (q[0] != q[0] || q[1] != q[1] || q[2] != q[2]) continue;
                if (fabs(q[0]) > 1e6 || fabs(q[1]) > 1e6 || fabs(q[2]) > 1e6) continue;
                pp->pts[pp->npts * 3] = q[0]; pp->pts[pp->npts * 3 + 1] = q[1]; pp->pts[pp->npts * 3 + 2] = q[2];
                pp->npts++;
            }
        }
    }
    return pp->ncam > 0 ? 1 : 0;
}
static cJSON* P3LoadPosesRoot(const char* poses_inline, char* err, int ecap) {
    wchar_t wp[1024];
    unsigned char* buf;
    int len = 0;
    cJSON* r;
    if (poses_inline && poses_inline[0]) {
        const char* s = poses_inline;
        while (*s && (unsigned char)*s <= 32) s++;
        if (*s == '{') {
            r = cJSON_Parse(s);
            if (r) return r;
        } else {
            buf = P3ReadPathUtf8(s, &len, 64 * 1024 * 1024);
            if (buf) {
                r = cJSON_ParseWithLength((const char*)buf, (size_t)len);
                free(buf);
                if (r) return r;
            }
            if (err) _snprintf(err, (size_t)ecap, "位姿 JSON 无法解析或文件不可读：%s", s);
            return NULL;
        }
    }
    if (P3DataPathW("room_recon/sfm_result.json", wp, 1024) && P3FileExistsW(wp)) {
        buf = P3ReadFileW(wp, &len, 64 * 1024 * 1024);
        if (buf) {
            r = cJSON_ParseWithLength((const char*)buf, (size_t)len);
            free(buf);
            if (r) return r;
        }
    }
    if (P3DataPathW("photo3d/sfm_result.json", wp, 1024) && P3FileExistsW(wp)) {
        buf = P3ReadFileW(wp, &len, 64 * 1024 * 1024);
        if (buf) {
            r = cJSON_ParseWithLength((const char*)buf, (size_t)len);
            free(buf);
            if (r) return r;
        }
    }
    if (err) _snprintf(err, (size_t)ecap, "缺少相机位姿文件（快速本地投影需要 poses/sfm_path 指定，或 data/room_recon/sfm_result.json、data/photo3d/sfm_result.json）；没有位姿时请改用 scene.photo3d.train 真实 3DGS 训练或协同桌面端");
    return NULL;
}

/* 盒式降采样 RGB 到最长边 maxSide */
static unsigned char* P3Downsample(const unsigned char* src, int sw, int sh, int maxSide, int* ow, int* oh) {
    int ms = sw > sh ? sw : sh;
    int dw, dh, y, x;
    unsigned char* dst;
    if (!src || sw <= 0 || sh <= 0) return NULL;
    if (maxSide <= 0 || ms <= maxSide) {
        unsigned char* cp = (unsigned char*)malloc((size_t)sw * (size_t)sh * 3);
        if (cp) memcpy(cp, src, (size_t)sw * (size_t)sh * 3);
        *ow = sw; *oh = sh;
        return cp;
    }
    dw = (int)((double)sw * maxSide / ms + 0.5); if (dw < 1) dw = 1;
    dh = (int)((double)sh * maxSide / ms + 0.5); if (dh < 1) dh = 1;
    dst = (unsigned char*)malloc((size_t)dw * (size_t)dh * 3);
    if (!dst) return NULL;
    for (y = 0; y < dh; y++) {
        int y0 = (int)((double)y * sh / dh), y1 = (int)((double)(y + 1) * sh / dh);
        int yy;
        if (y1 <= y0) y1 = y0 + 1;
        if (y1 > sh) y1 = sh;
        for (x = 0; x < dw; x++) {
            int x0 = (int)((double)x * sw / dw), x1 = (int)((double)(x + 1) * sw / dw);
            long long r = 0, g = 0, b = 0;
            int cnt = 0, xx;
            unsigned char* d;
            if (x1 <= x0) x1 = x0 + 1;
            if (x1 > sw) x1 = sw;
            for (yy = y0; yy < y1; yy++) {
                for (xx = x0; xx < x1; xx++) {
                    const unsigned char* p = src + ((size_t)yy * sw + xx) * 3;
                    r += p[0]; g += p[1]; b += p[2]; cnt++;
                }
            }
            if (cnt < 1) cnt = 1;
            d = dst + ((size_t)y * dw + x) * 3;
            d[0] = (unsigned char)(r / cnt); d[1] = (unsigned char)(g / cnt); d[2] = (unsigned char)(b / cnt);
        }
    }
    *ow = dw; *oh = dh;
    return dst;
}

/* 解码一张输入照片为降采样后的 RGB，并输出用于匹配相机的名称 */
static unsigned char* P3DecodePhoto(P3PhotoIn* ph, int maxSide, int* ow, int* oh, char* nameOut, int nameCap, char* err, int ecap) {
    unsigned char* srgb = NULL;
    unsigned char* owned = NULL;
    int sw = 0, sh = 0;
    unsigned char* out;
    if (nameOut && nameCap) nameOut[0] = 0;
    if (!ph) return NULL;
    if (ph->kind == 0) {
        int blen = 0;
        unsigned char* b = P3B64Decode(ph->data, &blen);
        if (!b || ph->w <= 0 || ph->h <= 0 || (long long)blen < (long long)ph->w * ph->h * 3) {
            free(b);
            if (err) _snprintf(err, (size_t)ecap, "原始像素数据无效（%s）", ph->name);
            return NULL;
        }
        sw = ph->w; sh = ph->h; srgb = b; owned = b;
        if (nameOut && nameCap) P3Copy(nameOut, (size_t)nameCap, ph->name);
    } else if (ph->kind == 3) {
        int blen = 0, nch = 0;
        unsigned char* bytes = P3B64Decode(ph->data, &blen);
        if (!bytes) {
            if (err) _snprintf(err, (size_t)ecap, "图片数据（dataURL/base64）无效：%s", ph->name);
            return NULL;
        }
        srgb = stbi_load_from_memory(bytes, blen, &sw, &sh, &nch, 3);
        free(bytes);
        if (!srgb) {
            if (err) _snprintf(err, (size_t)ecap, "图片解码失败：%s", ph->name);
            return NULL;
        }
        owned = srgb;
        if (nameOut && nameCap) P3Copy(nameOut, (size_t)nameCap, ph->name[0] ? ph->name : "photo.jpg");
    } else if (ph->kind == 1) {
        char mime[48] = "", name[200] = "", *b64 = NULL;
        int blen = 0, nch = 0;
        unsigned char* bytes;
        if (!P3LoadAsset(ph->data, mime, sizeof(mime), name, sizeof(name), &b64) || !b64) {
            free(b64);
            if (err) _snprintf(err, (size_t)ecap, "案件照片资产不存在：%s", ph->data);
            return NULL;
        }
        bytes = P3B64Decode(b64, &blen);
        free(b64);
        if (!bytes) {
            if (err) _snprintf(err, (size_t)ecap, "案件照片资产内容无效：%s", ph->data);
            return NULL;
        }
        srgb = stbi_load_from_memory(bytes, blen, &sw, &sh, &nch, 3);
        free(bytes);
        if (!srgb) {
            if (err) _snprintf(err, (size_t)ecap, "照片解码失败（资产 %s）", ph->data);
            return NULL;
        }
        owned = srgb;
        if (nameOut && nameCap) P3Copy(nameOut, (size_t)nameCap, ph->name[0] ? ph->name : name);
    } else {
        int blen = 0, nch = 0;
        unsigned char* bytes = P3ReadPathUtf8(ph->data, &blen, 96 * 1024 * 1024);
        if (!bytes) {
            if (err) _snprintf(err, (size_t)ecap, "照片文件无法读取：%s", ph->data);
            return NULL;
        }
        srgb = stbi_load_from_memory(bytes, blen, &sw, &sh, &nch, 3);
        free(bytes);
        if (!srgb) {
            if (err) _snprintf(err, (size_t)ecap, "照片解码失败（%s）", ph->data);
            return NULL;
        }
        owned = srgb;
        if (nameOut && nameCap) P3Copy(nameOut, (size_t)nameCap, ph->name[0] ? ph->name : P3BaseName(ph->data));
    }
    out = P3Downsample(srgb, sw, sh, maxSide, ow, oh);
    free(owned);
    return out;
}
/* 内存中查找字节串（不依赖 memmem，Windows/鸿蒙通用） */
static char* P3FindBytes(const unsigned char* data, int len, const char* needle, int nlen) {
    int i, j;
    if (!data || !needle || nlen <= 0 || len < nlen) return NULL;
    for (i = 0; i + nlen <= len; i++) {
        for (j = 0; j < nlen; j++) if (data[i + j] != (unsigned char)needle[j]) break;
        if (j == nlen) return (char*)(data + i);
    }
    return NULL;
}

/* ================= 3DGS PLY 稳健包围盒 ================= */
typedef struct P3PlyData {
    int ok;
    int rawCount, inCount, coreCount;
    double mn[3], mx[3];
    int n;            /* 采样点数量（core 内，最多 400000） */
    float* xyz;       /* 3*n */
} P3PlyData;

static int P3CmpD(const void* a, const void* b) {
    double x = *(const double*)a, y = *(const double*)b;
    return (x < y) ? -1 : (x > y ? 1 : 0);
}
/* 对样本数组的拷贝排序后取分位数（0..1） */
static double P3PctOf(const double* v, int n, double q) {
    double* tmp;
    double r;
    if (n <= 0) return 0;
    tmp = (double*)malloc(sizeof(double) * (size_t)n);
    if (!tmp) return v[0];
    memcpy(tmp, v, sizeof(double) * (size_t)n);
    qsort(tmp, (size_t)n, sizeof(double), P3CmpD);
    if (q <= 0) r = tmp[0];
    else if (q >= 1) r = tmp[n - 1];
    else {
        double pos = q * (double)(n - 1);
        int i = (int)pos;
        double fr = pos - i;
        if (i >= n - 1) r = tmp[n - 1];
        else r = tmp[i] * (1.0 - fr) + tmp[i + 1] * fr;
    }
    free(tmp);
    return r;
}
static int P3TypeSize(const char* t, int* isF64, int* isF32) {
    if (isF64) *isF64 = 0;
    if (isF32) *isF32 = 0;
    if (!strcmp(t, "char") || !strcmp(t, "int8") || !strcmp(t, "uchar") || !strcmp(t, "uint8")) return 1;
    if (!strcmp(t, "short") || !strcmp(t, "int16") || !strcmp(t, "ushort") || !strcmp(t, "uint16")) return 2;
    if (!strcmp(t, "int") || !strcmp(t, "int32") || !strcmp(t, "uint") || !strcmp(t, "uint32")) return 4;
    if (!strcmp(t, "float") || !strcmp(t, "float32")) { if (isF32) *isF32 = 1; return 4; }
    if (!strcmp(t, "double") || !strcmp(t, "float64")) { if (isF64) *isF64 = 1; return 8; }
    return 4;
}
static double P3ReadScalar(const unsigned char* p, int sz, int isF32, int isF64, int bigEndian) {
    if (sz == 4 && isF32) {
        unsigned int u;
        float f;
        if (bigEndian) u = ((unsigned int)p[0] << 24) | ((unsigned int)p[1] << 16) | ((unsigned int)p[2] << 8) | p[3];
        else u = (unsigned int)p[0] | ((unsigned int)p[1] << 8) | ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
        memcpy(&f, &u, 4);
        return (double)f;
    }
    if (sz == 8 && isF64) {
        double d;
        if (bigEndian) {
            unsigned char b[8];
            int i;
            for (i = 0; i < 8; i++) b[i] = p[7 - i];
            memcpy(&d, b, 8);
        } else memcpy(&d, p, 8);
        return d;
    }
    return 0.0;
}
/* 解析 3DGS PLY（binary_little_endian 或 ascii），按桌面 stage5 同一过滤链得稳健包围盒 + 采样点 */
static int P3PlyLoadW(const wchar_t* path, P3PlyData* out) {
    unsigned char* data;
    int len = 0;
    char* hdrEnd = NULL;
    char* hdr = NULL;
    int fmtAscii = 0, isBig = 0;
    long long vcount = 0;
    int recSize = 0, xo = -1, yo = -1, zo = -1, xsz = 0, ysz = 0, zsz = 0, xf32 = 0, xf64 = 0, yf32 = 0, yf64 = 0, zf32 = 0, zf64 = 0;
    int curElemIsVertex = 0, sawVertex = 0;
    char* line;
    size_t dataOff;
    double* xs = NULL; double* ys = NULL; double* zs = NULL;
    double* fx = NULL; double* fy = NULL; double* fz = NULL;
    int nIn = 0, nCore = 0;
    double coreMn[3], coreMx[3], robMn[3], robMx[3];
    long long i;
    int k;
    memset(out, 0, sizeof(*out));
    data = P3ReadFileW(path, &len, 512 * 1024 * 1024);
    if (!data || len < 64) { free(data); return 0; }
    hdrEnd = P3FindBytes(data, len > 65536 ? 65536 : len, "end_header", 10);
    if (!hdrEnd) { free(data); return 0; }
    {
        const char* q = hdrEnd + 10;
        while (q < (const char*)data + len && (*q == '\r' || *q == '\n')) q++;
        dataOff = (size_t)(q - (const char*)data);
    }
    hdr = (char*)malloc((size_t)(hdrEnd - (const char*)data) + 16);
    if (!hdr) { free(data); return 0; }
    memcpy(hdr, data, (size_t)(hdrEnd - (const char*)data));
    hdr[hdrEnd - (const char*)data] = 0;
    line = strtok(hdr, "\r\n");
    while (line) {
        while (*line == ' ' || *line == '\t') line++;
        if (!strncmp(line, "format ", 7)) {
            if (strstr(line, "ascii")) fmtAscii = 1;
            else if (strstr(line, "big_endian")) isBig = 1;
        } else if (!strncmp(line, "element ", 8)) {
            if (!strncmp(line + 8, "vertex ", 7)) { vcount = atoll(line + 15); curElemIsVertex = 1; sawVertex = 1; }
            else curElemIsVertex = 0;
        } else if (!strncmp(line, "property ", 9) && curElemIsVertex) {
            char t[32] = "", nm[64] = "";
            if (sscanf(line + 9, "%31s %63s", t, nm) == 2) {
                int f64 = 0, f32 = 0, sz = P3TypeSize(t, &f64, &f32);
                if (!strcmp(nm, "x")) { xo = recSize; xsz = sz; xf32 = f32; xf64 = f64; }
                else if (!strcmp(nm, "y")) { yo = recSize; ysz = sz; yf32 = f32; yf64 = f64; }
                else if (!strcmp(nm, "z")) { zo = recSize; zsz = sz; zf32 = f32; zf64 = f64; }
                recSize += sz;
            }
        }
        line = strtok(NULL, "\r\n");
    }
    free(hdr);
    if (!sawVertex || vcount <= 0 || vcount > 4000000 || xo < 0 || yo < 0 || zo < 0 || recSize <= 0) { free(data); return 0; }
    xs = (double*)malloc(sizeof(double) * (size_t)(vcount < 400000 ? vcount : 400000));
    ys = (double*)malloc(sizeof(double) * (size_t)(vcount < 400000 ? vcount : 400000));
    zs = (double*)malloc(sizeof(double) * (size_t)(vcount < 400000 ? vcount : 400000));
    if (!xs || !ys || !zs) { free(xs); free(ys); free(zs); free(data); return 0; }
    if (fmtAscii) {
        const char* p = (const char*)data + dataOff;
        const char* end = (const char*)data + len;
        double vx = 0, vy = 0, vz = 0;
        while (p < end && nIn < 400000) {
            const char* nl = memchr(p, '\n', (size_t)(end - p));
            char lbuf[512];
            size_t ll = nl ? (size_t)(nl - p) : (size_t)(end - p);
            if (ll >= sizeof(lbuf)) ll = sizeof(lbuf) - 1;
            memcpy(lbuf, p, ll); lbuf[ll] = 0;
            if (sscanf(lbuf, "%lf %lf %lf", &vx, &vy, &vz) == 3) {
                out->rawCount++;
                if (vx == vx && vy == vy && vz == vz && fabs(vx) < 20 && fabs(vy) < 20 && fabs(vz) < 20) {
                    xs[nIn] = vx; ys[nIn] = vy; zs[nIn] = vz; nIn++;
                }
            }
            p = nl ? nl + 1 : end;
        }
    } else {
        const unsigned char* vp = data + dataOff;
        size_t need = (size_t)vcount * (size_t)recSize;
        if (dataOff + need > (size_t)len) { free(xs); free(ys); free(zs); free(data); return 0; }
        for (i = 0; i < vcount && nIn < 400000; i++) {
            const unsigned char* rec = vp + (size_t)i * (size_t)recSize;
            double vx = P3ReadScalar(rec + xo, xsz, xf32, xf64, isBig);
            double vy = P3ReadScalar(rec + yo, ysz, yf32, yf64, isBig);
            double vz = P3ReadScalar(rec + zo, zsz, zf32, zf64, isBig);
            out->rawCount++;
            if (vx == vx && vy == vy && vz == vz && fabs(vx) < 20 && fabs(vy) < 20 && fabs(vz) < 20) {
                xs[nIn] = vx; ys[nIn] = vy; zs[nIn] = vz; nIn++;
            }
        }
    }
    free(data);
    out->inCount = nIn;
    if (nIn < 10) { free(xs); free(ys); free(zs); return 0; }
    /* 0.2%..99.8% core 区间 */
    coreMn[0] = P3PctOf(xs, nIn, 0.002); coreMx[0] = P3PctOf(xs, nIn, 0.998);
    coreMn[1] = P3PctOf(ys, nIn, 0.002); coreMx[1] = P3PctOf(ys, nIn, 0.998);
    coreMn[2] = P3PctOf(zs, nIn, 0.002); coreMx[2] = P3PctOf(zs, nIn, 0.998);
    fx = (double*)malloc(sizeof(double) * (size_t)nIn);
    fy = (double*)malloc(sizeof(double) * (size_t)nIn);
    fz = (double*)malloc(sizeof(double) * (size_t)nIn);
    if (!fx || !fy || !fz) { free(xs); free(ys); free(zs); free(fx); free(fy); free(fz); return 0; }
    for (k = 0; k < nIn; k++) {
        if (xs[k] >= coreMn[0] && xs[k] <= coreMx[0] && ys[k] >= coreMn[1] && ys[k] <= coreMx[1] && zs[k] >= coreMn[2] && zs[k] <= coreMx[2]) {
            fx[nCore] = xs[k]; fy[nCore] = ys[k]; fz[nCore] = zs[k]; nCore++;
        }
    }
    free(xs); free(ys); free(zs);
    out->coreCount = nCore;
    if (nCore < 10) { free(fx); free(fy); free(fz); return 0; }
    /* 0.5%..99.5% 稳健包围盒 */
    robMn[0] = P3PctOf(fx, nCore, 0.005); robMx[0] = P3PctOf(fx, nCore, 0.995);
    robMn[1] = P3PctOf(fy, nCore, 0.005); robMx[1] = P3PctOf(fy, nCore, 0.995);
    robMn[2] = P3PctOf(fz, nCore, 0.005); robMx[2] = P3PctOf(fz, nCore, 0.995);
    for (k = 0; k < 3; k++) { out->mn[k] = robMn[k]; out->mx[k] = robMx[k]; }
    out->n = nCore < 400000 ? nCore : 400000;
    out->xyz = (float*)malloc(sizeof(float) * 3 * (size_t)out->n);
    if (out->xyz) {
        for (k = 0; k < out->n; k++) {
            out->xyz[k * 3] = (float)fx[k]; out->xyz[k * 3 + 1] = (float)fy[k]; out->xyz[k * 3 + 2] = (float)fz[k];
        }
    }
    free(fx); free(fy); free(fz);
    out->ok = 1;
    return 1;
}
static void P3PlyFree(P3PlyData* p) {
    if (!p) return;
    free(p->xyz); p->xyz = NULL; p->n = 0; p->ok = 0;
}

/* ================= SfM 规范化几何与对齐变换 ================= */
typedef struct P3Xform {
    double a[3], up[3], b[3];         /* 规范化正交基（SfM 世界坐标） */
    double A, B, C, D;                /* 水平变体矩阵：h1=A*u+B*w, h2=C*u+D*w（正交，M^-1=M^T） */
    double h1min, r1, h2min, r2, vmin, rv;
    double tx0, tx1, ty0, ty1, tz0, tz1;
    int variant;
    double corr;
    double sfm_dims[3];               /* u/v/w 范围（SfM 单位） */
    /* 直接 4x3 仿射模式：q_3dgs = dm * p_sfm + dt（来自 room_recon/final_room_model.json 的
     * alignment.final_affine，等价于 bbox_correction @ similarity 的最终对齐结果） */
    int direct;
    double dm[9];                     /* 3x3 线性部分 */
    double dim[9];                    /* 3x3 线性部分逆矩阵 */
    double dt[3];                     /* 平移 */
} P3Xform;

static void P3Fwd(const P3Xform* x, const double P[3], double out[3]) {
    double u, v, w, h1, h2, n1, n2, nv;
    if (x->direct) {
        int i;
        for (i = 0; i < 3; i++) out[i] = x->dm[i * 3] * P[0] + x->dm[i * 3 + 1] * P[1] + x->dm[i * 3 + 2] * P[2] + x->dt[i];
        return;
    }
    u = P[0] * x->a[0] + P[1] * x->a[1] + P[2] * x->a[2];
    v = P[0] * x->up[0] + P[1] * x->up[1] + P[2] * x->up[2];
    w = P[0] * x->b[0] + P[1] * x->b[1] + P[2] * x->b[2];
    h1 = x->A * u + x->B * w;
    h2 = x->C * u + x->D * w;
    n1 = (h1 - x->h1min) / x->r1;
    n2 = (h2 - x->h2min) / x->r2;
    nv = (v - x->vmin) / x->rv;
    out[0] = x->tx0 + n1 * (x->tx1 - x->tx0);
    out[1] = x->ty0 + nv * (x->ty1 - x->ty0);
    out[2] = x->tz0 + n2 * (x->tz1 - x->tz0);
}
static void P3Inv(const P3Xform* x, const double Q[3], double out[3]) {
    double n1, nv, n2, h1, h2, u, w;
    if (x->direct) {
        double dx0 = Q[0] - x->dt[0], dx1 = Q[1] - x->dt[1], dx2 = Q[2] - x->dt[2];
        out[0] = x->dim[0] * dx0 + x->dim[1] * dx1 + x->dim[2] * dx2;
        out[1] = x->dim[3] * dx0 + x->dim[4] * dx1 + x->dim[5] * dx2;
        out[2] = x->dim[6] * dx0 + x->dim[7] * dx1 + x->dim[8] * dx2;
        return;
    }
    n1 = (Q[0] - x->tx0) / (x->tx1 - x->tx0);
    nv = (Q[1] - x->ty0) / (x->ty1 - x->ty0);
    n2 = (Q[2] - x->tz0) / (x->tz1 - x->tz0);
    h1 = x->h1min + n1 * x->r1;
    h2 = x->h2min + n2 * x->r2;
    u = x->A * h1 + x->C * h2;
    w = x->B * h1 + x->D * h2;
    double v = x->vmin + nv * x->rv;
    int k;
    for (k = 0; k < 3; k++) out[k] = x->a[k] * u + x->up[k] * v + x->b[k] * w;
}
/* 复用桌面端已完成的对齐结果：data/room_recon/final_room_model.json 的 alignment.final_affine
 * （bbox_correction @ similarity：p_3dgs = A @ p_sfm_world + b）。仅在相机数量一致且一致性校验通过时采用。 */
static int P3TryAlignedAffine(const P3Poses* pp, P3Xform* xf, char* methodOut, int mcap) {
    wchar_t wp[1024];
    int len = 0, i;
    unsigned char* buf;
    cJSON* root, *al, *fa, *A, *b, *cc;
    double A9[9], b3[3], det, inv[9];
    int camsIn = 0, ptsIn = 0, nchk;
    if (!P3DataPathW("room_recon/final_room_model.json", wp, 1024) || !P3FileExistsW(wp)) return 0;
    buf = P3ReadFileW(wp, &len, 64 * 1024 * 1024);
    if (!buf) return 0;
    root = cJSON_ParseWithLength((const char*)buf, (size_t)len);
    free(buf);
    if (!root) return 0;
    cc = P3Item(root, "camera_count");
    if (cc && cJSON_IsNumber(cc) && (int)cJSON_GetNumberValue(cc) != pp->ncam) { cJSON_Delete(root); return 0; }
    al = P3Item(root, "alignment");
    fa = al ? P3Item(al, "final_affine") : NULL;
    A = fa ? P3Item(fa, "A") : NULL;
    b = fa ? P3Item(fa, "b") : NULL;
    if (!A || !cJSON_IsArray(A) || cJSON_GetArraySize(A) < 3 || !b || !cJSON_IsArray(b)) { cJSON_Delete(root); return 0; }
    for (i = 0; i < 3; i++) {
        cJSON* v;
        A9[i * 3] = P3Mat3At(A, i, 0);
        A9[i * 3 + 1] = P3Mat3At(A, i, 1);
        A9[i * 3 + 2] = P3Mat3At(A, i, 2);
        v = cJSON_GetArrayItem(b, i);
        b3[i] = (v && cJSON_IsNumber(v)) ? cJSON_GetNumberValue(v) : 0;
    }
    cJSON_Delete(root);
    det = A9[0] * (A9[4] * A9[8] - A9[5] * A9[7]) - A9[1] * (A9[3] * A9[8] - A9[5] * A9[6]) + A9[2] * (A9[3] * A9[7] - A9[4] * A9[6]);
    if (fabs(det) < 1e-9) return 0;
    inv[0] = (A9[4] * A9[8] - A9[5] * A9[7]) / det;
    inv[1] = (A9[2] * A9[7] - A9[1] * A9[8]) / det;
    inv[2] = (A9[1] * A9[5] - A9[2] * A9[4]) / det;
    inv[3] = (A9[5] * A9[6] - A9[3] * A9[8]) / det;
    inv[4] = (A9[0] * A9[8] - A9[2] * A9[6]) / det;
    inv[5] = (A9[2] * A9[3] - A9[0] * A9[5]) / det;
    inv[6] = (A9[3] * A9[7] - A9[4] * A9[6]) / det;
    inv[7] = (A9[1] * A9[6] - A9[0] * A9[7]) / det;
    inv[8] = (A9[0] * A9[4] - A9[1] * A9[3]) / det;
    /* 校验：SfM 点经仿射后应大部分落入 3DGS 目标框；相机中心应位于房间内 */
    nchk = pp->npts > 400 ? 400 : pp->npts;
    for (i = 0; i < nchk; i++) {
        const double* P = pp->pts + (size_t)i * 3;
        double qx = A9[0] * P[0] + A9[1] * P[1] + A9[2] * P[2] + b3[0];
        double qy = A9[3] * P[0] + A9[4] * P[1] + A9[5] * P[2] + b3[1];
        double qz = A9[6] * P[0] + A9[7] * P[1] + A9[8] * P[2] + b3[2];
        if (qx >= xf->tx0 - 0.05 && qx <= xf->tx1 + 0.05 && qy >= xf->ty0 - 0.05 && qy <= xf->ty1 + 0.05 && qz >= xf->tz0 - 0.05 && qz <= xf->tz1 + 0.05) ptsIn++;
    }
    for (i = 0; i < pp->ncam; i++) {
        const double* P = pp->cams[i].C;
        double qx = A9[0] * P[0] + A9[1] * P[1] + A9[2] * P[2] + b3[0];
        double qy = A9[3] * P[0] + A9[4] * P[1] + A9[5] * P[2] + b3[1];
        double qz = A9[6] * P[0] + A9[7] * P[1] + A9[8] * P[2] + b3[2];
        if (qx >= xf->tx0 - 0.3 && qx <= xf->tx1 + 0.3 && qy >= xf->ty0 - 0.3 && qy <= xf->ty1 + 0.3 && qz >= xf->tz0 - 0.3 && qz <= xf->tz1 + 0.3) camsIn++;
    }
    if (nchk < 50 || ptsIn < nchk * 6 / 10 || camsIn < pp->ncam - 2) return 0;
    xf->direct = 1;
    memcpy(xf->dm, A9, sizeof(A9));
    memcpy(xf->dim, inv, sizeof(inv));
    memcpy(xf->dt, b3, sizeof(b3));
    xf->variant = -1;
    xf->corr = (double)ptsIn / (double)nchk;
    if (methodOut && mcap) P3Copy(methodOut, (size_t)mcap, "final_affine from room_recon/final_room_model.json (bbox_correction @ similarity)");
    return 1;
}
static const char* P3PlaneId(int pid) {
    switch (pid) {
    case 0: return "floor";
    case 1: return "ceiling";
    case 2: return "wall_x0";
    case 3: return "wall_x1";
    case 4: return "wall_y0";
    default: return "wall_y1";
    }
}
static const char* P3PlaneLabel(int pid) {
    switch (pid) {
    case 0: return "地面";
    case 1: return "天花板";
    case 2: return "墙A";
    case 3: return "墙B";
    case 4: return "墙C";
    default: return "墙D";
    }
}
static const char* P3PlaneKind(int pid) {
    if (pid == 0) return "floor";
    if (pid == 1) return "ceiling";
    return "wall";
}
/* 与桌面 room_recon.final_room_model.v1 完全相同的角点顺序（TL, TR, BR, BL） */
static void P3PlaneCorners(int pid, const P3Xform* x, double c[4][3]) {
    double x0 = x->tx0, x1 = x->tx1, y0 = x->ty0, y1 = x->ty1, z0 = x->tz0, z1 = x->tz1;
    double v[4][3];
    switch (pid) {
    case 0:
        v[0][0] = x1; v[0][1] = y0; v[0][2] = z1;
        v[1][0] = x0; v[1][1] = y0; v[1][2] = z1;
        v[2][0] = x0; v[2][1] = y0; v[2][2] = z0;
        v[3][0] = x1; v[3][1] = y0; v[3][2] = z0;
        break;
    case 1:
        v[0][0] = x1; v[0][1] = y1; v[0][2] = z0;
        v[1][0] = x0; v[1][1] = y1; v[1][2] = z0;
        v[2][0] = x0; v[2][1] = y1; v[2][2] = z1;
        v[3][0] = x1; v[3][1] = y1; v[3][2] = z1;
        break;
    case 2:
        v[0][0] = x0; v[0][1] = y1; v[0][2] = z1;
        v[1][0] = x0; v[1][1] = y1; v[1][2] = z0;
        v[2][0] = x0; v[2][1] = y0; v[2][2] = z0;
        v[3][0] = x0; v[3][1] = y0; v[3][2] = z1;
        break;
    case 3:
        v[0][0] = x1; v[0][1] = y1; v[0][2] = z0;
        v[1][0] = x1; v[1][1] = y1; v[1][2] = z1;
        v[2][0] = x1; v[2][1] = y0; v[2][2] = z1;
        v[3][0] = x1; v[3][1] = y0; v[3][2] = z0;
        break;
    case 4:
        v[0][0] = x1; v[0][1] = y1; v[0][2] = z1;
        v[1][0] = x0; v[1][1] = y1; v[1][2] = z1;
        v[2][0] = x0; v[2][1] = y0; v[2][2] = z1;
        v[3][0] = x1; v[3][1] = y0; v[3][2] = z1;
        break;
    default:
        v[0][0] = x0; v[0][1] = y1; v[0][2] = z0;
        v[1][0] = x1; v[1][1] = y1; v[1][2] = z0;
        v[2][0] = x1; v[2][1] = y0; v[2][2] = z0;
        v[3][0] = x0; v[3][1] = y0; v[3][2] = z0;
        break;
    }
    memcpy(c, v, sizeof(v));
}

/* 3x3 网格平滑（俯视占据相关性用） */
static void P3SmoothGrid(double* g, int n) {
    double tmp[P3_GRID * P3_GRID];
    int x, y;
    for (y = 0; y < n; y++) {
        for (x = 0; x < n; x++) {
            double s = 0;
            int c = 0, dy, dx;
            for (dy = -1; dy <= 1; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= n) continue;
                for (dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    if (xx < 0 || xx >= n) continue;
                    s += g[yy * n + xx];
                    c++;
                }
            }
            tmp[y * n + x] = c ? s / c : 0;
        }
    }
    memcpy(g, tmp, sizeof(double) * (size_t)(n * n));
}
static double P3Pearson(const double* a, const double* b, int n) {
    double sa = 0, sb = 0, sab = 0, sa2 = 0, sb2 = 0, ma, mb, num, den;
    int i;
    for (i = 0; i < n; i++) { sa += a[i]; sb += b[i]; }
    ma = sa / n; mb = sb / n;
    for (i = 0; i < n; i++) {
        double x = a[i] - ma, y = b[i] - mb;
        sab += x * y; sa2 += x * x; sb2 += y * y;
    }
    num = sab;
    den = sqrt(sa2 * sb2);
    if (den < 1e-12) return 0;
    return num / den;
}

/* ================= 多视图照片贴图烘焙 ================= */
/* 对 3DGS 空间中的一个平面（角点 c3[4][3]，TL/TR/BR/BL）逐像素反投影到照片并采样最佳可见相机 */
static unsigned char* P3BakePlane(const P3Poses* pp, const P3Xform* x, int pid, int tw, int th, int* coveredOut) {
    double c3[4][3], cs[4][3];
    double e1[3], e3[3], nrm[3], center3[3], centerS[3], tmpv[3];
    double nl;
    int i, k, tx, ty;
    unsigned char* out;
    int covered = 0;
    if (coveredOut) *coveredOut = 0;
    P3PlaneCorners(pid, x, c3);
    for (i = 0; i < 4; i++) P3Inv(x, c3[i], cs[i]);
    for (k = 0; k < 3; k++) {
        e1[k] = cs[1][k] - cs[0][k];
        e3[k] = cs[3][k] - cs[0][k];
    }
    nrm[0] = e1[1] * e3[2] - e1[2] * e3[1];
    nrm[1] = e1[2] * e3[0] - e1[0] * e3[2];
    nrm[2] = e1[0] * e3[1] - e1[1] * e3[0];
    nl = sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
    if (nl < 1e-12) nl = 1;
    nrm[0] /= nl; nrm[1] /= nl; nrm[2] /= nl;
    center3[0] = 0.5 * (x->tx0 + x->tx1); center3[1] = 0.5 * (x->ty0 + x->ty1); center3[2] = 0.5 * (x->tz0 + x->tz1);
    P3Inv(x, center3, centerS);
    for (k = 0; k < 3; k++) tmpv[k] = centerS[k] - cs[0][k];
    if (nrm[0] * tmpv[0] + nrm[1] * tmpv[1] + nrm[2] * tmpv[2] < 0) { nrm[0] = -nrm[0]; nrm[1] = -nrm[1]; nrm[2] = -nrm[2]; }
    out = (unsigned char*)malloc((size_t)tw * (size_t)th * 3);
    if (!out) return NULL;
    for (ty = 0; ty < th; ty++) {
        double v = ((double)ty + 0.5) / th;
        for (tx = 0; tx < tw; tx++) {
            double u = ((double)tx + 0.5) / tw;
            double P3d[3], P[3];
            double bestScore = -1.0;
            int bestCam = -1;
            double bpx = 0, bpy = 0;
            unsigned char* dst = out + ((size_t)ty * tw + tx) * 3;
            for (k = 0; k < 3; k++) P3d[k] = c3[0][k] + (c3[1][k] - c3[0][k]) * u + (c3[3][k] - c3[0][k]) * v;
            P3Inv(x, P3d, P);
            for (i = 0; i < pp->ncam; i++) {
                const P3Cam* c = &pp->cams[i];
                double Xc[3], z, sx, sy, vx, vy, vz, dist, f, score;
                if (!c->used || !c->rgb) continue;
                Xc[0] = c->R[0] * P[0] + c->R[1] * P[1] + c->R[2] * P[2] + c->t[0];
                Xc[1] = c->R[3] * P[0] + c->R[4] * P[1] + c->R[5] * P[2] + c->t[1];
                Xc[2] = c->R[6] * P[0] + c->R[7] * P[1] + c->R[8] * P[2] + c->t[2];
                z = Xc[2];
                if (z <= 0.05) continue;
                sx = c->fx * Xc[0] / z + c->cx;
                sy = c->fy * Xc[1] / z + c->cy;
                if (sx < 1.0 || sy < 1.0 || sx > (double)c->w - 2.0 || sy > (double)c->h - 2.0) continue;
                vx = c->C[0] - P[0]; vy = c->C[1] - P[1]; vz = c->C[2] - P[2];
                dist = sqrt(vx * vx + vy * vy + vz * vz);
                if (dist < 1e-6) continue;
                vx /= dist; vy /= dist; vz /= dist;
                f = nrm[0] * vx + nrm[1] * vy + nrm[2] * vz;
                if (f < 0.10) continue;
                score = f / (0.35 + dist);
                if (score > bestScore) { bestScore = score; bestCam = i; bpx = sx; bpy = sy; }
            }
            if (bestCam < 0) {
                dst[0] = 30; dst[1] = 32; dst[2] = 38;
                continue;
            }
            {
                const P3Cam* c = &pp->cams[bestCam];
                int ix, iy;
                double fx, fy;
                const unsigned char* p00;
                const unsigned char* p10;
                const unsigned char* p01;
                const unsigned char* p11;
                ix = (int)bpx; iy = (int)bpy;
                if (ix < 0) ix = 0;
                if (iy < 0) iy = 0;
                if (ix > c->w - 2) ix = c->w - 2;
                if (iy > c->h - 2) iy = c->h - 2;
                fx = bpx - ix; fy = bpy - iy;
                p00 = c->rgb + ((size_t)iy * c->w + ix) * 3;
                p10 = p00 + 3;
                p01 = p00 + (size_t)c->w * 3;
                p11 = p01 + 3;
                for (k = 0; k < 3; k++) {
                    double val = p00[k] * (1 - fx) * (1 - fy) + p10[k] * fx * (1 - fy) + p01[k] * (1 - fx) * fy + p11[k] * fx * fy;
                    if (val < 0) val = 0;
                    if (val > 255) val = 255;
                    dst[k] = (unsigned char)(val + 0.5);
                }
                covered++;
            }
        }
    }
    if (coveredOut) *coveredOut = covered;
    return out;
}
/* 生成单个平面的 photoRoom 平面对象（字段与桌面 final_room_model.v1 一致） */
static cJSON* P3PlaneJson(const P3Xform* x, int pid, const char* job_id, int tw, int th, int cov) {
    double c3[4][3];
    double dx = x->tx1 - x->tx0, dy = x->ty1 - x->ty0, dz = x->tz1 - x->tz0;
    double wm, hm;
    cJSON* o = cJSON_CreateObject();
    cJSON* qc, *qcan;
    char tsrc[200];
    int i;
    P3PlaneCorners(pid, x, c3);
    if (pid == 2 || pid == 3) { wm = dz; hm = dy; }
    else if (pid == 4 || pid == 5) { wm = dx; hm = dy; }
    else { wm = dx; hm = dz; }
    cJSON_AddStringToObject(o, "id", P3PlaneId(pid));
    cJSON_AddStringToObject(o, "label", P3PlaneLabel(pid));
    _snprintf(tsrc, sizeof(tsrc), "asset:photo3d_%s_%s", job_id, P3PlaneId(pid));
    tsrc[sizeof(tsrc) - 1] = 0;
    cJSON_AddStringToObject(o, "tex", tsrc);
    qc = cJSON_CreateArray();
    qcan = cJSON_CreateArray();
    for (i = 0; i < 4; i++) {
        cJSON* a = cJSON_CreateArray();
        cJSON* b = cJSON_CreateArray();
        cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[i][0]));
        cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[i][1]));
        cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[i][2]));
        cJSON_AddItemToArray(qc, a);
        /* 规范化 0..1：X_c=(X-xmin)/dx；Y_c=(zmax-Z)/dz；Z_c=(Y-ymin)/dy（与桌面一致） */
        cJSON_AddItemToArray(b, cJSON_CreateNumber((c3[i][0] - x->tx0) / dx));
        cJSON_AddItemToArray(b, cJSON_CreateNumber((x->tz1 - c3[i][2]) / dz));
        cJSON_AddItemToArray(b, cJSON_CreateNumber((c3[i][1] - x->ty0) / dy));
        cJSON_AddItemToArray(qcan, b);
    }
    cJSON_AddItemToObject(o, "quad_corners_3dgs", qc);
    cJSON_AddItemToObject(o, "quad_corners_canonical", qcan);
    {
        cJSON* sz = cJSON_CreateArray();
        cJSON_AddItemToArray(sz, cJSON_CreateNumber(wm));
        cJSON_AddItemToArray(sz, cJSON_CreateNumber(hm));
        cJSON_AddItemToArray(sz, cJSON_CreateNumber(0));
        cJSON_AddItemToObject(o, "size_m", sz);
    }
    cJSON_AddNumberToObject(o, "width_m", wm);
    cJSON_AddNumberToObject(o, "height_m", hm);
    {
        cJSON* tr = cJSON_CreateArray();
        cJSON_AddItemToArray(tr, cJSON_CreateNumber(tw));
        cJSON_AddItemToArray(tr, cJSON_CreateNumber(th));
        cJSON_AddItemToObject(o, "texture_resolution", tr);
    }
    cJSON_AddStringToObject(o, "source_kind", P3PlaneKind(pid));
    cJSON_AddNumberToObject(o, "coverage", (double)cov / ((double)tw * (double)th));
    return o;
}
/* ================= 挂载到实景世界 ================= */
static int P3ApplyResult(const char* job_id, const char* case_id, const char* title, const char* world_id_in, int create_world,
                         cJSON* pr, char* out_world_id, int wcap, char* created_world_id, int ccap, char* msg, int mcap) {
    char wid[160] = "", created[160] = "", at[40];
    char* scene_json = NULL;
    char* sj = NULL;
    cJSON* scene = NULL;
    int found = 0, ok = 0, ch = 0;
    int isNative = 0;
    if (job_id && job_id[0]) {
        const char* jp[1];
        char* jm;
        jp[0] = job_id;
        jm = DbScalar("SELECT COALESCE(mode,'') FROM photo3d_jobs WHERE id=? LIMIT 1", jp, 1);
        if (jm && !strcmp(jm, "native")) isNative = 1;
        free(jm);
    }
    if (msg && mcap) msg[0] = 0;
    if (out_world_id && wcap) out_world_id[0] = 0;
    if (created_world_id && ccap) created_world_id[0] = 0;
    if (!pr) { if (msg) _snprintf(msg, (size_t)mcap, "缺少 photoRoom 数据"); return 0; }
    if (world_id_in && world_id_in[0]) {
        const char* ps[1];
        ps[0] = world_id_in;
        scene_json = DbScalar("SELECT COALESCE(scene_json,'') FROM scene_worlds WHERE id=? LIMIT 1", ps, 1);
        if (!scene_json || !scene_json[0]) {
            free(scene_json);
            if (msg) _snprintf(msg, (size_t)mcap, "指定的实景世界不存在：%s", world_id_in);
            return 0;
        }
        found = 1;
        P3Copy(wid, sizeof(wid), world_id_in);
    }
    /* 未指定 world_id 时不改动任何已有世界（避免误覆盖用户世界），一律新建独立世界 */
    if (found && scene_json && scene_json[0]) scene = cJSON_Parse(scene_json);
    free(scene_json);
    scene_json = NULL;
    if (!scene) {
        if (!create_world) {
            if (msg) _snprintf(msg, (size_t)mcap, "案件还没有实景世界，且未允许新建世界");
            return 0;
        }
        /* 以案件最近一个世界为模板（保留 3DGS / 媒体 / 结构），没有则构造最小世界 */
        if (case_id && case_id[0]) {
            const char* ps[1];
            char* base;
            ps[0] = case_id;
            base = DbScalar("SELECT COALESCE(scene_json,'') FROM scene_worlds WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", ps, 1);
            if (base && base[0]) scene = cJSON_Parse(base);
            free(base);
        }
        {
            char nid[96];
            NewId("world", nid, sizeof(nid));
            P3Copy(wid, sizeof(wid), nid);
            P3Copy(created, sizeof(created), nid);
            if (!scene) {
                cJSON* env, *bnd, *arr, *so;
                scene = cJSON_CreateObject();
                cJSON_AddNumberToObject(scene, "version", 1);
                cJSON_AddStringToObject(scene, "case_id", case_id ? case_id : "");
                env = cJSON_CreateObject();
                cJSON_AddStringToObject(env, "time_of_day", "day");
                cJSON_AddStringToObject(env, "weather", "clear");
                cJSON_AddNumberToObject(env, "wind", 0.2);
                cJSON_AddNumberToObject(env, "fog", 0.06);
                cJSON_AddNumberToObject(env, "exposure", 1.05);
                cJSON_AddItemToObject(scene, "environment", env);
                bnd = cJSON_CreateObject();
                cJSON_AddNumberToObject(bnd, "x", 1);
                cJSON_AddNumberToObject(bnd, "y", 1);
                cJSON_AddNumberToObject(bnd, "z", 1);
                cJSON_AddItemToObject(scene, "bounds", bnd);
                cJSON_AddBoolToObject(scene, "indoor", 1);
                arr = cJSON_CreateArray();
                if (case_id && case_id[0]) {
                    const char* ps[1];
                    char* mid;
                    ps[0] = case_id;
                    mid = DbScalar("SELECT id FROM scene_models WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", ps, 1);
                    if (mid && mid[0]) {
                        so = cJSON_CreateObject();
                        cJSON_AddStringToObject(so, "id", "splat_main");
                        cJSON_AddStringToObject(so, "model_id", mid);
                        cJSON_AddNumberToObject(so, "opacity", 0.95);
                        cJSON_AddItemToArray(arr, so);
                    }
                    free(mid);
                }
                cJSON_AddItemToObject(scene, "splats", arr);
                cJSON_AddItemToObject(scene, "media", cJSON_CreateArray());
                cJSON_AddItemToObject(scene, "structures", cJSON_CreateArray());
                cJSON_AddItemToObject(scene, "actors", cJSON_CreateArray());
                cJSON_AddItemToObject(scene, "events", cJSON_CreateArray());
                cJSON_AddItemToObject(scene, "anchors", cJSON_CreateArray());
            } else {
                cJSON_AddBoolToObject(scene, "indoor", 1);
            }
            /* 模板世界可能带旧的 roomModel（单图集网格），新世界以本次 photoRoom 为准，避免渲染器优先画旧网格 */
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "roomModel");
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "id");
            cJSON_AddStringToObject(scene, "id", wid);
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "case_id");
            cJSON_AddStringToObject(scene, "case_id", case_id ? case_id : "");
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "title");
            cJSON_AddStringToObject(scene, "title", (title && title[0]) ? title : "照片真实重建现场");
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "source");
            {
                cJSON* so = cJSON_CreateObject();
                cJSON_AddStringToObject(so, "mode", "realroom");
                cJSON_AddBoolToObject(so, "photo3d", 1);
                cJSON_AddItemToObject(scene, "source", so);
            }
            cJSON_DeleteItemFromObjectCaseSensitive(scene, "summary");
            cJSON_AddStringToObject(scene, "summary", "多角度照片真实重建的房间（photo3d）：相机位姿来自 SfM，六面房间几何按 3DGS 扫描对齐，贴图由真实照片逐像素多视采样烘焙。");
        }
    }
    cJSON_AddBoolToObject(scene, "indoor", 1);
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "photo3d");
    {
        cJSON* p3 = cJSON_CreateObject();
        cJSON_AddStringToObject(p3, "job_id", job_id);
        cJSON_AddStringToObject(p3, "engine", "xizhao-photo3d");
        cJSON_AddItemToObject(scene, "photo3d", p3);
    }
    cJSON_DeleteItemFromObjectCaseSensitive(scene, "photoRoom");
    cJSON_AddItemToObject(scene, "photoRoom", cJSON_Duplicate(pr, 1));
    NowStr(at, sizeof(at));
    sj = cJSON_PrintUnformatted(scene);
    cJSON_Delete(scene);
    if (!sj) {
        if (msg) _snprintf(msg, (size_t)mcap, "场景序列化失败（内存不足）");
        return 0;
    }
    if (found) {
        const char* ps[3];
        ps[0] = sj; ps[1] = at; ps[2] = wid;
        DbLock();
        ok = P3RunLocked("UPDATE scene_worlds SET scene_json=?, updated_at=? WHERE id=?", ps, 3, &ch);
        DbUnlock();
    } else {
        char ttl[220];
        const char* ps[7];
        P3Copy(ttl, sizeof(ttl), (title && title[0]) ? title : "照片真实重建现场");
        ps[0] = wid; ps[1] = case_id ? case_id : ""; ps[2] = ttl; ps[3] = sj;
        ps[4] = "photo3d"; ps[5] = at; ps[6] = at;
        DbLock();
        ok = P3RunLocked("INSERT INTO scene_worlds(id,case_id,title,scene_json,source,created_at,updated_at) VALUES(?,?,?,?,?,?,?)", ps, 7, &ch);
        DbUnlock();
    }
    free(sj);
    if (!ok || ch < 1) {
        if (msg) _snprintf(msg, (size_t)mcap, "写入实景世界失败");
        return 0;
    }
    if (out_world_id && wcap) P3Copy(out_world_id, (size_t)wcap, wid);
    if (created_world_id && ccap) P3Copy(created_world_id, (size_t)ccap, created);
    if (msg && mcap) _snprintf(msg, (size_t)mcap, "%s", created[0] ? "已新建世界并挂载实拍房间图层" : "已挂载实拍房间图层到实景世界");
    return 1;
}

/* ================= 局域网协同：提交桌面端计算并拉回结果 ================= */
static char* P3PeerCall(const char* peer, const char* token, const char* act, const char* argsJson, int maxBytes, int* httpStatus, char* err, int ecap) {
    char url[512], hdr[512], herr[256];
    char* body;
    size_t bl;
    char* out;
    int cap = (maxBytes > 0) ? maxBytes : (32 * 1024 * 1024);
    int st;
    if (err && ecap > 0) err[0] = 0;
    if (!peer || !peer[0]) { if (err) _snprintf(err, (size_t)ecap, "缺少协同桌面地址"); return NULL; }
    _snprintf(url, sizeof(url), "%s/data/action", peer);
    url[sizeof(url) - 1] = 0;
    bl = strlen(act) + (argsJson ? strlen(argsJson) : 2) + 64;
    body = (char*)malloc(bl);
    if (!body) { if (err) _snprintf(err, (size_t)ecap, "内存不足"); return NULL; }
    _snprintf(body, bl, "{\"name\":\"%s\",\"args\":%s}", act, (argsJson && argsJson[0]) ? argsJson : "{}");
    hdr[0] = 0;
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
static void P3RunRemote(P3Job* j, double t0) {
    char err[512] = "", token[256] = "";
    char rjid[96] = "";
    char wid[160] = "", created[160] = "", amsg[256] = "";
    cJSON* rargs = NULL;
    cJSON* arr = NULL;
    char* argsJs = NULL;
    char* resp = NULL;
    cJSON* result = NULL;
    cJSON* pr = NULL;
    int st = 0, applied = 0;
    int i;
    P3JobUpdate(j->job_id, "running", "remote_submit", 0.05, "正在把照片与重建参数提交到协同桌面端…");
    AiGetSetting("sync_token", token, sizeof(token));
    if (!j->peer[0]) { _snprintf(err, sizeof(err), "缺少协同桌面地址（desktop_url / photo3d_peer）"); goto fail; }
    arr = cJSON_CreateArray();
    if (!arr) { _snprintf(err, sizeof(err), "内存不足"); goto fail; }
    for (i = 0; i < j->nphotos; i++) {
        P3PhotoIn* ph = &j->photos[i];
        int w = 0, h = 0;
        char nm[200] = "", perr[200] = "";
        unsigned char* rgb = P3DecodePhoto(ph, j->max_side, &w, &h, nm, sizeof(nm), perr, sizeof(perr));
        char* b64;
        cJSON* o;
        if (!rgb) continue;
        b64 = P3B64Encode(rgb, w * h * 3);
        free(rgb);
        if (!b64) continue;
        o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "name", nm[0] ? nm : (ph->name[0] ? ph->name : "photo.jpg"));
        cJSON_AddNumberToObject(o, "w", w);
        cJSON_AddNumberToObject(o, "h", h);
        cJSON_AddStringToObject(o, "rgb_b64", b64);
        free(b64);
        cJSON_AddItemToArray(arr, o);
    }
    if (cJSON_GetArraySize(arr) == 0) { _snprintf(err, sizeof(err), "没有可提交的照片（协同模式需要可解码的照片）"); goto fail; }
    rargs = cJSON_CreateObject();
    cJSON_AddStringToObject(rargs, "case_id", j->case_id);
    cJSON_AddStringToObject(rargs, "mode", "local");
    cJSON_AddBoolToObject(rargs, "apply", 0);
    cJSON_AddBoolToObject(rargs, "create_world", 0);
    cJSON_AddNumberToObject(rargs, "tex_w", j->tex_w);
    cJSON_AddNumberToObject(rargs, "tex_h", j->tex_h);
    cJSON_AddNumberToObject(rargs, "max_side", j->max_side);
    if (j->model_id[0]) cJSON_AddStringToObject(rargs, "model_id", j->model_id);
    if (j->poses_inline && j->poses_inline[0]) {
        const char* ps = j->poses_inline;
        while (*ps && (unsigned char)*ps <= 32) ps++;
        if (*ps == '{') {
            cJSON* pj = cJSON_Parse(ps);
            if (pj) cJSON_AddItemToObject(rargs, "poses", pj);
        }
    }
    cJSON_AddItemToObject(rargs, "photos", arr);
    arr = NULL;
    argsJs = cJSON_PrintUnformatted(rargs);
    cJSON_Delete(rargs);
    rargs = NULL;
    if (!argsJs) { _snprintf(err, sizeof(err), "任务参数序列化失败"); goto fail; }
    resp = P3PeerCall(j->peer, token, "scene.photo3d.reconstruct", argsJs, 32 * 1024 * 1024, &st, err, sizeof(err));
    free(argsJs);
    argsJs = NULL;
    if (!resp) goto fail;
    {
        cJSON* rj = cJSON_Parse(resp);
        free(resp);
        resp = NULL;
        if (!rj || !P3JBool(rj, "ok", 0)) {
            const char* m = rj ? P3JStr(rj, "message") : "";
            _snprintf(err, sizeof(err), "桌面端拒绝任务：%s", m[0] ? m : "未知原因");
            if (rj) cJSON_Delete(rj);
            goto fail;
        }
        P3Copy(rjid, sizeof(rjid), P3JStr3(rj, "job_id", "id", NULL));
        cJSON_Delete(rj);
        if (!rjid[0]) { _snprintf(err, sizeof(err), "桌面端未返回任务编号"); goto fail; }
    }
    {
        double t1 = P3NowMs();
        for (;;) {
            char aj[256];
            char* rr;
            cJSON* rj;
            _snprintf(aj, sizeof(aj), "{\"job_id\":\"%s\"}", rjid);
            rr = P3PeerCall(j->peer, token, "scene.photo3d.job_status", aj, 4 * 1024 * 1024, &st, err, sizeof(err));
            if (!rr) goto fail;
            rj = cJSON_Parse(rr);
            free(rr);
            if (!rj) { _snprintf(err, sizeof(err), "桌面端返回内容无法解析"); goto fail; }
            {
                const char* stt = P3JStr(rj, "status");
                const char* stg = P3JStr(rj, "stage");
                const char* m = P3JStr(rj, "message");
                double prog = P3JNum(rj, "progress", 0.2);
                char msg2[256];
                if (!strcmp(stt, "done")) { cJSON_Delete(rj); break; }
                if (!strcmp(stt, "failed")) {
                    _snprintf(err, sizeof(err), "桌面端重建失败：%s", m[0] ? m : "未知原因");
                    cJSON_Delete(rj);
                    goto fail;
                }
                _snprintf(msg2, sizeof(msg2), "协同桌面端：%s（%s）", m[0] ? m : "处理中", stg[0] ? stg : "running");
                msg2[sizeof(msg2) - 1] = 0;
                if (prog > 0.8) prog = 0.8;
                P3JobUpdate(j->job_id, "running", "remote_run", 0.10 + prog * 0.7, msg2);
            }
            cJSON_Delete(rj);
            if (P3NowMs() - t1 > 10.0 * 60.0 * 1000.0) { _snprintf(err, sizeof(err), "等待桌面端重建超时（10 分钟）"); goto fail; }
            Sleep(800);
        }
    }
    P3JobUpdate(j->job_id, "running", "remote_fetch", 0.85, "正在拉取桌面端重建结果与贴图资产…");
    {
        char aj[256];
        cJSON* ex, *rres, *rassets;
        _snprintf(aj, sizeof(aj), "{\"job_id\":\"%s\"}", rjid);
        resp = P3PeerCall(j->peer, token, "scene.photo3d.export", aj, 32 * 1024 * 1024, &st, err, sizeof(err));
        if (!resp) goto fail;
        ex = cJSON_Parse(resp);
        free(resp);
        resp = NULL;
        if (!ex || !P3JBool(ex, "ok", 0)) {
            _snprintf(err, sizeof(err), "拉取桌面端结果失败");
            if (ex) cJSON_Delete(ex);
            goto fail;
        }
        rres = P3Item(ex, "result");
        rassets = P3Item(ex, "assets");
        if (!rres || !cJSON_IsObject(rres)) { cJSON_Delete(ex); _snprintf(err, sizeof(err), "桌面端结果为空"); goto fail; }
        result = cJSON_Duplicate(rres, 1);
        pr = result ? P3Item(result, "photoRoom") : NULL;
        if (rassets && cJSON_IsArray(rassets)) {
            int n = cJSON_GetArraySize(rassets);
            char rpref[160], lpref[160];
            _snprintf(rpref, sizeof(rpref), "photo3d_%s_", rjid);
            _snprintf(lpref, sizeof(lpref), "photo3d_%s_", j->job_id);
            for (i = 0; i < n; i++) {
                cJSON* ao = cJSON_GetArrayItem(rassets, i);
                const char* aid = P3JStr(ao, "id");
                const char* b64 = P3JStr(ao, "b64");
                const char* mime = P3JStr(ao, "mime");
                const char* nm = P3JStr(ao, "name");
                char nid[200];
                if (!aid[0] || !b64[0]) continue;
                if (!strncmp(aid, rpref, strlen(rpref))) _snprintf(nid, sizeof(nid), "%s%s", lpref, aid + strlen(rpref));
                else _snprintf(nid, sizeof(nid), "photo3d_%s_%s", j->job_id, P3BaseName(aid));
                nid[sizeof(nid) - 1] = 0;
                P3SaveAssetForced(nid, j->case_id, mime[0] ? mime : "image/png", nm[0] ? nm : "tex.png", b64);
            }
        }
        cJSON_Delete(ex);
        if (pr && cJSON_IsObject(pr)) {
            cJSON* planes = P3Item(pr, "planes");
            int n = (planes && cJSON_IsArray(planes)) ? cJSON_GetArraySize(planes) : 0;
            char rsrc[200], lsrc[200];
            _snprintf(rsrc, sizeof(rsrc), "asset:photo3d_%s_", rjid);
            _snprintf(lsrc, sizeof(lsrc), "asset:photo3d_%s_", j->job_id);
            for (i = 0; i < n; i++) {
                cJSON* pl = cJSON_GetArrayItem(planes, i);
                cJSON* tj = pl ? P3Item(pl, "tex") : NULL;
                if (tj && cJSON_IsString(tj) && tj->valuestring && !strncmp(tj->valuestring, rsrc, strlen(rsrc))) {
                    char nts[240];
                    cJSON* nn;
                    _snprintf(nts, sizeof(nts), "%s%s", lsrc, tj->valuestring + strlen(rsrc));
                    nts[sizeof(nts) - 1] = 0;
                    nn = cJSON_CreateString(nts);
                    if (nn) cJSON_ReplaceItemInObjectCaseSensitive(pl, "tex", nn);
                }
            }
        }
        if (result) {
            cJSON_DeleteItemFromObjectCaseSensitive(result, "job_id");
            cJSON_AddStringToObject(result, "job_id", j->job_id);
            cJSON_DeleteItemFromObjectCaseSensitive(result, "case_id");
            cJSON_AddStringToObject(result, "case_id", j->case_id);
            cJSON_DeleteItemFromObjectCaseSensitive(result, "mode");
            cJSON_AddStringToObject(result, "mode", "remote");
            cJSON_DeleteItemFromObjectCaseSensitive(result, "remote");
            {
                cJSON* rm = cJSON_CreateObject();
                cJSON_AddStringToObject(rm, "peer", j->peer);
                cJSON_AddStringToObject(rm, "remote_job_id", rjid);
                cJSON_AddItemToObject(result, "remote", rm);
            }
            {
                cJSON* st0 = P3Item(result, "stats");
                if (st0 && cJSON_IsObject(st0)) {
                    cJSON_DeleteItemFromObjectCaseSensitive(st0, "elapsed_ms_total");
                    cJSON_AddNumberToObject(st0, "elapsed_ms_total", (int)(P3NowMs() - t0));
                }
            }
        }
    }
    if (!result || !pr) { _snprintf(err, sizeof(err), "桌面端结果缺少 photoRoom"); goto fail; }
    if (j->apply) {
        if (P3ApplyResult(j->job_id, j->case_id, j->title, j->world_id, j->create_world, pr, wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
            applied = 1;
            cJSON_DeleteItemFromObjectCaseSensitive(result, "applied_world_id");
            cJSON_AddStringToObject(result, "applied_world_id", wid);
            cJSON_AddBoolToObject(result, "applied", 1);
            if (created[0]) {
                cJSON_DeleteItemFromObjectCaseSensitive(result, "created_world_id");
                cJSON_AddStringToObject(result, "created_world_id", created);
            }
        } else {
            cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_error");
            cJSON_AddStringToObject(result, "apply_error", amsg);
        }
    }
    {
        char* rjs = cJSON_PrintUnformatted(result);
        char mm[320];
        _snprintf(mm, sizeof(mm), "协同重建完成：桌面端 %s 计算，结果与贴图已拉回本机%s", j->peer, applied ? "并挂载实景世界" : "");
        mm[sizeof(mm) - 1] = 0;
        P3JobUpdateResult(j->job_id, "done", "done", 1.0, mm, rjs);
        free(rjs);
    }
    cJSON_Delete(result);
    return;
fail:
    if (rargs) cJSON_Delete(rargs);
    if (arr) cJSON_Delete(arr);
    if (argsJs) free(argsJs);
    if (resp) free(resp);
    if (result) cJSON_Delete(result);
    P3JobUpdate(j->job_id, "failed", "error", 1.0, err[0] ? err : "协同重建失败");
}
/* ================= 本地真实重建 worker ================= */
static cJSON* P3RoomJson(const P3Xform* x, const P3PlyData* ply, int hasPly) {
    double dx = x->tx1 - x->tx0, dy = x->ty1 - x->ty0, dz = x->tz1 - x->tz0;
    cJSON* o = cJSON_CreateObject();
    cJSON* a;
    a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateNumber(dx));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(dy));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(dz));
    cJSON_AddItemToObject(o, "dimensions_3dgs_m", a);
    {
        cJSON* d = cJSON_CreateObject();
        cJSON_AddNumberToObject(d, "width_x", dx);
        cJSON_AddNumberToObject(d, "height_y", dy);
        cJSON_AddNumberToObject(d, "depth_z", dz);
        cJSON_AddItemToObject(o, "dimensions_m", d);
    }
    a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateNumber(0.5 * (x->tx0 + x->tx1)));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(0.5 * (x->ty0 + x->ty1)));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(0.5 * (x->tz0 + x->tz1)));
    cJSON_AddItemToObject(o, "center_3dgs_m", a);
    a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->tx0));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->ty0));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->tz0));
    cJSON_AddItemToObject(o, "bbox_3dgs_min", a);
    a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->tx1));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->ty1));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->tz1));
    cJSON_AddItemToObject(o, "bbox_3dgs_max", a);
    cJSON_AddNumberToObject(o, "volume_m3", dx * dy * dz);
    cJSON_AddNumberToObject(o, "floor_area_m2", dx * dz);
    a = cJSON_CreateArray();
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->sfm_dims[0]));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->sfm_dims[1]));
    cJSON_AddItemToArray(a, cJSON_CreateNumber(x->sfm_dims[2]));
    cJSON_AddItemToObject(o, "dimensions_sfm_units", a);
    cJSON_AddBoolToObject(o, "has_3dgs_alignment", hasPly);
    if (hasPly && ply) {
        cJSON_AddNumberToObject(o, "ply_raw_vertices", ply->rawCount);
        cJSON_AddNumberToObject(o, "ply_inliers_abs20", ply->inCount);
        cJSON_AddNumberToObject(o, "ply_core_points", ply->coreCount);
    }
    return o;
}

static void P3RunLocal(P3Job* j, double t0) {
    char err[512] = "";
    P3Poses pp;
    cJSON* proot = NULL;
    cJSON* result = NULL;
    double* U = NULL;
    double* V = NULL;
    double* W = NULL;
    P3PlyData ply;
    P3Xform xf;
    int matched = 0, pid, tw, th, hasPly = 0;
    long long totTexels = 0, totCovered = 0;
    int totalBytes = 0;
    char alignMethod[220] = "top-view occupancy correlation (8 horizontal rotations/mirror) vs 3DGS robust bbox";
    memset(&pp, 0, sizeof(pp));
    memset(&ply, 0, sizeof(ply));
    memset(&xf, 0, sizeof(xf));
    tw = j->tex_w;
    th = j->tex_h;
    P3EnsureTables();
    P3JobUpdate(j->job_id, "running", "poses", 0.05, "正在读取相机位姿与内参（SfM）…");
    proot = P3LoadPosesRoot(j->poses_inline, err, sizeof(err));
    if (!proot || !P3FillPoses(proot, &pp)) {
        if (proot) { cJSON_Delete(proot); proot = NULL; }
        if (!err[0]) _snprintf(err, sizeof(err), "无法读取或解析相机位姿（需要 room_recon/sfm_result.json）");
        goto fail;
    }
    cJSON_Delete(proot);
    proot = NULL;

    P3JobUpdate(j->job_id, "running", "photos", 0.12, "正在解码真实照片并按文件名配准相机…");
    {
        int i;
        for (i = 0; i < j->nphotos && matched < pp.ncam; i++) {
            P3PhotoIn* ph = &j->photos[i];
            int w = 0, h = 0, ci, c;
            char nm[200] = "", perr[256] = "", stem[120];
            unsigned char* rgb = P3DecodePhoto(ph, j->max_side, &w, &h, nm, sizeof(nm), perr, sizeof(perr));
            if (!rgb) continue;
            P3Stem(nm[0] ? nm : (ph->name[0] ? ph->name : P3BaseName(ph->data ? ph->data : "")), stem, sizeof(stem));
            ci = -1;
            for (c = 0; c < pp.ncam; c++) {
                char cs[120];
                P3Stem(pp.cams[c].file, cs, sizeof(cs));
                if (!strcmp(cs, stem)) { ci = c; break; }
            }
            if (ci < 0 || pp.cams[ci].used) { free(rgb); continue; }
            {
                P3Cam* cam = &pp.cams[ci];
                cam->used = 1;
                cam->w = w;
                cam->h = h;
                cam->rgb = rgb;
                cam->fx = pp.fx * (double)w / pp.sfmW;
                cam->fy = pp.fy * (double)h / pp.sfmH;
                cam->cx = pp.cx * (double)w / pp.sfmW;
                cam->cy = pp.cy * (double)h / pp.sfmH;
                matched++;
            }
        }
    }
    if (matched < 3) {
        _snprintf(err, sizeof(err), "可匹配相机位姿的照片不足（%d 张，至少 3 张）。请使用与 sfm_result.json 相机文件名一致的照片，或改用协同模式", matched);
        goto fail;
    }

    P3JobUpdate(j->job_id, "running", "geometry", 0.22, "正在计算重力对齐与房间几何…");
    {
        double up[3] = { 0, 0, 0 };
        int c, k, v, n = pp.npts, bestVar = 0;
        double u0, u1, v0, v1, w0, w1;
        double tx0, tx1, ty0, ty1, tz0, tz1;
        static const double VAR[8][4] = {
            { 1, 0, 0, 1 }, { 0, 1, -1, 0 }, { -1, 0, 0, -1 }, { 0, -1, 1, 0 },
            { 1, 0, 0, -1 }, { 0, 1, 1, 0 }, { -1, 0, 0, 1 }, { 0, -1, -1, 0 }
        };
        for (c = 0; c < pp.ncam; c++) {
            if (!pp.cams[c].used) continue;
            up[0] += pp.cams[c].up[0]; up[1] += pp.cams[c].up[1]; up[2] += pp.cams[c].up[2];
        }
        {
            double l = sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
            if (l < 1e-9) { up[0] = 0; up[1] = 1; up[2] = 0; l = 1; }
            up[0] /= l; up[1] /= l; up[2] /= l;
        }
        {
            double e[3] = { 0, 0, 1 };
            double a[3], b[3], l, dp = up[0] * e[0] + up[1] * e[1] + up[2] * e[2];
            if (fabs(dp) > 0.9) { e[0] = 1; e[1] = 0; e[2] = 0; }
            a[0] = up[1] * e[2] - up[2] * e[1];
            a[1] = up[2] * e[0] - up[0] * e[2];
            a[2] = up[0] * e[1] - up[1] * e[0];
            l = sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
            if (l < 1e-9) l = 1;
            a[0] /= l; a[1] /= l; a[2] /= l;
            b[0] = a[1] * up[2] - a[2] * up[1];
            b[1] = a[2] * up[0] - a[0] * up[2];
            b[2] = a[0] * up[1] - a[1] * up[0];
            l = sqrt(b[0] * b[0] + b[1] * b[1] + b[2] * b[2]);
            if (l < 1e-9) l = 1;
            b[0] /= l; b[1] /= l; b[2] /= l;
            memcpy(xf.a, a, sizeof(a));
            memcpy(xf.up, up, sizeof(up));
            memcpy(xf.b, b, sizeof(b));
        }
        if (n < 20) {
            _snprintf(err, sizeof(err), "SfM 稀疏点过少（%d），无法构建房间几何", n);
            goto fail;
        }
        U = (double*)malloc(sizeof(double) * (size_t)n);
        V = (double*)malloc(sizeof(double) * (size_t)n);
        W = (double*)malloc(sizeof(double) * (size_t)n);
        if (!U || !V || !W) { _snprintf(err, sizeof(err), "内存不足"); goto fail; }
        for (k = 0; k < n; k++) {
            const double* P = pp.pts + (size_t)k * 3;
            U[k] = P[0] * xf.a[0] + P[1] * xf.a[1] + P[2] * xf.a[2];
            V[k] = P[0] * xf.up[0] + P[1] * xf.up[1] + P[2] * xf.up[2];
            W[k] = P[0] * xf.b[0] + P[1] * xf.b[1] + P[2] * xf.b[2];
        }
        u0 = P3PctOf(U, n, 0.01); u1 = P3PctOf(U, n, 0.99);
        v0 = P3PctOf(V, n, 0.01); v1 = P3PctOf(V, n, 0.99);
        w0 = P3PctOf(W, n, 0.01); w1 = P3PctOf(W, n, 0.99);
        xf.vmin = v0;
        xf.rv = v1 - v0;
        xf.sfm_dims[0] = u1 - u0;
        xf.sfm_dims[1] = v1 - v0;
        xf.sfm_dims[2] = w1 - w0;
        if (xf.rv < 1e-6 || xf.sfm_dims[0] < 1e-6 || xf.sfm_dims[2] < 1e-6) {
            _snprintf(err, sizeof(err), "房间几何范围退化（SfM 点分布异常）");
            goto fail;
        }
        /* 3DGS 包围盒（案件最新模型或指定 model_id） */
        {
            wchar_t plyPath[1024];
            plyPath[0] = 0;
            if (j->model_id[0]) {
                const char* ps[1];
                char* mp;
                ps[0] = j->model_id;
                mp = DbScalar("SELECT COALESCE(model_path,'') FROM scene_models WHERE id=? LIMIT 1", ps, 1);
                if (mp && mp[0]) {
                    wchar_t* wp = (wchar_t*)U82W_Alloc(mp);
                    if (wp && P3FileExistsW(wp)) _snwprintf(plyPath, 1024, L"%s", wp);
                    free(wp);
                }
                free(mp);
                if (!plyPath[0]) {
                    char rel[460];
                    wchar_t cand[1024];
                    _snprintf(rel, sizeof(rel), "models/%s/%s.ply", j->case_id, j->model_id);
                    rel[sizeof(rel) - 1] = 0;
                    if (P3DataPathW(rel, cand, 1024) && P3FileExistsW(cand)) _snwprintf(plyPath, 1024, L"%s", cand);
                }
            }
            if (plyPath[0]) hasPly = P3PlyLoadW(plyPath, &ply);
        }
        if (hasPly) {
            tx0 = ply.mn[0]; tx1 = ply.mx[0];
            ty0 = ply.mn[1]; ty1 = ply.mx[1];
            tz0 = ply.mn[2]; tz1 = ply.mx[2];
        } else {
            double s = 2.53 / xf.rv;
            double Wm = xf.sfm_dims[0] * s, Dm = xf.sfm_dims[2] * s;
            tx0 = -Wm * 0.5; tx1 = Wm * 0.5;
            ty0 = 0.0; ty1 = 2.53;
            tz0 = -Dm * 0.5; tz1 = Dm * 0.5;
        }
        xf.tx0 = tx0; xf.tx1 = tx1; xf.ty0 = ty0; xf.ty1 = ty1; xf.tz0 = tz0; xf.tz1 = tz1;
        if (tx1 - tx0 < 1e-3 || ty1 - ty0 < 1e-3 || tz1 - tz0 < 1e-3) {
            _snprintf(err, sizeof(err), "3DGS 目标包围盒退化，无法对齐");
            goto fail;
        }
        /* 优先复用桌面端已产出的最终仿射对齐（room_recon/final_room_model.json 的 final_affine，
         * 即 bbox_correction @ similarity）；该校验不通过时退回 8 种朝向占据相关性自对齐 */
        if (P3TryAlignedAffine(&pp, &xf, alignMethod, sizeof(alignMethod))) {
            /* 已采用 final_affine：直接使用其 SfM 世界 → 3DGS 坐标映射 */
        } else if (hasPly && ply.n > 10 && ply.xyz) {
            double G3[P3_GRID * P3_GRID];
            double best = -2.0, bestH1min = 0, bestR1 = 1, bestH2min = 0, bestR2 = 1;
            int i;
            memset(G3, 0, sizeof(G3));
            for (i = 0; i < ply.n; i++) {
                double gx = ((double)ply.xyz[i * 3] - tx0) / (tx1 - tx0);
                double gz = ((double)ply.xyz[i * 3 + 2] - tz0) / (tz1 - tz0);
                int ix, iz;
                if (gx < 0 || gx >= 1.0 || gz < 0 || gz >= 1.0) continue;
                ix = (int)(gx * P3_GRID); iz = (int)(gz * P3_GRID);
                if (ix >= P3_GRID) ix = P3_GRID - 1;
                if (iz >= P3_GRID) iz = P3_GRID - 1;
                G3[iz * P3_GRID + ix] += 1.0;
            }
            P3SmoothGrid(G3, P3_GRID);
            for (v = 0; v < 8; v++) {
                double A = VAR[v][0], B = VAR[v][1], Cc = VAR[v][2], D = VAR[v][3];
                double h1min = 1e300, h1max = -1e300, h2min = 1e300, h2max = -1e300, r1, r2, corr;
                double Gs[P3_GRID * P3_GRID];
                if (fabs(A * D - B * Cc) < 0.5) continue;
                for (k = 0; k < n; k++) {
                    double h1 = A * U[k] + B * W[k];
                    double h2 = Cc * U[k] + D * W[k];
                    if (h1 < h1min) h1min = h1;
                    if (h1 > h1max) h1max = h1;
                    if (h2 < h2min) h2min = h2;
                    if (h2 > h2max) h2max = h2;
                }
                r1 = h1max - h1min; r2 = h2max - h2min;
                if (r1 < 1e-9 || r2 < 1e-9) continue;
                memset(Gs, 0, sizeof(Gs));
                for (k = 0; k < n; k++) {
                    double n1 = ((A * U[k] + B * W[k]) - h1min) / r1;
                    double n2 = ((Cc * U[k] + D * W[k]) - h2min) / r2;
                    int ix = (int)(n1 * P3_GRID), iz = (int)(n2 * P3_GRID);
                    if (ix < 0) ix = 0;
                    if (ix >= P3_GRID) ix = P3_GRID - 1;
                    if (iz < 0) iz = 0;
                    if (iz >= P3_GRID) iz = P3_GRID - 1;
                    Gs[iz * P3_GRID + ix] += 1.0;
                }
                P3SmoothGrid(Gs, P3_GRID);
                corr = P3Pearson(G3, Gs, P3_GRID * P3_GRID);
                if (corr > best) {
                    best = corr;
                    bestVar = v;
                    bestH1min = h1min;
                    bestR1 = r1;
                    bestH2min = h2min;
                    bestR2 = r2;
                }
            }
            xf.variant = bestVar;
            xf.A = VAR[bestVar][0]; xf.B = VAR[bestVar][1]; xf.C = VAR[bestVar][2]; xf.D = VAR[bestVar][3];
            xf.h1min = bestH1min; xf.r1 = bestR1; xf.h2min = bestH2min; xf.r2 = bestR2;
            xf.corr = best;
        } else {
            xf.variant = 0;
            xf.A = 1; xf.B = 0; xf.C = 0; xf.D = 1;
            xf.h1min = u0; xf.r1 = u1 - u0;
            xf.h2min = w0; xf.r2 = w1 - w0;
            xf.corr = 0;
        }
    }

    P3JobUpdate(j->job_id, "running", "bake", 0.40, "正在烘焙真实照片贴图…");
    result = cJSON_CreateObject();
    {
        cJSON* pr = cJSON_CreateObject();
        cJSON* planes = cJSON_CreateArray();
        if (!result || !pr || !planes) {
            if (result) cJSON_Delete(result);
            result = NULL;
            _snprintf(err, sizeof(err), "内存不足");
            goto fail;
        }
        cJSON_AddItemToObject(result, "photoRoom", pr);
        cJSON_AddStringToObject(pr, "schema", "photo3d.room_model.v1");
        cJSON_AddStringToObject(pr, "compat", "room_recon.final_room_model.v1");
        cJSON_AddBoolToObject(pr, "enabled", 1);
        cJSON_AddStringToObject(pr, "source", "photo3d");
        cJSON_AddStringToObject(pr, "job_id", j->job_id);
        cJSON_AddItemToObject(pr, "planes", planes);
        for (pid = 0; pid < 6; pid++) {
            int cov = 0;
            unsigned char* rgb;
            int pngLen = 0;
            unsigned char* png;
            char* b64;
            char aid[160], pname[64], smsg[160];
            _snprintf(smsg, sizeof(smsg), "正在烘焙真实照片贴图（%d/6 %s）…", pid + 1, P3PlaneLabel(pid));
            smsg[sizeof(smsg) - 1] = 0;
            P3JobUpdate(j->job_id, "running", "bake", 0.40 + 0.50 * (double)pid / 6.0, smsg);
            rgb = P3BakePlane(&pp, &xf, pid, tw, th, &cov);
            if (!rgb) { _snprintf(err, sizeof(err), "贴图烘焙内存不足"); goto fail; }
            png = P3PngEncode(rgb, tw, th, &pngLen);
            free(rgb);
            if (!png) { _snprintf(err, sizeof(err), "PNG 编码失败（内存不足）"); goto fail; }
            b64 = P3B64Encode(png, pngLen);
            free(png);
            _snprintf(aid, sizeof(aid), "photo3d_%s_%s", j->job_id, P3PlaneId(pid));
            aid[sizeof(aid) - 1] = 0;
            _snprintf(pname, sizeof(pname), "%s.png", P3PlaneId(pid));
            pname[sizeof(pname) - 1] = 0;
            if (b64) { P3SaveAssetForced(aid, j->case_id, "image/png", pname, b64); free(b64); }
            cJSON_AddItemToArray(planes, P3PlaneJson(&xf, pid, j->job_id, tw, th, cov));
            totCovered += cov;
            totTexels += (long long)tw * th;
            totalBytes += pngLen;
        }
    }
    P3JobUpdate(j->job_id, "running", "save", 0.93, "正在写入重建结果…");
    {
        char at[40];
        double elapsed = P3NowMs() - t0;
        cJSON* eng, *stats, *al, *room, *cams;
        int c;
        NowStr(at, sizeof(at));
        cJSON_AddBoolToObject(result, "ok", 1);
        cJSON_AddStringToObject(result, "job_id", j->job_id);
        cJSON_AddStringToObject(result, "model_id", j->job_id);
        cJSON_AddStringToObject(result, "case_id", j->case_id);
        cJSON_AddStringToObject(result, "title", j->title);
        cJSON_AddStringToObject(result, "mode", "local");
        cJSON_AddStringToObject(result, "status", "done");
        cJSON_AddStringToObject(result, "created_at", at);
        eng = cJSON_CreateObject();
        cJSON_AddStringToObject(eng, "name", "xizhao-photo3d");
        cJSON_AddStringToObject(eng, "version", "1.0");
        cJSON_AddStringToObject(eng, "method", "sfm-poses+gravity-box+3dgs-occupancy-align+multiview-photo-texture-bake");
        cJSON_AddBoolToObject(eng, "local", 1);
        cJSON_AddItemToObject(result, "engine", eng);
        stats = cJSON_CreateObject();
        cJSON_AddNumberToObject(stats, "photos_input", j->nphotos);
        cJSON_AddNumberToObject(stats, "photos_matched", matched);
        cJSON_AddNumberToObject(stats, "tex_width", tw);
        cJSON_AddNumberToObject(stats, "tex_height", th);
        cJSON_AddNumberToObject(stats, "texels_total", (double)totTexels);
        cJSON_AddNumberToObject(stats, "texels_covered", (double)totCovered);
        cJSON_AddNumberToObject(stats, "coverage", totTexels > 0 ? (double)totCovered / (double)totTexels : 0);
        cJSON_AddNumberToObject(stats, "tex_png_bytes", totalBytes);
        cJSON_AddNumberToObject(stats, "elapsed_ms", (int)(elapsed + 0.5));
        cJSON_AddItemToObject(result, "stats", stats);
        al = cJSON_CreateObject();
        cJSON_AddStringToObject(al, "method", alignMethod);
        cJSON_AddBoolToObject(al, "direct_affine", xf.direct ? 1 : 0);
        cJSON_AddNumberToObject(al, "variant", xf.variant);
        cJSON_AddNumberToObject(al, "corr", xf.corr);
        cJSON_AddBoolToObject(al, "has_3dgs", hasPly);
        cJSON_AddStringToObject(al, "model_id", j->model_id);
        if (xf.direct) {
            cJSON* af = cJSON_CreateObject();
            cJSON* am = cJSON_CreateArray();
            cJSON* ab = cJSON_CreateArray();
            int ra, rc;
            for (ra = 0; ra < 3; ra++) {
                cJSON* row = cJSON_CreateArray();
                for (rc = 0; rc < 3; rc++) cJSON_AddItemToArray(row, cJSON_CreateNumber(xf.dm[ra * 3 + rc]));
                cJSON_AddItemToArray(am, row);
                cJSON_AddItemToArray(ab, cJSON_CreateNumber(xf.dt[ra]));
            }
            cJSON_AddItemToObject(af, "A", am);
            cJSON_AddItemToObject(af, "b", ab);
            cJSON_AddItemToObject(al, "final_affine", af);
        }
        {
            cJSON* mm = cJSON_CreateObject();
            cJSON_AddNumberToObject(mm, "A", xf.A); cJSON_AddNumberToObject(mm, "B", xf.B);
            cJSON_AddNumberToObject(mm, "C", xf.C); cJSON_AddNumberToObject(mm, "D", xf.D);
            cJSON_AddNumberToObject(mm, "h1min", xf.h1min); cJSON_AddNumberToObject(mm, "r1", xf.r1);
            cJSON_AddNumberToObject(mm, "h2min", xf.h2min); cJSON_AddNumberToObject(mm, "r2", xf.r2);
            cJSON_AddNumberToObject(mm, "vmin", xf.vmin); cJSON_AddNumberToObject(mm, "rv", xf.rv);
            cJSON_AddItemToObject(al, "mapping", mm);
        }
        cJSON_AddItemToObject(result, "alignment", al);
        room = P3RoomJson(&xf, &ply, hasPly);
        cJSON_AddItemToObject(result, "room", room);
        {
            cJSON* pr = P3Item(result, "photoRoom");
            cJSON* pr2 = P3Item(pr, "alignment");
            (void)pr2;
            cJSON_AddItemToObject(pr, "room", P3RoomJson(&xf, &ply, hasPly));
            cJSON_AddItemToObject(pr, "alignment", cJSON_Duplicate(al, 1));
        }
        cams = cJSON_CreateArray();
        for (c = 0; c < pp.ncam && c < 48; c++) {
            if (!pp.cams[c].used) continue;
            {
                double c3[3];
                cJSON* co = cJSON_CreateObject();
                cJSON* a;
                P3Fwd(&xf, pp.cams[c].C, c3);
                cJSON_AddNumberToObject(co, "id", c);
                cJSON_AddStringToObject(co, "file", pp.cams[c].file);
                a = cJSON_CreateArray();
                cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[0]));
                cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[1]));
                cJSON_AddItemToArray(a, cJSON_CreateNumber(c3[2]));
                cJSON_AddItemToObject(co, "center_3dgs", a);
                cJSON_AddNumberToObject(co, "photo_w", pp.cams[c].w);
                cJSON_AddNumberToObject(co, "photo_h", pp.cams[c].h);
                cJSON_AddItemToArray(cams, co);
            }
        }
        cJSON_AddItemToObject(result, "cameras", cams);
    }
    {
        char* rjs = cJSON_PrintUnformatted(result);
        char mm[320];
        _snprintf(mm, sizeof(mm), "本地照片重建完成：%d 张照片配准，6 面真实照片贴图（覆盖率 %.0f%%），耗时 %.1fs",
                  matched, totTexels > 0 ? 100.0 * (double)totCovered / (double)totTexels : 0, (P3NowMs() - t0) / 1000.0);
        mm[sizeof(mm) - 1] = 0;
        P3JobUpdateResult(j->job_id, "done", "done", 1.0, mm, rjs);
        free(rjs);
    }
    if (j->apply) {
        char wid[160] = "", created[160] = "", amsg[256] = "";
        cJSON* pr = P3Item(result, "photoRoom");
        if (pr && P3ApplyResult(j->job_id, j->case_id, j->title, j->world_id, j->create_world, pr, wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
            cJSON_DeleteItemFromObjectCaseSensitive(result, "applied_world_id");
            cJSON_AddStringToObject(result, "applied_world_id", wid);
            cJSON_AddBoolToObject(result, "applied", 1);
            if (created[0]) {
                cJSON_DeleteItemFromObjectCaseSensitive(result, "created_world_id");
                cJSON_AddStringToObject(result, "created_world_id", created);
            }
            cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_message");
            cJSON_AddStringToObject(result, "apply_message", amsg);
        } else {
            cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_error");
            cJSON_AddStringToObject(result, "apply_error", amsg[0] ? amsg : "挂载实景世界失败");
        }
        {
            char* rjs = cJSON_PrintUnformatted(result);
            P3JobUpdateResult(j->job_id, "done", "done", 1.0, "本地照片重建完成并已挂载实景世界", rjs);
            free(rjs);
        }
    }
    cJSON_Delete(result);
    result = NULL;
    if (U) free(U);
    if (V) free(V);
    if (W) free(W);
    P3PlyFree(&ply);
    P3PosesFree(&pp);
    return;

fail:
    if (proot) cJSON_Delete(proot);
    if (result) cJSON_Delete(result);
    if (U) free(U);
    if (V) free(V);
    if (W) free(W);
    P3PlyFree(&ply);
    P3PosesFree(&pp);
    P3JobUpdate(j->job_id, "failed", "error", 1.0, err[0] ? err : "照片重建失败");
}
/* ================= 通用真实 3DGS 训练（桌面 Python 管线）与远程协同训练 ================= */
static void P3BuildDefaultTitle(P3Job* j) {
    const char* t = j->title;
    if (t && t[0]) return;
    {
        const char* ps[1];
        char* ct = NULL;
        ps[0] = j->case_id;
        ct = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=? LIMIT 1", ps, 1);
        if (ct && ct[0]) _snprintf(j->title, sizeof(j->title), "%s · 照片3DGS真实重建", ct);
        else P3Copy(j->title, sizeof(j->title), "照片3DGS真实重建");
        j->title[sizeof(j->title) - 1] = 0;
        free(ct);
    }
}

#ifdef XIZHAO_OHOS
static void P3RunTrainLocal(P3Job* j, double t0) {
    (void)t0;
    P3JobUpdate(j->job_id, "failed", "error", 1.0, "鸿蒙端无本地 Python 训练环境，请使用桌面端训练节点或远程协同（mode=remote, method=photo3dgs）");
}
#else
static void P3WCat(wchar_t* dst, int cap, const wchar_t* add) {
    size_t a = wcslen(dst), b = wcslen(add);
    if (a + b + 1 >= (size_t)cap) return;
    wcscpy_s(dst + a, (size_t)(cap - a), add);
}
static void P3WArg(wchar_t* dst, int cap, const wchar_t* arg) {
    wchar_t q[2200];
    _snwprintf(q, 2200, L" \"%s\"", arg ? arg : L"");
    q[2199] = 0;
    P3WCat(dst, cap, q);
}
static void P3WArgU8(wchar_t* dst, int cap, const char* arg_u8) {
    wchar_t* wp;
    if (!arg_u8 || !arg_u8[0]) return;
    wp = (wchar_t*)U82W_Alloc(arg_u8);
    if (!wp) return;
    P3WArg(dst, cap, wp);
    free(wp);
}
static void P3WArgNum(wchar_t* dst, int cap, const wchar_t* key, int val) {
    wchar_t t[64];
    _snwprintf(t, 64, L" %s %d", key, val);
    t[63] = 0;
    P3WCat(dst, cap, t);
}

static void P3RunTrainLocal(P3Job* j, double t0) {
    wchar_t scriptW[1024], pyW[1024], colmapW[1024], jobW[2048], outW[2048], manifestW[2048];
    wchar_t progW[2048], resW[2048], logW[2048], cancelW[2048];
    char jobU8[2200] = "", outU8[2200] = "", logU8[2200] = "", manifestU8[2200] = "";
    char progU8[2300] = "", resU8[2300] = "";
    char err[700] = "", err2[700] = "";
    wchar_t wcmd[16384];
    int have_manifest = 0, nwritten = 0;
    HANDLE hLog = INVALID_HANDLE_VALUE, hNul = INVALID_HANDLE_VALUE;
    PROCESS_INFORMATION pi;
    int spawned = 0;
    cJSON* result = NULL;
    int cancelled = 0, timedout = 0;
    DWORD exitCode = 0;
    double lastProg = -1.0;
    char lastStage[64] = "", lastMessage[400] = "";
    memset(&pi, 0, sizeof(pi));
    if (!j) return;
    P3EnsureTables();
    P3JobUpdate(j->job_id, "running", "prepare", 0.02, "正在准备照片输入与训练工具链…");
    if (!P3JobDirW(j->job_id, jobW, 2048)) { _snprintf(err, sizeof(err), "数据目录不可用"); goto fail; }
    _snwprintf(outW, 2048, L"%s\\out", jobW); outW[2047] = 0;
    _snwprintf(progW, 2048, L"%s\\progress.json", jobW); progW[2047] = 0;
    _snwprintf(resW, 2048, L"%s\\result.json", outW); resW[2047] = 0;
    _snwprintf(logW, 2048, L"%s\\pipeline.log", jobW); logW[2047] = 0;
    _snwprintf(cancelW, 2048, L"%s\\cancel.flag", jobW); cancelW[2047] = 0;
    _snwprintf(manifestW, 2048, L"%s\\inputs.json", jobW); manifestW[2047] = 0;
    P3MkdirsW(jobW);
    P3MkdirsW(outW);
    {
        char* t = W2U8_Alloc(jobW); if (t) { P3Copy(jobU8, sizeof(jobU8), t); free(t); }
        t = W2U8_Alloc(outW); if (t) { P3Copy(outU8, sizeof(outU8), t); free(t); }
        t = W2U8_Alloc(logW); if (t) { P3Copy(logU8, sizeof(logU8), t); free(t); }
        t = W2U8_Alloc(progW); if (t) { P3Copy(progU8, sizeof(progU8), t); free(t); }
        t = W2U8_Alloc(resW); if (t) { P3Copy(resU8, sizeof(resU8), t); free(t); }
    }
    if (j->manifest_in[0]) {
        wchar_t* mw = (wchar_t*)U82W_Alloc(j->manifest_in);
        if (mw && P3ExistsFileW(mw)) { wcsncpy(manifestW, mw, 2047); manifestW[2047] = 0; have_manifest = 1; }
        if (mw) free(mw);
    }
    if (!have_manifest && j->nphotos > 0) {
        if (P3MaterializePhotos(j, manifestU8, sizeof(manifestU8), &nwritten)) have_manifest = 1;
        else if (!j->photos_dir[0] && !j->reuse_images_dir[0]) {
            _snprintf(err, sizeof(err), "无法准备训练照片（照片解码/写入失败，请检查输入数据）");
            goto fail;
        }
    }
    if (!have_manifest && !j->photos_dir[0] && !j->reuse_images_dir[0]) {
        _snprintf(err, sizeof(err), "缺少照片输入：请提供 photos（原图 dataURL/资产/路径）、manifest 清单或 photos_dir 照片目录");
        goto fail;
    }
    if (!P3FindScriptW(j, scriptW, 1024, err, sizeof(err))) goto fail;
    if (!P3FindPythonW(j, pyW, 1024, err, sizeof(err))) goto fail;
    if (!P3FindColmapW(j, colmapW, 1024, err2, sizeof(err2))) {
        colmapW[0] = 0;
        if (!j->reuse_sparse_dir[0]) { P3Copy(err, sizeof(err), err2); goto fail; }
    }
    P3JobUpdate(j->job_id, "running", "starting", 0.04, "正在启动通用重建管线（COLMAP SfM + gsplat 3DGS）…");
    wcscpy_s(wcmd, 16384, L"");
    P3WArg(wcmd, 16384, pyW);
    P3WArg(wcmd, 16384, scriptW);
    P3WCat(wcmd, 16384, L" --case-id"); P3WArgU8(wcmd, 16384, j->case_id);
    P3WCat(wcmd, 16384, L" --output-dir"); P3WArg(wcmd, 16384, outW);
    P3WCat(wcmd, 16384, L" --quality"); P3WArgU8(wcmd, 16384, j->quality[0] ? j->quality : "standard");
    if (have_manifest) { P3WCat(wcmd, 16384, L" --photos-json"); P3WArg(wcmd, 16384, manifestW); }
    if (j->photos_dir[0]) { P3WCat(wcmd, 16384, L" --photos-dir"); P3WArgU8(wcmd, 16384, j->photos_dir); }
    if (j->use_video_frames) P3WCat(wcmd, 16384, L" --use-video-frames");
    if (j->frames_per_video > 0) P3WArgNum(wcmd, 16384, L"--frames-per-video", j->frames_per_video);
    if (j->use_max_side) P3WArgNum(wcmd, 16384, L"--max-side", j->use_max_side);
    if (j->steps > 0) P3WArgNum(wcmd, 16384, L"--steps", j->steps);
    if (j->width > 0) P3WArgNum(wcmd, 16384, L"--width", j->width);
    if (j->height > 0) P3WArgNum(wcmd, 16384, L"--height", j->height);
    if (j->cap_max > 0) P3WArgNum(wcmd, 16384, L"--cap-max", j->cap_max);
    if (j->max_images > 0) P3WArgNum(wcmd, 16384, L"--max-images", j->max_images);
    if (colmapW[0]) { P3WCat(wcmd, 16384, L" --colmap-exe"); P3WArg(wcmd, 16384, colmapW); }
    if (j->target_model_id[0]) { P3WCat(wcmd, 16384, L" --target-model-id"); P3WArgU8(wcmd, 16384, j->target_model_id); }
    if (j->target_ply[0]) { P3WCat(wcmd, 16384, L" --target-ply"); P3WArgU8(wcmd, 16384, j->target_ply); }
    P3WCat(wcmd, 16384, L" --progress-file"); P3WArg(wcmd, 16384, progW);
    P3WCat(wcmd, 16384, L" --result-file"); P3WArg(wcmd, 16384, resW);
    P3WCat(wcmd, 16384, L" --cancel-file"); P3WArg(wcmd, 16384, cancelW);
    if (j->timeout_s > 0) {
        wchar_t tb[64];
        _snwprintf(tb, 64, L"%.0f", j->timeout_s); tb[63] = 0;
        P3WCat(wcmd, 16384, L" --timeout-s"); P3WArg(wcmd, 16384, tb);
    }
    if (j->resume) P3WCat(wcmd, 16384, L" --resume");
    if (j->no_icp) P3WCat(wcmd, 16384, L" --no-icp");
    if (j->reuse_sparse_dir[0]) { P3WCat(wcmd, 16384, L" --reuse-sparse-dir"); P3WArgU8(wcmd, 16384, j->reuse_sparse_dir); }
    if (j->reuse_train_dir[0]) { P3WCat(wcmd, 16384, L" --reuse-train-dir"); P3WArgU8(wcmd, 16384, j->reuse_train_dir); }
    if (j->reuse_images_dir[0]) { P3WCat(wcmd, 16384, L" --reuse-images-dir"); P3WArgU8(wcmd, 16384, j->reuse_images_dir); }
    if (j->drop_low_quality) P3WCat(wcmd, 16384, L" --drop-low-quality");
    if (j->min_sharpness > 0 && j->min_sharpness != 20.0) {
        wchar_t tb[64];
        _snwprintf(tb, 64, L"%.1f", j->min_sharpness); tb[63] = 0;
        P3WCat(wcmd, 16384, L" --min-sharpness"); P3WArg(wcmd, 16384, tb);
    }
    if (j->select_mode[0] && strcmp(j->select_mode, "auto")) { P3WCat(wcmd, 16384, L" --select-mode"); P3WArgU8(wcmd, 16384, j->select_mode); }
    if (j->actor[0]) { P3WCat(wcmd, 16384, L" --operator"); P3WArgU8(wcmd, 16384, j->actor); }
    if (j->assumed_height_m > 0 && j->assumed_height_m != 2.6) {
        wchar_t tb[64];
        _snwprintf(tb, 64, L"%.3f", j->assumed_height_m); tb[63] = 0;
        P3WCat(wcmd, 16384, L" --assumed-height-m"); P3WArg(wcmd, 16384, tb);
    }
    P3WCat(wcmd, 16384, L" --keep-work");
    if (wcmd[0] == L' ') memmove(wcmd, wcmd + 1, (wcslen(wcmd)) * sizeof(wchar_t));
    if (wcslen(wcmd) > 15000) { _snprintf(err, sizeof(err), "训练命令行过长，请减少照片数量或缩短路径"); goto fail; }
    /* 子进程输出重定向到 pipeline.log，job_status 的 log_tail 可读取 */
    hLog = CreateFileW(logW, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hLog == INVALID_HANDLE_VALUE) { _snprintf(err, sizeof(err), "创建训练日志文件失败"); goto fail; }
    hNul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    {
        STARTUPINFOW si;
        memset(&si, 0, sizeof(si));
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        si.hStdOutput = hLog;
        si.hStdError = hLog;
        si.hStdInput = (hNul != INVALID_HANDLE_VALUE) ? hNul : NULL;
        SetHandleInformation(hLog, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        if (hNul != INVALID_HANDLE_VALUE) SetHandleInformation(hNul, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        {
            char* cu8 = W2U8_Alloc(wcmd);
            if (cu8) { char cpath[2300]; _snprintf(cpath, sizeof(cpath), "%s/cmdline.txt", jobU8); cpath[sizeof(cpath)-1]=0; P3WriteFileU8(cpath, cu8, strlen(cu8)); free(cu8); }
        }
        if (!CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            _snprintf(err, sizeof(err), "启动 Python 管线失败（CreateProcessW 错误码 %lu）：请检查 Python 解释器路径 %ls",
                      (unsigned long)GetLastError(), pyW);
            goto fail;
        }
        spawned = 1;
    }
    CloseHandle(hLog); hLog = INVALID_HANDLE_VALUE;
    if (hNul != INVALID_HANDLE_VALUE) { CloseHandle(hNul); hNul = INVALID_HANDLE_VALUE; }
    /* 监控子进程：进度文件 / 取消文件 / 超时 */
    for (;;) {
        DWORD wr = WaitForSingleObject(pi.hProcess, 400);
        if (wr == WAIT_OBJECT_0) break;
        if (P3ExistsFileW(cancelW)) { cancelled = 1; TerminateProcess(pi.hProcess, 99); break; }
        if (j->timeout_s > 0 && (P3NowMs() - t0) > j->timeout_s * 1000.0 + 8000.0) { timedout = 1; TerminateProcess(pi.hProcess, 98); break; }
        {
            int pl = 0;
            char* pjs = P3ReadTextU8(progU8, 128 * 1024, &pl);
            if (pjs) {
                cJSON* pj = cJSON_ParseWithLength(pjs, (size_t)pl);
                free(pjs);
                if (pj && cJSON_IsObject(pj)) {
                    const char* stg = P3JStr(pj, "stage");
                    const char* msg = P3JStr(pj, "message");
                    double pv = P3JNum(pj, "progress", 0.0);
                    if (pv < 0) pv = 0;
                    if (pv > 1) pv = 1;
                    if (pv != lastProg || strcmp(stg, lastStage) || strcmp(msg, lastMessage)) {
                        lastProg = pv;
                        P3Copy(lastStage, sizeof(lastStage), stg);
                        P3Copy(lastMessage, sizeof(lastMessage), msg);
                        P3JobUpdate(j->job_id, "running", stg[0] ? stg : "running", pv > 0 ? pv * 0.97 : 0.05,
                                    msg[0] ? msg : "重建管线处理中…");
                    }
                }
                if (pj) cJSON_Delete(pj);
            }
        }
    }
    if (cancelled || timedout) WaitForSingleObject(pi.hProcess, 6000);
    GetExitCodeProcess(pi.hProcess, &exitCode);
    CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    spawned = 0;
    {
        int rlen = 0;
        char* rjs = P3ReadTextU8(resU8, 4 * 1024 * 1024, &rlen);
        if (rjs) { result = cJSON_ParseWithLength(rjs, (size_t)rlen); free(rjs); }
    }
    if (cancelled || (result && P3JBool(result, "cancelled", 0))) {
        if (result) { cJSON_Delete(result); result = NULL; }
        P3JobUpdateResult(j->job_id, "cancelled", "cancelled", 1.0, "任务已取消（已保留中间缓存，可重试/断点续训）",
                          "{\"ok\":false,\"cancelled\":true,\"retryable\":true,\"error\":\"任务已取消\"}");
        return;
    }
    if (timedout || (result && P3JBool(result, "timeout", 0))) {
        if (result) { cJSON_Delete(result); result = NULL; }
        P3JobFailResult(j->job_id, "timeout", "训练超时：超过设定时限，已终止管线进程", "timeout", 1,
                        "可提高超时时间或调低质量档后重试（支持断点续训）");
        return;
    }
    if (!result || !cJSON_IsObject(result) || !P3JBool(result, "ok", 0)) {
        char msg[600] = "";
        char tail[1600] = "";
        char cat[40] = "other", hint[300] = "";
        int retryable = 1;
        if (result) {
            const char* em = P3JStr(result, "error");
            const char* ec = P3JStr(result, "error_category");
            const char* hh = P3JStr(result, "hint");
            P3Copy(msg, sizeof(msg), em);
            if (ec[0]) P3Copy(cat, sizeof(cat), ec);
            if (hh[0]) P3Copy(hint, sizeof(hint), hh);
            retryable = P3JBool(result, "retryable", 1);
            cJSON_Delete(result);
            result = NULL;
        }
        P3ReadLogTail(logU8, tail, sizeof(tail), 1500);
        if (!msg[0]) P3Copy(msg, sizeof(msg), tail[0] ? tail : "重建管线失败（详见日志）");
        {
            char full[900];
            _snprintf(full, sizeof(full), "照片3DGS重建失败：%s", msg);
            full[sizeof(full) - 1] = 0;
            P3JobFailResult(j->job_id, "error", full, cat, retryable, hint);
            {
                char detail[700];
                const char* actor = j->actor[0] ? j->actor : "photo3d";
                _snprintf(detail, sizeof(detail), "job=%s FAILED category=%s error=%.300s", j->job_id, cat, msg);
                detail[sizeof(detail) - 1] = 0;
                Audit(actor, "SCENE_PHOTO3D_FAIL", "case", j->case_id, detail);
                P3AddCaseEvent(j->case_id, actor, "PHOTO3D_FAIL", detail);
            }
        }
        return;
    }
    /* ---------- 成功：注册模型 + 挂载世界 + 审计/时间线 ---------- */
    P3JobUpdate(j->job_id, "running", "register", 0.97, "训练完成，正在注册模型与实景世界…");
    {
        double dims[3] = { 1, 1, 1 };
        char model_id[160] = "", model_name[240] = "", model_path[2300] = "";
        char ply_path[2300] = "", meta_json[3000] = "";
        cJSON* mjson = P3Item(result, "model");
        const char* mname = (mjson && cJSON_IsObject(mjson)) ? P3JStr(mjson, "name") : "";
        const char* mply = (mjson && cJSON_IsObject(mjson)) ? P3JStr(mjson, "ply_path") : "";
        const char* rply = P3JStr(result, "ply_path");
        cJSON* stats = P3Item(result, "stats");
        if (!mply[0]) mply = rply;
        if (!mply[0]) {
            _snprintf(ply_path, sizeof(ply_path), "%s\\photo_3dgs.ply", outU8);
            ply_path[sizeof(ply_path) - 1] = 0;
        } else P3Copy(ply_path, sizeof(ply_path), mply);
        if (!P3DimsFromResult(result, dims)) { dims[0] = dims[1] = dims[2] = 1.0; }
        if (j->model_id[0] && strstr(j->model_id, "photo3dgs")) P3Copy(model_id, sizeof(model_id), j->model_id);
        else {
            _snprintf(model_id, sizeof(model_id), "model_photo3dgs_%s", j->job_id);
            model_id[sizeof(model_id) - 1] = 0;
        }
        if (mname[0]) P3Copy(model_name, sizeof(model_name), mname);
        else {
            _snprintf(model_name, sizeof(model_name), "照片3DGS·%d视角真实重建", (int)P3JNum(stats, "images_registered", 0));
            model_name[sizeof(model_name) - 1] = 0;
        }
        {
            cJSON* mj = cJSON_CreateObject();
            char* mjs;
            cJSON_AddStringToObject(mj, "engine", "photo3dgs");
            cJSON_AddStringToObject(mj, "method", "colmap-sfm+gsplat-3dgs");
            cJSON_AddStringToObject(mj, "job_id", j->job_id);
            cJSON_AddStringToObject(mj, "quality", j->quality[0] ? j->quality : "standard");
            cJSON_AddNumberToObject(mj, "views", P3JNum(stats, "images_registered", 0));
            cJSON_AddNumberToObject(mj, "gaussians", P3JNum(stats, "gaussians", 0));
            cJSON_AddNumberToObject(mj, "points", P3JNum(stats, "points", 0));
            if (P3JNum(stats, "psnr", -1) >= 0) cJSON_AddNumberToObject(mj, "psnr", P3JNum(stats, "psnr", 0));
            if (P3JNum(stats, "ssim", -1) >= 0) cJSON_AddNumberToObject(mj, "ssim", P3JNum(stats, "ssim", 0));
            cJSON_AddStringToObject(mj, "target_model_id", j->target_model_id[0] ? j->target_model_id : "");
            {
                cJSON* al = P3Item(result, "alignment");
                if (al && cJSON_IsObject(al)) cJSON_AddStringToObject(mj, "alignment_method", P3JStr(al, "method"));
            }
            cJSON_AddStringToObject(mj, "note", "多角度照片 COLMAP+gsplat 真实 3DGS 重建");
            mjs = cJSON_PrintUnformatted(mj);
            cJSON_Delete(mj);
            if (mjs) { P3Copy(meta_json, sizeof(meta_json), mjs); free(mjs); }
        }
        if (!P3RegisterTrainedPly(j->job_id, j->case_id, model_id, model_name, ply_path, dims[0], dims[1], dims[2],
                                  meta_json, model_path, sizeof(model_path), err, sizeof(err))) {
            goto fail;
        }
        cJSON_DeleteItemFromObjectCaseSensitive(result, "job_id");
        cJSON_AddStringToObject(result, "job_id", j->job_id);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "case_id");
        cJSON_AddStringToObject(result, "case_id", j->case_id);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "title");
        cJSON_AddStringToObject(result, "title", j->title);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "mode");
        cJSON_AddStringToObject(result, "mode", "train");
        cJSON_DeleteItemFromObjectCaseSensitive(result, "status");
        cJSON_AddStringToObject(result, "status", "done");
        cJSON_DeleteItemFromObjectCaseSensitive(result, "model_id");
        cJSON_AddStringToObject(result, "model_id", model_id);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "model_name");
        cJSON_AddStringToObject(result, "model_name", model_name);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "model_path");
        cJSON_AddStringToObject(result, "model_path", model_path);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "log_path");
        cJSON_AddStringToObject(result, "log_path", logU8);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "output_dir");
        cJSON_AddStringToObject(result, "output_dir", outU8);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "input_hash");
        cJSON_AddStringToObject(result, "input_hash", j->input_hash);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "operator");
        cJSON_AddStringToObject(result, "operator", j->actor[0] ? j->actor : "admin");
        if (j->cache_of[0]) {
            cJSON_DeleteItemFromObjectCaseSensitive(result, "cache_of");
            cJSON_AddStringToObject(result, "cache_of", j->cache_of);
        }
        {
            cJSON* qrp = P3Item(result, "quality_report");
            if (!qrp || !cJSON_IsObject(qrp)) {
                char qpath[2300];
                _snprintf(qpath, sizeof(qpath), "%s\\quality_report.json", outU8);
                qpath[sizeof(qpath) - 1] = 0;
                cJSON* qo = cJSON_CreateObject();
                cJSON_AddStringToObject(qo, "path", qpath);
                cJSON_AddItemToObject(result, "quality_report", qo);
            }
        }
        if (mjson && cJSON_IsObject(mjson)) {
            cJSON_DeleteItemFromObjectCaseSensitive(mjson, "id");
            cJSON_AddStringToObject(mjson, "id", model_id);
            cJSON_DeleteItemFromObjectCaseSensitive(mjson, "path");
            cJSON_AddStringToObject(mjson, "path", model_path);
            cJSON_DeleteItemFromObjectCaseSensitive(mjson, "name");
            cJSON_AddStringToObject(mjson, "name", model_name);
        } else {
            cJSON* mo = cJSON_CreateObject();
            cJSON* da = cJSON_CreateArray();
            cJSON_AddStringToObject(mo, "id", model_id);
            cJSON_AddStringToObject(mo, "name", model_name);
            cJSON_AddStringToObject(mo, "path", model_path);
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[0]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[1]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[2]));
            cJSON_AddItemToObject(mo, "dims_m", da);
            cJSON_AddItemToObject(result, "model", mo);
        }
        {
            cJSON* stt = P3Item(result, "stats");
            if (stt && cJSON_IsObject(stt)) {
                cJSON_DeleteItemFromObjectCaseSensitive(stt, "elapsed_ms_total");
                cJSON_AddNumberToObject(stt, "elapsed_ms_total", (double)(P3NowMs() - t0));
            }
        }
        {
            char wid[160] = "", created[160] = "", amsg[320] = "";
            char message[480] = "";
            char* rjs = NULL;
            int applied = 0;
            if (j->apply) {
                if (P3ApplyTrainedWorld(j->job_id, j->case_id, j->title, model_id, model_name, j->world_id, j->create_world,
                                        wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
                    applied = 1;
                    cJSON_DeleteItemFromObjectCaseSensitive(result, "applied_world_id");
                    cJSON_AddStringToObject(result, "applied_world_id", wid);
                    cJSON_AddBoolToObject(result, "applied", 1);
                    if (created[0]) {
                        cJSON_DeleteItemFromObjectCaseSensitive(result, "created_world_id");
                        cJSON_AddStringToObject(result, "created_world_id", created);
                    }
                    cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_message");
                    cJSON_AddStringToObject(result, "apply_message", amsg);
                } else {
                    cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_error");
                    cJSON_AddStringToObject(result, "apply_error", amsg[0] ? amsg : "挂载实景世界失败");
                }
            }
            {
                char detail[900];
                const char* actor = j->actor[0] ? j->actor : "photo3d";
                _snprintf(detail, sizeof(detail), "job=%s model=%s views=%d gaussians=%d points=%d dims=%.2fx%.2fx%.2f elapsed=%.1fs%s",
                          j->job_id, model_id, (int)P3JNum(stats, "images_registered", 0), (int)P3JNum(stats, "gaussians", 0),
                          (int)P3JNum(stats, "points", 0), dims[0], dims[1], dims[2], (P3NowMs() - t0) / 1000.0,
                          applied ? " 已挂载实景世界" : "");
                detail[sizeof(detail) - 1] = 0;
                Audit(actor, "SCENE_PHOTO3D_TRAIN", "case", j->case_id, detail);
                P3AddCaseEvent(j->case_id, actor, "PHOTO3D_TRAIN", detail);
            }
            _snprintf(message, sizeof(message), "照片3DGS真实训练完成：%d 视角 / %d 高斯 / %d 导出点，耗时 %.1fs%s",
                      (int)P3JNum(stats, "images_registered", 0), (int)P3JNum(stats, "gaussians", 0), (int)P3JNum(stats, "points", 0),
                      (P3NowMs() - t0) / 1000.0, applied ? "（已挂载实景世界）" : "");
            message[sizeof(message) - 1] = 0;
            rjs = cJSON_PrintUnformatted(result);
            P3JobUpdateResult(j->job_id, "done", "done", 1.0, message, rjs ? rjs : "");
            free(rjs);
        }
        cJSON_Delete(result);
        result = NULL;
        return;
    }
fail:
    if (spawned) {
        TerminateProcess(pi.hProcess, 97);
        WaitForSingleObject(pi.hProcess, 3000);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        spawned = 0;
    }
    if (hLog != INVALID_HANDLE_VALUE) CloseHandle(hLog);
    if (hNul != INVALID_HANDLE_VALUE) CloseHandle(hNul);
    if (result) cJSON_Delete(result);
    {
        char full[800];
        _snprintf(full, sizeof(full), "照片3DGS重建失败：%s", err[0] ? err : "未知错误");
        full[sizeof(full) - 1] = 0;
        P3JobFailResult(j->job_id, "error", full, "setup", 1, "");
    }
}
#endif

/* ---------- 远程：调用桌面端 scene.photo3d.train 真实训练并拉回 PLY 与结果，本地注册 ---------- */
static void P3RunRemoteTrain(P3Job* j, double t0) {
    char err[600] = "", token[256] = "";
    char rjid[96] = "", remMid[160] = "";
    char wid[160] = "", created[160] = "", amsg[320] = "";
    cJSON* rargs = NULL;
    cJSON* arr = NULL;
    char* argsJs = NULL;
    char* resp = NULL;
    cJSON* result = NULL;
    int st = 0, i;
    double deadline;
    P3EnsureTables();
    P3JobUpdate(j->job_id, "running", "remote_prepare", 0.02, "正在整理照片并提交到协同桌面端训练…");
    AiGetSetting("sync_token", token, sizeof(token));
    if (!j->peer[0]) { _snprintf(err, sizeof(err), "缺少协同桌面地址（desktop_url / peer / 设置 photo3d_peer）"); goto fail; }
    /* 本地落盘一份输入照片与清单（供失败重试/追溯，不参与远端计算） */
    if (j->nphotos > 0 && !j->manifest_in[0]) {
        char mfU8[2300] = "";
        int nwr = 0;
        if (P3MaterializePhotos(j, mfU8, sizeof(mfU8), &nwr)) {
            P3Copy(j->manifest_in, sizeof(j->manifest_in), mfU8);
        }
    }
    arr = cJSON_CreateArray();
    if (!arr) { _snprintf(err, sizeof(err), "内存不足"); goto fail; }
    for (i = 0; i < j->nphotos; i++) {
        P3PhotoIn* ph = &j->photos[i];
        cJSON* o = NULL;
        if (ph->kind == 1) {
            char mime[48] = "", aname[200] = "", *b64 = NULL;
            if (P3LoadAsset(ph->data, mime, sizeof(mime), aname, sizeof(aname), &b64) && b64) {
                o = cJSON_CreateObject();
                cJSON_AddStringToObject(o, "name", ph->name[0] ? ph->name : (aname[0] ? aname : "photo.jpg"));
                if (mime[0]) cJSON_AddStringToObject(o, "mime", mime);
                cJSON_AddStringToObject(o, "b64", b64);
            }
            free(b64);
        } else if (ph->kind == 3) {
            o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "name", ph->name[0] ? ph->name : "photo.jpg");
            cJSON_AddStringToObject(o, "mime", ph->mime[0] ? ph->mime : "image/jpeg");
            cJSON_AddStringToObject(o, "b64", ph->data);
        } else if (ph->kind == 2) {
            int blen = 0;
            unsigned char* bytes = P3ReadPathUtf8(ph->data, &blen, 64 * 1024 * 1024);
            if (bytes && blen > 0) {
                char* b64 = P3B64Encode(bytes, blen);
                if (b64) {
                    const char* ext = strrchr(ph->data, '.');
                    o = cJSON_CreateObject();
                    cJSON_AddStringToObject(o, "name", ph->name[0] ? ph->name : P3BaseName(ph->data));
                    cJSON_AddStringToObject(o, "mime", (ext && (!_stricmp(ext, ".png"))) ? "image/png" : "image/jpeg");
                    cJSON_AddStringToObject(o, "b64", b64);
                    free(b64);
                }
            }
            free(bytes);
        } else if (ph->kind == 0) {
            int blen = 0, pngLen = 0;
            unsigned char* rgb = P3B64Decode(ph->data, &blen);
            if (rgb && ph->w > 0 && ph->h > 0 && (long long)blen >= (long long)ph->w * ph->h * 3) {
                unsigned char* png = P3PngEncode(rgb, ph->w, ph->h, &pngLen);
                if (png) {
                    char* b64 = P3B64Encode(png, pngLen);
                    if (b64) {
                        o = cJSON_CreateObject();
                        cJSON_AddStringToObject(o, "name", ph->name[0] ? ph->name : "photo.png");
                        cJSON_AddStringToObject(o, "mime", "image/png");
                        cJSON_AddStringToObject(o, "b64", b64);
                        free(b64);
                    }
                    free(png);
                }
            }
            free(rgb);
        }
        if (o) cJSON_AddItemToArray(arr, o);
    }
    if (cJSON_GetArraySize(arr) == 0) { _snprintf(err, sizeof(err), "没有可提交到桌面端训练的照片"); goto fail; }
    rargs = cJSON_CreateObject();
    cJSON_AddStringToObject(rargs, "case_id", j->case_id);
    cJSON_AddStringToObject(rargs, "title", j->title);
    cJSON_AddStringToObject(rargs, "quality", j->quality[0] ? j->quality : "standard");
    cJSON_AddBoolToObject(rargs, "use_video_frames", 0);
    cJSON_AddBoolToObject(rargs, "apply", 0);
    cJSON_AddBoolToObject(rargs, "create_world", 0);
    cJSON_AddBoolToObject(rargs, "auto_target", 1);
    if (j->steps > 0) cJSON_AddNumberToObject(rargs, "steps", j->steps);
    if (j->width > 0) cJSON_AddNumberToObject(rargs, "width", j->width);
    if (j->height > 0) cJSON_AddNumberToObject(rargs, "height", j->height);
    if (j->cap_max > 0) cJSON_AddNumberToObject(rargs, "cap_max", j->cap_max);
    if (j->max_images > 0) cJSON_AddNumberToObject(rargs, "max_images", j->max_images);
    if (j->timeout_s > 0) cJSON_AddNumberToObject(rargs, "timeout_s", j->timeout_s);
    if (j->reuse_sparse_dir[0]) cJSON_AddStringToObject(rargs, "reuse_sparse_dir", j->reuse_sparse_dir);
    if (j->reuse_train_dir[0]) cJSON_AddStringToObject(rargs, "reuse_train_dir", j->reuse_train_dir);
    if (j->reuse_images_dir[0]) cJSON_AddStringToObject(rargs, "reuse_images_dir", j->reuse_images_dir);
    if (j->no_icp) cJSON_AddBoolToObject(rargs, "no_icp", 1);
    if (j->drop_low_quality) cJSON_AddBoolToObject(rargs, "drop_low_quality", 1);
    if (j->min_sharpness > 0 && j->min_sharpness != 20.0) cJSON_AddNumberToObject(rargs, "min_sharpness", j->min_sharpness);
    if (j->select_mode[0]) cJSON_AddStringToObject(rargs, "select_mode", j->select_mode);
    if (j->actor[0]) cJSON_AddStringToObject(rargs, "operator", j->actor);
    if (j->input_hash[0]) cJSON_AddStringToObject(rargs, "input_hash", j->input_hash);
    if (j->target_model_id[0]) cJSON_AddStringToObject(rargs, "target_model_id", j->target_model_id);
    if (j->reuse_sparse_dir[0] || j->reuse_train_dir[0] || j->reuse_images_dir[0]) cJSON_AddBoolToObject(rargs, "reuse_cache", 0);
    else cJSON_AddBoolToObject(rargs, "reuse_cache", 1);
    cJSON_AddItemToObject(rargs, "photos", arr);
    arr = NULL;
    argsJs = cJSON_PrintUnformatted(rargs);
    cJSON_Delete(rargs); rargs = NULL;
    if (!argsJs) { _snprintf(err, sizeof(err), "任务参数序列化失败"); goto fail; }
    resp = P3PeerCall(j->peer, token, "scene.photo3d.train", argsJs, 8 * 1024 * 1024, &st, err, sizeof(err));
    free(argsJs); argsJs = NULL;
    if (!resp) goto fail;
    {
        cJSON* rj = cJSON_Parse(resp);
        free(resp); resp = NULL;
        if (!rj || !P3JBool(rj, "ok", 0)) {
            const char* m = rj ? P3JStr(rj, "message") : "";
            _snprintf(err, sizeof(err), "桌面端拒绝训练任务：%s", m[0] ? m : "未知原因");
            if (rj) cJSON_Delete(rj);
            goto fail;
        }
        P3Copy(rjid, sizeof(rjid), P3JStr3(rj, "job_id", "id", NULL));
        cJSON_Delete(rj);
        if (!rjid[0]) { _snprintf(err, sizeof(err), "桌面端未返回任务编号"); goto fail; }
    }
    deadline = P3NowMs() + (j->timeout_s > 0 ? j->timeout_s : 7200.0) * 1000.0;
    {
        char lastMsg[240] = "";
        double lastPv = -1;
        char rlastStage[64] = "";
        wchar_t wcancel[2048];
        wchar_t jobW[2048];
        int hasCancelW = 0;
        if (P3JobDirW(j->job_id, jobW, 2048)) {
            _snwprintf(wcancel, 2048, L"%s\\cancel.flag", jobW);
            wcancel[2047] = 0;
            hasCancelW = 1;
        }
        for (;;) {
            char aj[256];
            char* rr;
            cJSON* rj;
            _snprintf(aj, sizeof(aj), "{\"job_id\":\"%s\"}", rjid);
            rr = P3PeerCall(j->peer, token, "scene.photo3d.job_status", aj, 4 * 1024 * 1024, &st, err, sizeof(err));
            if (!rr) goto fail;
            rj = cJSON_Parse(rr);
            free(rr);
            if (!rj) { _snprintf(err, sizeof(err), "桌面端返回内容无法解析"); goto fail; }
            {
                const char* stt = P3JStr(rj, "status");
                const char* stg = P3JStr(rj, "stage");
                const char* m = P3JStr(rj, "message");
                double prog = P3JNum(rj, "progress", 0.0);
                if (!strcmp(stt, "done")) { cJSON_Delete(rj); break; }
                if (!strcmp(stt, "failed")) {
                    _snprintf(err, sizeof(err), "桌面端训练失败：%s", m[0] ? m : "未知原因");
                    cJSON_Delete(rj);
                    goto fail;
                }
                if (!strcmp(stt, "cancelled")) {
                    cJSON_Delete(rj);
                    goto cancelled;
                }
                if (prog < 0) prog = 0;
                if (prog > 1) prog = 1;
                if (prog != lastPv || strcmp(m, lastMsg) || strcmp(stg, rlastStage)) {
                    char msg2[400];
                    lastPv = prog;
                    P3Copy(lastMsg, sizeof(lastMsg), m);
                    P3Copy(rlastStage, sizeof(rlastStage), stg);
                    _snprintf(msg2, sizeof(msg2), "协同桌面端[%s]：%s", stg[0] ? stg : "running", m[0] ? m : "处理中");
                    msg2[sizeof(msg2) - 1] = 0;
                    P3JobUpdate(j->job_id, "running", stg[0] ? stg : "remote_run", 0.05 + prog * 0.80, msg2);
                }
            }
            cJSON_Delete(rj);
            if (hasCancelW && P3ExistsFileW(wcancel)) {
                char cj[256];
                char* cr;
                _snprintf(cj, sizeof(cj), "{\"job_id\":\"%s\"}", rjid);
                cr = P3PeerCall(j->peer, token, "scene.photo3d.cancel", cj, 1024 * 128, &st, err, sizeof(err));
                if (cr) free(cr);
                goto cancelled;
            }
            if (P3NowMs() > deadline) { _snprintf(err, sizeof(err), "等待桌面端训练超时（%.0f 秒）", j->timeout_s > 0 ? j->timeout_s : 7200.0); goto fail; }
            Sleep(1200);
        }
    }
    P3JobUpdate(j->job_id, "running", "remote_fetch", 0.87, "桌面端训练完成，正在拉取 3DGS 模型与结果…");
    {
        char aj[256];
        cJSON* ex, *rres;
        const char* mb64;
        _snprintf(aj, sizeof(aj), "{\"job_id\":\"%s\"}", rjid);
        resp = P3PeerCall(j->peer, token, "scene.photo3d.export", aj, 96 * 1024 * 1024, &st, err, sizeof(err));
        if (!resp) goto fail;
        ex = cJSON_Parse(resp);
        free(resp); resp = NULL;
        if (!ex || !P3JBool(ex, "ok", 0)) {
            _snprintf(err, sizeof(err), "拉取桌面端训练结果失败");
            if (ex) cJSON_Delete(ex);
            goto fail;
        }
        rres = P3Item(ex, "result");
        mb64 = P3JStr(ex, "model_b64");
        if (!rres || !cJSON_IsObject(rres)) { cJSON_Delete(ex); _snprintf(err, sizeof(err), "桌面端结果为空"); goto fail; }
        result = cJSON_Duplicate(rres, 1);
        if (!result) { cJSON_Delete(ex); _snprintf(err, sizeof(err), "内存不足"); goto fail; }
        P3Copy(remMid, sizeof(remMid), P3JStr(result, "model_id"));
        {
            char model_id[160], model_name[240], local_ply[2300] = "", meta[3000] = "", regpath[2300] = "";
            double dims[3] = { 1, 1, 1 };
            int blen = 0;
            unsigned char* ply = NULL;
            cJSON* rmodel = P3Item(result, "model");
            cJSON* stats = P3Item(result, "stats");
            _snprintf(model_id, sizeof(model_id), "model_photo3dgs_%s", j->job_id);
            model_id[sizeof(model_id) - 1] = 0;
            if (!P3DimsFromResult(result, dims)) { dims[0] = dims[1] = dims[2] = 1.0; }
            if (rmodel && cJSON_IsObject(rmodel)) P3Copy(model_name, sizeof(model_name), P3JStr(rmodel, "name"));
            if (!model_name[0]) {
                _snprintf(model_name, sizeof(model_name), "照片3DGS·%d视角真实重建", (int)P3JNum(stats, "images_registered", 0));
                model_name[sizeof(model_name) - 1] = 0;
            }
            if (!mb64 || !mb64[0]) {
                cJSON_Delete(ex);
                _snprintf(err, sizeof(err), "桌面端导出未包含模型 PLY 数据");
                goto fail;
            }
            ply = P3B64Decode(mb64, &blen);
            if (!ply || blen <= 0) {
                free(ply); cJSON_Delete(ex);
                _snprintf(err, sizeof(err), "桌面端模型数据解码失败");
                goto fail;
            }
            {
                char jobU8[2300] = "";
                wchar_t jobW2[2048];
                if (P3JobDirW(j->job_id, jobW2, 2048)) {
                    char* t = W2U8_Alloc(jobW2);
                    if (t) { P3Copy(jobU8, sizeof(jobU8), t); free(t); }
                    P3MkdirsW(jobW2);
                }
                _snprintf(local_ply, sizeof(local_ply), "%s\\remote_model.ply", jobU8);
                local_ply[sizeof(local_ply) - 1] = 0;
            }
            if (!P3WriteFileU8(local_ply, ply, (size_t)blen)) {
                free(ply); cJSON_Delete(ex);
                _snprintf(err, sizeof(err), "保存拉回的模型 PLY 失败");
                goto fail;
            }
            free(ply);
            {
                cJSON* mj = cJSON_CreateObject();
                char* mjs;
                cJSON_AddStringToObject(mj, "engine", "photo3dgs");
                cJSON_AddStringToObject(mj, "method", "colmap-sfm+gsplat-3dgs(remote)");
                cJSON_AddStringToObject(mj, "job_id", j->job_id);
                cJSON_AddStringToObject(mj, "remote_peer", j->peer);
                cJSON_AddStringToObject(mj, "remote_job_id", rjid);
                cJSON_AddStringToObject(mj, "remote_model_id", remMid);
                cJSON_AddNumberToObject(mj, "views", P3JNum(stats, "images_registered", 0));
                cJSON_AddNumberToObject(mj, "gaussians", P3JNum(stats, "gaussians", 0));
                cJSON_AddNumberToObject(mj, "points", P3JNum(stats, "points", 0));
                if (P3JNum(stats, "psnr", -1) >= 0) cJSON_AddNumberToObject(mj, "psnr", P3JNum(stats, "psnr", 0));
                if (P3JNum(stats, "ssim", -1) >= 0) cJSON_AddNumberToObject(mj, "ssim", P3JNum(stats, "ssim", 0));
                {
                    cJSON* al = P3Item(result, "alignment");
                    if (al && cJSON_IsObject(al)) cJSON_AddStringToObject(mj, "alignment_method", P3JStr(al, "method"));
                }
                mjs = cJSON_PrintUnformatted(mj);
                cJSON_Delete(mj);
                if (mjs) { P3Copy(meta, sizeof(meta), mjs); free(mjs); }
            }
            if (!P3RegisterTrainedPly(j->job_id, j->case_id, model_id, model_name, local_ply, dims[0], dims[1], dims[2],
                                      meta, regpath, sizeof(regpath), err, sizeof(err))) {
                cJSON_Delete(ex);
                goto fail;
            }
            cJSON_DeleteItemFromObjectCaseSensitive(result, "model_id");
            cJSON_AddStringToObject(result, "model_id", model_id);
            cJSON_DeleteItemFromObjectCaseSensitive(result, "model_name");
            cJSON_AddStringToObject(result, "model_name", model_name);
            cJSON_DeleteItemFromObjectCaseSensitive(result, "model_path");
            cJSON_AddStringToObject(result, "model_path", regpath);
            if (rmodel && cJSON_IsObject(rmodel)) {
                cJSON_DeleteItemFromObjectCaseSensitive(rmodel, "id");
                cJSON_AddStringToObject(rmodel, "id", model_id);
                cJSON_DeleteItemFromObjectCaseSensitive(rmodel, "path");
                cJSON_AddStringToObject(rmodel, "path", regpath);
                cJSON_DeleteItemFromObjectCaseSensitive(rmodel, "ply_path");
                cJSON_AddStringToObject(rmodel, "ply_path", regpath);
                cJSON_DeleteItemFromObjectCaseSensitive(rmodel, "name");
                cJSON_AddStringToObject(rmodel, "name", model_name);
            }
            {
                cJSON* rassets = P3Item(ex, "assets");
                if (rassets && cJSON_IsArray(rassets)) {
                    int n = cJSON_GetArraySize(rassets), k;
                    for (k = 0; k < n; k++) {
                        cJSON* ao = cJSON_GetArrayItem(rassets, k);
                        const char* aid = P3JStr(ao, "id");
                        const char* b64v = P3JStr(ao, "b64");
                        const char* mime = P3JStr(ao, "mime");
                        const char* nm = P3JStr(ao, "name");
                        char nid[220];
                        if (!aid[0] || !b64v[0]) continue;
                        _snprintf(nid, sizeof(nid), "photo3d_%s_%s", j->job_id, P3BaseName(aid));
                        nid[sizeof(nid) - 1] = 0;
                        P3SaveAssetForced(nid, j->case_id, mime[0] ? mime : "image/png", nm[0] ? nm : "asset.png", b64v);
                    }
                }
            }
        }
        cJSON_Delete(ex);
    }
    if (result) {
        cJSON* st0;
        cJSON_DeleteItemFromObjectCaseSensitive(result, "job_id");
        cJSON_AddStringToObject(result, "job_id", j->job_id);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "case_id");
        cJSON_AddStringToObject(result, "case_id", j->case_id);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "title");
        cJSON_AddStringToObject(result, "title", j->title);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "mode");
        cJSON_AddStringToObject(result, "mode", "remote");
        cJSON_DeleteItemFromObjectCaseSensitive(result, "input_hash");
        cJSON_AddStringToObject(result, "input_hash", j->input_hash);
        cJSON_DeleteItemFromObjectCaseSensitive(result, "operator");
        cJSON_AddStringToObject(result, "operator", j->actor[0] ? j->actor : "admin");
        cJSON_DeleteItemFromObjectCaseSensitive(result, "status");
        cJSON_AddStringToObject(result, "status", "done");
        cJSON_DeleteItemFromObjectCaseSensitive(result, "remote");
        {
            cJSON* rm = cJSON_CreateObject();
            cJSON_AddStringToObject(rm, "peer", j->peer);
            cJSON_AddStringToObject(rm, "remote_job_id", rjid);
            cJSON_AddStringToObject(rm, "remote_model_id", remMid);
            cJSON_AddItemToObject(result, "remote", rm);
        }
        st0 = P3Item(result, "stats");
        if (st0 && cJSON_IsObject(st0)) {
            cJSON_DeleteItemFromObjectCaseSensitive(st0, "elapsed_ms_total");
            cJSON_AddNumberToObject(st0, "elapsed_ms_total", (double)(P3NowMs() - t0));
        }
        {
            const char* model_id_cur = P3JStr(result, "model_id");
            const char* model_name_cur = P3JStr(result, "model_name");
            if (j->apply) {
                if (P3ApplyTrainedWorld(j->job_id, j->case_id, j->title, model_id_cur, model_name_cur, j->world_id, j->create_world,
                                        wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
                    cJSON_DeleteItemFromObjectCaseSensitive(result, "applied_world_id");
                    cJSON_AddStringToObject(result, "applied_world_id", wid);
                    cJSON_AddBoolToObject(result, "applied", 1);
                    if (created[0]) {
                        cJSON_DeleteItemFromObjectCaseSensitive(result, "created_world_id");
                        cJSON_AddStringToObject(result, "created_world_id", created);
                    }
                } else {
                    cJSON_DeleteItemFromObjectCaseSensitive(result, "apply_error");
                    cJSON_AddStringToObject(result, "apply_error", amsg[0] ? amsg : "挂载实景世界失败");
                }
            }
            {
                char detail[900];
                const char* actor = j->actor[0] ? j->actor : "photo3d";
                _snprintf(detail, sizeof(detail), "job=%s remote_peer=%s remote_job=%s model=%s",
                          j->job_id, j->peer, rjid, model_id_cur);
                detail[sizeof(detail) - 1] = 0;
                Audit(actor, "SCENE_PHOTO3D_TRAIN_REMOTE", "case", j->case_id, detail);
                P3AddCaseEvent(j->case_id, actor, "PHOTO3D_TRAIN", detail);
            }
        }
        {
            char* rjs = cJSON_PrintUnformatted(result);
            char mm[400];
            _snprintf(mm, sizeof(mm), "协同真实 3DGS 训练完成：桌面端 %s 计算，模型已拉回本机并注册%s",
                      j->peer, j->apply ? "并挂载实景世界" : "");
            mm[sizeof(mm) - 1] = 0;
            P3JobUpdateResult(j->job_id, "done", "done", 1.0, mm, rjs ? rjs : "");
            free(rjs);
        }
        cJSON_Delete(result);
        return;
    }
fail:
    if (rargs) cJSON_Delete(rargs);
    if (arr) cJSON_Delete(arr);
    if (argsJs) free(argsJs);
    if (resp) free(resp);
    if (result) cJSON_Delete(result);
    {
        char full[800];
        _snprintf(full, sizeof(full), "协同训练失败：%s", err[0] ? err : "未知错误");
        full[sizeof(full) - 1] = 0;
        P3JobFailResult(j->job_id, "error", full, "remote_failed", 1, "请确认桌面端在线（8766 端口/防火墙/同步令牌一致）后重试");
        {
            char detail[700];
            const char* actor = j->actor[0] ? j->actor : "photo3d";
            _snprintf(detail, sizeof(detail), "job=%s REMOTE_FAILED error=%.300s", j->job_id, err[0] ? err : "未知错误");
            detail[sizeof(detail) - 1] = 0;
            Audit(actor, "SCENE_PHOTO3D_FAIL", "case", j->case_id, detail);
            P3AddCaseEvent(j->case_id, actor, "PHOTO3D_FAIL", detail);
        }
    }
    return;
cancelled:
    if (rargs) cJSON_Delete(rargs);
    if (arr) cJSON_Delete(arr);
    if (argsJs) free(argsJs);
    if (resp) free(resp);
    if (result) cJSON_Delete(result);
    P3JobUpdateResult(j->job_id, "cancelled", "cancelled", 1.0, "任务已取消（已取消桌面端协同任务）",
                      "{\"ok\":false,\"cancelled\":true,\"retryable\":true,\"error\":\"任务已取消\"}");
}

/* ================= 端侧真实照片重建（离线：多视图 SfM + MVS 稠密 + 体素高斯 3DGS PLY） ================= */
typedef struct P3NativeCb {
    const char* job_id;
    const char* log_u8;
    wchar_t cancelW[2048];
    int hasCancel;
} P3NativeCb;
static void P3NativeLogCb(void* ud, const char* stage, double progress, const char* message) {
    P3NativeCb* c = (P3NativeCb*)ud;
    double pr = progress < 0 ? 0.0 : (progress > 1 ? 1.0 : progress);
    if (!c) return;
    P3JobUpdate(c->job_id, "running", (stage && stage[0]) ? stage : "native", 0.02 + pr * 0.93,
                (message && message[0]) ? message : "端侧真实重建处理中…");
    if (c->log_u8 && c->log_u8[0]) {
        FILE* f = fopen(c->log_u8, "ab");
        if (f) {
            fprintf(f, "[%s %.3f] %s\n", stage ? stage : "", pr, message ? message : "");
            fclose(f);
        }
    }
}
static int P3NativeCancelCb(void* ud) {
    P3NativeCb* c = (P3NativeCb*)ud;
    if (!c || !c->hasCancel) return 0;
    return P3ExistsFileW(c->cancelW) ? 1 : 0;
}
/* 枚举照片目录（jpg/jpeg/png/webp），按路径排序保证确定性 */
static int P3NativeDirPhotos(const char* dir_utf8, P3PhotoIn** outList, int* outN) {
    static const wchar_t* pats[] = { L"*.jpg", L"*.jpeg", L"*.png", L"*.JPG", L"*.JPEG", L"*.PNG", L"*.webp" };
    wchar_t* dw;
    P3PhotoIn* list;
    int n = 0, pi;
    if (outList) *outList = NULL;
    if (outN) *outN = 0;
    if (!dir_utf8 || !dir_utf8[0]) return 0;
    dw = (wchar_t*)U82W_Alloc(dir_utf8);
    if (!dw) return 0;
    list = (P3PhotoIn*)calloc(P3_MAX_PHOTOS, sizeof(P3PhotoIn));
    if (!list) { free(dw); return 0; }
    for (pi = 0; pi < 7 && n < P3_MAX_PHOTOS; pi++) {
        wchar_t pat[2400];
        WIN32_FIND_DATAW fd;
        HANDLE h;
        _snwprintf(pat, 2400, L"%s\\%s", dw, pats[pi]);
        pat[2399] = 0;
        h = FindFirstFileW(pat, &fd);
        if (h == INVALID_HANDLE_VALUE) continue;
        do {
            wchar_t full[2400];
            char* u8;
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            _snwprintf(full, 2400, L"%s\\%s", dw, fd.cFileName);
            full[2399] = 0;
            u8 = W2U8_Alloc(full);
            if (!u8) continue;
            list[n].kind = 2;
            list[n].data = u8;
            P3Copy(list[n].name, sizeof(list[n].name), P3BaseName(u8));
            n++;
        } while (n < P3_MAX_PHOTOS && FindNextFileW(h, &fd));
        FindClose(h);
    }
    free(dw);
    if (n <= 0) { free(list); return 0; }
    {
        int a, b;
        for (a = 1; a < n; a++) {
            P3PhotoIn key = list[a];
            b = a - 1;
            while (b >= 0 && strcmp(list[b].data, key.data) > 0) { list[b + 1] = list[b]; b--; }
            list[b + 1] = key;
        }
    }
    if (outList) *outList = list; else free(list);
    if (outN) *outN = n;
    return 1;
}
/* 前向声明：P3RunNative 在定义前调用 P3LoadManifestPhotos（修复 static 声明顺序编译错误） */
static int P3LoadManifestPhotos(const char* manifest_path, P3PhotoIn** outList, int* outN, char* err, int ecap);
static void P3RunNative(P3Job* j, double t0) {
    wchar_t jobW[2048], outW[2048], cancelW[2048], logW[2048], plyW[2048];
    char jobU8[2200] = "", outU8[2200] = "", logU8[2200] = "", plyU8[2300] = "";
    char err[600] = "", manifestU8[2200] = "", cacheU8[2300] = "";
    P3PhotoIn* plist = NULL; int nplist = 0, i, nwritten = 0, haveManifest = 0;
    const char** paths = NULL;
    P3NativeOpts opts; P3NativeResult nres;
    P3NativeCb cb;
    cJSON* result = NULL;
    if (!j) return;
    P3EnsureTables();
    P3JobUpdate(j->job_id, "running", "prepare", 0.02, "正在准备端侧真实重建照片输入…");
    if (!P3JobDirW(j->job_id, jobW, 2048)) {
        P3JobFailResult(j->job_id, "error", "照片重建失败：数据目录不可用", "setup", 0, "");
        return;
    }
    _snwprintf(outW, 2048, L"%s\\out", jobW); outW[2047] = 0;
    _snwprintf(cancelW, 2048, L"%s\\cancel.flag", jobW); cancelW[2047] = 0;
    _snwprintf(logW, 2048, L"%s\\pipeline.log", jobW); logW[2047] = 0;
    _snwprintf(plyW, 2048, L"%s\\photo_native.ply", outW); plyW[2047] = 0;
    P3MkdirsW(jobW); P3MkdirsW(outW);
    {
        char* t;
        t = W2U8_Alloc(jobW); if (t) { P3Copy(jobU8, sizeof(jobU8), t); free(t); }
        t = W2U8_Alloc(outW); if (t) { P3Copy(outU8, sizeof(outU8), t); free(t); }
        t = W2U8_Alloc(logW); if (t) { P3Copy(logU8, sizeof(logU8), t); free(t); }
        t = W2U8_Alloc(plyW); if (t) { P3Copy(plyU8, sizeof(plyU8), t); free(t); }
    }
    if (logU8[0]) {
        FILE* lf = fopen(logU8, "wb");
        if (lf) { fprintf(lf, "xizhao on-device photo3d reconstruction (native sfm+mvs+voxel-gaussians)\n"); fclose(lf); }
    }
    if (j->manifest_in[0]) {
        if (P3LoadManifestPhotos(j->manifest_in, &plist, &nplist, err, sizeof(err))) haveManifest = 1;
    }
    if (!haveManifest && j->nphotos > 0) {
        if (P3MaterializePhotos(j, manifestU8, sizeof(manifestU8), &nwritten)) {
            if (P3LoadManifestPhotos(manifestU8, &plist, &nplist, err, sizeof(err))) haveManifest = 1;
        }
    }
    if (!haveManifest && j->photos_dir[0]) {
        if (P3NativeDirPhotos(j->photos_dir, &plist, &nplist)) haveManifest = 1;
        else _snprintf(err, sizeof(err), "照片目录中没有可用照片：%s", j->photos_dir);
    }
    if (!haveManifest && j->reuse_images_dir[0]) {
        if (P3NativeDirPhotos(j->reuse_images_dir, &plist, &nplist)) haveManifest = 1;
    }
    if (!haveManifest || nplist < 3) {
        char msg[700];
        _snprintf(msg, sizeof(msg), "端侧真实重建失败：%s（有效照片 %d 张，至少需要 3 张）",
                  err[0] ? err : "缺少照片输入", nplist);
        msg[sizeof(msg) - 1] = 0;
        for (i = 0; i < nplist; i++) free(plist[i].data);
        free(plist);
        P3JobFailResult(j->job_id, "error", msg, "input", 1, "请通过 photos / photos_dir 提供 10 张以上同一房间不同角度的清晰照片");
        return;
    }
    paths = (const char**)malloc(sizeof(char*) * (size_t)nplist);
    if (!paths) {
        for (i = 0; i < nplist; i++) free(plist[i].data);
        free(plist);
        P3JobFailResult(j->job_id, "error", "照片重建失败：内存不足", "setup", 1, "");
        return;
    }
    for (i = 0; i < nplist; i++) paths[i] = plist[i].data;
    memset(&opts, 0, sizeof(opts));
    opts.quality = j->quality[0] ? j->quality : "fast";
    opts.max_images = j->max_images;
    opts.max_side = j->use_max_side;
    opts.steps = j->steps;
    opts.assumed_height_m = j->assumed_height_m > 0.5 ? j->assumed_height_m : 2.6;
    opts.no_dense = 0;
    opts.max_points = 0;
    {
        if (outU8[0]) _snprintf(cacheU8, sizeof(cacheU8), "%s/sfm_cache.bin", outU8);
        else cacheU8[0] = 0;
        cacheU8[sizeof(cacheU8) - 1] = 0;
        opts.sfm_cache_path = cacheU8[0] ? cacheU8 : NULL;
    }
    opts.align_ref_ply = j->target_ply[0] ? j->target_ply : NULL;
    memset(&nres, 0, sizeof(nres));
    memset(&cb, 0, sizeof(cb));
    cb.job_id = j->job_id;
    cb.log_u8 = logU8;
    cb.hasCancel = 1;
    wcsncpy(cb.cancelW, cancelW, 2047);
    cb.cancelW[2047] = 0;
    P3JobUpdate(j->job_id, "running", "native", 0.03,
                "端侧真实重建管线启动（多尺度特征 + 增量 SfM + 多视图稠密 + 3DGS PLY）…");
    XzP3NativeReconstruct(paths, nplist, outU8, plyU8, &opts, P3NativeLogCb, P3NativeCancelCb, &cb, &nres);
    free(paths); paths = NULL;
    for (i = 0; i < nplist; i++) free(plist[i].data);
    free(plist); plist = NULL;
    if (nres.cancelled) {
        P3JobUpdateResult(j->job_id, "cancelled", "cancelled", 1.0, "任务已取消（端侧重建已中止）",
                          "{\"ok\":false,\"cancelled\":true,\"retryable\":true,\"error\":\"任务已取消\"}");
        return;
    }
    if (!nres.ok) {
        char full[800];
        _snprintf(full, sizeof(full), "端侧真实重建失败：%s", nres.error[0] ? nres.error : "未知错误");
        full[sizeof(full) - 1] = 0;
        P3JobFailResult(j->job_id, "error", full, "native_failed", 1,
                        "端侧真实重建需要同一场景多角度清晰照片；请增加照片数量或提高重叠度后重试");
        {
            char detail[700];
            const char* actor = j->actor[0] ? j->actor : "photo3d";
            _snprintf(detail, sizeof(detail), "job=%s NATIVE_FAILED error=%.300s", j->job_id, nres.error);
            detail[sizeof(detail) - 1] = 0;
            Audit(actor, "SCENE_PHOTO3D_FAIL", "case", j->case_id, detail);
            P3AddCaseEvent(j->case_id, actor, "PHOTO3D_FAIL", detail);
        }
        return;
    }
    P3JobUpdate(j->job_id, "running", "register", 0.96, "端侧重建完成，正在注册模型与实景世界…");
    {
        char model_id[160] = "", model_name[240] = "", model_path[2300] = "", meta[3000] = "";
        double dims[3];
        dims[0] = nres.stats.dims[0] > 0.1 ? nres.stats.dims[0] : 1.0;
        dims[1] = nres.stats.dims[1] > 0.1 ? nres.stats.dims[1] : 2.6;
        dims[2] = nres.stats.dims[2] > 0.1 ? nres.stats.dims[2] : 1.0;
        if (j->model_id[0] && strstr(j->model_id, "photo3dgs")) P3Copy(model_id, sizeof(model_id), j->model_id);
        else {
            _snprintf(model_id, sizeof(model_id), "model_photo3dgs_%s", j->job_id);
            model_id[sizeof(model_id) - 1] = 0;
        }
        _snprintf(model_name, sizeof(model_name), "端侧真实重建·%d视角", nres.stats.images_registered);
        model_name[sizeof(model_name) - 1] = 0;
        {
            cJSON* mj = cJSON_CreateObject();
            char* mjs;
            cJSON_AddStringToObject(mj, "engine", "xizhao-ondevice-photo3d");
            cJSON_AddStringToObject(mj, "method", "rot-sift-lite+global-pose-graph-ba+plane-sweep-mvs+voxel-anisotropic-gaussians(3dgs-ply)");
            cJSON_AddNumberToObject(mj, "aligned", nres.stats.aligned);
            cJSON_AddStringToObject(mj, "job_id", j->job_id);
            cJSON_AddStringToObject(mj, "quality", j->quality[0] ? j->quality : "fast");
            cJSON_AddNumberToObject(mj, "views", nres.stats.images_registered);
            cJSON_AddNumberToObject(mj, "gaussians", nres.stats.gaussians);
            cJSON_AddNumberToObject(mj, "points", nres.stats.gaussians);
            cJSON_AddNumberToObject(mj, "sfm_points", nres.stats.sfm_points);
            cJSON_AddStringToObject(mj, "note", "端侧离线真实重建：多视图 SfM + 平面扫描稠密 + 体素融合高斯点云（真实照片几何与纹理）");
            mjs = cJSON_PrintUnformatted(mj);
            cJSON_Delete(mj);
            if (mjs) { P3Copy(meta, sizeof(meta), mjs); free(mjs); }
        }
        if (!P3RegisterTrainedPly(j->job_id, j->case_id, model_id, model_name, plyU8, dims[0], dims[1], dims[2],
                                  meta, model_path, sizeof(model_path), err, sizeof(err))) {
            char full[700];
            _snprintf(full, sizeof(full), "端侧重建模型注册失败：%s", err[0] ? err : "未知错误");
            full[sizeof(full) - 1] = 0;
            P3JobFailResult(j->job_id, "error", full, "register", 1, "");
            return;
        }
        result = cJSON_CreateObject();
        cJSON_AddBoolToObject(result, "ok", 1);
        cJSON_AddStringToObject(result, "approach", "photo3dgs");
        cJSON_AddStringToObject(result, "engine", "xizhao-ondevice-photo3d");
        cJSON_AddStringToObject(result, "job_id", j->job_id);
        cJSON_AddStringToObject(result, "case_id", j->case_id);
        cJSON_AddStringToObject(result, "title", j->title);
        cJSON_AddStringToObject(result, "mode", "native");
        cJSON_AddStringToObject(result, "status", "done");
        cJSON_AddStringToObject(result, "model_id", model_id);
        cJSON_AddStringToObject(result, "model_name", model_name);
        cJSON_AddStringToObject(result, "model_path", model_path);
        cJSON_AddStringToObject(result, "ply_path", plyU8);
        cJSON_AddStringToObject(result, "input_hash", j->input_hash);
        cJSON_AddStringToObject(result, "operator", j->actor[0] ? j->actor : "admin");
        cJSON_AddStringToObject(result, "log_path", logU8);
        cJSON_AddStringToObject(result, "output_dir", outU8);
        {
            cJSON* st = cJSON_CreateObject();
            cJSON_AddNumberToObject(st, "images_total", nres.stats.images_total);
            cJSON_AddNumberToObject(st, "images_loaded", nres.stats.images_loaded);
            cJSON_AddNumberToObject(st, "images_registered", nres.stats.images_registered);
            cJSON_AddNumberToObject(st, "features_total", nres.stats.features_total);
            cJSON_AddNumberToObject(st, "pairs_tested", nres.stats.pairs_tested);
            cJSON_AddNumberToObject(st, "pairs_valid", nres.stats.pairs_valid);
            cJSON_AddNumberToObject(st, "sfm_points", nres.stats.sfm_points);
            cJSON_AddNumberToObject(st, "dense_views", nres.stats.dense_views);
            cJSON_AddNumberToObject(st, "dense_vertices", nres.stats.dense_vertices);
            cJSON_AddNumberToObject(st, "gaussians", nres.stats.gaussians);
            cJSON_AddNumberToObject(st, "points", nres.stats.gaussians);
            cJSON_AddNumberToObject(st, "aligned", nres.stats.aligned);
            cJSON_AddNumberToObject(st, "elapsed_ms", nres.stats.elapsed_ms);
            cJSON_AddNumberToObject(st, "elapsed_ms_total", (double)(P3NowMs() - t0));
            cJSON_AddNumberToObject(st, "photos_matched", nres.stats.images_registered);
            cJSON_AddNumberToObject(st, "photos_input", nres.stats.images_total);
            cJSON_AddItemToObject(result, "stats", st);
        }
        {
            cJSON* rm = cJSON_CreateObject();
            cJSON* dm = cJSON_CreateArray();
            cJSON_AddItemToArray(dm, cJSON_CreateNumber(dims[0]));
            cJSON_AddItemToArray(dm, cJSON_CreateNumber(dims[1]));
            cJSON_AddItemToArray(dm, cJSON_CreateNumber(dims[2]));
            cJSON_AddItemToObject(rm, "dimensions_3dgs_m", dm);
            cJSON_AddStringToObject(rm, "dimensions_source", "native_scale_estimate");
            cJSON_AddItemToObject(result, "room", rm);
        }
        {
            cJSON* mo = cJSON_CreateObject();
            cJSON* da = cJSON_CreateArray();
            cJSON_AddStringToObject(mo, "id", model_id);
            cJSON_AddStringToObject(mo, "name", model_name);
            cJSON_AddStringToObject(mo, "path", model_path);
            cJSON_AddStringToObject(mo, "ply_path", model_path);
            cJSON_AddNumberToObject(mo, "gaussians", nres.stats.gaussians);
            cJSON_AddNumberToObject(mo, "points", nres.stats.gaussians);
            cJSON_AddNumberToObject(mo, "views", nres.stats.images_registered);
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[0]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[1]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[2]));
            cJSON_AddItemToObject(mo, "dims_m", da);
            cJSON_AddItemToObject(result, "model", mo);
        }
        {
            cJSON* al = cJSON_CreateObject();
            cJSON_AddStringToObject(al, "method", nres.stats.aligned ? "native-similarity-icp-to-scan" : "native-up-scale-normalize");
            cJSON_AddNumberToObject(al, "scale_m", nres.stats.scale_m);
            cJSON_AddNumberToObject(al, "aligned", nres.stats.aligned);
            cJSON_AddStringToObject(al, "note", nres.stats.aligned
                ? "端侧重建自动估计重力/朝向，并与案件参考 3DGS 扫描做相似变换 ICP 对齐（仅 yaw+平移，尺度按稳健高度比）"
                : "端侧重建自动估计重力方向与水平朝向，并按房间高度估计米制尺度（未与扫描对齐或参考扫描不可用）");
            cJSON_AddItemToObject(result, "alignment", al);
        }
        {
            char wid[160] = "", created[160] = "", amsg[320] = "";
            int applied = 0;
            if (j->apply) {
                if (P3ApplyTrainedWorld(j->job_id, j->case_id, j->title, model_id, model_name, j->world_id, j->create_world,
                                        wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
                    applied = 1;
                    cJSON_AddStringToObject(result, "applied_world_id", wid);
                    cJSON_AddBoolToObject(result, "applied", 1);
                    if (created[0]) cJSON_AddStringToObject(result, "created_world_id", created);
                    cJSON_AddStringToObject(result, "apply_message", amsg);
                } else {
                    cJSON_AddStringToObject(result, "apply_error", amsg[0] ? amsg : "挂载实景世界失败");
                }
            }
            {
                char detail[900];
                const char* actor = j->actor[0] ? j->actor : "photo3d";
                _snprintf(detail, sizeof(detail), "job=%s NATIVE views=%d gaussians=%d sfmpts=%d dims=%.2fx%.2fx%.2f elapsed=%.1fs%s",
                          j->job_id, nres.stats.images_registered, nres.stats.gaussians, nres.stats.sfm_points,
                          dims[0], dims[1], dims[2], (P3NowMs() - t0) / 1000.0, applied ? " 已挂载实景世界" : "");
                detail[sizeof(detail) - 1] = 0;
                Audit(actor, "SCENE_PHOTO3D_TRAIN", "case", j->case_id, detail);
                P3AddCaseEvent(j->case_id, actor, "PHOTO3D_TRAIN", detail);
            }
            {
                char message[520], *rjs;
                _snprintf(message, sizeof(message), "端侧真实重建完成：%d/%d 视角 / %d 高斯点，耗时 %.1fs%s",
                          nres.stats.images_registered, nres.stats.images_total, nres.stats.gaussians,
                          (P3NowMs() - t0) / 1000.0, applied ? "（已挂载实景世界）" : "");
                message[sizeof(message) - 1] = 0;
                rjs = cJSON_PrintUnformatted(result);
                P3JobUpdateResult(j->job_id, "done", "done", 1.0, message, rjs ? rjs : "");
                free(rjs);
            }
        }
        cJSON_Delete(result);
        result = NULL;
    }
}


static void P3RunJob(void* pv) {
    P3Job* j = (P3Job*)pv;
    double t0 = P3NowMs();
    if (!j) return;
    if (!strcmp(j->mode, "native")) P3RunNative(j, t0);
    else if (!strcmp(j->mode, "train")) P3RunTrainLocal(j, t0);
    else if (!strcmp(j->mode, "remote_train")) P3RunRemoteTrain(j, t0);
    else if (!strcmp(j->mode, "remote")) P3RunRemote(j, t0);
    else P3RunLocal(j, t0);
    P3JobFree(j);
}
/* ================= 动作处理 ================= */
static void P3ResolveCase(const char* in, char* out, int cap) {
    const char* ps[1];
    char* r;
    if (out && cap > 0) out[0] = 0;
    if (in && in[0]) {
        ps[0] = in;
        r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", ps, 1);
        if (r && r[0]) { P3Copy(out, (size_t)cap, r); free(r); return; }
        free(r);
        P3Copy(out, (size_t)cap, in);
        return;
    }
    r = DbScalar("SELECT id FROM cases ORDER BY COALESCE(created_at,'') DESC LIMIT 1", NULL, 0);
    if (r && r[0]) { P3Copy(out, (size_t)cap, r); free(r); return; }
    free(r);
}
static void P3DefaultPeer(char* out, int cap) {
    char v[256] = "";
    AiGetSetting("photo3d_peer", v, sizeof(v));
    if (v[0]) P3Copy(out, (size_t)cap, v);
    else P3Copy(out, (size_t)cap, "http://192.168.200.18:8766");
}

/* ---------- 任务指纹 / 防重复 / 缓存复用 / 清单照片加载（智能升级） ---------- */
static void P3ComputePhotoHash(P3PhotoIn* photos, int n, const char* photos_dir, const char* quality,
                               int max_images, int steps, int width, int height, int cap_max,
                               const char* target_model_id, char out[66]) {
    char buf[8192];
    size_t used = 0;
    int i;
    buf[0] = 0;
    for (i = 0; i < n && used < sizeof(buf) - 256; i++) {
        P3PhotoIn* ph = &photos[i];
        int len = ph->data ? (int)strlen(ph->data) : 0;
        int w = _snprintf(buf + used, sizeof(buf) - used, "%s:%d:%d:%d;",
                          ph->name[0] ? ph->name : "p", ph->kind, len, ph->w * 10000 + ph->h);
        if (w < 0) break;
        used += (size_t)w;
        if (used >= sizeof(buf)) { used = sizeof(buf) - 1; break; }
    }
    _snprintf(buf + used, sizeof(buf) - used, "|dir=%s|q=%s|mi=%d|st=%d|wh=%dx%d|cm=%d|tm=%s",
              photos_dir ? photos_dir : "", quality ? quality : "", max_images, steps, width, height, cap_max,
              target_model_id ? target_model_id : "");
    buf[sizeof(buf) - 1] = 0;
    Sha256Hex(buf, out);
}

/* 读取 inputs.json 清单为 P3PhotoIn(kind=2 本地路径) 列表；返回数量 */
static int P3LoadManifestPhotos(const char* manifest_path, P3PhotoIn** outList, int* outN, char* err, int ecap) {
    wchar_t* mw;
    int len = 0;
    char* txt;
    cJSON* root, *arr;
    int n, i, cnt = 0;
    P3PhotoIn* list;
    if (outList) *outList = NULL;
    if (outN) *outN = 0;
    if (!manifest_path || !manifest_path[0]) return 0;
    mw = (wchar_t*)U82W_Alloc(manifest_path);
    if (!mw || !P3ExistsFileW(mw)) { if (mw) free(mw); if (err) _snprintf(err, (size_t)ecap, "复用清单不存在：%s", manifest_path ? manifest_path : ""); return 0; }
    free(mw);
    txt = P3ReadTextU8(manifest_path, 8 * 1024 * 1024, &len);
    if (!txt) { if (err) _snprintf(err, (size_t)ecap, "读取复用清单失败"); return 0; }
    root = cJSON_ParseWithLength(txt, (size_t)len);
    free(txt);
    if (!root) { if (err) _snprintf(err, (size_t)ecap, "复用清单 JSON 无法解析"); return 0; }
    arr = cJSON_GetObjectItemCaseSensitive(root, "photos");
    if (!arr || !cJSON_IsArray(arr)) { cJSON_Delete(root); if (err) _snprintf(err, (size_t)ecap, "复用清单缺少 photos"); return 0; }
    n = cJSON_GetArraySize(arr);
    if (n > P3_MAX_PHOTOS) n = P3_MAX_PHOTOS;
    list = (P3PhotoIn*)calloc((size_t)(n > 0 ? n : 1), sizeof(P3PhotoIn));
    if (!list) { cJSON_Delete(root); if (err) _snprintf(err, (size_t)ecap, "内存不足"); return 0; }
    for (i = 0; i < n; i++) {
        cJSON* it = cJSON_GetArrayItem(arr, i);
        const char* nm = P3JStr(it, "name");
        const char* p = P3JStr(it, "path");
        wchar_t* pw;
        if (!p[0]) continue;
        pw = (wchar_t*)U82W_Alloc(p);
        if (!pw || !P3ExistsFileW(pw)) { if (pw) free(pw); continue; }
        free(pw);
        list[cnt].kind = 2;
        P3Copy(list[cnt].name, sizeof(list[cnt].name), nm[0] ? nm : P3BaseName(p));
        list[cnt].data = _strdup(p);
        if (!list[cnt].data) continue;
        cnt++;
    }
    cJSON_Delete(root);
    if (cnt < 1) { free(list); if (err) _snprintf(err, (size_t)ecap, "复用清单中的照片文件均不存在"); return 0; }
    if (outList) *outList = list;
    if (outN) *outN = cnt;
    return cnt;
}

/* 查找运行中的同类任务：同指纹返回其 job_id；train_only 时任意运行中训练任务都算冲突。返回 1 命中 */
static int P3FindRunningJob(const char* case_id, const char* input_hash, int train_only, int same_hash_only,
                            char* out_id, int cap, char* out_mode, int mcap) {
    sqlite3_stmt* st = NULL;
    int found = 0;
    if (out_id && cap) out_id[0] = 0;
    if (out_mode && mcap) out_mode[0] = 0;
    P3EnsureTables();
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(mode,''),COALESCE(input_hash,''),COALESCE(case_id,'') FROM photo3d_jobs "
                                    "WHERE status='running' ORDER BY created_at DESC LIMIT 20", -1, &st, NULL) == SQLITE_OK) {
        while (S.step(st) == SQLITE_ROW) {
            const char* id = P3Txt(st, 0);
            const char* md = P3Txt(st, 1);
            const char* ih = P3Txt(st, 2);
            const char* cid = P3Txt(st, 3);
            int is_train = (!strcmp(md, "train") || !strcmp(md, "remote_train") || !strcmp(md, "native"));
            if (train_only && !is_train) continue;
            if (same_hash_only) {
                if (!strcmp(cid, case_id ? case_id : "") && input_hash && input_hash[0] && !strcmp(ih, input_hash)) {
                    found = 1;
                    if (out_id) P3Copy(out_id, (size_t)cap, id);
                    if (out_mode) P3Copy(out_mode, (size_t)mcap, md);
                    break;
                }
            } else {
                if ((!train_only || is_train) && !strcmp(cid, case_id ? case_id : "")) {
                    found = 1;
                    if (out_id) P3Copy(out_id, (size_t)cap, id);
                    if (out_mode) P3Copy(out_mode, (size_t)mcap, md);
                    break;
                }
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    return found;
}

/* 查找同案件/同指纹已完成训练任务，返回可复用的 images / sparse_txt / train 目录 */
static int P3FindCacheJob(const char* case_id, const char* input_hash, const char* quality,
                          const char* exclude_job, char* out_job, int jcap,
                          char* img_dir, int icap, char* sparse_dir, int scap, char* train_dir, int tcap) {
    sqlite3_stmt* st = NULL;
    char ids[8][64];
    int nids = 0, i, hit = 0;
    if (out_job && jcap) out_job[0] = 0;
    if (img_dir && icap) img_dir[0] = 0;
    if (sparse_dir && scap) sparse_dir[0] = 0;
    if (train_dir && tcap) train_dir[0] = 0;
    if (!input_hash || !input_hash[0]) return 0;
    P3EnsureTables();
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT id FROM photo3d_jobs WHERE case_id=? AND status IN ('done','failed','cancelled') "
                                    "AND mode IN ('train','remote_train','realign') AND COALESCE(input_hash,'')=? "
                                    "ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 8", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, case_id ? case_id : "", -1, SQLITE_TRANSIENT);
        S.bind_text(st, 2, input_hash, -1, SQLITE_TRANSIENT);
        while (S.step(st) == SQLITE_ROW && nids < 8) {
            const char* id = P3Txt(st, 0);
            if (id && id[0] && (!exclude_job || strcmp(id, exclude_job))) {
                P3Copy(ids[nids], sizeof(ids[nids]), id);
                nids++;
            }
        }
        S.finalize(st);
    }
    DbUnlock();
    for (i = 0; i < nids && !hit; i++) {
        wchar_t jobW[2048], wimg[2048], wsp[2048], wtr[2048], wmeta[2048], wck[2048];
        char* u;
        char qv[24] = "";
        char* rjs;
        const char* ps1[1];
        if (!P3JobDirW(ids[i], jobW, 2048)) continue;
        _snwprintf(wimg, 2048, L"%s\\out\\work\\images", jobW); wimg[2047] = 0;
        _snwprintf(wsp, 2048, L"%s\\out\\work\\sparse_txt", jobW); wsp[2047] = 0;
        _snwprintf(wtr, 2048, L"%s\\out\\train", jobW); wtr[2047] = 0;
        _snwprintf(wmeta, 2048, L"%s\\out\\train\\train_meta.json", jobW); wmeta[2047] = 0;
        _snwprintf(wck, 2048, L"%s\\out\\train\\ckpt_final.pt", jobW); wck[2047] = 0;
        if (!P3ExistsDirW(wimg)) continue;
        if (!P3ExistsDirW(wsp)) continue;
        if (out_job && jcap) P3Copy(out_job, (size_t)jcap, ids[i]);
        u = W2U8_Alloc(wimg); if (u) { if (img_dir && icap) P3Copy(img_dir, (size_t)icap, u); free(u); }
        u = W2U8_Alloc(wsp); if (u) { if (sparse_dir && scap) P3Copy(sparse_dir, (size_t)scap, u); free(u); }
        if (P3ExistsFileW(wmeta) && P3ExistsFileW(wck)) {
            /* 仅同质量档复用训练结果，避免高低档参数错用；优先 result/params 记录，缺失时按 train_meta 实际参数核对 */
            int qok = 0;
            ps1[0] = ids[i];
            rjs = DbScalar("SELECT COALESCE(result_json,''), COALESCE(params_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps1, 1);
            if (rjs && rjs[0]) {
                cJSON* r = cJSON_Parse(rjs);
                if (r && cJSON_IsObject(r)) {
                    P3Copy(qv, sizeof(qv), P3JStr(r, "quality"));
                    if (!qv[0]) {
                        cJSON* p = P3Item(r, "params");
                        if (p && cJSON_IsObject(p)) P3Copy(qv, sizeof(qv), P3JStr(p, "quality"));
                    }
                }
                if (r) cJSON_Delete(r);
            }
            free(rjs);
            if (qv[0] && quality && !strcmp(qv, quality)) qok = 1;
            if (!qok && quality && quality[0]) {
                /* 用 train_meta.json 的实际训练参数核对质量档（结果 JSON 可能因进程中断未落库） */
                char* mu8 = W2U8_Alloc(wmeta);
                int mlen = 0;
                char* mtxt = mu8 ? P3ReadTextU8(mu8, 256 * 1024, &mlen) : NULL;
                if (mu8) free(mu8);
                if (mtxt) {
                    cJSON* m = cJSON_ParseWithLength(mtxt, (size_t)mlen);
                    free(mtxt);
                    if (m && cJSON_IsObject(m)) {
                        static const struct { const char* k; int steps, w, h, cap; } QT[3] = {
                            { "fast", 6000, 960, 720, 200000 },
                            { "standard", 18000, 1280, 960, 450000 },
                            { "high", 30000, 1440, 1080, 500000 },
                        };
                        int qi;
                        for (qi = 0; qi < 3; qi++) {
                            if (!strcmp(quality, QT[qi].k) &&
                                (int)P3JNum(m, "steps", 0) == QT[qi].steps &&
                                (int)P3JNum(m, "width", 0) == QT[qi].w &&
                                (int)P3JNum(m, "height", 0) == QT[qi].h &&
                                (int)P3JNum(m, "cap_max", 0) == QT[qi].cap) { qok = 1; break; }
                        }
                    }
                    if (m) cJSON_Delete(m);
                }
            }
            if (qok) {
                u = W2U8_Alloc(wtr); if (u) { if (train_dir && tcap) P3Copy(train_dir, (size_t)tcap, u); free(u); }
            }
        }
        hit = 1;
    }
    return hit;
}

/* scene.photo3d.train：通用真实 3DGS 训练入口（桌面启动 Python 管线；鸿蒙自动转远程协同桌面训练） */
static char* P3HandleTrain(cJSON* args, const char* user) {
    char cid[160] = "", jid[64] = "", jmode[24] = "", err[400] = "";
    P3Job* j = NULL;
    cJSON* pa, *resp;
    P3PhotoIn* photos = NULL;
    int np = 0, i;
    const char* photos_dir;
    P3EnsureTables();
    P3ResolveCase(P3JStr3(args, "case_id", "caseId", NULL), cid, sizeof(cid));
    if (!cid[0]) return P3Fail("缺少 case_id（且数据库中没有案件）");
    pa = P3Item(args, "photos");
    if (pa && cJSON_IsArray(pa) && cJSON_GetArraySize(pa) > 0) {
        if (!P3ParsePhotoList(pa, &photos, &np, err, sizeof(err))) {
            photos = NULL; np = 0;
        }
    }
    photos_dir = P3JStr3(args, "photos_dir", "photosDir", "photosPath");
    if (np == 0) {
        const char* mf = P3JStr3(args, "manifest", "photos_json", "photosJson");
        if (mf && mf[0]) {
            if (!P3LoadManifestPhotos(mf, &photos, &np, err, sizeof(err))) {
                photos = NULL; np = 0;
            }
        }
    }
    if (np == 0 && (!photos_dir || !photos_dir[0]) &&
        !P3JStr3(args, "reuse_images_dir", "reuseImagesDir", NULL)[0]) {
        free(photos);
        return P3Fail(err[0] ? err : "缺少训练照片：请提供 photos（原图 dataURL/案件资产/路径）、manifest 清单或 photos_dir 照片目录");
    }
    j = (P3Job*)calloc(1, sizeof(P3Job));
    if (!j) {
        for (i = 0; i < np; i++) free(photos[i].data);
        free(photos);
        return P3Fail("内存不足");
    }
    NewId("p3t", j->job_id, sizeof(j->job_id));
    P3Copy(j->case_id, sizeof(j->case_id), cid);
    P3Copy(j->actor, sizeof(j->actor), user && user[0] ? user : "admin");
    j->photos = photos;
    j->nphotos = np;
    if (photos_dir[0]) P3Copy(j->photos_dir, sizeof(j->photos_dir), photos_dir);
    {
        const char* q = P3JStr3(args, "quality", "quality_level", NULL);
        if (!q[0]) q = "standard";
        if (strcmp(q, "fast") && strcmp(q, "standard") && strcmp(q, "high")) q = "standard";
        P3Copy(j->quality, sizeof(j->quality), q);
    }
    j->steps = (int)P3Clamp(P3JNum(args, "steps", 0), 0, 100000);
    j->width = (int)P3Clamp(P3JNum(args, "width", 0), 0, 4096);
    j->height = (int)P3Clamp(P3JNum(args, "height", 0), 0, 4096);
    j->cap_max = (int)P3Clamp(P3JNum(args, "cap_max", P3JNum(args, "capMax", 0)), 0, 900000);
    j->max_images = (int)P3Clamp(P3JNum(args, "max_images", P3JNum(args, "maxImages", P3JNum(args, "max_views", 0))), 0, 1000);
    j->use_video_frames = P3JBool(args, "use_video_frames", P3JBool(args, "useVideoFrames", 0));
    j->frames_per_video = (int)P3Clamp(P3JNum(args, "frames_per_video", 0), 0, 12);
    j->use_max_side = (int)P3Clamp(P3JNum(args, "max_side", P3JNum(args, "maxSide", 0)), 0, 4096);
    j->resume = P3JBool(args, "resume", 0);
    j->no_icp = P3JBool(args, "no_icp", P3JBool(args, "noIcp", 0));
    j->assumed_height_m = P3Clamp(P3JNum(args, "assumed_height_m", P3JNum(args, "assumedHeightM", 2.6)), 1.0, 10.0);
    j->timeout_s = P3JNum(args, "timeout_s", P3JNum(args, "timeoutS", 0));
    if (j->timeout_s <= 0) {
        j->timeout_s = !strcmp(j->quality, "fast") ? 1800.0 : (!strcmp(j->quality, "high") ? 10800.0 : 7200.0);
    }
    if (j->timeout_s < 30) j->timeout_s = 30;
    if (j->timeout_s > 86400) j->timeout_s = 86400;
    /* 智能选帧/质量检测参数 */
    j->drop_low_quality = P3JBool(args, "drop_low_quality", P3JBool(args, "dropLowQuality", 0));
    j->min_sharpness = P3Clamp(P3JNum(args, "min_sharpness", P3JNum(args, "minSharpness", 20.0)), 0.0, 1000.0);
    {
        const char* sm = P3JStr3(args, "select_mode", "selectMode", NULL);
        if (sm && !strcmp(sm, "uniform")) P3Copy(j->select_mode, sizeof(j->select_mode), "uniform");
        else P3Copy(j->select_mode, sizeof(j->select_mode), "auto");
    }
    {
        const char* mf = P3JStr3(args, "manifest", "photos_json", "photosJson");
        if (mf && mf[0]) P3Copy(j->manifest_in, sizeof(j->manifest_in), mf);
    }
    P3Copy(j->target_model_id, sizeof(j->target_model_id), P3JStr3(args, "target_model_id", "targetModelId", NULL));
    P3Copy(j->target_ply, sizeof(j->target_ply), P3JStr3(args, "target_ply", "targetPly", NULL));
    {
        int auto_target = P3JBool(args, "auto_target", P3JBool(args, "autoTarget", 1));
        int no_target = P3JBool(args, "no_target", P3JBool(args, "noTarget", 0));
        j->auto_target = auto_target && !no_target;
        if (j->target_model_id[0] && !j->target_ply[0]) {
            const char* ps[1];
            char* mp;
            ps[0] = j->target_model_id;
            mp = DbScalar("SELECT COALESCE(model_path,'') FROM scene_models WHERE id=? LIMIT 1", ps, 1);
            if (mp && mp[0]) P3Copy(j->target_ply, sizeof(j->target_ply), mp);
            free(mp);
        }
        if (!j->target_ply[0] && auto_target && !no_target) {
            char tmid[128] = "", tply[1024] = "";
            if (P3PickDefaultTarget(cid, tmid, sizeof(tmid), tply, sizeof(tply))) {
                if (!j->target_model_id[0]) P3Copy(j->target_model_id, sizeof(j->target_model_id), tmid);
                P3Copy(j->target_ply, sizeof(j->target_ply), tply);
            }
        }
    }
    P3Copy(j->reuse_sparse_dir, sizeof(j->reuse_sparse_dir), P3JStr3(args, "reuse_sparse_dir", "reuseSparseDir", NULL));
    P3Copy(j->reuse_train_dir, sizeof(j->reuse_train_dir), P3JStr3(args, "reuse_train_dir", "reuseTrainDir", NULL));
    P3Copy(j->reuse_images_dir, sizeof(j->reuse_images_dir), P3JStr3(args, "reuse_images_dir", "reuseImagesDir", NULL));
    P3Copy(j->script, sizeof(j->script), P3JStr3(args, "script", "pipeline_script", NULL));
    P3Copy(j->venv_python, sizeof(j->venv_python), P3JStr3(args, "venv_python", "venvPython", P3JStr(args, "python_exe")));
    P3Copy(j->colmap_exe, sizeof(j->colmap_exe), P3JStr3(args, "colmap_exe", "colmapExe", NULL));
    j->apply = P3JBool(args, "apply", 1);
    j->create_world = P3JBool(args, "create_world", P3JBool(args, "createWorld", 1));
    P3Copy(j->world_id, sizeof(j->world_id), P3JStr3(args, "world_id", "worldId", "world"));
    {
        const char* mid = P3JStr3(args, "model_id", "modelId", NULL);
        if (mid[0]) P3Copy(j->model_id, sizeof(j->model_id), mid);
    }
    {
        const char* t = P3JStr(args, "title");
        if (t[0]) P3Copy(j->title, sizeof(j->title), t);
        else P3BuildDefaultTitle(j);
    }
    {
        const char* peer = P3JStr3(args, "desktop_url", "peer", "server");
        if (peer[0]) P3Copy(j->peer, sizeof(j->peer), peer);
        else P3DefaultPeer(j->peer, sizeof(j->peer));
    }
    {
        const char* margs_mode = P3JStr3(args, "mode", "engine", NULL);
        const char* margs_method = P3JStr3(args, "method", "recon_method", "backend");
        int want_native = (!strcmp(margs_mode, "native") || !strcmp(margs_mode, "ondevice") ||
                           !strcmp(margs_method, "native") || !strcmp(margs_method, "ondevice"));
        int want_remote = (!strcmp(margs_mode, "remote") || !strcmp(margs_method, "photo3dgs") || !strcmp(margs_method, "remote"));
#ifdef XIZHAO_OHOS
        if (want_remote && !want_native) P3Copy(j->mode, sizeof(j->mode), "remote_train");
        else P3Copy(j->mode, sizeof(j->mode), "native");
#else
        if (want_native) P3Copy(j->mode, sizeof(j->mode), "native");
        else if (want_remote && P3JStr3(args, "desktop_url", "peer", "server")[0]) P3Copy(j->mode, sizeof(j->mode), "remote_train");
        else P3Copy(j->mode, sizeof(j->mode), "train");
#endif
    }
    /* 输入指纹（重试时沿用旧指纹，便于缓存命中） */
    {
        const char* ih_in = P3JStr3(args, "input_hash", "inputHash", NULL);
        if (ih_in && strlen(ih_in) == 64) P3Copy(j->input_hash, sizeof(j->input_hash), ih_in);
        else P3ComputePhotoHash(j->photos, j->nphotos, j->photos_dir, j->quality, j->max_images,
                                j->steps, j->width, j->height, j->cap_max, j->target_model_id, j->input_hash);
    }
    /* 防重复：相同输入正在运行 → 直接返回该任务；已有其他训练任务运行中 → 明确拒绝 */
    {
        char runId[64] = "", runMode[24] = "";
        if (P3FindRunningJob(j->case_id, j->input_hash, 1, 1, runId, sizeof(runId), runMode, sizeof(runMode))) {
            P3JobFree(j);
            resp = cJSON_CreateObject();
            cJSON_AddBoolToObject(resp, "ok", 1);
            cJSON_AddBoolToObject(resp, "duplicate", 1);
            cJSON_AddStringToObject(resp, "job_id", runId);
            cJSON_AddStringToObject(resp, "status", "running");
            cJSON_AddStringToObject(resp, "message", "相同照片与参数的重建任务已在运行中，已复用该任务（不重复提交）");
            return P3Print(resp);
        }
        if (P3FindRunningJob(j->case_id, j->input_hash, 1, 0, runId, sizeof(runId), runMode, sizeof(runMode))) {
            char em[300];
            _snprintf(em, sizeof(em), "已有照片重建训练任务运行中（任务 %s），请等待完成或取消后再提交（避免 6GB 显存冲突）", runId);
            em[sizeof(em) - 1] = 0;
            P3JobFree(j);
            return P3Fail(em);
        }
    }
    /* 自动复用同案件同指纹的历史缓存（图片/SfM/同质量训练结果），失败时回退完整重建 */
    {
        const char* co = P3JStr3(args, "cache_of", "cacheOf", NULL);
        if (co[0]) P3Copy(j->cache_of, sizeof(j->cache_of), co);
    }
    {
        int reuse_cache = P3JBool(args, "reuse_cache", P3JBool(args, "reuseCache", 1));
#ifndef XIZHAO_OHOS
        if (reuse_cache && !strcmp(j->mode, "train") &&
            !j->reuse_images_dir[0] && !j->reuse_sparse_dir[0] && !j->reuse_train_dir[0]) {
            char oldJob[64] = "", cimg[1024] = "", csp[1024] = "", ctr[1024] = "";
            if (P3FindCacheJob(j->case_id, j->input_hash, j->quality, j->job_id, oldJob, sizeof(oldJob),
                               cimg, sizeof(cimg), csp, sizeof(csp), ctr, sizeof(ctr))) {
                if (cimg[0]) P3Copy(j->reuse_images_dir, sizeof(j->reuse_images_dir), cimg);
                if (csp[0]) P3Copy(j->reuse_sparse_dir, sizeof(j->reuse_sparse_dir), csp);
                if (ctr[0]) P3Copy(j->reuse_train_dir, sizeof(j->reuse_train_dir), ctr);
                P3Copy(j->cache_of, sizeof(j->cache_of), oldJob);
            }
        }
#endif
    }
    /* 参数快照（详情/重跑/追溯） */
    {
        cJSON* pj = cJSON_CreateObject();
        char* pjs = NULL;
        cJSON_AddStringToObject(pj, "case_id", j->case_id);
        cJSON_AddStringToObject(pj, "mode", j->mode);
        cJSON_AddStringToObject(pj, "title", j->title);
        cJSON_AddStringToObject(pj, "quality", j->quality);
        cJSON_AddNumberToObject(pj, "steps", j->steps);
        cJSON_AddNumberToObject(pj, "width", j->width);
        cJSON_AddNumberToObject(pj, "height", j->height);
        cJSON_AddNumberToObject(pj, "cap_max", j->cap_max);
        cJSON_AddNumberToObject(pj, "max_images", j->max_images);
        cJSON_AddNumberToObject(pj, "max_side", j->use_max_side);
        cJSON_AddBoolToObject(pj, "use_video_frames", j->use_video_frames);
        cJSON_AddNumberToObject(pj, "frames_per_video", j->frames_per_video);
        cJSON_AddBoolToObject(pj, "drop_low_quality", j->drop_low_quality);
        cJSON_AddNumberToObject(pj, "min_sharpness", j->min_sharpness);
        cJSON_AddStringToObject(pj, "select_mode", j->select_mode[0] ? j->select_mode : "auto");
        cJSON_AddBoolToObject(pj, "resume", j->resume);
        cJSON_AddBoolToObject(pj, "no_icp", j->no_icp);
        cJSON_AddNumberToObject(pj, "assumed_height_m", j->assumed_height_m);
        cJSON_AddNumberToObject(pj, "timeout_s", j->timeout_s);
        cJSON_AddStringToObject(pj, "target_model_id", j->target_model_id);
        cJSON_AddStringToObject(pj, "target_ply", j->target_ply);
        cJSON_AddBoolToObject(pj, "auto_target", j->auto_target);
        cJSON_AddBoolToObject(pj, "apply", j->apply);
        cJSON_AddBoolToObject(pj, "create_world", j->create_world);
        cJSON_AddStringToObject(pj, "world_id", j->world_id);
        cJSON_AddStringToObject(pj, "photos_dir", j->photos_dir);
        cJSON_AddStringToObject(pj, "manifest", j->manifest_in);
        cJSON_AddStringToObject(pj, "peer", j->peer);
        cJSON_AddBoolToObject(pj, "use_video_frames", j->use_video_frames);
        cJSON_AddStringToObject(pj, "input_hash", j->input_hash);
        cJSON_AddStringToObject(pj, "cache_of", j->cache_of);
        cJSON_AddStringToObject(pj, "actor", j->actor);
        cJSON_AddNumberToObject(pj, "photos_count", j->nphotos);
        pjs = cJSON_PrintUnformatted(pj);
        cJSON_Delete(pj);
        if (pjs) { P3Copy(j->params_extra, sizeof(j->params_extra), pjs); free(pjs); }
    }
    P3Copy(jid, sizeof(jid), j->job_id);
    P3Copy(jmode, sizeof(jmode), j->mode);
    if (!P3JobInsertEx(j->job_id, j->case_id, j->mode, j->title, j->params_extra, j->actor, j->input_hash,
                       "train", j->cache_of)) { P3JobFree(j); return P3Fail("创建训练任务失败（数据库写入失败）"); }
    P3Spawn(j);
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", jid);
    cJSON_AddStringToObject(resp, "model_id", jid);
    cJSON_AddStringToObject(resp, "status", "running");
    cJSON_AddStringToObject(resp, "mode", jmode);
    cJSON_AddStringToObject(resp, "quality", j->quality);
    cJSON_AddStringToObject(resp, "input_hash", j->input_hash);
    if (j->cache_of[0]) cJSON_AddStringToObject(resp, "cache_of", j->cache_of);
    cJSON_AddStringToObject(resp, "message", !strcmp(jmode, "remote_train")
                            ? "协同真实 3DGS 训练任务已提交（转发桌面端 COLMAP+gsplat 计算，完成后拉回模型）"
                            : (!strcmp(jmode, "native")
                               ? "端侧真实重建任务已启动（本机离线：多视图 SfM + 平面扫描稠密 + 体素高斯 3DGS PLY，不依赖桌面）"
                               : (j->cache_of[0] ? "已命中同输入历史缓存，启动快速复用重建（复用图片/SfM/训练缓存）"
                                                 : "通用照片 3DGS 训练任务已启动（COLMAP SfM + gsplat 训练 + 自动对齐导出）")));
    return P3Print(resp);
}

static char* P3HandleReconstruct(cJSON* args, const char* user) {
    char cid[160] = "", jid[64] = "", jmode[24] = "", err[400] = "";
    P3Job* j = NULL;
    cJSON* resp;
    P3PhotoIn* photos = NULL;
    int np = 0, i;
    const char* margs_mode;
    const char* method;
    margs_mode = args ? P3JStr3(args, "mode", "engine", NULL) : "";
    method = args ? P3JStr3(args, "method", "recon_method", "backend") : "";
    if (args && (P3JBool(args, "train", 0) || !strcmp(margs_mode, "train") || !strcmp(margs_mode, "photo3dgs") ||
                 !strcmp(margs_mode, "native") || !strcmp(margs_mode, "ondevice") ||
                 !strcmp(method, "photo3dgs") || !strcmp(method, "train") || !strcmp(method, "3dgs") ||
                 !strcmp(method, "photo3dgs_train") || !strcmp(method, "native") || !strcmp(method, "ondevice"))) {
        return P3HandleTrain(args, user);
    }
    P3EnsureTables();
    P3ResolveCase(P3JStr3(args, "case_id", "caseId", NULL), cid, sizeof(cid));
    if (!cid[0]) return P3Fail("缺少 case_id（且数据库中没有案件）");
    if (!P3ParsePhotoList(P3Item(args, "photos"), &photos, &np, err, sizeof(err))) return P3Fail(err);
    j = (P3Job*)calloc(1, sizeof(P3Job));
    if (!j) {
        for (i = 0; i < np; i++) free(photos[i].data);
        free(photos);
        return P3Fail("内存不足");
    }
    NewId("p3d", j->job_id, sizeof(j->job_id));
    P3Copy(j->case_id, sizeof(j->case_id), cid);
    P3Copy(j->actor, sizeof(j->actor), user && user[0] ? user : "admin");
    j->photos = photos;
    j->nphotos = np;
    {
        const char* mode = P3JStr3(args, "mode", "engine", NULL);
        if (strcmp(mode, "remote") != 0) mode = "local";
        P3Copy(j->mode, sizeof(j->mode), mode);
    }
    j->tex_w = (int)P3Clamp(P3JNum(args, "tex_w", 512), 128, 1024);
    j->tex_h = (int)P3Clamp(P3JNum(args, "tex_h", 384), 96, 768);
    j->max_side = (int)P3Clamp(P3JNum(args, "max_side", 480), 96, 1600);
    j->apply = P3JBool(args, "apply", 1);
    j->create_world = P3JBool(args, "create_world", 1);
    P3Copy(j->world_id, sizeof(j->world_id), P3JStr3(args, "world_id", "worldId", "world"));
    {
        const char* mid = P3JStr3(args, "model_id", "modelId", NULL);
        if (mid[0]) P3Copy(j->model_id, sizeof(j->model_id), mid);
        else {
            const char* ps[1];
            char* r;
            ps[0] = cid;
            r = DbScalar("SELECT id FROM scene_models WHERE case_id=? AND id NOT LIKE '%photo3dgs%' ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", ps, 1);
            if (r && r[0]) P3Copy(j->model_id, sizeof(j->model_id), r);
            free(r);
        }
    }
    {
        const char* t = P3JStr(args, "title");
        if (t[0]) P3Copy(j->title, sizeof(j->title), t);
        else {
            const char* ps[1];
            char* ct;
            ps[0] = cid;
            ct = DbScalar("SELECT COALESCE(title,'') FROM cases WHERE id=? LIMIT 1", ps, 1);
            if (ct && ct[0]) _snprintf(j->title, sizeof(j->title), "%s · 照片真实重建", ct);
            else P3Copy(j->title, sizeof(j->title), "照片真实重建现场");
            j->title[sizeof(j->title) - 1] = 0;
            free(ct);
        }
    }
    {
        const char* peer = P3JStr3(args, "desktop_url", "peer", "server");
        if (peer[0]) P3Copy(j->peer, sizeof(j->peer), peer);
        else P3DefaultPeer(j->peer, sizeof(j->peer));
    }
    {
        cJSON* pj = P3Item(args, "poses");
        if (pj) {
            if (cJSON_IsObject(pj)) j->poses_inline = cJSON_PrintUnformatted(pj);
            else if (cJSON_IsString(pj) && pj->valuestring && pj->valuestring[0]) j->poses_inline = _strdup(pj->valuestring);
        }
        if (!j->poses_inline) {
            const char* sp = P3JStr3(args, "poses_path", "sfm_path", "sfm_file");
            if (sp[0]) j->poses_inline = _strdup(sp);
        }
    }
    P3Copy(jid, sizeof(jid), j->job_id);
    P3Copy(jmode, sizeof(jmode), j->mode);
    if (!P3JobInsert(j->job_id, j->case_id, j->mode, j->title)) { P3JobFree(j); return P3Fail("创建重建任务失败（数据库写入失败）"); }
    P3Spawn(j);
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", jid);
    cJSON_AddStringToObject(resp, "model_id", jid);
    cJSON_AddStringToObject(resp, "status", "running");
    cJSON_AddStringToObject(resp, "mode", jmode);
    cJSON_AddStringToObject(resp, "message", !strcmp(jmode, "remote") ? "协同投影任务已提交（本地解码照片后送桌面端烘焙实拍贴图）" : "本地快速投影任务已启动（需 SfM 位姿 + 照片贴图烘焙；真实 3DGS 训练请用 scene.photo3d.train）");
    return P3Print(resp);
}
/* 任务记录：重命名 */
static char* P3HandleRename(cJSON* args, const char* user) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    const char* title = P3JStr3(args, "title", "name", NULL);
    char* rjs = NULL;
    cJSON* r = NULL;
    const char* ps[2];
    int ch = 0;
    cJSON* resp;
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    if (!title || !title[0]) return P3Fail("缺少 title（新名称）");
    P3EnsureTables();
    ps[0] = job_id;
    rjs = DbScalar("SELECT COALESCE(result_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps, 1);
    if (!rjs) return P3Fail("重建任务不存在");
    DbLock();
    {
        const char* p2[2];
        p2[0] = title; p2[1] = job_id;
        P3RunLocked("UPDATE photo3d_jobs SET title=?, updated_at=datetime('now','localtime') WHERE id=?", p2, 2, &ch);
    }
    DbUnlock();
    if (rjs[0]) {
        r = cJSON_Parse(rjs);
        if (r && cJSON_IsObject(r)) {
            char* rjs2;
            cJSON_DeleteItemFromObjectCaseSensitive(r, "title");
            cJSON_AddStringToObject(r, "title", title);
            rjs2 = cJSON_PrintUnformatted(r);
            if (rjs2) {
                const char* p3[2];
                p3[0] = rjs2; p3[1] = job_id;
                DbLock();
                P3RunLocked("UPDATE photo3d_jobs SET result_json=? WHERE id=?", p3, 2, &ch);
                DbUnlock();
                free(rjs2);
            }
        }
        if (r) cJSON_Delete(r);
    }
    free(rjs);
    {
        char detail[400];
        _snprintf(detail, sizeof(detail), "job=%s rename=%.260s", job_id, title);
        detail[sizeof(detail) - 1] = 0;
        Audit(user && user[0] ? user : "admin", "SCENE_PHOTO3D_RENAME", "job", job_id, detail);
    }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    cJSON_AddStringToObject(resp, "title", title);
    cJSON_AddStringToObject(resp, "message", "已重命名重建任务");
    return P3Print(resp);
}

/* 任务记录：参数重跑 / 失败重试（复用原任务输入清单或缓存，可覆盖参数） */
static char* P3HandleRetry(cJSON* args, const char* user) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    sqlite3_stmt* st = NULL;
    char case_id[160] = "", title[220] = "", mode[24] = "", kind[24] = "", ihash[80] = "";
    char* pjs = NULL, *rjs = NULL;
    cJSON* merged = NULL, *params = NULL, *resp = NULL;
    int found = 0, changed_input = 0;
    wchar_t jobW[2048], wimg[2048], wsp[2048], wtr[2048], wmf[2048];
    char imgU8[1024] = "", spU8[1024] = "", trU8[1024] = "", mfU8[1024] = "";
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(title,''),COALESCE(mode,''),COALESCE(kind,''),"
                                    "COALESCE(params_json,''),COALESCE(result_json,''),COALESCE(input_hash,'') FROM photo3d_jobs WHERE id=? LIMIT 1",
                               -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            P3Copy(case_id, sizeof(case_id), P3Txt(st, 0));
            P3Copy(title, sizeof(title), P3Txt(st, 1));
            P3Copy(mode, sizeof(mode), P3Txt(st, 2));
            P3Copy(kind, sizeof(kind), P3Txt(st, 3));
            pjs = _strdup(P3Txt(st, 4));
            rjs = _strdup(P3Txt(st, 5));
            P3Copy(ihash, sizeof(ihash), P3Txt(st, 6));
        }
        S.finalize(st);
    }
    DbUnlock();
    if (!found) { free(pjs); free(rjs); return P3Fail("重建任务不存在"); }
    merged = cJSON_CreateObject();
    cJSON_AddStringToObject(merged, "case_id", case_id);
    if (title[0]) cJSON_AddStringToObject(merged, "title", title);
    if (pjs && pjs[0]) {
        params = cJSON_Parse(pjs);
        if (params && cJSON_IsObject(params)) {
            static const char* keys[] = { "mode", "engine", "quality", "steps", "width", "height", "cap_max", "max_images", "max_side",
                "use_video_frames", "frames_per_video", "drop_low_quality", "min_sharpness", "select_mode",
                "resume", "no_icp", "assumed_height_m", "timeout_s", "target_model_id", "target_ply", "auto_target",
                "apply", "create_world", "world_id", "photos_dir" };
            size_t k;
            for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(params, keys[k]);
                if (v) cJSON_AddItemToObject(merged, keys[k], cJSON_Duplicate(v, 1));
            }
        }
        if (params) cJSON_Delete(params);
    }
    /* 输入来源：优先旧任务落盘的 inputs.json；其次旧任务缓存图片目录；再次原 photos_dir */
    P3Copy(mfU8, sizeof(mfU8), "");
    if (P3JobDirW(job_id, jobW, 2048)) {
        char* u;
        _snwprintf(wimg, 2048, L"%s\\out\\work\\images", jobW); wimg[2047] = 0;
        _snwprintf(wsp, 2048, L"%s\\out\\work\\sparse_txt", jobW); wsp[2047] = 0;
        _snwprintf(wtr, 2048, L"%s\\out\\train", jobW); wtr[2047] = 0;
        _snwprintf(wmf, 2048, L"%s\\inputs.json", jobW); wmf[2047] = 0;
        if (P3ExistsFileW(wmf)) { u = W2U8_Alloc(wmf); if (u) { P3Copy(mfU8, sizeof(mfU8), u); free(u); } }
        if (P3ExistsDirW(wimg)) { u = W2U8_Alloc(wimg); if (u) { P3Copy(imgU8, sizeof(imgU8), u); free(u); } }
        if (P3ExistsDirW(wsp)) { u = W2U8_Alloc(wsp); if (u) { P3Copy(spU8, sizeof(spU8), u); free(u); } }
        if (P3ExistsDirW(wtr) && P3ExistsFileW((_snwprintf(wmf, 2048, L"%s\\out\\train\\train_meta.json", jobW), wmf)) &&
            P3ExistsFileW((_snwprintf(wmf, 2048, L"%s\\out\\train\\ckpt_final.pt", jobW), wmf))) {
            u = W2U8_Alloc(wtr); if (u) { P3Copy(trU8, sizeof(trU8), u); free(u); }
        }
    }
    /* 恢复后 mfU8 可能被覆盖（上面复用 wmf 变量），重新取 inputs.json */
    if (P3JobDirW(job_id, jobW, 2048)) {
        char* u;
        _snwprintf(wmf, 2048, L"%s\\inputs.json", jobW); wmf[2047] = 0;
        if (P3ExistsFileW(wmf)) { u = W2U8_Alloc(wmf); if (u) { P3Copy(mfU8, sizeof(mfU8), u); free(u); } }
    }
    /* 旧任务自身无缓存目录（例如它上次也是复用缓存生成的）：按同案件同指纹查找原始缓存任务 */
    if (!imgU8[0] && ihash[0]) {
        char cfJob[64] = "", cimg[1024] = "", csp[1024] = "", ctr[1024] = "";
        const char* qv = P3JStr(merged, "quality");
        if (P3FindCacheJob(case_id, ihash, qv[0] ? qv : "fast", job_id, cfJob, sizeof(cfJob),
                           cimg, sizeof(cimg), csp, sizeof(csp), ctr, sizeof(ctr))) {
            if (cimg[0]) P3Copy(imgU8, sizeof(imgU8), cimg);
            if (csp[0]) P3Copy(spU8, sizeof(spU8), csp);
            if (ctr[0]) P3Copy(trU8, sizeof(trU8), ctr);
            cJSON_DeleteItemFromObjectCaseSensitive(merged, "cache_of");
            cJSON_AddStringToObject(merged, "cache_of", cfJob);
        }
    }
    if (mfU8[0]) {
        cJSON* ex = cJSON_GetObjectItemCaseSensitive(merged, "manifest");
        if (!ex) cJSON_AddStringToObject(merged, "manifest", mfU8);
    }
    if (imgU8[0]) {
        /* 缓存图片/稀疏模型可直接复用（参数重跑不重新抽帧/建图） */
        if (!cJSON_GetObjectItemCaseSensitive(merged, "reuse_images_dir")) cJSON_AddStringToObject(merged, "reuse_images_dir", imgU8);
        if (spU8[0] && !cJSON_GetObjectItemCaseSensitive(merged, "reuse_sparse_dir")) cJSON_AddStringToObject(merged, "reuse_sparse_dir", spU8);
        if (trU8[0] && !cJSON_GetObjectItemCaseSensitive(merged, "reuse_train_dir")) cJSON_AddStringToObject(merged, "reuse_train_dir", trU8);
    }
    /* 应用调用方覆盖参数（不复制 job_id / photos） */
    {
        cJSON* it = NULL;
        cJSON_ArrayForEach(it, args) {
            if (!it || !it->string) continue;
            if (!strcmp(it->string, "job_id") || !strcmp(it->string, "id") || !strcmp(it->string, "model_id")) continue;
            if (!strcmp(it->string, "manifest") || !strcmp(it->string, "photos_json")) continue;
            if (strcmp(it->string, "title") && strcmp(it->string, "quality") && strcmp(it->string, "steps") &&
                strcmp(it->string, "width") && strcmp(it->string, "height") && strcmp(it->string, "cap_max") &&
                strcmp(it->string, "max_images") && strcmp(it->string, "use_video_frames") && strcmp(it->string, "max_side") &&
                strcmp(it->string, "drop_low_quality") && strcmp(it->string, "min_sharpness") && strcmp(it->string, "select_mode") &&
                strcmp(it->string, "resume") && strcmp(it->string, "no_icp") && strcmp(it->string, "target_model_id") &&
                strcmp(it->string, "target_ply") && strcmp(it->string, "auto_target") && strcmp(it->string, "no_target") &&
                strcmp(it->string, "apply") && strcmp(it->string, "create_world") && strcmp(it->string, "world_id") &&
                strcmp(it->string, "timeout_s") && strcmp(it->string, "reuse_cache") && strcmp(it->string, "force_full")) {
                continue;
            }
            if (!strcmp(it->string, "quality") || !strcmp(it->string, "steps") || !strcmp(it->string, "width") ||
                !strcmp(it->string, "height") || !strcmp(it->string, "cap_max") || !strcmp(it->string, "max_images"))
                changed_input = 1;
            cJSON_DeleteItemFromObjectCaseSensitive(merged, it->string);
            cJSON_AddItemToObject(merged, it->string, cJSON_Duplicate(it, 1));
        }
    }
    if (P3JBool(args, "force_full", 0)) {
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_images_dir");
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_sparse_dir");
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_train_dir");
        changed_input = 1;
    }
    /* 覆盖了质量/分辨率/步数/视角上限：缓存与这些参数绑定，清除复用目录走完整重建 */
    if (changed_input) {
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_images_dir");
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_sparse_dir");
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "reuse_train_dir");
    }
    /* 输入未变（有缓存/清单）时沿用旧指纹，保证重试命中同一份输入缓存与防重复；覆盖参数则由后端重算 */
    if (!changed_input && ihash[0]) {
        cJSON_AddStringToObject(merged, "input_hash", ihash);
    }
    if (mode[0] && !strcmp(mode, "remote") && P3JStr(args, "desktop_url")[0]) cJSON_AddStringToObject(merged, "desktop_url", P3JStr(args, "desktop_url"));
    if (P3JStr(args, "desktop_url")[0]) { cJSON_DeleteItemFromObjectCaseSensitive(merged, "desktop_url"); cJSON_AddStringToObject(merged, "desktop_url", P3JStr(args, "desktop_url")); }
    if (P3JStr(args, "peer")[0]) { cJSON_DeleteItemFromObjectCaseSensitive(merged, "peer"); cJSON_AddStringToObject(merged, "peer", P3JStr(args, "peer")); }
    {
        char* mjs = cJSON_PrintUnformatted(merged);
        char* out;
        cJSON_Delete(merged);
        free(pjs); free(rjs);
        if (!mjs) return P3Fail("重试参数序列化失败");
        {
            cJSON* pargs = cJSON_Parse(mjs);
            out = P3HandleTrain(pargs, user);
            if (pargs) cJSON_Delete(pargs);
        }
        free(mjs);
        if (out) {
            cJSON* pr = cJSON_Parse(out);
            if (pr && cJSON_IsObject(pr)) {
                cJSON_DeleteItemFromObjectCaseSensitive(pr, "retry_of");
                cJSON_AddStringToObject(pr, "retry_of", job_id);
                free(out);
                out = P3Print(pr);
            } else if (pr) cJSON_Delete(pr);
        }
        return out;
    }
    return P3Fail("重试失败");
}

/* 任务记录：对已有结果重新对齐/替换世界 splats（复用已训练缓存，仅重跑对齐导出，秒级） */
static char* P3HandleRealign(cJSON* args, const char* user) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    sqlite3_stmt* st = NULL;
    char case_id[160] = "", title[220] = "", ihash[80] = "", pjs_in[4000] = "";
    cJSON* merged, *params = NULL, *pr = NULL;
    int found = 0;
    wchar_t jobW[2048], wimg[2048], wsp[2048], wtr[2048], wmf[2048];
    char imgU8[1024] = "", spU8[1024] = "", trU8[1024] = "", mfU8[1024] = "";
    char* out;
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(title,''),COALESCE(input_hash,''),COALESCE(params_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            P3Copy(case_id, sizeof(case_id), P3Txt(st, 0));
            P3Copy(title, sizeof(title), P3Txt(st, 1));
            P3Copy(ihash, sizeof(ihash), P3Txt(st, 2));
            P3Copy(pjs_in, sizeof(pjs_in), P3Txt(st, 3));
        }
        S.finalize(st);
    }
    DbUnlock();
    if (!found) return P3Fail("重建任务不存在");
    if (!P3JobDirW(job_id, jobW, 2048)) return P3Fail("任务目录不可用");
    {
        char* u;
        _snwprintf(wimg, 2048, L"%s\\out\\work\\images", jobW); wimg[2047] = 0;
        _snwprintf(wsp, 2048, L"%s\\out\\work\\sparse_txt", jobW); wsp[2047] = 0;
        _snwprintf(wtr, 2048, L"%s\\out\\train", jobW); wtr[2047] = 0;
        _snwprintf(wmf, 2048, L"%s\\inputs.json", jobW); wmf[2047] = 0;
        if (!P3ExistsDirW(wimg) || !P3ExistsDirW(wsp) || !P3ExistsDirW(wtr)) return P3Fail("原任务缺少已训练缓存（work/images、sparse_txt、train），请改用参数重跑");
        u = W2U8_Alloc(wimg); if (u) { P3Copy(imgU8, sizeof(imgU8), u); free(u); }
        u = W2U8_Alloc(wsp); if (u) { P3Copy(spU8, sizeof(spU8), u); free(u); }
        u = W2U8_Alloc(wtr); if (u) { P3Copy(trU8, sizeof(trU8), u); free(u); }
        if (P3ExistsFileW(wmf)) { u = W2U8_Alloc(wmf); if (u) { P3Copy(mfU8, sizeof(mfU8), u); free(u); } }
    }
    merged = cJSON_CreateObject();
    cJSON_AddStringToObject(merged, "case_id", case_id);
    cJSON_AddStringToObject(merged, "title", title[0] ? title : "照片3DGS重新对齐");
    if (pjs_in[0]) {
        params = cJSON_Parse(pjs_in);
        if (params && cJSON_IsObject(params)) {
            static const char* keys[] = { "quality", "steps", "width", "height", "cap_max", "assumed_height_m", "no_icp", "timeout_s" };
            size_t k;
            for (k = 0; k < sizeof(keys) / sizeof(keys[0]); k++) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(params, keys[k]);
                if (v) cJSON_AddItemToObject(merged, keys[k], cJSON_Duplicate(v, 1));
            }
        }
        if (params) cJSON_Delete(params);
    }
    cJSON_AddStringToObject(merged, "reuse_images_dir", imgU8);
    cJSON_AddStringToObject(merged, "reuse_sparse_dir", spU8);
    cJSON_AddStringToObject(merged, "reuse_train_dir", trU8);
    if (mfU8[0]) cJSON_AddStringToObject(merged, "manifest", mfU8);
    if (ihash[0]) cJSON_AddStringToObject(merged, "input_hash", ihash);
    cJSON_AddBoolToObject(merged, "reuse_cache", 0);
    cJSON_AddBoolToObject(merged, "auto_target", 1);
    cJSON_AddBoolToObject(merged, "apply", 1);
    cJSON_AddBoolToObject(merged, "create_world", 1);
    if (P3JStr(args, "target_model_id")[0]) cJSON_AddStringToObject(merged, "target_model_id", P3JStr(args, "target_model_id"));
    if (P3JStr(args, "target_ply")[0]) cJSON_AddStringToObject(merged, "target_ply", P3JStr(args, "target_ply"));
    if (P3JStr(args, "target_model_id")[0] || P3JStr(args, "target_ply")[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(merged, "auto_target");
        cJSON_AddBoolToObject(merged, "auto_target", 0);
    }
    if (P3JBool(args, "no_target", 0)) { cJSON_DeleteItemFromObjectCaseSensitive(merged, "auto_target"); cJSON_AddBoolToObject(merged, "auto_target", 0); }
    if (P3JStr(args, "world_id")[0]) {
        cJSON_AddStringToObject(merged, "world_id", P3JStr(args, "world_id"));
        cJSON_AddBoolToObject(merged, "create_world", 0);
    }
    if (P3JBool(args, "create_world", 0)) { cJSON_DeleteItemFromObjectCaseSensitive(merged, "create_world"); cJSON_AddBoolToObject(merged, "create_world", 1); }
    if (P3JStr(args, "title")[0]) { cJSON_DeleteItemFromObjectCaseSensitive(merged, "title"); cJSON_AddStringToObject(merged, "title", P3JStr(args, "title")); }
    {
        char* mjs = cJSON_PrintUnformatted(merged);
        cJSON_Delete(merged);
        if (!mjs) return P3Fail("重新对齐参数序列化失败");
        {
            cJSON* pargs = cJSON_Parse(mjs);
            out = P3HandleTrain(pargs, user);
            if (pargs) cJSON_Delete(pargs);
        }
        free(mjs);
        if (out) {
            pr = cJSON_Parse(out);
            if (pr && cJSON_IsObject(pr)) {
                cJSON_AddStringToObject(pr, "realign_of", job_id);
                free(out);
                out = P3Print(pr);
            } else if (pr) cJSON_Delete(pr);
        }
        return out;
    }
}

static char* P3HandleCancel(cJSON* args) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    cJSON* resp;
    char status[32] = "";
    wchar_t jobW[2048], cancelW[2048];
    FILE* f;
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    {
        const char* ps[1];
        char* st;
        ps[0] = job_id;
        st = DbScalar("SELECT COALESCE(status,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps, 1);
        if (!st || !st[0]) { free(st); return P3Fail("重建任务不存在"); }
        P3Copy(status, sizeof(status), st);
        free(st);
    }
    if (P3JobDirW(job_id, jobW, 2048)) {
        _snwprintf(cancelW, 2048, L"%s\\cancel.flag", jobW);
        cancelW[2047] = 0;
        f = _wfopen(cancelW, L"wb");
        if (f) { fwrite("cancel", 1, 6, f); fclose(f); }
    }
    if (strcmp(status, "done") && strcmp(status, "failed") && strcmp(status, "cancelled")) {
        P3JobUpdate(job_id, "cancelled", "cancelled", 1.0, "任务已取消（用户请求）");
    }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    cJSON_AddStringToObject(resp, "status", strcmp(status, "done") && strcmp(status, "failed") ? "cancelled" : status);
    cJSON_AddStringToObject(resp, "message", "已发送取消信号");
    return P3Print(resp);
}
static char* P3HandleJobRead(const char* job_id) {
    sqlite3_stmt* st = NULL;
    char status[32] = "", stage[48] = "", mode[24] = "", message[600] = "", created[40] = "", updated[40] = "";
    char title[220] = "", actor[64] = "", errcol[400] = "", ihash[80] = "", cacheof[64] = "", kind[24] = "";
    char* pjs = NULL;
    char logTail[4097] = "", logPath[2200] = "";
    char* rjs = NULL;
    double prog = 0;
    int found = 0;
    cJSON* resp, *paramsObj = NULL;
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    DbLock();
    if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(mode,''),COALESCE(message,''),COALESCE(result_json,''),COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(title,''),COALESCE(params_json,''),COALESCE(actor,''),COALESCE(error,''),COALESCE(input_hash,''),COALESCE(cache_of,''),COALESCE(kind,'') FROM photo3d_jobs WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
        S.bind_text(st, 1, job_id, -1, SQLITE_TRANSIENT);
        if (S.step(st) == SQLITE_ROW) {
            found = 1;
            P3Copy(status, sizeof(status), P3Txt(st, 0));
            P3Copy(stage, sizeof(stage), P3Txt(st, 1));
            prog = P3ColD(st, 2);
            P3Copy(mode, sizeof(mode), P3Txt(st, 3));
            P3Copy(message, sizeof(message), P3Txt(st, 4));
            rjs = _strdup(P3Txt(st, 5));
            P3Copy(created, sizeof(created), P3Txt(st, 6));
            P3Copy(updated, sizeof(updated), P3Txt(st, 7));
            P3Copy(title, sizeof(title), P3Txt(st, 8));
            pjs = _strdup(P3Txt(st, 9));
            P3Copy(actor, sizeof(actor), P3Txt(st, 10));
            P3Copy(errcol, sizeof(errcol), P3Txt(st, 11));
            P3Copy(ihash, sizeof(ihash), P3Txt(st, 12));
            P3Copy(cacheof, sizeof(cacheof), P3Txt(st, 13));
            P3Copy(kind, sizeof(kind), P3Txt(st, 14));
        }
        S.finalize(st);
    }
    DbUnlock();
    if (!found) { free(rjs); free(pjs); return P3Fail("重建任务不存在"); }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    cJSON_AddStringToObject(resp, "status", status);
    cJSON_AddStringToObject(resp, "stage", stage);
    cJSON_AddNumberToObject(resp, "progress", prog);
    cJSON_AddStringToObject(resp, "mode", mode);
    cJSON_AddStringToObject(resp, "message", message);
    cJSON_AddStringToObject(resp, "created_at", created);
    cJSON_AddStringToObject(resp, "updated_at", updated);
    cJSON_AddStringToObject(resp, "title", title);
    cJSON_AddStringToObject(resp, "actor", actor);
    cJSON_AddStringToObject(resp, "error", errcol[0] ? errcol : "");
    if (ihash[0]) cJSON_AddStringToObject(resp, "input_hash", ihash);
    if (cacheof[0]) cJSON_AddStringToObject(resp, "cache_of", cacheof);
    if (kind[0]) cJSON_AddStringToObject(resp, "kind", kind);
    if (pjs && pjs[0]) {
        paramsObj = cJSON_Parse(pjs);
        if (paramsObj) cJSON_AddItemToObject(resp, "params", paramsObj);
    }
    free(pjs);
    {
        wchar_t jobW[2048], logW[2048];
        if (P3JobDirW(job_id, jobW, 2048)) {
            char* l8;
            _snwprintf(logW, 2048, L"%s\\pipeline.log", jobW);
            logW[2047] = 0;
            l8 = W2U8_Alloc(logW);
            if (l8) {
                P3Copy(logPath, sizeof(logPath), l8);
                free(l8);
                P3ReadLogTail(logPath, logTail, sizeof(logTail), 4000);
            }
        }
        if (logPath[0]) cJSON_AddStringToObject(resp, "log_path", logPath);
        if (logTail[0]) cJSON_AddStringToObject(resp, "log_tail", logTail);
    }
    if (rjs && rjs[0]) {
        cJSON* r = cJSON_Parse(rjs);
        if (r) cJSON_AddItemToObject(resp, "result", r);
    }
    free(rjs);
    /* 案件时间线中与本任务相关的事件（审计可追溯） */
    {
        cJSON* tl = cJSON_CreateArray();
        char pat[128];
        sqlite3_stmt* st2 = NULL;
        _snprintf(pat, sizeof(pat), "%%job=%s%%", job_id);
        pat[sizeof(pat) - 1] = 0;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT COALESCE(actor,''),COALESCE(kind,''),COALESCE(detail,''),COALESCE(at,'') FROM case_events "
                                        "WHERE detail LIKE ? ORDER BY seq ASC LIMIT 20", -1, &st2, NULL) == SQLITE_OK) {
            S.bind_text(st2, 1, pat, -1, SQLITE_TRANSIENT);
            while (S.step(st2) == SQLITE_ROW) {
                cJSON* eo = cJSON_CreateObject();
                if (!eo) continue;
                cJSON_AddStringToObject(eo, "actor", P3Txt(st2, 0));
                cJSON_AddStringToObject(eo, "kind", P3Txt(st2, 1));
                cJSON_AddStringToObject(eo, "detail", P3Txt(st2, 2));
                cJSON_AddStringToObject(eo, "at", P3Txt(st2, 3));
                cJSON_AddItemToArray(tl, eo);
            }
            S.finalize(st2);
        }
        DbUnlock();
        cJSON_AddItemToObject(resp, "timeline", tl);
    }
    return P3Print(resp);
}
static char* P3HandleList(cJSON* args) {
    cJSON* resp;
    cJSON* items;
    sqlite3_stmt* st = NULL;
    const char* case_in = P3JStr3(args, "case_id", "caseId", NULL);
    char cid[160] = "";
    if (case_in && case_in[0]) P3ResolveCase(case_in, cid, sizeof(cid));
    P3EnsureTables();
    resp = cJSON_CreateObject();
    items = cJSON_CreateArray();
    if (!resp || !items) { if (resp) cJSON_Delete(resp); if (items) cJSON_Delete(items); return P3Fail("内存不足"); }
    DbLock();
    if (g_db) {
        int rc;
        if (cid[0]) {
            rc = S.prepare_v2(g_db, "SELECT id,COALESCE(case_id,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(mode,''),COALESCE(message,''),COALESCE(result_json,''),COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(title,''),COALESCE(params_json,''),COALESCE(error,''),COALESCE(cache_of,''),COALESCE(actor,'') FROM photo3d_jobs WHERE case_id=? ORDER BY created_at DESC LIMIT 50", -1, &st, NULL);
            if (rc == SQLITE_OK) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        } else {
            rc = S.prepare_v2(g_db, "SELECT id,COALESCE(case_id,''),COALESCE(status,''),COALESCE(stage,''),COALESCE(progress,0),COALESCE(mode,''),COALESCE(message,''),COALESCE(result_json,''),COALESCE(created_at,''),COALESCE(updated_at,''),COALESCE(title,''),COALESCE(params_json,''),COALESCE(error,''),COALESCE(cache_of,''),COALESCE(actor,'') FROM photo3d_jobs ORDER BY created_at DESC LIMIT 50", -1, &st, NULL);
        }
        if (rc == SQLITE_OK && st) {
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* rjs = P3Txt(st, 7);
                const char* pjs = P3Txt(st, 11);
                if (!o) continue;
                cJSON_AddStringToObject(o, "job_id", P3Txt(st, 0));
                cJSON_AddStringToObject(o, "model_id", P3Txt(st, 0));
                cJSON_AddStringToObject(o, "case_id", P3Txt(st, 1));
                cJSON_AddStringToObject(o, "status", P3Txt(st, 2));
                cJSON_AddStringToObject(o, "stage", P3Txt(st, 3));
                cJSON_AddNumberToObject(o, "progress", P3ColD(st, 4));
                cJSON_AddStringToObject(o, "mode", P3Txt(st, 5));
                cJSON_AddStringToObject(o, "message", P3Txt(st, 6));
                cJSON_AddStringToObject(o, "created_at", P3Txt(st, 8));
                cJSON_AddStringToObject(o, "updated_at", P3Txt(st, 9));
                if (P3Txt(st, 10)[0]) cJSON_AddStringToObject(o, "title", P3Txt(st, 10));
                if (P3Txt(st, 12)[0]) cJSON_AddStringToObject(o, "error", P3Txt(st, 12));
                if (P3Txt(st, 13)[0]) cJSON_AddStringToObject(o, "cache_of", P3Txt(st, 13));
                if (P3Txt(st, 14)[0]) cJSON_AddStringToObject(o, "actor", P3Txt(st, 14));
                if (pjs && pjs[0]) {
                    cJSON* pj = cJSON_Parse(pjs);
                    if (pj && cJSON_IsObject(pj)) {
                        const char* q = P3JStr(pj, "quality");
                        if (q[0]) cJSON_AddStringToObject(o, "quality", q);
                        if (P3JNum(pj, "steps", 0) > 0) cJSON_AddNumberToObject(o, "steps", P3JNum(pj, "steps", 0));
                        if (P3JStr(pj, "target_model_id")[0]) cJSON_AddStringToObject(o, "target_model_id", P3JStr(pj, "target_model_id"));
                        if (cJSON_IsBool(P3Item(pj, "drop_low_quality"))) cJSON_AddBoolToObject(o, "drop_low_quality", P3JBool(pj, "drop_low_quality", 0));
                        cJSON_Delete(pj);
                    } else if (pj) cJSON_Delete(pj);
                }
                if (rjs && rjs[0]) {
                    cJSON* r = cJSON_Parse(rjs);
                    if (r && cJSON_IsObject(r)) {
                        cJSON* stt = P3Item(r, "stats");
                        cJSON* room = P3Item(r, "room");
                        const char* aw = P3JStr(r, "applied_world_id");
                        const char* cw = P3JStr(r, "created_world_id");
                        const char* tl = P3JStr(r, "title");
                        if (tl[0]) { cJSON_DeleteItemFromObjectCaseSensitive(o, "title"); cJSON_AddStringToObject(o, "title", tl); }
                        if (aw[0]) cJSON_AddStringToObject(o, "applied_world_id", aw);
                        if (cw[0]) cJSON_AddStringToObject(o, "created_world_id", cw);
                        if (stt && cJSON_IsObject(stt)) {
                            cJSON_AddNumberToObject(o, "photos_matched", P3JNum(stt, "photos_matched", 0));
                            cJSON_AddNumberToObject(o, "coverage", P3JNum(stt, "coverage", 0));
                            cJSON_AddNumberToObject(o, "elapsed_ms", P3JNum(stt, "elapsed_ms", 0));
                            if (P3JNum(stt, "gaussians", 0) > 0) cJSON_AddNumberToObject(o, "gaussians", P3JNum(stt, "gaussians", 0));
                            if (P3JNum(stt, "points", 0) > 0) cJSON_AddNumberToObject(o, "points", P3JNum(stt, "points", 0));
                            if (P3JNum(stt, "psnr", -1) >= 0) cJSON_AddNumberToObject(o, "psnr", P3JNum(stt, "psnr", 0));
                            if (P3JNum(stt, "ssim", -1) >= 0) cJSON_AddNumberToObject(o, "ssim", P3JNum(stt, "ssim", 0));
                        }
                        if (room && cJSON_IsObject(room)) {
                            cJSON* dm = P3Item(room, "dimensions_3dgs_m");
                            if (dm && cJSON_IsArray(dm)) cJSON_AddItemToObject(o, "dimensions_3dgs_m", cJSON_Duplicate(dm, 1));
                        }
                        {
                            const char* rmid = P3JStr(r, "model_id");
                            const char* rmname = P3JStr(r, "model_name");
                            const char* rm = P3JStr(r, "model_path");
                            cJSON* al = P3Item(r, "alignment");
                            const char* qt = P3JStr(r, "quality");
                            if (rmid[0]) {
                                cJSON_DeleteItemFromObjectCaseSensitive(o, "model_id");
                                cJSON_AddStringToObject(o, "model_id", rmid);
                                cJSON_AddStringToObject(o, "model", rmid);
                            }
                            if (rmname[0]) cJSON_AddStringToObject(o, "model_name", rmname);
                            if (rm[0]) cJSON_AddStringToObject(o, "model_path", rm);
                            if (qt[0]) cJSON_AddStringToObject(o, "quality", qt);
                            if (al && cJSON_IsObject(al)) cJSON_AddStringToObject(o, "alignment_method", P3JStr(al, "method"));
                            {
                                cJSON* tm = P3Item(r, "model");
                                if (tm && cJSON_IsObject(tm)) {
                                    const char* tn = P3JStr(tm, "name");
                                    if (tn[0]) cJSON_AddStringToObject(o, "model_name", tn);
                                    if (cJSON_IsNumber(P3Item(tm, "gaussians"))) cJSON_AddNumberToObject(o, "gaussians", P3JNum(tm, "gaussians", 0));
                                    if (cJSON_IsNumber(P3Item(tm, "points"))) cJSON_AddNumberToObject(o, "points", P3JNum(tm, "points", 0));
                                    if (cJSON_IsNumber(P3Item(tm, "psnr"))) cJSON_AddNumberToObject(o, "psnr", P3JNum(tm, "psnr", 0));
                                    if (cJSON_IsNumber(P3Item(tm, "ssim"))) cJSON_AddNumberToObject(o, "ssim", P3JNum(tm, "ssim", 0));
                                    if (P3JStr(tm, "target_model_id")[0]) cJSON_AddStringToObject(o, "target_model_id", P3JStr(tm, "target_model_id"));
                                }
                            }
                        }
                        cJSON_Delete(r);
                    } else if (r) cJSON_Delete(r);
                }
                cJSON_AddItemToArray(items, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddItemToObject(resp, "items", items);
    return P3Print(resp);
}
static char* P3HandleApply(cJSON* args) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    cJSON* resp;
    char* rjs = NULL;
    cJSON* r = NULL;
    cJSON* pr;
    char wid[160] = "", created[160] = "", amsg[256] = "";
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    {
        const char* ps[1];
        ps[0] = job_id;
        rjs = DbScalar("SELECT COALESCE(result_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps, 1);
    }
    if (!rjs || !rjs[0]) { free(rjs); return P3Fail("重建任务不存在或尚无结果"); }
    r = cJSON_Parse(rjs);
    free(rjs);
    if (!r || !cJSON_IsObject(r)) { if (r) cJSON_Delete(r); return P3Fail("重建结果损坏"); }
    pr = P3Item(r, "photoRoom");
    if (pr && cJSON_IsObject(pr)) {
        if (!P3ApplyResult(job_id, P3JStr(r, "case_id"), P3JStr(r, "title"), P3JStr3(args, "world_id", "worldId", "world"), P3JBool(args, "create_world", 1), pr, wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
            cJSON_Delete(r);
            return P3Fail(amsg[0] ? amsg : "挂载实景世界失败");
        }
        pr = NULL;
    } else {
        /* 真实 3DGS 训练结果：按已注册模型把世界 splats 指向新模型，保留相册并清理旧房间字段 */
        const char* rmid = P3JStr(r, "model_id");
        const char* rmname = P3JStr(r, "model_name");
        cJSON* rmod = P3Item(r, "model");
        if (!rmid[0] || !P3JStr(r, "model_path")[0]) { cJSON_Delete(r); return P3Fail("重建结果缺少 photoRoom 或已注册模型信息"); }
        if (!rmname[0] && rmod && cJSON_IsObject(rmod)) rmname = P3JStr(rmod, "name");
        if (!P3ApplyTrainedWorld(job_id, P3JStr(r, "case_id"), P3JStr(r, "title"), rmid, rmname,
                                 P3JStr3(args, "world_id", "worldId", "world"), P3JBool(args, "create_world", 1),
                                 wid, sizeof(wid), created, sizeof(created), amsg, sizeof(amsg))) {
            cJSON_Delete(r);
            return P3Fail(amsg[0] ? amsg : "挂载实景世界失败");
        }
    }
    cJSON_DeleteItemFromObjectCaseSensitive(r, "applied_world_id");
    cJSON_AddStringToObject(r, "applied_world_id", wid);
    cJSON_AddBoolToObject(r, "applied", 1);
    if (created[0]) {
        cJSON_DeleteItemFromObjectCaseSensitive(r, "created_world_id");
        cJSON_AddStringToObject(r, "created_world_id", created);
    }
    {
        char* rjs2 = cJSON_PrintUnformatted(r);
        P3JobUpdateResult(job_id, P3JStr(r, "status")[0] ? P3JStr(r, "status") : "done", "done", 1.0, amsg, rjs2 ? rjs2 : "");
        free(rjs2);
    }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    cJSON_AddStringToObject(resp, "world_id", wid);
    if (created[0]) cJSON_AddStringToObject(resp, "created_world_id", created);
    cJSON_AddStringToObject(resp, "message", amsg);
    cJSON_Delete(r);
    return P3Print(resp);
}
static char* P3HandleDelete(cJSON* args) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    cJSON* resp;
    char* rjs = NULL;
    char created[160] = "", model_id[160] = "", model_path[2300] = "", model_path_to_del[2300] = "";
    char like[200];
    char auto_mid[180] = "";
    int ch = 0, delw = P3JBool(args, "delete_world", 1), del_model = 0;
    int keep_model = P3JBool(args, "keep_model", 0);
    int kept_model_ref = 0;
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    {
        const char* ps[1];
        ps[0] = job_id;
        rjs = DbScalar("SELECT COALESCE(result_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps, 1);
    }
    if (rjs && rjs[0]) {
        cJSON* r = cJSON_Parse(rjs);
        if (r) {
            P3Copy(created, sizeof(created), P3JStr(r, "created_world_id"));
            P3Copy(model_id, sizeof(model_id), P3JStr(r, "model_id"));
            P3Copy(model_path, sizeof(model_path), P3JStr(r, "model_path"));
            cJSON_Delete(r);
        }
    }
    free(rjs);
    /* 若仍在运行：先写入取消标记，避免删除后后台线程继续写 */
    {
        wchar_t jobW[2048], cancelW[2048];
        if (P3JobDirW(job_id, jobW, 2048)) {
            FILE* f;
            _snwprintf(cancelW, 2048, L"%s\\cancel.flag", jobW);
            cancelW[2047] = 0;
            f = _wfopen(cancelW, L"wb");
            if (f) { fwrite("cancel", 1, 6, f); fclose(f); }
        }
    }
    _snprintf(auto_mid, sizeof(auto_mid), "model_photo3dgs_%s", job_id);
    auto_mid[sizeof(auto_mid) - 1] = 0;
    /* 仅清理本任务自动创建/更新的模型（model_photo3dgs_<job_id>），绝不删除用户已有模型；
     * 支持 keep_model=1 保留模型；若模型仍被任意实景世界引用也保留（避免界面引用断链） */
    if (model_id[0] && !strcmp(model_id, auto_mid) && !keep_model) {
        char like2[220];
        char* refr = NULL;
        _snprintf(like2, sizeof(like2), "%%%s%%", model_id);
        like2[sizeof(like2) - 1] = 0;
        {
            const char* rp[1];
            rp[0] = like2;
            refr = DbScalar("SELECT id FROM scene_worlds WHERE COALESCE(scene_json,'') LIKE ? LIMIT 1", rp, 1);
        }
        if (refr && refr[0]) { kept_model_ref = 1; free(refr); }
        else {
            free(refr);
            del_model = 1;
            if (!model_path[0]) {
                const char* ps[1];
                char* mp;
                ps[0] = model_id;
                mp = DbScalar("SELECT COALESCE(model_path,'') FROM scene_models WHERE id=? LIMIT 1", ps, 1);
                if (mp && mp[0]) P3Copy(model_path_to_del, sizeof(model_path_to_del), mp);
                free(mp);
            } else P3Copy(model_path_to_del, sizeof(model_path_to_del), model_path);
        }
    }
    _snprintf(like, sizeof(like), "photo3d_%s_%%", job_id);
    like[sizeof(like) - 1] = 0;
    DbLock();
    {
        const char* ps[1];
        ps[0] = job_id;
        P3RunLocked("DELETE FROM photo3d_jobs WHERE id=?", ps, 1, &ch);
        ps[0] = like;
        P3RunLocked("DELETE FROM scene_world_assets WHERE id LIKE ?", ps, 1, &ch);
        if (delw && created[0]) {
            ps[0] = created;
            P3RunLocked("DELETE FROM scene_worlds WHERE id=? AND (source='photo3d' OR source='photo3d_train')", ps, 1, &ch);
        }
        if (del_model) {
            ps[0] = model_id;
            P3RunLocked("DELETE FROM scene_models WHERE id=?", ps, 1, &ch);
        }
    }
    DbUnlock();
    if (del_model && model_path_to_del[0]) {
        wchar_t* wp = (wchar_t*)U82W_Alloc(model_path_to_del);
        if (wp) {
            /* 仅删除 data/models 目录内文件（兼容 Windows 反斜杠与鸿蒙正斜杠路径） */
            wchar_t baseW[1024], baseW2[1024], gd[1024];
            wchar_t* gq;
            int okPath = 0;
            wcsncpy(gd, g_dataDir, 1023); gd[1023] = 0;
            for (gq = gd; gq && *gq; gq++) if (*gq == L'\\') *gq = L'/';
            _snwprintf(baseW, 1024, L"%s\\models\\", g_dataDir);
            baseW[1023] = 0;
            _snwprintf(baseW2, 1024, L"%s/models/", gd);
            baseW2[1023] = 0;
            if (!_wcsnicmp(wp, baseW, wcslen(baseW)) || !_wcsnicmp(wp, baseW2, wcslen(baseW2))) {
                wchar_t* q;
                okPath = 1;
                for (q = wp; q && *q; q++) if (q[0] == L'.' && q[1] == L'.') { okPath = 0; break; }
            }
            if (okPath) DeleteFileW(wp);
            free(wp);
        }
    }
    {
        char* jdir = P3JobDirU8(job_id);
        if (jdir) { P3DeleteDirU8(jdir); free(jdir); }
    }
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    if (delw && created[0]) cJSON_AddStringToObject(resp, "deleted_world_id", created);
    if (del_model) cJSON_AddStringToObject(resp, "deleted_model_id", model_id);
    if (keep_model && model_id[0] && !strcmp(model_id, auto_mid)) cJSON_AddStringToObject(resp, "kept_model_id", model_id);
    if (kept_model_ref) cJSON_AddStringToObject(resp, "kept_model_id", model_id);
    cJSON_AddStringToObject(resp, "message", kept_model_ref ? "已清理重建任务；模型仍被实景世界引用，已保留模型以保护现有世界"
                            : (keep_model && model_id[0] ? "已清理重建任务与工作目录；按策略保留模型文件（可继续被案件复用）"
                                                        : "已清理重建任务及其资产/自动创建的模型与世界（保留用户已有模型与世界）"));
    return P3Print(resp);
}
static char* P3HandleExport(cJSON* args) {
    const char* job_id = P3JStr3(args, "job_id", "id", "model_id");
    cJSON* resp;
    cJSON* r = NULL;
    char* rjs = NULL;
    char like[200];
    if (!job_id || !job_id[0]) return P3Fail("缺少 job_id");
    P3EnsureTables();
    {
        const char* ps[1];
        ps[0] = job_id;
        rjs = DbScalar("SELECT COALESCE(result_json,'') FROM photo3d_jobs WHERE id=? LIMIT 1", ps, 1);
    }
    if (!rjs || !rjs[0]) { free(rjs); return P3Fail("重建任务不存在或尚无结果"); }
    r = cJSON_Parse(rjs);
    free(rjs);
    if (!r || !cJSON_IsObject(r)) { if (r) cJSON_Delete(r); return P3Fail("重建结果损坏"); }
    _snprintf(like, sizeof(like), "photo3d_%s_%%", job_id);
    like[sizeof(like) - 1] = 0;
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "job_id", job_id);
    cJSON_AddItemToObject(resp, "result", r);
    {
        cJSON* assets = cJSON_CreateArray();
        sqlite3_stmt* st = NULL;
        DbLock();
        if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(mime,''),COALESCE(name,''),COALESCE(data_b64,'') FROM scene_world_assets WHERE id LIKE ? ORDER BY id", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, like, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* ao = cJSON_CreateObject();
                if (!ao) continue;
                cJSON_AddStringToObject(ao, "id", P3Txt(st, 0));
                cJSON_AddStringToObject(ao, "mime", P3Txt(st, 1));
                cJSON_AddStringToObject(ao, "name", P3Txt(st, 2));
                cJSON_AddStringToObject(ao, "b64", P3Txt(st, 3));
                cJSON_AddItemToArray(assets, ao);
            }
            S.finalize(st);
        }
        DbUnlock();
        cJSON_AddItemToObject(resp, "assets", assets);
    }
    /* 真实 3DGS 训练结果：附带模型 PLY（base64），供鸿蒙端拉回本地注册 */
    {
        const char* rm_path = P3JStr(r, "model_path");
        const char* rm_id = P3JStr(r, "model_id");
        const char* rm_name = P3JStr(r, "model_name");
        cJSON* rmod = P3Item(r, "model");
        double dims[3] = { 0, 0, 0 };
        if (!rm_path[0] && rmod && cJSON_IsObject(rmod)) rm_path = P3JStr(rmod, "path");
        if (!rm_path[0] && rmod && cJSON_IsObject(rmod)) rm_path = P3JStr(rmod, "ply_path");
        if (rm_path[0]) {
            if (P3JBool(args, "include_model", 1)) {
                int blen = 0;
                unsigned char* bytes = P3ReadPathUtf8(rm_path, &blen, 100 * 1024 * 1024);
                if (bytes && blen > 0) {
                    char* b64 = P3B64Encode(bytes, blen);
                    if (b64) {
                        cJSON_AddStringToObject(resp, "model_b64", b64);
                        cJSON_AddStringToObject(resp, "model_mime", "application/octet-stream");
                        free(b64);
                    }
                }
                free(bytes);
            }
            cJSON_AddStringToObject(resp, "model_path", rm_path);
        }
        if (rm_id[0]) cJSON_AddStringToObject(resp, "model_id", rm_id);
        if (rm_name[0]) cJSON_AddStringToObject(resp, "model_name", rm_name);
        if (P3DimsFromResult(r, dims)) {
            cJSON* da = cJSON_CreateArray();
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[0]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[1]));
            cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[2]));
            cJSON_AddItemToObject(resp, "model_dims", da);
        }
        if (P3JBool(args, "save_to_file", P3JBool(args, "save", 0))) {
            wchar_t expDir[1200], expW[1600];
            char* expU8 = NULL;
            cJSON* eo = cJSON_CreateObject();
            if (eo) {
                char* ejs;
                char at[32];
                NowStr(at, sizeof(at));
                cJSON_AddStringToObject(eo, "schema", "photo3d.export.v1");
                cJSON_AddStringToObject(eo, "exported_at", at);
                cJSON_AddStringToObject(eo, "job_id", job_id);
                cJSON_AddItemToObject(eo, "result", cJSON_Duplicate(P3Item(resp, "result"), 1));
                cJSON_AddStringToObject(eo, "model_id", rm_id);
                cJSON_AddStringToObject(eo, "model_path", rm_path);
                cJSON_AddStringToObject(eo, "model_name", rm_name);
                if (P3DimsFromResult(r, dims)) {
                    cJSON* da = cJSON_CreateArray();
                    cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[0]));
                    cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[1]));
                    cJSON_AddItemToArray(da, cJSON_CreateNumber(dims[2]));
                    cJSON_AddItemToObject(eo, "model_dims", da);
                }
                ejs = cJSON_PrintUnformatted(eo);
                cJSON_Delete(eo);
                if (ejs) {
                    _snwprintf(expDir, 1200, L"%s\\exports", g_dataDir); expDir[1199] = 0;
                    P3MkdirsW(expDir);
                    _snwprintf(expW, 1600, L"%s\\photo3d_%hs.json", expDir, job_id); expW[1599] = 0;
                    expU8 = W2U8_Alloc(expW);
                    if (expU8 && P3WriteFileU8(expU8, ejs, strlen(ejs))) {
                        cJSON_AddStringToObject(resp, "export_path", expU8);
                    } else {
                        cJSON_AddStringToObject(resp, "export_error", "写入导出文件失败");
                    }
                    if (expU8) free(expU8);
                    free(ejs);
                }
            }
        }
    }
    return P3Print(resp);
}
static char* P3HandleEngines(cJSON* args) {
    cJSON* resp;
    cJSON* local, *remote;
    wchar_t wp[1024];
    int posesOk = 0, ncam = 0, npts = 0;
    char posesPath[2200] = "";
    char peer[288] = "";
    P3EnsureTables();
    {
        static const char* cands[2] = { "room_recon/sfm_result.json", "photo3d/sfm_result.json" };
        int ci;
        for (ci = 0; ci < 2 && !posesOk; ci++) {
            if (P3DataPathW(cands[ci], wp, 1024) && P3FileExistsW(wp)) {
                int len = 0;
                unsigned char* buf = P3ReadFileW(wp, &len, 64 * 1024 * 1024);
                if (buf) {
                    cJSON* pj = cJSON_ParseWithLength((const char*)buf, (size_t)len);
                    free(buf);
                    if (pj) {
                        posesOk = 1;
                        P3Copy(posesPath, sizeof(posesPath), cands[ci]);
                        {
                            cJSON* imgs = P3Item(pj, "images");
                            cJSON* pts = P3Item(pj, "points");
                            if (imgs && cJSON_IsArray(imgs)) ncam = cJSON_GetArraySize(imgs);
                            if (pts && cJSON_IsArray(pts)) npts = cJSON_GetArraySize(pts);
                        }
                        cJSON_Delete(pj);
                    }
                }
            }
        }
    }
    P3DefaultPeer(peer, sizeof(peer));
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
#ifdef XIZHAO_OHOS
    cJSON_AddStringToObject(resp, "platform", "ohos");
#else
    cJSON_AddStringToObject(resp, "platform", "windows");
#endif
    local = cJSON_CreateObject();
    cJSON_AddStringToObject(local, "name", "xizhao-photo3d");
    cJSON_AddStringToObject(local, "version", "2.0");
    cJSON_AddStringToObject(local, "method", "photo3dgs-train(colmap-sfm+gsplat-3dgs)+native-ondevice(sift-sfm+mvs+voxel-3dgs-ply)+quick-projection(sfm-poses+photo-bake)");
    cJSON_AddBoolToObject(local, "available", 1);
    cJSON_AddBoolToObject(local, "poses_present", posesOk);
    cJSON_AddStringToObject(local, "poses_path", posesPath[0] ? posesPath : "room_recon/sfm_result.json");
    cJSON_AddNumberToObject(local, "poses_cameras", ncam);
    cJSON_AddNumberToObject(local, "sfm_points", npts);
    {
        int trainAvail = 0;
        char err[400] = "";
        wchar_t pyW[1024], colW[1024], scW[1024];
        char* u8;
        pyW[0] = colW[0] = scW[0] = 0;
#ifdef XIZHAO_OHOS
        trainAvail = 1;
        cJSON_AddStringToObject(local, "train_unavailable_reason", "");
        cJSON_AddStringToObject(local, "quick_projection", "available（需传入 SfM 位姿或使用案件已有 sfm_result.json）");
        cJSON_AddBoolToObject(local, "native_available", XzP3NativeAvailable());
        cJSON_AddStringToObject(local, "native_engine", XzP3NativeEngineName());
        cJSON_AddStringToObject(local, "native_mode", "native");
#else
        /* 通用训练必须同时具备脚本、带 torch 的 Python 与 COLMAP（脚本端缺 COLMAP 会直接报错），不能再把无 COLMAP 标为可用 */
        trainAvail = P3FindScriptW(NULL, scW, 1024, err, sizeof(err)) && P3FindPythonW(NULL, pyW, 1024, err, sizeof(err)) &&
                     P3FindColmapW(NULL, colW, 1024, err, sizeof(err));
        if (!trainAvail && err[0]) cJSON_AddStringToObject(local, "train_unavailable_reason", err);
        u8 = pyW[0] ? W2U8_Alloc(pyW) : NULL;
        if (u8) { cJSON_AddStringToObject(local, "python_exe", u8); free(u8); }
        u8 = colW[0] ? W2U8_Alloc(colW) : NULL;
        if (u8) { cJSON_AddStringToObject(local, "colmap_exe", u8); free(u8); }
        u8 = scW[0] ? W2U8_Alloc(scW) : NULL;
        if (u8) { cJSON_AddStringToObject(local, "train_script", u8); free(u8); }
        cJSON_AddBoolToObject(local, "native_available", XzP3NativeAvailable());
        cJSON_AddStringToObject(local, "native_engine", XzP3NativeEngineName());
        cJSON_AddStringToObject(local, "native_mode", "native");
#endif
        cJSON_AddBoolToObject(local, "train_available", trainAvail);
        cJSON_AddStringToObject(local, "train_engine", "photo3dgs");
    }
    cJSON_AddItemToObject(resp, "local", local);
    remote = cJSON_CreateObject();
    cJSON_AddBoolToObject(remote, "available", 1);
    cJSON_AddBoolToObject(remote, "train_available", 1);
    cJSON_AddStringToObject(remote, "peer_url", peer);
    cJSON_AddStringToObject(remote, "train_action", "scene.photo3d.train");
    cJSON_AddStringToObject(remote, "protocol", "POST <peer>/data/action {name:scene.photo3d.train|reconstruct|job_status|export|cancel}");
    cJSON_AddItemToObject(resp, "remote", remote);
    {
        char mid[160] = "", mname[200] = "";
        const char* ps[1];
        char* r;
        ps[0] = P3JStr3(args, "case_id", "caseId", NULL);
        if (ps[0][0]) {
            r = DbScalar("SELECT id FROM scene_models WHERE case_id=? ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", ps, 1);
        } else {
            r = DbScalar("SELECT id FROM scene_models ORDER BY COALESCE(updated_at,created_at) DESC LIMIT 1", NULL, 0);
        }
        if (r && r[0]) P3Copy(mid, sizeof(mid), r);
        free(r);
        (void)mname;
        cJSON_AddStringToObject(resp, "default_model_id", mid);
    }
    {
        char tmid[128] = "", tply[1024] = "";
        const char* cid = P3JStr3(args, "case_id", "caseId", NULL);
        if (cid[0] && P3PickDefaultTarget(cid, tmid, sizeof(tmid), tply, sizeof(tply))) {
            cJSON_AddStringToObject(resp, "default_target_model_id", tmid);
        } else cJSON_AddStringToObject(resp, "default_target_model_id", "");
    }
    {
        /* 质量档位与估算系数（6GB 显存安全上限；前端用于耗时估算与默认推荐） */
        cJSON* qs = cJSON_CreateObject();
        static const struct { const char* k; int steps, w, h, cap, max_images; double train_step; } T[3] = {
            { "fast", 6000, 960, 720, 200000, 120, 0.026 },
            { "standard", 18000, 1280, 960, 450000, 180, 0.030 },
            { "high", 30000, 1440, 1080, 500000, 240, 0.040 },
        };
        int ti;
        for (ti = 0; ti < 3; ti++) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddNumberToObject(o, "steps", T[ti].steps);
            cJSON_AddNumberToObject(o, "width", T[ti].w);
            cJSON_AddNumberToObject(o, "height", T[ti].h);
            cJSON_AddNumberToObject(o, "cap_max", T[ti].cap);
            cJSON_AddNumberToObject(o, "max_images", T[ti].max_images);
            cJSON_AddNumberToObject(o, "train_step_s", T[ti].train_step);
            cJSON_AddNumberToObject(o, "sfm_fixed_s", 25.0);
            cJSON_AddNumberToObject(o, "sfm_per_view_coef", 1.2);
            cJSON_AddNumberToObject(o, "align_s", 6.0);
            cJSON_AddStringToObject(o, "vram", "6GB 安全（高斯上限+分辨率受控）");
            cJSON_AddItemToObject(qs, T[ti].k, o);
        }
        cJSON_AddItemToObject(resp, "qualities", qs);
        {
            char runId[64] = "", runMode[24] = "";
            sqlite3_stmt* st3 = NULL;
            cJSON* ra = cJSON_CreateArray();
            DbLock();
            if (g_db && S.prepare_v2(g_db, "SELECT id,COALESCE(mode,''),COALESCE(stage,''),COALESCE(progress,0) FROM photo3d_jobs WHERE status='running' LIMIT 10", -1, &st3, NULL) == SQLITE_OK) {
                while (S.step(st3) == SQLITE_ROW) {
                    cJSON* ro = cJSON_CreateObject();
                    cJSON_AddStringToObject(ro, "job_id", P3Txt(st3, 0));
                    cJSON_AddStringToObject(ro, "mode", P3Txt(st3, 1));
                    cJSON_AddStringToObject(ro, "stage", P3Txt(st3, 2));
                    cJSON_AddNumberToObject(ro, "progress", P3ColD(st3, 3));
                    cJSON_AddItemToArray(ra, ro);
                }
                S.finalize(st3);
            }
            DbUnlock();
            cJSON_AddItemToObject(resp, "running_jobs", ra);
            (void)runId; (void)runMode;
        }
    }
    return P3Print(resp);
}
static char* P3HandleConfig(cJSON* args) {
    const char* peer = P3JStr3(args, "peer_url", "desktop_url", "peer");
    cJSON* resp;
    if (!peer || !peer[0]) return P3Fail("缺少 peer_url");
    while (*peer == ' ') peer++;
    AiSetSetting("photo3d_peer", peer);
    resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "ok", 1);
    cJSON_AddStringToObject(resp, "peer_url", peer);
    cJSON_AddStringToObject(resp, "message", "已保存协同桌面地址");
    return P3Print(resp);
}

/* 动作分发入口（由 data_cmds.inc 的 XzDataAction 末尾调用；未命中返回 NULL） */
char* XzPhoto3DAction(const char* name, cJSON* args, const char* user) {
    if (!name || strncmp(name, "scene.photo3d.", 14) != 0) return NULL;
    if (!strcmp(name, "scene.photo3d.train")) return P3HandleTrain(args, user);
    if (!strcmp(name, "scene.photo3d.reconstruct")) return P3HandleReconstruct(args, user);
    if (!strcmp(name, "scene.photo3d.rename")) return P3HandleRename(args, user);
    if (!strcmp(name, "scene.photo3d.retry") || !strcmp(name, "scene.photo3d.rerun")) return P3HandleRetry(args, user);
    if (!strcmp(name, "scene.photo3d.realign")) return P3HandleRealign(args, user);
    if (!strcmp(name, "scene.photo3d.cancel")) return P3HandleCancel(args);
    if (!strcmp(name, "scene.photo3d.job_status") || !strcmp(name, "scene.photo3d.get"))
        return P3HandleJobRead(P3JStr3(args, "job_id", "id", "model_id"));
    if (!strcmp(name, "scene.photo3d.list")) return P3HandleList(args);
    if (!strcmp(name, "scene.photo3d.apply")) return P3HandleApply(args);
    if (!strcmp(name, "scene.photo3d.delete")) return P3HandleDelete(args);
    if (!strcmp(name, "scene.photo3d.export")) return P3HandleExport(args);
    if (!strcmp(name, "scene.photo3d.engines")) return P3HandleEngines(args);
    if (!strcmp(name, "scene.photo3d.config")) return P3HandleConfig(args);
    return NULL;
}




