#define _CRT_SECURE_NO_WARNINGS
/* care_reflect.c - Reflexion 办案深度复核实现（详见 care_reflect.h） */
#include "care_reflect.h"
#include "care_mem.h"
#include "care_guard.h"
#include "ai.h"
#include "db.h"
#include "kg.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void CrClip(char* d, int cap, const char* s) {
    int n;
    if (!d || cap <= 0) return;
    if (!s) { d[0] = 0; return; }
    n = (int)strlen(s);
    if (n > cap - 1) {
        n = cap - 1;
        while (n > 0 && ((unsigned char)s[n] & 0xC0) == 0x80) n--;
    }
    memcpy(d, s, (size_t)n);
    d[n] = 0;
}

static const char* CrStr(cJSON* o, const char* k) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}

static int CrBool(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring)
        return (!strcmp(v->valuestring, "1") || _stricmp(v->valuestring, "true") == 0 ||
                _stricmp(v->valuestring, "yes") == 0) ? 1 : 0;
    return def;
}

static char* CrPrint(cJSON* o) {
    char* s = cJSON_PrintUnformatted(o);
    return s ? s : _strdup("{\"ok\":false,\"error\":\"序列化失败\",\"message\":\"序列化失败\"}");
}

/* llm_mode: -1 不输出 llm 字段；0 false；1 true */
static char* CrErr(int status, int* http_status, const char* code, const char* msg,
                   int llm_mode, cJSON* guard_take) {
    cJSON* o = cJSON_CreateObject();
    char* s;
    if (http_status) *http_status = status;
    if (!o) { if (guard_take) cJSON_Delete(guard_take); return _strdup("{\"ok\":false,\"error\":\"内存不足\"}"); }
    cJSON_AddBoolToObject(o, "ok", 0);
    if (code && code[0]) cJSON_AddStringToObject(o, "code", code);
    cJSON_AddStringToObject(o, "error", msg ? msg : "请求失败");
    cJSON_AddStringToObject(o, "message", msg ? msg : "请求失败");
    if (llm_mode >= 0) cJSON_AddBoolToObject(o, "llm", llm_mode ? 1 : 0);
    if (guard_take) cJSON_AddItemToObject(o, "guard", guard_take);
    s = CrPrint(o);
    cJSON_Delete(o);
    return s;
}

static sqlite3* g_cr_ddl_for = NULL;

void CareReflectEnsureTables(void) {
    if (!g_db) return;
    if (g_cr_ddl_for == g_db) return;
    DbLock();
    DbRun("CREATE TABLE IF NOT EXISTS agent_reflections("
          "id TEXT PRIMARY KEY, case_id TEXT DEFAULT '', question TEXT DEFAULT '', draft TEXT DEFAULT '', "
          "iterations_json TEXT DEFAULT '[]', final TEXT DEFAULT '', llm TEXT DEFAULT '', "
          "created_at TEXT DEFAULT '', updated_at TEXT DEFAULT '')", NULL, 0);
    DbRun("CREATE INDEX IF NOT EXISTS ix_agent_reflections_case ON agent_reflections(case_id, created_at)", NULL, 0);
    g_cr_ddl_for = g_db;
    DbUnlock();
}

/* 解析 LLM 返回的 JSON：{"critique":"...","revised":"..."}，容忍前后杂文本/代码围栏 */
static int CrParseCritiqueRevised(const char* raw, char* crit, int ccap, char* rev, int rcap) {
    cJSON* root = NULL;
    int ok = 0;
    if (!raw || !raw[0] || !rev || rcap <= 0) return 0;
    if (crit && ccap > 0) crit[0] = 0;
    rev[0] = 0;
    root = cJSON_Parse(raw);
    if (!root) {
        const char* a = strchr(raw, '{');
        const char* b = strrchr(raw, '}');
        if (a && b && b > a) {
            int n = (int)(b - a + 1);
            char* tmp = (char*)malloc((size_t)n + 1);
            if (tmp) {
                memcpy(tmp, a, (size_t)n);
                tmp[n] = 0;
                root = cJSON_Parse(tmp);
                free(tmp);
            }
        }
    }
    if (root && cJSON_IsObject(root)) {
        cJSON* c = cJSON_GetObjectItemCaseSensitive(root, "critique");
        if (!c) c = cJSON_GetObjectItemCaseSensitive(root, "review");
        if (!c) c = cJSON_GetObjectItemCaseSensitive(root, "comment");
        cJSON* r = cJSON_GetObjectItemCaseSensitive(root, "revised");
        if (!r) r = cJSON_GetObjectItemCaseSensitive(root, "draft");
        if (!r) r = cJSON_GetObjectItemCaseSensitive(root, "final");
        if (r && cJSON_IsString(r) && r->valuestring && r->valuestring[0]) {
            CrClip(rev, rcap, r->valuestring);
            if (crit && ccap > 0) {
                if (c && cJSON_IsString(c) && c->valuestring) CrClip(crit, ccap, c->valuestring);
            }
            ok = rev[0] ? 1 : 0;
        }
    }
    if (root) cJSON_Delete(root);
    return ok;
}

/* 取 JSON 对象中的 findings 数组合并到 dst（用于汇总多轮护栏 finding） */
static void CrMergeGuard(cJSON* agg_findings, int* agg_act, cJSON* guard_obj) {
    cJSON* f;
    if (!guard_obj || !cJSON_IsObject(guard_obj)) return;
    f = cJSON_GetObjectItemCaseSensitive(guard_obj, "findings");
    if (f && cJSON_IsArray(f) && agg_findings) {
        cJSON* it;
        cJSON_ArrayForEach(it, f) {
            if (it) cJSON_AddItemToArray(agg_findings, cJSON_Duplicate(it, 1));
        }
    }
    {
        cJSON* a = cJSON_GetObjectItemCaseSensitive(guard_obj, "action");
        if (a && cJSON_IsString(a) && a->valuestring) {
            int code = !strcmp(a->valuestring, "block") ? 2 : (!strcmp(a->valuestring, "flag") ? 1 : 0);
            if (agg_act && code > *agg_act) *agg_act = code;
        }
    }
}

static const char* g_reflect_sys =
    "你是公安机关刑事办案的审阅复核助手（Reflexion 深度复核）。请对给定“问题”和“当前稿件”进行事实核查与逻辑复核：\n"
    "1) 只依据提供的案件上下文与办案常识指出无依据断言、事实遗漏、逻辑跳跃、程序与法律风险；\n"
    "2) 无法从上下文证实的内容必须明确标注“待核实”，严禁编造事实、人员、时间、证据或结论；\n"
    "3) 语言客观谨慎，避免“必定是”“100%确定”等绝对化表述；\n"
    "4) revised 必须保留必要的事实谨慎标注，不得删除“待核实”提示；\n"
    "5) 只输出严格 JSON 对象：{\"critique\":\"复核意见\",\"revised\":\"修订后的完整稿件\"}。";

char* CareReflectPostJson(cJSON* req, int* http_status) {
    char question[4000] = "";
    char draft[16000] = "";
    char case_in[160] = "";
    char cid[160] = "";
    int max_iters = 2;
    int save_memory = 0;
    char* resolved = NULL;
    char* ctx = NULL;
    char* memctx = NULL;
    char* kgs = NULL;
    char cur[16000] = "";
    char model[160] = "";
    cJSON* iterations = NULL;
    cJSON* agg_findings = NULL;
    int agg_act = 0;
    char* result = NULL;

    if (http_status) *http_status = 200;
    if (!req || !cJSON_IsObject(req)) return CrErr(400, http_status, "E_BAD_REQUEST", "请求体必须为 JSON 对象", -1, NULL);
    CrClip(question, (int)sizeof(question), CrStr(req, "question"));
    if (!question[0]) CrClip(question, (int)sizeof(question), CrStr(req, "text"));
    if (!question[0]) return CrErr(400, http_status, "E_BAD_REQUEST", "缺少 question", -1, NULL);
    CrClip(draft, (int)sizeof(draft), CrStr(req, "draft"));
    CrClip(case_in, (int)sizeof(case_in), CrStr(req, "case_id"));
    if (!case_in[0]) CrClip(case_in, (int)sizeof(case_in), CrStr(req, "caseId"));
    {
        cJSON* mi = cJSON_GetObjectItemCaseSensitive(req, "max_iters");
        if (mi) {
            if (cJSON_IsNumber(mi)) max_iters = (int)mi->valuedouble;
            else if (cJSON_IsString(mi) && mi->valuestring && mi->valuestring[0]) max_iters = atoi(mi->valuestring);
        }
    }
    if (max_iters <= 0) max_iters = 2;
    if (max_iters > 4) max_iters = 4;
    save_memory = CrBool(req, "save_memory", 0);

    iterations = cJSON_CreateArray();
    agg_findings = cJSON_CreateArray();
    if (!iterations || !agg_findings) {
        if (iterations) cJSON_Delete(iterations);
        if (agg_findings) cJSON_Delete(agg_findings);
        return CrErr(500, http_status, "E_INTERNAL", "内存不足", -1, NULL);
    }

    /* 输入护栏：question + draft 合并检查（block 拒绝） */
    {
        int ilen = (int)strlen(question) + (int)strlen(draft) + 4;
        char* inbuf = (char*)malloc((size_t)ilen);
        int iact = 0;
        char* igj = NULL;
        cJSON* ig = NULL;
        if (inbuf) {
            _snprintf(inbuf, (size_t)ilen, "%s\n%s", question, draft);
            inbuf[ilen - 1] = 0;
            igj = CareGuardEvaluateJson(inbuf, "input", 0, &iact);
            free(inbuf);
        }
        if (igj) ig = cJSON_Parse(igj);
        if (iact >= 2) {
            Audit("agent", "GUARD_BLOCK", "reflect_input", case_in, "input guard blocked");
            if (igj) free(igj);
            cJSON_Delete(iterations);
            cJSON_Delete(agg_findings);
            return CrErr(400, http_status, "E_GUARD_BLOCKED", "输入未通过办案安全护栏校验，已拒绝复核请求",
                         -1, ig ? ig : NULL);
        }
        if (iact == 1) {
            Audit("agent", "GUARD_FLAG", "reflect_input", case_in, "input guard flag");
            CrMergeGuard(agg_findings, &agg_act, ig);
        }
        if (ig) cJSON_Delete(ig);
        if (igj) free(igj);
    }

    /* 案件解析 + 上下文快照（均在锁内取完即释放，再调 LLM） */
    if (case_in[0]) {
        DbLock();
        {
            char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_in }, 1);
            if (r && r[0]) resolved = r;
            else {
                free(r);
                r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                             (const char*[]){ case_in }, 1);
                if (r && r[0]) resolved = r;
                else free(r);
            }
        }
        DbUnlock();
        if (!resolved || !resolved[0]) {
            free(resolved);
            cJSON_Delete(iterations);
            cJSON_Delete(agg_findings);
            return CrErr(404, http_status, "E_CASE_NOT_FOUND", "案件不存在", -1, NULL);
        }
        CrClip(cid, (int)sizeof(cid), resolved);
        free(resolved);
        resolved = NULL;
    }
    if (cid[0]) {
        char ktitle[260] = "", kno[128] = "", kstatus[64] = "", ksum[1200] = "";
        DbLock();
        {
            sqlite3_stmt* st = NULL;
            if (S.prepare_v2(g_db, "SELECT COALESCE(title,''),COALESCE(case_no,''),COALESCE(status,''),COALESCE(summary,'') "
                                   "FROM cases WHERE id=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
                if (S.step(st) == SQLITE_ROW) {
                    CrClip(ktitle, (int)sizeof(ktitle), (const char*)S.column_text(st, 0));
                    CrClip(kno, (int)sizeof(kno), (const char*)S.column_text(st, 1));
                    CrClip(kstatus, (int)sizeof(kstatus), (const char*)S.column_text(st, 2));
                    CrClip(ksum, (int)sizeof(ksum), (const char*)S.column_text(st, 3));
                }
                S.finalize(st);
            }
        }
        DbUnlock();
        memctx = CareMemContextForCase(cid, 8, 1400);
        kgs = KgSummaryForContext(cid, 1000);
        {
            int cap = 8192;
            ctx = (char*)malloc((size_t)cap);
            if (ctx) {
                _snprintf(ctx, (size_t)cap,
                          "【案件上下文】\n案件：%s（案号 %s，状态 %s）\n摘要：%s\n%s%s",
                          ktitle, kno, kstatus, ksum,
                          (memctx && memctx[0]) ? memctx : "",
                          (kgs && kgs[0]) ? kgs : "");
                ctx[cap - 1] = 0;
            }
        }
        if (memctx) free(memctx);
        if (kgs) free(kgs);
        memctx = kgs = NULL;
    }

    if (!AiHasDeepSeek()) {
        if (ctx) free(ctx);
        cJSON_Delete(iterations);
        cJSON_Delete(agg_findings);
        return CrErr(503, http_status, "E_LLM_NOT_CONFIGURED", "未配置 DeepSeek API Key，无法执行深度复核", 0, NULL);
    }
    AiModelForRole("summary", model, (int)sizeof(model));
    if (!model[0]) CrClip(model, (int)sizeof(model), "unknown");

    /* 迭代：critique + revised，每轮修订稿过输出护栏 */
    CrClip(cur, (int)sizeof(cur), draft);
    {
        int succeeded = 0;
        int it_done = 0;
        char last_err[300] = "";
        for (int it = 1; it <= max_iters; it++) {
            int pcap = 36000;
            char* prompt = (char*)malloc((size_t)pcap);
            char* raw = (char*)malloc(32768);
            char crit[4000] = "";
            char rev[16000] = "";
            int llm_ok = 0;
            char lerr[256] = "";
            if (!prompt || !raw) {
                free(prompt); free(raw);
                CrClip(last_err, (int)sizeof(last_err), "内存不足");
                break;
            }
            prompt[0] = 0;
            {
                int used = 0;
                if (ctx && ctx[0]) {
                    used += _snprintf(prompt + used, (size_t)(pcap - used), "%s\n", ctx);
                    if (used < 0) used = 0;
                }
                used += _snprintf(prompt + used, (size_t)(pcap - used), "【待复核问题】\n%s\n", question);
                if (used < 0) used = 0;
                if (cur[0]) {
                    used += _snprintf(prompt + used, (size_t)(pcap - used),
                                      "【当前稿件（第 %d 轮）】\n%s\n", it, cur);
                } else {
                    used += _snprintf(prompt + used, (size_t)(pcap - used),
                                      "【当前稿件】\n（尚无稿件，请先依据问题与案件上下文起草客观谨慎的稿件，再进行复核修订；"
                                      "无法证实的内容标注“待核实”）\n");
                }
                if (used < 0) used = 0;
                if (used >= pcap - 1) { prompt[pcap - 1] = 0; }
            }
            raw[0] = 0;
            lerr[0] = 0;
            llm_ok = AiChatSimpleRole("summary", cid, g_reflect_sys, prompt, raw, 32768, lerr, (int)sizeof(lerr));
            free(prompt);
            if (!llm_ok) {
                free(raw);
                CrClip(last_err, (int)sizeof(last_err), lerr[0] ? lerr : "LLM 调用失败");
                break;
            }
            if (!CrParseCritiqueRevised(raw, crit, (int)sizeof(crit), rev, (int)sizeof(rev))) {
                free(raw);
                CrClip(last_err, (int)sizeof(last_err), "模型返回内容不是有效的 critique/revised JSON");
                break;
            }
            free(raw);

            /* 输出护栏：block 拒绝整次复核，flag 记录 findings 并提示人工复核 */
            {
                int oact = 0;
                char* ogj = CareGuardEvaluateJson(rev, "output", 0, &oact);
                cJSON* og = ogj ? cJSON_Parse(ogj) : NULL;
                if (oact >= 2) {
                    Audit("agent", "GUARD_BLOCK", "reflect_output", cid, "output guard blocked");
                    if (ogj) free(ogj);
                    free(ctx);
                    cJSON_Delete(iterations);
                    cJSON_Delete(agg_findings);
                    return CrErr(400, http_status, "E_GUARD_OUTPUT_BLOCKED",
                                 "修订稿未通过办案安全护栏校验（已拒绝），未保存反思结果", 1, og);
                }
                if (oact == 1) {
                    Audit("agent", "GUARD_FLAG", "reflect_output", cid, "output guard flag");
                    CrMergeGuard(agg_findings, &agg_act, og);
                }
                {
                    cJSON* entry = cJSON_CreateObject();
                    if (entry) {
                        cJSON_AddNumberToObject(entry, "iter", it);
                        cJSON_AddStringToObject(entry, "critique", crit);
                        cJSON_AddStringToObject(entry, "revised", rev);
                        if (og && oact >= 1) {
                            cJSON* go = cJSON_CreateObject();
                            cJSON_AddStringToObject(go, "action", oact >= 2 ? "block" : "flag");
                            {
                                cJSON* of = cJSON_GetObjectItemCaseSensitive(og, "findings");
                                cJSON_AddItemToObject(go, "findings", of ? cJSON_Duplicate(of, 1) : cJSON_CreateArray());
                            }
                            cJSON_AddItemToObject(entry, "guard", go);
                        }
                        cJSON_AddItemToArray(iterations, entry);
                    }
                }
                if (og) cJSON_Delete(og);
                if (ogj) free(ogj);
            }
            CrClip(cur, (int)sizeof(cur), rev);
            succeeded = 1;
            it_done++;
        }
        if (!succeeded) {
            if (ctx) free(ctx);
            cJSON_Delete(iterations);
            cJSON_Delete(agg_findings);
            return CrErr(502, http_status, "E_LLM_FAILED",
                         last_err[0] ? last_err : "LLM 调用失败，未生成复核结论", 0, NULL);
        }
        (void)it_done;
    }
    if (ctx) { free(ctx); ctx = NULL; }

    /* 保存 agent_reflections（不持锁跨越 LLM，此处短锁写入） */
    {
        char id[64] = "", at[32] = "";
        char* itjson = NULL;
        char final_b[16000];
        int saved = 0;
        CrClip(final_b, (int)sizeof(final_b), cur);
        itjson = cJSON_PrintUnformatted(iterations);
        if (!itjson) itjson = _strdup("[]");
        NewId("refl", id, (int)sizeof(id));
        NowStr(at, (int)sizeof(at));
        DbLock();
        if (g_db) {
            CareReflectEnsureTables();
            saved = DbRun("INSERT INTO agent_reflections(id,case_id,question,draft,iterations_json,final,llm,created_at,updated_at) "
                          "VALUES(?,?,?,?,?,?,?,?,?)",
                          (const char*[]){ id, cid, question, draft, itjson, final_b, model, at, at }, 9) ? 1 : 0;
        }
        DbUnlock();
        if (!saved) {
            free(itjson);
            cJSON_Delete(iterations);
            cJSON_Delete(agg_findings);
            return CrErr(500, http_status, "E_INTERNAL", "保存复核记录失败", 1, NULL);
        }
        Audit("agent", "REFLECT_RUN", "reflection", id, cid);

        /* 可选写入案件长期记忆（source=reflect, ref_id=反思 id） */
        {
            char memid[64] = "";
            char mtitle[300];
            char mmeta[400];
            _snprintf(mtitle, sizeof(mtitle), "复核：%.120s", question);
            mtitle[sizeof(mtitle) - 1] = 0;
            _snprintf(mmeta, sizeof(mmeta), "{\"reflection_id\":\"%s\",\"model\":\"%.80s\"}", id, model);
            mmeta[sizeof(mmeta) - 1] = 0;
            if (cid[0] && save_memory && final_b[0]) {
                CareMemSave(cid, "summary", mtitle, final_b, "reflect", id, 0.7, "复核,反思", mmeta,
                            memid, (int)sizeof(memid));
            }
            {
                cJSON* out = cJSON_CreateObject();
                cJSON* guard = cJSON_CreateObject();
                if (out) {
                    cJSON_AddBoolToObject(out, "ok", 1);
                    cJSON_AddStringToObject(out, "id", id);
                    cJSON_AddStringToObject(out, "case_id", cid);
                    cJSON_AddStringToObject(out, "question", question);
                    cJSON_AddStringToObject(out, "draft", draft);
                    cJSON_AddItemToObject(out, "iterations", cJSON_Duplicate(iterations, 1));
                    cJSON_AddNumberToObject(out, "iterations_count", cJSON_GetArraySize(iterations));
                    cJSON_AddStringToObject(out, "final", final_b);
                    cJSON_AddBoolToObject(out, "llm", 1);
                    cJSON_AddStringToObject(out, "model", model);
                    cJSON_AddStringToObject(guard, "action", agg_act >= 2 ? "block" : (agg_act == 1 ? "flag" : "allow"));
                    cJSON_AddItemToObject(guard, "findings", cJSON_Duplicate(agg_findings, 1));
                    cJSON_AddItemToObject(out, "guard", guard);
                    if (memid[0]) cJSON_AddStringToObject(out, "memory_id", memid);
                    cJSON_AddStringToObject(out, "created_at", at);
                    result = CrPrint(out);
                    cJSON_Delete(out);
                }
            }
        }
        free(itjson);
    }
    cJSON_Delete(iterations);
    cJSON_Delete(agg_findings);
    return result ? result : CrErr(500, http_status, "E_INTERNAL", "序列化失败", 1, NULL);
}

/* ---- GET /agent/reflections --------------------------------------------- */

char* CareReflectListJson(const char* case_in, int limit, int* http_status) {
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    char cid[160] = "";
    char* out = NULL;
    if (http_status) *http_status = 200;
    if (!root || !arr) {
        if (root) cJSON_Delete(root);
        if (arr) cJSON_Delete(arr);
        return CrErr(500, http_status, "E_INTERNAL", "内存不足", -1, NULL);
    }
    if (limit <= 0) limit = 50;
    if (limit > 200) limit = 200;
    DbLock();
    if (!g_db) {
        DbUnlock();
        cJSON_Delete(root); cJSON_Delete(arr);
        return CrErr(500, http_status, "E_INTERNAL", "数据库未就绪", -1, NULL);
    }
    CareReflectEnsureTables();
    if (case_in && case_in[0]) {
        char* r = DbScalar("SELECT id FROM cases WHERE id=? LIMIT 1", (const char*[]){ case_in }, 1);
        if (!r || !r[0]) {
            free(r);
            r = DbScalar("SELECT id FROM cases WHERE case_no=? ORDER BY created_at DESC LIMIT 1",
                         (const char*[]){ case_in }, 1);
        }
        if (!r || !r[0]) {
            free(r);
            DbUnlock();
            cJSON_Delete(root); cJSON_Delete(arr);
            return CrErr(404, http_status, "E_CASE_NOT_FOUND", "案件不存在", -1, NULL);
        }
        CrClip(cid, (int)sizeof(cid), r);
        free(r);
    }
    {
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db,
                "SELECT id,COALESCE(case_id,''),COALESCE(question,''),COALESCE(draft,''),COALESCE(iterations_json,'[]'),"
                "COALESCE(final,''),COALESCE(llm,''),COALESCE(created_at,''),COALESCE(updated_at,'') "
                "FROM agent_reflections WHERE (?='' OR case_id=?) ORDER BY created_at DESC, rowid DESC LIMIT ?",
                -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cid, -1, SQLITE_TRANSIENT);
            S.bind_int64(st, 3, limit);
            while (S.step(st) == SQLITE_ROW) {
                cJSON* o = cJSON_CreateObject();
                const char* itj = (const char*)S.column_text(st, 4);
                if (!o) continue;
                cJSON_AddStringToObject(o, "id", (const char*)S.column_text(st, 0));
                cJSON_AddStringToObject(o, "case_id", (const char*)S.column_text(st, 1));
                cJSON_AddStringToObject(o, "question", (const char*)S.column_text(st, 2));
                cJSON_AddStringToObject(o, "draft", (const char*)S.column_text(st, 3));
                {
                    cJSON* ia = (itj && itj[0]) ? cJSON_Parse(itj) : NULL;
                    cJSON_AddItemToObject(o, "iterations", ia ? ia : cJSON_CreateArray());
                }
                cJSON_AddStringToObject(o, "final", (const char*)S.column_text(st, 5));
                cJSON_AddStringToObject(o, "llm", (const char*)S.column_text(st, 6));
                cJSON_AddStringToObject(o, "created_at", (const char*)S.column_text(st, 7));
                cJSON_AddStringToObject(o, "updated_at", (const char*)S.column_text(st, 8));
                cJSON_AddItemToArray(arr, o);
            }
            S.finalize(st);
        }
    }
    DbUnlock();
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "case_id", cid);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    cJSON_AddItemToObject(root, "reflections", arr);
    out = CrPrint(root);
    cJSON_Delete(root);
    return out;
}
