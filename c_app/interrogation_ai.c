#define _CRT_SECURE_NO_WARNINGS
#include "interrogation_ai.h"
#include "qc_rules.h"
#include "db.h"
#include "ai.h"
#include "cJSON.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 真实审讯智能分析：只调用 DeepSeek 分析真实转写，不生成任何写死的假结果。
 * 报告落库 interrogation_reports，接口返回 malloc 的 JSON，调用方负责 free。 */

#define IA_MAX_UTTERANCES  200      /* 最多读取的转写条数 */
#define IA_TRANSCRIPT_CAP  45000    /* 转写缓冲区上限（字节） */
#define IA_MAX_CODEPOINTS  12000    /* 转写最多约 12000 个字符 */
#define IA_RESP_CAP        65536    /* 模型响应缓冲区上限 */
#define IA_FOCUS_CAP       4000     /* 关注点文本上限 */
#define IA_AUDIT_CAP       240      /* 审计摘要上限 */

/* 系统提示词：严格 JSON、禁止编造、禁止主观定罪结论 */
static const char* IA_SYSTEM =
    "你是刑侦审讯辅助分析引擎。只能依据用户提供的审讯/会议转写进行分析，"
    "严禁编造转写中不存在的事实、人物、时间、地点或证据；没有依据的内容必须留空。"
    "不得输出“说谎”“有罪”“无罪”等主观定性结论，只能客观描述陈述差异、可核实线索与待查事项，"
    "分析结果仅供办案人员参考，最终结论必须人工判断。"
    "必须只输出一个合法的 JSON 对象，不要输出 markdown 代码块、前后解释或任何 JSON 之外的文字。"
    "JSON 结构固定为："
    "{"
    "\"overview\":\"对转写内容的客观概述\","
    "\"contradictions\":[{\"speakerA\":\"发言人标识\",\"speakerB\":\"发言人标识\",\"point\":\"矛盾点或陈述差异\",\"why\":\"对应的转写依据及差异说明\"}],"
    "\"questions\":[{\"target\":\"追问对象\",\"purpose\":\"追问目的\",\"question\":\"具体问题\"}],"
    "\"timeline\":[{\"event\":\"事件\",\"source\":\"对应的转写发言人/原句依据\"}],"
    "\"evidence_gaps\":[\"证据缺口或待核实事项\"]"
    "}。"
    "若某一类在转写中没有依据，对应数组返回 []，并在 overview 中如实说明；"
    "所有顶层键名固定使用小写下划线风格，不得增删键名。";

/* 按 UTF-8 字符边界安全截断并复制 */
static void IaCopyTrunc(const char* src, char* out, int cap) {
    if (!out || cap <= 0) return;
    out[0] = 0;
    if (!src) return;
    size_t n = strlen(src);
    if (n > (size_t)(cap - 1)) {
        n = (size_t)(cap - 1);
        while (n > 0 && (((unsigned char)src[n]) & 0xC0) == 0x80) n--;
    }
    memcpy(out, src, n);
    out[n] = 0;
}

/* 统计一段 UTF-8 字节中的字符个数（跳过续字节） */
static int IaUtf8Count(const char* s, size_t n) {
    int c = 0;
    for (size_t i = 0; i < n; i++) {
        if ((((unsigned char)s[i]) & 0xC0) != 0x80) c++;
    }
    return c;
}

/* 幂等建表：审讯分析报告 + meeting_id 索引 */
static int IaEnsureSchema(void) {
    if (!g_db) return 0;
    const char* sql =
        "CREATE TABLE IF NOT EXISTS interrogation_reports("
        "id TEXT PRIMARY KEY, meeting_id TEXT, case_id TEXT, focus TEXT,"
        " overview TEXT, contradictions TEXT, questions TEXT, timeline TEXT,"
        " evidence_gaps TEXT, model TEXT, created_at TEXT);"
        "CREATE INDEX IF NOT EXISTS ix_interrogation_meeting ON interrogation_reports(meeting_id);";
    DbLock();
    int ok = (S.exec(g_db, sql, NULL, NULL, NULL) == SQLITE_OK);
    DbUnlock();
    return ok;
}

/* 序列化并释放 cJSON 对象；失败时返回真实错误 JSON */
static char* IaPrintRoot(cJSON* root) {
    char* out = root ? cJSON_PrintUnformatted(root) : NULL;
    if (root) cJSON_Delete(root);
    if (!out) out = _strdup("{\"ok\":false,\"message\":\"JSON 序列化失败\"}");
    return out;
}

/* 失败响应：同时写入 err 文本，返回 ok=false JSON */
static char* IaFail(const char* msg, char* err, int ecap) {
    const char* m = (msg && msg[0]) ? msg : "未知错误";
    if (err && ecap > 0) _snprintf(err, ecap, "%s", m);
    cJSON* root = cJSON_CreateObject();
    if (!root) return _strdup("{\"ok\":false,\"message\":\"内存不足\"}");
    cJSON_AddBoolToObject(root, "ok", 0);
    cJSON_AddStringToObject(root, "message", m);
    return IaPrintRoot(root);
}

/* 往 report 对象里放字符串字段：库中存的是 JSON 文本，优先还原为字符串 */
static void IaAddStringField(cJSON* rep, const char* key, const char* raw) {
    if (raw && raw[0]) {
        cJSON* v = cJSON_Parse(raw);
        if (v && cJSON_IsString(v)) {
            cJSON_AddItemToObject(rep, key, v);
            return;
        }
        if (v) cJSON_Delete(v);
        cJSON_AddStringToObject(rep, key, raw);
        return;
    }
    cJSON_AddStringToObject(rep, key, "");
}

/* 往 report 对象里放数组字段：库中存的是 JSON 文本，非法时退化为空数组 */
static void IaAddArrayField(cJSON* rep, const char* key, const char* raw) {
    if (raw && raw[0]) {
        cJSON* v = cJSON_Parse(raw);
        if (v && cJSON_IsArray(v)) {
            cJSON_AddItemToObject(rep, key, v);
            return;
        }
        if (v) cJSON_Delete(v);
    }
    cJSON_AddItemToObject(rep, key, cJSON_CreateArray());
}

/* 读取会议转写，拼成“发言人N：内容”，限制条数/字符数/缓冲区上限。
 * 返回 malloc 缓冲区（可能为空串），*out_cp 为有效正文字符数，*out_err=1 表示数据库错误。 */
static char* IaBuildTranscript(const char* meeting_id, int* out_cp, int* out_err) {
    *out_cp = 0;
    *out_err = 0;
    char* buf = (char*)malloc(IA_TRANSCRIPT_CAP);
    if (!buf) { *out_err = 1; return NULL; }
    buf[0] = 0;

    sqlite3_stmt* st = NULL;
    const char* sql =
        "SELECT speaker,text FROM utterances WHERE meeting_id=?"
        " ORDER BY ms ASC, rowid ASC LIMIT 200";
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
        DbUnlock();
        free(buf);
        *out_err = 1;
        return NULL;
    }
    S.bind_text(st, 1, meeting_id, -1, SQLITE_TRANSIENT);

    size_t used = 0;
    int content_cp = 0;
    while (S.step(st) == SQLITE_ROW && content_cp < IA_MAX_CODEPOINTS) {
        int spk = S.column_int(st, 0);
        const char* txt = (const char*)S.column_text(st, 1);
        if (!txt) txt = "";
        size_t full = strlen(txt);

        char prefix[48];
        int pl = _snprintf(prefix, sizeof(prefix), "发言人%d：", spk);
        if (pl < 0) pl = 0;
        if (used + (size_t)pl + 2 >= (size_t)IA_TRANSCRIPT_CAP) break;

        int budget = IA_MAX_CODEPOINTS - content_cp - IaUtf8Count(prefix, (size_t)pl);
        if (budget <= 0) break;

        /* 预留换行和结尾 0 */
        size_t space = (size_t)IA_TRANSCRIPT_CAP - used - (size_t)pl - 2;
        size_t n = full;
        if (n > space) n = space;

        /* 按完整 UTF-8 字符截断 */
        size_t i = 0;
        int cp = 0;
        while (i < n && cp < budget) {
            unsigned char ch = (unsigned char)txt[i];
            size_t step = 1;
            if ((ch & 0x80) == 0x00) step = 1;
            else if ((ch & 0xE0) == 0xC0) step = 2;
            else if ((ch & 0xF0) == 0xE0) step = 3;
            else if ((ch & 0xF8) == 0xF0) step = 4;
            if (i + step > n) break;
            i += step;
            cp++;
        }
        if (i == 0 && full > 0) break;

        memcpy(buf + used, prefix, (size_t)pl);
        used += (size_t)pl;
        memcpy(buf + used, txt, i);
        used += i;
        buf[used++] = '\n';
        buf[used] = 0;
        content_cp += cp;

        if (i < full) break; /* 已按字符/空间预算截断 */
    }
    S.finalize(st);
    DbUnlock();

    *out_cp = content_cp;
    return buf;
}

/* 真实审讯智能分析：调用 DeepSeek 对真实转写做矛盾点/追问/时间线/证据缺口分析 */
char* InterrogationAnalyze(const char* meeting_id, const char* focus, char* err, int ecap) {
    if (err && ecap > 0) err[0] = 0;
    if (!g_db) return IaFail("数据库未打开", err, ecap);
    if (!meeting_id || !meeting_id[0]) return IaFail("缺少会议/审讯 ID", err, ecap);
    if (!IaEnsureSchema()) return IaFail("创建审讯报告表失败", err, ecap);

    /* 会议所属案件（不存在时留空，随后按无转写处理） */
    const char* mps[1] = { meeting_id };
    char* case_id = DbScalar("SELECT COALESCE(case_id,'') FROM meetings WHERE id=?", mps, 1);

    /* 先确认是否有转写记录 */
    int total = DbInt("SELECT COUNT(*) FROM utterances WHERE meeting_id=?", mps, 1);

    int content_cp = 0;
    int terr = 0;
    char* transcript = NULL;
    if (total <= 0) {
        free(case_id);
        return IaFail("该会议/审讯暂无转写内容", err, ecap);
    }
    transcript = IaBuildTranscript(meeting_id, &content_cp, &terr);
    if (!transcript) {
        free(case_id);
        return IaFail("读取会议转写失败", err, ecap);
    }
    if (content_cp <= 0) {
        free(transcript);
        free(case_id);
        return IaFail("该会议/审讯暂无转写内容", err, ecap);
    }

    /* 重新载入 AI 配置后检查 DeepSeek 是否可用 */
    AiInit();
    if (!AiHasDeepSeek()) {
        free(transcript);
        free(case_id);
        return IaFail("未配置 DeepSeek，无法进行审讯智能分析", err, ecap);
    }

    /* 组装用户提示词：焦点 + 真实转写 */
    char focus_buf[IA_FOCUS_CAP];
    IaCopyTrunc(focus ? focus : "", focus_buf, sizeof(focus_buf));
    size_t need = strlen(focus_buf) + strlen(transcript) + 256;
    char* user = (char*)malloc(need);
    if (!user) {
        free(transcript);
        free(case_id);
        return IaFail("内存不足", err, ecap);
    }
    _snprintf(user, need,
        "分析重点：%s\n\n【审讯/会议转写（最多 200 条）】\n%s",
        focus_buf[0] ? focus_buf : "全面分析矛盾点、追问提纲、时间线与证据缺口",
        transcript);

    char* resp = (char*)malloc(IA_RESP_CAP);
    if (!resp) {
        free(user);
        free(transcript);
        free(case_id);
        return IaFail("内存不足", err, ecap);
    }
    resp[0] = 0;

    char aierr[512] = {0};
    int aok = AiChatSimpleRole("extract", case_id ? case_id : "", IA_SYSTEM, user, resp, IA_RESP_CAP, aierr, sizeof(aierr));
    if (!aok) {
        const char* m = aierr[0] ? aierr : "DeepSeek 调用失败";
        free(resp);
        free(user);
        free(transcript);
        free(case_id);
        return IaFail(m, err, ecap);
    }
    if (!resp[0]) {
        free(resp);
        free(user);
        free(transcript);
        free(case_id);
        return IaFail("模型未返回内容", err, ecap);
    }

    /* 仅取第一个 { 到最后一个 } 之间的 JSON，容忍模型附带的额外文字 */
    cJSON* model = NULL;
    const char* first = strchr(resp, '{');
    const char* last = strrchr(resp, '}');
    if (first && last && last > first) {
        size_t jlen = (size_t)(last - first) + 1;
        char* jtxt = (char*)malloc(jlen + 1);
        if (jtxt) {
            memcpy(jtxt, first, jlen);
            jtxt[jlen] = 0;
            model = cJSON_Parse(jtxt);
            free(jtxt);
        }
    }
    if (model && !cJSON_IsObject(model)) {
        cJSON_Delete(model);
        model = NULL;
    }

    char* overviewJ = NULL;
    char* contraJ = NULL;
    char* questJ = NULL;
    char* timeJ = NULL;
    char* gapsJ = NULL;
    char* overview_plain = NULL;
    const char* message = NULL;

    if (model) {
        cJSON* ov = cJSON_GetObjectItem(model, "overview");
        cJSON* co = cJSON_GetObjectItem(model, "contradictions");
        cJSON* qu = cJSON_GetObjectItem(model, "questions");
        cJSON* ti = cJSON_GetObjectItem(model, "timeline");
        cJSON* eg = cJSON_GetObjectItem(model, "evidence_gaps");
        overviewJ = ov ? cJSON_PrintUnformatted(ov) : NULL;
        contraJ = co ? cJSON_PrintUnformatted(co) : NULL;
        questJ = qu ? cJSON_PrintUnformatted(qu) : NULL;
        timeJ = ti ? cJSON_PrintUnformatted(ti) : NULL;
        gapsJ = eg ? cJSON_PrintUnformatted(eg) : NULL;
        if (ov && cJSON_IsString(ov) && ov->valuestring) {
            overview_plain = _strdup(ov->valuestring);
        } else {
            overview_plain = _strdup(overviewJ ? overviewJ : "");
        }
        message = "分析完成";
    } else {
        /* 模型返回非结构化文本：不伪造字段，原文保存到 overview */
        overviewJ = _strdup(resp);
        overview_plain = _strdup(resp);
        message = "模型返回非结构化文本，已原文保存";
    }

    /* 落库：统一使用参数绑定，避免 SQL 注入与转义问题 */
    char report_id[64];
    NewId("irep", report_id, sizeof(report_id));
    char created[32];
    NowStr(created, sizeof(created));

    char model_name[64] = {0};
    if (!AiGetSetting("ds_model", model_name, sizeof(model_name)) || !model_name[0]) {
        _snprintf(model_name, sizeof(model_name), "deepseek-flash");
    }

    const char* ps[11] = {
        report_id,
        meeting_id,
        case_id ? case_id : "",
        focus ? focus : "",
        overviewJ ? overviewJ : "",
        contraJ ? contraJ : "[]",
        questJ ? questJ : "[]",
        timeJ ? timeJ : "[]",
        gapsJ ? gapsJ : "[]",
        model_name,
        created
    };
    int saved = DbRun(
        "INSERT INTO interrogation_reports(id,meeting_id,case_id,focus,overview,"
        "contradictions,questions,timeline,evidence_gaps,model,created_at)"
        " VALUES(?,?,?,?,?,?,?,?,?,?,?)", ps, 11);

    if (!saved) {
        if (model) cJSON_Delete(model);
        free(overviewJ); free(contraJ); free(questJ); free(timeJ); free(gapsJ);
        free(overview_plain); free(resp); free(user); free(transcript); free(case_id);
        return IaFail("保存审讯分析报告失败", err, ecap);
    }

    /* 审计：记录转写哈希与 overview 摘要，便于回溯本次分析依据 */
    char thash[65] = {0};
    Sha256Hex(transcript, thash);
    char summary[IA_AUDIT_CAP];
    IaCopyTrunc(overview_plain ? overview_plain : "", summary, sizeof(summary));
    char detail[512];
    _snprintf(detail, sizeof(detail), "transcript_sha256=%s; overview=%s", thash, summary);
    Audit("admin", "INTERROGATION_ANALYZED", "meeting", meeting_id, detail);

    /* 智能分析成功后顺带重跑确定性质控规则（幂等，失败不影响分析结果） */
    int qc_n = 0, has_qc = 0;
    {
        char* qcjs = NULL;
        int qcr = QcRunMeeting(meeting_id, &qcjs);
        if (qcr >= 0) { qc_n = qcr; has_qc = 1; }
        if (qcjs) free(qcjs);
    }

    /* 组装返回：report 含规定字段 + report_id + meeting_id */
    cJSON* root = cJSON_CreateObject();
    if (!root) {
        if (model) cJSON_Delete(model);
        free(overviewJ); free(contraJ); free(questJ); free(timeJ); free(gapsJ);
        free(overview_plain); free(resp); free(user); free(transcript); free(case_id);
        return IaFail("内存不足", err, ecap);
    }
    cJSON* rep = cJSON_CreateObject();
    if (rep) {
        cJSON_AddStringToObject(rep, "report_id", report_id);
        cJSON_AddStringToObject(rep, "meeting_id", meeting_id);
        cJSON_AddStringToObject(rep, "case_id", case_id ? case_id : "");
        cJSON_AddStringToObject(rep, "focus", focus ? focus : "");
        IaAddStringField(rep, "overview", overviewJ ? overviewJ : "");
        IaAddArrayField(rep, "contradictions", contraJ ? contraJ : "[]");
        IaAddArrayField(rep, "questions", questJ ? questJ : "[]");
        IaAddArrayField(rep, "timeline", timeJ ? timeJ : "[]");
        IaAddArrayField(rep, "evidence_gaps", gapsJ ? gapsJ : "[]");
        cJSON_AddStringToObject(rep, "model", model_name);
        cJSON_AddStringToObject(rep, "created_at", created);
        if (has_qc) cJSON_AddNumberToObject(rep, "qc_alerts", qc_n);
        cJSON_AddItemToObject(root, "report", rep);
    }
    cJSON_AddBoolToObject(root, "ok", 1);
    cJSON_AddStringToObject(root, "message", message ? message : "分析完成");

    char* result = IaPrintRoot(root);

    if (model) cJSON_Delete(model);
    free(overviewJ); free(contraJ); free(questJ); free(timeJ); free(gapsJ);
    free(overview_plain); free(resp); free(user); free(transcript); free(case_id);
    return result;
}

/* 读取某会议最近一份审讯分析报告；没有则返回 NULL */
char* InterrogationReportJson(const char* meeting_id) {
    if (!g_db || !meeting_id || !meeting_id[0]) return NULL;
    if (!IaEnsureSchema()) return NULL;

    sqlite3_stmt* st = NULL;
    const char* sql =
        "SELECT id, meeting_id, COALESCE(case_id,''), COALESCE(focus,''),"
        " COALESCE(overview,''), COALESCE(contradictions,'[]'),"
        " COALESCE(questions,'[]'), COALESCE(timeline,'[]'),"
        " COALESCE(evidence_gaps,'[]'), COALESCE(model,''), COALESCE(created_at,'')"
        " FROM interrogation_reports WHERE meeting_id=?"
        " ORDER BY created_at DESC, rowid DESC LIMIT 1";
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) { DbUnlock(); return NULL; }
    S.bind_text(st, 1, meeting_id, -1, SQLITE_TRANSIENT);

    char* out = NULL;
    if (S.step(st) == SQLITE_ROW) {
        const char* id = (const char*)S.column_text(st, 0);
        const char* mid = (const char*)S.column_text(st, 1);
        const char* case_id = (const char*)S.column_text(st, 2);
        const char* focus = (const char*)S.column_text(st, 3);
        const char* overview = (const char*)S.column_text(st, 4);
        const char* contra = (const char*)S.column_text(st, 5);
        const char* quest = (const char*)S.column_text(st, 6);
        const char* timeline = (const char*)S.column_text(st, 7);
        const char* gaps = (const char*)S.column_text(st, 8);
        const char* model = (const char*)S.column_text(st, 9);
        const char* created = (const char*)S.column_text(st, 10);

        cJSON* root = cJSON_CreateObject();
        if (root) {
            cJSON* rep = cJSON_CreateObject();
            if (rep) {
                cJSON_AddStringToObject(rep, "report_id", id ? id : "");
                cJSON_AddStringToObject(rep, "meeting_id", mid ? mid : "");
                cJSON_AddStringToObject(rep, "case_id", case_id ? case_id : "");
                cJSON_AddStringToObject(rep, "focus", focus ? focus : "");
                IaAddStringField(rep, "overview", overview ? overview : "");
                IaAddArrayField(rep, "contradictions", contra ? contra : "[]");
                IaAddArrayField(rep, "questions", quest ? quest : "[]");
                IaAddArrayField(rep, "timeline", timeline ? timeline : "[]");
                IaAddArrayField(rep, "evidence_gaps", gaps ? gaps : "[]");
                cJSON_AddStringToObject(rep, "model", model ? model : "");
                cJSON_AddStringToObject(rep, "created_at", created ? created : "");
                cJSON_AddItemToObject(root, "report", rep);
            }
            cJSON_AddBoolToObject(root, "ok", 1);
            out = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
        }
    }
    S.finalize(st);
    DbUnlock();
    return out;
}
