/* scripts/test_trace_export.c - 智能体推理链/审计追踪入卷导出 自测
 * 覆盖：2 任务/2 提案(approved,rejected)/2 建议/3 事件样例、空数据与缺失数组容错、
 *       任务输出截断与关键行保留、非法 JSON 报错、OFD/PDF 导出文件结构与大小、
 *       Manifest SHA-256 与独立 ComplianceSha256Buffer 计算一致、临时目录清理。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../trace_export.h"
#include "../compliance.h"
#include "../cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static int ContainsStr(const char* hay, const char* needle) {
    if (!hay || !needle) return 0;
    return strstr(hay, needle) != NULL;
}

static int CountStr(const char* hay, const char* needle) {
    int n = 0;
    const char* p = hay;
    size_t m = strlen(needle);
    if (!hay || m == 0) return 0;
    while ((p = strstr(p, needle)) != NULL) { n++; p += m; }
    return n;
}

static int IsHex64(const char* s) {
    int i;
    if (!s || strlen(s) != 64) return 0;
    for (i = 0; i < 64; i++) {
        char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return 0;
    }
    return 1;
}

static void RemoveTreeA(const char* path) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof(pat), "%s\\*", path);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[2048];
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(child, sizeof(child), "%s\\%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTreeA(child);
            else DeleteFileA(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
}

static unsigned char* ReadAll(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    long n;
    unsigned char* b;
    *outLen = 0;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    b = (unsigned char*)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    *outLen = (size_t)n;
    fclose(f);
    return b;
}

/* 构造 2 任务 / 2 提案 / 2 建议 / 3 事件 的样例输入 JSON */
static char* BuildSampleJson(void) {
    cJSON* root = cJSON_CreateObject();
    cJSON* caseObj = cJSON_CreateObject();
    cJSON* tasks = cJSON_CreateArray();
    cJSON* proposals = cJSON_CreateArray();
    cJSON* suggestions = cJSON_CreateArray();
    cJSON* events = cJSON_CreateArray();
    cJSON* t, *p, *s, *e, *args;
    char* longOut;
    char* json;

    cJSON_AddStringToObject(caseObj, "id", "case-001");
    cJSON_AddStringToObject(caseObj, "case_no", "XZ2026-001");
    cJSON_AddStringToObject(caseObj, "title", "测试案件");
    cJSON_AddItemToObject(root, "case", caseObj);
    cJSON_AddStringToObject(root, "generated_at", "2026-12-17 10:00:00");

    /* 任务 1 */
    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "id", "task-1");
    cJSON_AddStringToObject(t, "agent_code", "evidence_agent");
    cJSON_AddStringToObject(t, "status", "success");
    cJSON_AddStringToObject(t, "input_summary", "核对证据清单与保管链");
    cJSON_AddStringToObject(t, "output", "第一行分析\n结论：证据链完整\n第三行");
    cJSON_AddStringToObject(t, "created_at", "2026-12-17 09:00:00");
    cJSON_AddItemToArray(tasks, t);

    /* 任务 2：超长输出，验证截断并保留关键行 */
    longOut = (char*)malloc(12000);
    {
        size_t pos = 0;
        int i;
        const char* head = "长输出开头HEAD_MARK\n";
        const char* key = "\n结论：需补充材料XYZ\n";
        const char* tail = "TAIL_UNIQUE_END_ZZZ";
        memcpy(longOut + pos, head, strlen(head)); pos += strlen(head);
        /* 合法 UTF-8 三字节字符“甲”(E7 94 B2) x2000 */
        for (i = 0; i < 2000; i++) {
            longOut[pos++] = (char)0xE7;
            longOut[pos++] = (char)0x94;
            longOut[pos++] = (char)0xB2;
        }
        memcpy(longOut + pos, key, strlen(key)); pos += strlen(key);
        for (i = 0; i < 500; i++) {
            longOut[pos++] = (char)0xE4;
            longOut[pos++] = (char)0xB9;
            longOut[pos++] = (char)0x99;
        }
        memcpy(longOut + pos, tail, strlen(tail)); pos += strlen(tail);
        longOut[pos] = '\0';
    }
    t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "id", "task-2");
    cJSON_AddStringToObject(t, "agent_code", "legal_agent");
    cJSON_AddStringToObject(t, "status", "failed");
    cJSON_AddStringToObject(t, "input_summary", "检查办案期限");
    cJSON_AddStringToObject(t, "output", longOut);
    cJSON_AddStringToObject(t, "created_at", "2026-12-17 09:10:00");
    cJSON_AddItemToArray(tasks, t);
    free(longOut);
    cJSON_AddItemToObject(root, "tasks", tasks);

    /* 提案 1：approved，已知工具中文映射 */
    p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "id", "prop-1");
    cJSON_AddStringToObject(p, "tool", "evidence_transition");
    args = cJSON_CreateObject();
    cJSON_AddStringToObject(args, "evidence_id", "ev-1");
    cJSON_AddStringToObject(args, "to", "SEALED");
    cJSON_AddItemToObject(p, "args", args);
    cJSON_AddStringToObject(p, "status", "approved");
    cJSON_AddStringToObject(p, "created_at", "2026-12-17 09:20:00");
    cJSON_AddStringToObject(p, "decided_at", "2026-12-17 09:25:00");
    cJSON_AddStringToObject(p, "result", "已封存");
    cJSON_AddStringToObject(p, "actor", "张警官");
    cJSON_AddItemToArray(proposals, p);

    /* 提案 2：rejected，未知工具显示原名 */
    p = cJSON_CreateObject();
    cJSON_AddStringToObject(p, "id", "prop-2");
    cJSON_AddStringToObject(p, "tool", "custom.tool");
    cJSON_AddStringToObject(p, "args", "{\"x\":1}");
    cJSON_AddStringToObject(p, "status", "rejected");
    cJSON_AddStringToObject(p, "created_at", "2026-12-17 09:30:00");
    cJSON_AddStringToObject(p, "decided_at", "2026-12-17 09:35:00");
    cJSON_AddStringToObject(p, "result", "缺少法律依据");
    cJSON_AddStringToObject(p, "actor", "李警官");
    cJSON_AddItemToArray(proposals, p);
    cJSON_AddItemToObject(root, "proposals", proposals);

    /* 建议 1、2 */
    s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "id", "sug-1");
    cJSON_AddStringToObject(s, "task_id", "task-1");
    cJSON_AddStringToObject(s, "type", "risk");
    cJSON_AddStringToObject(s, "content", "补充保管链记录");
    cJSON_AddNumberToObject(s, "confidence", 0.92);
    cJSON_AddItemToArray(suggestions, s);

    s = cJSON_CreateObject();
    cJSON_AddStringToObject(s, "id", "sug-2");
    cJSON_AddStringToObject(s, "task_id", "task-2");
    cJSON_AddStringToObject(s, "type", "action");
    cJSON_AddStringToObject(s, "content", "三日内完成期限核对");
    cJSON_AddStringToObject(s, "confidence", "0.85");
    cJSON_AddItemToArray(suggestions, s);
    cJSON_AddItemToObject(root, "suggestions", suggestions);

    /* 事件故意乱序，验证按 seq 排序 */
    e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "seq", 3);
    cJSON_AddStringToObject(e, "actor", "系统");
    cJSON_AddStringToObject(e, "kind", "export");
    cJSON_AddStringToObject(e, "detail", "导出推理链报告");
    cJSON_AddStringToObject(e, "at", "2026-12-17 10:00:00");
    cJSON_AddItemToArray(events, e);

    e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "seq", 1);
    cJSON_AddStringToObject(e, "actor", "张警官");
    cJSON_AddStringToObject(e, "kind", "task_created");
    cJSON_AddStringToObject(e, "detail", "创建任务");
    cJSON_AddStringToObject(e, "at", "2026-12-17 09:00:00");
    cJSON_AddItemToArray(events, e);

    e = cJSON_CreateObject();
    cJSON_AddNumberToObject(e, "seq", 2);
    cJSON_AddStringToObject(e, "actor", "agent");
    cJSON_AddStringToObject(e, "kind", "proposal");
    cJSON_AddStringToObject(e, "detail", "提交证据封存提案");
    cJSON_AddStringToObject(e, "at", "2026-12-17 09:20:00");
    cJSON_AddItemToArray(events, e);
    cJSON_AddItemToObject(root, "events", events);

    json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return json;
}

static void TestMarkdown(const char* sample) {
    char* err = NULL;
    char* md;
    const char* p1;
    const char* p2;
    const char* p3;

    printf("[1] Markdown 真实映射与统计\n");
    md = TraceBuildMarkdown(sample, NULL, &err);
    CHECK(md != NULL && err == NULL, "样例输入生成 Markdown 成功且无错误");
    if (!md) { free(err); return; }

    CHECK(ContainsStr(md, "智能体推理与处置追踪报告"), "含默认报告标题");
    CHECK(ContainsStr(md, "case-001") && ContainsStr(md, "XZ2026-001") && ContainsStr(md, "测试案件") &&
          ContainsStr(md, "2026-12-17 10:00:00"), "封面含案件 id/case_no/title/生成时间");
    CHECK(ContainsStr(md, "任务总数：2（成功 1 / 失败 1 / 其他 0）"), "任务统计正确");
    CHECK(ContainsStr(md, "提案总数：2（批准 1 / 拒绝 1 / 待确认 0）"), "提案统计正确");
    CHECK(ContainsStr(md, "建议总数：2"), "建议统计正确");
    CHECK(ContainsStr(md, "事件总数：3"), "事件统计正确");

    CHECK(ContainsStr(md, "智能体：evidence_agent") && ContainsStr(md, "智能体：legal_agent"), "按 Agent 分组输出");
    CHECK(ContainsStr(md, "task-1") && ContainsStr(md, "task-2"), "含两个任务 id");
    CHECK(ContainsStr(md, "核对证据清单与保管链") && ContainsStr(md, "检查办案期限"), "含任务输入摘要");
    CHECK(ContainsStr(md, "成功（success）") && ContainsStr(md, "失败（failed）"), "任务状态中文映射且保留原值");
    CHECK(ContainsStr(md, "第一行分析") && ContainsStr(md, "结论：证据链完整") && ContainsStr(md, "第三行"),
          "短输出完整保留");

    CHECK(ContainsStr(md, "prop-1") && ContainsStr(md, "prop-2"), "含两个提案 id");
    CHECK(ContainsStr(md, "证据流转") && ContainsStr(md, "evidence_transition"), "已知工具显示中文名映射");
    CHECK(ContainsStr(md, "custom.tool"), "未知工具显示原名");
    CHECK(ContainsStr(md, "\"evidence_id\"") && ContainsStr(md, "SEALED") && ContainsStr(md, "{\"x\":1}"),
          "含提案参数 JSON");
    CHECK(ContainsStr(md, "批准（approved）") && ContainsStr(md, "拒绝（rejected）"), "提案状态与人工决定");
    CHECK(ContainsStr(md, "已封存") && ContainsStr(md, "缺少法律依据") && ContainsStr(md, "张警官") &&
          ContainsStr(md, "李警官") && ContainsStr(md, "2026-12-17 09:25:00"), "含处理结果/操作人/决定时间");

    CHECK(ContainsStr(md, "sug-1") && ContainsStr(md, "sug-2"), "含两条建议 id");
    CHECK(ContainsStr(md, "补充保管链记录") && ContainsStr(md, "三日内完成期限核对"), "含建议内容");
    CHECK(ContainsStr(md, "risk") && ContainsStr(md, "action"), "含建议类型");
    CHECK(ContainsStr(md, "置信度：0.92") && ContainsStr(md, "置信度：0.85"), "含置信度（数值与字符串）");

    p1 = strstr(md, "创建任务");
    p2 = strstr(md, "提交证据封存提案");
    p3 = strstr(md, "导出推理链报告");
    CHECK(p1 && p2 && p3 && p1 < p2 && p2 < p3, "事件按 seq 升序排列");
    CHECK(ContainsStr(md, "### 事件 1") && ContainsStr(md, "### 事件 2") && ContainsStr(md, "### 事件 3"),
          "事件按 seq 1/2/3 输出");
    CHECK(ContainsStr(md, "张警官") && ContainsStr(md, "task_created"), "事件含操作主体与类型");

    CHECK(ContainsStr(md, "声明：本报告由系统自动生成，所有结论须由办案人员复核"), "末尾含复核声明");

    printf("[2] 任务输出截断与关键行保留\n");
    CHECK(ContainsStr(md, "长输出开头HEAD_MARK"), "超长输出保留开头");
    CHECK(ContainsStr(md, "…截断 ") && ContainsStr(md, "字符") && ContainsStr(md, "原文共"),
          "标注截断长度");
    CHECK(ContainsStr(md, "保留关键行") && ContainsStr(md, "结论：需补充材料XYZ"), "保留含关键词的关键行");
    CHECK(!ContainsStr(md, "TAIL_UNIQUE_END_ZZZ"), "尾部非关键内容被截断");

    /* 自定义标题 */
    {
        char* md2 = TraceBuildMarkdown(sample, "自定义追踪标题", &err);
        CHECK(md2 != NULL && ContainsStr(md2, "# 自定义追踪标题"), "支持自定义标题");
        free(md2);
    }
    free(md);
    free(err);
}

static void TestEmptyAndInvalid(const char* sample) {
    char* err = NULL;
    char* md;
    char* emptyJson = NULL;

    (void)sample;
    printf("[3] 空数组与缺失数组容错\n");
    md = TraceBuildMarkdown("{\"case\":{\"id\":\"case-empty\",\"case_no\":\"XZ-EMPTY\",\"title\":\"空案件\"},"
                            "\"generated_at\":\"2026-12-17 11:00:00\","
                            "\"tasks\":[],\"proposals\":[],\"suggestions\":[],\"events\":[]}",
                            NULL, &err);
    CHECK(md != NULL && err == NULL, "空数组输入生成成功");
    if (md) {
        CHECK(CountStr(md, "无记录") >= 4, "四个空章节均明确显示“无记录”");
        CHECK(ContainsStr(md, "任务总数：0") && ContainsStr(md, "提案总数：0") &&
              ContainsStr(md, "建议总数：0") && ContainsStr(md, "事件总数：0"), "空数据统计为 0");
        free(md);
    }
    free(err);
    err = NULL;

    emptyJson = "{\"case\":{\"id\":\"case-missing\"}}";
    md = TraceBuildMarkdown(emptyJson, NULL, &err);
    CHECK(md != NULL && err == NULL, "缺失 tasks/proposals/suggestions/events 字段容错");
    if (md) {
        CHECK(CountStr(md, "无记录") >= 4, "缺失数组同样显示“无记录”");
        free(md);
    }
    free(err);
    err = NULL;

    printf("[4] 非法 JSON 报错\n");
    md = TraceBuildMarkdown("{这个不是合法 JSON", NULL, &err);
    CHECK(md == NULL && err != NULL && strlen(err) > 0, "非法 JSON：Markdown 返回 NULL 且 err_out 非空");
    free(md); free(err); err = NULL;

    md = TraceBuildMarkdown("[1,2,3]", NULL, &err);
    CHECK(md == NULL && err != NULL && strlen(err) > 0, "顶层非对象：返回 NULL 且报错");
    free(md); free(err); err = NULL;

    CHECK(TraceBuildManifest("{not json") == NULL, "非法 JSON：Manifest 返回 NULL");
}

static void TestExport(const char* sample, const char* tmpDir) {
    char ofdPath[2048], pdfPath[2048], badPath[2048];
    char* err = NULL;
    int rc;
    unsigned char* data;
    size_t len;

    printf("[5] OFD/PDF 导出\n");
    snprintf(ofdPath, sizeof(ofdPath), "%s\\trace_report.ofd", tmpDir);
    snprintf(pdfPath, sizeof(pdfPath), "%s\\trace_report.pdf", tmpDir);

    rc = TraceExportOfd(sample, ofdPath, &err);
    CHECK(rc == 0 && err == NULL, "TraceExportOfd 成功且无错误");
    free(err); err = NULL;
    data = ReadAll(ofdPath, &len);
    CHECK(data != NULL && len > 1000, "OFD 文件存在且大小合理");
    CHECK(data != NULL && len >= 2 && data[0] == 'P' && data[1] == 'K', "OFD 为 ZIP 容器（PK 头）");
    free(data);

    rc = TraceExportPdfA(sample, pdfPath, &err);
    CHECK(rc == 0 && err == NULL, "TraceExportPdfA 成功且无错误");
    free(err); err = NULL;
    data = ReadAll(pdfPath, &len);
    CHECK(data != NULL && len > 2000, "PDF 文件存在且大小合理");
    CHECK(data != NULL && len >= 5 && memcmp(data, "%PDF-", 5) == 0, "PDF 头为 %PDF-");
    free(data);

    /* 失败路径：真实错误回传（Windows 文件名非法字符 ? 导致写入失败） */
    snprintf(badPath, sizeof(badPath), "%s\\bad?name.ofd", tmpDir);
    rc = TraceExportOfd(sample, badPath, &err);
    CHECK(rc != 0 && err != NULL && strlen(err) > 0, "非法输出路径：OFD 返回非 0 且给出真实错误");
    free(err); err = NULL;

    snprintf(badPath, sizeof(badPath), "%s\\bad?name.pdf", tmpDir);
    rc = TraceExportPdfA(sample, badPath, &err);
    CHECK(rc != 0 && err != NULL && strlen(err) > 0, "非法输出路径：PDF 返回非 0 且给出真实错误");
    free(err); err = NULL;

    rc = TraceExportOfd("{bad", ofdPath, &err);
    CHECK(rc != 0 && err != NULL && strlen(err) > 0, "非法 JSON：OFD 导出失败并报错");
    free(err); err = NULL;
}

static void TestManifest(const char* sample) {
    char* mf;
    cJSON* root;
    cJSON* sha;
    cJSON* gen;
    cJSON* cid;
    cJSON* sec;
    cJSON* inp;
    char* canonical;
    char* md;
    char* combined;
    char hash[65];
    size_t clen, mlen, total;
    static const char sep[] = "\n---\n";

    printf("[6] Manifest 哈希与独立复核\n");
    mf = TraceBuildManifest(sample);
    CHECK(mf != NULL, "TraceBuildManifest 返回非空 JSON");
    if (!mf) return;
    root = cJSON_Parse(mf);
    CHECK(root != NULL, "Manifest 为合法 JSON");
    if (!root) { free(mf); return; }
    sha = cJSON_GetObjectItemCaseSensitive(root, "sha256");
    gen = cJSON_GetObjectItemCaseSensitive(root, "generated_at");
    cid = cJSON_GetObjectItemCaseSensitive(root, "case_id");
    sec = cJSON_GetObjectItemCaseSensitive(root, "sections");
    CHECK(sha && cJSON_IsString(sha) && IsHex64(sha->valuestring), "sha256 为 64 位小写 hex");
    CHECK(gen && cJSON_IsString(gen) && strcmp(gen->valuestring, "2026-12-17 10:00:00") == 0, "generated_at 映射正确");
    CHECK(cid && cJSON_IsString(cid) && strcmp(cid->valuestring, "case-001") == 0, "case_id 映射正确");
    CHECK(sec && cJSON_GetObjectItemCaseSensitive(sec, "tasks") &&
          cJSON_GetObjectItemCaseSensitive(sec, "tasks")->valueint == 2 &&
          cJSON_GetObjectItemCaseSensitive(sec, "proposals")->valueint == 2 &&
          cJSON_GetObjectItemCaseSensitive(sec, "suggestions")->valueint == 2 &&
          cJSON_GetObjectItemCaseSensitive(sec, "events")->valueint == 3,
          "sections 计数为 2/2/2/3");

    /* 独立按公开规则复核：sha256(canonical_json + "\n---\n" + markdown) */
    inp = cJSON_Parse(sample);
    canonical = inp ? cJSON_PrintUnformatted(inp) : NULL;
    md = TraceBuildMarkdown(sample, NULL, NULL);
    CHECK(canonical != NULL && md != NULL, "独立复核输入准备成功");
    if (canonical && md && sha && cJSON_IsString(sha)) {
        clen = strlen(canonical);
        mlen = strlen(md);
        total = clen + strlen(sep) + mlen;
        combined = (char*)malloc(total + 1);
        if (combined) {
            memcpy(combined, canonical, clen);
            memcpy(combined + clen, sep, strlen(sep));
            memcpy(combined + clen + strlen(sep), md, mlen);
            combined[total] = '\0';
            ComplianceSha256Buffer(combined, total, hash);
            CHECK(strcmp(hash, sha->valuestring) == 0, "manifest sha256 与独立 ComplianceSha256Buffer 计算一致");
            free(combined);
        } else {
            CHECK(0, "独立复核缓冲区分配失败");
        }
    }
    free(canonical);
    free(md);
    if (inp) cJSON_Delete(inp);

    cJSON_Delete(root);
    free(mf);
}

int main(void) {
    char tmpDir[MAX_PATH + 64];
    char baseTemp[MAX_PATH];
    DWORD n;
    char* sample;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 智能体推理链/审计追踪入卷导出 测试 ===\n");

    n = GetTempPathA(sizeof(baseTemp), baseTemp);
    if (n == 0 || n >= sizeof(baseTemp)) strcpy(baseTemp, ".");
    snprintf(tmpDir, sizeof(tmpDir), "%strace_export_test_%lu", baseTemp, (unsigned long)GetCurrentProcessId());
    RemoveTreeA(tmpDir);
    CreateDirectoryA(tmpDir, NULL);
    printf("临时输出目录：%s\n", tmpDir);

    sample = BuildSampleJson();
    CHECK(sample != NULL, "样例 JSON 构造成功");
    if (sample) {
        TestMarkdown(sample);
        TestEmptyAndInvalid(sample);
        TestExport(sample, tmpDir);
        TestManifest(sample);
        free(sample);
    }

    RemoveTreeA(tmpDir);
    printf("已清理临时目录：%s\n", tmpDir);
    printf("\n=== 结果：PASS %d, FAIL %d ===\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
