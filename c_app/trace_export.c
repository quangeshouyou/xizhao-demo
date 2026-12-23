/* trace_export.c - 智能体推理链/审计追踪入卷导出
 *
 * 依赖：cJSON（JSON 解析/序列化）、compliance.h（OfdExport / PdfAExport /
 * ComplianceSha256Buffer）。
 * 实现原则：所有输出均为输入 JSON 的真实映射，不添加不存在的事实；
 * 空数组/缺失数组明确输出“无记录”。
 */
#define _CRT_SECURE_NO_WARNINGS
#include "trace_export.h"
#include "compliance.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <ctype.h>

void TraceFree(void* p) { free(p); }

/* ------------------------------------------------------------------ */
/* 动态字符串缓冲区                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char* p;
    size_t len;
    size_t cap;
    int oom;
} StrBuf;

static void SbInit(StrBuf* b) {
    b->p = NULL;
    b->len = 0;
    b->cap = 0;
    b->oom = 0;
}

static void SbReserve(StrBuf* b, size_t extra) {
    size_t need;
    size_t cap;
    char* np;
    if (b->oom) return;
    need = b->len + extra + 1;
    if (need <= b->cap) return;
    cap = b->cap ? b->cap : 256;
    while (cap < need) cap *= 2;
    np = (char*)realloc(b->p, cap);
    if (!np) { b->oom = 1; return; }
    b->p = np;
    b->cap = cap;
}

static void SbAddN(StrBuf* b, const char* s, size_t n) {
    if (b->oom) return;
    if (n == 0) return;
    SbReserve(b, n);
    if (b->oom) return;
    memcpy(b->p + b->len, s, n);
    b->len += n;
    b->p[b->len] = '\0';
}

static void SbAdd(StrBuf* b, const char* s) {
    if (!s) return;
    SbAddN(b, s, strlen(s));
}

static void SbAddF(StrBuf* b, const char* fmt, ...) {
    char tmp[2048];
    va_list ap;
    int n;
    if (b->oom) return;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) { b->oom = 1; return; }
    if ((size_t)n < sizeof(tmp)) {
        SbAddN(b, tmp, (size_t)n);
        return;
    }
    {
        char* big = (char*)malloc((size_t)n + 1);
        if (!big) { b->oom = 1; return; }
        va_start(ap, fmt);
        vsnprintf(big, (size_t)n + 1, fmt, ap);
        va_end(ap);
        SbAddN(b, big, (size_t)n);
        free(big);
    }
}

static char* SbTake(StrBuf* b) {
    char* out;
    if (b->oom) {
        free(b->p);
        b->p = NULL;
        b->len = b->cap = 0;
        return NULL;
    }
    if (!b->p) {
        out = (char*)malloc(1);
        if (!out) return NULL;
        out[0] = '\0';
        return out;
    }
    out = b->p;
    b->p = NULL;
    b->len = b->cap = 0;
    return out;
}

static void SbFree(StrBuf* b) {
    free(b->p);
    b->p = NULL;
    b->len = b->cap = 0;
    b->oom = 0;
}

/* ------------------------------------------------------------------ */
/* 错误与字符串工具                                                    */
/* ------------------------------------------------------------------ */

static void SetErr(char** err_out, const char* fmt, ...) {
    char tmp[1024];
    va_list ap;
    int n;
    if (!err_out) return;
    va_start(ap, fmt);
    n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) tmp[0] = '\0';
    tmp[sizeof(tmp) - 1] = '\0';
    *err_out = (char*)malloc(strlen(tmp) + 1);
    if (*err_out) strcpy(*err_out, tmp);
}

static char* DupStr(const char* s) {
    size_t n;
    char* p;
    if (!s) s = "";
    n = strlen(s);
    p = (char*)malloc(n + 1);
    if (!p) return NULL;
    memcpy(p, s, n + 1);
    return p;
}

static int EqI(const char* a, const char* b) {
    if (!a || !b) return 0;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a;
        unsigned char cb = (unsigned char)*b;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb - 'A' + 'a');
        if (ca != cb) return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* UTF-8 字符处理 */
static int U8CharLen(unsigned char c) {
    if (c < 0x80) return 1;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    if ((c & 0xF8) == 0xF0) return 4;
    return 1;
}

static int U8CountN(const char* s, size_t n) {
    size_t i = 0;
    int cnt = 0;
    while (i < n) {
        int l = U8CharLen((unsigned char)s[i]);
        if (i + (size_t)l > n) l = 1;
        i += (size_t)l;
        cnt++;
    }
    return cnt;
}

static size_t U8PrefixN(const char* s, size_t n, int maxChars) {
    size_t i = 0;
    int cnt = 0;
    while (i < n && cnt < maxChars) {
        int l = U8CharLen((unsigned char)s[i]);
        if (i + (size_t)l > n) l = 1;
        i += (size_t)l;
        cnt++;
    }
    return i;
}

static int ContainsSeg(const char* hay, size_t hn, const char* needle) {
    size_t nn = strlen(needle);
    size_t i;
    if (nn == 0) return 1;
    if (nn > hn) return 0;
    for (i = 0; i + nn <= hn; i++) {
        if (memcmp(hay + i, needle, nn) == 0) return 1;
    }
    return 0;
}

/* 单行字段写入：换行/制表符折为空格，不做其他改写 */
static void SbAddInline(StrBuf* sb, const char* s) {
    if (!s) return;
    while (*s) {
        unsigned char c = (unsigned char)*s;
        if (c == '\r') { s++; continue; }
        if (c == '\n' || c == '\t') {
            SbAddN(sb, " ", 1);
            s++;
            continue;
        }
        SbAddN(sb, s, 1);
        s++;
    }
}

/* ------------------------------------------------------------------ */
/* JSON 取值工具                                                       */
/* ------------------------------------------------------------------ */

static cJSON* GetItem(cJSON* obj, const char* key) {
    if (!obj || !cJSON_IsObject(obj)) return NULL;
    return cJSON_GetObjectItemCaseSensitive(obj, key);
}

static cJSON* ArrOf(cJSON* root, const char* key) {
    cJSON* a = GetItem(root, key);
    if (!a || !cJSON_IsArray(a)) return NULL;
    return a;
}

static int ArrCount(cJSON* root, const char* key) {
    cJSON* a = ArrOf(root, key);
    return a ? cJSON_GetArraySize(a) : 0;
}

/* 将任意 JSON 值转为可读文本（malloc）：
 * 字符串取原文；数字/布尔取文本；对象/数组取紧凑 JSON；缺失/null 为空串。 */
static char* JValueText(cJSON* v) {
    if (!v || cJSON_IsNull(v)) return DupStr("");
    if (cJSON_IsString(v)) return DupStr(v->valuestring ? v->valuestring : "");
    if (cJSON_IsNumber(v)) {
        char buf[64];
        double d = v->valuedouble;
        if (d == (double)(long long)d && d > -9.0e15 && d < 9.0e15) {
            snprintf(buf, sizeof(buf), "%.0f", d);
        } else {
            snprintf(buf, sizeof(buf), "%.15g", d);
        }
        return DupStr(buf);
    }
    if (cJSON_IsBool(v)) return DupStr(cJSON_IsTrue(v) ? "true" : "false");
    {
        char* p = cJSON_PrintUnformatted(v);
        if (!p) return DupStr("");
        return p;
    }
}

static char* JFieldText(cJSON* obj, const char* key) {
    return JValueText(GetItem(obj, key));
}

/* 获取字符串字段（仅当为字符串时返回其内容指针，否则返回 ""）。 */
static const char* JStr(cJSON* obj, const char* key) {
    cJSON* v = GetItem(obj, key);
    if (v && cJSON_IsString(v) && v->valuestring) return v->valuestring;
    return "";
}

/* ------------------------------------------------------------------ */
/* 状态与工具名映射                                                    */
/* ------------------------------------------------------------------ */

static const char* TaskStatusZh(const char* s) {
    if (!s || !*s) return NULL;
    if (EqI(s, "success") || EqI(s, "succeeded") || EqI(s, "completed") ||
        EqI(s, "done") || EqI(s, "ok") || strcmp(s, "成功") == 0 || strcmp(s, "完成") == 0) return "成功";
    if (EqI(s, "failed") || EqI(s, "fail") || EqI(s, "error") || EqI(s, "failure") ||
        strcmp(s, "失败") == 0 || strcmp(s, "异常") == 0) return "失败";
    if (EqI(s, "running") || EqI(s, "in_progress") || EqI(s, "processing") ||
        strcmp(s, "执行中") == 0 || strcmp(s, "进行中") == 0) return "执行中";
    if (EqI(s, "pending") || EqI(s, "queued") || EqI(s, "waiting") ||
        strcmp(s, "待执行") == 0 || strcmp(s, "待处理") == 0) return "待执行";
    if (EqI(s, "cancelled") || EqI(s, "canceled") || strcmp(s, "已取消") == 0) return "已取消";
    return NULL;
}

/* 任务分类：0 成功，1 失败，2 其他 */
static int TaskKind(const char* s) {
    const char* zh = TaskStatusZh(s);
    if (zh && strcmp(zh, "成功") == 0) return 0;
    if (zh && strcmp(zh, "失败") == 0) return 1;
    return 2;
}

/* 提案分类：0 批准，1 拒绝，2 待确认/其他 */
static int ProposalKind(const char* s) {
    if (EqI(s, "approved") || strcmp(s, "批准") == 0 || strcmp(s, "通过") == 0) return 0;
    if (EqI(s, "rejected") || strcmp(s, "拒绝") == 0 || strcmp(s, "驳回") == 0) return 1;
    return 2;
}

static const char* ProposalStatusZh(const char* s) {
    int k = ProposalKind(s);
    if (k == 0) return "批准";
    if (k == 1) return "拒绝";
    if (!s || !*s || EqI(s, "pending") || strcmp(s, "待确认") == 0) return "待确认";
    return NULL;
}

typedef struct { const char* key; const char* zh; } ToolName;

static const ToolName kToolNames[] = {
    { "case_transition", "案件流转" },
    { "create_case", "新建案件" },
    { "create_person", "新建人员" },
    { "link_person", "关联人员" },
    { "create_evidence", "新建证据" },
    { "evidence_transition", "证据流转" },
    { "create_measure", "新建措施" },
    { "complete_deadline", "完成期限" },
    { "create_property", "新建财物" },
    { "property_transition", "财物流转" },
    { "draft_document", "起草文书" },
    { "document_transition", "文书流转" },
    { "create_meeting", "新建会议" },
    { "add_utterance", "添加发言" },
    { "generate_minutes", "生成纪要" },
    { "generate_dossier", "生成卷宗" },
    { "extend_deadline", "延期期限" },
    { "analyze_interrogation", "讯问分析" },
    { "import_holidays", "导入节假日" },
    { "update_scene_model", "更新现场模型" }
};

static const char* ToolZh(const char* tool) {
    int i;
    if (!tool) return NULL;
    for (i = 0; i < (int)(sizeof(kToolNames) / sizeof(kToolNames[0])); i++) {
        if (strcmp(tool, kToolNames[i].key) == 0) return kToolNames[i].zh;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* 任务输出截断                                                        */
/* ------------------------------------------------------------------ */

static int LineHasKeyword(const char* line, size_t n) {
    static const char* kws[] = {
        "结论", "建议", "风险", "决定", "结果", "要点", "发现", "意见",
        "综上", "因此", "处置", "摘要", "判断", "分析", "注意", "关键"
    };
    int i;
    for (i = 0; i < (int)(sizeof(kws) / sizeof(kws[0])); i++) {
        if (ContainsSeg(line, n, kws[i])) return 1;
    }
    return 0;
}

/* 超长任务输出截断：保留开头部分 + 含关键词的关键行，并标注截断字符数。 */
static char* TruncateTaskOutput(const char* text) {
    size_t len;
    int total;
    int headBudget, keyBudget;
    StrBuf out, keys;
    size_t pos;
    int inHead, seenHeadLine, headUsed, keyUsed, keyLines, keptChars;
    int removed;
    char* result;

    if (!text) text = "";
    len = strlen(text);
    total = U8CountN(text, len);
    if (total <= TRACE_OUTPUT_MAX_CHARS) return DupStr(text);

    headBudget = TRACE_OUTPUT_MAX_CHARS * 60 / 100;
    keyBudget = TRACE_OUTPUT_MAX_CHARS * 30 / 100;
    SbInit(&out);
    SbInit(&keys);
    pos = 0;
    inHead = 1;
    seenHeadLine = 0;
    headUsed = 0;
    keyUsed = 0;
    keyLines = 0;
    keptChars = 0;

    while (pos < len && !out.oom && !keys.oom) {
        size_t start = pos, end;
        int lineChars;
        while (pos < len && text[pos] != '\n') pos++;
        end = pos;
        if (pos < len && text[pos] == '\n') pos++;
        if (end > start && text[end - 1] == '\r') end--;
        lineChars = U8CountN(text + start, end - start);

        if (inHead) {
            int sep = seenHeadLine ? 1 : 0;
            if (headUsed + sep + lineChars <= headBudget) {
                if (seenHeadLine) SbAddN(&out, "\n", 1);
                SbAddN(&out, text + start, end - start);
                headUsed += sep + lineChars;
                keptChars += lineChars;
                if (lineChars > 0) seenHeadLine = 1;
            } else {
                int remain = headBudget - headUsed - sep;
                if (remain > 0) {
                    size_t takeBytes = U8PrefixN(text + start, end - start, remain);
                    int taken = U8CountN(text + start, takeBytes);
                    if (seenHeadLine) SbAddN(&out, "\n", 1);
                    SbAddN(&out, text + start, takeBytes);
                    headUsed += sep + taken;
                    keptChars += taken;
                    seenHeadLine = 1;
                }
                inHead = 0;
            }
        } else {
            if (lineChars > 0 && keyLines < 12 && LineHasKeyword(text + start, end - start)) {
                int sep = keyLines > 0 ? 1 : 0;
                int remain = keyBudget - keyUsed - sep;
                if (remain > 0) {
                    int take = lineChars <= remain ? lineChars : remain;
                    size_t takeBytes = U8PrefixN(text + start, end - start, take);
                    int taken = U8CountN(text + start, takeBytes);
                    if (taken > 0) {
                        if (keyLines > 0) SbAddN(&keys, "\n", 1);
                        SbAddN(&keys, text + start, takeBytes);
                        keyUsed += sep + taken;
                        keptChars += taken;
                        keyLines++;
                    }
                }
            }
        }
    }

    if (!out.oom && !keys.oom) {
        if (keyLines > 0) {
            SbAdd(&out, "\n【保留关键行】\n");
            SbAddN(&out, keys.p, keys.len);
        }
        removed = total - keptChars;
        if (removed < 0) removed = 0;
        SbAddF(&out, "\n…截断 %d 字符（原文共 %d 字符）…", removed, total);
    }
    SbFree(&keys);
    result = SbTake(&out);
    return result;
}

/* 以 4 空格缩进输出多行文本（Markdown 代码块）；空文本显示“（空）”。 */
static void SbAddIndentedLines(StrBuf* sb, const char* text) {
    const char* p;
    if (!text || !*text) {
        SbAdd(sb, "    （空）\n");
        return;
    }
    p = text;
    for (;;) {
        const char* nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (n > 0 && p[n - 1] == '\r') n--;
        SbAdd(sb, "    ");
        SbAddN(sb, p, n);
        SbAdd(sb, "\n");
        if (!nl) break;
        p = nl + 1;
        if (*p == '\0') break;
    }
}

/* ------------------------------------------------------------------ */
/* Markdown 各章节                                                     */
/* ------------------------------------------------------------------ */

static void AppendFieldLine(StrBuf* sb, const char* label, const char* value, const char* emptyText) {
    SbAddF(sb, "- %s：", label);
    if (!value || !*value) SbAdd(sb, emptyText ? emptyText : "（空）");
    else SbAddInline(sb, value);
    SbAdd(sb, "\n");
}

static void AppendStatusLine(StrBuf* sb, const char* label, const char* raw, const char* zh) {
    SbAddF(sb, "- %s：", label);
    if (!raw || !*raw) {
        SbAdd(sb, "（空）\n");
        return;
    }
    if (zh && strcmp(zh, raw) != 0) SbAddF(sb, "%s（%s）\n", zh, raw);
    else SbAddF(sb, "%s\n", raw);
}

static void AppendTask(StrBuf* sb, cJSON* t) {
    char* id = JFieldText(t, "id");
    char* status = JFieldText(t, "status");
    char* created = JFieldText(t, "created_at");
    char* inputSummary = JFieldText(t, "input_summary");
    char* output = JFieldText(t, "output");

    SbAddF(sb, "#### 任务 %s\n\n", (id && *id) ? id : "（未编号）");
    AppendFieldLine(sb, "任务编号", id, "（空）");
    AppendStatusLine(sb, "状态", status, TaskStatusZh(status));
    AppendFieldLine(sb, "创建时间", created, "（空）");
    AppendFieldLine(sb, "输入摘要", inputSummary, "（空）");
    SbAdd(sb, "- 输出正文：\n");
    if (output && *output) {
        char* trunc = TruncateTaskOutput(output);
        if (trunc) {
            SbAddIndentedLines(sb, trunc);
            free(trunc);
        } else {
            sb->oom = 1;
        }
    } else {
        SbAdd(sb, "    （空）\n");
    }
    SbAdd(sb, "\n");

    free(id);
    free(status);
    free(created);
    free(inputSummary);
    free(output);
}

static void AppendTasksSection(StrBuf* sb, cJSON* root) {
    cJSON* arr = ArrOf(root, "tasks");
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    const char** agents = NULL;
    int nAgents = 0;
    int i, j;

    SbAdd(sb, "## 二、智能体任务推理链\n\n");
    if (n <= 0) {
        SbAdd(sb, "- 无记录\n\n");
        return;
    }

    /* 按 agent_code 首次出现顺序分组 */
    for (i = 0; i < n; i++) {
        cJSON* t = cJSON_GetArrayItem(arr, i);
        const char* code = JStr(t, "agent_code");
        int found = 0;
        if (!*code) code = "未标注";
        for (j = 0; j < nAgents; j++) {
            if (strcmp(agents[j], code) == 0) { found = 1; break; }
        }
        if (!found) {
            const char** na = (const char**)realloc(agents, sizeof(const char*) * (size_t)(nAgents + 1));
            if (!na) { free(agents); sb->oom = 1; return; }
            agents = na;
            agents[nAgents++] = code;
        }
    }

    for (i = 0; i < nAgents; i++) {
        SbAddF(sb, "### 智能体：%s\n\n", agents[i]);
        for (j = 0; j < n; j++) {
            cJSON* t = cJSON_GetArrayItem(arr, j);
            const char* code = JStr(t, "agent_code");
            if (!*code) code = "未标注";
            if (strcmp(code, agents[i]) == 0) AppendTask(sb, t);
        }
    }
    free(agents);
}

static void AppendProposalsSection(StrBuf* sb, cJSON* root) {
    cJSON* arr = ArrOf(root, "proposals");
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    int i;
    SbAdd(sb, "## 三、工具调用提案台账\n\n");
    if (n <= 0) {
        SbAdd(sb, "- 无记录\n\n");
        return;
    }
    for (i = 0; i < n; i++) {
        cJSON* p = cJSON_GetArrayItem(arr, i);
        char* id = JFieldText(p, "id");
        char* tool = JFieldText(p, "tool");
        char* args = JFieldText(p, "args");
        char* status = JFieldText(p, "status");
        char* createdAt = JFieldText(p, "created_at");
        char* decidedAt = JFieldText(p, "decided_at");
        char* result = JFieldText(p, "result");
        char* actor = JFieldText(p, "actor");
        const char* zh = ToolZh(tool);

        SbAddF(sb, "### 提案 %s\n\n", (id && *id) ? id : "（未编号）");
        AppendFieldLine(sb, "提案编号", id, "（空）");
        SbAdd(sb, "- 工具：");
        if (!tool || !*tool) {
            SbAdd(sb, "（空）\n");
        } else if (zh) {
            SbAddInline(sb, zh);
            SbAddF(sb, "（%s）\n", tool);
        } else {
            SbAddInline(sb, tool);
            SbAdd(sb, "\n");
        }
        SbAdd(sb, "- 参数：");
        if (!args || !*args) SbAdd(sb, "（空）");
        else SbAddInline(sb, args);
        SbAdd(sb, "\n");
        AppendStatusLine(sb, "状态", status, ProposalStatusZh(status));
        AppendFieldLine(sb, "创建时间", createdAt, "（空）");
        AppendFieldLine(sb, "决定时间", decidedAt, "（空）");
        AppendFieldLine(sb, "处理结果", result, "（空）");
        AppendFieldLine(sb, "操作人", actor, "（未提供）");
        SbAdd(sb, "\n");

        free(id);
        free(tool);
        free(args);
        free(status);
        free(createdAt);
        free(decidedAt);
        free(result);
        free(actor);
    }
}

static void AppendSuggestionsSection(StrBuf* sb, cJSON* root) {
    cJSON* arr = ArrOf(root, "suggestions");
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    int i;
    SbAdd(sb, "## 四、智能体建议列表\n\n");
    if (n <= 0) {
        SbAdd(sb, "- 无记录\n\n");
        return;
    }
    for (i = 0; i < n; i++) {
        cJSON* s = cJSON_GetArrayItem(arr, i);
        char* id = JFieldText(s, "id");
        char* taskId = JFieldText(s, "task_id");
        char* type = JFieldText(s, "type");
        char* content = JFieldText(s, "content");
        char* confidence = JFieldText(s, "confidence");

        SbAddF(sb, "### 建议 %s\n\n", (id && *id) ? id : "（未编号）");
        AppendFieldLine(sb, "建议编号", id, "（空）");
        AppendFieldLine(sb, "所属任务", taskId, "（空）");
        AppendFieldLine(sb, "类型", type, "（空）");
        AppendFieldLine(sb, "内容", content, "（空）");
        AppendFieldLine(sb, "置信度", confidence, "（空）");
        SbAdd(sb, "\n");

        free(id);
        free(taskId);
        free(type);
        free(content);
        free(confidence);
    }
}

typedef struct {
    cJSON* item;
    double seq;
    int idx;
} EventRef;

static int EventCmp(const void* a, const void* b) {
    const EventRef* ea = (const EventRef*)a;
    const EventRef* eb = (const EventRef*)b;
    if (ea->seq < eb->seq) return -1;
    if (ea->seq > eb->seq) return 1;
    if (ea->idx < eb->idx) return -1;
    if (ea->idx > eb->idx) return 1;
    return 0;
}

static double EventSeqVal(cJSON* e) {
    cJSON* s = GetItem(e, "seq");
    if (s && cJSON_IsNumber(s)) return s->valuedouble;
    if (s && cJSON_IsString(s) && s->valuestring) return atof(s->valuestring);
    return 0.0;
}

static void AppendEventsSection(StrBuf* sb, cJSON* root) {
    cJSON* arr = ArrOf(root, "events");
    int n = arr ? cJSON_GetArraySize(arr) : 0;
    EventRef* refs;
    int i;

    SbAdd(sb, "## 五、案件时间线\n\n");
    if (n <= 0) {
        SbAdd(sb, "- 无记录\n\n");
        return;
    }
    refs = (EventRef*)malloc(sizeof(EventRef) * (size_t)n);
    if (!refs) { sb->oom = 1; return; }
    for (i = 0; i < n; i++) {
        cJSON* e = cJSON_GetArrayItem(arr, i);
        refs[i].item = e;
        refs[i].seq = EventSeqVal(e);
        refs[i].idx = i;
    }
    qsort(refs, (size_t)n, sizeof(EventRef), EventCmp);

    for (i = 0; i < n; i++) {
        cJSON* e = refs[i].item;
        char* seq = JFieldText(e, "seq");
        char* actor = JFieldText(e, "actor");
        char* kind = JFieldText(e, "kind");
        char* detail = JFieldText(e, "detail");
        char* at = JFieldText(e, "at");

        SbAddF(sb, "### 事件 %s\n\n", (seq && *seq) ? seq : "（无序号）");
        AppendFieldLine(sb, "序号", seq, "（空）");
        AppendFieldLine(sb, "时间", at, "（空）");
        AppendFieldLine(sb, "操作主体", actor, "（空）");
        AppendFieldLine(sb, "类型", kind, "（空）");
        AppendFieldLine(sb, "详情", detail, "（空）");
        SbAdd(sb, "\n");

        free(seq);
        free(actor);
        free(kind);
        free(detail);
        free(at);
    }
    free(refs);
}

/* ------------------------------------------------------------------ */
/* 对外 API                                                            */
/* ------------------------------------------------------------------ */

char* TraceBuildMarkdown(const char* input_json, const char* title, char** err_out) {
    cJSON* root = NULL;
    cJSON* caseObj;
    char* caseId = NULL;
    char* caseNo = NULL;
    char* caseTitle = NULL;
    char* generatedAt = NULL;
    int nTasks, nProposals, nSuggestions, nEvents;
    int okTasks = 0, failTasks = 0, otherTasks = 0;
    int aprProposals = 0, rejProposals = 0, pendProposals = 0;
    int i;
    StrBuf sb;
    char* result;

    if (err_out) *err_out = NULL;
    if (!input_json || !*input_json) {
        SetErr(err_out, "输入 JSON 为空");
        return NULL;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        SetErr(err_out, "输入 JSON 解析失败");
        return NULL;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        SetErr(err_out, "输入 JSON 顶层必须为对象");
        return NULL;
    }

    caseObj = GetItem(root, "case");
    caseId = JFieldText(caseObj, "id");
    caseNo = JFieldText(caseObj, "case_no");
    caseTitle = JFieldText(caseObj, "title");
    generatedAt = JFieldText(root, "generated_at");

    nTasks = ArrCount(root, "tasks");
    nProposals = ArrCount(root, "proposals");
    nSuggestions = ArrCount(root, "suggestions");
    nEvents = ArrCount(root, "events");

    {
        cJSON* arr;
        arr = ArrOf(root, "tasks");
        for (i = 0; i < nTasks; i++) {
            cJSON* t = cJSON_GetArrayItem(arr, i);
            cJSON* sv = GetItem(t, "status");
            char* st = JValueText(sv);
            int k = TaskKind(st);
            if (k == 0) okTasks++;
            else if (k == 1) failTasks++;
            else otherTasks++;
            free(st);
        }
        arr = ArrOf(root, "proposals");
        for (i = 0; i < nProposals; i++) {
            cJSON* p = cJSON_GetArrayItem(arr, i);
            cJSON* sv = GetItem(p, "status");
            char* st = JValueText(sv);
            int k = ProposalKind(st);
            if (k == 0) aprProposals++;
            else if (k == 1) rejProposals++;
            else pendProposals++;
            free(st);
        }
    }

    SbInit(&sb);

    SbAdd(&sb, "# ");
    if (title && *title) SbAddInline(&sb, title);
    else SbAdd(&sb, "智能体推理与处置追踪报告");
    SbAdd(&sb, "\n\n");

    SbAdd(&sb, "## 一、报告基本信息\n\n");
    AppendFieldLine(&sb, "案件 ID", caseId, "（未提供）");
    AppendFieldLine(&sb, "案件编号", caseNo, "（未提供）");
    AppendFieldLine(&sb, "案件名称", caseTitle, "（未提供）");
    AppendFieldLine(&sb, "生成时间", generatedAt, "（未提供）");
    SbAdd(&sb, "\n");

    SbAdd(&sb, "### 统计概览\n\n");
    SbAddF(&sb, "- 任务总数：%d（成功 %d / 失败 %d / 其他 %d）\n", nTasks, okTasks, failTasks, otherTasks);
    SbAddF(&sb, "- 提案总数：%d（批准 %d / 拒绝 %d / 待确认 %d）\n", nProposals, aprProposals, rejProposals, pendProposals);
    SbAddF(&sb, "- 建议总数：%d\n", nSuggestions);
    SbAddF(&sb, "- 事件总数：%d\n\n", nEvents);

    AppendTasksSection(&sb, root);
    AppendProposalsSection(&sb, root);
    AppendSuggestionsSection(&sb, root);
    AppendEventsSection(&sb, root);

    SbAdd(&sb, "## 声明\n\n");
    SbAdd(&sb, "声明：本报告由系统自动生成，所有结论须由办案人员复核\n");

    free(caseId);
    free(caseNo);
    free(caseTitle);
    free(generatedAt);
    cJSON_Delete(root);

    result = SbTake(&sb);
    if (!result) {
        SetErr(err_out, "内存不足，生成报告失败");
        return NULL;
    }
    return result;
}

/* 构造导出标题：“案件推理链与处置追踪-<case_no>” */
static char* BuildExportTitle(cJSON* root) {
    cJSON* caseObj = GetItem(root, "case");
    char* caseNo = JFieldText(caseObj, "case_no");
    char* caseId = JFieldText(caseObj, "id");
    const char* use;
    StrBuf sb;
    char* out;

    if (caseNo && *caseNo) use = caseNo;
    else if (caseId && *caseId) use = caseId;
    else use = "未编号";

    SbInit(&sb);
    SbAdd(&sb, "案件推理链与处置追踪-");
    SbAddInline(&sb, use);
    out = SbTake(&sb);
    free(caseNo);
    free(caseId);
    return out;
}

static int ParseRootForExport(const char* input_json, cJSON** outRoot, char** err_out) {
    cJSON* root;
    if (err_out) *err_out = NULL;
    if (!input_json || !*input_json) {
        SetErr(err_out, "输入 JSON 为空");
        return -1;
    }
    root = cJSON_Parse(input_json);
    if (!root) {
        SetErr(err_out, "输入 JSON 解析失败");
        return -1;
    }
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        SetErr(err_out, "输入 JSON 顶层必须为对象");
        return -1;
    }
    *outRoot = root;
    return 0;
}

int TraceExportOfd(const char* input_json, const char* out_path, char** err_out) {
    cJSON* root = NULL;
    char* title = NULL;
    char* md = NULL;
    char* mdErr = NULL;
    char* exportErr = NULL;
    int rc;

    if (err_out) *err_out = NULL;
    if (!out_path || !*out_path) {
        SetErr(err_out, "输出路径为空");
        return -1;
    }
    if (ParseRootForExport(input_json, &root, err_out) != 0) return -1;

    title = BuildExportTitle(root);
    md = TraceBuildMarkdown(input_json, title ? title : NULL, &mdErr);
    if (!md) {
        SetErr(err_out, "%s", mdErr ? mdErr : "生成报告 Markdown 失败");
        free(mdErr);
        free(title);
        cJSON_Delete(root);
        return -1;
    }
    free(mdErr);
    mdErr = NULL;

    rc = OfdExport(out_path, title ? title : "", md, NULL, 0, &exportErr);
    if (rc != 0) {
        SetErr(err_out, "%s", exportErr ? exportErr : "OFD 导出失败");
        free(exportErr);
    } else if (err_out) {
        *err_out = NULL;
    }
    free(md);
    free(title);
    cJSON_Delete(root);
    return rc == 0 ? 0 : -1;
}

int TraceExportPdfA(const char* input_json, const char* out_path, char** err_out) {
    cJSON* root = NULL;
    char* title = NULL;
    char* md = NULL;
    char* mdErr = NULL;
    char* exportErr = NULL;
    int rc;

    if (err_out) *err_out = NULL;
    if (!out_path || !*out_path) {
        SetErr(err_out, "输出路径为空");
        return -1;
    }
    if (ParseRootForExport(input_json, &root, err_out) != 0) return -1;

    title = BuildExportTitle(root);
    md = TraceBuildMarkdown(input_json, title ? title : NULL, &mdErr);
    if (!md) {
        SetErr(err_out, "%s", mdErr ? mdErr : "生成报告 Markdown 失败");
        free(mdErr);
        free(title);
        cJSON_Delete(root);
        return -1;
    }
    free(mdErr);
    mdErr = NULL;

    rc = PdfAExport(out_path, title ? title : "", md, &exportErr);
    if (rc != 0) {
        SetErr(err_out, "%s", exportErr ? exportErr : "PDF/A 导出失败");
        free(exportErr);
    } else if (err_out) {
        *err_out = NULL;
    }
    free(md);
    free(title);
    cJSON_Delete(root);
    return rc == 0 ? 0 : -1;
}

char* TraceBuildManifest(const char* input_json) {
    cJSON* root = NULL;
    char* canonical = NULL;
    char* md = NULL;
    char* combined = NULL;
    char hash[65];
    char* generatedAt = NULL;
    char* caseId = NULL;
    cJSON* out = NULL;
    cJSON* sections = NULL;
    char* result = NULL;
    size_t clen, mlen, total;
    int nTasks, nProposals, nSuggestions, nEvents;
    static const char kSep[] = "\n---\n";

    if (!input_json || !*input_json) return NULL;
    root = cJSON_Parse(input_json);
    if (!root || !cJSON_IsObject(root)) {
        if (root) cJSON_Delete(root);
        return NULL;
    }
    canonical = cJSON_PrintUnformatted(root);
    md = TraceBuildMarkdown(input_json, NULL, NULL);
    if (!canonical || !md) {
        free(canonical);
        free(md);
        cJSON_Delete(root);
        return NULL;
    }
    clen = strlen(canonical);
    mlen = strlen(md);
    total = clen + (sizeof(kSep) - 1) + mlen;
    combined = (char*)malloc(total + 1);
    if (!combined) {
        free(canonical);
        free(md);
        cJSON_Delete(root);
        return NULL;
    }
    memcpy(combined, canonical, clen);
    memcpy(combined + clen, kSep, sizeof(kSep) - 1);
    memcpy(combined + clen + (sizeof(kSep) - 1), md, mlen);
    combined[total] = '\0';

    ComplianceSha256Buffer(combined, total, hash);
    free(combined);
    free(canonical);
    free(md);

    generatedAt = JFieldText(root, "generated_at");
    caseId = JFieldText(GetItem(root, "case"), "id");
    nTasks = ArrCount(root, "tasks");
    nProposals = ArrCount(root, "proposals");
    nSuggestions = ArrCount(root, "suggestions");
    nEvents = ArrCount(root, "events");

    out = cJSON_CreateObject();
    if (out) {
        cJSON_AddStringToObject(out, "sha256", hash);
        cJSON_AddStringToObject(out, "generated_at", generatedAt ? generatedAt : "");
        cJSON_AddStringToObject(out, "case_id", caseId ? caseId : "");
        sections = cJSON_CreateObject();
        if (sections) {
            cJSON_AddNumberToObject(sections, "tasks", nTasks);
            cJSON_AddNumberToObject(sections, "proposals", nProposals);
            cJSON_AddNumberToObject(sections, "suggestions", nSuggestions);
            cJSON_AddNumberToObject(sections, "events", nEvents);
            cJSON_AddItemToObject(out, "sections", sections);
        }
        result = cJSON_Print(out);
        cJSON_Delete(out);
    }

    free(generatedAt);
    free(caseId);
    cJSON_Delete(root);
    return result;
}
