/* xz_innov_correct.c - 犀照创新功能③：AI 智能补正闭环
 *
 * 闭环流程：六维审查发现问题 → 生成可执行补正方案（文书草稿/待办/证据补采/期限提醒）
 *           → 人工确认后写入卷宗（documents / agent_todos）→ 自动复审并对比前后风险。
 *
 * 扩展动作（由 data_cmds.inc 的 XzDataAction 末尾分发调用 XzCorrectAction）：
 *   case.review.correct.plan    {case_id}                 生成补正方案（可选 AI 润色标题/正文）
 *   case.review.correct.list    {case_id?, limit?}        查询历史补正记录
 *   case.review.correct.confirm {id, actions?, actor?}    人工确认后写库（事务）
 *   case.review.correct.verify  {id}                      重新审查并对比前后 finding 差异
 *
 * 未命中动作名一律返回 NULL；所有返回值均为 malloc 的 UTF-8 JSON 字符串。
 * DB 操作遵循项目约定：退出前释放 DbLock，AI/网络调用不在 DbLock 内。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
#include "db.h"
#include "cJSON.h"
#include "case_review.h"
#include "ai.h"
#include "harness.h"

/* data_cmds.inc 提供的案件上下文组装（与 case.review 输入同结构，malloc JSON） */
extern char* XzInnovReviewInput(const char* cid);

/* ================================================================== */
/* 基础工具                                                            */
/* ================================================================== */

static char* RcPrint(cJSON* o) {
    char* s;
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    return s ? s : _strdup("{\"ok\":false,\"message\":\"结果序列化失败\"}");
}

static char* RcFail(const char* msg) {
    cJSON* o = cJSON_CreateObject();
    if (!o) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(o, "ok", 0);
    cJSON_AddStringToObject(o, "message", (msg && msg[0]) ? msg : "操作失败");
    return RcPrint(o);
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static int JInt(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsNumber(v)) return v->valueint;
    if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atoi(v->valuestring);
    return def;
}

static int JBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valueint != 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!strcmp(s, "true") || !strcmp(s, "1")) return 1;
        if (!strcmp(s, "false") || !strcmp(s, "0")) return 0;
    }
    return def;
}

/* UTF-8 安全复制：最多写入 cap-1 字节，且不截断在多字节字符中间 */
static void ClipUtf8(char* dst, int cap, const char* src) {
    size_t n;
    if (!dst || cap <= 0) return;
    dst[0] = 0;
    if (!src) return;
    n = strlen(src);
    if (n > (size_t)(cap - 1)) n = (size_t)(cap - 1);
    while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    memcpy(dst, src, n);
    dst[n] = 0;
}

/* 取全角/半角冒号之后的内容（如“必需文书缺件：立案决定书”→“立案决定书”） */
static void ExtractAfterColon(const char* s, char* out, int cap) {
    const char* p;
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!s || !s[0]) return;
    p = strstr(s, "\xEF\xBC\x9A"); /* 全角冒号 */
    if (p) p += 3;
    else {
        p = strchr(s, ':');
        if (p) p += 1;
        else p = s;
    }
    ClipUtf8(out, cap, p);
}

/* ================================================================== */
/* 持久化表：review_corrections（幂等建表）                             */
/* ================================================================== */

static volatile LONG g_rc_ddl_done = 0;

static void EnsureReviewCorrectionTable(void) {
    LONG st;
    if (!g_db) return;
    st = InterlockedCompareExchange(&g_rc_ddl_done, 1, 0);
    if (st == 2) return;
    if (st == 1) { /* 其它线程正在建表，等待完成 */
        while (InterlockedCompareExchange(&g_rc_ddl_done, 2, 2) != 2) Sleep(0);
        return;
    }
    DbRun("CREATE TABLE IF NOT EXISTS review_corrections("
          "id TEXT PRIMARY KEY, case_id TEXT, before_score INTEGER, after_score INTEGER, "
          "findings_json TEXT, actions_json TEXT, diff_json TEXT, "
          "status TEXT DEFAULT 'proposed', ai_used INTEGER DEFAULT 0, "
          "created_at TEXT, confirmed_at TEXT, verified_at TEXT, actor TEXT)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_review_corrections_case ON review_corrections(case_id)", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_review_corrections_created ON review_corrections(created_at)", NULL, 0);
    InterlockedExchange(&g_rc_ddl_done, 2);
}

/* 沿 use 案件时间线哈希链追加事件（与 data_cmds.inc DCaseEvent 完全同一算法，可 extern 不可用故本地实现） */
static void RcCaseEvent(const char* case_id, const char* actor, const char* kind, const char* detail) {
    char at[32];
    char* prev;
    char canon[2048], h[65];
    const char* ps[7];
    if (!case_id || !case_id[0] || !g_db) return;
    NowStr(at, sizeof(at));
    {
        const char* ps0[1] = { case_id };
        prev = DbScalar("SELECT hash FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT 1", ps0, 1);
    }
    if (!prev || !prev[0]) { free(prev); prev = _strdup("GENESIS"); }
    _snprintf(canon, sizeof(canon), "%s|%s|%s|%s|%s", prev, case_id,
              kind ? kind : "", detail ? detail : "", at);
    canon[sizeof(canon) - 1] = 0;
    Sha256Hex(canon, h);
    ps[0] = case_id;
    ps[1] = (actor && actor[0]) ? actor : "admin";
    ps[2] = kind ? kind : "";
    ps[3] = detail ? detail : "";
    ps[4] = at;
    ps[5] = prev;
    ps[6] = h;
    DbRun("INSERT INTO case_events(case_id,actor,kind,detail,at,prev_hash,hash) VALUES(?,?,?,?,?,?,?)", ps, 7);
    free(prev);
}

/* ================================================================== */
/* 审查结果 → 精简 finding 列表                                        */
/* ================================================================== */

/* 把 dimensions[].findings[] 复制为扁平数组，附加 dimension / dimension_name */
static cJSON* RcEnrichFindings(cJSON* review_root, int* count_out) {
    cJSON* out = cJSON_CreateArray();
    cJSON* dims;
    cJSON* dim;
    int cnt = 0;
    if (count_out) *count_out = 0;
    if (!out) return NULL;
    dims = review_root ? cJSON_GetObjectItemCaseSensitive(review_root, "dimensions") : NULL;
    cJSON_ArrayForEach(dim, dims) {
        cJSON* arr;
        cJSON* f;
        const char* dkey;
        const char* dname;
        if (!cJSON_IsObject(dim)) continue;
        dkey = JStr(dim, "key");
        dname = JStr(dim, "name");
        if (!dname[0]) dname = dkey;
        arr = cJSON_GetObjectItemCaseSensitive(dim, "findings");
        cJSON_ArrayForEach(f, arr) {
            cJSON* cp;
            if (!cJSON_IsObject(f)) continue;
            cp = cJSON_Duplicate(f, 1);
            if (!cp) continue;
            cJSON_AddStringToObject(cp, "dimension", dkey);
            cJSON_AddStringToObject(cp, "dimension_name", dname);
            cJSON_AddItemToArray(out, cp);
            cnt++;
        }
    }
    if (count_out) *count_out = cnt;
    return out;
}

static cJSON* RcCompactFinding(cJSON* f) {
    static const char* keys[] = {
        "rule_id", "severity", "title", "detail", "suggestion",
        "dimension", "dimension_name",
        "evidence_ids", "document_ids", "deadline_ids", "meeting_ids", "measure_ids"
    };
    cJSON* o = cJSON_CreateObject();
    int i;
    if (!o) return NULL;
    for (i = 0; i < (int)(sizeof(keys) / sizeof(keys[0])); i++) {
        cJSON* v = f ? cJSON_GetObjectItemCaseSensitive(f, keys[i]) : NULL;
        if (!v) continue;
        {
            cJSON* d = cJSON_Duplicate(v, 1);
            if (d) cJSON_AddItemToObject(o, keys[i], d);
        }
    }
    return o;
}

/* 稳定比较键：rule_id + dimension + title（多项同规则以多重集配对处理） */
static void RcFindingKey(cJSON* f, char* out, int cap) {
    char rid[160], dim[80], ttl[360];
    ClipUtf8(rid, sizeof(rid), JStr(f, "rule_id"));
    ClipUtf8(dim, sizeof(dim), JStr(f, "dimension"));
    ClipUtf8(ttl, sizeof(ttl), JStr(f, "title"));
    _snprintf(out, (size_t)cap, "%s|%s|%s", rid, dim, ttl);
    if (cap > 0) out[cap - 1] = 0;
}

/* ================================================================== */
/* finding → 可执行补正动作                                             */
/* ================================================================== */

static cJSON* RcBuildAction(cJSON* f, int idx, const char* cid,
                            const char* cno, const char* ctitle,
                            const char* cowner, const char* csummary) {
    const char* rule = JStr(f, "rule_id");
    const char* sev = JStr(f, "severity");
    const char* ftitle = JStr(f, "title");
    const char* detail = JStr(f, "detail");
    const char* sugg = JStr(f, "suggestion");
    const char* dim = JStr(f, "dimension");
    const char* dname = JStr(f, "dimension_name");
    const char* kind = "todo";
    char dtype[180] = "";
    char titleRaw[520] = "";
    char title[256] = "";
    char content[6400] = "";
    char d1[1100] = "";
    char s1[900] = "";
    int priority = 3;
    cJSON* a;
    char aid[16];

    if (!strcmp(sev, "critical")) priority = 1;
    else if (!strcmp(sev, "warning")) priority = 2;

    /* 规则 → 动作类型 / 文书类型映射（确定性、可解释） */
    if (!strcmp(rule, "DOC_REQUIRED_MISSING")) {
        kind = "document_draft";
        ExtractAfterColon(ftitle, dtype, (int)sizeof(dtype));
        if (!dtype[0]) ClipUtf8(dtype, sizeof(dtype), "必需文书");
    } else if (!strcmp(rule, "PROC_MOVED_NO_OPINION")) {
        kind = "document_draft";
        ClipUtf8(dtype, sizeof(dtype), "起诉意见书");
    } else if (!strcmp(rule, "PROC_NOPROSEC_NO_BASIS")) {
        kind = "document_draft";
        ClipUtf8(dtype, sizeof(dtype), "不予立案决定书");
    } else if (!strcmp(rule, "DOC_CONTENT_EMPTY") || !strcmp(rule, "DOC_TITLE_TYPE_MISMATCH")) {
        kind = "document_draft";
        {
            cJSON* dids = cJSON_GetObjectItemCaseSensitive(f, "document_ids");
            cJSON* d0 = (dids && cJSON_IsArray(dids)) ? cJSON_GetArrayItem(dids, 0) : NULL;
            if (d0 && cJSON_IsString(d0) && d0->valuestring && d0->valuestring[0] && g_db) {
                const char* ps[1] = { d0->valuestring };
                char* dt = DbScalar("SELECT COALESCE(type,'') FROM documents WHERE id=?", ps, 1);
                if (dt && dt[0]) ClipUtf8(dtype, sizeof(dtype), dt);
                free(dt);
            }
        }
        if (!dtype[0]) ClipUtf8(dtype, sizeof(dtype), "文书补正稿");
    } else if (strncmp(rule, "EVID_", 5) == 0) {
        kind = "evidence_check";
    } else if (strncmp(rule, "DL_", 3) == 0 ||
               !strcmp(rule, "PROC_MEASURE_NO_DEADLINE") ||
               !strcmp(rule, "PROC_MEASURE_NO_LEGAL_BASIS")) {
        kind = "deadline_todo";
    } else {
        kind = "todo";
    }

    /* 标题 */
    if (!strcmp(kind, "document_draft")) {
        int is_full = (!strcmp(rule, "DOC_CONTENT_EMPTY") || !strcmp(rule, "DOC_TITLE_TYPE_MISMATCH"));
        _snprintf(titleRaw, sizeof(titleRaw), "补正：%s《%s》", is_full ? "补全文书" : "起草", dtype);
    } else if (!strcmp(kind, "evidence_check")) {
        _snprintf(titleRaw, sizeof(titleRaw), "补证：%s", ftitle[0] ? ftitle : "证据补采补正");
    } else if (!strcmp(kind, "deadline_todo")) {
        _snprintf(titleRaw, sizeof(titleRaw), "期限督办：%s", ftitle[0] ? ftitle : "期限处置");
    } else {
        _snprintf(titleRaw, sizeof(titleRaw), "整改：%s", ftitle[0] ? ftitle : "补正事项");
    }
    titleRaw[sizeof(titleRaw) - 1] = 0;
    ClipUtf8(title, sizeof(title), titleRaw);

    ClipUtf8(d1, sizeof(d1), detail[0] ? detail : (ftitle[0] ? ftitle : "审查发现该类问题需补正"));
    ClipUtf8(s1, sizeof(s1), sugg[0] ? sugg : "请对照审查意见逐项核实并补正。");
    {
        const char* no = cno[0] ? cno : "（待填）";
        const char* ttl = ctitle[0] ? ctitle : "（待填）";
        const char* ow = cowner[0] ? cowner : "（待填）";
        const char* sm = csummary[0] ? csummary : "（案件概要待补充）";
        if (!strcmp(kind, "document_draft")) {
            if (!strcmp(rule, "DOC_CONTENT_EMPTY") || !strcmp(rule, "DOC_TITLE_TYPE_MISMATCH")) {
                _snprintf(content, sizeof(content),
                    "《%s》（补正稿）\n\n案号：%s\n案件：%s\n承办人：%s\n\n"
                    "一、问题来源\n%s\n\n"
                    "二、补正依据与说明\n%s\n\n"
                    "三、整改事项\n"
                    "1. 对照审查意见核实并补全《%s》的正文内容与文书要素；\n"
                    "2. 确保文书标题、类型、正文内容与签章送达状态一致；\n"
                    "3. 本稿为补正草稿，请人工审核后按流程签发、签章、送达并归档。\n\n"
                    "法律依据：《中华人民共和国刑事诉讼法》及《公安机关办理刑事案件程序规定》。\n\n"
                    "（本稿由犀照 AI 智能补正闭环依据六维审查结果自动生成，仅供起草参考。）",
                    dtype, no, ttl, ow, d1, s1, dtype);
            } else {
                _snprintf(content, sizeof(content),
                    "《%s》\n\n案号：%s\n案件：%s\n承办人：%s\n\n"
                    "一、基本情况\n%s\n\n"
                    "二、问题与依据\n审查发现：%s\n处理建议：%s\n\n"
                    "三、办理事项\n"
                    "1. 依据审查意见制作《%s》并补齐必备要素；\n"
                    "2. 按程序完成审核、签发、签章与送达，并随案归档；\n"
                    "3. 同步更新案件文书清单与相关期限、措施记录。\n\n"
                    "法律依据：《中华人民共和国刑事诉讼法》及《公安机关办理刑事案件程序规定》。\n\n"
                    "（本稿由犀照 AI 智能补正闭环依据六维审查结果自动生成，请人工核对后签章使用。）",
                    dtype, no, ttl, ow, sm, d1, s1, dtype);
            }
        } else if (!strcmp(kind, "evidence_check")) {
            _snprintf(content, sizeof(content),
                "【证据补采 / 补正清单】\n问题：%s\n整改建议：%s\n处置要求：\n"
                "1. 核对相关证据编号、来源与保管链记录，必要时重新固定、封存并计算哈希；\n"
                "2. 不得凭空新增或伪造证据，补采、补正过程应依法制作笔录并留存记录；\n"
                "3. 完成后在证据保管链与卷宗文书中同步更新。",
                d1, s1);
        } else if (!strcmp(kind, "deadline_todo")) {
            _snprintf(content, sizeof(content),
                "【期限提醒 / 督办】\n问题：%s\n建议措施：%s\n处置要求：\n"
                "1. 立即核对该期限节点剩余时间及法律依据，优先办理或依法办理延期、变更手续；\n"
                "2. 已超期或临近超期的，同步报告承办领导并留存处置记录；\n"
                "3. 办理完成后及时更新期限状态与相关法律文书。",
                d1, s1);
        } else {
            _snprintf(content, sizeof(content),
                "【补正待办】\n问题：%s\n整改建议：%s\n处置要求：\n"
                "1. 逐项核实上述问题并补充完善相关材料；\n"
                "2. 补正结果应体现在案件概要、文书正文或人员、会议记录中；\n"
                "3. 完成后在补正复审中确认该项风险是否已消除。",
                d1, s1);
        }
    }
    content[sizeof(content) - 1] = 0;

    a = cJSON_CreateObject();
    if (!a) return NULL;
    _snprintf(aid, sizeof(aid), "a%d", idx);
    cJSON_AddStringToObject(a, "id", aid);
    cJSON_AddStringToObject(a, "rule_id", rule);
    cJSON_AddStringToObject(a, "severity", sev[0] ? sev : "info");
    cJSON_AddStringToObject(a, "dimension", dim);
    cJSON_AddStringToObject(a, "dimension_name", dname);
    cJSON_AddStringToObject(a, "kind", kind);
    cJSON_AddStringToObject(a, "title", title);
    cJSON_AddStringToObject(a, "content", content);
    if (!strcmp(kind, "document_draft")) cJSON_AddStringToObject(a, "draft_type", dtype);
    cJSON_AddNumberToObject(a, "priority", priority);
    cJSON_AddBoolToObject(a, "enabled", 1);
    {
        cJSON* sf = RcCompactFinding(f);
        if (sf) cJSON_AddItemToObject(a, "source_finding", sf);
    }
    return a;
}

/* ================================================================== */
/* AI 润色（仅在已配置 DeepSeek 时调用；调用方保证不在 DbLock 内）       */
/* ================================================================== */

/* 宽容解析 AI 输出：严格 JSON 数组 / 对象包裹 actions / 截断数组中逐个完整对象 */
static cJSON* RcParseAiArray(const char* s) {
    const char* lb;
    cJSON* direct;
    if (!s) return NULL;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    direct = cJSON_Parse(s);
    if (direct) {
        if (cJSON_IsArray(direct)) return direct;
        if (cJSON_IsObject(direct)) {
            cJSON* acts = cJSON_GetObjectItemCaseSensitive(direct, "actions");
            if (!acts) acts = cJSON_GetObjectItemCaseSensitive(direct, "items");
            if (acts && cJSON_IsArray(acts)) {
                cJSON* cp = cJSON_Duplicate(acts, 1);
                cJSON_Delete(direct);
                return cp;
            }
        }
        cJSON_Delete(direct);
    }
    /* 截取最外层方括号并尝试解析（模型常加 ```json 围栏） */
    lb = strchr(s, '[');
    if (lb) {
        int inStr = 0, esc = 0, depth = 0;
        const char* q;
        const char* end = NULL;
        for (q = lb; *q; q++) {
            char c = *q;
            if (inStr) {
                if (esc) esc = 0;
                else if (c == '\\') esc = 1;
                else if (c == '"') inStr = 0;
            } else {
                if (c == '"') inStr = 1;
                else if (c == '[') depth++;
                else if (c == ']') { depth--; if (depth == 0) { end = q; break; } }
            }
        }
        if (end) {
            size_t len = (size_t)(end - lb + 1);
            char* sub = (char*)malloc(len + 1);
            if (sub) {
                cJSON* arr;
                memcpy(sub, lb, len);
                sub[len] = 0;
                arr = cJSON_Parse(sub);
                free(sub);
                if (arr && cJSON_IsArray(arr)) return arr;
                if (arr) cJSON_Delete(arr);
            }
        }
        /* 半截数组（输出被 max_tokens 截断）：逐个扫描完整对象 */
        {
            cJSON* arr = cJSON_CreateArray();
            const char* p;
            if (!arr) return NULL;
            for (p = lb; *p; p++) {
                int inStr = 0, esc = 0, depth = 0;
                const char* q;
                const char* end2 = NULL;
                if (*p != '{') continue;
                for (q = p; *q; q++) {
                    char c = *q;
                    if (inStr) {
                        if (esc) esc = 0;
                        else if (c == '\\') esc = 1;
                        else if (c == '"') inStr = 0;
                    } else {
                        if (c == '"') inStr = 1;
                        else if (c == '{') depth++;
                        else if (c == '}') { depth--; if (depth == 0) { end2 = q; break; } }
                    }
                }
                if (!end2) break;
                {
                    size_t len = (size_t)(end2 - p + 1);
                    char* sub = (char*)malloc(len + 1);
                    if (sub) {
                        cJSON* obj;
                        memcpy(sub, p, len);
                        sub[len] = 0;
                        obj = cJSON_Parse(sub);
                        free(sub);
                        if (obj && cJSON_IsObject(obj)) {
                            if (JStr(obj, "id")[0] && (JStr(obj, "title")[0] || JStr(obj, "content")[0]))
                                cJSON_AddItemToArray(arr, obj);
                            else
                                cJSON_Delete(obj);
                        } else if (obj) {
                            cJSON_Delete(obj);
                        }
                    }
                }
                p = end2;
            }
            if (cJSON_GetArraySize(arr) > 0) return arr;
            cJSON_Delete(arr);
        }
    }
    return NULL;
}

/* 批量润色 actions 的 title/content；成功且至少覆盖一条返回 1（ai_used=1），否则 0 */
static int RcAiPolishActions(const char* cid, const char* cno, const char* ctitle,
                             const char* csummary, int score, cJSON* actions) {
    static const char* SYS =
        "你是公安机关法制审核与案件补正文书助手。只输出一个严格紧凑的 JSON 数组，"
        "不要 markdown 代码块、不要任何解释。输入给出案件摘要与若干补正动作"
        "(id、severity、kind、title、problem、suggestion)。"
        "你必须对每个输入 id 输出且仅输出一个对象："
        "{\"id\":\"a1\",\"title\":\"...\",\"content\":\"...\"}，不得新增、删除或改动 id。"
        "title 为不超过 24 字的中文补正任务标题；content 为可直接编辑使用的中文正式正文："
        "document_draft 为正式文书/情况说明草稿，包含标题、问题来源、依据与整改事项，"
        "控制在 180 字以内；其他类型为简洁明确的待办/补采/期限处置正文，不超过 110 字。"
        "必须多动作时全部输出但在字数内尽量精炼；不得编造未提供的人员姓名、证据编号或案件事实。";
    cJSON* payload;
    cJSON* items;
    cJSON* a;
    char* user_prompt = NULL;
    char* out = NULL;
    cJSON* patch = NULL;
    char err[256] = "";
    int updated = 0;

    payload = cJSON_CreateObject();
    if (!payload) return 0;
    cJSON_AddStringToObject(payload, "case_no", cno ? cno : "");
    cJSON_AddStringToObject(payload, "case_title", ctitle ? ctitle : "");
    cJSON_AddStringToObject(payload, "case_summary", csummary ? csummary : "");
    cJSON_AddNumberToObject(payload, "score", score);
    items = cJSON_CreateArray();
    if (!items) { cJSON_Delete(payload); return 0; }
    cJSON_AddItemToObject(payload, "items", items);
    cJSON_ArrayForEach(a, actions) {
        cJSON* sf = cJSON_GetObjectItemCaseSensitive(a, "source_finding");
        cJSON* it = cJSON_CreateObject();
        char pbuf[300], sbuf[240];
        if (!it) continue;
        ClipUtf8(pbuf, sizeof(pbuf), JStr(sf, "detail"));
        ClipUtf8(sbuf, sizeof(sbuf), JStr(sf, "suggestion"));
        cJSON_AddStringToObject(it, "id", JStr(a, "id"));
        cJSON_AddStringToObject(it, "severity", JStr(a, "severity"));
        cJSON_AddStringToObject(it, "kind", JStr(a, "kind"));
        cJSON_AddStringToObject(it, "title", JStr(a, "title"));
        cJSON_AddStringToObject(it, "problem", pbuf);
        cJSON_AddStringToObject(it, "suggestion", sbuf);
        cJSON_AddItemToArray(items, it);
    }
    user_prompt = cJSON_PrintUnformatted(payload);
    cJSON_Delete(payload);
    if (!user_prompt) return 0;
    out = (char*)malloc(65536);
    if (!out) { free(user_prompt); return 0; }
    out[0] = 0;
    if (AiJsonSimpleRole("extract", cid ? cid : "", SYS, user_prompt, out, 65536, err, (int)sizeof(err))) {
        patch = RcParseAiArray(out);
    }
    free(out);
    free(user_prompt);
    if (patch) {
        cJSON* it;
        cJSON_ArrayForEach(it, patch) {
            const char* id;
            const char* t;
            const char* c;
            cJSON* act;
            if (!cJSON_IsObject(it)) continue;
            id = JStr(it, "id");
            t = JStr(it, "title");
            c = JStr(it, "content");
            if (!id[0] || (!t[0] && !c[0])) continue;
            cJSON_ArrayForEach(act, actions) {
                if (strcmp(JStr(act, "id"), id) != 0) continue;
                if (t[0]) {
                    char tb[512];
                    ClipUtf8(tb, sizeof(tb), t);
                    if (tb[0]) {
                        cJSON_DeleteItemFromObjectCaseSensitive(act, "title");
                        cJSON_AddStringToObject(act, "title", tb);
                        updated = 1;
                    }
                }
                if (c[0]) {
                    char cb[6400];
                    ClipUtf8(cb, sizeof(cb), c);
                    if (cb[0]) {
                        cJSON_DeleteItemFromObjectCaseSensitive(act, "content");
                        cJSON_AddStringToObject(act, "content", cb);
                        updated = 1;
                    }
                }
                break;
            }
        }
        cJSON_Delete(patch);
    }
    return updated ? 1 : 0;
}

/* ================================================================== */
/* 动作 1：case.review.correct.plan                                    */
/* ================================================================== */

static char* RcPlan(cJSON* args, const char* user) {
    const char* cid = JStr(args, "case_id");
    const char* actor = (user && user[0]) ? user : "admin";
    char* inp = NULL;
    char* res = NULL;
    char* rerr = NULL;
    cJSON* rroot = NULL;
    cJSON* findings = NULL;
    cJSON* actions = NULL;
    cJSON* out = NULL;
    char* findings_json = NULL;
    char* actions_json = NULL;
    int before_score = 0;
    int fcount = 0;
    int ai_used = 0;
    char summary[1024] = "";
    char cno[160] = "", ctitle[320] = "", cowner[160] = "", csummary[2048] = "";

    if (!cid[0]) cid = JStr(args, "id");
    if (!cid[0]) return RcFail("缺少 case_id");
    if (!g_db) return RcFail("数据库未就绪");
    EnsureReviewCorrectionTable();

    {
        const char* ps[1] = { cid };
        char* chk = DbScalar("SELECT id FROM cases WHERE id=?", ps, 1);
        if (!chk || !chk[0]) { free(chk); return RcFail("案件不存在或已被删除"); }
        free(chk);
    }

    inp = XzInnovReviewInput(cid);
    if (!inp) return RcFail("组装卷宗数据失败");
    {
        cJSON* inroot = cJSON_Parse(inp);
        cJSON* cobj = inroot ? cJSON_GetObjectItemCaseSensitive(inroot, "case") : NULL;
        if (cobj && cJSON_IsObject(cobj)) {
            ClipUtf8(cno, sizeof(cno), JStr(cobj, "case_no"));
            ClipUtf8(ctitle, sizeof(ctitle), JStr(cobj, "title"));
            ClipUtf8(cowner, sizeof(cowner), JStr(cobj, "owner"));
            ClipUtf8(csummary, sizeof(csummary), JStr(cobj, "summary"));
        }
        if (inroot) cJSON_Delete(inroot);
    }
    {
        int rc = CaseReviewRun(inp, &res, &rerr);
        free(inp);
        inp = NULL;
        if (rc != 0 || !res) {
            char msg[512];
            ClipUtf8(msg, sizeof(msg), (rerr && rerr[0]) ? rerr : "卷宗审查失败");
            free(rerr);
            return RcFail(msg);
        }
        free(rerr);
        rerr = NULL;
    }
    rroot = cJSON_Parse(res);
    free(res);
    res = NULL;
    if (!rroot) return RcFail("审查结果解析失败");

    before_score = JInt(rroot, "score", 0);
    ClipUtf8(summary, sizeof(summary), JStr(rroot, "summary"));
    if (!summary[0]) _snprintf(summary, sizeof(summary), "六维审查完成：综合评分 %d 分。", before_score);
    summary[sizeof(summary) - 1] = 0;

    findings = RcEnrichFindings(rroot, &fcount);
    cJSON_Delete(rroot);
    rroot = NULL;
    if (!findings) return RcFail("内存不足");

    actions = cJSON_CreateArray();
    if (!actions) { cJSON_Delete(findings); return RcFail("内存不足"); }
    {
        cJSON* f;
        int idx = 0;
        cJSON_ArrayForEach(f, findings) {
            cJSON* act;
            idx++;
            act = RcBuildAction(f, idx, cid, cno, ctitle, cowner, csummary);
            if (act) cJSON_AddItemToArray(actions, act);
        }
    }

    /* AI 批量润色：未配置/失败/解析失败则保留模板（ai_used=0），绝不失败 */
    if (fcount > 0 && AiHasDeepSeek()) {
        ai_used = RcAiPolishActions(cid, cno, ctitle, csummary, before_score, actions);
    }

    {
        char rid[64], at[32], scoreBuf[32], aiBuf[8];
        cJSON* fobj;
        const char* ps[9];
        int ok;
        NewId("rc", rid, sizeof(rid));
        NowStr(at, sizeof(at));
        _snprintf(scoreBuf, sizeof(scoreBuf), "%d", before_score);
        _snprintf(aiBuf, sizeof(aiBuf), "%d", ai_used);

        fobj = cJSON_CreateObject();
        if (!fobj) { cJSON_Delete(findings); cJSON_Delete(actions); return RcFail("内存不足"); }
        cJSON_AddNumberToObject(fobj, "score", before_score);
        cJSON_AddStringToObject(fobj, "summary", summary);
        cJSON_AddNumberToObject(fobj, "findings_count", fcount);
        cJSON_AddItemToObject(fobj, "findings", findings);
        findings = NULL;
        findings_json = cJSON_PrintUnformatted(fobj);
        cJSON_Delete(fobj);
        actions_json = cJSON_PrintUnformatted(actions);
        if (!findings_json || !actions_json) {
            free(findings_json); free(actions_json);
            cJSON_Delete(actions);
            return RcFail("方案序列化失败");
        }
        ps[0] = rid;
        ps[1] = cid;
        ps[2] = scoreBuf;
        ps[3] = findings_json;
        ps[4] = actions_json;
        ps[5] = "proposed";
        ps[6] = aiBuf;
        ps[7] = at;
        ps[8] = actor;
        ok = DbRun("INSERT INTO review_corrections(id,case_id,before_score,after_score,findings_json,actions_json,"
                   "diff_json,status,ai_used,created_at,actor) VALUES(?,?,?,NULL,?,?,'',?,?,?,?)", ps, 9);
        free(findings_json);
        free(actions_json);
        if (!ok) { cJSON_Delete(actions); return RcFail("补正方案保存失败"); }

        Audit(actor, "REVIEW_CORRECTION_PLAN", "case", cid, "生成AI补正方案");

        out = cJSON_CreateObject();
        if (!out) { cJSON_Delete(actions); return RcFail("内存不足"); }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "id", rid);
        cJSON_AddStringToObject(out, "case_id", cid);
        cJSON_AddNumberToObject(out, "before_score", before_score);
        cJSON_AddNumberToObject(out, "score_before", before_score);
        cJSON_AddBoolToObject(out, "ai_used", ai_used ? 1 : 0);
        cJSON_AddStringToObject(out, "summary", summary);
        cJSON_AddItemToObject(out, "actions", actions);
        cJSON_AddNumberToObject(out, "before_findings_count", fcount);
        if (fcount == 0)
            cJSON_AddStringToObject(out, "message", "当前未发现问题");
        else
            cJSON_AddStringToObject(out, "message", ai_used ? "已生成 AI 智能补正方案，请人工确认后写库"
                                                              : "已生成补正方案（模板），请人工确认后写库");
        return RcPrint(out);
    }
}

/* ================================================================== */
/* 动作 2：case.review.correct.list                                    */
/* ================================================================== */

static char* RcList(cJSON* args) {
    const char* cid = JStr(args, "case_id");
    int limit = JInt(args, "limit", 20);
    char sql[1400];
    cJSON* out;
    cJSON* items;
    int prepared = 0;

    if (!cid[0]) cid = JStr(args, "id");
    if (!g_db) return RcFail("数据库未就绪");
    EnsureReviewCorrectionTable();
    if (limit <= 0) limit = 20;
    if (limit > 100) limit = 100;

    if (cid[0]) {
        _snprintf(sql, sizeof(sql),
            "SELECT id,COALESCE(case_id,''),COALESCE(before_score,0),after_score,COALESCE(status,'proposed'),"
            "COALESCE(ai_used,0),COALESCE(created_at,''),COALESCE(confirmed_at,''),COALESCE(verified_at,''),"
            "COALESCE(actions_json,'[]'),COALESCE(diff_json,''),COALESCE(findings_json,'') "
            "FROM review_corrections WHERE case_id=? ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
    } else {
        _snprintf(sql, sizeof(sql),
            "SELECT id,COALESCE(case_id,''),COALESCE(before_score,0),after_score,COALESCE(status,'proposed'),"
            "COALESCE(ai_used,0),COALESCE(created_at,''),COALESCE(confirmed_at,''),COALESCE(verified_at,''),"
            "COALESCE(actions_json,'[]'),COALESCE(diff_json,''),COALESCE(findings_json,'') "
            "FROM review_corrections ORDER BY created_at DESC, rowid DESC LIMIT %d", limit);
    }
    sql[sizeof(sql) - 1] = 0;

    out = cJSON_CreateObject();
    items = cJSON_CreateArray();
    if (!out || !items) { if (out) cJSON_Delete(out); if (items) cJSON_Delete(items); return RcFail("内存不足"); }
    cJSON_AddItemToObject(out, "items", items);

    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
            prepared = 1;
            if (cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* it = cJSON_CreateObject();
                const unsigned char* v;
                const char* p;
                if (!it) continue;
                v = S.column_text(st, 0); cJSON_AddStringToObject(it, "id", v ? (const char*)v : "");
                v = S.column_text(st, 1); cJSON_AddStringToObject(it, "case_id", v ? (const char*)v : "");
                v = S.column_text(st, 2); cJSON_AddNumberToObject(it, "before_score", v ? atoi((const char*)v) : 0);
                v = S.column_text(st, 3);
                if (v && v[0]) cJSON_AddNumberToObject(it, "after_score", atoi((const char*)v));
                else cJSON_AddNullToObject(it, "after_score");
                v = S.column_text(st, 4); cJSON_AddStringToObject(it, "status", v ? (const char*)v : "proposed");
                v = S.column_text(st, 5); cJSON_AddBoolToObject(it, "ai_used", (v && atoi((const char*)v)) ? 1 : 0);
                v = S.column_text(st, 6); cJSON_AddStringToObject(it, "created_at", v ? (const char*)v : "");
                v = S.column_text(st, 7); cJSON_AddStringToObject(it, "confirmed_at", v ? (const char*)v : "");
                v = S.column_text(st, 8); cJSON_AddStringToObject(it, "verified_at", v ? (const char*)v : "");
                /* actions */
                v = S.column_text(st, 9);
                p = v ? (const char*)v : "[]";
                {
                    cJSON* acts = cJSON_Parse(p);
                    int acnt = 0;
                    if (acts && cJSON_IsArray(acts)) {
                        acnt = cJSON_GetArraySize(acts);
                        cJSON_AddItemToObject(it, "actions", acts);
                    } else {
                        if (acts) cJSON_Delete(acts);
                        cJSON_AddItemToObject(it, "actions", cJSON_CreateArray());
                    }
                    cJSON_AddNumberToObject(it, "actions_count", acnt);
                }
                /* diff */
                v = S.column_text(st, 10);
                p = v ? (const char*)v : "";
                {
                    int resolved_count = 0;
                    cJSON* diff = p[0] ? cJSON_Parse(p) : NULL;
                    if (diff && cJSON_IsObject(diff)) {
                        cJSON* rv = cJSON_GetObjectItemCaseSensitive(diff, "resolved");
                        if (rv && cJSON_IsArray(rv)) resolved_count = cJSON_GetArraySize(rv);
                        cJSON_AddItemToObject(it, "diff", diff);
                    } else {
                        if (diff) cJSON_Delete(diff);
                        cJSON_AddNullToObject(it, "diff");
                    }
                    cJSON_AddNumberToObject(it, "resolved_count", resolved_count);
                }
                /* summary */
                v = S.column_text(st, 11);
                p = v ? (const char*)v : "";
                {
                    char sm[1024] = "";
                    if (p[0]) {
                        cJSON* froot = cJSON_Parse(p);
                        if (froot) {
                            ClipUtf8(sm, sizeof(sm), JStr(froot, "summary"));
                            cJSON_Delete(froot);
                        }
                    }
                    cJSON_AddStringToObject(it, "summary", sm);
                }
                cJSON_AddItemToArray(items, it);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!prepared) { cJSON_Delete(out); return RcFail("读取补正历史失败"); }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddNumberToObject(out, "count", cJSON_GetArraySize(items));
    return RcPrint(out);
}

/* ================================================================== */
/* 动作 3：case.review.correct.confirm                                 */
/* ================================================================== */

static int RcActionEnabled(cJSON* a) {
    return JBool(a, "enabled", 1);
}

static char* RcConfirm(cJSON* args, const char* user) {
    const char* id = JStr(args, "id");
    const char* actor = JStr(args, "actor");
    char* rec_case = NULL;
    char* rec_status = NULL;
    char* rec_actions = NULL;
    cJSON* actions = NULL;
    int doc_count = 0, todo_count = 0, skipped_count = 0;
    char at[32];
    char failmsg[320] = "";

    if (!id[0]) return RcFail("缺少补正记录 id");
    if (!g_db) return RcFail("数据库未就绪");
    if (!actor[0]) actor = (user && user[0]) ? user : "admin";
    EnsureReviewCorrectionTable();
    HarnessEnsureTables();

    /* 读取记录（与事务在同一把全局锁内，避免并发重复确认） */
    DbLock();
    if (!g_db) { DbUnlock(); return RcFail("数据库未就绪"); }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(status,'proposed'),COALESCE(actions_json,'[]') "
                               "FROM review_corrections WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* v0 = (const char*)S.column_text(st, 0);
                const char* v1 = (const char*)S.column_text(st, 1);
                const char* v2 = (const char*)S.column_text(st, 2);
                rec_case = _strdup(v0 ? v0 : "");
                rec_status = _strdup(v1 ? v1 : "proposed");
                rec_actions = _strdup(v2 ? v2 : "[]");
            }
            S.finalize(st);
        }
    }
    if (!rec_case || !rec_status || !rec_actions) {
        DbUnlock();
        free(rec_case); free(rec_status); free(rec_actions);
        return RcFail("补正记录不存在");
    }

    /* 已确认 / 已复审：幂等返回，避免重复写库 */
    if (!strcmp(rec_status, "confirmed") || !strcmp(rec_status, "verified")) {
        cJSON* out;
        cJSON* acts = rec_actions[0] ? cJSON_Parse(rec_actions) : NULL;
        int docs = 0, todos = 0;
        DbUnlock();
        if (acts && cJSON_IsArray(acts)) {
            cJSON* a;
            cJSON_ArrayForEach(a, acts) {
                if (!cJSON_IsObject(a)) continue;
                if (JStr(a, "doc_id")[0]) docs++;
                if (JStr(a, "todo_id")[0]) todos++;
            }
        } else {
            if (acts) cJSON_Delete(acts);
            acts = cJSON_CreateArray();
        }
        out = cJSON_CreateObject();
        if (!out) { cJSON_Delete(acts); free(rec_case); free(rec_status); free(rec_actions); return RcFail("内存不足"); }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "id", id);
        cJSON_AddStringToObject(out, "status", rec_status);
        cJSON_AddBoolToObject(out, "idempotent", 1);
        {
            cJSON* created = cJSON_CreateObject();
            cJSON_AddNumberToObject(created, "documents", docs);
            cJSON_AddNumberToObject(created, "todos", todos);
            cJSON_AddItemToObject(out, "created", created);
        }
        cJSON_AddItemToObject(out, "actions", acts);
        {
            char msg[200];
            _snprintf(msg, sizeof(msg), "该补正记录已%s，无需重复写库（已写入文书草稿 %d 份、待办 %d 条）",
                      !strcmp(rec_status, "verified") ? "复审" : "确认", docs, todos);
            msg[sizeof(msg) - 1] = 0;
            cJSON_AddStringToObject(out, "message", msg);
        }
        free(rec_case); free(rec_status); free(rec_actions);
        return RcPrint(out);
    }

    /* 以前端回传的 actions 优先（含用户编辑结果），否则使用方案中的原 actions */
    {
        cJSON* argA = args ? cJSON_GetObjectItemCaseSensitive(args, "actions") : NULL;
        if (argA && cJSON_IsArray(argA)) {
            actions = cJSON_Duplicate(argA, 1);
        } else {
            cJSON* pa = rec_actions[0] ? cJSON_Parse(rec_actions) : NULL;
            if (pa && cJSON_IsArray(pa)) actions = pa;
            else { if (pa) cJSON_Delete(pa); actions = cJSON_CreateArray(); }
        }
    }
    if (!actions) {
        DbUnlock();
        free(rec_case); free(rec_status); free(rec_actions);
        return RcFail("内存不足");
    }

    if (S.exec(g_db, "BEGIN IMMEDIATE", NULL, NULL, NULL) != SQLITE_OK) {
        DbUnlock();
        cJSON_Delete(actions);
        free(rec_case); free(rec_status); free(rec_actions);
        return RcFail("数据库忙，请稍后重试");
    }
    NowStr(at, sizeof(at));

    {
        cJSON* a;
        int txn_ok = 1;
        cJSON_ArrayForEach(a, actions) {
            const char* kind;
            char title[520], content[6400];
            if (!cJSON_IsObject(a)) continue;
            if (!RcActionEnabled(a)) {
                cJSON_DeleteItemFromObjectCaseSensitive(a, "skipped");
                cJSON_AddBoolToObject(a, "skipped", 1);
                skipped_count++;
                continue;
            }
            kind = JStr(a, "kind");
            ClipUtf8(title, sizeof(title), JStr(a, "title"));
            ClipUtf8(content, sizeof(content), JStr(a, "content"));
            if (!title[0]) {
                ClipUtf8(title, sizeof(title), !strcmp(kind, "document_draft") ? "补正文书草稿" : "补正待办");
            }
            if (!strcmp(kind, "document_draft")) {
                char dtype[180];
                char docid[64];
                const char* ps[7];
                ClipUtf8(dtype, sizeof(dtype), JStr(a, "draft_type"));
                if (!dtype[0]) ClipUtf8(dtype, sizeof(dtype), "补正文书");
                if (!content[0]) ClipUtf8(content, sizeof(content), title);
                NewId("doc", docid, sizeof(docid));
                ps[0] = docid;
                ps[1] = rec_case;
                ps[2] = dtype;
                ps[3] = title;
                ps[4] = "DRAFT";
                ps[5] = content;
                ps[6] = at;
                if (!DbRun("INSERT INTO documents(id,case_id,type,title,status,content,version,created_at) "
                           "VALUES(?,?,?,?,?,?,1,?)", ps, 7)) {
                    txn_ok = 0;
                    _snprintf(failmsg, sizeof(failmsg), "文书草稿写入失败（%s）", title);
                    failmsg[sizeof(failmsg) - 1] = 0;
                    break;
                }
                cJSON_DeleteItemFromObjectCaseSensitive(a, "doc_id");
                cJSON_AddStringToObject(a, "doc_id", docid);
                cJSON_DeleteItemFromObjectCaseSensitive(a, "doc_type");
                cJSON_AddStringToObject(a, "doc_type", dtype);
                doc_count++;
                Audit(actor, "DOCUMENT_DRAFTED", "document", docid, dtype);
                RcCaseEvent(rec_case, actor, "文书生成", title);
            } else {
                int pri = JInt(a, "priority", 2);
                char prib[16];
                char todoid[64];
                char meta_content[1024];
                char* meta_json;
                cJSON* meta;
                const char* ps[10];
                int ok;
                if (pri < 0) pri = 0;
                if (pri > 9) pri = 9;
                _snprintf(prib, sizeof(prib), "%d", pri);
                NewId("todo", todoid, sizeof(todoid));
                ClipUtf8(meta_content, sizeof(meta_content), content);
                meta = cJSON_CreateObject();
                if (!meta) {
                    txn_ok = 0;
                    _snprintf(failmsg, sizeof(failmsg), "内存不足，补正待办写入失败");
                    break;
                }
                cJSON_AddStringToObject(meta, "correction_id", id);
                cJSON_AddStringToObject(meta, "action_id", JStr(a, "id"));
                cJSON_AddStringToObject(meta, "rule_id", JStr(a, "rule_id"));
                cJSON_AddStringToObject(meta, "kind", kind[0] ? kind : "todo");
                cJSON_AddStringToObject(meta, "severity", JStr(a, "severity"));
                cJSON_AddStringToObject(meta, "dimension", JStr(a, "dimension"));
                cJSON_AddStringToObject(meta, "content", meta_content);
                if (JStr(a, "draft_type")[0]) cJSON_AddStringToObject(meta, "draft_type", JStr(a, "draft_type"));
                meta_json = cJSON_PrintUnformatted(meta);
                cJSON_Delete(meta);
                if (!meta_json) meta_json = _strdup("{}");
                if (!meta_json) {
                    txn_ok = 0;
                    _snprintf(failmsg, sizeof(failmsg), "内存不足，补正待办写入失败");
                    break;
                }
                ps[0] = todoid;
                ps[1] = rec_case;
                ps[2] = id;
                ps[3] = "review_correct";
                ps[4] = title;
                ps[5] = "pending";
                ps[6] = prib;
                ps[7] = at;
                ps[8] = at;
                ps[9] = meta_json;
                ok = DbRun("INSERT INTO agent_todos(id,case_id,run_id,agent,title,status,priority,created_at,updated_at,meta_json) "
                           "VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10);
                free(meta_json);
                if (!ok) {
                    txn_ok = 0;
                    _snprintf(failmsg, sizeof(failmsg), "补正待办写入失败（%s）", title);
                    failmsg[sizeof(failmsg) - 1] = 0;
                    break;
                }
                cJSON_DeleteItemFromObjectCaseSensitive(a, "todo_id");
                cJSON_AddStringToObject(a, "todo_id", todoid);
                todo_count++;
                Audit(actor, "TODO_CREATED", "agent_todo", todoid, title);
            }
        }

        if (txn_ok) {
            char* final_actions = cJSON_PrintUnformatted(actions);
            if (!final_actions) {
                txn_ok = 0;
                _snprintf(failmsg, sizeof(failmsg), "补正方案序列化失败");
            } else {
                char detail[256];
                const char* ps[4];
                int ok_upd, ok_aud;
                if (skipped_count) {
                    _snprintf(detail, sizeof(detail), "写入文书草稿 %d 份、待办 %d 条，跳过 %d 项未勾选动作",
                              doc_count, todo_count, skipped_count);
                } else {
                    _snprintf(detail, sizeof(detail), "写入文书草稿 %d 份、待办 %d 条",
                              doc_count, todo_count);
                }
                detail[sizeof(detail) - 1] = 0;
                ps[0] = final_actions;
                ps[1] = at;
                ps[2] = actor;
                ps[3] = id;
                ok_upd = DbRun("UPDATE review_corrections SET actions_json=?, status='confirmed', confirmed_at=?, actor=? WHERE id=?", ps, 4);
                ok_aud = ok_upd ? Audit(actor, "REVIEW_CORRECTION_CONFIRMED", "review_correction", id, detail) : 0;
                free(final_actions);
                if (!ok_upd || !ok_aud) {
                    txn_ok = 0;
                    _snprintf(failmsg, sizeof(failmsg), "补正确认状态保存失败");
                }
            }
        }

        if (!txn_ok) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            cJSON_Delete(actions);
            free(rec_case); free(rec_status); free(rec_actions);
            return RcFail(failmsg[0] ? failmsg : "补正写库失败");
        }
        if (S.exec(g_db, "COMMIT", NULL, NULL, NULL) != SQLITE_OK) {
            S.exec(g_db, "ROLLBACK", NULL, NULL, NULL);
            DbUnlock();
            cJSON_Delete(actions);
            free(rec_case); free(rec_status); free(rec_actions);
            return RcFail("补正确认提交失败");
        }
    }
    DbUnlock();
    free(rec_case); free(rec_status); free(rec_actions);

    {
        cJSON* out = cJSON_CreateObject();
        if (!out) { cJSON_Delete(actions); return RcFail("内存不足"); }
        cJSON_AddBoolToObject(out, "ok", 1);
        cJSON_AddStringToObject(out, "id", id);
        cJSON_AddStringToObject(out, "status", "confirmed");
        {
            cJSON* created = cJSON_CreateObject();
            cJSON_AddNumberToObject(created, "documents", doc_count);
            cJSON_AddNumberToObject(created, "todos", todo_count);
            cJSON_AddItemToObject(out, "created", created);
        }
        {
            char msg[300];
            if (skipped_count)
                _snprintf(msg, sizeof(msg), "已写入 %d 份文书草稿、%d 条待办（跳过 %d 项未勾选动作）",
                          doc_count, todo_count, skipped_count);
            else
                _snprintf(msg, sizeof(msg), "已写入 %d 份文书草稿、%d 条待办", doc_count, todo_count);
            msg[sizeof(msg) - 1] = 0;
            cJSON_AddStringToObject(out, "message", msg);
        }
        cJSON_AddItemToObject(out, "actions", actions);
        return RcPrint(out);
    }
}

/* ================================================================== */
/* 动作 4：case.review.correct.verify                                  */
/* ================================================================== */

static void RcAddDupToArray(cJSON* arr, cJSON* item) {
    cJSON* cp;
    if (!arr || !item) return;
    cp = cJSON_Duplicate(item, 1);
    if (cp) cJSON_AddItemToArray(arr, cp);
}

static char* RcVerify(cJSON* args, const char* user) {
    const char* id = JStr(args, "id");
    const char* actor = (user && user[0]) ? user : "admin";
    char* cid = NULL;
    char* findings_json = NULL;
    char* inp = NULL;
    char* res = NULL;
    char* rerr = NULL;
    char* diff_json = NULL;
    cJSON* rroot = NULL;
    cJSON* after = NULL;
    cJSON* before = NULL;
    cJSON* resolved = NULL;
    cJSON* persisting = NULL;
    cJSON* new_issue = NULL;
    cJSON* diff = NULL;
    cJSON* out = NULL;
    int before_score = 0;
    int after_score = 0;
    int nb = 0, na = 0;
    int nres = 0, nper = 0, nnew = 0;
    int delta = 0;
    int i, j;
    char* bmatched = NULL;
    char* amatched = NULL;
    char summary[700];

    if (!id[0]) return RcFail("缺少补正记录 id");
    if (!g_db) return RcFail("数据库未就绪");
    EnsureReviewCorrectionTable();

    DbLock();
    if (g_db) {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT COALESCE(case_id,''),COALESCE(before_score,0),COALESCE(findings_json,'') "
                               "FROM review_corrections WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                const char* v0 = (const char*)S.column_text(st, 0);
                const char* v1 = (const char*)S.column_text(st, 1);
                const char* v2 = (const char*)S.column_text(st, 2);
                cid = _strdup(v0 ? v0 : "");
                before_score = v1 ? atoi(v1) : 0;
                findings_json = _strdup(v2 ? v2 : "");
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    if (!cid) return RcFail("补正记录不存在");
    if (!cid[0]) { free(cid); free(findings_json); return RcFail("补正记录缺少案件信息"); }

    /* 重新审查（DB 锁外，CaseReviewRun 内部自行处理；不持锁调用） */
    inp = XzInnovReviewInput(cid);
    if (!inp) { free(cid); free(findings_json); return RcFail("组装卷宗数据失败"); }
    {
        int rc = CaseReviewRun(inp, &res, &rerr);
        free(inp);
        if (rc != 0 || !res) {
            char msg[512];
            ClipUtf8(msg, sizeof(msg), (rerr && rerr[0]) ? rerr : "卷宗复审失败");
            free(rerr);
            free(cid); free(findings_json);
            return RcFail(msg);
        }
        free(rerr);
    }
    rroot = cJSON_Parse(res);
    free(res);
    if (!rroot) { free(cid); free(findings_json); return RcFail("复审结果解析失败"); }
    after_score = JInt(rroot, "score", 0);
    after = RcEnrichFindings(rroot, &na);
    cJSON_Delete(rroot);
    if (!after) { free(cid); free(findings_json); return RcFail("内存不足"); }

    /* 读取 before findings */
    if (findings_json && findings_json[0]) {
        cJSON* broot = cJSON_Parse(findings_json);
        if (broot) {
            cJSON* ba = cJSON_GetObjectItemCaseSensitive(broot, "findings");
            if (ba && cJSON_IsArray(ba)) {
                before = cJSON_Duplicate(ba, 1);
                nb = cJSON_GetArraySize(before);
            }
            cJSON_Delete(broot);
        }
    }
    if (!before) before = cJSON_CreateArray();
    if (!before) { cJSON_Delete(after); free(cid); free(findings_json); return RcFail("内存不足"); }

    resolved = cJSON_CreateArray();
    persisting = cJSON_CreateArray();
    new_issue = cJSON_CreateArray();
    bmatched = (char*)calloc((size_t)nb + 1, 1);
    amatched = (char*)calloc((size_t)na + 1, 1);
    if (!resolved || !persisting || !new_issue || !bmatched || !amatched) {
        free(bmatched); free(amatched);
        if (resolved) cJSON_Delete(resolved);
        if (persisting) cJSON_Delete(persisting);
        if (new_issue) cJSON_Delete(new_issue);
        cJSON_Delete(before); cJSON_Delete(after);
        free(cid); free(findings_json);
        return RcFail("内存不足");
    }

    /* 多重集配对：rule_id + dimension + title 相同视为同一问题 */
    for (i = 0; i < nb; i++) {
        cJSON* bf = cJSON_GetArrayItem(before, i);
        char kb[640];
        int found = 0;
        RcFindingKey(bf, kb, (int)sizeof(kb));
        for (j = 0; j < na; j++) {
            cJSON* af;
            char ka[640];
            if (amatched[j]) continue;
            af = cJSON_GetArrayItem(after, j);
            RcFindingKey(af, ka, (int)sizeof(ka));
            if (!strcmp(kb, ka)) {
                amatched[j] = 1;
                bmatched[i] = 1;
                RcAddDupToArray(persisting, af);
                found = 1;
                break;
            }
        }
        if (!found) RcAddDupToArray(resolved, bf);
    }
    for (j = 0; j < na; j++) {
        if (!amatched[j]) RcAddDupToArray(new_issue, cJSON_GetArrayItem(after, j));
    }
    free(bmatched); free(amatched);
    bmatched = NULL; amatched = NULL;
    cJSON_Delete(before);
    cJSON_Delete(after);
    before = NULL; after = NULL;

    nres = cJSON_GetArraySize(resolved);
    nper = cJSON_GetArraySize(persisting);
    nnew = cJSON_GetArraySize(new_issue);
    delta = after_score - before_score;
    _snprintf(summary, sizeof(summary),
              "补正复审完成：综合评分 %d→%d（%+d，%s），已解决 %d 项，仍存在 %d 项，新增 %d 项。",
              before_score, after_score, delta,
              delta > 0 ? "改善" : (delta < 0 ? "下降" : "持平"), nres, nper, nnew);
    summary[sizeof(summary) - 1] = 0;

    diff = cJSON_CreateObject();
    if (diff) {
        cJSON* tmp;
        cJSON_AddNumberToObject(diff, "before_count", nb);
        cJSON_AddNumberToObject(diff, "after_count", na);
        cJSON_AddNumberToObject(diff, "score_delta", delta);
        cJSON_AddStringToObject(diff, "summary", summary);
        tmp = cJSON_Duplicate(resolved, 1);
        if (tmp) cJSON_AddItemToObject(diff, "resolved", tmp);
        tmp = cJSON_Duplicate(persisting, 1);
        if (tmp) cJSON_AddItemToObject(diff, "persisting", tmp);
        tmp = cJSON_Duplicate(new_issue, 1);
        if (tmp) cJSON_AddItemToObject(diff, "new_issue", tmp);
    }
    diff_json = diff ? cJSON_PrintUnformatted(diff) : NULL;
    if (diff) cJSON_Delete(diff);
    if (!diff_json) diff_json = _strdup("{}");
    if (!diff_json) {
        cJSON_Delete(resolved); cJSON_Delete(persisting); cJSON_Delete(new_issue);
        free(cid); free(findings_json);
        return RcFail("内存不足");
    }

    {
        char at[32], afterBuf[32], det[200];
        const char* ps[4];
        int ok;
        NowStr(at, sizeof(at));
        _snprintf(afterBuf, sizeof(afterBuf), "%d", after_score);
        ps[0] = afterBuf;
        ps[1] = diff_json;
        ps[2] = at;
        ps[3] = id;
        ok = DbRun("UPDATE review_corrections SET after_score=?, diff_json=?, status='verified', verified_at=? WHERE id=?", ps, 4);
        free(diff_json);
        if (!ok) {
            cJSON_Delete(resolved); cJSON_Delete(persisting); cJSON_Delete(new_issue);
            free(cid); free(findings_json);
            return RcFail("补正复审结果保存失败");
        }
        _snprintf(det, sizeof(det), "补正复审：评分 %d→%d", before_score, after_score);
        det[sizeof(det) - 1] = 0;
        Audit(actor, "REVIEW_CORRECTION_VERIFIED", "review_correction", id, det);
    }

    out = cJSON_CreateObject();
    if (!out) {
        cJSON_Delete(resolved); cJSON_Delete(persisting); cJSON_Delete(new_issue);
        free(cid); free(findings_json);
        return RcFail("内存不足");
    }
    cJSON_AddBoolToObject(out, "ok", 1);
    cJSON_AddStringToObject(out, "id", id);
    cJSON_AddStringToObject(out, "case_id", cid);
    cJSON_AddNumberToObject(out, "before_score", before_score);
    cJSON_AddNumberToObject(out, "after_score", after_score);
    cJSON_AddNumberToObject(out, "score_delta", delta);
    cJSON_AddItemToObject(out, "resolved", resolved);
    cJSON_AddItemToObject(out, "persisting", persisting);
    cJSON_AddItemToObject(out, "new_issue", new_issue);
    cJSON_AddNumberToObject(out, "before_count", nb);
    cJSON_AddNumberToObject(out, "after_count", na);
    cJSON_AddStringToObject(out, "summary", summary);
    free(cid);
    free(findings_json);
    return RcPrint(out);
}

/* ================================================================== */
/* 分发入口                                                            */
/* ================================================================== */

char* XzCorrectAction(const char* name, cJSON* args, const char* user) {
    if (!name || !name[0]) return NULL;
    if (!strcmp(name, "case.review.correct.plan")) return RcPlan(args, user);
    if (!strcmp(name, "case.review.correct.list")) return RcList(args);
    if (!strcmp(name, "case.review.correct.confirm")) return RcConfirm(args, user);
    if (!strcmp(name, "case.review.correct.verify")) return RcVerify(args, user);
    return NULL;
}
