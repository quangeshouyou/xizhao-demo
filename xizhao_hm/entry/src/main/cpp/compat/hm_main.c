/* 鸿蒙端后端启动入口：替换 Windows 版 main.c 的 Win32 窗口/WebView2 壳，直接启动 4 个本地服务。 */
#include "ohos_compat.h"
#include "db.h"
#include "ai.h"
#include "agents.h"
#include "sync_server.h"
#include "agent_api.h"
#include "ingest_api.h"
#include "voice_identity_api.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <ctype.h>
#include <unistd.h>

static int g_started = 0;
static void BootLog(const char* msg);

/* 旧数据/种子库可能保存了 Windows 绝对路径（如 E:\yixiang\c_app\data\models\...）。
 * 鸿蒙端没有盘符路径，这里在启动时把能映射到当前数据目录且目标文件确实存在的
 * 记录改写为鸿蒙设备上的真实路径，避免现场3D/入库文件因路径越界被拒（403）。 */
static int xm_find_marker(const char* s, const char* marker, const char** out_tail) {
    size_t ml = strlen(marker);
    for (const char* p = s; *p; p++) {
        size_t i = 0;
        while (i < ml && p[i] && tolower((unsigned char)p[i]) == tolower((unsigned char)marker[i])) i++;
        if (i == ml) { if (out_tail) *out_tail = p + ml; return 1; }
    }
    return 0;
}

static void xm_migrate_table(const char* table, const char* col, const char* marker,
                             const char* dataDirU8) {
    char sql[256];
    snprintf(sql, sizeof(sql), "SELECT id, COALESCE(%s,'') FROM %s", col, table);
    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) return;
    /* 先收集需要更新的行，避免边遍历边写同一张表 */
    char* ids[256];
    char* news[256];
    int n = 0;
    while (S.step(st) == SQLITE_ROW && n < 256) {
        const char* id = (const char*)S.column_text(st, 0);
        const char* raw = (const char*)S.column_text(st, 1);
        if (!id || !raw || !raw[0]) continue;
        char norm[2048];
        size_t rl = strlen(raw);
        if (rl >= sizeof(norm)) continue;
        for (size_t i = 0; i <= rl; i++) norm[i] = (raw[i] == '\\') ? '/' : raw[i];
        const char* tail = NULL;
        char marker1[64], marker2[64];
        snprintf(marker1, sizeof(marker1), "%s/", marker);
        snprintf(marker2, sizeof(marker2), "/%s/", marker);
        if (!xm_find_marker(norm, marker2, &tail) && !xm_find_marker(norm, marker1, &tail)) continue;
        char cand[2400];
        snprintf(cand, sizeof(cand), "%s/%s/%s", dataDirU8, marker, tail);
        /* 目标文件必须真实存在才改写；否则保留原值交给上层明确报路径错误 */
        if (access(cand, F_OK) != 0) continue;
        /* 已是当前路径则跳过 */
        if (strcmp(raw, cand) == 0) continue;
        ids[n] = strdup(id);
        news[n] = strdup(cand);
        if (ids[n] && news[n]) n++;
    }
    S.finalize(st);
    if (n > 0) {
        char usql[256];
        snprintf(usql, sizeof(usql), "UPDATE %s SET %s=? WHERE id=?", table, col);
        for (int i = 0; i < n; i++) {
            sqlite3_stmt* up = NULL;
            if (ids[i] && news[i] && S.prepare_v2(g_db, usql, -1, &up, NULL) == SQLITE_OK) {
                S.bind_text(up, 1, news[i], -1, SQLITE_TRANSIENT);
                S.bind_text(up, 2, ids[i], -1, SQLITE_TRANSIENT);
                S.step(up);
                S.finalize(up);
            }
            free(ids[i]); free(news[i]);
        }
        char logm[128];
        snprintf(logm, sizeof(logm), "path migrate %s.%s rows=%d", table, col, n);
        BootLog(logm);
    }
}

static void XzOhosMigrateLegacyPaths(void) {
    char* dir = W2U8_Alloc(g_dataDir);
    if (!dir || !dir[0]) { free(dir); return; }
    xm_migrate_table("scene_models", "model_path", "models", dir);
    xm_migrate_table("evidence_items", "model_path", "models", dir);
    xm_migrate_table("evidence_items", "thumb_path", "models", dir);
    xm_migrate_table("ingested_files", "path", "ingest", dir);
    free(dir);
}

/* 豆包 Seeduplex 3.0 全双工仅接受 jupiter 系列音色；旧库/旧版设置里的 uranus/mars
 * 音色会导致 call.start 被服务端拒绝。启动时把不兼容的 tts3_voice 迁移为默认 jupiter。 */
static void XzOhosMigrateVoiceDefaults(void) {
    const char* params[1] = { "zh_female_vv_jupiter_bigtts" };
    int changes = 0;
    if (DbRunEx("UPDATE app_settings SET v=? WHERE k='tts3_voice' AND v<>'' AND v NOT LIKE '%jupiter%'",
                params, 1, &changes) && changes > 0) {
        char logm[128];
        snprintf(logm, sizeof(logm), "voice tts3_voice migrated to jupiter rows=%d", changes);
        BootLog(logm);
    }
}

/* 启动诊断日志：XizhaoSetBaseDir 已 chdir 到数据目录，相对路径即数据目录下 boot.log */
static void BootLog(const char* msg) {
    FILE* f = fopen("boot.log", "a");
    if (f) { fprintf(f, "%s\n", msg); fclose(f); }
}

/* 供 db.c 等在鸿蒙编译分支中打点，定位启动卡死阶段 */
void XzOhosBootLog(const char* msg) { BootLog(msg); }

typedef int (*XzStartFn)(int, char*, int);

/* 快速重启（崩溃恢复/重装后立即拉起）时旧进程端口释放可能有延迟：仅对"端口已被占用"
 * 做短暂重试并记录日志；其他错误（参数/套接字创建/监听失败）立即失败，不再盲目重试。 */
static int XzIsAddrBusyErr(const char* err) {
    if (!err) return 0;
    return strstr(err, "已被占用") != NULL || strstr(err, "10048") != NULL ||
           strstr(err, "EADDRINUSE") != NULL || strstr(err, "错误码 98") != NULL;
}

static int XzStartRetry(XzStartFn fn, const char* name, int port, char* err, int ecap) {
    for (int i = 0; i < 20; i++) {
        if (err && ecap > 0) err[0] = 0;
        if (fn(port, err, ecap)) return 1;
        if (!XzIsAddrBusyErr(err)) break;
        if (i == 0 || i == 19) {
            char logm[420];
            snprintf(logm, sizeof(logm), "%s port %d bind busy, retry %d: %.220s",
                     name, port, i + 1, err ? err : "");
            BootLog(logm);
        }
        Sleep(150);
    }
    {
        char logm[520];
        snprintf(logm, sizeof(logm), "%s start FAIL port=%d err=%.300s",
                 name, port, err ? err : "");
        BootLog(logm);
    }
    fprintf(stderr, "%s: %s\n", name, err ? err : "");
    return 0;
}

int XizhaoBackendStart(const char* dataDir) {
    if (g_started) return 0;
    if (!dataDir || !*dataDir) return -1;
    XizhaoSetBaseDir(dataDir);
    BootLog("1 setBaseDir ok");
    if (!DbOpen()) { BootLog("DbOpen FAIL"); return -2; }
    BootLog("2 DbOpen ok");
    XzOhosMigrateLegacyPaths();
    XzOhosMigrateVoiceDefaults();
    AiInit();
    BootLog("3 AiInit ok");
    AgentRecoverStaleProposals();
    BootLog("4 Recover ok");
    {
        char serr[256] = {0};
        int sSync = 0, sAgent = 0, sIngest = 0, sVoice = 0;
        int rc = 0;
        if (!(sSync = XzStartRetry(SyncServerStart, "sync", 8765, serr, sizeof(serr)))) { rc = -3; goto fail; }
        BootLog("5 sync 8765 ok");
        if (!(sAgent = XzStartRetry(AgentApiStart, "agent", 8766, serr, sizeof(serr)))) { rc = -4; goto fail; }
        BootLog("6 agent 8766 ok");
        if (!(sIngest = XzStartRetry(IngestApiStart, "ingest", 8767, serr, sizeof(serr)))) { rc = -5; goto fail; }
        BootLog("7 ingest 8767 ok");
        if (!(sVoice = XzStartRetry(VoiceIdentityApiStart, "voice", 8768, serr, sizeof(serr)))) { rc = -6; goto fail; }
        BootLog("8 voice 8768 ok");
        g_started = 1;
        BootLog("9 backend started");
        return 0;
    fail:
        /* 任一服务端口冲突/启动失败：回收已启动服务，避免残留半启动线程和端口占用 */
        BootLog("backend start failed, rolling back started services");
        if (sVoice) VoiceIdentityApiStop();
        if (sIngest) IngestApiStop();
        if (sAgent) AgentApiStop();
        if (sSync) SyncServerStop();
        DbClose();
        return rc;
    }
}

int XizhaoBackendStop(void) {
    if (!g_started) return 0;
    SyncServerStop();
    AgentApiStop();
    IngestApiStop();
    VoiceIdentityApiStop();
    DbClose();
    g_started = 0;
    return 0;
}

const char* XizhaoBackendVersion(void) {
    return "7.0.2-harmony";
}
