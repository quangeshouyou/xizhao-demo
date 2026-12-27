/* 犀照·鸿蒙取证插件原生实现：分派入口
 * 协议与 Python 插件一致：读取 job.json -> 按 pluginId 分派 -> 输出 NDJSON 到 out 路径。
 * 返回值：1 表示已执行（*exitCode 有效，0 成功 / 2 输入错误 / 3 内部错误）；
 *         0 表示无法启动（err 有说明，对应 forensics.c 的 E_PYTHON 语义）。 */
#include "xz_fx_common.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

extern int XzFxRunApk(XzFxCtx* c, const char* input_path);
extern int XzFxRunEvtx(XzFxCtx* c, const char* input_path);
extern int XzFxRunPcap(XzFxCtx* c, const char* input_path);
extern int XzFxRunUfdr(XzFxCtx* c, const char* input_path);
extern int XzFxRunMobile(XzFxCtx* c, const char* input_path);

static void write_stderr_file(const char* path, const char* text) {
    if (!path || !path[0]) return;
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static const char* job_str(cJSON* job, const char* key) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(job, key);
    if (it && cJSON_IsString(it) && it->valuestring) return it->valuestring;
    return "";
}

static char* path_basename_dup(const char* p) {
    if (!p) return XzFxStrDup("");
    const char* s1 = strrchr(p, '/');
    const char* s2 = strrchr(p, '\\');
    const char* b = p;
    if (s1) b = s1 + 1;
    if (s2 && s2 + 1 > b) b = s2 + 1;
    return XzFxStrDup(b);
}

int XzForensicsRunPlugin(const char* pluginId, const char* jobJsonPath,
                         const char* outNdjsonPath, const char* errPath,
                         int timeoutSec, int* exitCode, int* timedOut,
                         char* err, int ecap) {
    if (exitCode) *exitCode = -1;
    if (timedOut) *timedOut = 0;
    if (err && ecap > 0) err[0] = 0;
    if (!pluginId || !jobJsonPath || !outNdjsonPath) {
        if (err) snprintf(err, (size_t)ecap, "参数无效");
        return 0;
    }
    size_t jlen = 0;
    int too_large = 0;
    unsigned char* jtext = XzFxReadFileAll(jobJsonPath, &jlen, 16ULL * 1024 * 1024, &too_large);
    if (!jtext) {
        char msg[256];
        snprintf(msg, sizeof(msg), "E_BAD_INPUT: job.json 读取失败: %s\n",
                 too_large ? "file too large" : "No such file or directory");
        write_stderr_file(errPath, msg);
        if (exitCode) *exitCode = 2;
        return 1;
    }
    cJSON* job = cJSON_Parse((const char*)jtext);
    free(jtext);
    if (!job || !cJSON_IsObject(job)) {
        if (job) cJSON_Delete(job);
        write_stderr_file(errPath, "E_BAD_INPUT: job.json 读取失败: invalid JSON\n");
        if (exitCode) *exitCode = 2;
        return 1;
    }
    const char* input_path = job_str(job, "input_path");
    const char* job_id = job_str(job, "job_id");
    const char* case_id = job_str(job, "case_id");
    const char* source_file = job_str(job, "source_file");
    const char* input_sha = job_str(job, "input_sha256");
    char* src_owned = NULL;
    if (!source_file || !source_file[0]) {
        src_owned = path_basename_dup(input_path);
        source_file = src_owned ? src_owned : "";
    }
    int max_entities = 100000;
    cJSON* lim = cJSON_GetObjectItemCaseSensitive(job, "limits");
    if (lim && cJSON_IsObject(lim)) {
        cJSON* me = cJSON_GetObjectItemCaseSensitive(lim, "max_entities");
        if (me && cJSON_IsNumber(me) && me->valuedouble > 0) max_entities = (int)me->valuedouble;
    }
    XzFxCtx ctx;
    int timeout_ms = timeoutSec > 0 ? timeoutSec * 1000 : 60000;
    if (!XzFxCtxOpen(&ctx, pluginId, "1.0.0", job_id, case_id, source_file, input_sha, input_sha,
                     max_entities, outNdjsonPath, timeout_ms)) {
        if (err) snprintf(err, (size_t)ecap, "无法创建插件输出文件");
        cJSON_Delete(job);
        free(src_owned);
        return 0;
    }
    int rc = 3;
    if (strcmp(pluginId, "apk") == 0) rc = XzFxRunApk(&ctx, input_path);
    else if (strcmp(pluginId, "evtx") == 0) rc = XzFxRunEvtx(&ctx, input_path);
    else if (strcmp(pluginId, "pcap") == 0) rc = XzFxRunPcap(&ctx, input_path);
    else if (strcmp(pluginId, "ufdr") == 0) rc = XzFxRunUfdr(&ctx, input_path);
    else if (strcmp(pluginId, "mobile") == 0) rc = XzFxRunMobile(&ctx, input_path);
    else {
        XzFxFail(&ctx, "E_BAD_INPUT", "未知插件 ID");
        rc = 2;
    }
    int timed_out = ctx.timed_out;
    if (ctx.write_error && rc == 0) rc = 3;
    if (timed_out) {
        if (timedOut) *timedOut = 1;
        if (exitCode) *exitCode = -1;
        if (err) snprintf(err, (size_t)ecap, "插件执行超时（%d 秒），已终止进程树", timeoutSec);
    } else {
        if (exitCode) *exitCode = rc;
        if (rc == 2) {
            char msg[128];
            snprintf(msg, sizeof(msg), "E_BAD_INPUT: %s parse failed\n", pluginId);
            write_stderr_file(errPath, msg);
        } else if (rc == 3) {
            char msg[128];
            snprintf(msg, sizeof(msg), "E_INTERNAL: %s parse exception\n", pluginId);
            write_stderr_file(errPath, msg);
        } else {
            write_stderr_file(errPath, "");
        }
    }
    XzFxCtxClose(&ctx);
    cJSON_Delete(job);
    free(src_owned);
    return 1;
}
