/* scripts/test_forensics_security.c - 取证插件子进程隔离自测
 * 验证：manifest/script sha256 登记、越界脚本拒绝、进程环境白名单、工作目录隔离、
 *       Job Object 终止子进程树（脚本 spawn 的 sleep 子进程不得残留）。
 * 自包含：测试启动时在 exe 目录生成 plugins/demo 与 plugins/bad 夹具；建议在独立目录运行以隔离 data/。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../db.h"
#include "../forensics.h"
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

static void WriteTextA(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (f) { fputs(text, f); fclose(f); }
}

static void EnsureDirA(const char* path) {
    CreateDirectoryA(path, NULL);
}

/* 在 exe 目录生成 plugins/demo 测试插件与 plugins/bad 越界 manifest（自包含夹具） */
static void PrepareFixturePlugin(const char* exeDir) {
    char d[1300], sub[1500], path[1500];
    snprintf(d, sizeof(d), "%s\\plugins", exeDir);
    EnsureDirA(d);
    snprintf(sub, sizeof(sub), "%s\\plugins\\demo", exeDir);
    EnsureDirA(sub);
    snprintf(sub, sizeof(sub), "%s\\plugins\\bad", exeDir);
    EnsureDirA(sub);
    snprintf(path, sizeof(path), "%s\\plugins\\demo\\manifest.json", exeDir);
    WriteTextA(path,
        "{\n"
        "  \"id\": \"demo\",\n"
        "  \"name\": \"Environment Probe Plugin\",\n"
        "  \"version\": \"1.0.0\",\n"
        "  \"accepts_extensions\": [\".bin\"],\n"
        "  \"accepts_magic\": [],\n"
        "  \"capabilities\": [\"probe\"],\n"
        "  \"script\": \"demo_parser.py\",\n"
        "  \"limits\": {\"timeout_sec\": 30, \"max_output_bytes\": 1048576, \"max_entities\": 100}\n"
        "}\n");
    snprintf(path, sizeof(path), "%s\\plugins\\demo\\demo_parser.py", exeDir);
    WriteTextA(path,
        "# -*- coding: utf-8 -*-\n"
        "import json, os, subprocess, sys\n"
        "def main():\n"
        "    args = sys.argv[1:]\n"
        "    job_path = out_path = None\n"
        "    for i in range(0, len(args) - 1, 2):\n"
        "        if args[i] == '--job': job_path = args[i + 1]\n"
        "        elif args[i] == '--out': out_path = args[i + 1]\n"
        "    job = json.load(open(job_path, 'r', encoding='utf-8'))\n"
        "    marker = (job.get('options') or {}).get('marker', '')\n"
        "    child = subprocess.Popen([sys.executable, '-c', 'import time; time.sleep(30)'])\n"
        "    if marker:\n"
        "        info = {'cwd': os.getcwd(), 'temp': os.environ.get('TEMP', ''), 'tmp': os.environ.get('TMP', ''),\n"
        "                'ioenc': os.environ.get('PYTHONIOENCODING', ''), 'nobyte': os.environ.get('PYTHONDONTWRITEBYTECODE', ''),\n"
        "                'secret': os.environ.get('SECRET_TEST', ''), 'path': os.environ.get('PATH', ''), 'child_pid': child.pid}\n"
        "        with open(marker, 'w', encoding='utf-8') as f: json.dump(info, f)\n"
        "    with open(out_path, 'w', encoding='utf-8') as f:\n"
        "        f.write(json.dumps({'record': 'meta', 'format': 'demo', 'plugin': 'demo'}) + '\\n')\n"
        "        f.write(json.dumps({'record': 'entity', 'id': 'demo-1', 'type': 'device', 'confidence': 0.9, 'attrs': {'name': 'probe'}, 'provenance': {'method': 'demo', 'source': 'probe'}}) + '\\n')\n"
        "        f.write(json.dumps({'record': 'summary', 'limitations': []}) + '\\n')\n"
        "    return 0\n"
        "if __name__ == '__main__':\n"
        "    sys.exit(main())\n");
    snprintf(path, sizeof(path), "%s\\plugins\\bad\\manifest.json", exeDir);
    WriteTextA(path,
        "{\n"
        "  \"id\": \"bad\",\n"
        "  \"name\": \"Escape Attempt\",\n"
        "  \"version\": \"1.0.0\",\n"
        "  \"accepts_extensions\": [\".bin\"],\n"
        "  \"capabilities\": [\"probe\"],\n"
        "  \"script\": \"../evil.py\",\n"
        "  \"limits\": {\"timeout_sec\": 30}\n"
        "}\n");
    snprintf(path, sizeof(path), "%s\\plugins\\evil.py", exeDir);
    WriteTextA(path, "import sys\nprint('should never run')\n");
}

int KgRebuildCase(const char* case_id, char** json_out) {
    (void)case_id;
    if (json_out) *json_out = NULL;
    return 0;
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* it = cJSON_GetObjectItemCaseSensitive(o, k);
    return (it && cJSON_IsString(it) && it->valuestring) ? it->valuestring : "";
}

int main(void) {
    char exe[1200];
    GetModuleFileNameA(NULL, exe, sizeof(exe) - 1);
    char* sl = strrchr(exe, '\\');
    if (sl) *sl = 0;
    PrepareFixturePlugin(exe);
    char sample[1300], marker[1300], opts[1500], outside[1300];
    snprintf(marker, sizeof(marker), "%s\\marker.json", exe);
    remove(marker);
    SetEnvironmentVariableA("SECRET_TEST", "LEAK_SECRET_VALUE");

    if (!DbOpen()) { printf("DbOpen failed\n"); return 2; }
    {
        char ingestDir[1300];
        snprintf(ingestDir, sizeof(ingestDir), "%s\\data\\ingest", exe);
        EnsureDirA(ingestDir);
        snprintf(sample, sizeof(sample), "%s\\sample.bin", ingestDir);
        snprintf(outside, sizeof(outside), "%s\\outside_sample.bin", exe);
        remove(sample); remove(outside);
        {
            FILE* f = fopen(sample, "wb");
            if (f) { fputs("sample-data-123", f); fclose(f); }
        }
        {
            FILE* f = fopen(outside, "wb");
            if (f) { fputs("sample-data-123", f); fclose(f); }
        }
    }
    DbRun("INSERT OR REPLACE INTO cases(id,case_no,title,status) VALUES('c1','C1','取证测试','ACCEPTED')", NULL, 0);

    printf("== plugin scan manifest validation ==\n");
    {
        char err[256] = {0};
        int n = ForensicsScanPlugins(err, sizeof(err));
        printf("  plugins=%d err=%s\n", n, err);
        CHECK(n == 1, "仅合法插件 demo 被安装（越界脚本 bad 被拒绝）");
        char* id = DbScalar("SELECT COALESCE(id,'') FROM parser_plugins WHERE id='bad'", NULL, 0);
        CHECK(!id || !id[0], "越界 manifest 插件未入库");
        free(id);
        char* msha = DbScalar("SELECT COALESCE(manifest_sha256,'') FROM parser_plugins WHERE id='demo'", NULL, 0);
        char* ssha = DbScalar("SELECT COALESCE(script_sha256,'') FROM parser_plugins WHERE id='demo'", NULL, 0);
        CHECK(msha && strlen(msha) == 64, "parser_plugins 记录 manifest_sha256");
        CHECK(ssha && strlen(ssha) == 64, "parser_plugins 记录 script_sha256");
        free(msha); free(ssha);
    }

    printf("== parse with sandbox ==\n");
    {
        snprintf(opts, sizeof(opts), "{\"marker\":\"%s\"}", marker);
        /* JSON 中的反斜杠需转义 */
        char optsJson[1800];
        int j = 0;
        for (const char* p = opts; *p && j < (int)sizeof(optsJson) - 3; p++) {
            if (*p == '\\') optsJson[j++] = '\\';
            optsJson[j++] = *p;
        }
        optsJson[j] = 0;
        char* res = NULL;
        int ok = ForensicsParse(NULL, sample, "c1", "demo", optsJson, &res);
        printf("  parse ok=%d res=%.260s\n", ok, res ? res : "(null)");
        cJSON* rj = res ? cJSON_Parse(res) : NULL;
        CHECK(ok == 1 && rj && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok")), "demo 插件解析成功");
        if (rj) cJSON_Delete(rj);
        free(res);
        FILE* mf = fopen(marker, "rb");
        CHECK(mf != NULL, "插件已写出环境探针 marker");
        if (mf) {
            char buf[8192];
            size_t n = fread(buf, 1, sizeof(buf) - 1, mf);
            buf[n] = 0;
            fclose(mf);
            cJSON* mj = cJSON_Parse(buf);
            CHECK(mj != NULL, "marker 为合法 JSON");
            if (mj) {
                const char* cwd = JStr(mj, "cwd");
                const char* temp = JStr(mj, "temp");
                const char* tmp = JStr(mj, "tmp");
                const char* ioenc = JStr(mj, "ioenc");
                const char* nobyte = JStr(mj, "nobyte");
                const char* secret = JStr(mj, "secret");
                const char* path = JStr(mj, "path");
                cJSON* cpid = cJSON_GetObjectItemCaseSensitive(mj, "child_pid");
                int pid = (cpid && cJSON_IsNumber(cpid)) ? (int)cpid->valuedouble : 0;
                printf("  cwd=%s temp=%s ioenc=%s nobyte=%s secret=%s child_pid=%d\n",
                       cwd, temp, ioenc, nobyte, secret, pid);
                CHECK(cwd[0] && temp[0] && strcmp(cwd, temp) == 0, "TEMP 指向 job 工作目录");
                CHECK(tmp[0] && strcmp(cwd, tmp) == 0, "TMP 指向 job 工作目录");
                CHECK(strstr(cwd, "\\forensics\\") != NULL, "工作目录位于 forensics/job 隔离目录");
                CHECK(!strcmp(ioenc, "utf-8"), "PYTHONIOENCODING=utf-8");
                CHECK(!strcmp(nobyte, "1"), "PYTHONDONTWRITEBYTECODE=1");
                CHECK(secret[0] == 0, "敏感环境变量 SECRET_TEST 未继承");
                CHECK(strstr(path, "\\System32") != NULL, "PATH 白名单包含 System32");
                {
                    int semis = 0;
                    for (const char* q = path; *q; q++) if (*q == ';') semis++;
                    CHECK(strstr(path, "%") == NULL && semis <= 2 && strstr(path, "\\Windows") != NULL,
                          "PATH 仅含必要 python 目录与 System32/Windows（未继承原始 PATH）");
                }
                if (pid > 0) {
                    int dead = 0;
                    for (int i = 0; i < 50 && !dead; i++) {
                        HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
                        if (!h) { dead = 1; break; }
                        DWORD wr = WaitForSingleObject(h, 0);
                        if (wr == WAIT_OBJECT_0) dead = 1;
                        CloseHandle(h);
                        if (!dead) Sleep(100);
                    }
                    CHECK(dead, "Job Object 终止了插件 spawn 的子进程（sleep 无残留）");
                } else {
                    CHECK(0, "未能读取子进程 PID");
                }
                cJSON_Delete(mj);
            }
        }
    }

    printf("== unknown plugin ==\n");
    {
        char* res = NULL;
        int ok = ForensicsParse(NULL, sample, "c1", "nonexistent", NULL, &res);
        cJSON* rj = res ? cJSON_Parse(res) : NULL;
        CHECK(ok == 0 && rj && !cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(rj, "ok")), "未知插件被拒绝");
        if (rj) cJSON_Delete(rj);
        free(res);
    }
    printf("== path whitelist ==\n");
    {
        char* res = NULL;
        int ok = ForensicsParse(NULL, outside, "c1", "demo", NULL, &res);
        cJSON* rj = res ? cJSON_Parse(res) : NULL;
        const char* code = rj ? JStr(rj, "code") : "";
        CHECK(ok == 0 && rj && !strcmp(code, "E_PATH_FORBIDDEN"), "白名单外路径被拒绝 E_PATH_FORBIDDEN");
        if (rj) cJSON_Delete(rj);
        free(res);
        remove(outside);
    }

    DbClose();
    printf("\nSUMMARY pass=%d fail=%d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
