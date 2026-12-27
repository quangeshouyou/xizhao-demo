/* ================= 视觉主题（对齐康护 Agent：深色霓虹玻璃） ================= */
#define C_BG1      RGB(5,6,15)
#define C_BG2      RGB(10,14,28)
#define C_PANEL    RGB(20,24,40)
#define C_PANEL2   RGB(14,18,32)
#define C_LINE     RGB(40,46,66)
#define C_TEXT     RGB(232,236,245)
#define C_DIM      RGB(139,147,167)
#define C_CYAN     RGB(77,214,255)
#define C_VIOLET   RGB(167,139,250)
#define C_PINK     RGB(255,122,200)
#define C_GREEN    RGB(74,222,128)
#define C_AMBER    RGB(251,191,36)
#define C_RED      RGB(248,113,113)

static HFONT g_fontTitle, g_fontSub, g_fontKpi, g_fontLabel, g_fontBtn, g_fontBig;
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
    for (int i = 0; i < 10; i++) {
        int rr = rad - i * rad / 12; if (rr <= 0) break;
        COLORREF cc = Blend(C_BG1, c, 0.04f + 0.06f * i);
        HBRUSH br = CreateSolidBrush(cc);
        Ellipse(dc, cx - rr, cy - rr, cx + rr, cy + rr);
        DeleteObject(br);
    }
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
        HBRUSH br = CreateSolidBrush(Blend(C_BG1, c, 0.22f));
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
static LRESULT CALLBACK SideProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_PAINT) {
        PAINTSTRUCT ps; HDC dc = BeginPaint(h, &ps);
        RECT rc; GetClientRect(h, &rc);
        HDC mem = CreateCompatibleDC(dc); HBITMAP bm = CreateCompatibleBitmap(dc, rc.right, rc.bottom);
        HGDIOBJ ob = SelectObject(mem, bm);
        GradRound(mem, rc, 0, RGB(7,9,18), RGB(10,13,26), 1);
        Glow(mem, 34, 34, 26, C_CYAN);
        HBRUSH cb = CreateSolidBrush(C_CYAN);
        Ellipse(mem, 18, 18, 50, 50); DeleteObject(cb);
        HBRUSH cb2 = CreateSolidBrush(C_VIOLET);
        Ellipse(mem, 28, 28, 48, 48); DeleteObject(cb2);
        RECT tr = {60, 14, rc.right - 8, 38};
        TextC(mem, L"犀照", tr, g_fontTitle, C_TEXT, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        tr.top = 38; tr.bottom = 56;
        TextC(mem, L"刑侦全流程 AI 中枢", tr, g_fontSub, C_DIM, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
        int top = 84, ih = 46;
        for (int i = 0; i < MODULE_COUNT; i++) {
            RECT ir = {12, top + i * ih, rc.right - 12, top + i * ih + ih - 6};
            if (i == g_module) {
                GradRound(mem, ir, 12, RGB(18,40,62), RGB(38,28,62), 0);
                FrameRound(mem, ir, 12, RGB(60,70,100));
                HBRUSH bar = CreateSolidBrush(C_CYAN);
                RECT lb = {12, ir.top + 10, 15, ir.bottom - 10};
                FillRect(mem, &lb, bar); DeleteObject(bar);
            } else if (i == g_hover) {
                FillRound(mem, ir, 12, RGB(18,22,36));
            }
            COLORREF ic = i % 3 == 0 ? C_CYAN : i % 3 == 1 ? C_VIOLET : C_PINK;
            HBRUSH ib = CreateSolidBrush(RGB(16,20,34));
            Ellipse(mem, ir.left + 12, ir.top + 9, ir.left + 40, ir.top + 37);
            DeleteObject(ib);
            wchar_t ico[2] = {SIDE_ICONS[i], 0};
            RECT icr = {ir.left + 12, ir.top + 9, ir.left + 40, ir.top + 37};
            TextC(mem, ico, icr, g_fontBtn, ic, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            RECT txt = {ir.left + 50, ir.top, ir.right - 8, ir.bottom};
            TextC(mem, MODULES[i], txt, g_fontBtn, i == g_module ? C_TEXT : C_DIM, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
        int uy = rc.bottom - 66;
        HBRUSH ub = CreateSolidBrush(RGB(16,20,34)); Ellipse(mem, 20, uy, 56, uy + 36); DeleteObject(ub);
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
        FillRound(mem, note, 16, RGB(16,20,34)); FrameRound(mem, note, 16, C_LINE);
        RECT nt = {note.left + 18, note.top + 14, note.right - 18, note.bottom - 10};
        TextC(mem, L"安全与合规", nt, g_fontBtn, C_CYAN, DT_LEFT | DT_SINGLELINE);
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
    int first = (d->CtlID == IDC_BTN1);
    wchar_t t[64]; GetWindowTextW(d->hwndItem, t, 64);
    if (first) GradRound(d->hDC, r, 10, C_CYAN, C_VIOLET, 0);
    else { FillRound(d->hDC, r, 10, RGB(20,24,40)); FrameRound(d->hDC, r, 10, RGB(48,56,80)); }
    if (d->itemState & ODS_SELECTED) { FillRound(d->hDC, r, 10, RGB(30,36,56)); }
    TextC(d->hDC, t, r, g_fontBtn, first ? RGB(5,16,24) : C_TEXT, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
}
