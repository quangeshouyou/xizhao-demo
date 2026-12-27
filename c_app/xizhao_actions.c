/* 鸿蒙端：从 main.c 抽出的助手/命令工具层（XzDataAction / XzToolsExec / XzHandleCommand 等），
 * 与 Windows 版共享同一套业务实现；GUI 部分不在此文件。 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <time.h>
#include "db.h"
#include "agents.h"
#include "ai.h"
#include "vision_ai.h"
#include "device_ops.h"
#include "interrogation_ai.h"
#include "qc_rules.h"
#include "recon3d.h"
#include "legal_rules.h"
#include "asr_rt.h"
#include "duplex_call.h"
#include "sync_server.h"
#include "agent_api.h"
#include "ingest_api.h"
#include "voice_identity_api.h"
#include "realtime_tts.h"
#include "captures.h"
#include "harness.h"
#include "cJSON.h"
#include <winhttp.h>
#include <winsock2.h>


extern int WebNavUtf8(const char* url);
extern int WebEvalJs(const char* js);
extern int WebCdp(const char* method, const char* paramsJson);

static int LoginTry(const char* account, const char* password) {
    static struct { char k[64]; int fails; } tab[16];
    static volatile LONG lock = 0;
    const char* key = (account && account[0]) ? account : "local";
    int slot = -1;
    while (InterlockedCompareExchange(&lock, 1, 0) != 0) Sleep(1);
    for (int i = 0; i < 16; i++) {
        if (tab[i].k[0] && strcmp(tab[i].k, key) == 0) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < 16; i++) {
            if (!tab[i].k[0]) { slot = i; break; }
        }
        if (slot < 0) slot = 0;
    }
    int fails = tab[slot].fails;
    if (fails >= 5) {
        int exp = fails - 5;
        if (exp > 3) exp = 3;
        InterlockedExchange(&lock, 0);
        Sleep((DWORD)(1000 << exp));
        while (InterlockedCompareExchange(&lock, 1, 0) != 0) Sleep(1);
    }
    int ok = VerifyLogin(account ? account : "", password ? password : "");
    if (ok) {
        tab[slot].fails = 0;
        tab[slot].k[0] = 0;
    } else {
        if (!tab[slot].k[0]) _snprintf(tab[slot].k, sizeof(tab[slot].k), "%s", key);
        tab[slot].fails = fails + 1;
    }
    InterlockedExchange(&lock, 0);
    return ok;
}

static char g_user[64] = "admin";
static char g_role[16] = "admin";
static char g_display[64] = "系统管理员";
static wchar_t g_actor[64] = L"admin";
static volatile LONG g_logged_in = 0;
/* ================= 智能虚拟人像 + 对话助手 ================= */

static void* g_chatInput = NULL; static void* g_chatSend = NULL; static void* g_chatMic = NULL;
static wchar_t g_msgs[64][2048];
static int g_msgRole[64];
static int g_msgCount = 0;
static int g_chatScroll = 0;
static wchar_t g_pending[2048];
static DWORD g_pendingAt = 0;
static DWORD g_speakUntil = 0;
static int g_mood = 0;      /* 0 idle 1 listening 2 thinking 3 speaking 4 happy 5 serious */
static int g_blink = 0;
static int g_eyeDx = 0, g_eyeDy = 0;

static DWORD g_lastPaint = 0;

static void AddMsg(int role, const wchar_t* text) {
    if (!text) text = L"";
    if (g_msgCount >= 64) {
        for (int i = 1; i < 64; i++) { wcscpy(g_msgs[i-1], g_msgs[i]); g_msgRole[i-1] = g_msgRole[i]; }
        g_msgCount = 63;
    }
    wcsncpy(g_msgs[g_msgCount], text, 2047); g_msgs[g_msgCount][2047] = 0;
    g_msgRole[g_msgCount] = role; g_msgCount++;
    g_chatScroll = 1;
}
static void ReplyApp(char* out, int cap, const char* fmt, ...) {
    size_t n = strlen(out);
    if (n + 1 >= (size_t)cap) return;
    va_list ap; va_start(ap, fmt); _vsnprintf(out + n, cap - (int)n, fmt, ap); va_end(ap);
}
static char* LatestCase(void) {
    return DbScalar("SELECT id FROM cases ORDER BY created_at DESC LIMIT 1", NULL, 0);
}
static void AgentByKeyword(const char* text, const char* input, const char* case_id, char* out, int cap) {
    const char* code = NULL;
    if (strstr(text, "接处警") || strstr(text, "警情")) code = "intake";
    else if (strstr(text, "受立案") || strstr(text, "立案")) code = "filing";
    else if (strstr(text, "情报")) code = "intelligence";
    else if (strstr(text, "画像")) code = "portrait";
    else if (strstr(text, "勘查")) code = "scene";
    else if (strstr(text, "重建")) code = "reconstruction";
    else if (strstr(text, "视频")) code = "video";
    else if (strstr(text, "电子数据")) code = "cyber";
    else if (strstr(text, "审讯") || strstr(text, "口供")) code = "interrogation";
    else if (strstr(text, "证据")) code = "evidence";
    else if (strstr(text, "资金") || strstr(text, "流水")) code = "finance";
    else if (strstr(text, "财物")) code = "property";
    else if (strstr(text, "期限")) code = "deadline";
    else if (strstr(text, "文书")) code = "document";
    else if (strstr(text, "组卷")) code = "dossier";
    else if (strstr(text, "监督") || strstr(text, "评查")) code = "supervision";
    else if (strstr(text, "指挥")) code = "command";
    else if (strstr(text, "培训") || strstr(text, "复盘")) code = "training";
    if (!code) { _snprintf(out, cap, "我可以运行这些 Agent：接处警、受立案、情报、画像、勘查、重建、视频、电子数据、审讯、证据、资金、财物、期限、文书、组卷、监督、指挥、培训。"); return; }
    char id[64], at[32]; NewId("task", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[7] = { id, code, case_id ? case_id : "", input ? input : "", "QUEUED", "P1", at };
    if (!DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
        _snprintf(out, cap, "创建 Agent 任务失败（数据库写入错误）。");
        return;
    }
    char res[4096] = {0};
    int ok = RunAgent(code, input ? input : "", case_id ? case_id : "", id, res, sizeof(res));
    {
        const char* ups[2] = { ok ? res : (res[0] ? res : "执行失败，请检查参数。"), id };
        if (!DbRun(ok ? "UPDATE agent_tasks SET status='SUCCEEDED', output=? WHERE id=?"
                      : "UPDATE agent_tasks SET status='FAILED', output=? WHERE id=?", ups, 2)) {
            _snprintf(out, cap, "%s Agent %s，但任务状态写入数据库失败：\n%s",
                AgentDisplayName(code), ok ? "已完成分析" : "执行失败", ok ? res : ups[0]);
            return;
        }
    }
    _snprintf(out, cap, "%s Agent %s：\n%s", AgentDisplayName(code), ok ? "已完成分析" : "执行失败",
        ok ? res : (res[0] ? res : "未知 Agent 或参数缺失。"));
    Audit(g_user, "ASSISTANT_AGENT", "agent_task", id, code);
}
static void DCaseEvent(const char* case_id, const char* kind, const char* detail);

/* 统一创建案件逻辑：文字、语音、工具调用共用 */
static int CreateCaseCore(const char* title, const char* typeHint, char* out, int cap) {
    if (!title || !title[0]) {
        _snprintf(out, cap, "请告诉我案件标题，例如：新建案件 某小区入室盗窃案。");
        return 0;
    }
    char type[32] = "OTHER";
    if (typeHint && typeHint[0]) {
        _snprintf(type, sizeof(type), "%s", typeHint);
    } else if (strstr(title, "盗") || strstr(title, "偷")) _snprintf(type, 32, "THEFT");
    else if (strstr(title, "诈") || strstr(title, "骗")) _snprintf(type, 32, "FRAUD");
    else if (strstr(title, "抢")) _snprintf(type, 32, "ROBBERY");
    else if (strstr(title, "伤") || strstr(title, "打")) _snprintf(type, 32, "ASSAULT");
    else if (strstr(title, "死亡") || strstr(title, "尸")) _snprintf(type, 32, "HOMICIDE");
    char id[64], no[64], at[32];
    NewId("case", id, sizeof(id)); NowStr(at, sizeof(at));
    time_t t = time(NULL); struct tm tmv; localtime_s(&tmv, &t);
    int count = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
    _snprintf(no, sizeof(no), "A%04d-%05d", tmv.tm_year + 1900, count + 1);
    const char* sev = (strstr(title, "死亡") || strstr(title, "枪") || strstr(title, "爆炸")) ? "CRITICAL"
        : (strstr(title, "伤") || strstr(title, "抢") || strstr(title, "万")) ? "HIGH" : "NORMAL";
    const char* ps[10] = { id, no, type, title, "ACCEPTED", sev, "org_team1", g_user ? g_user : "admin", "由智能助手登记", at };
    if (DbRun("INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,created_at) VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10)) {
        Audit(g_user ? g_user : "admin", "CASE_CREATED_BY_ASSISTANT", "case", id, no);
        DCaseEvent(id, "受理", "登记案件并按受案处理");
        _snprintf(out, cap, "已为你登记案件：\n案号：%s\n标题：%s\n类型：%s · 等级：%s\n\n下一步可以说：运行受立案 Agent、查看证据缺口、起草立案决定书。", no, title, type, sev);
        return 1;
    }
    _snprintf(out, cap, "案件登记失败，请检查数据库。");
    return 0;
}

static void AssistantReply(const char* text, char* out, int cap) {
    out[0] = 0;
    if (!text || !text[0]) { _snprintf(out, cap, "我在。可以直接告诉我要做什么，例如：新建案件、查看超期期限、运行证据 Agent。"); return; }
    char* latest = LatestCase();
    if (strstr(text, "你好") || strstr(text, "您好") || _stricmp(text, "hi") == 0 || strstr(text, "你是谁")) {
        _snprintf(out, cap, "我是犀照，你的刑侦办案智能助手。我连接本机案件库，可以对话式完成案件登记、证据与期限检查、运行 18 个 Agent、生成纪要。\n\n我不会输出有罪/说谎结论；签发、审批、冻结、移送、删除必须由你确认。");
    } else if (strstr(text, "帮助") || strstr(text, "能做什么") || strstr(text, "功能")) {
        _snprintf(out, cap, "你可以直接对我说：\n· 新建案件 某小区入室盗窃案\n· 查看案件 / 统计\n· 查看超期期限 / 期限\n· 证据 / 文书 / 人员 / 财物\n· 运行受立案 Agent / 运行审讯分析\n· 帮我分析最新案件\n\n所有操作落在本机 SQLite，并写入 SHA-256 审计链。");
    } else if (strstr(text, "新建案件") || strstr(text, "建案") || strstr(text, "登记案件")) {
        const char* p = strstr(text, "新建案件"); if (!p) p = strstr(text, "建案"); if (!p) p = strstr(text, "登记案件");
        char title[256] = {0};
        if (p) {
            p += strlen(strstr(text, "新建案件") ? "新建案件" : (strstr(text, "建案") ? "建案" : "登记案件"));
            while (*p == ':' || *p == ' ' || *p == '	' || ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x9A)) p += ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x9A) ? 3 : 1;
            _snprintf(title, sizeof(title), "%s", p);
            char* e = title + strlen(title); for (;;) { if (e > title && (e[-1] == (char)32 || e[-1] == (char)10)) { *--e = 0; continue; } if (e - title >= 3 && (unsigned char)e[-3] == 0xE3 && (unsigned char)e[-2] == 0x80 && (unsigned char)e[-1] == 0x82) { e -= 3; *e = 0; continue; } break; }
        }
        CreateCaseCore(title, NULL, out, cap);
    } else if (strstr(text, "超期") || strstr(text, "期限") || strstr(text, "预警")) {
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        ReplyApp(out, cap, "期限状态：未结 %d 项，其中已超期 %d 项。\n", open, overdue);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT node_type,case_id,due_at FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime') ORDER BY due_at LIMIT 5", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "· %s · 案件 %s · 到期 %s\n", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        }
        S.finalize(st);
        DbUnlock();
        if (overdue == 0) ReplyApp(out, cap, "目前没有超期节点。建议继续保持 T-72/24/12/4h 预警。");
    } else if (strstr(text, "案件") && (strstr(text, "多少") || strstr(text, "统计") || strstr(text, "列表") || strstr(text, "查看"))) {
        int total = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int filed = DbInt("SELECT COUNT(*) FROM cases WHERE status NOT IN ('ACCEPTED','NOT_FILED')", NULL, 0);
        ReplyApp(out, cap, "案件总数 %d，已进入办案流程 %d。最近案件：\n", total, filed);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT case_no,title,status FROM cases ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "· %s · %s · %s\n", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        S.finalize(st);
        DbUnlock();
        if (total == 0) ReplyApp(out, cap, "还没有案件。你可以说：新建案件 某小区入室盗窃案。");
    } else if (strstr(text, "证据")) {
        int total = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        int nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE hash IS NULL OR hash=''", NULL, 0);
        int rejected = DbInt("SELECT COUNT(*) FROM evidence WHERE status='REJECTED'", NULL, 0);
        ReplyApp(out, cap, "证据登记 %d 项，缺少哈希 %d 项，被驳回 %d 项。\n", total, nohash, rejected);
        ReplyApp(out, cap, "建议：先补齐哈希与保管链，再运行证据 Agent 生成缺口清单。");
        if (strstr(text, "运行")) AgentByKeyword(text, text, latest, out, cap);
    } else if (strstr(text, "文书")) {
        int total = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
        int approved = DbInt("SELECT COUNT(*) FROM documents WHERE status IN ('APPROVED','SEALED','SERVED','ARCHIVED')", NULL, 0);
        int returned = DbInt("SELECT COUNT(*) FROM documents WHERE status='RETURNED'", NULL, 0);
        _snprintf(out, cap, "文书共 %d 份：已批准及以后 %d 份，被退回 %d 份。\n你可以说：运行文书 Agent，或为最新案件起草立案决定书。", total, approved, returned);
    } else if (strstr(text, "人员")) {
        int total = DbInt("SELECT COUNT(*) FROM persons", NULL, 0);
        ReplyApp(out, cap, "人员库共 %d 人。\n", total);
        sqlite3_stmt* st = NULL; DbLock(); S.prepare_v2(g_db, "SELECT name,tags FROM persons ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "· %s %s\n", S.column_text(st, 0), S.column_text(st, 1));
        S.finalize(st); DbUnlock();
        ReplyApp(out, cap, "证件号以 DPAPI 加密存储，界面不展示明文。");
    } else if (strstr(text, "财物")) {
        int total = DbInt("SELECT COUNT(*) FROM properties", NULL, 0);
        char* sum = DbScalar("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties", NULL, 0);
        _snprintf(out, cap, "涉案财物 %d 项，登记价值合计 %s 元。\n一物一码，扣押/保管/估价/返还/移送/处置全程留痕。", total, sum ? sum : "0");
        free(sum);
    } else if (strstr(text, "分析") || strstr(text, "审查") || strstr(text, "全案")) {
        if (!latest) _snprintf(out, cap, "还没有案件可以分析。请先新建案件。");
        else {
            char r1[2048], r2[2048], r3[2048];
            AgentByKeyword("证据", "全案审查", latest, r1, sizeof(r1));
            AgentByKeyword("期限", "全案审查", latest, r2, sizeof(r2));
            AgentByKeyword("监督", "全案审查", latest, r3, sizeof(r3));
            _snprintf(out, cap, "已完成全案审查（证据 / 期限 / 监督）：\n\n%s\n\n%s\n\n%s", r1, r2, r3);
        }
    } else if (strstr(text, "运行") || strstr(text, "接处警") || strstr(text, "审讯") || strstr(text, "立案") || strstr(text, "情报") || strstr(text, "勘查") || strstr(text, "视频") || strstr(text, "资金") || strstr(text, "组卷") || strstr(text, "指挥") || strstr(text, "培训")) {
        AgentByKeyword(text, text, latest, out, cap);
    } else {
        int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        char* sum = DbScalar("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties", NULL, 0);
        _snprintf(out, cap, "我在。当前本机有 %d 个案件、%d 个未结期限（超期 %d）、涉案财物价值 %s 元。\n\n你可以直接说：\n· 新建案件 某小区入室盗窃案\n· 查看超期期限\n· 运行证据 Agent\n· 帮我分析最新案件\n· 查看案件 / 证据 / 文书 / 人员",
            cases, open, overdue, sum ? sum : "0");
        free(sum);
    }
    if (latest) free(latest);
    if (strstr(out, "CASE_CREATED")) out[0] = 0;
}

char* XzDataAction(const char* name, cJSON* args);
char* XzProactive(void);

/* ---------- 统一工具注册表：文字 / 语音 / 大模型共用 ---------- */
#include "xz_scene_tools.inc"
char* XzToolsSchema(void) {
    return _strdup(
        "["
        "{\"type\":\"function\",\"function\":{\"name\":\"get_stats\",\"description\":\"获取本机案件总数、未结期限、超期数量、涉案财物价值与审计链状态\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_overdue_deadlines\",\"description\":\"列出未结及超期的期限节点\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\",\"description\":\"返回条数，默认5\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_cases\",\"description\":\"列出最近的案件\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\",\"description\":\"返回条数，默认6\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_case\",\"description\":\"登记一个新案件\",\"parameters\":{\"type\":\"object\",\"properties\":{\"title\":{\"type\":\"string\",\"description\":\"案件名称\"},\"type\":{\"type\":\"string\",\"description\":\"THEFT/FRAUD/ROBBERY/ASSAULT/HOMICIDE/OTHER\"}},\"required\":[\"title\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"run_agent\",\"description\":\"运行刑侦 Agent 进行分析\",\"parameters\":{\"type\":\"object\",\"properties\":{\"agent\":{\"type\":\"string\",\"description\":\"Agent 名称，如证据、期限、受立案、审讯、资金、文书、监督、情报、勘查等\"},\"input\":{\"type\":\"string\",\"description\":\"分析指令，可选\"}},\"required\":[\"agent\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"search_cases\",\"description\":\"按关键词搜索案件\",\"parameters\":{\"type\":\"object\",\"properties\":{\"q\":{\"type\":\"string\"}},\"required\":[\"q\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_evidence\",\"description\":\"列出证据\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_documents\",\"description\":\"列出文书\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_persons\",\"description\":\"列出人员\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_properties\",\"description\":\"列出涉案财物\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_meetings\",\"description\":\"列出会议/审讯\",\"parameters\":{\"type\":\"object\",\"properties\":{\"limit\":{\"type\":\"integer\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"case_transition\",\"description\":\"变更案件状态\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"id\",\"to\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_person\",\"description\":\"登记人员\",\"parameters\":{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"},\"gender\":{\"type\":\"string\"},\"id_no\":{\"type\":\"string\"},\"tags\":{\"type\":\"string\"}},\"required\":[\"name\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"link_person\",\"description\":\"将人员关联到案件\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"person_id\":{\"type\":\"string\"},\"role\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"person_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_evidence\",\"description\":\"登记证据并生成哈希\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"code\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"source\":{\"type\":\"string\"},\"description\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"code\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"evidence_transition\",\"description\":\"变更证据状态\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"id\",\"to\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_measure\",\"description\":\"登记强制措施并生成期限\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"start_at\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"type\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"complete_deadline\",\"description\":\"完成期限节点\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_property\",\"description\":\"登记涉案财物\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"code\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"},\"category\":{\"type\":\"string\"},\"value\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"code\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"property_transition\",\"description\":\"变更财物状态\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"id\",\"to\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"draft_document\",\"description\":\"按案件起草文书\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"}},\"required\":[\"case_id\",\"type\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"document_transition\",\"description\":\"变更文书状态\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"to\":{\"type\":\"string\"}},\"required\":[\"id\",\"to\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_meeting\",\"description\":\"创建会议/审讯\",\"parameters\":{\"type\":\"object\",\"properties\":{\"title\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"}},\"required\":[\"title\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"add_utterance\",\"description\":\"向审讯/会议添加转写\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"},\"text\":{\"type\":\"string\"},\"speaker\":{\"type\":\"integer\"}},\"required\":[\"meeting_id\",\"text\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"generate_minutes\",\"description\":\"生成会议/审讯纪要\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"}},\"required\":[\"meeting_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"case_timeline\",\"description\":\"查看案件时间线（真实业务动作与哈希链）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"case_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_custody\",\"description\":\"列出一项证据的保管链流转记录\",\"parameters\":{\"type\":\"object\",\"properties\":{\"evidence_id\":{\"type\":\"string\"}},\"required\":[\"evidence_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"verify_custody\",\"description\":\"校验证据保管链哈希是否完整\",\"parameters\":{\"type\":\"object\",\"properties\":{\"evidence_id\":{\"type\":\"string\"}},\"required\":[\"evidence_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"generate_dossier\",\"description\":\"按案件生成诉讼卷/证据卷/工作卷组卷材料并做缺件核验\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"extend_deadline\",\"description\":\"延期一个期限节点，并记录理由\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"days\":{\"type\":\"integer\"},\"reason\":{\"type\":\"string\"}},\"required\":[\"id\",\"days\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"analyze_interrogation\",\"description\":\"对会议/审讯真实转写做矛盾点、追问提纲、时间线、证据缺口分析\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"},\"focus\":{\"type\":\"string\"}},\"required\":[\"meeting_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"get_interrogation_report\",\"description\":\"读取某会议/审讯最近的智能分析报告\",\"parameters\":{\"type\":\"object\",\"properties\":{\"meeting_id\":{\"type\":\"string\"}},\"required\":[\"meeting_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_vision_analyses\",\"description\":\"列出某证据已有的图片/OCR/人脸分析结果\",\"parameters\":{\"type\":\"object\",\"properties\":{\"evidence_id\":{\"type\":\"string\"}},\"required\":[\"evidence_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"recon_status\",\"description\":\"查询 3DGS 三维重建任务状态与结果链接\",\"parameters\":{\"type\":\"object\",\"properties\":{\"job_id\":{\"type\":\"string\"}},\"required\":[\"job_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_recon_jobs\",\"description\":\"列出某案件的 3DGS 重建任务\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"import_holidays\",\"description\":\"导入法定节假日/调休工作日文件（每行日期+名称，调休行以 work 开头）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}},\"required\":[\"path\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_ingested_files\",\"description\":\"列出已智能入库的文件及摘要\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}}}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"search_ingested_files\",\"description\":\"按关键词搜索已入库文件名称/标题/摘要/正文\",\"parameters\":{\"type\":\"object\",\"properties\":{\"q\":{\"type\":\"string\"},\"case_id\":{\"type\":\"string\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"q\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"get_ingested_file\",\"description\":\"读取某个入库文件的真实摘要、分类、关联模块和正文片段\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"}},\"required\":[\"id\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_scene_annotations\",\"description\":\"列出案件现场标注（证据/足迹/摄像头/照片等）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_voice_analyses\",\"description\":\"列出案件的声纹分析与说话人分离结果\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_identity_hypotheses\",\"description\":\"列出案件的多模态身份候选与相似度\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"}},\"required\":[\"case_id\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"update_scene_model\",\"description\":\"写入/修改现场3D模型的真实尺寸、位姿、环境和天气参数\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"real_length\":{\"type\":\"number\"},\"real_width\":{\"type\":\"number\"},\"real_height\":{\"type\":\"number\"},\"environment\":{\"type\":\"string\"},\"weather\":{\"type\":\"string\"},\"scale_x\":{\"type\":\"number\"},\"scale_y\":{\"type\":\"number\"},\"scale_z\":{\"type\":\"number\"},\"rotation_x\":{\"type\":\"number\"},\"rotation_y\":{\"type\":\"number\"},\"rotation_z\":{\"type\":\"number\"},\"offset_x\":{\"type\":\"number\"},\"offset_y\":{\"type\":\"number\"},\"offset_z\":{\"type\":\"number\"}},\"required\":[\"case_id\"]}}} "
        ",{\"type\":\"function\",\"function\":{\"name\":\"audit_verify\",\"description\":\"校验 SHA-256 审计链完整性\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_proposals\",\"description\":\"查看待确认的写操作提案（新建案件/证据/文书/运行Agent 等敏感操作先成为提案，人工同意后才写入），返回提案 id、工具与参数\",\"parameters\":{\"type\":\"object\",\"properties\":{\"status\":{\"type\":\"string\",\"description\":\"pending/approved/rejected，可空\"}}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"confirm_proposal\",\"description\":\"在用户明确说确认/同意/批准后，批准或拒绝一个写操作提案；id 来自 list_proposals\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\",\"description\":\"提案 id\"},\"approve\":{\"type\":\"boolean\",\"description\":\"true 批准，false 拒绝\"}},\"required\":[\"id\",\"approve\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"create_scene_annotation\",\"description\":\"在现场三维场景中添加标注（证物、痕迹、足迹、工具、尸体、摄像头、车辆、凶器等）。kind 可用 evidence/footprint/tool/body/camera/trace/vehicle/weapon/document/photo/video/audio/other；case_id 可空（默认最近案件）；x/y/z 为 0~1 场景归一化坐标，可空默认 0.5\",\"parameters\":{\"type\":\"object\",\"properties\":{\"case_id\":{\"type\":\"string\"},\"kind\":{\"type\":\"string\"},\"label\":{\"type\":\"string\"},\"x\":{\"type\":\"number\"},\"y\":{\"type\":\"number\"},\"z\":{\"type\":\"number\"},\"note\":{\"type\":\"string\"}},\"required\":[\"kind\",\"label\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"list_devices\",\"description\":\"获取已接入的警用无人机与机器狗实时状态（在线、电量、位置、高度、速度、相机等）\",\"parameters\":{\"type\":\"object\",\"properties\":{}}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"control_device\",\"description\":\"控制警用无人机或机器狗执行动作。action 常用值：takeoff 起飞 / land 降落 / rth 返航 / hover 悬停 / patrol 巡航 / forward 前进 / back 后退 / left 左转 / right 右转 / stand 站立 / lie 趴下 / camera_photo 拍照 / camera_video_start 开始录像 / camera_video_stop 停止录像 / stop 停止。device 可传设备 ID、名称或类型描述（无人机/drone、机器狗/robot_dog）\",\"parameters\":{\"type\":\"object\",\"properties\":{\"device\":{\"type\":\"string\",\"description\":\"设备 ID、名称或类型\"},\"action\":{\"type\":\"string\",\"description\":\"动作\"},\"params\":{\"type\":\"object\",\"description\":\"额外参数（可选）\"}},\"required\":[\"device\",\"action\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"register_device\",\"description\":\"登记一台警用无人机或机器狗\",\"parameters\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"type\":{\"type\":\"string\"},\"name\":{\"type\":\"string\"}},\"required\":[\"type\"]}}}"
        XZ_SCENE_TOOLS_SCHEMA_EXTRA
        ",{\"type\":\"function\",\"function\":{\"name\":\"memory_search\",\"description\":\"检索案件长期记忆与全类型知识库（文档/图片视觉/视频监控/音频/口供/纪要/标注/3D/操作/笔记）。返回带 [mem:条目ID] 引用标记的片段与来源，可多轮/跨素材关联。\",\"parameters\":{\"type\":\"object\",\"properties\":{\"q\":{\"type\":\"string\",\"description\":\"检索问题或关键词\"},\"case_id\":{\"type\":\"string\",\"description\":\"案件 id 或案号，建议传入当前案件\"},\"types\":{\"type\":\"string\",\"description\":\"可选类型过滤逗号分隔：document,evidence,image,video,audio,transcript,minutes,table,webpage,annotation,scene3d,operation,chat,note,analysis,forensics,person,property\"},\"from\":{\"type\":\"string\",\"description\":\"起始时间 YYYY-MM-DD\"},\"to\":{\"type\":\"string\",\"description\":\"结束时间 YYYY-MM-DD\"},\"entity\":{\"type\":\"string\",\"description\":\"实体名过滤（如人员/车牌/地点）\"},\"session_id\":{\"type\":\"string\",\"description\":\"多轮检索会话 id，可空\"},\"limit\":{\"type\":\"integer\",\"description\":\"返回条数，默认6\"}},\"required\":[\"q\"]}}}"
        ",{\"type\":\"function\",\"function\":{\"name\":\"memory_context\",\"description\":\"主动召回与问题相关的案件长期记忆上下文（含案件滚动摘要、最相关资料片段及 [mem:条目ID] 引用标记），用于回答前参考。\",\"parameters\":{\"type\":\"object\",\"properties\":{\"q\":{\"type\":\"string\",\"description\":\"用户问题/关键词\"},\"case_id\":{\"type\":\"string\",\"description\":\"案件 id 或案号\"},\"max_chars\":{\"type\":\"integer\",\"description\":\"上下文最大字符数，默认2200\"}},\"required\":[\"q\"]}}}"
        );
}

static const char* JStr(cJSON* o, const char* k) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : "";
}
static int JInt(cJSON* o, const char* k, int def) {
    cJSON* v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsNumber(v)) ? v->valueint : def;
}
/* 读取数值参数：同时兼容 JSON number 与数字字符串（旧字符串协议） */
static double JNumFlex(cJSON* o, const char* k, double def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (v) {
        if (cJSON_IsNumber(v)) return v->valuedouble;
        if (cJSON_IsString(v) && v->valuestring && v->valuestring[0]) return atof(v->valuestring);
    }
    return def;
}
/* 读取布尔参数：JSON bool / number / 字符串 true|false|1|0|yes|no */
static int JBoolArg(cJSON* o, const char* k, int def) {
    cJSON* v = o ? cJSON_GetObjectItemCaseSensitive(o, k) : NULL;
    if (!v) return def;
    if (cJSON_IsBool(v)) return cJSON_IsTrue(v) ? 1 : 0;
    if (cJSON_IsNumber(v)) return v->valuedouble != 0 ? 1 : 0;
    if (cJSON_IsString(v) && v->valuestring) {
        const char* s = v->valuestring;
        if (!_stricmp(s, "true") || !strcmp(s, "1") || !_stricmp(s, "yes")) return 1;
        return 0;
    }
    return def;
}

static int ToolAction(const char* act, cJSON* args, char* out, int cap) {
    /* 不在此处持全局 DbLock：XzDataAction 内部各 DB 操作按需细粒度加锁，
     * 外部 HTTP（AI/视觉/审查等）一律在无锁状态执行，避免整机冻结 */
    char* js = XzDataAction(act, args);
    int ok = 0;
    if (js) {
        cJSON* r = cJSON_Parse(js);
        if (r) {
            cJSON* okj = cJSON_GetObjectItem(r, "ok");
            ok = okj && cJSON_IsTrue(okj);
            cJSON* m = cJSON_GetObjectItem(r, "message");
            if (m && cJSON_IsString(m)) _snprintf(out, cap, "%s", m->valuestring);
            cJSON_Delete(r);
        }
        free(js);
    }
    return out[0] != 0;
}
int XzToolsExec(const char* name, const char* args_json, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!name) return 0;
    if (!strcmp(name, "memory_search") || !strcmp(name, "memory_context"))
        return XzMemoryToolExec(name, args_json, out, cap);
    cJSON* args = args_json ? cJSON_Parse(args_json) : NULL;
    if (!strcmp(name, "get_stats")) {
        int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        char* sum = DbScalar("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties", NULL, 0);
        char audit[512] = {0};
        int aok = AuditVerify(audit, sizeof(audit));
        _snprintf(out, cap, "案件 %d 个；未结期限 %d 项（超期 %d 项）；涉案财物价值 %s 元；审计链%s。",
            cases, open, overdue, sum ? sum : "0", aok ? "完整" : "异常");
        free(sum);
    } else if (!strcmp(name, "list_overdue_deadlines")) {
        int limit = JInt(args, "limit", 5);
        if (limit < 1) limit = 1; if (limit > 30) limit = 30;
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        _snprintf(out, cap, "未结期限 %d 项。", open);
        char sql[256];
        _snprintf(sql, sizeof(sql), "SELECT node_type,case_id,due_at FROM deadlines WHERE status<>'DONE' ORDER BY due_at LIMIT %d", limit);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, sql, -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "\n· %s · 案件 %s · 到期 %s", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        }
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "list_cases")) {
        int limit = JInt(args, "limit", 6);
        if (limit < 1) limit = 1; if (limit > 30) limit = 30;
        int total = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        _snprintf(out, cap, "案件总数 %d。最近案件：", total);
        char sql[256];
        _snprintf(sql, sizeof(sql), "SELECT case_no,title,status FROM cases ORDER BY created_at DESC LIMIT %d", limit);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, sql, -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        }
        S.finalize(st);
        DbUnlock();
        if (total == 0) ReplyApp(out, cap, "\n还没有案件。");
    } else if (!strcmp(name, "create_case")) {
        const char* title = JStr(args, "title");
        const char* type = JStr(args, "type");
        CreateCaseCore(title, type, out, cap);
    } else if (!strcmp(name, "run_agent")) {
        const char* agent = JStr(args, "agent");
        const char* input = JStr(args, "input");
        char* latest = LatestCase();
        AgentByKeyword(agent, input[0] ? input : agent, latest, out, cap);
        if (latest) free(latest);
    } else if (!strcmp(name, "search_cases")) {
        const char* q = JStr(args, "q");
        char like[300]; _snprintf(like, sizeof(like), "%%%s%%", q);
        const char* ps[1] = { like };
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT case_no,title,status FROM cases WHERE title LIKE ? OR case_no LIKE ? LIMIT 5", -1, &st, NULL);
        if (st) {
            S.bind_text(st, 1, like, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, like, -1, SQLITE_TRANSIENT);
        }
        _snprintf(out, cap, "搜索结果：");
        int n = 0;
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
            n++;
        }
        S.finalize(st);
        DbUnlock();
        if (!n) ReplyApp(out, cap, "\n未找到匹配案件");
    } else if (!strcmp(name, "case_timeline")) {
        const char* cid = JStr(args, "case_id");
        int limit = JInt(args, "limit", 20);
        if (limit < 1) limit = 1; if (limit > 50) limit = 50;
        char sql[256];
        _snprintf(sql, sizeof(sql), "SELECT at,kind,COALESCE(detail,'') FROM (SELECT seq,at,kind,detail FROM case_events WHERE case_id=? ORDER BY seq DESC LIMIT %d) ORDER BY seq ASC", limit);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, sql, -1, &st, NULL);
        if (st) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
        _snprintf(out, cap, "案件时间线：");
        int n = 0;
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
            n++;
        }
        S.finalize(st);
        DbUnlock();
        if (!n) ReplyApp(out, cap, "\n暂无记录");
    } else if (!strcmp(name, "list_custody")) {
        const char* eid = JStr(args, "evidence_id");
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT at,action,COALESCE(from_party,''),COALESCE(to_party,'') FROM evidence_custody WHERE evidence_id=? ORDER BY rowid", -1, &st, NULL);
        if (st) S.bind_text(st, 1, eid, -1, SQLITE_TRANSIENT);
        _snprintf(out, cap, "证据保管链：");
        int n = 0;
        while (st && S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "\n· %s · %s · %s→%s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2), S.column_text(st,3));
            n++;
        }
        S.finalize(st);
        DbUnlock();
        if (!n) ReplyApp(out, cap, "\n暂无流转记录");
    } else if (!strcmp(name, "verify_custody")) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "id", JStr(args, "evidence_id"));
        ToolAction("evidence.verifyCustody", a, out, cap);
        cJSON_Delete(a);
    } else if (!strcmp(name, "generate_dossier")) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "id", JStr(args, "case_id"));
        ToolAction("case.dossier", a, out, cap);
        cJSON_Delete(a);
    } else if (!strcmp(name, "extend_deadline")) {
        ToolAction("deadline.extend", args, out, cap);
    } else if (!strcmp(name, "list_evidence")) {
        int n = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        _snprintf(out, cap, "证据共 %d 项，最近：", n);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT e.code,e.status,COALESCE(c.case_no,'') FROM evidence e LEFT JOIN cases c ON c.id=e.case_id ORDER BY e.collected_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "list_documents")) {
        int n = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
        _snprintf(out, cap, "文书共 %d 份，最近：", n);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT title,status,COALESCE(CAST(version AS TEXT),'1') FROM documents ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "\n· %s · %s · v%s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "list_persons")) {
        int n = DbInt("SELECT COUNT(*) FROM persons", NULL, 0);
        _snprintf(out, cap, "人员共 %d 名，最近：", n);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT name,COALESCE(tags,''),COALESCE(gender,'') FROM persons ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "list_properties")) {
        int n = DbInt("SELECT COUNT(*) FROM properties", NULL, 0);
        _snprintf(out, cap, "涉案财物共 %d 件，最近：", n);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT code,name,status,COALESCE(CAST(value AS TEXT),'') FROM properties ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "\n· %s · %s · %s · %s 元", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2), S.column_text(st,3));
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "list_meetings")) {
        int n = DbInt("SELECT COUNT(*) FROM meetings", NULL, 0);
        _snprintf(out, cap, "会议/审讯共 %d 场，最近：", n);
        sqlite3_stmt* st = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT title,kind,status FROM meetings ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (st && S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "\n· %s · %s · %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2));
        S.finalize(st);
        DbUnlock();
    } else if (!strcmp(name, "case_transition")) {
        ToolAction("case.transition", args, out, cap);
    } else if (!strcmp(name, "create_person")) {
        ToolAction("person.create", args, out, cap);
    } else if (!strcmp(name, "link_person")) {
        ToolAction("person.link", args, out, cap);
    } else if (!strcmp(name, "create_evidence")) {
        ToolAction("evidence.create", args, out, cap);
    } else if (!strcmp(name, "evidence_transition")) {
        ToolAction("evidence.transition", args, out, cap);
    } else if (!strcmp(name, "create_measure")) {
        ToolAction("measure.create", args, out, cap);
    } else if (!strcmp(name, "complete_deadline")) {
        ToolAction("deadline.done", args, out, cap);
    } else if (!strcmp(name, "create_property")) {
        ToolAction("property.create", args, out, cap);
    } else if (!strcmp(name, "property_transition")) {
        ToolAction("property.transition", args, out, cap);
    } else if (!strcmp(name, "draft_document")) {
        ToolAction("document.draft", args, out, cap);
    } else if (!strcmp(name, "document_transition")) {
        ToolAction("document.transition", args, out, cap);
    } else if (!strcmp(name, "create_meeting")) {
        ToolAction("meeting.create", args, out, cap);
    } else if (!strcmp(name, "add_utterance")) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "id", JStr(args, "meeting_id"));
        cJSON_AddStringToObject(a, "text", JStr(args, "text"));
        cJSON* sp = cJSON_GetObjectItemCaseSensitive(args, "speaker");
        if (sp && cJSON_IsNumber(sp)) cJSON_AddNumberToObject(a, "speaker", sp->valueint);
        ToolAction("meeting.addUtterance", a, out, cap);
        cJSON_Delete(a);
    } else if (!strcmp(name, "generate_minutes")) {
        cJSON* a = cJSON_CreateObject();
        cJSON_AddStringToObject(a, "id", JStr(args, "meeting_id"));
        ToolAction("meeting.minutes", a, out, cap);
        cJSON_Delete(a);
    } else if (!strcmp(name, "analyze_interrogation")) {
        const char* mid = JStr(args, "meeting_id");
        const char* focus = JStr(args, "focus");
        char err[512] = {0};
        char* js = InterrogationAnalyze(mid, focus, err, sizeof(err));
        if (!js) { _snprintf(out, cap, "审讯分析失败：%s", err[0] ? err : "未知错误"); }
        else {
            cJSON* r = cJSON_Parse(js);
            if (!r) _snprintf(out, cap, "%s", js);
            else {
                cJSON* okj = cJSON_GetObjectItem(r, "ok");
                cJSON* msg = cJSON_GetObjectItem(r, "message");
                cJSON* rep = cJSON_GetObjectItem(r, "report");
                if (okj && cJSON_IsTrue(okj) && rep) {
                    cJSON* ov = cJSON_GetObjectItem(rep, "overview");
                    cJSON* co = cJSON_GetObjectItem(rep, "contradictions");
                    cJSON* qu = cJSON_GetObjectItem(rep, "questions");
                    cJSON* ti = cJSON_GetObjectItem(rep, "timeline");
                    cJSON* eg = cJSON_GetObjectItem(rep, "evidence_gaps");
                    _snprintf(out, cap, "审讯分析完成。\n概要：%s\n矛盾点 %d 条，追问提纲 %d 条，时间线 %d 条，证据缺口 %d 条。",
                        (ov && cJSON_IsString(ov) && ov->valuestring) ? ov->valuestring : "",
                        co && cJSON_IsArray(co) ? cJSON_GetArraySize(co) : 0,
                        qu && cJSON_IsArray(qu) ? cJSON_GetArraySize(qu) : 0,
                        ti && cJSON_IsArray(ti) ? cJSON_GetArraySize(ti) : 0,
                        eg && cJSON_IsArray(eg) ? cJSON_GetArraySize(eg) : 0);
                } else {
                    _snprintf(out, cap, "%s", (msg && cJSON_IsString(msg)) ? msg->valuestring : "审讯分析失败");
                }
                cJSON_Delete(r);
            }
            free(js);
        }
    } else if (!strcmp(name, "get_interrogation_report")) {
        char* js = InterrogationReportJson(JStr(args, "meeting_id"));
        _snprintf(out, cap, "%s", js ? js : "暂无审讯分析报告");
        if (js) free(js);
    } else if (!strcmp(name, "list_vision_analyses")) {
        char* js = VisionAnalysesJson(JStr(args, "evidence_id"));
        _snprintf(out, cap, "%s", js ? js : "[]");
        if (js) free(js);
    } else if (!strcmp(name, "recon_status")) {
        char err[512] = {0};
        char* js = ReconStatus(JStr(args, "job_id"), err, sizeof(err));
        _snprintf(out, cap, "%s", js ? js : (err[0] ? err : "查询失败"));
        if (js) free(js);
    } else if (!strcmp(name, "list_recon_jobs")) {
        char* js = ReconList(JStr(args, "case_id"));
        _snprintf(out, cap, "%s", js ? js : "[]");
        if (js) free(js);
    } else if (!strcmp(name, "import_holidays")) {
        ToolAction("legal.importHolidays", args, out, cap);
    } else if (!strcmp(name, "list_ingested_files")) {
        int limit = JInt(args, "limit", 10);
        if (limit < 1) limit = 1; if (limit > 50) limit = 50;
        const char* cid = JStr(args, "case_id");
        char sql[512];
        sqlite3_stmt* st = NULL;
        if (cid[0])
            _snprintf(sql, sizeof(sql), "SELECT id,name,kind,title,summary,linked_module,status FROM ingested_files WHERE case_id=? ORDER BY created_at DESC LIMIT %d", limit);
        else
            _snprintf(sql, sizeof(sql), "SELECT id,name,kind,title,summary,linked_module,status FROM ingested_files ORDER BY created_at DESC LIMIT %d", limit);
        DbLock();
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "尚无入库文件或文件库未初始化");
        } else {
            if (cid[0]) S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            _snprintf(out, cap, "已入库文件：");
            int n = 0;
            while (S.step(st) == SQLITE_ROW) {
                ReplyApp(out, cap, "\n· %s | %s | %s | 关联:%s | %s",
                    S.column_text(st,1), S.column_text(st,2), S.column_text(st,3), S.column_text(st,5), S.column_text(st,6));
                n++;
            }
            S.finalize(st);
            if (!n) ReplyApp(out, cap, "\n暂无");
        }
        DbUnlock();
    } else if (!strcmp(name, "search_ingested_files")) {
        const char* q = JStr(args, "q");
        const char* cid = JStr(args, "case_id");
        int limit = JInt(args, "limit", 10);
        if (limit < 1) limit = 1; if (limit > 50) limit = 50;
        char like[600]; _snprintf(like, sizeof(like), "%%%s%%", q);
        char sql[700];
        sqlite3_stmt* st = NULL;
        if (cid[0])
            _snprintf(sql, sizeof(sql), "SELECT id,name,kind,title,summary FROM ingested_files WHERE case_id=? AND (name LIKE ? OR title LIKE ? OR summary LIKE ? OR extracted_text LIKE ?) ORDER BY created_at DESC LIMIT %d", limit);
        else
            _snprintf(sql, sizeof(sql), "SELECT id,name,kind,title,summary FROM ingested_files WHERE (name LIKE ? OR title LIKE ? OR summary LIKE ? OR extracted_text LIKE ?) ORDER BY created_at DESC LIMIT %d", limit);
        DbLock();
        if (S.prepare_v2(g_db, sql, -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "文件检索不可用");
        } else {
            int idx = 1;
            if (cid[0]) S.bind_text(st, idx++, cid, -1, SQLITE_TRANSIENT);
            for (int k = 0; k < 4; k++) S.bind_text(st, idx++, like, -1, SQLITE_TRANSIENT);
            _snprintf(out, cap, "文件搜索结果：");
            int n = 0;
            while (S.step(st) == SQLITE_ROW) {
                ReplyApp(out, cap, "\n· id=%s | %s | %s | %s", S.column_text(st,0), S.column_text(st,1), S.column_text(st,2), S.column_text(st,3));
                n++;
            }
            S.finalize(st);
            if (!n) ReplyApp(out, cap, "\n未找到匹配文件");
        }
        DbUnlock();
    } else if (!strcmp(name, "get_ingested_file")) {
        const char* fid = JStr(args, "id");
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT name,kind,title,summary,linked_module,linked_id,status,substr(extracted_text,1,4000) FROM ingested_files WHERE id=?", -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "文件库不可用");
        } else {
            S.bind_text(st, 1, fid, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) {
                _snprintf(out, cap, "文件：%s\n类型：%s\n标题：%s\n摘要：%s\n关联：%s / %s\n状态：%s\n正文片段：\n%s",
                    S.column_text(st,0), S.column_text(st,1), S.column_text(st,2), S.column_text(st,3),
                    S.column_text(st,4), S.column_text(st,5), S.column_text(st,6), S.column_text(st,7));
            } else {
                _snprintf(out, cap, "文件不存在");
            }
            S.finalize(st);
        }
        DbUnlock();
    } else if (!strcmp(name, "list_scene_annotations")) {
        const char* cid = JStr(args, "case_id");
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT kind,label,COALESCE(note,''),x,y,z FROM scene_annotations WHERE case_id=? ORDER BY created_at DESC LIMIT 50", -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "尚无现场标注");
        } else {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            _snprintf(out, cap, "现场标注：");
            int n = 0;
            while (S.step(st) == SQLITE_ROW) {
                ReplyApp(out, cap, "\n· %s | %s | %.200s | (%.2f,%.2f,%.2f)",
                    S.column_text(st,0), S.column_text(st,1), S.column_text(st,2),
                    atof((const char*)S.column_text(st,3)), atof((const char*)S.column_text(st,4)), atof((const char*)S.column_text(st,5)));
                n++;
            }
            S.finalize(st);
            if (!n) ReplyApp(out, cap, "\n暂无");
        }
        DbUnlock();
    } else if (!strcmp(name, "list_voice_analyses")) {
        const char* cid = JStr(args, "case_id");
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(result_json,''),created_at FROM voice_analyses WHERE case_id=? ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "尚无声纹分析");
        } else {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            _snprintf(out, cap, "声纹分析：");
            int n = 0;
            while (S.step(st) == SQLITE_ROW) {
                ReplyApp(out, cap, "\n· %s | %.1500s", S.column_text(st,1), S.column_text(st,0));
                n++;
            }
            S.finalize(st);
            if (!n) ReplyApp(out, cap, "\n暂无（声纹结论仅为候选，需人工确认）");
        }
        DbUnlock();
    } else if (!strcmp(name, "list_identity_hypotheses")) {
        const char* cid = JStr(args, "case_id");
        sqlite3_stmt* st = NULL;
        DbLock();
        if (S.prepare_v2(g_db, "SELECT COALESCE(CAST(score AS TEXT),''),COALESCE(details_json,''),created_at FROM identity_hypotheses WHERE case_id=? ORDER BY created_at DESC LIMIT 10", -1, &st, NULL) != SQLITE_OK) {
            _snprintf(out, cap, "尚无身份候选");
        } else {
            S.bind_text(st, 1, cid, -1, SQLITE_TRANSIENT);
            _snprintf(out, cap, "身份候选：");
            int n = 0;
            while (S.step(st) == SQLITE_ROW) {
                ReplyApp(out, cap, "\n· score=%s | %.1500s", S.column_text(st,0), S.column_text(st,1));
                n++;
            }
            S.finalize(st);
            if (!n) ReplyApp(out, cap, "\n暂无（候选不代表同一性认定）");
        }
        DbUnlock();
    } else if (!strcmp(name, "update_scene_model")) {
        const char* cid = JStr(args, "case_id");
        if (!cid[0]) { _snprintf(out, cap, "缺少 case_id"); }
        else {
            cJSON* meta = cJSON_CreateObject();
            cJSON* props[14] = {
                cJSON_GetObjectItemCaseSensitive(args, "real_length"), cJSON_GetObjectItemCaseSensitive(args, "real_width"), cJSON_GetObjectItemCaseSensitive(args, "real_height"),
                cJSON_GetObjectItemCaseSensitive(args, "scale_x"), cJSON_GetObjectItemCaseSensitive(args, "scale_y"), cJSON_GetObjectItemCaseSensitive(args, "scale_z"),
                cJSON_GetObjectItemCaseSensitive(args, "rotation_x"), cJSON_GetObjectItemCaseSensitive(args, "rotation_y"), cJSON_GetObjectItemCaseSensitive(args, "rotation_z"),
                cJSON_GetObjectItemCaseSensitive(args, "offset_x"), cJSON_GetObjectItemCaseSensitive(args, "offset_y"), cJSON_GetObjectItemCaseSensitive(args, "offset_z")
            };
            const char* keys[12] = { "real_length","real_width","real_height","scale_x","scale_y","scale_z","rotation_x","rotation_y","rotation_z","offset_x","offset_y","offset_z" };
            for (int i = 0; i < 12; i++) if (props[i] && cJSON_IsNumber(props[i])) cJSON_AddNumberToObject(meta, keys[i], props[i]->valuedouble);
            cJSON_AddStringToObject(meta, "environment", JStr(args, "environment"));
            cJSON_AddStringToObject(meta, "weather", JStr(args, "weather"));
            char* mj = cJSON_PrintUnformatted(meta);
            cJSON_Delete(meta);
            char id[64], at[32]; NewId("ann", id, sizeof(id)); NowStr(at, sizeof(at));
            const char* ps[17] = { id, cid, "", "reconstruction", "现场模型参数", "0.5", "0.5", "0.5", "由 Agent 按真实测量修正", at, "", "", "", "", "agent", "confirmed", mj ? mj : "{}" };
            int ok = DbRun("INSERT INTO scene_annotations(id,case_id,evidence_id,kind,label,x,y,z,note,created_at,media_url,media_type,thumbnail_url,observed_at,source,status,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)", ps, 17);
            free(mj);
            if (ok) {
                DCaseEvent(cid, "现场参数修正", "Agent 写入真实尺寸/环境参数");
                Audit(g_user, "SCENE_MODEL_UPDATED", "case", cid, "agent");
                _snprintf(out, cap, "现场模型参数已更新，鸿蒙端可通过事件刷新并应用。");
            } else {
                _snprintf(out, cap, "现场模型参数写入失败");
            }
        }
    } else if (!strcmp(name, "audit_verify")) {
        char buf[1400] = {0};
        int ok = AuditVerify(buf, sizeof(buf));
        _snprintf(out, cap, "审计链校验%s：%s", ok ? "通过" : "失败", buf);
    } else if (!strcmp(name, "list_proposals")) {
        const char* stt = JStr(args, "status");
        char* pj = AgentProposalsJson("", stt[0] ? stt : "pending");
        if (pj) { _snprintf(out, cap, "%s", pj); free(pj); }
        else _snprintf(out, cap, "提案列表获取失败");
    } else if (!strcmp(name, "confirm_proposal")) {
        const char* pid = JStr(args, "id");
        /* 兼容 JSON 布尔（schema 为 boolean）与旧字符串写法；缺省按拒绝处理 */
        int approve = JBoolArg(args, "approve", 0);
        if (!pid[0]) {
            _snprintf(out, cap, "缺少提案 id");
        } else {
            char* pj = AgentProposalDecideJson(pid, approve, (g_user && g_user[0]) ? g_user : "admin");
            if (pj) { _snprintf(out, cap, "%s", pj); free(pj); }
            else _snprintf(out, cap, "提案处理失败");
        }
    } else if (!strcmp(name, "create_scene_annotation")) {
        char cid[128] = "";
        const char* cin = JStr(args, "case_id");
        const char* kind = JStr(args, "kind");
        const char* label = JStr(args, "label");
        if (!kind[0]) kind = "other";
        if (!label[0]) label = kind;
        DbLock();
        DbRun("CREATE TABLE IF NOT EXISTS scene_annotations(id TEXT PRIMARY KEY, case_id TEXT, evidence_id TEXT, kind TEXT, label TEXT, x REAL, y REAL, z REAL, note TEXT, created_at TEXT, media_url TEXT, media_type TEXT, thumbnail_url TEXT, observed_at TEXT, source TEXT, status TEXT, metadata TEXT)", NULL, 0);
        sqlite3_stmt* st = NULL;
        if (S.prepare_v2(g_db, "SELECT id FROM cases WHERE id=? OR case_no=? LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
            S.bind_text(st, 1, cin, -1, SQLITE_TRANSIENT);
            S.bind_text(st, 2, cin, -1, SQLITE_TRANSIENT);
            if (S.step(st) == SQLITE_ROW) { const unsigned char* v = S.column_text(st, 0); _snprintf(cid, sizeof(cid), "%s", v ? (const char*)v : ""); }
            S.finalize(st);
        }
        if (!cid[0]) {
            st = NULL;
            if (S.prepare_v2(g_db, "SELECT id FROM cases ORDER BY created_at DESC LIMIT 1", -1, &st, NULL) == SQLITE_OK) {
                if (S.step(st) == SQLITE_ROW) { const unsigned char* v = S.column_text(st, 0); _snprintf(cid, sizeof(cid), "%s", v ? (const char*)v : ""); }
                S.finalize(st);
            }
        }
        if (!cid[0]) {
            DbUnlock();
            _snprintf(out, cap, "添加标注失败：尚未创建任何案件");
        } else {
            char aid[64], at[32]; NewId("ann", aid, (int)sizeof(aid)); NowStr(at, sizeof(at));
            double x = JNumFlex(args, "x", 0.5), y = JNumFlex(args, "y", 0.5), z = JNumFlex(args, "z", 0.5);
            char xs[32], ys[32], zs[32];
            _snprintf(xs, sizeof(xs), "%.4f", x); _snprintf(ys, sizeof(ys), "%.4f", y); _snprintf(zs, sizeof(zs), "%.4f", z);
            const char* aps[10] = { aid, cid, kind, label, xs, ys, zs, JStr(args, "note"), at, "voice" };
            int ok = DbRun("INSERT INTO scene_annotations(id,case_id,kind,label,x,y,z,note,created_at,source,status,metadata) VALUES(?,?,?,?,?,?,?,?,?,?,'CONFIRMED','{}')", aps, 10);
            DbUnlock();
            if (ok) _snprintf(out, cap, "已在现场三维添加标注：%s（%s，坐标 %.2f,%.2f,%.2f），案件 %s", label, kind, x, y, z, cid);
            else _snprintf(out, cap, "添加现场标注失败");
        }
    } else if (!strcmp(name, "list_devices")) {
        char* dj = DeviceOpsHandle("list", "{}");
        if (dj) { _snprintf(out, cap, "%s", dj); free(dj); }
        else _snprintf(out, cap, "设备列表获取失败");
    } else if (!strcmp(name, "control_device")) {
        cJSON* da = cJSON_CreateObject();
        const char* dev = JStr(args, "device");
        const char* act = JStr(args, "action");
        if (dev && dev[0]) cJSON_AddStringToObject(da, "device_id", dev);
        if (act && act[0]) cJSON_AddStringToObject(da, "action", act);
        cJSON* pv = cJSON_GetObjectItemCaseSensitive(args, "params");
        if (pv && cJSON_IsObject(pv)) cJSON_AddItemToObject(da, "params", cJSON_Duplicate(pv, 1));
        char* aj = cJSON_PrintUnformatted(da);
        cJSON_Delete(da);
        char* rj = DeviceOpsHandle("command", aj ? aj : "{}");
        if (aj) free(aj);
        if (rj) { _snprintf(out, cap, "%s", rj); free(rj); }
        else _snprintf(out, cap, "设备控制失败");
    } else if (!strcmp(name, "register_device")) {
        char* aj = args ? cJSON_PrintUnformatted(args) : NULL;
        char* rj = DeviceOpsHandle("register", aj ? aj : "{}");
        if (aj) free(aj);
        if (rj) { _snprintf(out, cap, "%s", rj); free(rj); }
        else _snprintf(out, cap, "设备登记失败");
    } else if (XzSceneToolsExecExtra(name, args, out, cap)) {
        /* 户型图 / 区域匹配 / 现场3D / 语义界面指令等扩展工具已处理 */
    } else {
        _snprintf(out, cap, "未知工具：%s", name);
    }
    if (args) cJSON_Delete(args);
    return out[0] != 0;
}

void XzReplyFallback(const char* text, char* out, int cap) {
    AssistantReply(text ? text : "", out, cap);
}

#include "data_cmds.inc"


/* ---------- 会议音轨上传与转写 ---------- */
static FILE* g_upfile = NULL;
static char g_uppath[MAX_PATH * 2] = {0};
static int B64Decode(const char* s, unsigned char* out, int cap) {
    if (!s) return 0;
    int v = 0, bits = 0, n = 0;
    for (const char* p = s; *p; p++) {
        int c = *p;
        if (c >= 'A' && c <= 'Z') c -= 'A';
        else if (c >= 'a' && c <= 'z') c = c - 'a' + 26;
        else if (c >= '0' && c <= '9') c = c - '0' + 52;
        else if (c == '+') c = 62;
        else if (c == '/') c = 63;
        else continue;
        v = (v << 6) | c; bits += 6;
        if (bits >= 8) { bits -= 8; if (n < cap) out[n++] = (unsigned char)((v >> bits) & 0xFF); }
    }
    return n;
}

static char* B64EncAlloc(const unsigned char* d, int n) {
    static const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    int olen = ((n + 2) / 3) * 4;
    char* o = (char*)malloc((size_t)olen + 1);
    if (!o) return NULL;
    int i = 0, j = 0;
    while (i + 2 < n) {
        unsigned v = ((unsigned)d[i] << 16) | ((unsigned)d[i + 1] << 8) | d[i + 2];
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = t[(v >> 6) & 63]; o[j++] = t[v & 63];
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)d[i] << 16;
        if (i + 1 < n) v |= (unsigned)d[i + 1] << 8;
        o[j++] = t[(v >> 18) & 63]; o[j++] = t[(v >> 12) & 63];
        o[j++] = (i + 1 < n) ? t[(v >> 6) & 63] : '=';
        o[j++] = '=';
    }
    o[j] = 0;
    return o;
}

static int HttpPostBinaryFile(const char* url, const char* filepath, char* out, int cap, char* err, int ecap) {
    if (out && cap > 0) out[0] = 0;
    if (err && ecap > 0) err[0] = 0;
    FILE* f = NULL;
    { wchar_t* wp = (wchar_t*)U82W_Alloc(filepath); f = wp ? _wfopen(wp, L"rb") : NULL; free(wp); }
    if (!f) { if (err) _snprintf(err, ecap, "无法打开待上传文件"); return -1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    wchar_t* wurl = (wchar_t*)U82W_Alloc(url);
    URL_COMPONENTS uc; ZeroMemory(&uc, sizeof(uc)); uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = (DWORD)-1; uc.dwUrlPathLength = (DWORD)-1; uc.dwExtraInfoLength = (DWORD)-1;
    if (!wurl || !WinHttpCrackUrl(wurl, 0, 0, &uc)) { fclose(f); free(wurl); if (err) _snprintf(err, ecap, "URL 解析失败"); return -1; }
    wchar_t host[256] = {0}, path[2048] = {0};
    wcsncpy(host, uc.lpszHostName, uc.dwHostNameLength < 255 ? uc.dwHostNameLength : 255);
    if (uc.lpszUrlPath && uc.dwUrlPathLength) wcsncpy(path, uc.lpszUrlPath, uc.dwUrlPathLength < 1000 ? uc.dwUrlPathLength : 1000);
    if (!path[0]) wcscpy(path, L"/");
    if (uc.lpszExtraInfo && uc.dwExtraInfoLength) wcsncat(path, uc.lpszExtraInfo, uc.dwExtraInfoLength);
    HINTERNET hs = WinHttpOpen(L"XizhaoUpload/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    HINTERNET hc = hs ? WinHttpConnect(hs, host, uc.nPort, 0) : NULL;
    HINTERNET hr = hc ? WinHttpOpenRequest(hc, L"POST", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
        (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0) : NULL;
    int status = -1;
    if (hr) {
        WinHttpSetTimeouts(hs, 15000, 15000, 120000, 120000);
        WinHttpAddRequestHeaders(hr, L"Content-Type: application/octet-stream\r\n", (DWORD)-1L, WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        BOOL ok = WinHttpSendRequest(hr, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, (DWORD)sz, 0);
        if (ok) {
            char buf[65536];
            size_t got;
            while ((got = fread(buf, 1, sizeof(buf), f)) > 0) {
                DWORD written = 0;
                if (!WinHttpWriteData(hr, buf, (DWORD)got, &written) || written != got) { ok = FALSE; break; }
            }
        }
        if (ok) ok = WinHttpReceiveResponse(hr, NULL);
        if (ok) {
            DWORD sc = 0, scl = sizeof(sc);
            WinHttpQueryHeaders(hr, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &sc, &scl, WINHTTP_NO_HEADER_INDEX);
            status = (int)sc;
            int total = 0;
            for (;;) {
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(hr, &avail) || avail == 0) break;
                if (total >= cap - 1) break;
                DWORD want = avail; if ((int)want > cap - 1 - total) want = (DWORD)(cap - 1 - total);
                DWORD rd = 0;
                if (!WinHttpReadData(hr, out + total, want, &rd) || rd == 0) break;
                total += (int)rd;
            }
            out[total] = 0;
        }
        WinHttpCloseHandle(hr);
    }
    if (hc) WinHttpCloseHandle(hc);
    if (hs) WinHttpCloseHandle(hs);
    free(wurl); fclose(f);
    if (status < 0 && err && !err[0]) _snprintf(err, ecap, "上传请求失败");
    return status;
}

static FILE* g_fup = NULL;
static char g_fupName[512] = {0};
static char g_fupPath[MAX_PATH * 2] = {0};

static void UrlEnc(const char* in, char* out, int cap) {
    static const char* hex = "0123456789ABCDEF";
    int j = 0;
    for (int i = 0; in && in[i] && j < cap - 4; i++) {
        unsigned char c = (unsigned char)in[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') out[j++] = (char)c;
        else { out[j++] = '%'; out[j++] = hex[c >> 4]; out[j++] = hex[c & 15]; }
    }
    out[j] = 0;
}

/* ---------- 流式 ASR 回调状态（供 UI 轮询增量文本） ---------- */
static CRITICAL_SECTION g_asrLock;
static int g_asrLockInit = 0;
static int g_asrOn = 0;
static char g_asrText[16384] = {0};
static char g_asrErr[512] = {0};
static int g_asrFinal = 0;
static void AsrLockInit(void) {
    if (!g_asrLockInit) { InitializeCriticalSection(&g_asrLock); g_asrLockInit = 1; }
}
static void AsrLiveCb(const char* text, int is_final, void* user) {
    (void)user;
    if (!g_asrLockInit) return;
    EnterCriticalSection(&g_asrLock);
    if (text) _snprintf(g_asrText, sizeof(g_asrText), "%s", text);
    g_asrFinal = is_final ? 1 : 0;
    LeaveCriticalSection(&g_asrLock);
}

/* Web UI 后端命令分发（UTF-8 文本协议，供 WebView2 消息桥调用） */
static void GcAdd(char* b, int cap, int* off, const char* fmt, ...) {
    if (*off >= cap - 1) return;
    va_list ap; va_start(ap, fmt);
    int n = _vsnprintf(b + *off, (size_t)(cap - *off), fmt, ap);
    va_end(ap);
    if (n < 0) { b[cap - 1] = 0; *off = cap - 1; }
    else { *off += n; if (*off > cap - 1) *off = cap - 1; }
}

/* 汇总某案件（或全部案件）的真实数据，供大模型做全局审计与比对 */
static int BuildGlobalAuditContext(const char* caseId, char* out, int cap) {
    int off = 0; out[0] = 0;
    char sql[768];
    int withCase = (caseId && *caseId) ? 1 : 0;
    int ev = 0, doc = 0, openDl = 0, overDl = 0, persons = 0, measures = 0;
    if (withCase) {
        ev = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){caseId}, 1);
        doc = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){caseId}, 1);
        openDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", (const char*[]){caseId}, 1);
        overDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE' AND due_at<datetime('now','localtime')", (const char*[]){caseId}, 1);
        persons = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", (const char*[]){caseId}, 1);
        measures = DbInt("SELECT COUNT(*) FROM measures WHERE case_id=?", (const char*[]){caseId}, 1);
    } else {
        ev = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        doc = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
        openDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        overDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at<datetime('now','localtime')", NULL, 0);
        persons = DbInt("SELECT COUNT(*) FROM case_persons", NULL, 0);
        measures = DbInt("SELECT COUNT(*) FROM measures", NULL, 0);
    }
    GcAdd(out, cap, &off,
        "【案件统计】证据%d 文书%d 未结期限%d(超期%d) 人员%d 措施%d\n",
        ev, doc, openDl, overDl, persons, measures);

    GcAdd(out, cap, &off, "【证据清单】\n");
    if (withCase) _snprintf(sql, sizeof(sql), "SELECT type,COALESCE(description,''),COALESCE(hash,''),status FROM evidence WHERE case_id=? ORDER BY collected_at DESC LIMIT 60");
    else _snprintf(sql, sizeof(sql), "SELECT type,COALESCE(description,''),COALESCE(hash,''),status FROM evidence ORDER BY collected_at DESC LIMIT 60");
    sqlite3_stmt* st = NULL;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (withCase) S.bind_text(st, 1, caseId, -1, SQLITE_TRANSIENT);
        int i = 0;
        while (S.step(st) == SQLITE_ROW && i < 60) {
            const char* tp = (const char*)S.column_text(st, 0);
            const char* de = (const char*)S.column_text(st, 1);
            const char* hh = (const char*)S.column_text(st, 2);
            const char* su = (const char*)S.column_text(st, 3);
            GcAdd(out, cap, &off, "- [%s] %s | 哈希:%s | 状态:%s\n",
                tp ? tp : "?", de ? de : "", (hh && *hh) ? hh : "缺失", su ? su : "?");
            i++;
        }
        S.finalize(st);
    }
    DbUnlock();

    GcAdd(out, cap, &off, "【证言/转写】\n");
    if (withCase) _snprintf(sql, sizeof(sql), "SELECT u.speaker,COALESCE(u.text,'') FROM utterances u JOIN meetings m ON u.meeting_id=m.id WHERE m.case_id=? ORDER BY u.ms LIMIT 80");
    else _snprintf(sql, sizeof(sql), "SELECT speaker,COALESCE(text,'') FROM utterances LIMIT 80");
    st = NULL;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (withCase) S.bind_text(st, 1, caseId, -1, SQLITE_TRANSIENT);
        int i = 0;
        while (S.step(st) == SQLITE_ROW && i < 80) {
            const char* sp = (const char*)S.column_text(st, 0);
            const char* tx = (const char*)S.column_text(st, 1);
            GcAdd(out, cap, &off, "- 说话人%s: %s\n", sp ? sp : "?", tx ? tx : "");
            i++;
        }
        S.finalize(st);
    }
    DbUnlock();

    GcAdd(out, cap, &off, "【期限节点】\n");
    if (withCase) _snprintf(sql, sizeof(sql), "SELECT node_type,due_at,status,COALESCE(legal_basis,'') FROM deadlines WHERE case_id=? ORDER BY due_at LIMIT 40");
    else _snprintf(sql, sizeof(sql), "SELECT node_type,due_at,status,COALESCE(legal_basis,'') FROM deadlines ORDER BY due_at LIMIT 40");
    st = NULL;
    DbLock();
    if (S.prepare_v2(g_db, sql, -1, &st, NULL) == SQLITE_OK) {
        if (withCase) S.bind_text(st, 1, caseId, -1, SQLITE_TRANSIENT);
        int i = 0;
        while (S.step(st) == SQLITE_ROW && i < 40) {
            const char* nt = (const char*)S.column_text(st, 0);
            const char* du = (const char*)S.column_text(st, 1);
            const char* su = (const char*)S.column_text(st, 2);
            const char* lb = (const char*)S.column_text(st, 3);
            GcAdd(out, cap, &off, "- %s 到期%s 状态%s 依据:%s\n",
                nt ? nt : "?", du ? du : "?", su ? su : "?", lb ? lb : "");
            i++;
        }
        S.finalize(st);
    }
    DbUnlock();
    return 1;
}

const char* XzCurrentUser(void) {
    return (g_user && g_user[0]) ? g_user : "admin";
}

/* 宿主 WebView 向本机 8765-8768 发起请求时注入 X-Sync-Token（进程内直接读取，不经过 HTTP） */
int XzGetSyncToken(char* out, int cap) {
    char tok[256] = "";
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    AiGetSetting("sync_token", tok, (int)sizeof(tok));
    tok[sizeof(tok) - 1] = 0;
    if (!tok[0]) return 0;
    _snprintf(out, (size_t)cap, "%s", tok);
    out[cap - 1] = 0;
    return 1;
}

/* 角色辅助：当前会话角色归一化判断 */
static int XzRoleIsAdmin(void) { return g_role[0] && strcmp(g_role, "admin") == 0; }
static int XzRoleIsViewer(void) { return g_role[0] && strcmp(g_role, "viewer") == 0; }
static const char* XzRoleLabel(const char* role) {
    if (!role) return "";
    if (!strcmp(role, "admin")) return "管理员";
    if (!strcmp(role, "operator")) return "办案员";
    if (!strcmp(role, "viewer")) return "只读员";
    return role;
}
/* 系统级管理动作（仅 admin 可执行；operator/viewer 拒绝） */
static int XzActionAdminOnly(const char* n) {
    if (!n) return 0;
    return !strcmp(n, "system.token.rotate") || !strcmp(n, "system.hmac") ||
           !strcmp(n, "system.restore") || !strcmp(n, "system.backup") ||
           !strcmp(n, "system.backups") || !strcmp(n, "system.audit.repair") ||
           !strcmp(n, "agent.rollback") || !strcmp(n, "agent.budgets.save") ||
           !strcmp(n, "settings.set") || !strcmp(n, "app.setting");
}
/* 业务写动作（viewer 只读，拒绝执行；按动作名精确匹配，避免误伤只读查询） */
static int XzActionViewerDenied(const char* n) {
    static const char* writes[] = {
        "case.create", "case.transition", "person.create", "person.link",
        "evidence.create", "evidence.transition", "deadline.done", "deadline.extend",
        "legal.importHolidays", "measure.create", "property.create", "property.transition",
        "document.draft", "document.transition", "meeting.create", "meeting.addUtterance",
        "meeting.minutes", "vision.analyze", "face.analyze", "interrogation.analyze",
        "interrogation.qc.run", "recon.submit", "recon.attach", "agent.run", "agent.confirm",
        "scene.model.update", "kg.rebuild", "kg.revalidate", "kg.resolve", "kg.fact",
        "agent.run.cancel", "agent.tick", "case.review.start", "case.review.cancel",
        "eval.run", "forensics.parse", "hypothesis.analyze", "scan.create", "scan.merge",
        "scan.close", "capture.save", "capture.session.create", "capture.session.close",
        "capture.template.save", "capture.review.confirm", "capture.seal.verify",
        "capture.dossier", "capture.package.export", "push.send", "push.ack",
        "system.backup", "system.restore", "system.audit.repair", "agent.rollback",
        "agent.todos.save", "agent.todos.update", "agent.todos.delete", "agent.budgets.save",
        "agent.memory.save", "agent.memory.update", "agent.memory.delete", "agent.reflect",
        "agent.guard.rules.save",
        "agent.run.resume",

        "memory.add", "memory.update", "memory.delete", "memory.restore", "memory.pin", "memory.unpin",
        "memory.archive", "memory.unarchive", "memory.merge", "memory.split", "memory.review",
        "memory.sync", "memory.rebuild", "memory.reindex", "memory.consolidate", "memory.embed",
        "memory.embed_local", "memory.entity.merge", "memory.import", "memory.purge",
        "memory.conflict.resolve",
        "system.token.rotate", "system.hmac",
        "surveil.import", "surveil.upload.begin", "surveil.upload.chunk", "surveil.upload.end",
        "surveil.analyze", "surveil.event.update", "surveil.event.delete",
        "surveil.link.add", "surveil.link.update", "surveil.link.delete",
        "surveil.link.confirm", "surveil.link.reject", "surveil.evidence.attach",
        "surveil.anchor.confirm", "surveil.delete", "surveil.video.delete",
        "surveil.config",
        "case.swarm.analyze", "case.swarm.start", "case.swarm.update", "case.swarm.delete",
        "case.swarm.apply_actions", "case.swarm.feedback", "case.swarm.cancel",
        "case.swarm.settings.save", "case.swarm.proactive",
        /* 记录级编辑/删除与纪要保存：只读账号一律拒绝（仅 admin/operator 可写） */
        "case.update", "evidence.update", "evidence.delete", "person.update", "person.delete",
        "property.update", "property.delete", "document.update", "document.delete", "document.revert",
        "meeting.update", "meeting.delete", "deadline.update", "deadline.delete", "utterance.delete",
        "minutes.save", NULL
    };
    if (!n) return 0;
    for (int i = 0; writes[i]; i++) if (!strcmp(n, writes[i])) return 1;
    return 0;
}

int XzHandleCommand(const char* cmd, const char* a1, const char* a2, char* out, int cap) {
    if (!out || cap <= 0) return 0;
    out[0] = 0;
    if (!cmd) return 0;
    if (!strcmp(cmd, "login")) {
        /* 兼容旧版：返回 "ok"/"fail"；角色信息见 auth.login / auth.me / login.status */
        int ok = LoginTry(a1 ? a1 : "", a2 ? a2 : "");
        if (ok) {
            if (a1 && a1[0]) _snprintf(g_user, sizeof(g_user), "%s", a1);
            {
                int dis = 0;
                char rn[16] = "admin", dn[64] = "";
                if (UserGet(g_user, rn, (int)sizeof(rn), dn, (int)sizeof(dn), &dis)) {
                    _snprintf(g_role, sizeof(g_role), "%s", rn);
                    _snprintf(g_display, sizeof(g_display), "%s", dn[0] ? dn : g_user);
                } else {
                    _snprintf(g_role, sizeof(g_role), "admin");
                    _snprintf(g_display, sizeof(g_display), "%s", g_user);
                }
            }
            InterlockedExchange(&g_logged_in, 1);
        } else {
            InterlockedExchange(&g_logged_in, 0);
        }
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "auth.login")) {
        /* 新版登录：返回 JSON（含 role / display_name / must_change_pwd）。
         * 参数支持 bridge.call('auth.login', user, pass) 或单参数 JSON {account,password}。 */
        char ubuf[128] = "", pbuf[256] = "";
        if (a1 && a1[0] == '{') {
            cJSON* req = cJSON_Parse(a1);
            if (req) {
                cJSON* v = cJSON_GetObjectItemCaseSensitive(req, "account");
                if (!v) v = cJSON_GetObjectItemCaseSensitive(req, "username");
                if (v && cJSON_IsString(v) && v->valuestring) _snprintf(ubuf, sizeof(ubuf), "%s", v->valuestring);
                v = cJSON_GetObjectItemCaseSensitive(req, "password");
                if (v && cJSON_IsString(v) && v->valuestring) _snprintf(pbuf, sizeof(pbuf), "%s", v->valuestring);
                cJSON_Delete(req);
            }
        } else {
            _snprintf(ubuf, sizeof(ubuf), "%s", a1 ? a1 : "");
            _snprintf(pbuf, sizeof(pbuf), "%s", a2 ? a2 : "");
        }
        {
            int ok = LoginTry(ubuf, pbuf);
            cJSON* o = cJSON_CreateObject();
            if (ok) {
                char rn[16] = "admin", dn[64] = "";
                int dis = 0;
                UserGet(ubuf, rn, (int)sizeof(rn), dn, (int)sizeof(dn), &dis);
                _snprintf(g_user, sizeof(g_user), "%s", ubuf);
                _snprintf(g_role, sizeof(g_role), "%s", rn);
                _snprintf(g_display, sizeof(g_display), "%s", dn[0] ? dn : ubuf);
                InterlockedExchange(&g_logged_in, 1);
                Audit(ubuf, "LOGIN", "user", ubuf, "webview");
                cJSON_AddBoolToObject(o, "ok", 1);
                cJSON_AddStringToObject(o, "account", ubuf);
                cJSON_AddStringToObject(o, "username", ubuf);
                cJSON_AddStringToObject(o, "role", rn);
                cJSON_AddStringToObject(o, "role_label", XzRoleLabel(rn));
                cJSON_AddStringToObject(o, "display_name", dn[0] ? dn : ubuf);
                cJSON_AddBoolToObject(o, "must_change_pwd", UserMustChangePwd(ubuf) ? 1 : 0);
            } else {
                InterlockedExchange(&g_logged_in, 0);
                cJSON_AddBoolToObject(o, "ok", 0);
                cJSON_AddStringToObject(o, "code", "E_LOGIN_FAILED");
                cJSON_AddStringToObject(o, "message", "账号或密码错误");
            }
            {
                char* js = cJSON_PrintUnformatted(o);
                cJSON_Delete(o);
                if (js) { _snprintf(out, cap, "%s", js); free(js); }
            }
        }
        return 1;
    }
    if (!strcmp(cmd, "login.status")) {
        const char* acc = (a1 && a1[0]) ? a1 : (g_user ? g_user : "admin");
        char rn[16] = "admin", dn[64] = "";
        int dis = 0;
        UserGet(acc, rn, (int)sizeof(rn), dn, (int)sizeof(dn), &dis);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "account", acc);
        cJSON_AddStringToObject(o, "role", strcmp(acc, g_user) == 0 ? g_role : rn);
        cJSON_AddStringToObject(o, "display_name", strcmp(acc, g_user) == 0 ? g_display : dn);
        cJSON_AddBoolToObject(o, "must_change_pwd", UserMustChangePwd(acc) ? 1 : 0);
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    /* 未登录访问控制：仅允许登录及窗口控制等必要非敏感命令 */
    if (InterlockedCompareExchange(&g_logged_in, 0, 0) != 1) {
        if (!strcmp(cmd, "window") || !strcmp(cmd, "openurl")) {
            /* 窗口控制/外链打开不涉及案件数据，放行 */
        } else {
            _snprintf(out, cap, "ERR: 未登录，请先登录");
            return 1;
        }
    }
    if (XzRoleIsViewer() && (!strcmp(cmd, "file.up.begin") || !strcmp(cmd, "media.begin"))) {
        _snprintf(out, cap, "ERR: 权限不足：只读账号（viewer）不允许上传/写入");
        return 1;
    }
    /* ---- 内网办案系统网页自动化（无官方接口，模拟真实鼠标键盘） ---- */
    if (!strcmp(cmd, "auth.me")) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", 1);
        cJSON_AddStringToObject(o, "account", g_user);
        cJSON_AddStringToObject(o, "role", g_role);
        cJSON_AddStringToObject(o, "role_label", XzRoleLabel(g_role));
        cJSON_AddStringToObject(o, "display_name", g_display);
        {
            char* js = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            if (js) { _snprintf(out, cap, "%s", js); free(js); }
        }
        return 1;
    }
    if (!strcmp(cmd, "sync.sign")) {
        /* HMAC 请求签名辅助：a1 = JSON {method, path, timestamp?, body?}。
         * 密钥仅在本进程内读取（DPAPI），返回的时间戳+签名供 JS 附加请求头，密钥不暴露。 */
        cJSON* req = (a1 && a1[0]) ? cJSON_Parse(a1) : NULL;
        const char* method = "POST";
        const char* pathq = "";
        const char* ts = "";
        const char* body = "";
        char* bodyOwn = NULL;
        int blen = 0;
        if (req && cJSON_IsObject(req)) {
            cJSON* v = cJSON_GetObjectItemCaseSensitive(req, "method");
            if (v && cJSON_IsString(v) && v->valuestring && v->valuestring[0]) method = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(req, "path");
            if (!v) v = cJSON_GetObjectItemCaseSensitive(req, "path_query");
            if (v && cJSON_IsString(v) && v->valuestring) pathq = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(req, "timestamp");
            if (v && cJSON_IsString(v) && v->valuestring) ts = v->valuestring;
            v = cJSON_GetObjectItemCaseSensitive(req, "body");
            if (v && cJSON_IsString(v) && v->valuestring) {
                body = v->valuestring;
                blen = (int)strlen(body);
            } else if (v && (cJSON_IsObject(v) || cJSON_IsArray(v))) {
                bodyOwn = cJSON_PrintUnformatted(v);
                if (bodyOwn) { body = bodyOwn; blen = (int)strlen(body); }
            }
        }
        if (!pathq[0]) {
            _snprintf(out, cap, "{\"ok\":false,\"code\":\"E_BAD_REQUEST\",\"message\":\"缺少 path\"}");
        } else {
            char* js = HarnessHmacSignJson(method, pathq, ts, body, blen);
            if (js) { _snprintf(out, cap, "%s", js); free(js); }
            else _snprintf(out, cap, "{\"ok\":false,\"message\":\"签名计算失败\"}");
        }
        if (bodyOwn) free(bodyOwn);
        if (req) cJSON_Delete(req);
        return 1;
    }
    if (!strcmp(cmd, "sync.token")) {
        /* 仅本地 WebView 消息桥（XzHandleCommand）可调用；同步令牌为服务级凭据，仅 admin 可读取 */
        if (!XzRoleIsAdmin()) {
            _snprintf(out, cap, "ERR: 权限不足（仅管理员可读取同步令牌）");
            return 1;
        }
        char tok[256] = "";
        AiGetSetting("sync_token", tok, sizeof(tok));
        tok[sizeof(tok) - 1] = 0;
        _snprintf(out, cap, "%s", tok);
        return 1;
    }
    if (!strcmp(cmd, "sync.phone_url")) {
        /* a1 = 可选 case_id；返回手机浏览器可直接打开发的上传页链接（含同步令牌与案件） */
        if (!XzRoleIsAdmin()) {
            _snprintf(out, cap, "ERR: 权限不足（仅管理员可生成手机上传链接）");
            return 1;
        }
        if (!IngestPhoneUploadUrl(a1 ? a1 : "", out, cap)) {
            _snprintf(out, cap, "{\"ok\":false,\"message\":\"无法生成上传链接（同步令牌未配置或网络不可用）\"}");
        }
        return 1;
    }
    if (!strcmp(cmd, "account.changePwd")) {
        const char* oldp = a1 ? a1 : "";
        const char* newp = a2 ? a2 : "";
        if (!newp[0] || strlen(newp) < 10) { _snprintf(out, cap, "新密码至少 10 位"); return 1; }
        if (!ChangePassword(g_user, oldp, newp)) { _snprintf(out, cap, "原密码不正确"); return 1; }
        Audit(g_user, "PASSWORD_CHANGED", "user", g_user, "");
        _snprintf(out, cap, "ok");
        return 1;
    }
    if (!strcmp(cmd, "web.nav")) {
        int ok = WebNavUtf8(a1 ? a1 : "");
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.eval")) {
        int ok = WebEvalJs(a1 ? a1 : "");
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.click")) {
        char js[256];
        _snprintf(js, sizeof(js), "{\"type\":\"mousePressed\",\"x\":%s,\"y\":%s,\"button\":\"left\",\"clickCount\":1}", a1 && *a1 ? a1 : "0", a2 && *a2 ? a2 : "0");
        WebCdp("Input.dispatchMouseEvent", js);
        _snprintf(js, sizeof(js), "{\"type\":\"mouseReleased\",\"x\":%s,\"y\":%s,\"button\":\"left\",\"clickCount\":1}", a1 && *a1 ? a1 : "0", a2 && *a2 ? a2 : "0");
        int ok = WebCdp("Input.dispatchMouseEvent", js);
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.move")) {
        char js[256];
        _snprintf(js, sizeof(js), "{\"type\":\"mouseMoved\",\"x\":%s,\"y\":%s}", a1 && *a1 ? a1 : "0", a2 && *a2 ? a2 : "0");
        int ok = WebCdp("Input.dispatchMouseEvent", js);
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.scroll")) {
        char js[160];
        _snprintf(js, sizeof(js), "{\"type\":\"mouseWheel\",\"x\":0,\"y\":0,\"deltaX\":0,\"deltaY\":%s}", a1 && *a1 ? a1 : "-600");
        int ok = WebCdp("Input.dispatchMouseEvent", js);
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.type")) {
        cJSON* root = cJSON_CreateObject();
        cJSON_AddStringToObject(root, "text", a1 ? a1 : "");
        char* js = cJSON_PrintUnformatted(root);
        int ok = js ? WebCdp("Input.insertText", js) : 0;
        if (js) cJSON_free(js);
        cJSON_Delete(root);
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    if (!strcmp(cmd, "web.key")) {
        const char* key = a1 && *a1 ? a1 : "Enter";
        int vk = 0;
        if (!strcmp(key, "Enter")) vk = 13; else if (!strcmp(key, "Tab")) vk = 9;
        else if (!strcmp(key, "Escape")) vk = 27; else if (!strcmp(key, "Backspace")) vk = 8;
        else if (!strcmp(key, "ArrowDown")) vk = 40; else if (!strcmp(key, "ArrowUp")) vk = 38;
        else if (!strcmp(key, "ArrowLeft")) vk = 37; else if (!strcmp(key, "ArrowRight")) vk = 39;
        int ok = 0;
        const char* types[2] = { "keyDown", "keyUp" };
        for (int ti = 0; ti < 2; ti++) {
            cJSON* root = cJSON_CreateObject();
            cJSON_AddStringToObject(root, "type", types[ti]);
            cJSON_AddStringToObject(root, "key", key);
            cJSON_AddStringToObject(root, "code", key);
            cJSON_AddNumberToObject(root, "windowsVirtualKeyCode", vk);
            char* js = cJSON_PrintUnformatted(root);
            if (js) { ok = WebCdp("Input.dispatchKeyEvent", js); cJSON_free(js); }
            cJSON_Delete(root);
        }
        _snprintf(out, cap, "%s", ok ? "ok" : "fail");
        return 1;
    }
    /* 录入强制措施即按法定规则计算并写入期限（接通 legal_rules 与 deadlines） */
    if (!strcmp(cmd, "deadline.create")) {
        const char* caseId = a1 ? a1 : "";
        if (XzRoleIsViewer()) {
            _snprintf(out, cap, "{\"ok\":false,\"code\":\"E_RBAC_FORBIDDEN\",\"status\":403,\"message\":\"权限不足：只读账号（viewer）不允许写操作\"}");
            return 1;
        }
        const char* type = a2 && *a2 ? a2 : "传唤";
        char start[64] = {0}, due[64] = {0}, basis[256] = {0};
        NowStr(start, sizeof(start));
        if (!LegalMeasureDeadline(type, start, due, sizeof(due), basis, sizeof(basis))) {
            _snprintf(out, cap, "期限计算失败：未知/不支持的强制措施类型 %s", type);
            return 1;
        }
        char id[64]; NewId("dl", id, sizeof(id));
        const char* ps[7] = { id, caseId, "", type, due, "OPEN", basis };
        if (!DbRun("INSERT INTO deadlines(id,case_id,measure_id,node_type,due_at,status,legal_basis) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
            _snprintf(out, cap, "写入期限失败");
            return 1;
        }
        Audit("admin", "DEADLINE_CREATE", "deadline", id, type);
        _snprintf(out, cap, "已生成期限：%s 起 %s 到期于 %s（依据：%s）", start, type, due, basis);
        return 1;
    }
    /* 全局智能审计 + 比对：期限风险 / 证据缺口 / 证言矛盾 / 证据×证言冲突 */
    if (!strcmp(cmd, "global.audit")) {
        static char ctx[20000];
        BuildGlobalAuditContext(a1 ? a1 : "", ctx, sizeof(ctx));
        const char* sys =
            "你是刑侦全流程全局分析引擎。只能依据给定案件真实数据客观分析，严禁编造人物/时间/证据。"
            "不得输出\"有罪/无罪/说谎\"等定性结论，只描述差异、风险与待核实项。"
            "只输出一个合法 JSON 对象（不要markdown、不要多余文字），结构："
            "{\"summary\":\"总体\",\"deadline_risks\":[\"...\"],\"evidence_gaps\":[\"...\"],"
            "\"testimony_conflicts\":[\"说话人A与B在...上不一致\"],"
            "\"evidence_vs_testimony\":[\"某某陈述与X证据在时间/地点/金额上不符\"],"
            "\"evidence_conflicts\":[\"证据A与证据B在对象/金额/时间上相互矛盾\"],"
            "\"suggestions\":[\"...\"]}。某类无依据返回 []。";
        char aierr[256] = {0};
        int ok = AiChatSimple(sys, ctx, out, cap, aierr, sizeof(aierr));
        if (ok) {
            char* b = strchr(out, '{'); char* e = strrchr(out, '}');
            if (b && e && e > b) { int len = (int)(e - b + 1); memmove(out, b, (size_t)len); out[len] = 0; }
        } else {
            int ev = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
            int over = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at<datetime('now','localtime')", NULL, 0);
            int nohash = DbInt("SELECT COUNT(*) FROM evidence WHERE hash IS NULL OR hash=''", NULL, 0);
            _snprintf(out, cap,
                "{\"summary\":\"未配置可用大模型（DeepSeek），以下为真实计数，未做语义比对\","
                "\"deadline_risks\":[\"超期节点 %d 个\"],\"evidence_gaps\":[\"证据 %d 项，缺哈希 %d 项\"],"
                "\"testimony_conflicts\":[],\"evidence_vs_testimony\":[],\"evidence_conflicts\":[],"
                "\"suggestions\":[\"配置 DeepSeek 后可做证言与证据的语义比对\"]}",
                over, ev, nohash);
        }
        return 1;
    }
    if (!strcmp(cmd, "stats")) {
        int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        char* sum = DbScalar("SELECT COALESCE(SUM(CAST(value AS REAL)),0) FROM properties", NULL, 0);
        char audit[512] = {0};
        int aok = AuditVerify(audit, sizeof(audit));
        int agents = DbInt("SELECT COUNT(*) FROM agents", NULL, 0);
        _snprintf(out, cap,
            "{\"cases\":%d,\"open\":%d,\"overdue\":%d,\"property\":%s,\"agents\":%d,\"audit\":\"%s\"}",
            cases, open, overdue, sum ? sum : "0", agents, aok ? "OK" : "BROKEN");
        free(sum);
        return 1;
    }
    if (!strcmp(cmd, "chat")) {
        char err[256] = {0};
        AiChatLog("user", a1 ? a1 : "", "text");
        /* a2 为前端实时界面状态（JSON），帮助模型语义理解用户正在做什么并选择正确工具 */
        if (!AiTurnWithUi(a1 ? a1 : "", a2 ? a2 : "", out, cap, err, sizeof(err)))
            AssistantReply(a1 ? a1 : "", out, cap);
        AiChatLog("assistant", out, "text");
        return 1;
    }
    if (!strcmp(cmd, "audit")) {
        char buf[1400] = {0};
        int ok = AuditVerify(buf, sizeof(buf));
        _snprintf(out, cap, "%s%s", ok ? "OK " : "FAIL ", buf);
        return 1;
    }
    if (!strcmp(cmd, "tts") || !strcmp(cmd, "ttsrt")) {
        /* 已停用语音合成：语音输出统一走豆包全双工实时语音（XZDuplexVoice / voice.js call.*） */
        _snprintf(out, cap, "ERR: 语音合成已停用，请使用全双工实时语音（XZDuplexVoice）");
        return 1;
    }
    if (!strcmp(cmd, "voice")) {
        char* tr = (char*)malloc(4096);
        char* rp = (char*)malloc(65536);
        char err[512] = {0};
        int ok = (tr && rp) ? AiVoiceTurn(a1 ? a1 : "", tr, 4096, rp, 65536, NULL, 0, err, sizeof(err)) : 0;
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "text", ok ? tr : "");
        cJSON_AddStringToObject(o, "reply", ok ? rp : (err[0] ? err : "未配置豆包语音，无法识别。"));
        cJSON_AddBoolToObject(o, "tts", 0);
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        free(tr); free(rp);
        return 1;
    }
    if (!strcmp(cmd, "list")) {
        DbLock();
        char* js = XzDataList(a1 ? a1 : "");
        DbUnlock();
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "detail")) {
        DbLock();
        char* js = XzDataDetail(a1 ? a1 : "", a2 ? a2 : "");
        DbUnlock();
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "action")) {
        const char* aname = a1 ? a1 : "";
        /* 桌面端 RBAC：admin 全部允许；operator 禁止系统级管理动作；viewer 只读 */
        if (!XzRoleIsAdmin() && XzActionAdminOnly(aname)) {
            Audit(g_user, "RBAC_DENIED", "action", aname, g_role);
            _snprintf(out, cap, "{\"ok\":false,\"code\":\"E_RBAC_FORBIDDEN\",\"status\":403,\"message\":\"权限不足：仅管理员可执行系统管理操作（当前角色：%s）\"}", XzRoleLabel(g_role));
            return 1;
        }
        if (XzRoleIsViewer() && XzActionViewerDenied(aname)) {
            Audit(g_user, "RBAC_DENIED", "action", aname, g_role);
            _snprintf(out, cap, "{\"ok\":false,\"code\":\"E_RBAC_FORBIDDEN\",\"status\":403,\"message\":\"权限不足：只读账号（viewer）不允许写操作\"}");
            return 1;
        }
        cJSON* args = (a2 && a2[0]) ? cJSON_Parse(a2) : cJSON_CreateObject();
        /* XzDataAction 内部细粒度加锁，网络调用不持全局锁 */
        char* js = XzDataAction(a1 ? a1 : "", args);
        XzMemoryOnAction(aname, args);
        if (args) cJSON_Delete(args);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "file.up.begin")) {
        if (g_fup) { fclose(g_fup); g_fup = NULL; }
        _snprintf(g_fupName, sizeof(g_fupName), "%s", a1 ? a1 : "upload.bin");
        wchar_t tmp[MAX_PATH * 2];
        _snwprintf(tmp, MAX_PATH * 2, L"%s\\ingest_upload.bin", g_dataDir);
        tmp[MAX_PATH * 2 - 1] = 0;
        char* u8 = W2U8_Alloc(tmp);
        _snprintf(g_fupPath, sizeof(g_fupPath), "%s", u8 ? u8 : "");
        free(u8);
        if (!g_dataDir[0] || !g_fupPath[0]) { _snprintf(out, cap, "数据目录未初始化"); return 1; }
        g_fup = fopen(g_fupPath, "wb");
        _snprintf(out, cap, "%s", g_fup ? "ok" : "无法创建上传临时文件");
        return 1;
    }
    if (!strcmp(cmd, "file.up.chunk")) {
        if (!g_fup) { _snprintf(out, cap, "请先调用 file.up.begin"); return 1; }
        int len = (int)strlen(a1 ? a1 : "");
        unsigned char* buf = (unsigned char*)malloc(len + 64);
        int n = buf ? B64Decode(a1, buf, len + 64) : 0;
        if (n > 0 && fwrite(buf, 1, n, g_fup) != (size_t)n) {
            free(buf);
            _snprintf(out, cap, "ERR: 写入上传临时文件失败");
            return 1;
        }
        free(buf);
        _snprintf(out, cap, "%d", n);
        return 1;
    }
    if (!strcmp(cmd, "file.up.end")) {
        if (g_fup) { fclose(g_fup); g_fup = NULL; }
        char enc[2048];
        UrlEnc(g_fupName, enc, sizeof(enc));
        char url[2400];
        _snprintf(url, sizeof(url), "http://127.0.0.1:8767/ingest/file?name=%s", enc);
        char err[512] = "";
        int st = HttpPostBinaryFile(url, g_fupPath, out, cap, err, sizeof(err));
        if (st < 0) _snprintf(out, cap, "ERR: %s", err[0] ? err : "上传失败");
        else if (st >= 400) _snprintf(out, cap, "ERR: 入库服务返回 HTTP %d", st);
        return 1;
    }
    if (!strcmp(cmd, "media.begin")) {
        if (g_upfile) { fclose(g_upfile); g_upfile = NULL; }
        wchar_t tmp[MAX_PATH * 2];
        _snwprintf(tmp, MAX_PATH * 2, L"%s\\meeting_upload.wav", g_dataDir);
        char* u8 = W2U8_Alloc(tmp);
        _snprintf(g_uppath, sizeof(g_uppath), "%s", u8 ? u8 : "data\\meeting_upload.wav");
        free(u8);
        g_upfile = fopen(g_uppath, "wb");
        _snprintf(out, cap, "%s", g_upfile ? "ok" : "无法创建临时音频文件");
        return 1;
    }
    if (!strcmp(cmd, "media.chunk")) {
        if (!g_upfile) { _snprintf(out, cap, "请先调用 media.begin"); return 1; }
        int len = (int)strlen(a1 ? a1 : "");
        unsigned char* buf = (unsigned char*)malloc(len + 64);
        int n = buf ? B64Decode(a1, buf, len + 64) : 0;
        if (n > 0 && fwrite(buf, 1, n, g_upfile) != (size_t)n) {
            free(buf);
            _snprintf(out, cap, "ERR: 写入临时音频文件失败");
            return 1;
        }
        free(buf);
        _snprintf(out, cap, "%d", n);
        return 1;
    }
    if (!strcmp(cmd, "media.end")) {
        if (g_upfile) { fclose(g_upfile); g_upfile = NULL; }
        char err[256] = {0};
        if (!AiAsrWavFile(g_uppath, out, cap, err, sizeof(err))) {
            _snprintf(out, cap, "ERR: %s", err[0] ? err : "语音识别失败");
        }
        return 1;
    }
    if (!strcmp(cmd, "call.start")) {
        char key[256] = "", voice[128] = "";
        AiGetSecret("doubao_api_key", key, sizeof(key));
        if (!key[0]) { _snprintf(out, cap, "ERR: 未配置豆包 API Key"); return 1; }
        if (!AiGetSetting("tts3_voice", voice, sizeof(voice)) || !voice[0])
            _snprintf(voice, sizeof(voice), "zh_female_vv_jupiter_bigtts");
        int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int openDl = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int od = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        int evn = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        char ctx[2400];
        _snprintf(ctx, sizeof(ctx),
            "你是犀照，一名专业、自然、有感情的中文刑侦助手。回答简洁、口语化，像真人通话，不使用书面列表。"
            "你了解本机当前数据：案件 %d 起，证据 %d 项，未结期限 %d 项（超期 %d 项）。"
            "最近案件：", cases, evn, openDl, od);
        sqlite3_stmt* cst = NULL;
        DbLock();
        S.prepare_v2(g_db, "SELECT case_no,COALESCE(title,''),COALESCE(status,'') FROM cases ORDER BY created_at DESC LIMIT 3", -1, &cst, NULL);
        while (cst && S.step(cst) == SQLITE_ROW) {
            char line[260];
            _snprintf(line, sizeof(line), "%s %s（%s）；", S.column_text(cst,0), S.column_text(cst,1), S.column_text(cst,2));
            strncat(ctx, line, sizeof(ctx) - strlen(ctx) - 1);
        }
        S.finalize(cst);
        DbUnlock();
        strncat(ctx, "你是犀照智能语音助手，能通过工具访问犀照系统的全部功能与数据。必须积极调用工具：xizhao_command 处理一切业务与系统请求（传入用户原话，由犀照后端大模型与工具完成查询、分析、操作、控制等），xizhao_look 获取摄像头画面。不要凭空回答或声称做不到；根据工具返回的真实结果，用自然、主动、口语化的方式回答用户。", sizeof(ctx) - strlen(ctx) - 1);
        char err[512] = "";
        int ok = DuplexStart(key, voice, ctx, err, sizeof(err));
        _snprintf(out, cap, "%s", ok ? "ok" : (err[0] ? err : "全双工通话启动失败"));
        return 1;
    }
    if (!strcmp(cmd, "call.append")) {
        int len = (int)strlen(a1 ? a1 : "");
        unsigned char* buf = (unsigned char*)malloc(len + 64);
        int n = buf ? B64Decode(a1, buf, len + 64) : 0;
        char err[512] = "";
        int ok = (n > 0) ? DuplexAppend(buf, n, err, sizeof(err)) : 0;
        free(buf);
        if (ok) _snprintf(out, cap, "ok");
        else _snprintf(out, cap, "ERR: %s", err[0] ? err : "发送音频失败");
        return 1;
    }
    if (!strcmp(cmd, "call.poll")) {
        DuplexEvent ev;
        memset(&ev, 0, sizeof(ev));
        int r = DuplexPoll(&ev);
        cJSON* o = cJSON_CreateObject();
        cJSON_AddNumberToObject(o, "type", r > 0 ? ev.type : 0);
        cJSON_AddBoolToObject(o, "final", ev.is_final != 0);
        cJSON_AddStringToObject(o, "text", (r > 0 && ev.text[0]) ? ev.text : "");
        cJSON_AddBoolToObject(o, "ended", r < 0);
        if (r > 0 && ev.type == DUPLEX_AUDIO && ev.data && ev.len > 0) {
            char* b64 = B64EncAlloc(ev.data, ev.len);
            if (b64) { cJSON_AddStringToObject(o, "audio", b64); free(b64); }
        }
        free(ev.data);
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "call.commitAudio")) {
        char err[512] = "";
        int ok = DuplexCommitAudio(err, sizeof(err));
        _snprintf(out, cap, "%s", ok ? "ok" : (err[0] ? err : "提交音频失败"));
        return 1;
    }
    if (!strcmp(cmd, "call.response")) {
        char err[512] = "";
        int ok = DuplexRequestResponse(err, sizeof(err));
        _snprintf(out, cap, "%s", ok ? "ok" : (err[0] ? err : "请求回复失败"));
        return 1;
    }
    if (!strcmp(cmd, "call.commit")) {
        char err[512] = "";
        int ok = DuplexCommitText(a1 ? a1 : "", err, sizeof(err));
        if (ok) _snprintf(out, cap, "ok");
        else _snprintf(out, cap, "ERR: %s", err[0] ? err : "发送文本失败");
        return 1;
    }
    if (!strcmp(cmd, "call.toolResult")) {
        cJSON* o = cJSON_Parse(a1 ? a1 : "");
        const char* cid = o ? (cJSON_GetObjectItem(o, "call_id") && cJSON_IsString(cJSON_GetObjectItem(o, "call_id")) ? cJSON_GetObjectItem(o, "call_id")->valuestring : "") : "";
        cJSON* rj = o ? cJSON_GetObjectItem(o, "result") : NULL;
        const char* res = (rj && cJSON_IsString(rj) && rj->valuestring) ? rj->valuestring : "";
        char err[512] = "";
        int ok = DuplexToolResult(cid ? cid : "", res ? res : "", err, sizeof(err));
        if (o) cJSON_Delete(o);
        _snprintf(out, cap, "%s", ok ? "ok" : (err[0] ? err : "回传工具结果失败"));
        return 1;
    }
    if (!strcmp(cmd, "call.cancel")) {
        char err[512] = "";
        int ok = DuplexCancelResponse(err, sizeof(err));
        _snprintf(out, cap, "%s", ok ? "ok" : (err[0] ? err : "取消回复失败"));
        return 1;
    }
    if (!strcmp(cmd, "call.stop")) {
        DuplexStop();
        _snprintf(out, cap, "ok");
        return 1;
    }
    if (!strcmp(cmd, "asr.rt.start")) {
        AsrLockInit();
        if (g_asrOn) { AsrRtStop(); g_asrOn = 0; }
        char key[256] = "";
        AiGetSecret("doubao_api_key", key, sizeof(key));
        if (!key[0]) { _snprintf(out, cap, "ERR: 未配置豆包 API Key（流式识别需要新版 API Key）"); return 1; }
        EnterCriticalSection(&g_asrLock);
        g_asrText[0] = 0; g_asrErr[0] = 0; g_asrFinal = 0;
        LeaveCriticalSection(&g_asrLock);
        char err[512] = "";
        int ok = AsrRtStart(key, (a1 && a1[0]) ? a1 : "seed-asr-realtime-2.0", 700, AsrLiveCb, NULL, err, sizeof(err));
        if (ok) { g_asrOn = 1; _snprintf(out, cap, "ok"); }
        else _snprintf(out, cap, "ERR: %s", err[0] ? err : "流式识别启动失败");
        return 1;
    }
    if (!strcmp(cmd, "asr.rt.append")) {
        if (!g_asrOn) { _snprintf(out, cap, "ERR: 流式识别未启动"); return 1; }
        int len = (int)strlen(a1 ? a1 : "");
        unsigned char* buf = (unsigned char*)malloc(len + 64);
        int n = buf ? B64Decode(a1, buf, len + 64) : 0;
        char err[512] = "";
        int ok = (n > 0) ? AsrRtAppend(buf, n, err, sizeof(err)) : 0;
        free(buf);
        if (!ok) { _snprintf(out, cap, "ERR: %s", err[0] ? err : "音频追加失败"); }
        else _snprintf(out, cap, "ok");
        return 1;
    }
    if (!strcmp(cmd, "asr.rt.poll")) {
        char text[16384] = "", err[512] = "";
        int fin = 0;
        if (g_asrLockInit) {
            EnterCriticalSection(&g_asrLock);
            _snprintf(text, sizeof(text), "%s", g_asrText);
            _snprintf(err, sizeof(err), "%s", g_asrErr);
            fin = g_asrFinal;
            LeaveCriticalSection(&g_asrLock);
        }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "on", g_asrOn != 0);
        cJSON_AddBoolToObject(o, "final", fin != 0);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddStringToObject(o, "error", err);
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "asr.rt.stop")) {
        AsrRtStop();
        g_asrOn = 0;
        char text[16384] = "", err[512] = "";
        if (g_asrLockInit) {
            EnterCriticalSection(&g_asrLock);
            _snprintf(text, sizeof(text), "%s", g_asrText);
            _snprintf(err, sizeof(err), "%s", g_asrErr);
            LeaveCriticalSection(&g_asrLock);
        }
        cJSON* o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "on", 0);
        cJSON_AddBoolToObject(o, "final", 1);
        cJSON_AddStringToObject(o, "text", text);
        cJSON_AddStringToObject(o, "error", err);
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "asr")) {
        char* tr = (char*)malloc(8192);
        char err[512] = {0};
        if (tr && AiAsr(a1 ? a1 : "", tr, 8192, err, sizeof(err))) {
            _snprintf(out, cap, "%s", tr);
        } else {
            _snprintf(out, cap, "ERR: %s", err[0] ? err : "ASR 失败");
        }
        free(tr);
        return 1;
    }
    if (!strcmp(cmd, "voice_text")) {
        char err[256] = {0};
        AiChatLog("user", a1 ? a1 : "", "voice");
        if (!AiTurn(a1 ? a1 : "", out, cap, err, sizeof(err)))
            AssistantReply(a1 ? a1 : "", out, cap);
        AiChatLog("assistant", out, "voice");
        return 1;
    }
    if (!strcmp(cmd, "history")) {
        char* js = AiChatHistoryJson(40);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "proactive")) {
        char* js = XzProactive();
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "settings")) {
        char* js = AiSettingsJson();
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        return 1;
    }
    if (!strcmp(cmd, "setkey")) {
        if (!XzRoleIsAdmin()) {
            Audit(g_user, "RBAC_DENIED", "setkey", a1 ? a1 : "", g_role);
            _snprintf(out, cap, "ERR: 权限不足：仅管理员可修改系统设置");
            return 1;
        }
        if (!(a1 && a1[0])) { _snprintf(out, cap, "ERR: 缺少设置项"); return 1; }
        if (!AiSetSetting(a1, a2 ? a2 : "")) {
            _snprintf(out, cap, "ERR: 设置项 %s 写入失败", a1);
            return 1;
        }
        /* 仅记录设置项名称，不记录密钥/令牌明文 */
        Audit(g_user, "SETTINGS_UPDATED", "setting", a1, "设置保存");
        _snprintf(out, cap, "ok");
        return 1;
    }
    return 0;
}
