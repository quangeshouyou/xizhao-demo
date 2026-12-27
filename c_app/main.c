#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commctrl.h>
#include <windowsx.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdarg.h>
#include <winhttp.h>
#include <math.h>
#include "db.h"
#include "agents.h"
#include "tts.h"
#include "avatar.h"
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

/* 由 webui.cpp 导出的网页自动化能力（内网办案系统操作） */
extern int WebNavUtf8(const char* url);
extern int WebEvalJs(const char* js);
extern int WebCdp(const char* method, const char* paramsJson);

extern int WebAppRun(HINSTANCE inst);

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "msimg32.lib")

#define IDC_NAV      1001
#define IDC_LIST     1002
#define IDC_DETAIL   1003
#define IDC_BTN1     1011
#define IDC_BTN2     1012
#define IDC_BTN3     1013
#define IDC_BTN4     1014
#define IDC_BTN5     1015
#define IDC_BTN6     1016
#define IDM_OPEN_DIR 2001
#define IDM_PASSWORD 2002
#define IDM_EXIT     2003
#define IDM_ABOUT    2004
#define IDM_LOGIN    2005

static HWND g_main = NULL, g_nav = NULL, g_list = NULL, g_detail = NULL, g_status = NULL;
static HWND g_side = NULL, g_dash = NULL, g_assist = NULL;
static HWND g_btns[6] = {0};
static HFONT g_font = NULL;
static int g_module = 0;
static char g_user[64] = "admin";
static char g_role[16] = "admin";        /* 当前登录会话角色：admin / operator / viewer */
static char g_display[64] = "系统管理员";
static wchar_t g_actor[64] = L"admin";
/* 真实登录态：仅在 VerifyLogin / DoLogin 成功回调后置位；启动时为未登录 */
static volatile LONG g_logged_in = 0;
static void UILog(const wchar_t* fmt, ...) {
    wchar_t path[MAX_PATH]; if (!g_dataDir[0]) return;
    _snwprintf(path, MAX_PATH, L"%s/ui.log", g_dataDir);
    FILE* f = NULL; _wfopen_s(&f, path, L"a, ccs=UTF-8");
    if (!f) return;
    va_list ap; va_start(ap, fmt); vfwprintf(f, fmt, ap); va_end(ap);
    fwprintf(f, L"\n"); fclose(f);
}

static const wchar_t* MODULES[] = {
    L"智能助手", L"案件", L"人员", L"证据", L"文书", L"期限", L"涉案财物", L"Agent 编排", L"会议 / 审讯", L"审计"
};
static const int MODULE_COUNT = 10;

static const wchar_t* BTN_LABELS[10][6] = {
    {0},
    {L"新建案件", L"查看详情", L"立案", L"侦查", L"移送", L"关闭"},
    {L"新建人员", L"查看关系", 0, 0, 0, 0},
    {L"新建证据", L"提取", L"封存", L"送检", L"告知", L"移送"},
    {L"新建文书", L"提交", L"批准", L"签章", L"送达", 0},
    {L"确认预警", L"完成", 0, 0, 0, 0},
    {L"新建财物", L"保管", L"估价", L"返还", L"移送", L"处置"},
    {L"新建任务", L"运行任务", L"查看建议", L"全案 DAG", 0, 0},
    {L"新建会议", L"导入转写", L"查看纪要", 0, 0, 0},
    {L"校验哈希链", 0, 0, 0, 0, 0}
};

static void ApplyFont(HWND h) { if (g_font) SendMessageW(h, WM_SETFONT, (WPARAM)g_font, TRUE); }

/* 登录失败退避：同一账号连续失败 5 次后延迟 1s/2s/4s/8s（内存记录） */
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

static void Msg(const wchar_t* fmt, ...) {
    wchar_t buf[2048]; va_list ap; va_start(ap, fmt); _vsnwprintf(buf, 2048, fmt, ap); va_end(ap);
    MessageBoxW(g_main ? g_main : NULL, buf, L"犀照", MB_OK | MB_ICONINFORMATION);
}
static void SetDetailText(const char* utf8) {
    wchar_t* w = (wchar_t*)U82W_Alloc(utf8 ? utf8 : "");
    SetWindowTextW(g_detail, w ? w : L"");
    free(w);
}
static void Detail(const wchar_t* fmt, ...) {
    wchar_t buf[8192]; va_list ap; va_start(ap, fmt); _vsnwprintf(buf, 8192, fmt, ap); va_end(ap);
    SetWindowTextW(g_detail, buf);
}
static void DetailAppend(const wchar_t* text) {
    int len = GetWindowTextLengthW(g_detail);
    SendMessageW(g_detail, EM_SETSEL, len, len);
    SendMessageW(g_detail, EM_REPLACESEL, FALSE, (LPARAM)text);
}
static void SetStatusText(const wchar_t* s) { if (g_status) SetWindowTextW(g_status, s); }

static void ListClear(void) {
    int n = ListView_GetItemCount(g_list);
    for (int i = 0; i < n; i++) {
        LVITEMW it = {0}; it.mask = LVIF_PARAM; it.iItem = i;
        if (ListView_GetItem(g_list, &it) && it.lParam) { free((void*)it.lParam); }
    }
    ListView_DeleteAllItems(g_list);
}
static void SetColumns(const wchar_t* names[], const int* widths, int n) {
    while (ListView_DeleteColumn(g_list, 0)) {}
    for (int i = 0; i < n; i++) {
        LVCOLUMNW col = {0}; col.mask = LVCF_TEXT | LVCF_WIDTH | LVCF_SUBITEM;
        col.pszText = (LPWSTR)names[i]; col.cx = widths[i]; col.iSubItem = i;
        ListView_InsertColumn(g_list, i, &col);
    }
}
static void AddRow(const char* cols[], int n, const char* id) {
    LVITEMW it = {0}; it.mask = LVIF_TEXT | LVIF_PARAM; it.iItem = ListView_GetItemCount(g_list);
    wchar_t* w0 = (wchar_t*)U82W_Alloc(cols[0] ? cols[0] : "");
    it.pszText = w0; it.lParam = (LPARAM)_strdup(id ? id : "");
    int idx = ListView_InsertItem(g_list, &it);
    free(w0);
    for (int i = 1; i < n; i++) {
        wchar_t* w = (wchar_t*)U82W_Alloc(cols[i] ? cols[i] : "");
        ListView_SetItemText(g_list, idx, i, w);
        free(w);
    }
}
static char* SelectedId(void) {
    int i = ListView_GetNextItem(g_list, -1, LVNI_SELECTED);
    if (i < 0) return NULL;
    LVITEMW it = {0}; it.mask = LVIF_PARAM; it.iItem = i;
    if (!ListView_GetItem(g_list, &it) || !it.lParam) return NULL;
    return _strdup((const char*)it.lParam);
}
static int SelectedIndex(void) { return ListView_GetNextItem(g_list, -1, LVNI_SELECTED); }

static const int *WidthsFor(int n) {
    static int w1[] = {220, 520, 120};
    static int w3[] = {160, 220, 220};
    static int w8[] = {140, 120, 200, 140, 100, 140, 120, 140};
    if (n == 1) return w1; if (n == 3) return w3; return w8;
}

/* ---------- 通用表单 ---------- */
typedef struct FormCtx {
    const wchar_t** labels;
    wchar_t (*values)[1024];
    int n, multiline;
    HWND edits[8];
    int done, ok;
} FormCtx;

static LRESULT CALLBACK FormProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    FormCtx* c = (FormCtx*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_COMMAND) {
        int id = LOWORD(w);
        if (id == IDOK && c) {
            for (int i = 0; i < c->n; i++) GetWindowTextW(c->edits[i], c->values[i], 1024);
            c->ok = 1; c->done = 1; DestroyWindow(h); return 0;
        }
        if (id == IDCANCEL && c) { c->done = 1; DestroyWindow(h); return 0; }
    }
    if (m == WM_CLOSE) { if (c) c->done = 1; DestroyWindow(h); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static int FormDlg(HWND parent, const wchar_t* title, const wchar_t* labels[], int n, wchar_t values[][1024], int multiline) {
    static int reg = 0;
    if (!reg) {
        WNDCLASSEXW wc = {0}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = FormProc; wc.hInstance = GetModuleHandleW(NULL);
        wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wc.lpszClassName = L"XzForm"; RegisterClassExW(&wc); reg = 1;
    }
    int extra = multiline >= 0 ? 150 : 0;
    int H = 70 + n * 54 + extra + 60;
    HWND h = CreateWindowExW(WS_EX_DLGMODALFRAME, L"XzForm", title, WS_POPUP | WS_CAPTION | WS_SYSMENU,
        CW_USEDEFAULT, CW_USEDEFAULT, 600, H, parent, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    FormCtx c = {0}; c.labels = labels; c.values = values; c.n = n; c.multiline = multiline;
    SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&c);
    int y = 12;
    for (int i = 0; i < n; i++) {
        HWND lb = CreateWindowW(L"STATIC", labels[i], WS_CHILD | WS_VISIBLE, 16, y, 560, 18, h, NULL, NULL, NULL);
        ApplyFont(lb);
        int eh = (i == multiline) ? 130 : 26;
        DWORD style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL;
        if (i == multiline) style = WS_CHILD | WS_VISIBLE | WS_BORDER | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | WS_VSCROLL;
        HWND e = CreateWindowW(L"EDIT", values[i], style, 16, y + 20, 560, eh, h, (HMENU)(INT_PTR)(2000 + i), NULL, NULL);
        ApplyFont(e);
        if (!values[i][0] && i == 0) SetFocus(e);
        c.edits[i] = e;
        y += 54 + (i == multiline ? 120 : 0);
    }
    HWND ok = CreateWindowW(L"BUTTON", L"确定", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 380, H - 62, 90, 30, h, (HMENU)IDOK, NULL, NULL);
    HWND cancel = CreateWindowW(L"BUTTON", L"取消", WS_CHILD | WS_VISIBLE, 478, H - 62, 90, 30, h, (HMENU)IDCANCEL, NULL, NULL);
    ApplyFont(ok); ApplyFont(cancel);
    RECT pr; GetWindowRect(parent, &pr);
    SetWindowPos(h, NULL, pr.left + 120, pr.top + 90, 600, H, SWP_NOZORDER);
    EnableWindow(parent, FALSE);
    ShowWindow(h, SW_SHOW); UpdateWindow(h);
    MSG msg;
    while (!c.done && GetMessageW(&msg, NULL, 0, 0)) {
        if (!IsDialogMessageW(h, &msg)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    }
    EnableWindow(parent, TRUE); SetActiveWindow(parent);
    return c.ok;
}

/* ---------- 查询/刷新 ---------- */
static void LoadDashboard(void) {
    const wchar_t* cols[] = {L"指标", L"值"};
    SetColumns(cols, WidthsFor(1), 2);
    int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
    int filed = DbInt("SELECT COUNT(*) FROM cases WHERE status NOT IN ('ACCEPTED','NOT_FILED')", NULL, 0);
    int evidence = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
    int docs = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
    int props = DbInt("SELECT COUNT(*) FROM properties", NULL, 0);
    int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
    int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
    char a[32], b[32], c2[32], d[32], e[32], f[32], gg[32];
    sprintf(a, "%d", cases); sprintf(b, "%d", filed); sprintf(c2, "%d", evidence); sprintf(d, "%d", docs);
    sprintf(e, "%d", props); sprintf(f, "%d", open); sprintf(gg, "%d", overdue);
    const char* r1[] = {"案件总数", a}; (void)r1;
    struct { const char* k; const char* v; } rows[] = {
        {"案件总数", a}, {"已立案", b}, {"证据", c2}, {"文书", d}, {"涉案财物", e}, {"未结期限", f}, {"超期期限", gg}
    };
    for (int i = 0; i < 7; i++) { const char* cols2[2] = {rows[i].k, rows[i].v}; AddRow(cols2, 2, rows[i].k); }
    Detail(L"犀照 · 刑侦全流程 AI 办案中枢（纯 C 原生程序）\n\n"
           L"安全与合规：\n"
           L"· 案件数据仅保存在本机 data 目录；\n"
           L"· 所有写操作写入 SHA-256 审计哈希链；\n"
           L"· AI/规则建议仅供参考，签发、审批、冻结、移送、删除必须人工确认；\n"
           L"· 不输出有罪/无罪/说谎结论；无来源不给结论。\n\n"
           L"双击左侧模块查看；顶部按钮执行当前模块操作。");
}
static void LoadCases(void) {
    const wchar_t* cols[] = {L"案号", L"标题", L"类型", L"状态", L"严重程度", L"负责人", L"创建时间"};
    SetColumns(cols, WidthsFor(8), 7);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,case_no,title,type,status,severity,owner,created_at FROM cases ORDER BY created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[7];
        for (int i = 0; i < 7; i++) c[i] = (const char*)S.column_text(st, i + 1);
        AddRow(c, 7, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"案件管理：新建 → 查看详情 → 立案 → 侦查 → 移送 → 关闭。\n立案需先存在已批准的《立案决定书》；移送需起诉意见书、证据目录与移送清单。");
}
static void LoadPersons(void) {
    const wchar_t* cols[] = {L"姓名", L"性别", L"证件号", L"标签", L"创建时间"};
    SetColumns(cols, WidthsFor(8), 5);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,name,gender,id_no,tags,created_at FROM persons ORDER BY created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        char masked[64] = "未登记";
        const char* enc = (const char*)S.column_text(st, 3);
        if (enc && *enc) _snprintf(masked, sizeof(masked), "已加密（DPAPI）");
        const char* c[5] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), masked, (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5) };
        AddRow(c, 5, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"人员：证件号使用 Windows DPAPI 加密存储；关系视图显示案件关联人员。");
}
static void LoadEvidence(void) {
    const wchar_t* cols[] = {L"编号", L"案件", L"类型", L"状态", L"来源", L"哈希", L"描述"};
    SetColumns(cols, WidthsFor(8), 7);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT e.id,e.code,e.case_id,e.type,e.status,e.source,e.hash,e.description FROM evidence e ORDER BY e.collected_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[7] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5), (const char*)S.column_text(st, 6), (const char*)S.column_text(st, 7) };
        AddRow(c, 7, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"证据生命周期：发现→提取→封存→送检→告知→移送→归档。\n封存必须有 SHA-256 与保管记录；送检需文书；告知需回证；移送前需目录校验。");
}
static void LoadDocuments(void) {
    const wchar_t* cols[] = {L"标题", L"类型", L"案件", L"状态", L"版本", L"创建时间"};
    SetColumns(cols, WidthsFor(8), 6);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,title,type,case_id,status,version,created_at FROM documents ORDER BY created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[6] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5), (const char*)S.column_text(st, 6) };
        AddRow(c, 6, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"文书：草稿→提交→批准→签章→送达。签章记录内容 SHA-256；AI 仅生成草稿，不签发。");
}
static void LoadDeadlines(void) {
    const wchar_t* cols[] = {L"节点", L"案件", L"到期", L"状态", L"法律依据"};
    SetColumns(cols, WidthsFor(8), 5);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,node_type,case_id,due_at,status,legal_basis FROM deadlines ORDER BY due_at", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[5] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5) };
        AddRow(c, 5, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"期限：T-72/24/12/4h 分级；超期应触发督察事件，不允许静默。");
}
static void LoadProperties(void) {
    const wchar_t* cols[] = {L"编号", L"名称", L"案件", L"状态", L"价值", L"类别"};
    SetColumns(cols, WidthsFor(8), 6);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,code,name,case_id,status,value,category FROM properties ORDER BY created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[6] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5), (const char*)S.column_text(st, 6) };
        AddRow(c, 6, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"涉案财物：一物一码；扣押→保管→估价→返还/移送/处置，全程留痕。");
}
static void LoadAgents(void) {
    const wchar_t* cols[] = {L"Agent", L"名称", L"状态", L"案件", L"优先级", L"创建时间"};
    SetColumns(cols, WidthsFor(8), 6);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT t.id,t.agent_code,a.name,t.status,t.case_id,t.priority,t.created_at FROM agent_tasks t LEFT JOIN agents a ON a.code=t.agent_code ORDER BY t.created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[6] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5), (const char*)S.column_text(st, 6) };
        AddRow(c, 6, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    int defs = DbInt("SELECT COUNT(*) FROM agents", NULL, 0);
    Detail(L"Agent 编排：18 个 Agent 已注册。新建任务（代码见下）→ 运行 → 查看建议。\n"
           L"intake / filing / intelligence / portrait / scene / reconstruction / video / cyber / interrogation / evidence / finance / property / deadline / document / dossier / supervision / command / training\n"
           L"所有建议均进入人工确认，不自动执行签发/冻结/移送/删除。");
    wchar_t buf[128]; _snwprintf(buf, 128, L"\n注册 Agent 数：%d", defs); DetailAppend(buf);
}
static void LoadMeetings(void) {
    const wchar_t* cols[] = {L"标题", L"类型", L"案件", L"状态", L"创建时间"};
    SetColumns(cols, WidthsFor(8), 5);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT id,title,kind,case_id,status,created_at FROM meetings ORDER BY created_at DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        const char* c[5] = { (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), (const char*)S.column_text(st, 5) };
        AddRow(c, 5, (const char*)S.column_text(st, 0));
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"会议/审讯：新建 → 导入转写（每行“说话人: 内容”或“[时间] 说话人: 内容”）→ 自动生成纪要（规则算法，真实文本）。");
}
static void LoadAudit(void) {
    const wchar_t* cols[] = {L"Seq", L"时间", L"操作者", L"动作", L"资源", L"Hash"};
    SetColumns(cols, WidthsFor(8), 6);
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT seq,at,actor,action,resource,hash FROM audit_events ORDER BY seq DESC", -1, &st, NULL);
    while (st && S.step(st) == SQLITE_ROW) {
        char seq[32]; _snprintf(seq, sizeof(seq), "%d", S.column_int(st, 0));
        const char* h = (const char*)S.column_text(st, 5);
        char hs[24]; _snprintf(hs, sizeof(hs), "%.16s…", h ? h : "");
        const char* c[6] = { seq, (const char*)S.column_text(st, 1), (const char*)S.column_text(st, 2), (const char*)S.column_text(st, 3), (const char*)S.column_text(st, 4), hs };
        AddRow(c, 6, seq);
    }
    S.finalize(st);
    DbUnlock();
    Detail(L"审计：追加写、SHA-256 哈希链、不可篡改。点击“校验哈希链”验证完整性。");
}

static void Refresh(void) {
    if (g_module == 0) { if (g_dash) InvalidateRect(g_dash, NULL, FALSE); return; }
    ListClear();
    switch (g_module) {
        case 0: LoadDashboard(); break;
        case 1: LoadCases(); break;
        case 2: LoadPersons(); break;
        case 3: LoadEvidence(); break;
        case 4: LoadDocuments(); break;
        case 5: LoadDeadlines(); break;
        case 6: LoadProperties(); break;
        case 7: LoadAgents(); break;
        case 8: LoadMeetings(); break;
        case 9: LoadAudit(); break;
    }
}
static void UpdateModuleButtons(void) {
    for (int i = 0; i < 6; i++) {
        const wchar_t* t = BTN_LABELS[g_module][i];
        if (t) { SetWindowTextW(g_btns[i], t); ShowWindow(g_btns[i], SW_SHOW); }
        else ShowWindow(g_btns[i], SW_HIDE);
    }
}
static void SelectModule(int m) {
    g_module = m;
    UpdateModuleButtons();
    if (g_assist) ShowWindow(g_assist, m == 0 ? SW_SHOW : SW_HIDE);
    if (g_dash) ShowWindow(g_dash, SW_HIDE);
    if (g_list) ShowWindow(g_list, m == 0 ? SW_HIDE : SW_SHOW);
    if (g_detail) ShowWindow(g_detail, m == 0 ? SW_HIDE : SW_SHOW);
    if (g_side) InvalidateRect(g_side, NULL, FALSE);
    wchar_t st[128]; _snwprintf(st, 128, L"模块：%s", MODULES[m]); SetStatusText(st);
    Refresh();
}

/* ---------- 创建/操作 ---------- */
static int InputOne(const wchar_t* title, const wchar_t* label, wchar_t* out) {
    wchar_t labels[1][64]; wcscpy(labels[0], label);
    const wchar_t* pl[1] = { labels[0] };
    wchar_t values[1][1024] = {0}; wcscpy(values[0], out);
    if (!FormDlg(g_main, title, pl, 1, values, -1)) return 0;
    wcscpy(out, values[0]); return 1;
}

static void CreateCase(void) {
    const wchar_t* labels[] = {L"类型（THEFT/FRAUD/ROBBERY/ASSAULT/HOMICIDE/TRAFFIC/OTHER）", L"标题", L"严重程度（LOW/NORMAL/HIGH/MAJOR/CRITICAL）", L"案情摘要"};
    wchar_t v[4][1024] = {0};
    wcscpy(v[0], L"THEFT"); wcscpy(v[2], L"NORMAL");
    if (!FormDlg(g_main, L"新建案件", labels, 4, v, 3)) return;
    char *type = W2U8_Alloc(v[0]), *title = W2U8_Alloc(v[1]), *sev = W2U8_Alloc(v[2]), *sum = W2U8_Alloc(v[3]);
    if (!title[0]) { Msg(L"标题必填"); goto done; }
    char id[64], no[64], at[32]; NewId("case", id, sizeof(id)); NowStr(at, sizeof(at));
    time_t t = time(NULL); struct tm tmv; localtime_s(&tmv, &t);
    int count = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
    _snprintf(no, sizeof(no), "A%04d-%05d", tmv.tm_year + 1900, count + 1);
    const char* ps[10] = { id, no, type, title, "ACCEPTED", sev, "org_team1", g_user, sum, at };
    if (DbRun("INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,created_at) VALUES(?,?,?,?,?,?,?,?,?,?)", ps, 10)) {
        char d[256]; _snprintf(d, sizeof(d), "{\"caseNo\":\"%s\"}", no);
        Audit(g_user, "CASE_CREATED", "case", id, d);
        Msg(L"案件已创建：%S", no);
        Refresh();
    }
done:
    free(type); free(title); free(sev); free(sum);
}

static void CreatePerson(void) {
    const wchar_t* labels[] = {L"姓名", L"性别（M/F）", L"证件号（DPAPI 加密存储）", L"标签"};
    wchar_t v[4][1024] = {0};
    if (!FormDlg(g_main, L"新建人员", labels, 4, v, -1)) return;
    char *name = W2U8_Alloc(v[0]), *gender = W2U8_Alloc(v[1]), *idno = W2U8_Alloc(v[2]), *tags = W2U8_Alloc(v[3]);
    if (!name[0]) { Msg(L"姓名必填"); goto done; }
    char* enc = idno[0] ? ProtectHex(idno) : _strdup("");
    if (idno[0] && !enc) { Msg(L"证件号加密失败，未创建人员"); goto done; }
    {
        char id[64], at[32]; NewId("person", id, sizeof(id)); NowStr(at, sizeof(at));
        const char* ps[6] = { id, name, gender, enc ? enc : "", tags, at };
        if (DbRun("INSERT INTO persons(id,name,gender,id_no,tags,created_at) VALUES(?,?,?,?,?,?)", ps, 6)) {
            Audit(g_user, "PERSON_CREATED", "person", id, "{\"idNo\":\"encrypted\"}");
            Msg(L"人员已创建"); Refresh();
        }
    }
    free(enc);
done:
    free(name); free(gender); free(idno); free(tags);
}

static void CreateEvidence(void) {
    const wchar_t* labels[] = {L"案件 ID", L"证据编号", L"类型", L"来源", L"SHA-256（封存必需）", L"描述"};
    wchar_t v[6][1024] = {0};
    if (!FormDlg(g_main, L"登记证据", labels, 6, v, 5)) return;
    char *caseid = W2U8_Alloc(v[0]), *code = W2U8_Alloc(v[1]), *type = W2U8_Alloc(v[2]);
    char *src = W2U8_Alloc(v[3]), *hash = W2U8_Alloc(v[4]), *desc = W2U8_Alloc(v[5]);
    if (!caseid[0] || !code[0]) { Msg(L"案件 ID 与证据编号必填"); goto done; }
    if (DbInt("SELECT COUNT(*) FROM cases WHERE id=?", (const char*[]){caseid}, 1) == 0) { Msg(L"案件不存在"); goto done; }
    char id[64], at[32]; NewId("ev", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[9] = { id, caseid, code, type, "DISCOVERED", src, hash, desc, at };
    if (DbRun("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)", ps, 9)) {
        Audit(g_user, "EVIDENCE_CREATED", "evidence", id, code);
        Msg(L"证据已登记"); Refresh();
    }
done:
    free(caseid); free(code); free(type); free(src); free(hash); free(desc);
}

static void CreateDocument(void) {
    const wchar_t* labels[] = {L"案件 ID", L"类型（FILING_DECISION/PROSECUTION_OPINION/EVIDENCE_CATALOG/TRANSFER_LIST 等）", L"标题", L"正文"};
    wchar_t v[4][1024] = {0};
    if (!FormDlg(g_main, L"新建文书草稿", labels, 4, v, 3)) return;
    char *caseid = W2U8_Alloc(v[0]), *type = W2U8_Alloc(v[1]), *title = W2U8_Alloc(v[2]), *content = W2U8_Alloc(v[3]);
    if (!caseid[0] || !type[0] || !title[0]) { Msg(L"案件 ID、类型、标题必填"); goto done; }
    char id[64], at[32]; NewId("doc", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[7] = { id, caseid, type, title, "DRAFT", content, at };
    if (DbRun("INSERT INTO documents(id,case_id,type,title,status,content,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
        Audit(g_user, "DOCUMENT_CREATED", "document", id, type);
        Msg(L"文书草稿已创建"); Refresh();
    }
done:
    free(caseid); free(type); free(title); free(content);
}

static void CreateProperty(void) {
    const wchar_t* labels[] = {L"案件 ID", L"编号", L"名称", L"类别", L"价值（元）"};
    wchar_t v[5][1024] = {0};
    if (!FormDlg(g_main, L"登记涉案财物", labels, 5, v, -1)) return;
    char *caseid = W2U8_Alloc(v[0]), *code = W2U8_Alloc(v[1]), *name = W2U8_Alloc(v[2]), *cat = W2U8_Alloc(v[3]), *val = W2U8_Alloc(v[4]);
    if (!caseid[0] || !code[0]) { Msg(L"案件 ID 与编号必填"); goto done; }
    char id[64], at[32]; NewId("prop", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[8] = { id, caseid, code, name, cat, "SEIZED", val, at };
    if (DbRun("INSERT INTO properties(id,case_id,code,name,category,status,value,created_at) VALUES(?,?,?,?,?,?,?,?)", ps, 8)) {
        Audit(g_user, "PROPERTY_CREATED", "property", id, code);
        Msg(L"财物已登记"); Refresh();
    }
done:
    free(caseid); free(code); free(name); free(cat); free(val);
}

static void CreateMeeting(void) {
    const wchar_t* labels[] = {L"标题", L"案件 ID（可空）", L"类型（MEETING/INTERVIEW）"};
    wchar_t v[3][1024] = {0}; wcscpy(v[2], L"INTERVIEW");
    if (!FormDlg(g_main, L"新建会议/审讯", labels, 3, v, -1)) return;
    char *title = W2U8_Alloc(v[0]), *caseid = W2U8_Alloc(v[1]), *kind = W2U8_Alloc(v[2]);
    if (!title[0]) { Msg(L"标题必填"); goto done; }
    char id[64], at[32]; NewId("meeting", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[6] = { id, title, kind, caseid, "NEW", at };
    if (DbRun("INSERT INTO meetings(id,title,kind,case_id,status,created_at) VALUES(?,?,?,?,?,?)", ps, 6)) {
        Audit(g_user, "MEETING_CREATED", "meeting", id, title);
        Msg(L"会议已创建"); Refresh();
    }
done:
    free(title); free(caseid); free(kind);
}

static void CreateAgentTask(void) {
    const wchar_t* labels[] = {L"Agent 代码（intake/filing/evidence/deadline/document/interrogation...）", L"案件 ID（可空）", L"输入文本"};
    wchar_t v[3][1024] = {0}; wcscpy(v[0], L"intake");
    if (!FormDlg(g_main, L"新建 Agent 任务", labels, 3, v, 2)) return;
    char *code = W2U8_Alloc(v[0]), *caseid = W2U8_Alloc(v[1]), *input = W2U8_Alloc(v[2]);
    if (!code[0]) { Msg(L"Agent 代码必填"); goto done; }
    if (DbInt("SELECT COUNT(*) FROM agents WHERE code=?", (const char*[]){code}, 1) == 0) { Msg(L"未知 Agent 代码"); goto done; }
    char id[64], at[32]; NewId("task", id, sizeof(id)); NowStr(at, sizeof(at));
    const char* ps[7] = { id, code, caseid, input, "QUEUED", "P2", at };
    if (DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7)) {
        Audit(g_user, "AGENT_TASK_CREATED", "agent_task", id, code);
        Msg(L"任务已创建"); Refresh();
    }
done:
    free(code); free(caseid); free(input);
}

static void CreateDag(void) {
    wchar_t caseid[1024] = {0};
    if (!InputOne(L"全案 DAG", L"案件 ID", caseid)) return;
    char* cid = W2U8_Alloc(caseid);
    if (DbInt("SELECT COUNT(*) FROM cases WHERE id=?", (const char*[]){cid}, 1) == 0) { Msg(L"案件不存在"); free(cid); return; }
    const char* codes[] = {"filing","scene","intelligence","evidence","deadline","supervision"};
    char at[32]; NowStr(at, sizeof(at));
    for (int i = 0; i < 6; i++) {
        char id[64]; NewId("task", id, sizeof(id));
        const char* ps[7] = { id, codes[i], cid, "", "QUEUED", "P2", at };
        DbRun("INSERT INTO agent_tasks(id,agent_code,case_id,input,status,priority,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
    }
    Audit(g_user, "AGENT_DAG_CREATED", "case", cid, "CASE_FULL_REVIEW");
    free(cid); Msg(L"已创建 6 个 DAG 任务（需人工逐项运行与确认）"); Refresh();
}

static void UpdateStatus(const char* table, const char* id, const char* status, const char* action, const char* resource) {
    char sql[128]; _snprintf(sql, sizeof(sql), "UPDATE %s SET status=? WHERE id=?", table);
    const char* ps[2] = { status, id };
    if (DbRun(sql, ps, 2)) {
        char d[128]; _snprintf(d, sizeof(d), "{\"status\":\"%s\"}", status);
        Audit(g_user, action, resource, id, d);
        Msg(L"状态已更新：%s", (wchar_t*)U82W_Alloc(status));
        Refresh();
    } else Msg(L"更新失败");
}
static char* Field(const char* table, const char* id, const char* field) {
    char sql[128]; _snprintf(sql, sizeof(sql), "SELECT %s FROM %s WHERE id=?", field, table);
    return DbScalar2(sql, id, NULL);
}

static void RunSelectedTask(void) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择任务"); return; }
    char* code = Field("agent_tasks", id, "agent_code");
    char* cid = Field("agent_tasks", id, "case_id");
    char* input = Field("agent_tasks", id, "input");
    char out[8192]; out[0] = 0;
    int ok = RunAgent(code, input, cid, id, out, sizeof(out));
    if (ok) {
        const char* ps[2] = { out, id };
        if (!DbRun("UPDATE agent_tasks SET status='SUCCEEDED', output=? WHERE id=?", ps, 2)) {
            SetDetailText("Agent 已完成分析，但写入数据库失败。");
            SetStatusText(L"结果写入失败");
        } else {
            SetDetailText(out);
            DetailAppend(L"\n\n（建议已写入数据库；关键动作必须人工确认。）");
            SetStatusText(L"Agent 运行完成");
        }
    } else {
        const char* failMsg = out[0] ? out : "未知 Agent 或参数缺失。";
        const char* fp[2] = { failMsg, id };
        DbRun("UPDATE agent_tasks SET status='FAILED', output=? WHERE id=?", fp, 2);
        SetDetailText(failMsg);
        SetStatusText(L"Agent 运行失败");
    }
    free(id); free(code); free(cid); free(input); Refresh();
}
static void ShowSuggestions(void) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择任务"); return; }
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT type,content,confidence FROM agent_suggestions WHERE task_id=?", -1, &st, NULL);
    if (st) S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
    wchar_t buf[8192] = L""; int n = 0;
    while (st && S.step(st) == SQLITE_ROW) {
        wchar_t* type = (wchar_t*)U82W_Alloc((const char*)S.column_text(st, 0));
        wchar_t* content = (wchar_t*)U82W_Alloc((const char*)S.column_text(st, 1));
        wchar_t* conf = (wchar_t*)U82W_Alloc((const char*)S.column_text(st, 2));
        _snwprintf(buf + wcslen(buf), 8192 - wcslen(buf), L"[%s] 置信度 %s\n%s\n\n", type ? type : L"", conf ? conf : L"", content ? content : L"");
        free(type); free(content); free(conf); n++;
    }
    S.finalize(st);
    DbUnlock();
    if (n == 0) wcscpy(buf, L"暂无建议。请先运行任务。");
    SetWindowTextW(g_detail, buf);
    free(id);
}

static void ImportTranscript(void) {
    char* mid = SelectedId(); if (!mid) { Msg(L"请先选择会议"); return; }
    const wchar_t* labels[] = {L"转写文本（每行：说话人: 内容，或 [时间] 说话人: 内容）"};
    wchar_t v[1][1024] = {0};
    /* 表单只支持 1024，对长文本用专用大编辑：这里循环分段导入 */
    if (!FormDlg(g_main, L"导入转写（单段≤1000字，可多次追加）", labels, 1, v, 0)) { free(mid); return; }
    char* text = W2U8_Alloc(v[0]);
    if (!text) { free(mid); return; }
    char* p = text; char* line = NULL; char* save = NULL;
    int speaker = 0; int count = 0; int decisions = 0, actions = 0;
    char topics[2048] = ""; char decbuf[2048] = ""; char actbuf[2048] = "";
    char at[32]; NowStr(at, sizeof(at));
    for (line = strtok_s(p, "\r\n", &save); line; line = strtok_s(NULL, "\r\n", &save)) {
        while (*line == ' ' || *line == '\t') line++;
        if (!*line) continue;
        char* content = line;
        char* colon = strstr(line, ": "); if (!colon) colon = strstr(line, "：");
        if (colon) { *colon = 0; content = colon + (colon[1] == ' ' ? 2 : 1); }
        char id[64]; NewId("utt", id, sizeof(id));
        char ms[32]; _snprintf(ms, sizeof(ms), "%d", count * 3000);
        char sp[16]; _snprintf(sp, sizeof(sp), "%d", speaker);
        const char* ps[5] = { id, mid, sp, content, ms };
        DbRun("INSERT INTO utterances(id,meeting_id,speaker,text,ms) VALUES(?,?,?,?,?)", ps, 5);
        if (strstr(content, "决定") || strstr(content, "确定") || strstr(content, "同意") || strstr(content, "通过")) {
            decisions++;
            { size_t n = strlen(decbuf); if (n + 2 < sizeof(decbuf)) { _snprintf(decbuf + n, (int)(sizeof(decbuf) - n), "%s；", content); decbuf[sizeof(decbuf) - 1] = 0; } }
        }
        if (strstr(content, "负责") || strstr(content, "完成") || strstr(content, "跟进") || strstr(content, "提交")) {
            actions++;
            { size_t n = strlen(actbuf); if (n + 2 < sizeof(actbuf)) { _snprintf(actbuf + n, (int)(sizeof(actbuf) - n), "%s；", content); actbuf[sizeof(actbuf) - 1] = 0; } }
        }
        if (count < 5) {
            size_t n = strlen(topics);
            if (n + 2 < sizeof(topics)) { _snprintf(topics + n, (int)(sizeof(topics) - n), "%s；", line[0] ? line : "议题"); topics[sizeof(topics) - 1] = 0; }
        }
        count++;
    }
    char overview[512]; _snprintf(overview, sizeof(overview), "共 %d 段转写，检出决定/同意语句 %d 条，待办语句 %d 条。", count, decisions, actions);
    char mid2[64]; NewId("min", mid2, sizeof(mid2));
    const char* ps[7] = { mid2, mid, overview, topics, decbuf, actbuf, at };
    DbRun("INSERT INTO minutes(id,meeting_id,overview,topics,decisions,actions,created_at) VALUES(?,?,?,?,?,?,?)", ps, 7);
    const char* ps2[2] = { "ANALYZED", mid };
    DbRun("UPDATE meetings SET status=? WHERE id=?", ps2, 2);
    Audit(g_user, "MEETING_ANALYZED", "meeting", mid, overview);
    SetDetailText(overview);
    wchar_t w[1024]; _snwprintf(w, 1024, L"\n议题：%S\n决定：%S\n待办：%S", topics, decbuf, actbuf); DetailAppend(w);
    free(mid); free(text); Refresh();
}

static void ViewMeeting(void) {
    char* mid = SelectedId(); if (!mid) { Msg(L"请先选择会议"); return; }
    SetDetailText("");
    sqlite3_stmt* st = NULL;
    DbLock();
    S.prepare_v2(g_db, "SELECT speaker,text FROM utterances WHERE meeting_id=? ORDER BY ms", -1, &st, NULL);
    if (st) S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
    while (st && S.step(st) == SQLITE_ROW) {
        wchar_t buf[2048]; _snwprintf(buf, 2048, L"说话人%d：%S\n", S.column_int(st, 0), S.column_text(st, 1)); DetailAppend(buf);
    }
    S.finalize(st);
    st = NULL;
    S.prepare_v2(g_db, "SELECT overview,topics,decisions,actions FROM minutes WHERE meeting_id=? ORDER BY created_at DESC LIMIT 1", -1, &st, NULL);
    if (st) S.bind_text(st, 1, mid, -1, SQLITE_TRANSIENT);
    if (st && S.step(st) == SQLITE_ROW) {
        wchar_t buf[8192];
        _snwprintf(buf, 8192, L"\n===== 纪要 =====\n%S\n\n议题：%S\n决定：%S\n待办：%S\n",
            S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2), S.column_text(st, 3));
        DetailAppend(buf);
    }
    S.finalize(st);
    DbUnlock();
    free(mid);
}

static void CaseDetail(void) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择案件"); return; }
    char* no = Field("cases", id, "case_no"); char* title = Field("cases", id, "title");
    char* status = Field("cases", id, "status"); char* sev = Field("cases", id, "severity"); char* sum = Field("cases", id, "summary");
    int persons = DbInt("SELECT COUNT(*) FROM case_persons WHERE case_id=?", (const char*[]){id}, 1);
    int ev = DbInt("SELECT COUNT(*) FROM evidence WHERE case_id=?", (const char*[]){id}, 1);
    int docs = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=?", (const char*[]){id}, 1);
    int props = DbInt("SELECT COUNT(*) FROM properties WHERE case_id=?", (const char*[]){id}, 1);
    int dl = DbInt("SELECT COUNT(*) FROM deadlines WHERE case_id=? AND status<>'DONE'", (const char*[]){id}, 1);
    wchar_t buf[8192];
    _snwprintf(buf, 8192, L"案号：%S\n标题：%S\n状态：%S（%S）\n摘要：%S\n\n人员 %d · 证据 %d · 文书 %d · 财物 %d · 未结期限 %d\n",
        no, title, status, sev, sum ? sum : "", persons, ev, docs, props, dl);
    SetWindowTextW(g_detail, buf);
    free(id); free(no); free(title); free(status); free(sev); free(sum);
}

static void CaseTransition(const char* action, const char* target, const char* requiredDoc) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择案件"); return; }
    char* status = Field("cases", id, "status");
    int ok = 0;
    if (strcmp(action, "FILE") == 0) {
        int has = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND type='FILING_DECISION' AND status IN ('APPROVED','SEALED','SERVED','ARCHIVED')", (const char*[]){id}, 1);
        if (!has) Msg(L"缺少已批准的《立案决定书》，不能立案");
        else ok = (strcmp(status, "ACCEPTED") == 0);
    } else if (strcmp(action, "INVESTIGATE") == 0) ok = (strcmp(status, "FILED") == 0);
    else if (strcmp(action, "TRANSFER") == 0) {
        int docs = DbInt("SELECT COUNT(*) FROM documents WHERE case_id=? AND type IN ('PROSECUTION_OPINION','EVIDENCE_CATALOG','TRANSFER_LIST') AND status IN ('APPROVED','SEALED','SERVED','ARCHIVED')", (const char*[]){id}, 1);
        ok = (strcmp(status, "INVESTIGATING") == 0 && docs >= 3);
        if (!ok) Msg(L"移送需处于侦查阶段，且起诉意见书、证据目录、随案移送清单齐全");
    } else if (strcmp(action, "CLOSE") == 0) ok = (strcmp(status, "INVESTIGATING") == 0 || strcmp(status, "TRANSFERRED") == 0);
    if (ok) UpdateStatus("cases", id, target, action, "case");
    else if (strcmp(status, target) != 0) Msg(L"当前状态不允许该操作（%S）", status);
    free(id); free(status); (void)requiredDoc;
}

static void EvidenceTransition(const char* target) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择证据"); return; }
    char* cur = Field("evidence", id, "status");
    char* hash = Field("evidence", id, "hash");
    int ok = 0;
    if (!strcmp(target, "EXTRACTED")) ok = !strcmp(cur, "DISCOVERED");
    else if (!strcmp(target, "SEALED")) {
        ok = !strcmp(cur, "EXTRACTED");
        if (ok && (!hash || !hash[0])) { wchar_t h[1024] = {0}; if (!InputOne(L"封存哈希", L"请输入 SHA-256", h)) { free(id); free(cur); free(hash); return; } char* hh = W2U8_Alloc(h); const char* ps[2] = {hh, id}; DbRun("UPDATE evidence SET hash=? WHERE id=?", ps, 2); free(hh); }
    } else if (!strcmp(target, "SUBMITTED")) ok = !strcmp(cur, "SEALED");
    else if (!strcmp(target, "TESTED")) ok = !strcmp(cur, "SUBMITTED");
    else if (!strcmp(target, "NOTIFIED")) ok = !strcmp(cur, "TESTED");
    else if (!strcmp(target, "TRANSFERRED")) ok = !strcmp(cur, "NOTIFIED");
    if (ok) UpdateStatus("evidence", id, target, "EVIDENCE_TRANSITION", "evidence");
    else Msg(L"非法证据状态迁移：%S → %S", cur ? cur : "", target ? target : "");
    free(id); free(cur); free(hash);
}

static void DocumentTransition(const char* target) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择文书"); return; }
    char* cur = Field("documents", id, "status");
    int ok = 0;
    if (!strcmp(target, "REVIEW")) ok = !strcmp(cur, "DRAFT");
    else if (!strcmp(target, "APPROVED")) ok = !strcmp(cur, "REVIEW");
    else if (!strcmp(target, "SEALED")) { ok = !strcmp(cur, "APPROVED"); if (ok) { char* content = Field("documents", id, "content"); char hash[65]; Sha256Hex(content ? content : "", hash); const char* ps[2] = {hash, id}; const char* ps2[2] = {hash, id}; DbRun("UPDATE documents SET seal_hash=? WHERE id=?", ps2, 2); Audit(g_user, "DOCUMENT_SEALED", "document", id, hash); free(content); } }
    else if (!strcmp(target, "SERVED")) ok = !strcmp(cur, "SEALED");
    if (ok) UpdateStatus("documents", id, target, "DOCUMENT_TRANSITION", "document");
    else Msg(L"非法文书状态迁移：%S → %S", cur ? cur : "", target ? target : "");
    free(id); free(cur);
}

static void PropertyTransition(const char* target) {
    char* id = SelectedId(); if (!id) { Msg(L"请先选择财物"); return; }
    char* cur = Field("properties", id, "status");
    int ok = 0;
    if (!strcmp(target, "IN_CUSTODY")) ok = !strcmp(cur, "SEIZED");
    else if (!strcmp(target, "APPRAISED")) ok = !strcmp(cur, "IN_CUSTODY");
    else if (!strcmp(target, "RETURNED")) ok = (!strcmp(cur, "IN_CUSTODY") || !strcmp(cur, "APPRAISED"));
    else if (!strcmp(target, "TRANSFERRED")) ok = !strcmp(cur, "APPRAISED");
    else if (!strcmp(target, "DISPOSED")) ok = !strcmp(cur, "APPRAISED");
    if (ok) UpdateStatus("properties", id, target, "PROPERTY_TRANSITION", "property");
    else Msg(L"非法财物状态迁移");
    free(id); free(cur);
}

static void VerifyAudit(void) {
    char out[256]; int ok = AuditVerify(out, sizeof(out));
    wchar_t w[256]; _snwprintf(w, 256, L"%S", out);
    SetWindowTextW(g_detail, w); Msg(L"%s", w);
}

static void HandleAction(int idx) {
    if (g_module == 1) {
        if (idx == 0) CreateCase();
        else if (idx == 1) CaseDetail();
        else if (idx == 2) CaseTransition("FILE", "FILED", "FILING_DECISION");
        else if (idx == 3) CaseTransition("INVESTIGATE", "INVESTIGATING", "");
        else if (idx == 4) CaseTransition("TRANSFER", "TRANSFERRED", "");
        else if (idx == 5) CaseTransition("CLOSE", "CLOSED", "");
    } else if (g_module == 2) {
        if (idx == 0) CreatePerson();
        else if (idx == 1) {
            char* id = SelectedId(); if (!id) { Msg(L"请先选择人员"); return; }
            sqlite3_stmt* st = NULL;
            DbLock();
            S.prepare_v2(g_db, "SELECT c.case_no,c.title,cp.role FROM case_persons cp JOIN cases c ON c.id=cp.case_id WHERE cp.person_id=?", -1, &st, NULL);
            if (st) S.bind_text(st, 1, id, -1, SQLITE_TRANSIENT);
            wchar_t buf[4096] = L""; int n = 0;
            while (st && S.step(st) == SQLITE_ROW) { wchar_t x[512]; _snwprintf(x, 512, L"%S（%S）· 角色 %S\n", S.column_text(st, 0), S.column_text(st, 1), S.column_text(st, 2)); wcsncat(buf, x, 4096 - wcslen(buf) - 1); n++; }
            S.finalize(st); DbUnlock(); free(id);
            if (!n) wcscpy(buf, L"暂无案件关联");
            SetWindowTextW(g_detail, buf);
        }
    } else if (g_module == 3) {
        if (idx == 0) CreateEvidence();
        else if (idx == 1) EvidenceTransition("EXTRACTED");
        else if (idx == 2) EvidenceTransition("SEALED");
        else if (idx == 3) EvidenceTransition("SUBMITTED");
        else if (idx == 4) EvidenceTransition("NOTIFIED");
        else if (idx == 5) EvidenceTransition("TRANSFERRED");
    } else if (g_module == 4) {
        if (idx == 0) CreateDocument();
        else if (idx == 1) DocumentTransition("REVIEW");
        else if (idx == 2) DocumentTransition("APPROVED");
        else if (idx == 3) DocumentTransition("SEALED");
        else if (idx == 4) DocumentTransition("SERVED");
    } else if (g_module == 5) {
        char* id = SelectedId(); if (!id) { Msg(L"请先选择期限"); return; }
        if (idx == 0) UpdateStatus("deadlines", id, "ALERTED", "DEADLINE_ACK", "deadline");
        else UpdateStatus("deadlines", id, "DONE", "DEADLINE_DONE", "deadline");
        free(id);
    } else if (g_module == 6) {
        if (idx == 0) CreateProperty();
        else if (idx == 1) PropertyTransition("IN_CUSTODY");
        else if (idx == 2) PropertyTransition("APPRAISED");
        else if (idx == 3) PropertyTransition("RETURNED");
        else if (idx == 4) PropertyTransition("TRANSFERRED");
        else if (idx == 5) PropertyTransition("DISPOSED");
    } else if (g_module == 7) {
        if (idx == 0) CreateAgentTask();
        else if (idx == 1) RunSelectedTask();
        else if (idx == 2) ShowSuggestions();
        else if (idx == 3) CreateDag();
    } else if (g_module == 8) {
        if (idx == 0) CreateMeeting();
        else if (idx == 1) ImportTranscript();
        else if (idx == 2) ViewMeeting();
    } else if (g_module == 9) {
        if (idx == 0) VerifyAudit();
    }
}

/* ---------- 登录 ---------- */
/* ================= 视觉主题（对齐康护 Agent：深色霓虹玻璃） ================= */
#define C_BG1      RGB(245,247,251)
#define C_BG2      RGB(255,255,255)
#define C_PANEL    RGB(255,255,255)
#define C_PANEL2   RGB(248,250,255)
#define C_LINE     RGB(229,234,243)
#define C_TEXT     RGB(11,18,32)
#define C_DIM      RGB(91,107,130)
#define C_BLUE     RGB(47,107,255)
#define C_CYAN     RGB(6,182,212)
#define C_VIOLET   RGB(124,92,255)
#define C_PINK     RGB(236,72,153)
#define C_GREEN    RGB(16,185,129)
#define C_AMBER    RGB(245,158,11)
#define C_RED      RGB(239,68,68)

static HFONT g_fontTitle, g_fontSub, g_fontKpi, g_fontLabel, g_fontBtn, g_fontBig, g_fontLogo;
static HBRUSH g_brushPanel;
static HWND g_side, g_dash;
static int g_hover = -1;
static RECT g_rcMin, g_rcMax, g_rcClose, g_rcTop;
static int g_maxed = 0;
#define WM_SELECT_MODULE (WM_APP + 1)

typedef struct { float x, y, vy, r; int color; } Particle;
static Particle g_parts[70];
static int g_partsInit = 0;

static COLORREF Blend(COLORREF a, COLORREF b, float t) {
    return RGB((int)(GetRValue(a)*(1-t)+GetRValue(b)*t), (int)(GetGValue(a)*(1-t)+GetGValue(b)*t), (int)(GetBValue(a)*(1-t)+GetBValue(b)*t));
}
static void FillRound(HDC dc, RECT r, int rad, COLORREF color) {
    HBRUSH br = CreateSolidBrush(color); HRGN rg = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, rad, rad);
    SelectClipRgn(dc, rg); FillRect(dc, &r, br); SelectClipRgn(dc, NULL); DeleteObject(rg); DeleteObject(br);
}
static void FrameRound(HDC dc, RECT r, int rad, COLORREF color) {
    HBRUSH br = CreateSolidBrush(color); HRGN rg = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, rad, rad);
    FrameRgn(dc, rg, br, 1, 1); DeleteObject(rg); DeleteObject(br);
}
static void GradRound(HDC dc, RECT r, int rad, COLORREF c1, COLORREF c2, int vertical) {
    HRGN rg = CreateRoundRectRgn(r.left, r.top, r.right + 1, r.bottom + 1, rad, rad);
    SelectClipRgn(dc, rg);
    TRIVERTEX v[2]; GRADIENT_RECT gr = {0, 1};
    v[0].x = r.left; v[0].y = r.top; v[0].Red = (COLOR16)(GetRValue(c1)<<8); v[0].Green = (COLOR16)(GetGValue(c1)<<8); v[0].Blue = (COLOR16)(GetBValue(c1)<<8); v[0].Alpha = 0;
    v[1].x = r.right; v[1].y = r.bottom; v[1].Red = (COLOR16)(GetRValue(c2)<<8); v[1].Green = (COLOR16)(GetGValue(c2)<<8); v[1].Blue = (COLOR16)(GetBValue(c2)<<8); v[1].Alpha = 0;
    GradientFill(dc, v, 2, &gr, 1, vertical ? GRADIENT_FILL_RECT_V : GRADIENT_FILL_RECT_H);
    SelectClipRgn(dc, NULL); DeleteObject(rg);
}
static void TextC(HDC dc, const wchar_t* t, RECT r, HFONT f, COLORREF c, UINT flags) {
    HGDIOBJ of = SelectObject(dc, f); SetTextColor(dc, c); SetBkMode(dc, TRANSPARENT);
    DrawTextW(dc, t, -1, &r, flags); SelectObject(dc, of);
}
static void Glow(HDC dc, int cx, int cy, int rad, COLORREF c) {
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    for (int i = 0; i < 10; i++) {
        int rr = rad - i * rad / 12; if (rr <= 0) break;
        COLORREF cc = Blend(C_BG1, c, 0.03f + 0.04f * i);
        HBRUSH br = CreateSolidBrush(cc);
        HGDIOBJ ob = SelectObject(dc, br);
        Ellipse(dc, cx - rr, cy - rr, cx + rr, cy + rr);
        SelectObject(dc, ob); DeleteObject(br);
    }
    SelectObject(dc, oldPen);
}
static void InitParticles(int w, int h) {
    if (g_partsInit) return;
    srand((unsigned)time(NULL));
    for (int i = 0; i < 70; i++) {
        g_parts[i].x = (float)(rand() % (w > 10 ? w : 800));
        g_parts[i].y = (float)(rand() % (h > 10 ? h : 600));
        g_parts[i].vy = 0.15f + (rand() % 40) / 180.0f;
        g_parts[i].r = 0.6f + (rand() % 18) / 10.0f;
        g_parts[i].color = i % 3;
    }
    g_partsInit = 1;
}
static void DrawParticles(HDC dc, int w, int h) {
    InitParticles(w, h);
    for (int i = 0; i < 70; i++) {
        COLORREF c = g_parts[i].color == 0 ? C_CYAN : g_parts[i].color == 1 ? C_VIOLET : C_PINK;
        HBRUSH br = CreateSolidBrush(Blend(C_BG1, c, 0.13f));
        int r = (int)g_parts[i].r + 1;
        Ellipse(dc, (int)g_parts[i].x - r, (int)g_parts[i].y - r, (int)g_parts[i].x + r, (int)g_parts[i].y + r);
        DeleteObject(br);
    }
}
static void MoveParticles(int w, int h) {
    for (int i = 0; i < 70; i++) {
        g_parts[i].y += g_parts[i].vy;
        if (g_parts[i].y > h + 4) { g_parts[i].y = -4; g_parts[i].x = (float)(rand() % (w > 10 ? w : 800)); }
    }
}
static void DrawBackground(HDC dc, int w, int h) {
    GradRound(dc, (RECT){0,0,w,h}, 0, C_BG1, C_BG2, 1);
    DrawParticles(dc, w, h);
}

/* ---------- 自绘侧栏 ---------- */
static const wchar_t SIDE_ICONS[10] = {L'总', L'案', L'人', L'证', L'书', L'期', L'财', L'A', L'会', L'审'};

static void DrawLineIcon(HDC dc, int idx, int cx, int cy, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, 2, color); HGDIOBJ op = SelectObject(dc, pen);
    HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
    int s = 9;
    switch (idx) {
        case 0:
            Rectangle(dc, cx - s, cy - s, cx - 2, cy - 2); Rectangle(dc, cx + 2, cy - s, cx + s, cy - 2);
            Rectangle(dc, cx - s, cy + 2, cx - 2, cy + s); Rectangle(dc, cx + 2, cy + 2, cx + s, cy + s);
            break;
        case 1:
            Rectangle(dc, cx - 7, cy - 9, cx + 7, cy + 9);
            MoveToEx(dc, cx - 4, cy - 4, NULL); LineTo(dc, cx + 4, cy - 4);
            MoveToEx(dc, cx - 4, cy, NULL); LineTo(dc, cx + 4, cy);
            MoveToEx(dc, cx - 4, cy + 4, NULL); LineTo(dc, cx + 1, cy + 4);
            break;
        case 2:
            Ellipse(dc, cx - 4, cy - 9, cx + 4, cy - 1);
            Arc(dc, cx - 9, cy + 1, cx + 9, cy + 15, cx - 9, cy + 8, cx + 9, cy + 8);
            break;
        case 3:
            Ellipse(dc, cx - 8, cy - 8, cx + 3, cy + 3);
            MoveToEx(dc, cx + 3, cy + 3, NULL); LineTo(dc, cx + 9, cy + 9);
            break;
        case 4:
            Rectangle(dc, cx - 7, cy - 9, cx + 7, cy + 9);
            MoveToEx(dc, cx + 1, cy - 9, NULL); LineTo(dc, cx + 7, cy - 3); LineTo(dc, cx + 1, cy - 3); LineTo(dc, cx + 1, cy - 9);
            MoveToEx(dc, cx - 4, cy + 2, NULL); LineTo(dc, cx + 4, cy + 2);
            break;
        case 5:
            Ellipse(dc, cx - 9, cy - 9, cx + 9, cy + 9);
            MoveToEx(dc, cx, cy - 6, NULL); LineTo(dc, cx, cy); LineTo(dc, cx + 5, cy + 3);
            break;
        case 6:
            Rectangle(dc, cx - 9, cy - 4, cx + 9, cy + 8);
            MoveToEx(dc, cx - 9, cy - 4, NULL); LineTo(dc, cx - 5, cy - 9); LineTo(dc, cx + 13, cy - 9); LineTo(dc, cx + 9, cy - 4);
            MoveToEx(dc, cx - 3, cy + 2, NULL); LineTo(dc, cx + 3, cy + 2);
            break;
        case 7:
            Ellipse(dc, cx - 3, cy - 3, cx + 3, cy + 3);
            MoveToEx(dc, cx, cy - 3, NULL); LineTo(dc, cx, cy - 9);
            MoveToEx(dc, cx + 3, cy, NULL); LineTo(dc, cx + 9, cy);
            MoveToEx(dc, cx, cy + 3, NULL); LineTo(dc, cx, cy + 9);
            MoveToEx(dc, cx - 3, cy, NULL); LineTo(dc, cx - 9, cy);
            Ellipse(dc, cx - 1, cy - 11, cx + 1, cy - 9); Ellipse(dc, cx + 8, cy - 1, cx + 10, cy + 1);
            break;
        case 8:
            RoundRect(dc, cx - 9, cy - 8, cx + 9, cy + 5, 6, 6);
            MoveToEx(dc, cx - 2, cy + 5, NULL); LineTo(dc, cx - 5, cy + 10); LineTo(dc, cx + 1, cy + 5);
            break;
        default:
            {
                POINT ppt[5] = {{cx, cy - 10}, {cx + 9, cy - 5}, {cx + 7, cy + 6}, {cx, cy + 10}, {cx - 7, cy + 6}};
                Polyline(dc, ppt, 5);
                MoveToEx(dc, cx - 4, cy, NULL); LineTo(dc, cx - 1, cy + 3); LineTo(dc, cx + 5, cy - 3);
            }
            break;
    }
    SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(pen);
}

static LRESULT CALLBACK SideProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bm);
        GradRound(mem, rc, 0, RGB(255,255,255), RGB(248,250,253), 1);
        int top = 18, ih = 46;
        for (int i = 0; i < MODULE_COUNT; i++) {
            RECT ir = {12, top + i * ih, rc.right - 12, top + i * ih + ih - 6};
            if (i == g_module) {
                GradRound(mem, ir, 12, RGB(235,242,255), RGB(243,239,255), 0);
                FrameRound(mem, ir, 12, RGB(214,226,255));
                HBRUSH bar = CreateSolidBrush(C_BLUE);
                RECT lb = {12, ir.top + 10, 15, ir.bottom - 10};
                FillRect(mem, &lb, bar); DeleteObject(bar);
            } else if (i == g_hover) {
                FillRound(mem, ir, 12, RGB(246,249,254));
            }
            DrawLineIcon(mem, i, ir.left + 26, ir.top + 23, i == g_module ? C_BLUE : RGB(120,135,160));
            RECT txt = {ir.left + 50, ir.top, ir.right - 8, ir.bottom};
            TextC(mem, MODULES[i], txt, g_fontBtn, i == g_module ? C_BLUE : C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
        int uy = rc.bottom - 66;
        HBRUSH ub = CreateSolidBrush(RGB(238,243,255)); Ellipse(mem, 20, uy, 56, uy + 36); DeleteObject(ub);
        RECT ur = {66, uy - 2, rc.right - 10, uy + 20};
        wchar_t un[128]; _snwprintf(un, 128, L"%S", g_user);
        TextC(mem, un, ur, g_fontBtn, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        ur.top = uy + 18; ur.bottom = uy + 38;
        TextC(mem, L"管理员 · 在线", ur, g_fontSub, C_GREEN, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
        EndPaint(h, &ps); return 0;
    }
    if (m == WM_MOUSEMOVE) {
        int y = GET_Y_LPARAM(l); int idx = (y - 84) / 46;
        if (idx < 0 || idx >= MODULE_COUNT) idx = -1;
        if (idx != g_hover) { g_hover = idx; InvalidateRect(h, NULL, FALSE); }
        TRACKMOUSEEVENT tm = {sizeof(tm), TME_LEAVE, h, 0}; TrackMouseEvent(&tm);
        return 0;
    }
    if (m == WM_MOUSELEAVE) { g_hover = -1; InvalidateRect(h, NULL, FALSE); return 0; }
    if (m == WM_LBUTTONUP) {
        int y = GET_Y_LPARAM(l); int idx = (y - 84) / 46;
        if (idx >= 0 && idx < MODULE_COUNT) PostMessageW(GetParent(h), WM_SELECT_MODULE, idx, 0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

/* ---------- 自绘总览卡片 ---------- */
static void Card(HDC dc, RECT r, const wchar_t* label, const wchar_t* value, COLORREF accent, const wchar_t* sub) {
    RECT sh = {r.left + 2, r.top + 3, r.right + 2, r.bottom + 3};
    FillRound(dc, sh, 16, RGB(232,237,246));
    FillRound(dc, r, 16, C_PANEL);
    FrameRound(dc, r, 16, C_LINE);
    HBRUSH ab = CreateSolidBrush(accent);
    RECT bar = {r.left + 16, r.top + 16, r.left + 52, r.top + 19};
    FillRect(dc, &bar, ab); DeleteObject(ab);
    RECT lr = {r.left + 16, r.top + 26, r.right - 12, r.top + 48};
    TextC(dc, label, lr, g_fontLabel, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT vr = {r.left + 16, r.top + 46, r.right - 12, r.top + 92};
    TextC(dc, value, vr, g_fontKpi, accent, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    if (sub) { RECT sr = {r.left + 16, r.top + 88, r.right - 12, r.bottom - 8}; TextC(dc, sub, sr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER); }
}
static LRESULT CALLBACK DashProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bm);
        DrawBackground(mem, rc.right, rc.bottom);
        int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
        int filed = DbInt("SELECT COUNT(*) FROM cases WHERE status NOT IN ('ACCEPTED','NOT_FILED')", NULL, 0);
        int ev = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
        int docs = DbInt("SELECT COUNT(*) FROM documents", NULL, 0);
        int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
        int overdue = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
        int props = DbInt("SELECT COUNT(*) FROM properties", NULL, 0);
        int tasks = DbInt("SELECT COUNT(*) FROM agent_tasks", NULL, 0);
        wchar_t v1[16], v2[16], v3[32], v4[32], v5[16], v6[16];
        _snwprintf(v1, 16, L"%d", cases); _snwprintf(v2, 16, L"%d", filed);
        _snwprintf(v3, 32, L"%d / %d", ev, docs); _snwprintf(v4, 32, L"%d / %d", open, overdue);
        _snwprintf(v5, 16, L"%d", props); _snwprintf(v6, 16, L"%d", tasks);
        int margin = 18, gap = 14, cols = 3;
        int cw = (rc.right - margin * 2 - gap * (cols - 1)) / cols;
        int ch = 126;
        RECT r1 = {margin, 16, margin + cw, 16 + ch};
        RECT r2 = {r1.right + gap, 16, r1.right + gap + cw, 16 + ch};
        RECT r3 = {r2.right + gap, 16, r2.right + gap + cw, 16 + ch};
        RECT r4 = {margin, 16 + ch + gap, margin + cw, 16 + ch * 2 + gap};
        RECT r5 = {r4.right + gap, r4.top, r4.right + gap + cw, r4.bottom};
        RECT r6 = {r5.right + gap, r4.top, r5.right + gap + cw, r4.bottom};
        Card(mem, r1, L"案件总数", v1, C_CYAN, L"全部登记案件");
        Card(mem, r2, L"已立案", v2, C_VIOLET, L"已进入侦查");
        Card(mem, r3, L"证据 / 文书", v3, C_PINK, L"全量登记与版本");
        Card(mem, r4, L"未结期限 / 超期", v4, overdue ? C_RED : C_AMBER, L"T-72/24/12/4h 分级");
        Card(mem, r5, L"涉案财物", v5, C_GREEN, L"一物一码全生命周期");
        Card(mem, r6, L"Agent 任务", v6, C_CYAN, L"18 个 Agent · 人工确认");
        RECT note = {margin, r4.bottom + gap, rc.right - margin, r4.bottom + gap + 110};
        FillRound(mem, note, 16, RGB(248,250,255)); FrameRound(mem, note, 16, C_LINE);
        RECT nt = {note.left + 18, note.top + 14, note.right - 18, note.bottom - 10};
        TextC(mem, L"安全与合规", nt, g_fontBtn, C_BLUE, DT_LEFT | DT_SINGLELINE);
        nt.top += 26;
        TextC(mem, L"· 案件数据仅保存在本机 data 目录  · 所有写操作写入 SHA-256 审计哈希链", nt, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE);
        nt.top += 22;
        TextC(mem, L"· AI/规则建议仅供参考，签发、审批、冻结、移送、删除必须人工确认", nt, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE);
        nt.top += 22;
        TextC(mem, L"· 不输出有罪/无罪/说谎结论；无来源不给结论 · 纯 C 原生程序（SQLite 静态内置）", nt, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE);
        BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
        SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
        EndPaint(h, &ps); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}
static void DrawOwnerButton(const DRAWITEMSTRUCT* d) {
    RECT r = d->rcItem;
    int first = (d->CtlID == IDC_BTN1 || d->CtlID == IDOK);
    wchar_t t[64]; GetWindowTextW(d->hwndItem, t, 64);
    if (first) GradRound(d->hDC, r, 10, C_CYAN, C_VIOLET, 0);
    else { FillRound(d->hDC, r, 10, RGB(255,255,255)); FrameRound(d->hDC, r, 10, C_LINE); }
    if (d->itemState & ODS_SELECTED) { FillRound(d->hDC, r, 10, RGB(237,243,255)); }
    TextC(d->hDC, t, r, g_fontBtn, first ? RGB(255,255,255) : C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}

typedef struct LoginCtx { HWND acc, pwd; int ok, done; } LoginCtx;
static RECT g_rcLoginClose;

static void LoginPaint(HWND h) {
    PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
    RECT rc; GetClientRect(h, &rc);
    HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
    HGDIOBJ ob = SelectObject(mem, bm);
    GradRound(mem, rc, 0, RGB(245,247,251), RGB(255,255,255), 1);
    Glow(mem, 60, 50, 120, C_CYAN);
    Glow(mem, rc.right - 50, rc.bottom - 40, 140, C_VIOLET);
    DrawParticles(mem, rc.right, rc.bottom);
    RECT card = {24, 24, rc.right - 24, rc.bottom - 24};
    FillRound(mem, card, 24, RGB(255,255,255)); FrameRound(mem, card, 24, C_LINE);
    Glow(mem, 72, 88, 42, C_CYAN);
    GradRound(mem, (RECT){44, 60, 104, 120}, 60, C_CYAN, C_VIOLET, 0);
    RECT lgr = {44, 60, 104, 120}; TextC(mem, L"犀", lgr, g_fontLogo, RGB(255,255,255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    RECT tr = {120, 56, card.right - 20, 92};
    TextC(mem, L"犀照", tr, g_fontLogo, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    tr.top = 88; tr.bottom = 112;
    TextC(mem, L"刑侦全流程 AI 办案中枢", tr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT hr = {48, card.bottom - 54, card.right - 20, card.bottom - 18};
    TextC(mem, L"AI 生成内容仅供参考 · 关键动作人工确认 · 数据仅存本机", hr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    TextC(mem, L"✕", g_rcLoginClose, g_fontBtn, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
    SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
    EndPaint(h, &ps);
}
static LRESULT CALLBACK LoginProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    LoginCtx* c = (LoginCtx*)GetWindowLongPtrW(h, GWLP_USERDATA);
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) { LoginPaint(h); return 0; }
    if (m == WM_NCHITTEST) {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)}; ScreenToClient(h, &pt);
        if (PtInRect(&g_rcLoginClose, pt)) return HTCLIENT;
        if (pt.y < 120) return HTCAPTION;
        return HTCLIENT;
    }
    if (m == WM_LBUTTONUP) {
        POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        if (PtInRect(&g_rcLoginClose, pt)) { PostMessageW(h, WM_CLOSE, 0, 0); return 0; }
    }
    if (m == WM_KEYDOWN && w == VK_RETURN && c) { SendMessageW(h, WM_COMMAND, IDOK, 0); return 0; }
    if (m == WM_COMMAND && c) {
        if (LOWORD(w) == IDOK) {
            wchar_t a[128], p[128];
            GetWindowTextW(c->acc, a, 128); GetWindowTextW(c->pwd, p, 128);
            char* au = W2U8_Alloc(a); char* pu = W2U8_Alloc(p);
            if (LoginTry(au, pu)) {
                _snprintf(g_user, sizeof(g_user), "%s", au); wcsncpy(g_actor, a, 63);
                {
                    char rn[16] = "admin", dn[64] = "";
                    int dis = 0;
                    UserGet(g_user, rn, (int)sizeof(rn), dn, (int)sizeof(dn), &dis);
                    _snprintf(g_role, sizeof(g_role), "%s", rn);
                    _snprintf(g_display, sizeof(g_display), "%s", dn[0] ? dn : g_user);
                }
                InterlockedExchange(&g_logged_in, 1);
                c->ok = 1; c->done = 1; DestroyWindow(h);
            } else MessageBoxW(h, L"账号或密码错误，请输入正确的账号和密码", L"犀照", MB_OK | MB_ICONWARNING);
            free(au); free(pu); return 0;
        }
        if (LOWORD(w) == IDCANCEL) { c->done = 1; DestroyWindow(h); return 0; }
    }
    if (m == WM_DRAWITEM) { DrawOwnerButton((const DRAWITEMSTRUCT*)l); return TRUE; }
    if (m == WM_CTLCOLORSTATIC) { HDC dc = (HDC)w; SetTextColor(dc, C_DIM); SetBkColor(dc, RGB(255,255,255)); return (LRESULT)g_brushPanel; }
    if (m == WM_CTLCOLOREDIT) { HDC dc = (HDC)w; SetTextColor(dc, C_TEXT); SetBkColor(dc, RGB(255,255,255)); return (LRESULT)g_brushPanel; }
    if (m == WM_CLOSE) { if (c) c->done = 1; DestroyWindow(h); return 0; }
    return DefWindowProcW(h, m, w, l);
}
static int DoLogin(void) {
    WNDCLASSEXW wc = {0}; wc.cbSize = sizeof(wc); wc.lpfnWndProc = LoginProc; wc.hInstance = GetModuleHandleW(NULL);
    wc.hCursor = LoadCursor(NULL, IDC_ARROW); wc.style = CS_DBLCLKS; wc.lpszClassName = L"XzLogin"; RegisterClassExW(&wc);
    HWND h = CreateWindowExW(WS_EX_APPWINDOW, L"XzLogin", L"犀照 · 登录", WS_POPUP | WS_THICKFRAME,
        CW_USEDEFAULT, CW_USEDEFAULT, 460, 430, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!h) return 0;
    LoginCtx c = {0}; SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)&c);
    g_fontTitle = CreateFontW(-26, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontSub = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontBtn = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontBig = CreateFontW(-24, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontLogo = CreateFontW(-32, 0, 0, 0, FW_NORMAL, TRUE, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"KaiTi");
    g_font = g_fontBtn;
    HWND l1 = CreateWindowW(L"STATIC", L"账号", WS_CHILD | WS_VISIBLE, 56, 146, 340, 18, h, NULL, NULL, NULL);
    c.acc = CreateWindowW(L"EDIT", L"admin", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_AUTOHSCROLL, 56, 168, 348, 34, h, NULL, NULL, NULL);
    HWND l2 = CreateWindowW(L"STATIC", L"密码", WS_CHILD | WS_VISIBLE, 56, 214, 340, 18, h, NULL, NULL, NULL);
    c.pwd = CreateWindowW(L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_BORDER | ES_PASSWORD | ES_AUTOHSCROLL, 56, 236, 348, 34, h, NULL, NULL, NULL);
    HWND ok = CreateWindowW(L"BUTTON", L"进入犀照", WS_CHILD | WS_VISIBLE | BS_OWNERDRAW, 56, 292, 348, 42, h, (HMENU)IDOK, NULL, NULL);
    SendMessageW(l1, WM_SETFONT, (WPARAM)g_fontSub, TRUE); SendMessageW(l2, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
    SendMessageW(c.acc, WM_SETFONT, (WPARAM)g_fontBtn, TRUE); SendMessageW(c.pwd, WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
    SendMessageW(ok, WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
    g_brushPanel = CreateSolidBrush(RGB(255,255,255));
    RECT r; SystemParametersInfoW(SPI_GETWORKAREA, 0, &r, 0);
    SetWindowPos(h, NULL, (r.right - 460) / 2, (r.bottom - 430) / 2, 460, 430, SWP_NOZORDER);
    g_rcLoginClose = (RECT){400, 20, 444, 60};
    ShowWindow(h, SW_SHOW); SetFocus(c.pwd);
    MSG msg;
    while (!c.done && GetMessageW(&msg, NULL, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    DeleteObject(g_fontTitle); DeleteObject(g_fontSub); DeleteObject(g_fontBtn); DeleteObject(g_fontBig); if (g_fontLogo) DeleteObject(g_fontLogo);
    DeleteObject(g_brushPanel); g_brushPanel = NULL;
    return c.ok;
}

static void CreateFonts(void) {
    g_fontTitle = CreateFontW(-19, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontSub = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontKpi = CreateFontW(-32, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontLabel = CreateFontW(-12, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontBtn = CreateFontW(-14, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontBig = CreateFontW(-22, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Microsoft YaHei UI");
    g_fontLogo = CreateFontW(-28, 0, 0, 0, FW_NORMAL, TRUE, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"KaiTi");
    g_font = g_fontBtn;
}
static void DrawPill(HDC dc, int x, int y, const wchar_t* text, COLORREF accent) {
    SIZE sz; HGDIOBJ of = SelectObject(dc, g_fontSub); GetTextExtentPoint32W(dc, text, (int)wcslen(text), &sz); SelectObject(dc, of);
    RECT r = {x, y, x + sz.cx + 24, y + 26};
    FillRound(dc, r, 13, RGB(14,18,30)); FrameRound(dc, r, 13, Blend(C_LINE, accent, 0.35f));
    TextC(dc, text, r, g_fontSub, accent, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
static void ShowGearMenu(HWND h) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING, IDM_OPEN_DIR, L"打开数据目录");
    AppendMenuW(m, MF_STRING, IDM_LOGIN, L"切换账号");
    AppendMenuW(m, MF_STRING, IDM_PASSWORD, L"修改密码");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_ABOUT, L"关于犀照");
    AppendMenuW(m, MF_SEPARATOR, 0, NULL);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"退出");
    POINT pt; GetCursorPos(&pt);
    int cmd = (int)TrackPopupMenu(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, NULL);
    DestroyMenu(m);
    if (cmd) SendMessageW(h, WM_COMMAND, MAKEWPARAM(cmd, 0), 0);
}
/* ================= 智能虚拟人像 + 对话助手 ================= */
#include "tts.h"
#include "avatar.h"
#define IDC_CHAT_INPUT 1031
#define IDC_CHAT_SEND  1032
#define IDC_CHAT_MIC   1033

static HWND g_chatInput = NULL, g_chatSend = NULL, g_chatMic = NULL;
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
            /* 逐字节匹配 UTF-8 全角冒号（EF BC 9A），避免多字节字符常量比较失效 */
            while (*p == ':' || *p == ' ' || *p == '\t' ||
                   ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x9A))
                p += ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBC && (unsigned char)p[2] == 0x9A) ? 3 : 1;
            _snprintf(title, sizeof(title), "%s", p);
            {
                /* 去除结尾空白与 UTF-8 全角句号（E3 80 82） */
                char* e = title + strlen(title);
                for (;;) {
                    if (e > title && (e[-1] == ' ' || e[-1] == '\n')) { *--e = 0; continue; }
                    if (e - title >= 3 && (unsigned char)e[-3] == 0xE3 && (unsigned char)e[-2] == 0x80 && (unsigned char)e[-1] == 0x82) { e -= 3; *e = 0; continue; }
                    break;
                }
            }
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
        /* 记录级编辑/删除与纪要保存：只读账号一律拒绝（仅 admin/operator 可写） */
        "case.update", "evidence.update", "evidence.delete", "person.update", "person.delete",
        "property.update", "property.delete", "document.update", "document.delete", "document.revert",
        "meeting.update", "meeting.delete", "deadline.update", "deadline.delete", "utterance.delete",
        "minutes.save",
        /* 监控视频智能关联案件分析：写操作（只读账号拒绝） */
        "surveil.import", "surveil.upload.begin", "surveil.upload.chunk", "surveil.upload.end",
        "surveil.analyze", "surveil.event.update", "surveil.event.delete",
        "surveil.link.add", "surveil.link.update", "surveil.link.delete",
        "surveil.link.confirm", "surveil.link.reject", "surveil.evidence.attach",
        "surveil.anchor.confirm", "surveil.delete", "surveil.video.delete",
        "surveil.config",
        /* 蜂群智能研判：写操作（只读账号拒绝） */
        "case.swarm.analyze", "case.swarm.start", "case.swarm.update", "case.swarm.delete",
        "case.swarm.apply_actions", "case.swarm.feedback", "case.swarm.cancel",
        "case.swarm.settings.save", "case.swarm.proactive", NULL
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
    if (!strcmp(cmd, "tts")) {
        if (AiHasDoubaoTts()) {
            char* audio = (char*)malloc(4 * 1024 * 1024);
            if (audio) {
                char err[256] = {0};
                if (AiTts(a1 ? a1 : "", audio, 4 * 1024 * 1024, err, sizeof(err))) {
                    _snprintf(out, cap, "%s", audio);
                    free(audio);
                    return 1;
                }
                free(audio);
            }
        }
        /* 只使用豆包语音，不再回退机械 TTS；返回错误便于诊断 */
        {
            char* audio = (char*)malloc(4 * 1024 * 1024);
            char err[512] = {0};
            if (audio) {
                AiTts(a1 ? a1 : "", audio, 4 * 1024 * 1024, err, sizeof(err));
                free(audio);
            }
            _snprintf(out, cap, "ERR: %s", err[0] ? err : "豆包语音合成失败");
        }
        return 1;
    }
    if (!strcmp(cmd, "ttsrt")) {
        char key[256] = "", voice[128] = "";
        AiGetSecret("doubao_api_key", key, sizeof(key));
        if (!AiGetSetting("tts3_voice", voice, sizeof(voice)) || !voice[0]) _snprintf(voice, sizeof(voice), "zh_female_vv_jupiter_bigtts");
        char* audio = (char*)malloc(4 * 1024 * 1024);
        char err[512] = "";
        int ok = audio ? AiTtsRealtime(key, voice, a1 ? a1 : "", audio, 4 * 1024 * 1024, err, sizeof(err)) : 0;
        if (ok) _snprintf(out, cap, "%s", audio);
        else _snprintf(out, cap, "ERR: %s", err[0] ? err : "实时语音失败");
        free(audio);
        return 1;
    }
    if (!strcmp(cmd, "voice")) {
        char* tr = (char*)malloc(4096);
        char* rp = (char*)malloc(65536);
        char* au = (char*)malloc(3 * 1024 * 1024);
        char err[512] = {0};
        int ok = (tr && rp && au) ? AiVoiceTurn(a1 ? a1 : "", tr, 4096, rp, 65536, au, 3 * 1024 * 1024, err, sizeof(err)) : 0;
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "text", ok ? tr : "");
        cJSON_AddStringToObject(o, "reply", ok ? rp : (err[0] ? err : "未配置豆包语音，无法识别。"));
        cJSON_AddStringToObject(o, "audio", ok ? au : "");
        char* js = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
        if (js) { _snprintf(out, cap, "%s", js); free(js); }
        free(tr); free(rp); free(au);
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
        Audit(g_user, "SETTINGS_UPDATED", "setting", a1, "桌面设置保存");
        _snprintf(out, cap, "ok");
        return 1;
    }
    return 0;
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
static LRESULT CALLBACK ChatEditProc(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ref) {
    (void)id; (void)ref;
    if (m == WM_KEYDOWN && w == VK_RETURN) { SendMessageW(GetParent(h), WM_COMMAND, MAKEWPARAM(IDC_CHAT_SEND, BN_CLICKED), 0); return 0; }
    return DefSubclassProc(h, m, w, l);
}
static void AssistantDrawAvatar(HDC dc, RECT panel, int tick) {
    RECT sh = {panel.left + 2, panel.top + 3, panel.right + 2, panel.bottom + 3};
    FillRound(dc, sh, 20, RGB(232,237,246));
    FillRound(dc, panel, 20, RGB(255,255,255));
    FrameRound(dc, panel, 20, C_LINE);
    RECT inner = {panel.left + 1, panel.top + 1, panel.right - 1, panel.top + 366};
    GradRound(dc, inner, 20, RGB(249,250,252), RGB(255,255,255), 1);
    RECT ab = {panel.left + 26, panel.top + 18, panel.right - 26, panel.top + 334};
    AvatarDraw(dc, g_mood, tick, g_eyeDx, ab);
    const wchar_t* st = g_mood == 2 ? L"正在思考…" : g_mood == 3 ? L"正在回答…" : g_mood == 1 ? L"我在听…" : L"在线 · 随时待命";
    RECT sr = {panel.left + 16, panel.top + 346, panel.right - 16, panel.top + 372};
    TextC(dc, st, sr, g_fontBtn, g_mood == 2 ? C_AMBER : C_BLUE, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    RECT tr = {panel.left + 18, panel.top + 370, panel.right - 18, panel.top + 396};
    TextC(dc, L"写实数字人 · 可对话、可执行、全程留痕", tr, g_fontSub, C_DIM, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
    const wchar_t* q[] = {L"查看超期期限", L"全案分析", L"新建案件", L"运行受立案"};
    int bw = (panel.right - panel.left - 36 - 8) / 2, bh = 30;
    for (int i = 0; i < 4; i++) {
        int col = i % 2, row = i / 2;
        RECT qr = {panel.left + 18 + col * (bw + 8), panel.top + 404 + row * 38, panel.left + 18 + col * (bw + 8) + bw, panel.top + 404 + row * 38 + bh};
        g_quick[i] = qr;
        FillRound(dc, qr, 10, RGB(247,250,255)); FrameRound(dc, qr, 10, RGB(214,226,255));
        TextC(dc, q[i], qr, g_fontSub, C_BLUE, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
}

static void AssistantDrawCapabilities(HDC dc, RECT panel) {
    RECT sh = {panel.left + 2, panel.top + 3, panel.right + 2, panel.bottom + 3};
    FillRound(dc, sh, 20, RGB(232,237,246));
    FillRound(dc, panel, 20, RGB(255,255,255));
    FrameRound(dc, panel, 20, C_LINE);
    RECT tr = {panel.left + 18, panel.top + 12, panel.right - 18, panel.top + 38};
    TextC(dc, L"可执行能力", tr, g_fontBtn, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    int cases = DbInt("SELECT COUNT(*) FROM cases", NULL, 0);
    int evidence = DbInt("SELECT COUNT(*) FROM evidence", NULL, 0);
    int open = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE'", NULL, 0);
    wchar_t stats[256];
    _snwprintf(stats, 256, L"案件 %d · 证据 %d · 未结期限 %d · 18 个 Agent 就绪", cases, evidence, open);
    RECT sr = {panel.left + 18, panel.top + 38, panel.right - 18, panel.top + 60};
    TextC(dc, stats, sr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    const wchar_t* names[] = {L"接处警", L"受立案", L"情报", L"画像", L"勘查", L"重建", L"视频", L"电子数据", L"审讯", L"证据", L"资金", L"财物", L"期限", L"文书", L"组卷", L"监督", L"指挥", L"培训"};
    int cols = 3, gap = 6;
    int cw = (panel.right - panel.left - 36 - gap * (cols - 1)) / cols, chh = 26;
    int maxRows = (panel.bottom - panel.top - 96) / (chh + gap);
    for (int i = 0; i < 18; i++) {
        int r = i / cols, c = i % cols;
        if (r >= maxRows) break;
        RECT cr = {panel.left + 18 + c * (cw + gap), panel.top + 70 + r * (chh + gap), panel.left + 18 + c * (cw + gap) + cw, panel.top + 70 + r * (chh + gap) + chh};
        FillRound(dc, cr, 8, RGB(247,250,255)); FrameRound(dc, cr, 8, RGB(226,235,248));
        TextC(dc, names[i], cr, g_fontSub, C_BLUE, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    int yy = panel.top + 70 + maxRows * (chh + gap) + 4;
    if (yy < panel.bottom - 54) {
        RECT hr = {panel.left + 18, yy, panel.right - 18, yy + 22};
        TextC(dc, L"· 建议仅供参考 · 签发/审批/冻结/移送/删除必须人工确认", hr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        hr.top += 20; hr.bottom += 20;
        TextC(dc, L"· 不输出有罪/无罪/说谎结论 · 数据仅存本机并写入审计哈希链", hr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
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
        int avH = rc.bottom - 8 - 220; if (avH > 500) avH = 500; if (avH < 380) avH = 380;
        RECT avatar = {8, 8, 8 + leftW, 8 + avH};
        RECT caps = {8, avatar.bottom + 12, 8 + leftW, rc.bottom - 8};
        RECT chat = {avatar.right + gap, 8, rc.right - 8, rc.bottom - 8};
        AssistantDrawAvatar(mem, avatar, GetTickCount() / 30);
        AssistantDrawCapabilities(mem, caps);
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
        char input[8192] = "";
        if (WideCharToMultiByte(CP_UTF8, 0, g_pending, -1, input, sizeof(input), NULL, NULL) <= 0) input[0] = 0;
        char reply[8192]; AssistantReply(input, reply, sizeof(reply));
        wchar_t* wr = (wchar_t*)U82W_Alloc(reply);
        AddMsg(0, wr ? wr : L"处理完成。");
        TtsSpeak(wr ? wr : L"");
        free(wr);
        g_pendingAt = 0; g_mood = 3;
        g_speakUntil = now + 2500 + (DWORD)(((int)strlen(reply) * 35 < 6000) ? (int)strlen(reply) * 35 : 6000);
        InvalidateRect(g_assist, NULL, FALSE);
    }
    if (g_mood == 3 && g_speakUntil && now > g_speakUntil) { g_mood = 0; g_speakUntil = 0; }
    if (g_assist && IsWindowVisible(g_assist) && now - g_lastPaint > 60) {
        g_lastPaint = now; InvalidateRect(g_assist, NULL, FALSE);
    }
}

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
        case WM_CREATE: {
            UILog(L"WM_CREATE enter");
            HINSTANCE inst = GetModuleHandleW(NULL);
            CreateFonts();
            g_brushPanel = CreateSolidBrush(RGB(255,255,255));
            WNDCLASSEXW sc = {0}; sc.cbSize = sizeof(sc); sc.lpfnWndProc = SideProc; sc.hInstance = inst;
            sc.hCursor = LoadCursor(NULL, IDC_HAND); sc.lpszClassName = L"XzSide"; RegisterClassExW(&sc);
            sc.lpfnWndProc = DashProc; sc.hCursor = LoadCursor(NULL, IDC_ARROW); sc.lpszClassName = L"XzDash"; RegisterClassExW(&sc);
            sc.lpfnWndProc = AssistantProc; sc.hCursor = LoadCursor(NULL, IDC_ARROW); sc.lpszClassName = L"XzAssist"; RegisterClassExW(&sc);
            g_side = CreateWindowExW(0, L"XzSide", L"", WS_CHILD | WS_VISIBLE, 0, 56, 220, 600, h, NULL, inst, NULL);
            g_dash = CreateWindowExW(0, L"XzDash", L"", WS_CHILD, 232, 56, 900, 500, h, NULL, inst, NULL);
            g_assist = CreateWindowExW(0, L"XzAssist", L"", WS_CHILD | WS_VISIBLE, 232, 56, 900, 700, h, NULL, inst, NULL);
            for (int i = 0; i < 6; i++) {
                g_btns[i] = CreateWindowW(L"BUTTON", L"", WS_CHILD | BS_OWNERDRAW,
                    232 + i * 144, 66, 136, 34, h, (HMENU)(INT_PTR)(IDC_BTN1 + i), inst, NULL);
                SendMessageW(g_btns[i], WM_SETFONT, (WPARAM)g_fontBtn, TRUE);
            }
            g_list = CreateWindowExW(0, WC_LISTVIEWW, L"", WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                232, 110, 900, 360, h, (HMENU)IDC_LIST, inst, NULL);
            ListView_SetExtendedListViewStyle(g_list, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(g_list, RGB(255,255,255));
            ListView_SetTextBkColor(g_list, RGB(255,255,255));
            ListView_SetTextColor(g_list, C_TEXT);
            SendMessageW(g_list, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
            HIMAGELIST il = ImageList_Create(1, 30, ILC_COLOR32, 1, 1);
            ListView_SetImageList(g_list, il, LVSIL_SMALL);
            g_detail = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY | WS_VSCROLL | ES_AUTOVSCROLL,
                232, 480, 900, 200, h, (HMENU)IDC_DETAIL, inst, NULL);
            SendMessageW(g_detail, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
            SendMessageW(g_detail, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(14, 14));
            g_status = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFTNOWORDWRAP, 10, 600, 900, 24, h, NULL, inst, NULL);
            SendMessageW(g_status, WM_SETFONT, (WPARAM)g_fontSub, TRUE);
            SetTimer(h, 1, 33, NULL);
            UILog(L"avatar frames=%d", AvatarInit());
            UpdateModuleButtons();
            UILog(L"WM_CREATE before SelectModule");
            SelectModule(0);
            UILog(L"WM_CREATE done");
            return 0;
        }
        case WM_SIZE: {
            int ww = LOWORD(l), hh = HIWORD(l);
            g_rcTop = (RECT){0, 0, ww, 56};
            g_rcMin = (RECT){ww - 138, 0, ww - 92, 56};
            g_rcMax = (RECT){ww - 92, 0, ww - 46, 56};
            g_rcClose = (RECT){ww - 46, 0, ww, 56};
            MoveWindow(g_side, 0, 56, 220, hh - 56 - 26, TRUE);
            MoveWindow(g_dash, 232, 56, ww - 232, hh - 56 - 26, TRUE);
            MoveWindow(g_assist, 232, 56, ww - 232, hh - 56 - 26, TRUE);
            int bw = (ww - 232 - 20 - 5 * 8) / 6;
            if (bw > 150) bw = 150; if (bw < 96) bw = 96;
            for (int i = 0; i < 6; i++) MoveWindow(g_btns[i], 232 + i * (bw + 8), 66, bw, 34, TRUE);
            int avail = hh - 56 - 26 - 110 - 8;
            int listH = avail * 58 / 100; if (listH < 110) listH = 110;
            int detailH = avail - listH - 6; if (detailH < 80) detailH = 80;
            MoveWindow(g_list, 232, 110, ww - 246, listH, TRUE);
            MoveWindow(g_detail, 232, 110 + listH + 6, ww - 246, detailH, TRUE);
            MoveWindow(g_status, 232, hh - 24, ww - 240, 22, TRUE);
            InvalidateRect(h, NULL, FALSE);
            return 0;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
            RECT rc; GetClientRect(h, &rc);
            HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
            HGDIOBJ ob = SelectObject(mem, bm);
            GradRound(mem, rc, 0, C_BG1, C_BG2, 1);
            HBRUSH tb = CreateSolidBrush(RGB(255,255,255));
            RECT top = {0, 0, rc.right, 56}; FillRect(mem, &top, tb); DeleteObject(tb);
            HBRUSH line = CreateSolidBrush(C_LINE); RECT ln = {0, 55, rc.right, 56}; FillRect(mem, &ln, line); DeleteObject(line);
            Glow(mem, 34, 28, 24, C_CYAN);
            GradRound(mem, (RECT){14, 8, 54, 48}, 34, C_CYAN, C_VIOLET, 0);
            RECT lgr = {14, 8, 54, 48}; TextC(mem, L"犀", lgr, g_fontLogo, RGB(255,255,255), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT tr = {64, 6, 300, 34}; TextC(mem, L"犀照", tr, g_fontLogo, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            RECT sr = {64, 32, 380, 50}; TextC(mem, L"刑侦全流程 AI 办案中枢 · 纯 C 原生", sr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
            if (rc.right > 1240) {
                DrawPill(mem, 380, 15, L"SQLite 静态内置", C_CYAN);
                DrawPill(mem, 514, 15, L"SHA-256 审计链", C_VIOLET);
                DrawPill(mem, 648, 15, L"AI 建议需人工确认", C_BLUE);
            }
            SYSTEMTIME st; GetLocalTime(&st); wchar_t clock[32];
            _snwprintf(clock, 32, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
            RECT cr = {rc.right - 190, 16, rc.right - 142, 40}; TextC(mem, clock, cr, g_fontBtn, C_TEXT, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
            RECT gr = {rc.right - 186, 0, rc.right - 140, 56}; TextC(mem, L"⚙", gr, g_fontBig, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            TextC(mem, L"—", g_rcMin, g_fontBtn, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            TextC(mem, L"□", g_rcMax, g_fontBtn, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            TextC(mem, L"✕", g_rcClose, g_fontBtn, C_DIM, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            BitBlt(dc, 0, 0, rc.right, rc.bottom, mem, 0, 0, SRCCOPY);
            SelectObject(mem, ob); DeleteObject(bm); DeleteDC(mem);
            EndPaint(h, &ps); return 0;
        }
        case WM_TIMER: {
            if (w == 1) {
                static int tick = 0; tick++;
                RECT rc; GetClientRect(h, &rc);
                MoveParticles(rc.right, rc.bottom);
                AssistantTick();
                if (tick % 10 == 0 && g_dash && IsWindowVisible(g_dash)) InvalidateRect(g_dash, NULL, FALSE);
                if (tick % 20 == 0) InvalidateRect(h, &g_rcTop, FALSE);
                if (tick % 1800 == 0) {
                    /* 期限主动巡检（约每 60 秒）：4 小时内到期或已超期且未完成即分级提示 */
                    int urgent = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at <= datetime('now','localtime','+4 hours')", NULL, 0);
                    int over = DbInt("SELECT COUNT(*) FROM deadlines WHERE status<>'DONE' AND due_at < datetime('now','localtime')", NULL, 0);
                    static int lastSig = -1;
                    int sig = urgent * 31 + over;
                    if (urgent > 0 && sig != lastSig) {
                        lastSig = sig;
                        wchar_t wb[256];
                        _snwprintf(wb, 256, L"期限预警：4 小时内到期或已超期共 %d 项（其中超期 %d 项），请到\"期限\"模块处理。", urgent, over);
                        Detail(wb);
                    }
                }
            }
            return 0;
        }
        case WM_NCHITTEST: {
            POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)}; ScreenToClient(h, &pt);
            RECT rc; GetClientRect(h, &rc);
            int edge = 6;
            if (pt.y < 56) {
                if (PtInRect(&g_rcMin, pt) || PtInRect(&g_rcMax, pt) || PtInRect(&g_rcClose, pt) || (pt.x >= rc.right - 186 && pt.x < rc.right - 140)) return HTCLIENT;
                return HTCAPTION;
            }
            if (pt.x < edge) return HTLEFT;
            if (pt.x > rc.right - edge) return HTRIGHT;
            if (pt.y > rc.bottom - edge) return HTBOTTOM;
            return HTCLIENT;
        }
        case WM_LBUTTONUP: {
            POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (pt.y < 56) {
                if (PtInRect(&g_rcClose, pt)) { PostMessageW(h, WM_CLOSE, 0, 0); return 0; }
                if (PtInRect(&g_rcMin, pt)) { ShowWindow(h, SW_MINIMIZE); return 0; }
                if (PtInRect(&g_rcMax, pt)) { g_maxed = !g_maxed; ShowWindow(h, g_maxed ? SW_MAXIMIZE : SW_RESTORE); InvalidateRect(h, NULL, FALSE); return 0; }
                RECT rc; GetClientRect(h, &rc);
                if (pt.x >= rc.right - 186 && pt.x < rc.right - 140) { ShowGearMenu(h); return 0; }
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            POINT pt = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            if (pt.y < 56) { g_maxed = !g_maxed; ShowWindow(h, g_maxed ? SW_MAXIMIZE : SW_RESTORE); return 0; }
            return 0;
        }
        case WM_SELECT_MODULE: SelectModule((int)w); return 0;
        case WM_COMMAND: {
            int id = LOWORD(w);
            if (id >= IDC_BTN1 && id <= IDC_BTN6) { if (HIWORD(w) == BN_CLICKED) HandleAction(id - IDC_BTN1); return 0; }
            if (id == IDM_OPEN_DIR) { ShellExecuteW(h, L"open", g_dataDir, NULL, NULL, SW_SHOWNORMAL); return 0; }
            if (id == IDM_LOGIN) {
                if (DoLogin()) { g_logged_in = 1; Audit(g_user, "LOGIN", "user", g_user, "native-dialog"); }
                return 0;
            }
            if (id == IDM_PASSWORD) {
                const wchar_t* labels[] = {L"原密码", L"新密码（至少 10 位）"}; wchar_t v[2][1024] = {0};
                if (FormDlg(h, L"修改密码", labels, 2, v, -1)) {
                    char* o = W2U8_Alloc(v[0]); char* n = W2U8_Alloc(v[1]);
                    if (wcslen(v[1]) < 10) Msg(L"新密码至少 10 位");
                    else if (ChangePassword(g_user, o, n)) { Audit(g_user, "PASSWORD_CHANGED", "user", g_user, ""); Msg(L"密码已修改"); }
                    else Msg(L"原密码不正确");
                    free(o); free(n);
                }
                return 0;
            }
            if (id == IDM_ABOUT) {
                Msg(L"犀照 · 刑侦全流程 AI 办案中枢\n版本 7.0.2（纯 C / Win32 / SQLite 静态内置）\n\n"
                    L"· 原生窗口程序，不依赖 .NET、浏览器或网页\n"
                    L"· 案件数据保存在程序目录 data\\ 下\n"
                    L"· 审计采用 SHA-256 哈希链\n"
                    L"· AI/规则建议仅供参考，关键动作必须人工确认");
                return 0;
            }
            if (id == IDM_EXIT) { DestroyWindow(h); return 0; }
            return 0;
        }
        case WM_DRAWITEM: {
            DrawOwnerButton((const DRAWITEMSTRUCT*)l); return TRUE;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLOREDIT: {
            HDC dc = (HDC)w;
            SetTextColor(dc, GetDlgCtrlID((HWND)l) == IDC_DETAIL ? C_TEXT : C_DIM); SetBkColor(dc, RGB(255,255,255));
            return (LRESULT)g_brushPanel;
        }
        case WM_NOTIFY: {
            LPNMHDR nh = (LPNMHDR)l;
            if (nh->idFrom == IDC_LIST && nh->code == NM_CUSTOMDRAW) {
                LPNMLVCUSTOMDRAW cd = (LPNMLVCUSTOMDRAW)l;
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    int i = (int)cd->nmcd.dwItemSpec;
                    cd->clrTextBk = (i & 1) ? RGB(255,255,255) : RGB(248,250,255);
                    cd->clrText = C_TEXT;
                    if (cd->nmcd.uItemState & CDIS_SELECTED) { cd->clrTextBk = RGB(232,240,255); cd->clrText = C_BLUE; }
                    return CDRF_NEWFONT;
                }
                return CDRF_DODEFAULT;
            }
            if (nh->idFrom == IDC_LIST && nh->code == NM_DBLCLK) {
                if (g_module == 1) CaseDetail();
                else if (g_module == 8) ViewMeeting();
                else if (g_module == 7) ShowSuggestions();
                return 0;
            }
            return 0;
        }
        case WM_ERASEBKGND: return 1;
        case WM_CLOSE: DestroyWindow(h); return 0;
        case WM_DESTROY:
            KillTimer(h, 1);
            if (g_fontTitle) DeleteObject(g_fontTitle); if (g_fontSub) DeleteObject(g_fontSub);
            if (g_fontKpi) DeleteObject(g_fontKpi); if (g_fontLabel) DeleteObject(g_fontLabel);
            if (g_fontBtn) DeleteObject(g_fontBtn); if (g_fontBig) DeleteObject(g_fontBig); if (g_fontLogo) DeleteObject(g_fontLogo);
            if (g_brushPanel) DeleteObject(g_brushPanel);
            PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static HANDLE g_xz_instance_mutex = NULL;

/* 端口偏移：默认 0（正式端口 8765-8768）；XZ_PORT_OFFSET 用于并行调试实例。 */
static int XzReadPortOffset(void) {
    char pb[16] = {0};
    if (GetEnvironmentVariableA("XZ_PORT_OFFSET", pb, sizeof(pb)) <= 0) return 0;
    int off = atoi(pb);
    if (off < 0 || 8768 + off > 65535) return 0;
    return off;
}

/* 非阻塞错误日志（不使用模态对话框，避免无人值守/自动化启动被卡住） */
static void XzInstanceLog(const char* msg) {
    FILE* f = NULL;
    CreateDirectoryW(L"data", NULL);
    fopen_s(&f, "data\\instance.log", "ab");
    if (!f) return;
    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s\n",
            st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, msg ? msg : "");
    fclose(f);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show) {
    (void)prev; (void)cmd; (void)show;
    SetProcessDPIAware();
    /* 发布版自包含：以程序目录为工作目录，并优先使用内置 python/tools */
    {
        wchar_t exePath[MAX_PATH] = {0};
        GetModuleFileNameW(NULL, exePath, MAX_PATH);
        wchar_t* slash = wcsrchr(exePath, L'\\');
        if (slash) {
            *slash = 0;
            SetCurrentDirectoryW(exePath);
            CreateDirectoryW(L"data", NULL);
            wchar_t oldPath[32767] = {0};
            wchar_t newPath[32767];
            DWORD n = GetEnvironmentVariableW(L"PATH", oldPath, 32767);
            if (n > 0 && n < 32767)
                _snwprintf(newPath, 32767, L"%s\\python;%s\\tools;%s", exePath, exePath, oldPath);
            else
                _snwprintf(newPath, 32767, L"%s\\python;%s\\tools", exePath, exePath);
            newPath[32766] = 0;
            SetEnvironmentVariableW(L"PATH", newPath);
        }
    }
    /* 单实例互斥：同一端口组（8765+偏移）只允许一个进程，防止多个实例争抢同一数据库。
     * 环境变量 XZ_PORT_OFFSET 使用不同端口组，可创建隔离调试实例与其并存。 */
    int poff = XzReadPortOffset();
    {
        char mname[128];
        _snprintf(mname, sizeof(mname), "Local\\XizhaoC.Instance.v1.%d", 8765 + poff);
        mname[sizeof(mname) - 1] = 0;
        g_xz_instance_mutex = CreateMutexA(NULL, FALSE, mname);
        if (!g_xz_instance_mutex) {
            XzInstanceLog("create instance mutex failed");
            return 1;
        }
        if (GetLastError() == ERROR_ALREADY_EXISTS) {
            CloseHandle(g_xz_instance_mutex);
            g_xz_instance_mutex = NULL;
            XzInstanceLog("duplicate instance rejected: port group already owned");
            /* 尝试把已运行实例窗口带到前台，便于用户切换 */
            HWND old = FindWindowW(L"XzWebHost", NULL);
            if (old) {
                if (IsIconic(old)) ShowWindow(old, SW_RESTORE);
                SetForegroundWindow(old);
            }
            return 0;
        }
    }
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_LISTVIEW_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);
    if (!SqlInit()) { MessageBoxW(NULL, L"无法加载 SQLite（winsqlite3.dll）。请确认 Windows 10/11 环境。", L"犀照", MB_OK | MB_ICONERROR); if (g_xz_instance_mutex) CloseHandle(g_xz_instance_mutex); return 1; }
    if (!DbOpen()) { MessageBoxW(NULL, L"无法打开本地数据库 data\\xizhao.db", L"犀照", MB_OK | MB_ICONERROR); if (g_xz_instance_mutex) CloseHandle(g_xz_instance_mutex); return 1; }
    InterlockedExchange(&g_logged_in, 0);
    UILog(L"database ready, awaiting login");
    AiInit();
    TtsInit();
    AgentRecoverStaleProposals();
    {
        char serr[256] = {0};
        int okSync = 0, okAgent = 0, okIngest = 0, okVoice = 0;
        const wchar_t* which = NULL;
        if (SyncServerStart(8765 + poff, serr, sizeof(serr))) okSync = 1;
        else which = L"同步服务(8765)";
        if (!which) {
            if (AgentApiStart(8766 + poff, serr, sizeof(serr))) okAgent = 1;
            else which = L"Agent 服务(8766)";
        }
        if (!which) {
            if (IngestApiStart(8767 + poff, serr, sizeof(serr))) okIngest = 1;
            else which = L"入库服务(8767)";
        }
        if (!which) {
            if (VoiceIdentityApiStart(8768 + poff, serr, sizeof(serr))) okVoice = 1;
            else which = L"声纹服务(8768)";
        }
        if (which) {
            wchar_t werr[512] = {0};
            wchar_t msg[1024];
            if (serr[0]) MultiByteToWideChar(CP_UTF8, 0, serr, -1, werr, 512);
            _snwprintf(msg, 1024, L"%ls 启动失败：%ls", which, werr[0] ? werr : L"端口绑定失败");
            msg[1023] = 0;
            UILog(L"service startup failed: %ls", msg);
            {
                char u8[1024] = {0};
                int n = WideCharToMultiByte(CP_UTF8, 0, msg, -1, u8, sizeof(u8), NULL, NULL);
                if (n > 0) XzInstanceLog(u8);
            }
            /* 清理已启动的部分服务并退出，避免半启动/端口静默复用 */
            if (okVoice) VoiceIdentityApiStop();
            if (okIngest) IngestApiStop();
            if (okAgent) AgentApiStop();
            if (okSync) SyncServerStop();
            TtsShutdown();
            DbClose();
            if (g_xz_instance_mutex) { CloseHandle(g_xz_instance_mutex); g_xz_instance_mutex = NULL; }
            return 1;
        }
    }
    UILog(L"starting web ui");
    int rc = WebAppRun(inst);
    SyncServerStop();
    AgentApiStop();
    IngestApiStop();
    VoiceIdentityApiStop();
    DuplexStop();
    TtsShutdown();
    DbClose();
    if (g_xz_instance_mutex) { CloseHandle(g_xz_instance_mutex); g_xz_instance_mutex = NULL; }
    return rc;
}
