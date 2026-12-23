/* scripts/test_scans_security.c - scans.c 安全加固单元测试（真实 SQLite，不依赖 HTTP）
 * 覆盖：join 过期/关闭、审计脱敏、设备令牌与会话/设备归属、块重放冲突与幂等、
 *       X-Chunk-SHA256 可选校验、merge 权限入口。
 * 用法：test_scans_security.exe  （在可写目录运行，会自动创建 ./data/xizhao.db）
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../db.h"
#include "../scans.h"
#include "../cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s (line %d)\n", msg, __LINE__); } \
} while (0)

static char* CallJson(char* (*fn)(cJSON*, int*), const char* json, int* st) {
    cJSON* a = cJSON_Parse(json);
    char* r = fn(a, st);
    cJSON_Delete(a);
    return r;
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}
static int JBool(cJSON* o, const char* k) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return it && cJSON_IsTrue(it);
}

static void Sha256HexBuf(const unsigned char* data, size_t len, char out[65]) {
    BCRYPT_ALG_HANDLE alg = NULL; BCRYPT_HASH_HANDLE h = NULL;
    unsigned char hash[32];
    static const char* hx = "0123456789abcdef";
    out[0] = 0;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0) != 0) return;
    if (BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0) != 0) { BCryptCloseAlgorithmProvider(alg, 0); return; }
    BCryptHashData(h, (PUCHAR)data, (ULONG)len, 0);
    if (BCryptFinishHash(h, hash, 32, 0) == 0) {
        for (int i = 0; i < 32; i++) { out[i*2] = hx[hash[i]>>4]; out[i*2+1] = hx[hash[i]&15]; }
        out[64] = 0;
    }
    BCryptDestroyHash(h); BCryptCloseAlgorithmProvider(alg, 0);
}

int main(void) {
    int st = 0;
    char path[1200];
    GetModuleFileNameA(NULL, path, sizeof(path) - 1);
    char* sl = strrchr(path, '\\');
    if (sl) *sl = 0;
    printf("workdir: %s\n", path);
    if (!DbOpen()) { printf("DbOpen failed\n"); return 2; }
    {
        const char* ps[2] = { "c1", "测试案件" };
        DbRun("INSERT OR REPLACE INTO cases(id,case_no,title,status) VALUES(?,?,?,'ACCEPTED')",
              (const char*[]){ "c1", "C1", "测试案件" }, 3);
        (void)ps;
    }

    printf("== create session ==\n");
    char* r = CallJson(ScanCreateSessionJson, "{\"case_id\":\"c1\",\"title\":\"sec-test\"}", &st);
    cJSON* j = cJSON_Parse(r);
    CHECK(st == 201 && j && JBool(j, "ok"), "创建会话成功");
    char sid[160] = {0}, jc[32] = {0};
    if (j) {
        snprintf(sid, sizeof(sid), "%s", JStr(j, "session_id"));
        snprintf(jc, sizeof(jc), "%s", JStr(j, "join_code"));
    }
    CHECK(sid[0] && strlen(jc) == 6 && JStr(j, "join_expires_at")[0], "返回 session_id/join_code/join_expires_at");
    cJSON_Delete(j); free(r);

    printf("== audit masking ==\n");
    {
        char* det = DbScalar("SELECT COALESCE(detail,'') FROM audit_events WHERE action='SCAN_SESSION_CREATED' AND resource_id=? ORDER BY seq DESC LIMIT 1",
                             (const char*[]){ sid }, 1);
        CHECK(det && strstr(det, "******") && !strstr(det, jc), "审计 detail 不包含 join_code 明文");
        free(det);
    }
    {
        char* exp = DbScalar("SELECT COALESCE(join_expires_at,'') FROM scan_sessions WHERE id=?",
                             (const char*[]){ sid }, 1);
        CHECK(exp && strlen(exp) == 19, "DB 存储 join_expires_at");
        free(exp);
    }

    printf("== join ==\n");
    char ta[64] = {0}, tb[64] = {0}, didA[128] = {0}, didB[128] = {0};
    {
        char body[128];
        snprintf(body, sizeof(body), "{\"join_code\":\"%s\",\"device_name\":\"A\"}", jc);
        r = CallJson(ScanJoinSessionJson, body, &st);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok") && strlen(JStr(j, "device_token")) == 32, "设备A加入成功");
        if (j) { snprintf(ta, sizeof(ta), "%s", JStr(j, "device_token")); snprintf(didA, sizeof(didA), "%s", JStr(j, "device_id")); }
        cJSON_Delete(j); free(r);
        r = CallJson(ScanJoinSessionJson, body, &st);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok"), "设备B加入成功");
        if (j) { snprintf(tb, sizeof(tb), "%s", JStr(j, "device_token")); snprintf(didB, sizeof(didB), "%s", JStr(j, "device_id")); }
        cJSON_Delete(j); free(r);
    }
    {
        char expired_body[128];
        snprintf(expired_body, sizeof(expired_body), "{\"join_code\":\"%s\",\"device_name\":\"X\"}", jc);
        DbRun("UPDATE scan_sessions SET join_expires_at='2000-01-01 00:00:00' WHERE id=?",
              (const char*[]){ sid }, 1);
        r = CallJson(ScanJoinSessionJson, expired_body, &st);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !JBool(j, "ok") && !strcmp(JStr(j, "code"), "JOIN_EXPIRED"), "过期 join 返回 403 JOIN_EXPIRED");
        cJSON_Delete(j); free(r);
        DbRun("UPDATE scan_sessions SET join_expires_at='2099-01-01 00:00:00' WHERE id=?",
              (const char*[]){ sid }, 1);
        DbRun("UPDATE scan_sessions SET status='closed' WHERE id=?", (const char*[]){ sid }, 1);
        r = CallJson(ScanJoinSessionJson, expired_body, &st);
        j = cJSON_Parse(r);
        CHECK(st == 409 && j && !JBool(j, "ok") && !strcmp(JStr(j, "code"), "E_SESSION_CLOSED"), "已关闭会话拒绝 join");
        cJSON_Delete(j); free(r);
        DbRun("UPDATE scan_sessions SET status='open' WHERE id=?", (const char*[]){ sid }, 1);
    }

    printf("== cross-session / token ==\n");
    char sid2[160] = {0};
    {
        r = CallJson(ScanCreateSessionJson, "{\"case_id\":\"c1\",\"title\":\"sec-test-2\"}", &st);
        j = cJSON_Parse(r);
        if (j) snprintf(sid2, sizeof(sid2), "%s", JStr(j, "session_id"));
        cJSON_Delete(j); free(r);
        CHECK(sid2[0] && strcmp(sid2, sid) != 0, "创建第二个会话");
        char body[256];
        snprintf(body, sizeof(body), "{\"session_id\":\"%s\"}", sid2);
        r = ScanHeartbeatJson(ta, 1, (j = cJSON_Parse(body)), &st);
        {
            cJSON* hr = cJSON_Parse(r);
            CHECK(st == 401 && hr && !JBool(hr, "ok"), "设备A令牌不能心跳其他会话（回环 debug 也不降级）");
            cJSON_Delete(hr);
        }
        cJSON_Delete(j); free(r);
        r = ScanHeartbeatJson("wrong-token", 1, cJSON_Parse(body), &st);
        {
            cJSON* hr = cJSON_Parse(r);
            CHECK(st == 401, "提供错误令牌即使回环也拒绝");
            cJSON_Delete(hr);
        }
        free(r);
        r = ScanHeartbeatJson(NULL, 0, cJSON_Parse(body), &st);
        { cJSON* hr = cJSON_Parse(r); CHECK(st == 401, "无令牌非回环心跳拒绝"); cJSON_Delete(hr); }
        free(r);
    }

    printf("== fragment ownership / replay ==\n");
    const char* data = "ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\nend_header\n0 0 0\n";
    size_t dlen = strlen(data);
    char sha[65];
    Sha256HexBuf((const unsigned char*)data, dlen, sha);
    char body[512];
    snprintf(body, sizeof(body),
             "{\"session_id\":\"%s\",\"name\":\"a.ply\",\"bytes\":%zu,\"sha256\":\"%s\",\"chunk_size\":16,\"meta\":{}}",
             sid, dlen, sha);
    char uid[128] = {0};
    {
        cJSON* a = cJSON_Parse(body);
        r = ScanFragmentBeginJson(ta, 0, a, &st);
        cJSON_Delete(a);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok"), "设备A fragment_begin 成功");
        if (j) snprintf(uid, sizeof(uid), "%s", JStr(j, "upload_id"));
        cJSON_Delete(j); free(r);
    }
    {
        /* 设备B 用相同 fragment_id 复用 -> FORBIDDEN */
        char b2[600];
        snprintf(b2, sizeof(b2),
                 "{\"session_id\":\"%s\",\"fragment_id\":\"%s\",\"name\":\"a.ply\",\"bytes\":%zu,\"sha256\":\"%s\",\"chunk_size\":16,\"meta\":{}}",
                 sid, uid, dlen, sha);
        cJSON* a = cJSON_Parse(b2);
        r = ScanFragmentBeginJson(tb, 0, a, &st);
        cJSON_Delete(a);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !strcmp(JStr(j, "code"), "FORBIDDEN"), "跨设备复用 fragment 被拒绝 FORBIDDEN");
        cJSON_Delete(j); free(r);
    }
    /* 设备B 写设备A 的块 -> FORBIDDEN */
    {
        r = ScanFragmentChunkRaw(tb, 0, uid, 0, (const unsigned char*)data, 16, &st);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !strcmp(JStr(j, "code"), "FORBIDDEN"), "跨设备写 chunk 被拒绝 FORBIDDEN");
        cJSON_Delete(j); free(r);
    }
    /* 设备A 写第0块错误长度 -> 400 */
    {
        r = ScanFragmentChunkRaw(ta, 0, uid, 0, (const unsigned char*)data, 10, &st);
        j = cJSON_Parse(r);
        CHECK(st == 400 && j && !strcmp(JStr(j, "code"), "E_CHUNK_SIZE"), "块长度不符被拒绝");
        cJSON_Delete(j); free(r);
    }
    /* 正确写入第0块，重放相同内容幂等，重放不同内容冲突 */
    {
        r = ScanFragmentChunkRaw(ta, 0, uid, 0, (const unsigned char*)data, 16, &st);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok"), "第0块写入成功");
        cJSON_Delete(j); free(r);
        r = ScanFragmentChunkRaw(ta, 0, uid, 0, (const unsigned char*)data, 16, &st);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok") && JBool(j, "replayed"), "同 index 同内容重放幂等成功(replayed)");
        cJSON_Delete(j); free(r);
        r = ScanFragmentChunkRaw(ta, 0, uid, 0, (const unsigned char*)data, 10, &st);
        j = cJSON_Parse(r);
        CHECK(st == 409 && j && !strcmp(JStr(j, "code"), "E_CHUNK_CONFLICT"), "同 index 重放长度不同返回 409 E_CHUNK_CONFLICT");
        cJSON_Delete(j); free(r);
        char bad[16];
        memcpy(bad, data, 16);
        bad[0] = 'X';
        r = ScanFragmentChunkRaw(ta, 0, uid, 0, (const unsigned char*)bad, 16, &st);
        j = cJSON_Parse(r);
        CHECK(st == 409 && j && !strcmp(JStr(j, "code"), "E_CHUNK_CONFLICT"), "同 index 不同内容重放返回 409 E_CHUNK_CONFLICT");
        cJSON_Delete(j); free(r);
        /* 可选 X-Chunk-SHA256：错误摘要冲突 */
        char wrong[65];
        memset(wrong, '0', 64); wrong[64] = 0;
        r = ScanFragmentChunkRawEx(ta, 0, uid, 0, (const unsigned char*)data, 16, wrong, &st);
        j = cJSON_Parse(r);
        CHECK(st == 409, "X-Chunk-SHA256 不一致返回冲突");
        cJSON_Delete(j); free(r);
        char csha[65];
        Sha256HexBuf((const unsigned char*)data, 16, csha);
        r = ScanFragmentChunkRawEx(ta, 0, uid, 0, (const unsigned char*)data, 16, csha, &st);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok"), "X-Chunk-SHA256 一致放行");
        cJSON_Delete(j); free(r);
    }
    /* 写入其余块 */
    {
        size_t off = 16;
        int idx = 1;
        while (off < dlen) {
            size_t n = dlen - off; if (n > 16) n = 16;
            r = ScanFragmentChunkRaw(ta, 0, uid, idx, (const unsigned char*)data + off, n, &st);
            j = cJSON_Parse(r);
            CHECK(st == 200 && j && JBool(j, "ok"), "后续块写入成功");
            cJSON_Delete(j); free(r);
            off += n; idx++;
        }
    }
    /* 设备B finish 被拒，设备A finish 成功 */
    {
        char fb[256];
        snprintf(fb, sizeof(fb), "{\"upload_id\":\"%s\"}", uid);
        cJSON* a = cJSON_Parse(fb);
        r = ScanFragmentFinishJson(tb, 0, a, &st);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !strcmp(JStr(j, "code"), "FORBIDDEN"), "跨设备 finish 被拒绝 FORBIDDEN");
        cJSON_Delete(j); free(r);
        cJSON_Delete(a);
        a = cJSON_Parse(fb);
        r = ScanFragmentFinishJson(ta, 0, a, &st);
        cJSON_Delete(a);
        j = cJSON_Parse(r);
        CHECK(st == 200 && j && JBool(j, "ok") && !strcmp(JStr(j, "status"), "verified"), "设备A finish 校验通过");
        cJSON_Delete(j); free(r);
    }

    printf("== merge auth ==\n");
    {
        char mb[256];
        snprintf(mb, sizeof(mb), "{\"session_id\":\"%s\",\"force\":true}", sid);
        r = CallJson(ScanMergeFromDeviceJson, mb, &st);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !strcmp(JStr(j, "code"), "FORBIDDEN") && !JBool(j, "ok"),
              "普通设备 merge（即使 force=true）返回 403 FORBIDDEN");
        cJSON_Delete(j); free(r);
        r = CallJson(ScansMergeFromDevice, mb, &st);
        j = cJSON_Parse(r);
        CHECK(st == 403 && j && !strcmp(JStr(j, "code"), "FORBIDDEN"), "ScansMergeFromDevice 拒绝");
        cJSON_Delete(j); free(r);
        r = CallJson(ScansMergeTrusted, "{}", &st);
        j = cJSON_Parse(r);
        CHECK(st == 400 && j && !strcmp(JStr(j, "code"), "E_BAD_INPUT"), "受信任入口通过权限检查进入参数校验");
        cJSON_Delete(j); free(r);
        {
            cJSON* ma = cJSON_Parse(mb);
            char* rr = ScanMergeSessionJsonWithAuth(ma, 0, &st);
            cJSON_Delete(ma);
            cJSON* jj = cJSON_Parse(rr);
            CHECK(st == 403 && jj && !strcmp(JStr(jj, "code"), "FORBIDDEN"), "WithAuth(is_trusted=0) 拒绝");
            cJSON_Delete(jj); free(rr);
        }
    }

    DbClose();
    printf("\nSUMMARY pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
