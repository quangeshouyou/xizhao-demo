#define _CRT_SECURE_NO_WARNINGS
#include "recon3d.h"
#include "db.h"
#include "ai.h"
#include "httpjson.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>

/* HTTP 响应缓冲区（重建任务响应只含状态与结果 URL，256KB 足够） */
#define RECON_HTTP_BUF (256 * 1024)

/* 复制字符串并保证以 0 结尾 */
static void CopyS(char* d, int cap, const char* s) {
    if (!d || cap <= 0) return;
    _snprintf(d, (size_t)cap, "%s", s ? s : "");
    d[cap - 1] = 0;
}

/* 格式化错误信息并强制结尾 */
static void SetErr(char* err, int ecap, const char* fmt, ...) {
    if (!err || ecap <= 0) return;
    va_list ap;
    va_start(ap, fmt);
    _vsnprintf(err, (size_t)ecap, fmt, ap);
    err[ecap - 1] = 0;
    va_end(ap);
}

/* 失败响应：{"ok":false,"message":"..."}，同时把信息写入 err */
static char* FailJson(const char* msg, char* err, int ecap) {
    if (err && ecap > 0) CopyS(err, ecap, msg);
    cJSON* o = cJSON_CreateObject();
    if (!o) return NULL;
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", msg ? msg : "失败");
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* 把任务记录组装成 job 对象；result_json 为已存的结果 JSON 文本 */
static cJSON* JobObj(const char* id, const char* provider, const char* case_id,
                     const char* status, const char* result_json, const char* error,
                     const char* created, const char* updated) {
    cJSON* j = cJSON_CreateObject();
    if (!j) return NULL;
    cJSON_AddStringToObject(j, "id", id ? id : "");
    cJSON_AddStringToObject(j, "provider_job_id", provider ? provider : "");
    cJSON_AddStringToObject(j, "case_id", case_id ? case_id : "");
    cJSON_AddStringToObject(j, "status", status ? status : "");
    cJSON_AddStringToObject(j, "error", error ? error : "");
    cJSON_AddStringToObject(j, "created_at", created ? created : "");
    cJSON_AddStringToObject(j, "updated_at", updated ? updated : "");
    if (result_json && result_json[0]) {
        cJSON* r = cJSON_Parse(result_json);
        if (r) cJSON_AddItemToObject(j, "result", r);
        else cJSON_AddStringToObject(j, "result", result_json); /* 容忍脏数据，原样保留 */
    } else {
        cJSON_AddNullToObject(j, "result");
    }
    return j;
}

/* 成功响应：{"ok":true[,"message":"..."],"job":{...}} */
static char* OkJobJson(cJSON* job, const char* message) {
    cJSON* o = cJSON_CreateObject();
    if (!o) { if (job) cJSON_Delete(job); return NULL; }
    cJSON_AddBoolToObject(o, "ok", 1);
    if (message && message[0]) cJSON_AddStringToObject(o, "message", message);
    if (job) cJSON_AddItemToObject(o, "job", job);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}

/* 单参数标量查询 */
static char* Q1(const char* sql, const char* p) {
    const char* ps[1] = { p };
    return DbScalar(sql, ps, 1);
}

/* 建表（由于不允许改动 db.c 的 schema，这里按需创建） */
static int EnsureTable(void) {
    if (!g_db) return 0;
    if (!DbRun("CREATE TABLE IF NOT EXISTS recon_jobs(id TEXT PRIMARY KEY, provider_job_id TEXT, "
               "case_id TEXT, status TEXT, result_json TEXT, error TEXT, created_at TEXT, updated_at TEXT)",
               NULL, 0))
        return 0;
    DbRun("CREATE INDEX IF NOT EXISTS ix_recon_jobs_case ON recon_jobs(case_id)", NULL, 0);
    return 1;
}

/* 读取配置；base 去掉末尾斜杠，model 缺省 3dgs */
static void LoadCfg(char* base, int bcap, char* key, int kcap, char* model, int mcap) {
    AiGetSetting("recon_base", base, bcap);
    AiGetSetting("recon_model", model, mcap);
    AiGetSecret("recon_key", key, kcap);
    base[bcap - 1] = 0;
    key[kcap - 1] = 0;
    model[mcap - 1] = 0;
    if (!model[0]) CopyS(model, mcap, "3dgs");
    size_t n = strlen(base);
    while (n > 0 && (base[n - 1] == '/' || base[n - 1] == ' ')) base[--n] = 0;
}

/* 复制最多 300 个 UTF-8 字符（不截断多字节序列），换行替换为空格 */
static void Clip300(const char* s, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!s) return;
    const unsigned char* p = (const unsigned char*)s;
    int j = 0, chars = 0;
    while (*p && chars < 300 && j < cap - 1) {
        unsigned char c = *p;
        int len = 1;
        if ((c & 0x80) == 0) len = 1;
        else if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (len > cap - 1 - j) break;
        int complete = 1;
        for (int k = 1; k < len; k++) if (!p[k]) { complete = 0; break; }
        if (!complete) break;
        for (int k = 0; k < len; k++)
            out[j++] = (p[k] == '\n' || p[k] == '\r') ? ' ' : (char)p[k];
        p += len;
        chars++;
    }
    out[j] = 0;
}

/* HTTP 失败信息：状态码 + 响应前 300 字（传输失败时为 -1） */
static void HttpMessage(char* out, int cap, int status, const char* resp, const char* transport) {
    char snip[1204];
    Clip300(resp, snip, sizeof(snip));
    if (status < 0)
        SetErr(out, cap, "HTTP 请求失败（状态码 -1）：%s%s%s",
               transport ? transport : "", snip[0] ? " | " : "", snip);
    else if (snip[0])
        SetErr(out, cap, "HTTP %d：%s", status, snip);
    else
        SetErr(out, cap, "HTTP %d：响应为空", status);
}

/* 对 URL 路径片段做百分号编码；成功返回 1，缓冲区不足返回 0 */
static int UrlEncSeg(const char* in, char* out, int cap) {
    static const char* hex = "0123456789ABCDEF";
    int j = 0;
    for (const unsigned char* p = (const unsigned char*)(in ? in : ""); *p; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            if (j + 1 >= cap) { out[j] = 0; return 0; }
            out[j++] = (char)c;
        } else {
            if (j + 3 >= cap) { out[j] = 0; return 0; }
            out[j++] = '%';
            out[j++] = hex[c >> 4];
            out[j++] = hex[c & 15];
        }
    }
    out[j] = 0;
    return 1;
}

/* 组装 Authorization 头；无 key 时只保留 Content-Type */
static void BuildHeaders(const char* key, char* headers, int cap) {
    if (key && key[0])
        _snprintf(headers, (size_t)cap,
                  "Content-Type: application/json\r\nAuthorization: Bearer %s\r\n", key);
    else
        CopyS(headers, cap, "Content-Type: application/json\r\n");
    headers[cap - 1] = 0;
}

char* ReconSubmit(const char* case_id, const char* images_json, char* err, int ecap) {
    char* out = NULL;
    cJSON* imgs = NULL;
    cJSON* body = NULL;
    cJSON* root = NULL;
    cJSON* job = NULL;
    char* payload = NULL;
    char* resp = NULL;
    char* result_json = NULL;
    char base[1024] = {0}, key[1024] = {0}, model[128] = {0};

    if (err && ecap > 0) err[0] = 0;
    if (!g_db) return FailJson("数据库未就绪", err, ecap);

    LoadCfg(base, sizeof(base), key, sizeof(key), model, sizeof(model));
    if (!base[0])
        return FailJson("未配置 3DGS 重建服务（recon_base/recon_key）", err, ecap);
    if (!images_json || !images_json[0])
        return FailJson("images_json 为空", err, ecap);

    imgs = cJSON_Parse(images_json);
    if (!imgs || !cJSON_IsArray(imgs)) {
        cJSON_Delete(imgs);
        return FailJson("images_json 不是有效的 JSON 数组", err, ecap);
    }
    int count = cJSON_GetArraySize(imgs);
    if (count <= 0) {
        cJSON_Delete(imgs);
        return FailJson("images_json 不能为空数组", err, ecap);
    }
    for (int i = 0; i < count; i++) {
        cJSON* it = cJSON_GetArrayItem(imgs, i);
        if (!it || !cJSON_IsString(it) || !it->valuestring) {
            char emsg[160];
            SetErr(emsg, sizeof(emsg), "images 第 %d 项不是字符串（应为 data URI 或 base64）", i + 1);
            cJSON_Delete(imgs);
            return FailJson(emsg, err, ecap);
        }
    }
    if (!EnsureTable()) {
        cJSON_Delete(imgs);
        return FailJson("重建任务表初始化失败", err, ecap);
    }

    body = cJSON_CreateObject();
    if (!body) {
        cJSON_Delete(imgs);
        return FailJson("内存不足", err, ecap);
    }
    cJSON_AddStringToObject(body, "type", "3dgs");
    cJSON_AddStringToObject(body, "model", model);
    cJSON_AddStringToObject(body, "case_id", case_id ? case_id : "");
    cJSON_AddItemToObject(body, "images", imgs); /* 所有权转移给 body */
    imgs = NULL;
    payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    body = NULL;
    if (!payload) {
        out = FailJson("请求体序列化失败", err, ecap);
        goto done;
    }

    char url[2048];
    int un = _snprintf(url, sizeof(url), "%s/jobs", base);
    if (un < 0 || (size_t)un >= sizeof(url)) {
        out = FailJson("服务地址过长", err, ecap);
        goto done;
    }
    char headers[1600];
    BuildHeaders(key, headers, sizeof(headers));

    resp = (char*)malloc(RECON_HTTP_BUF);
    if (!resp) {
        out = FailJson("内存不足", err, ecap);
        goto done;
    }
    char terr[512] = {0};
    int status = HttpJsonPost(url, headers, payload, resp, RECON_HTTP_BUF, terr, sizeof(terr));
    if (status < 0 || status < 200 || status >= 300) {
        char emsg[2200];
        HttpMessage(emsg, sizeof(emsg), status, resp, terr);
        out = FailJson(emsg, err, ecap);
        goto done;
    }

    root = cJSON_Parse(resp);
    if (!root) {
        char snip[1204];
        char emsg[1400];
        Clip300(resp, snip, sizeof(snip));
        SetErr(emsg, sizeof(emsg), "HTTP %d：响应不是有效 JSON：%s", status, snip);
        out = FailJson(emsg, err, ecap);
        goto done;
    }
    cJSON* jid = cJSON_GetObjectItemCaseSensitive(root, "id");
    if (!jid || !cJSON_IsString(jid) || !jid->valuestring || !jid->valuestring[0]) {
        out = FailJson("服务响应缺少任务 id，无法入库", err, ecap);
        goto done;
    }
    const char* provider = jid->valuestring;

    cJSON* jst = cJSON_GetObjectItemCaseSensitive(root, "status");
    /* 字段缺失时按已受理记录为 queued；不伪造任何后续进度 */
    const char* pstatus = (jst && cJSON_IsString(jst) && jst->valuestring && jst->valuestring[0])
                          ? jst->valuestring : "queued";
    cJSON* jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
    const char* perr = (jerr && cJSON_IsString(jerr) && jerr->valuestring) ? jerr->valuestring : "";
    cJSON* jres = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (jres && !cJSON_IsNull(jres)) result_json = cJSON_PrintUnformatted(jres);

    char lid[64], at[32];
    NewId("recon", lid, sizeof(lid));
    NowStr(at, sizeof(at));
    const char* ps[8] = { lid, provider, case_id ? case_id : "", pstatus,
                          result_json ? result_json : "", perr, at, at };
    if (!DbRun("INSERT INTO recon_jobs(id,provider_job_id,case_id,status,result_json,error,created_at,updated_at) "
               "VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
        char emsg[512];
        SetErr(emsg, sizeof(emsg),
               "任务已在服务端创建（provider_job_id=%s），但本地入库失败", provider);
        out = FailJson(emsg, err, ecap);
        goto done;
    }
    Audit("admin", "RECON_SUBMITTED", "recon_job", lid, pstatus);
    job = JobObj(lid, provider, case_id, pstatus, result_json, perr, at, at);
    out = OkJobJson(job, "已提交 3DGS 重建任务");
    job = NULL; /* OkJobJson 已接管所有权 */

done:
    if (job) cJSON_Delete(job);
    if (root) cJSON_Delete(root);
    if (imgs) cJSON_Delete(imgs);
    if (body) cJSON_Delete(body);
    free(payload);
    free(resp);
    free(result_json);
    return out;
}

char* ReconStatus(const char* job_id, char* err, int ecap) {
    char* out = NULL;
    char* provider = NULL;
    char* oldStatus = NULL;
    char* oldResult = NULL;
    char* oldError = NULL;
    char* caseId = NULL;
    char* created = NULL;
    char* resp = NULL;
    char* newResult = NULL;
    char* newError = NULL;
    cJSON* root = NULL;
    cJSON* job = NULL;
    char base[1024] = {0}, key[1024] = {0}, model[128] = {0};

    if (err && ecap > 0) err[0] = 0;
    if (!g_db) return FailJson("数据库未就绪", err, ecap);
    if (!job_id || !job_id[0]) return FailJson("缺少任务 id", err, ecap);
    if (!EnsureTable()) return FailJson("重建任务表初始化失败", err, ecap);

    provider = Q1("SELECT COALESCE(provider_job_id,'') FROM recon_jobs WHERE id=?", job_id);
    if (!provider) {
        out = FailJson("任务不存在", err, ecap);
        goto done;
    }
    if (!provider[0]) {
        out = FailJson("任务缺少 provider_job_id，无法刷新", err, ecap);
        goto done;
    }
    oldStatus = Q1("SELECT COALESCE(status,'') FROM recon_jobs WHERE id=?", job_id);
    oldResult = Q1("SELECT COALESCE(result_json,'') FROM recon_jobs WHERE id=?", job_id);
    oldError = Q1("SELECT COALESCE(error,'') FROM recon_jobs WHERE id=?", job_id);
    caseId = Q1("SELECT COALESCE(case_id,'') FROM recon_jobs WHERE id=?", job_id);
    created = Q1("SELECT COALESCE(created_at,'') FROM recon_jobs WHERE id=?", job_id);
    if (!oldStatus || !oldResult || !oldError || !caseId || !created) {
        out = FailJson("读取本地任务失败", err, ecap);
        goto done;
    }

    LoadCfg(base, sizeof(base), key, sizeof(key), model, sizeof(model));
    if (!base[0]) {
        out = FailJson("未配置 3DGS 重建服务（recon_base/recon_key）", err, ecap);
        goto done;
    }

    char enc[1024];
    char url[2048];
    if (!UrlEncSeg(provider, enc, sizeof(enc))) {
        out = FailJson("provider_job_id 过长，无法拼装查询地址", err, ecap);
        goto done;
    }
    int un = _snprintf(url, sizeof(url), "%s/jobs/%s", base, enc);
    if (un < 0 || (size_t)un >= sizeof(url)) {
        out = FailJson("服务地址过长", err, ecap);
        goto done;
    }
    char headers[1600];
    BuildHeaders(key, headers, sizeof(headers));

    resp = (char*)malloc(RECON_HTTP_BUF);
    if (!resp) {
        out = FailJson("内存不足", err, ecap);
        goto done;
    }
    char terr[512] = {0};
    int status = HttpJsonGet(url, headers, resp, RECON_HTTP_BUF, terr, sizeof(terr));
    if (status < 0 || status < 200 || status >= 300) {
        /* 非 2xx / 传输失败：不更新本地任务，保持原有真实状态 */
        char emsg[2200];
        HttpMessage(emsg, sizeof(emsg), status, resp, terr);
        out = FailJson(emsg, err, ecap);
        goto done;
    }

    root = cJSON_Parse(resp);
    if (!root) {
        char snip[1204];
        char emsg[1400];
        Clip300(resp, snip, sizeof(snip));
        SetErr(emsg, sizeof(emsg), "HTTP %d：响应不是有效 JSON：%s", status, snip);
        out = FailJson(emsg, err, ecap);
        goto done;
    }

    /* 响应字段缺失时保留本地旧值 */
    const char* pstatus = (oldStatus && oldStatus[0]) ? oldStatus : "";
    cJSON* jst = cJSON_GetObjectItemCaseSensitive(root, "status");
    if (jst && cJSON_IsString(jst) && jst->valuestring && jst->valuestring[0])
        pstatus = jst->valuestring;

    cJSON* jres = cJSON_GetObjectItemCaseSensitive(root, "result");
    if (jres) {
        if (cJSON_IsNull(jres)) newResult = _strdup("");
        else newResult = cJSON_PrintUnformatted(jres);
        if (!newResult) newResult = _strdup(oldResult ? oldResult : "");
    } else {
        newResult = _strdup(oldResult ? oldResult : "");
    }

    cJSON* jerr = cJSON_GetObjectItemCaseSensitive(root, "error");
    if (jerr) {
        if (cJSON_IsString(jerr) && jerr->valuestring) newError = _strdup(jerr->valuestring);
        else if (cJSON_IsNull(jerr)) newError = _strdup("");
        else newError = _strdup(oldError ? oldError : "");
    } else if (pstatus && strcmp(pstatus, "succeeded") == 0) {
        newError = _strdup(""); /* 成功且未带 error 时清空旧错误 */
    } else {
        newError = _strdup(oldError ? oldError : "");
    }
    if (!newResult) newResult = _strdup("");
    if (!newError) newError = _strdup("");

    char at[32];
    NowStr(at, sizeof(at));
    const char* ps[5] = { pstatus, newResult, newError, at, job_id };
    if (!DbRun("UPDATE recon_jobs SET status=?, result_json=?, error=?, updated_at=? WHERE id=?", ps, 5)) {
        out = FailJson("重建服务已返回，但本地任务更新失败", err, ecap);
        goto done;
    }
    Audit("admin", "RECON_STATUS", "recon_job", job_id, pstatus);

    job = JobObj(job_id, provider, caseId, pstatus, newResult, newError, created, at);
    out = OkJobJson(job, NULL);
    job = NULL; /* OkJobJson 已接管所有权 */

done:
    if (job) cJSON_Delete(job);
    if (root) cJSON_Delete(root);
    free(provider);
    free(oldStatus);
    free(oldResult);
    free(oldError);
    free(caseId);
    free(created);
    free(resp);
    free(newResult);
    free(newError);
    return out;
}

char* ReconList(const char* case_id) {
    if (!g_db) return FailJson("数据库未就绪", NULL, 0);
    if (!EnsureTable()) return FailJson("重建任务表初始化失败", NULL, 0);

    cJSON* arr = cJSON_CreateArray();
    if (!arr) return FailJson("内存不足", NULL, 0);

    static const char* fields =
        "SELECT id,COALESCE(provider_job_id,''),COALESCE(case_id,''),COALESCE(status,''),"
        "COALESCE(result_json,''),COALESCE(error,''),COALESCE(created_at,''),COALESCE(updated_at,'') "
        "FROM recon_jobs ";
    char sql[512];
    int useCase = (case_id && case_id[0]) ? 1 : 0;
    if (useCase)
        _snprintf(sql, sizeof(sql), "%sWHERE case_id=? ORDER BY created_at DESC, rowid DESC", fields);
    else
        _snprintf(sql, sizeof(sql), "%sORDER BY created_at DESC, rowid DESC", fields);
    sql[sizeof(sql) - 1] = 0;

    sqlite3_stmt* st = NULL;
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
        cJSON_Delete(arr);
        return FailJson("查询重建任务失败", NULL, 0);
    }
    if (useCase) S.bind_text(st, 1, case_id, -1, SQLITE_TRANSIENT);

    while (S.step(st) == SQLITE_ROW) {
        const char* v[8];
        for (int i = 0; i < 8; i++) v[i] = (const char*)S.column_text(st, i);
        cJSON* j = JobObj(v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]);
        if (j) cJSON_AddItemToArray(arr, j);
    }
    S.finalize(st);

    cJSON* o = cJSON_CreateObject();
    if (!o) {
        cJSON_Delete(arr);
        return FailJson("内存不足", NULL, 0);
    }
    cJSON_AddBoolToObject(o, "ok", 1);
    cJSON_AddItemToObject(o, "jobs", arr);
    char* s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s;
}
