/* ================= 智能虚拟人像 + 对话助手 ================= */
#include "tts.h"
#define IDC_CHAT_INPUT 1031
#define IDC_CHAT_SEND  1032
#define IDC_CHAT_MIC   1033

static HWND g_assist = NULL, g_chatInput = NULL, g_chatSend = NULL, g_chatMic = NULL;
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
static RECT g_quick[4];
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
    DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
    char res[4096]; int ok = RunAgent(code, input ? input : "", case_id ? case_id : "", id, res, sizeof(res));
    if (ok) { const char* ups[2] = { res, id }; DbRun("UPDATE agent_tasks SET status='SUCCEEDED', output=? WHERE id=?", ups, 2); }
    _snprintf(out, cap, "%s Agent 已完成分析：\n%s", AgentDisplayName(code), ok ? res : "执行失败，请检查参数。");
    Audit(g_user, "ASSISTANT_AGENT", "agent_task", id, code);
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
            while (*p == ':' || *p == '：' || *p == ' ' || *p == '\t') p++;
            _snprintf(title, sizeof(title), "%s", p);
            char* e = title + strlen(title); while (e > title && (e[-1] == '。' || e[-1] == ' ' || e[-1] == '\n')) *--e = 0;
        }
        if (!title[0]) {
            _snprintf(out, cap, "请告诉我案件标题，例如：新建案件 某小区入室盗窃案。");
        } else {
            char type[32] = "OTHER";
            if (strstr(title, "盗") || strstr(title, "偷")) _snprintf(type, 32, "THEFT");
            else if (strstr(title, "诈") || strstr(title, "骗")) _snprintf(type, 32, "FRAUD");
            else if (strstr(title, "抢")) _snprintf(type, 32, "ROBBERY");
            else if (strstr(title, "伤") || strstr(title, "打")) _snprintf(type, 32, "ASSAULT");
            else if (strstr(title, "死亡") || strstr(title, "尸")) _snprintf(type, 32, "HOMICIDE");
            char id[64], no[64], at[32]; NewId("case", id, sizeof(id)); NowStr(at, sizeof(at));
            time_t t = time(NULL); struct tm tmv; localtime_s(&tmv, &t);
            int count = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
            _snprintf(no, sizeof(no), "A%04d-%05d", tmv.tm_year + 1900, count + 1);
            const char* sev = (strstr(title, "死亡") || strstr(title, "枪") || strstr(title, "爆炸")) ? "CRITICAL" : (strstr(title, "伤") || strstr(title, "抢") || strstr(title, "万")) ? "HIGH" : "NORMAL";
            const char* ps[10] = { id, no, type, title, "ACCEPTED", sev, "org_team1", g_user, "由智能助手登记", at };
            if (DbRun("INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,created_at) VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10)) {
                Audit(g_user, "CASE_CREATED_BY_ASSISTANT", "case", id, no);
                _snprintf(out, cap, "已为你登记案件：\n案号：%s\n标题：%s\n类型：%s · 等级：%s\n\n下一步可以说：运行受立案 Agent、查看证据缺口、起草立案决定书。", no, title, type, sev);
            } else _snprintf(out, cap, "案件登记失败，请检查数据库。");
        }
    } else if (strstr(text, "超期") || strstr(text, "期限") || strstr(text, "预警")) {
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        ReplyApp(out, cap, "期限状态：未结 %d 项，其中已超期 %d 项。\n", open, overdue);
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT node_type,case_id,due_at FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime') ORDER BY due_at LIMIT 5", -1, &st, NULL);
        while (S.step(st) == SQLITE_ROW) {
            ReplyApp(out, cap, "· %s · 案件 %s · 到期 %s\n", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        }
        S.finalize(st);
        if (overdue == 0) ReplyApp(out, cap, "目前没有超期节点。建议继续保持 T-72/24/12/4h 预警。");
    } else if (strstr(text, "案件") && (strstr(text, "多少") || strstr(text, "统计") || strstr(text, "列表") || strstr(text, "查看"))) {
        int total = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int filed = DbInt("SELECT COUNT(*) FROM cases WHERE status NOT IN ('ACCEPTED','NOT_FILED')", NULL, 0);
        ReplyApp(out, cap, "案件总数 %d，已进入办案流程 %d。最近案件：\n", total, filed);
        sqlite3_stmt* st = NULL;
        S.prepare_v2(g_db, "SELECT case_no,title,status FROM cases ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "· %s · %s · %s\n", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2));
        S.finalize(st);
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
        sqlite3_stmt* st = NULL; S.prepare_v2(g_db, "SELECT name,tags FROM persons ORDER BY created_at DESC LIMIT 6", -1, &st, NULL);
        while (S.step(st) == SQLITE_ROW) ReplyApp(out, cap, "· %s %s\n", S.column_text(st, 0), S.column_text(st, 1));
        S.finalize(st);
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
static void SendChat(void) {
    if (!g_chatInput) return;
    wchar_t text[2048]; GetWindowTextW(g_chatInput, text, 2048);
    if (!text[0]) return;
    AddMsg(1, text);
    SetWindowTextW(g_chatInput, L"");
    wcsncpy(g_pending, text, 2047); g_pending[2047] = 0;
    g_pendingAt = GetTickCount() + 450;
    g_mood = 2;
    InvalidateRect(g_assist, NULL, FALSE);
}
static void QuickAction(int i) {
    const wchar_t* q[] = {L"查看超期期限", L"帮我分析最新案件", L"新建案件 ", L"运行受立案 Agent"};
    if (i < 0 || i > 3) return;
    SetWindowTextW(g_chatInput, q[i]);
    SendChat();
}
static void ChatEditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    if (m == WM_KEYDOWN && w == VK_RETURN) { SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(IDC_CHAT_SEND, BN_CLICKED), 0); return; }
    DefSubclassProc(h, m, w, l);
}
static void AssistantDrawAvatar(HDC dc, RECT panel, int tick) {
    RECT sh = {panel.left + 2, panel.top + 3, panel.right + 2, panel.bottom + 3};
    FillRound(dc, sh, 20, RGB(232,237,246));
    FillRound(dc, panel, 20, RGB(255,255,255));
    FrameRound(dc, panel, 20, C_LINE);
    RECT inner = {panel.left + 1, panel.top + 1, panel.right - 1, panel.top + 230};
    GradRound(dc, inner, 20, RGB(240,247,255), RGB(248,244,255), 1);
    int cx = (panel.left + panel.right) / 2;
    int cy = panel.top + 128 + (int)(sin(tick * 0.06) * 1.5);
    Glow(dc, cx, cy, 92, C_CYAN);
    /* halo rings */
    HPEN ring1 = CreatePen(PS_SOLID, 1, RGB(170,210,255)); HGDIOBJ op = SelectObject(dc, ring1);
    for (int i = 0; i < 3; i++) {
        int r = 78 + i * 14;
        Arc(dc, cx - r, cy - r, cx + r, cy + r, cx - r, cy, cx + r, cy);
    }
    SelectObject(dc, op); DeleteObject(ring1);
    /* body */
    HBRUSH suit = CreateSolidBrush(RGB(37,60,100));
    Ellipse(dc, cx - 78, cy + 64, cx + 78, cy + 190); DeleteObject(suit);
    HBRUSH shirt = CreateSolidBrush(RGB(244,248,255));
    POINT shirtP[3] = {{cx - 20, cy + 64}, {cx + 20, cy + 64}, {cx, cy + 120}};
    HGDIOBJ ob = SelectObject(dc, shirt); Polygon(dc, shirtP, 3); DeleteObject(shirt);
    HPEN tiePen = CreatePen(PS_SOLID, 2, C_BLUE); SelectObject(dc, tiePen);
    MoveToEx(dc, cx, cy + 84, NULL); LineTo(dc, cx - 8, cy + 110); LineTo(dc, cx, cy + 138); LineTo(dc, cx + 8, cy + 110); LineTo(dc, cx, cy + 84);
    SelectObject(dc, op); DeleteObject(tiePen);
    HBRUSH badge = CreateSolidBrush(C_AMBER); Ellipse(dc, cx - 58, cy + 118, cx - 46, cy + 130); DeleteObject(badge);
    /* neck */
    HBRUSH skin = CreateSolidBrush(RGB(255,224,202));
    Rectangle(dc, cx - 14, cy + 40, cx + 14, cy + 72); DeleteObject(skin);
    /* head */
    skin = CreateSolidBrush(RGB(255,228,208));
    Ellipse(dc, cx - 46, cy - 58, cx + 46, cy + 52); DeleteObject(skin);
    HPEN face = CreatePen(PS_SOLID, 1, RGB(224,180,160)); SelectObject(dc, face);
    Ellipse(dc, cx - 46, cy - 58, cx + 46, cy + 52);
    /* ears */
    Ellipse(dc, cx - 52, cy - 12, cx - 42, cy + 10); Ellipse(dc, cx + 42, cy - 12, cx + 52, cy + 10);
    /* hair */
    HBRUSH hair = CreateSolidBrush(RGB(30,42,68));
    Arc(dc, cx - 50, cy - 66, cx + 50, cy + 26, cx - 50, cy - 10, cx + 50, cy - 10);
    SelectObject(dc, hair);
    POINT hairL[3] = {{cx - 48, cy - 24}, {cx - 40, cy - 58}, {cx - 18, cy - 54}}; Polygon(dc, hairL, 3);
    POINT hairR[3] = {{cx + 48, cy - 24}, {cx + 40, cy - 58}, {cx + 18, cy - 54}}; Polygon(dc, hairR, 3);
    DeleteObject(hair);
    SelectObject(dc, op); DeleteObject(face);
    /* eyes */
    int blink = g_blink;
    int eyeW = g_mood == 1 ? 13 : 11, eyeH = blink ? 1 : (g_mood == 1 ? 10 : 8);
    HBRUSH white = CreateSolidBrush(RGB(255,255,255));
    Ellipse(dc, cx - 26 - eyeW / 2, cy - 18 - eyeH / 2, cx - 26 + eyeW / 2, cy - 18 + eyeH / 2);
    Ellipse(dc, cx + 26 - eyeW / 2, cy - 18 - eyeH / 2, cx + 26 + eyeW / 2, cy - 18 + eyeH / 2);
    DeleteObject(white);
    if (!blink) {
        HBRUSH pupil = CreateSolidBrush(RGB(26,54,100));
        int px = g_eyeDx / 3, py = g_eyeDy / 3; if (px > 3) px = 3; if (px < -3) px = -3; if (py > 2) py = 2; if (py < -2) py = -2;
        Ellipse(dc, cx - 29 + px, cy - 21 + py, cx - 23 + px, cy - 15 + py);
        Ellipse(dc, cx + 23 + px, cy - 21 + py, cx + 29 + px, cy - 15 + py);
        DeleteObject(pupil);
    }
    /* eyebrows */
    HPEN brow = CreatePen(PS_SOLID, 2, RGB(52,70,100)); SelectObject(dc, brow);
    if (g_mood == 5) {
        MoveToEx(dc, cx - 36, cy - 34, NULL); LineTo(dc, cx - 18, cy - 30);
        MoveToEx(dc, cx + 36, cy - 34, NULL); LineTo(dc, cx + 18, cy - 30);
    } else if (g_mood == 1) {
        MoveToEx(dc, cx - 36, cy - 36, NULL); LineTo(dc, cx - 18, cy - 34);
        MoveToEx(dc, cx + 36, cy - 36, NULL); LineTo(dc, cx + 18, cy - 34);
    } else {
        MoveToEx(dc, cx - 36, cy - 32, NULL); LineTo(dc, cx - 18, cy - 34);
        MoveToEx(dc, cx + 36, cy - 32, NULL); LineTo(dc, cx + 18, cy - 34);
    }
    SelectObject(dc, op); DeleteObject(brow);
    /* nose */
    HPEN np = CreatePen(PS_SOLID, 1, RGB(220,160,140)); SelectObject(dc, np);
    MoveToEx(dc, cx, cy - 6, NULL); LineTo(dc, cx - 3, cy + 8); LineTo(dc, cx + 4, cy + 9);
    SelectObject(dc, op); DeleteObject(np);
    /* mouth */
    HBRUSH lip = CreateSolidBrush(RGB(190,60,80));
    if (g_mood == 3) {
        int open = 4 + (tick / 3) % 5;
        Ellipse(dc, cx - 12, cy + 22, cx + 12, cy + 22 + open + 4);
    } else if (g_mood == 4) {
        Arc(dc, cx - 16, cy + 14, cx + 16, cy + 36, cx - 16, cy + 24, cx + 16, cy + 24);
    } else if (g_mood == 5) {
        MoveToEx(dc, cx - 10, cy + 27, NULL); LineTo(dc, cx + 10, cy + 27);
    } else {
        Arc(dc, cx - 14, cy + 16, cx + 14, cy + 34, cx - 14, cy + 25, cx + 14, cy + 25);
    }
    DeleteObject(lip);
    /* status */
    const wchar_t* st = g_mood == 2 ? L"正在思考…" : g_mood == 3 ? L"正在回答…" : g_mood == 1 ? L"我在听…" : L"在线 · 随时待命";
    RECT sr = {panel.left + 16, panel.top + 238, panel.right - 16, panel.top + 264};
    TextC(dc, st, sr, g_fontBtn, g_mood == 2 ? C_AMBER : C_BLUE, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    RECT tr = {panel.left + 18, panel.top + 266, panel.right - 18, panel.top + 300};
    TextC(dc, L"我是犀照 · 可对话、可执行、全程留痕", tr, g_fontSub, C_DIM, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    /* quick chips */
    const wchar_t* q[] = {L"查看超期期限", L"全案分析", L"新建案件", L"运行受立案"};
    int bw = (panel.right - panel.left - 36 - 8) / 2, bh = 30;
    for (int i = 0; i < 4; i++) {
        int col = i % 2, row = i / 2;
        RECT qr = {panel.left + 18 + col * (bw + 8), panel.top + 312 + row * 38, panel.left + 18 + col * (bw + 8) + bw, panel.top + 312 + row * 38 + bh};
        g_quick[i] = qr;
        FillRound(dc, qr, 10, RGB(247,250,255)); FrameRound(dc, qr, 10, RGB(214,226,255));
        TextC(dc, q[i], qr, g_fontSub, C_BLUE, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}
static void AssistantDrawChat(HDC dc, RECT panel) {
    RECT sh = {panel.left + 2, panel.top + 3, panel.right + 2, panel.bottom + 3};
    FillRound(dc, sh, 20, RGB(232,237,246));
    FillRound(dc, panel, 20, RGB(255,255,255));
    FrameRound(dc, panel, 20, C_LINE);
    RECT hdr = {panel.left + 18, panel.top + 10, panel.right - 18, panel.top + 38};
    TextC(dc, L"与犀照对话", hdr, g_fontBtn, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT pill = {panel.right - 190, panel.top + 12, panel.right - 18, panel.top + 36};
    FillRound(dc, pill, 12, RGB(240,247,255)); FrameRound(dc, pill, 12, RGB(214,226,255));
    TextC(dc, L"本地数据 · 规则引擎", pill, g_fontSub, C_BLUE, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    RECT area = {panel.left + 14, panel.top + 46, panel.right - 14, panel.bottom - 74};
    int maxW = (panel.right - panel.left) * 72 / 100;
    int total = 0;
    for (int i = 0; i < g_msgCount; i++) {
        RECT m = {0, 0, maxW, 0};
        HGDIOBJ of = SelectObject(dc, g_fontSub);
        DrawTextW(dc, g_msgs[i], -1, &m, DT_CALCRECT | DT_WORDBREAK);
        SelectObject(dc, of);
        total += (m.bottom - m.top) + 22 + 8;
    }
    int y = area.top + 6;
    if (total < area.bottom - area.top) y = area.top + 6; else y = area.bottom - total - 6;
    if (g_chatScroll && total < area.bottom - area.top) g_chatScroll = 0;
    SaveDC(dc); IntersectClipRect(dc, area.left, area.top, area.right, area.bottom);
    for (int i = 0; i < g_msgCount; i++) {
        int user = g_msgRole[i] == 1;
        int x = user ? area.right - maxW - 18 : area.left + 18;
        RECT m = {0, 0, maxW - 24, 0};
        HGDIOBJ of = SelectObject(dc, g_fontSub);
        DrawTextW(dc, g_msgs[i], -1, &m, DT_CALCRECT | DT_WORDBREAK);
        SelectObject(dc, of);
        int th = m.bottom - m.top;
        RECT br = {x, y, x + maxW, y + th + 20};
        if (user) GradRound(dc, br, 14, C_BLUE, C_VIOLET, 0);
        else { FillRound(dc, br, 14, RGB(246,249,255)); FrameRound(dc, br, 14, RGB(224,232,246)); }
        RECT tr = {br.left + 12, br.top + 10, br.right - 12, br.bottom - 10};
        TextC(dc, g_msgs[i], tr, g_fontSub, user ? RGB(255,255,255) : C_TEXT, DT_LEFT | DT_WORDBREAK);
        y = br.bottom + 8;
    }
    RestoreDC(dc, -1);
    /* input separator */
    HPEN pen = CreatePen(PS_SOLID, 1, C_LINE); HGDIOBJ op = SelectObject(dc, pen);
    MoveToEx(dc, panel.left + 18, panel.bottom - 66, NULL); LineTo(dc, panel.right - 18, panel.bottom - 66);
    SelectObject(dc, op); DeleteObject(pen);
}
static LRESULT CALLBACK AssistantProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CREATE) {
        HINSTANCE inst = GetModuleHandleW(NULL);
        g_chatInput = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | ES_LEFT,
            0, 0, 10, 10, h, (HMENU)IDC_CHAT_INPUT, inst, NULL);
        SendMessageW(g_chatInput, WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
        SendMessageW(g_chatInput, EM_SETCUEBANNER, TRUE, (LPARAM)L"对犀照说点什么…");
        SetWindowSubclass(g_chatInput, ChatEditProc, 1, 0);
        g_chatSend = CreateWindowW(L"BUTTON", L"发送", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 10, 10, h, (HMENU)IDC_CHAT_SEND, inst, NULL);
        g_chatMic = CreateWindowW(L"BUTTON", L"语音", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 0, 0, 10, 10, h, (HMENU)IDC_CHAT_MIC, inst, NULL);
        SendMessageW(g_chatSend, WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
        SendMessageW(g_chatMic, WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
        if (g_msgCount == 0) {
            AddMsg(0, L"你好，我是犀照。连接本机案件库后，我可以对话式登记案件、检查证据与期限、运行 18 个 Agent。\n\n直接输入，或点下方快捷指令开始。");
        }
        return 0;
    }
    if (m == WM_SIZE) {
        int ww = LOWORD(l), hh = HIWORD(l);
        int chatX = ww * 42 / 100 + 12;
        int chatW = ww - chatX - 8;
        int ey = hh - 56;
        MoveWindow(g_chatMic, chatX + chatW - 60, ey, 52, 38, TRUE);
        MoveWindow(g_chatSend, chatX + chatW - 148, ey, 80, 38, TRUE);
        MoveWindow(g_chatInput, chatX + 10, ey, chatW - 164, 38, TRUE);
        return 0;
    }
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bm);
        DrawBackground(mem, rc.right, rc.bottom);
        int gap = 14;
        int leftW = (rc.right - 24) * 42 / 100;
        RECT avatar = {8, 8, 8 + leftW, rc.bottom - 78};
        RECT chat = {avatar.right + gap, 8, rc.right - 8, rc.bottom - 8};
        AssistantDrawAvatar(mem, avatar, GetTickCount() / 30);
        AssistantDrawChat(mem, chat);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
        EndPaint(h, &ps); return 0;
    }
    if (m == WM_COMMAND) {
        int id = LOWORD(w);
        if (id == IDC_CHAT_SEND) { SendChat(); return 0; }
        if (id == IDC_CHAT_MIC) {
            AddMsg(0, L"语音输入需要接入 ASR 服务（本机未配置）。你可以直接输入文字，或把设备端转写文本发给我。");
            g_mood = 1; SetTimer(h, 2, 1600, NULL); InvalidateRect(h, NULL, FALSE); return 0;
        }
        return 0;
    }
    if (m == WM_TIMER && w == 2) { KillTimer(h, 2); g_mood = 0; InvalidateRect(h, NULL, FALSE); return 0; }
    if (m == WM_DRAWITEM) { DrawOwnerButton((const DRAWITEMSTRUCT*)l); return TRUE; }
    if (m == WM_MOUSEMOVE) {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        RECT rc; GetClientRect(h, &rc);
        int cx = (rc.right - 24) * 42 / 100 / 2 + 8, cy = 132;
        g_eyeDx = pt.x - cx; g_eyeDy = pt.y - cy;
        return 0;
    }
    if (m == WM_LBUTTONUP) {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        for (int i = 0; i < 4; i++) if (PtInRect(&g_quick[i], pt)) { QuickAction(i); return 0; }
        return 0;
    }
    if (m == WM_CTLCOLOREDIT) { HDC dc = (HDC)w; SetTextColor(dc, C_TEXT); SetBkColor(dc, RGB(255,255,255)); return (LRESULT)g_brushPanel; }
    return DefWindowProcW(h, m, w, l);
}
static void AssistantTick(void) {
    DWORD now = GetTickCount();
    g_blink = (now % 4200 < 130);
    if (g_pendingAt && now >= g_pendingAt) {
        char input[2048]; WideCharToMultiByte(CP_UTF8, 0, g_pending, -1, input, sizeof(input), NULL, NULL);
        char reply[8192]; AssistantReply(input, reply, sizeof(reply));
        wchar_t* wr = (wchar_t*)U82W_Alloc(reply);
        AddMsg(0, wr ? wr : L"处理完成。");
        TtsSpeak(wr ? wr : L"");
        free(wr);
        g_pendingAt = 0; g_mood = 3;
        g_speakUntil = now + 2500 + (DWORD)min((int)strlen(reply) * 35, 6000);
        InvalidateRect(g_assist, NULL, FALSE);
    }
    if (g_mood == 3 && g_speakUntil && now > g_speakUntil) { g_mood = 0; g_speakUntil = 0; }
    if (g_assist && IsWindowVisible(g_assist) && now - g_lastPaint > 60) {
        g_lastPaint = now; InvalidateRect(g_assist, NULL, FALSE);
    }
}
