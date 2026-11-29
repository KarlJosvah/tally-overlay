// Tally Overlay - Win32 (GDI) + SQLite, C++17, Windows 10+
//
//  Screen 1  Groups : list of groups, "+" to create one, Edit / Delete per group, click = open
//  Screen 2  Editor : unique group name, up to 12 unique elements, add / delete / drag to reorder, Save
//  Screen 3  Cards  : one card per element (fixed size, random muted colour, click or F1..F12 = +1)
//
//  Groups + elements live in %APPDATA%\TallyOverlay\tally.db. Counters are never saved.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shlobj.h>

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <functional>
#include <random>
#include <string>
#include <vector>

#include "sqlite3.h"

#ifdef _MSC_VER
  #pragma comment(lib, "comctl32.lib")
  #pragma comment(lib, "user32.lib")
  #pragma comment(lib, "gdi32.lib")
  #pragma comment(lib, "shell32.lib")
#endif

// ------------------------------------------------------------------ constants
static const wchar_t kClass[] = L"TallyOverlayMain";
static const wchar_t kTitle[] = L"Tally Overlay";
static const int kMaxElems = 12;

enum : UINT { WM_EDIT_ENTER = WM_APP + 1, WM_EDIT_ESC = WM_APP + 2, WM_SHOWAPP = WM_APP + 3 };
enum : int  { ID_NAME = 1, ID_ELEM = 2 };
static const UINT_PTR TIMER_FLASH = 1;
static const UINT_PTR TIMER_TICK  = 2;            // idle / fade ticker
static const int   kFullAlpha  = 255;
static const int   kFadedAlpha = 90;              // opacity once the overlay has been idle
static const ULONGLONG kIdleMs = 3000;            // idle time before fading

// theme
static const COLORREF C_BG       = RGB(30, 31, 34);
static const COLORREF C_HEADER   = RGB(40, 42, 46);
static const COLORREF C_LINE     = RGB(24, 25, 28);
static const COLORREF C_ROW      = RGB(46, 48, 53);
static const COLORREF C_ROWHOT   = RGB(58, 61, 67);
static const COLORREF C_BTN      = RGB(66, 69, 76);
static const COLORREF C_BTNHOT   = RGB(84, 88, 97);
static const COLORREF C_INPUT    = RGB(54, 56, 62);
static const COLORREF C_INPUTLN  = RGB(78, 81, 88);
static const COLORREF C_TEXT     = RGB(235, 236, 238);
static const COLORREF C_MUTED    = RGB(142, 146, 154);
static const COLORREF C_FAINT    = RGB(88, 91, 98);
static const COLORREF C_ACCENT   = RGB(64, 140, 255);
static const COLORREF C_ACCENTHT = RGB(96, 160, 255);
static const COLORREF C_DANGER   = RGB(236, 88, 88);
static const COLORREF C_SCROLL   = RGB(92, 95, 102);

// ---------------------------------------------------------------------- model
struct Group {
    int64_t id = 0;
    std::wstring name;
    std::vector<std::wstring> elems;
};

enum class Screen { Groups, Edit, Cards };
enum class HK { None, Back, Plus, Global, Close, GroupRow, GroupEdit, GroupDel, ElemRow, ElemDel, AddElem, Save, Card };
struct Hit {
    HK k = HK::None; int i = -1;
    bool operator==(const Hit& o) const { return k == o.k && i == o.i; }
    bool operator!=(const Hit& o) const { return !(*this == o); }
};

// -------------------------------------------------------------------- globals
static HINSTANCE g_hInst;
static HWND  g_hwnd, g_nameEdit, g_elemEdit;
static UINT  g_dpi = 96;
static int   g_W = 0, g_H = 0;                    // client size
static HFONT g_fNorm, g_fBold, g_fTitle, g_fBig, g_fSmall, g_fSmallB;
static HBRUSH g_brInput;
static HICON g_iconBig, g_iconSmall;
static sqlite3* g_db;

static Screen g_screen = Screen::Groups;
static std::vector<Group> g_groups;
static int  g_scroll = 0;
static Hit  g_hot, g_down;

// editor state
static int64_t g_editId = 0;
static std::vector<std::wstring> g_editElems;
static bool g_adding = false;
static std::wstring g_error;
static int  g_dragIdx = -1, g_dragY0 = 0;
static bool g_dragMoved = false;

// cards state (never persisted)
static int  g_cardGroup = -1;
static int  g_counts[kMaxElems];
static COLORREF g_cardCol[kMaxElems];
static ULONGLONG g_flashUntil[kMaxElems];
static int  g_pressCard = -1;
static bool g_global = false;                     // global hotkeys toggle
static bool g_hkOk[kMaxElems];

// overlay fade state
static ULONGLONG g_lastActive = 0;
static int g_alpha = kFullAlpha, g_alphaTarget = kFullAlpha;

static int S(int v) { return MulDiv(v, (int)g_dpi, 96); }
static RECT R(int l, int t, int r, int b) { RECT x{ l, t, r, b }; return x; }

// ------------------------------------------------------------------ string utils
static std::wstring Trim(const std::wstring& s) {
    size_t a = s.find_first_not_of(L" \t\r\n");
    if (a == std::wstring::npos) return L"";
    size_t b = s.find_last_not_of(L" \t\r\n");
    return s.substr(a, b - a + 1);
}
static std::wstring Lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(&s[0], (DWORD)s.size());
    return s;
}
static bool ContainsCI(const std::vector<std::wstring>& v, const std::wstring& name) {
    std::wstring l = Lower(name);
    for (auto& e : v) if (Lower(e) == l) return true;
    return false;
}

// ------------------------------------------------------------------- database
static bool RunStmt(const wchar_t* sql, const std::function<void(sqlite3_stmt*)>& bind) {
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare16_v2(g_db, sql, -1, &st, nullptr) == SQLITE_OK) {
        if (bind) bind(st);
        ok = sqlite3_step(st) == SQLITE_DONE;
    }
    sqlite3_finalize(st);
    return ok;
}

static bool DbOpen() {
    wchar_t appdata[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_APPDATA, nullptr, 0, appdata))) return false;
    std::wstring dir = std::wstring(appdata) + L"\\TallyOverlay";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\tally.db";
    if (sqlite3_open16(path.c_str(), &g_db) != SQLITE_OK) return false;
    sqlite3_exec(g_db,
        "CREATE TABLE IF NOT EXISTS grp("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " name TEXT NOT NULL UNIQUE COLLATE NOCASE);"
        "CREATE TABLE IF NOT EXISTS elem("
        " id INTEGER PRIMARY KEY AUTOINCREMENT,"
        " group_id INTEGER NOT NULL,"
        " name TEXT NOT NULL COLLATE NOCASE,"
        " position INTEGER NOT NULL,"
        " UNIQUE(group_id, name));",
        nullptr, nullptr, nullptr);
    return true;
}

static void DbLoadGroups() {
    g_groups.clear();
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare16_v2(g_db, L"SELECT id,name FROM grp ORDER BY id", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            Group g;
            g.id = sqlite3_column_int64(st, 0);
            const wchar_t* t = (const wchar_t*)sqlite3_column_text16(st, 1);
            g.name = t ? t : L"";
            g_groups.push_back(std::move(g));
        }
    }
    sqlite3_finalize(st);
    st = nullptr;
    if (sqlite3_prepare16_v2(g_db, L"SELECT group_id,name FROM elem ORDER BY group_id,position", -1, &st, nullptr) == SQLITE_OK) {
        while (sqlite3_step(st) == SQLITE_ROW) {
            int64_t gid = sqlite3_column_int64(st, 0);
            const wchar_t* t = (const wchar_t*)sqlite3_column_text16(st, 1);
            for (auto& g : g_groups) if (g.id == gid) { g.elems.push_back(t ? t : L""); break; }
        }
    }
    sqlite3_finalize(st);
}

static bool DbSaveGroup(Group& g) {
    if (sqlite3_exec(g_db, "BEGIN", nullptr, nullptr, nullptr) != SQLITE_OK) return false;
    bool ok;
    if (g.id == 0) {
        ok = RunStmt(L"INSERT INTO grp(name) VALUES(?)", [&](sqlite3_stmt* st) {
            sqlite3_bind_text16(st, 1, g.name.c_str(), -1, SQLITE_TRANSIENT); });
        if (ok) g.id = sqlite3_last_insert_rowid(g_db);
    } else {
        ok = RunStmt(L"UPDATE grp SET name=? WHERE id=?", [&](sqlite3_stmt* st) {
            sqlite3_bind_text16(st, 1, g.name.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 2, g.id); });
    }
    if (ok) ok = RunStmt(L"DELETE FROM elem WHERE group_id=?", [&](sqlite3_stmt* st) { sqlite3_bind_int64(st, 1, g.id); });
    for (size_t i = 0; ok && i < g.elems.size(); ++i) {
        ok = RunStmt(L"INSERT INTO elem(group_id,name,position) VALUES(?,?,?)", [&](sqlite3_stmt* st) {
            sqlite3_bind_int64(st, 1, g.id);
            sqlite3_bind_text16(st, 2, g.elems[i].c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(st, 3, (int)i); });
    }
    sqlite3_exec(g_db, ok ? "COMMIT" : "ROLLBACK", nullptr, nullptr, nullptr);
    return ok;
}

static void DbDeleteGroup(int64_t id) {
    RunStmt(L"DELETE FROM elem WHERE group_id=?", [&](sqlite3_stmt* st) { sqlite3_bind_int64(st, 1, id); });
    RunStmt(L"DELETE FROM grp WHERE id=?", [&](sqlite3_stmt* st) { sqlite3_bind_int64(st, 1, id); });
}

// ------------------------------------------------------------------- geometry
static int HeaderH() { return S(48); }
static int Mg()      { return S(12); }
static int GRowH()   { return S(50); }
static int GGap()    { return S(6); }
static int ERowH()   { return S(34); }
static int EGap()    { return S(4); }
static int CardW()   { return S(124); }
static int CardH()   { return S(84); }
static int CardGap() { return S(10); }

static int CardCount() {
    return (g_cardGroup >= 0 && g_cardGroup < (int)g_groups.size()) ? (int)g_groups[g_cardGroup].elems.size() : 0;
}
static int CardCols() {
    int avail = g_W - 2 * Mg();
    return std::max(1, (avail + CardGap()) / (CardW() + CardGap()));
}

// header buttons
static RECT BackRect()   { int s = S(32); return R(S(10), (HeaderH() - s) / 2, S(10) + s, (HeaderH() + s) / 2); }
static RECT CloseRect()  { int s = S(28); return R(g_W - S(10) - s, (HeaderH() - s) / 2, g_W - S(10), (HeaderH() + s) / 2); }
static RECT PlusRect()   { int s = S(32), e = CloseRect().left - S(6); return R(e - s, (HeaderH() - s) / 2, e, (HeaderH() + s) / 2); }
static RECT GlobalRect() { int w = S(126), h = S(28), e = CloseRect().left - S(6); return R(e - w, (HeaderH() - h) / 2, e, (HeaderH() + h) / 2); }

// groups screen
static RECT GroupRow(int i) {
    int t = HeaderH() + Mg() + i * (GRowH() + GGap()) - g_scroll;
    return R(Mg(), t, g_W - Mg(), t + GRowH());
}
static RECT GroupDelBtn(const RECT& r)  { return R(r.right - S(8) - S(62), r.top + (GRowH() - S(28)) / 2, r.right - S(8), r.top + (GRowH() - S(28)) / 2 + S(28)); }
static RECT GroupEditBtn(const RECT& r) { RECT d = GroupDelBtn(r); return R(d.left - S(6) - S(52), d.top, d.left - S(6), d.bottom); }

// editor screen
static RECT NameBox()   { int t = HeaderH() + S(28); return R(Mg(), t, g_W - Mg(), t + S(36)); }
static int  ErrY()      { return NameBox().bottom + S(4); }
static int  ElemLabelY(){ return ErrY() + S(22); }
static int  ListTop()   { return ElemLabelY() + S(24); }
static RECT SaveRect()  { return R(Mg(), g_H - Mg() - S(40), g_W - Mg(), g_H - Mg()); }
static int  ListBottom(){ return SaveRect().top - S(8); }
static RECT ElemRowR(int i) {
    int t = ListTop() + i * (ERowH() + EGap()) - g_scroll;
    return R(Mg(), t, g_W - Mg(), t + ERowH());
}
static RECT ElemDelBtn(const RECT& r) { return R(r.right - S(34), r.top, r.right, r.bottom); }
static RECT InnerEdit(const RECT& box) {
    int h = S(20);
    return R(box.left + S(12), box.top + ((box.bottom - box.top) - h) / 2, box.right - S(12), box.top + ((box.bottom - box.top) - h) / 2 + h);
}

// cards screen
static RECT CardRect(int i) {
    int cols = CardCols(), avail = g_W - 2 * Mg();
    int used = cols * CardW() + (cols - 1) * CardGap();
    int x0 = Mg() + std::max(0, (avail - used) / 2);
    int row = i / cols, col = i % cols;
    int l = x0 + col * (CardW() + CardGap());
    int t = HeaderH() + Mg() + row * (CardH() + CardGap()) - g_scroll;
    return R(l, t, l + CardW(), t + CardH());
}

// scrolling
static int ViewTop()    { return g_screen == Screen::Edit ? ListTop() : HeaderH(); }
static int ViewBottom() { return g_screen == Screen::Edit ? ListBottom() : g_H; }
static int ContentH() {
    switch (g_screen) {
    case Screen::Groups: return 2 * Mg() + (int)g_groups.size() * (GRowH() + GGap());
    case Screen::Edit: {
        int n = (int)g_editElems.size();
        return (n + (n < kMaxElems ? 1 : 0)) * (ERowH() + EGap());
    }
    case Screen::Cards: {
        int cols = CardCols(), n = CardCount();
        return 2 * Mg() + ((n + cols - 1) / cols) * (CardH() + CardGap());
    }
    }
    return 0;
}
static int MaxScroll() { return std::max(0, ContentH() - (ViewBottom() - ViewTop())); }
static void ClampScroll() { g_scroll = std::max(0, std::min(g_scroll, MaxScroll())); }
static void Redraw() { InvalidateRect(g_hwnd, nullptr, FALSE); }

// ---- overlay fade: after kIdleMs without hover or action the window dims; any activity brings it back
static void Touch() { g_lastActive = GetTickCount64(); g_alphaTarget = kFullAlpha; }

static void FadeTick() {
    ULONGLONG now = GetTickCount64();
    POINT p; GetCursorPos(&p);
    HWND under = WindowFromPoint(p);
    if (under && (under == g_hwnd || IsChild(g_hwnd, under))) g_lastActive = now;     // hovering
    g_alphaTarget = (now - g_lastActive > kIdleMs) ? kFadedAlpha : kFullAlpha;
    int a = g_alpha;
    if (a < g_alphaTarget)      a = std::min(g_alphaTarget, a + 50);    // fade in: fast
    else if (a > g_alphaTarget) a = std::max(g_alphaTarget, a - 8);     // fade out: slow
    if (a != g_alpha) {
        g_alpha = a;
        SetLayeredWindowAttributes(g_hwnd, 0, (BYTE)g_alpha, LWA_ALPHA);
    }
}

// ------------------------------------------------------------------ hit testing
static Hit HitTest(POINT p) {
    auto in = [&](const RECT& r) { return PtInRect(&r, p) != 0; };
    if (in(CloseRect())) return Hit{ HK::Close, -1 };
    switch (g_screen) {
    case Screen::Groups: {
        if (in(PlusRect())) return Hit{ HK::Plus, -1 };
        if (p.y < HeaderH()) break;
        for (int i = 0; i < (int)g_groups.size(); ++i) {
            RECT r = GroupRow(i);
            if (!in(r)) continue;
            if (in(GroupDelBtn(r)))  return Hit{ HK::GroupDel, i };
            if (in(GroupEditBtn(r))) return Hit{ HK::GroupEdit, i };
            return Hit{ HK::GroupRow, i };
        }
        break;
    }
    case Screen::Edit: {
        if (in(BackRect())) return Hit{ HK::Back, -1 };
        if (in(SaveRect())) return Hit{ HK::Save, -1 };
        if (p.y < ListTop() || p.y >= ListBottom()) break;
        int n = (int)g_editElems.size();
        for (int i = 0; i < n; ++i) {
            RECT r = ElemRowR(i);
            if (!in(r)) continue;
            if (in(ElemDelBtn(r))) return Hit{ HK::ElemDel, i };
            return Hit{ HK::ElemRow, i };
        }
        if (n < kMaxElems && !g_adding && in(ElemRowR(n))) return Hit{ HK::AddElem, -1 };
        break;
    }
    case Screen::Cards: {
        if (in(BackRect()))   return Hit{ HK::Back, -1 };
        if (in(GlobalRect())) return Hit{ HK::Global, -1 };
        if (p.y < HeaderH()) break;
        for (int i = 0; i < CardCount(); ++i) if (in(CardRect(i))) return Hit{ HK::Card, i };
        break;
    }
    }
    return Hit{};
}

// -------------------------------------------------------------------- drawing
static void RoundFill(HDC dc, const RECT& r, int rad, COLORREF fill, COLORREF border = CLR_INVALID) {
    HBRUSH b = CreateSolidBrush(fill);
    bool hasBorder = border != CLR_INVALID;
    HPEN p = hasBorder ? CreatePen(PS_SOLID, 1, border) : (HPEN)GetStockObject(NULL_PEN);
    HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
    if (hasBorder) RoundRect(dc, r.left, r.top, r.right, r.bottom, rad * 2, rad * 2);
    else           RoundRect(dc, r.left, r.top, r.right + 1, r.bottom + 1, rad * 2, rad * 2);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(b);
    if (hasBorder) DeleteObject(p);
}
static void Txt(HDC dc, const std::wstring& s, RECT r, HFONT f, COLORREF c, UINT fmt) {
    SelectObject(dc, f);
    SetTextColor(dc, c);
    DrawTextW(dc, s.c_str(), (int)s.size(), &r, fmt | DT_NOPREFIX);
}
static COLORREF Shade(COLORREF c, int d) {
    auto cl = [](int v) { return std::max(0, std::min(255, v)); };
    return RGB(cl(GetRValue(c) + d), cl(GetGValue(c) + d), cl(GetBValue(c) + d));
}
static COLORREF Mix(COLORREF a, COLORREF b, int pctA) {
    return RGB((GetRValue(a) * pctA + GetRValue(b) * (100 - pctA)) / 100,
               (GetGValue(a) * pctA + GetGValue(b) * (100 - pctA)) / 100,
               (GetBValue(a) * pctA + GetBValue(b) * (100 - pctA)) / 100);
}
static int Lum(COLORREF c) { return (299 * GetRValue(c) + 587 * GetGValue(c) + 114 * GetBValue(c)) / 1000; }

static const UINT CENTER = DT_CENTER | DT_VCENTER | DT_SINGLELINE;

static void PaintHeader(HDC dc, const std::wstring& title, bool back, int rightKind /*0 none,1 plus,2 global*/) {
    RECT hr = R(0, 0, g_W, HeaderH());
    HBRUSH b = CreateSolidBrush(C_HEADER); FillRect(dc, &hr, b); DeleteObject(b);
    RECT ln = R(0, HeaderH() - 1, g_W, HeaderH());
    b = CreateSolidBrush(C_LINE); FillRect(dc, &ln, b); DeleteObject(b);

    RECT cr = CloseRect(); bool hc = g_hot.k == HK::Close;
    RoundFill(dc, cr, S(8), hc ? C_DANGER : C_HEADER);
    Txt(dc, L"\u00D7", cr, g_fTitle, hc ? RGB(255, 255, 255) : C_MUTED, CENTER);

    int tl = S(14), tr = cr.left - S(8);
    if (back) {
        RECT br = BackRect();
        RoundFill(dc, br, S(8), g_hot.k == HK::Back ? C_BTNHOT : C_HEADER);
        Txt(dc, L"\u2190", br, g_fTitle, C_TEXT, CENTER);
        tl = br.right + S(8);
    }
    if (rightKind == 1) {
        RECT pr = PlusRect(); tr = pr.left - S(8);
        RoundFill(dc, pr, S(8), g_hot.k == HK::Plus ? C_ACCENTHT : C_ACCENT);
        Txt(dc, L"+", pr, g_fTitle, RGB(255, 255, 255), CENTER);
    } else if (rightKind == 2) {
        RECT gr = GlobalRect(); tr = gr.left - S(8);
        bool hot = g_hot.k == HK::Global;
        RoundFill(dc, gr, S(14), g_global ? (hot ? C_ACCENTHT : C_ACCENT) : (hot ? C_BTNHOT : C_BTN));
        Txt(dc, g_global ? L"Global keys: On" : L"Global keys: Off", gr, g_fSmallB, RGB(255, 255, 255), CENTER);
    }
    Txt(dc, title, R(tl, 0, std::max(tl, tr), HeaderH() - 1), g_fTitle, C_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

static void PaintScrollbar(HDC dc) {
    int mx = MaxScroll();
    if (mx <= 0) return;
    int vt = ViewTop(), vh = ViewBottom() - vt, ch = ContentH();
    int th = std::max(S(24), vh * vh / std::max(1, ch));
    int ty = vt + (int)((long long)g_scroll * (vh - th) / mx);
    RoundFill(dc, R(g_W - S(6), ty, g_W - S(2), ty + th), S(2), C_SCROLL);
}

static void PaintGroups(HDC dc) {
    int n = (int)g_groups.size();
    int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, HeaderH(), g_W, g_H);
    if (n == 0) {
        Txt(dc, L"No group yet", R(S(20), HeaderH() + S(70), g_W - S(20), HeaderH() + S(98)), g_fTitle, C_MUTED, CENTER);
        Txt(dc, L"Click + to create your first one", R(S(20), HeaderH() + S(98), g_W - S(20), HeaderH() + S(122)), g_fNorm, C_FAINT, CENTER);
    }
    for (int i = 0; i < n; ++i) {
        RECT r = GroupRow(i);
        if (r.bottom < HeaderH() || r.top > g_H) continue;
        bool hot = (g_hot.k == HK::GroupRow || g_hot.k == HK::GroupEdit || g_hot.k == HK::GroupDel) && g_hot.i == i;
        RoundFill(dc, r, S(8), hot ? C_ROWHOT : C_ROW);
        RECT eb = GroupEditBtn(r), db = GroupDelBtn(r);
        int textR = eb.left - S(8);
        Txt(dc, g_groups[i].name, R(r.left + S(14), r.top + S(7), textR, r.top + S(27)), g_fBold, C_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        size_t c = g_groups[i].elems.size();
        Txt(dc, std::to_wstring(c) + (c == 1 ? L" element" : L" elements"), R(r.left + S(14), r.top + S(27), textR, r.top + S(44)), g_fSmall, C_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        bool he = g_hot.k == HK::GroupEdit && g_hot.i == i, hd = g_hot.k == HK::GroupDel && g_hot.i == i;
        RoundFill(dc, eb, S(6), he ? C_BTNHOT : C_BTN);
        Txt(dc, L"Edit", eb, g_fSmallB, C_TEXT, CENTER);
        RoundFill(dc, db, S(6), hd ? C_DANGER : C_BTN);
        Txt(dc, L"Delete", db, g_fSmallB, hd ? RGB(255, 255, 255) : C_TEXT, CENTER);
    }
    RestoreDC(dc, saved);
    PaintScrollbar(dc);
    PaintHeader(dc, L"Groups", false, 1);
}

static void PaintEdit(HDC dc) {
    int n = (int)g_editElems.size();
    Txt(dc, L"GROUP NAME", R(Mg(), HeaderH() + S(8), g_W - Mg(), HeaderH() + S(26)), g_fSmallB, C_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RoundFill(dc, NameBox(), S(8), C_INPUT, GetFocus() == g_nameEdit ? C_ACCENT : C_INPUTLN);
    if (!g_error.empty())
        Txt(dc, g_error, R(Mg(), ErrY(), g_W - Mg(), ErrY() + S(18)), g_fSmall, C_DANGER, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    Txt(dc, L"ELEMENTS   " + std::to_wstring(n) + L" / " + std::to_wstring(kMaxElems) + (n >= kMaxElems ? L"  (max)" : L""),
        R(Mg(), ElemLabelY(), g_W - Mg(), ElemLabelY() + S(18)), g_fSmallB, C_MUTED, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, ListTop(), g_W, ListBottom());
    for (int i = 0; i < n; ++i) {
        RECT r = ElemRowR(i);
        if (r.bottom < ListTop() || r.top > ListBottom()) continue;
        bool dragging = g_dragIdx == i && g_dragMoved;
        bool hotRow = (g_hot.k == HK::ElemRow || g_hot.k == HK::ElemDel) && g_hot.i == i;
        if (dragging) RoundFill(dc, r, S(8), RGB(46, 70, 110), C_ACCENT);
        else          RoundFill(dc, r, S(8), hotRow ? C_ROWHOT : C_ROW);
        // drag handle: three small bars
        int cy = (r.top + r.bottom) / 2, th = std::max(1, S(2));
        HBRUSH hb = CreateSolidBrush(hotRow || dragging ? C_MUTED : C_FAINT);
        for (int k = -1; k <= 1; ++k) {
            RECT bar = R(r.left + S(12), cy + k * S(4) - th / 2, r.left + S(24), cy + k * S(4) - th / 2 + th);
            FillRect(dc, &bar, hb);
        }
        DeleteObject(hb);
        RECT db = ElemDelBtn(r);
        bool hd = g_hot.k == HK::ElemDel && g_hot.i == i;
        COLORREF dc_ = hd ? C_DANGER : (hotRow ? RGB(176, 179, 186) : RGB(84, 87, 94));   // faint until hovered
        Txt(dc, g_editElems[i], R(r.left + S(36), r.top, db.left - S(4), r.bottom), g_fNorm, C_TEXT, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        Txt(dc, L"\u00D7", db, g_fTitle, dc_, CENTER);
    }
    if (n < kMaxElems) {
        RECT r = ElemRowR(n);
        if (g_adding) {
            RoundFill(dc, r, S(8), C_INPUT, C_ACCENT);              // the EDIT control sits on top of it
        } else {
            bool hot = g_hot.k == HK::AddElem;
            RoundFill(dc, r, S(8), C_BG, hot ? C_ACCENT : RGB(70, 73, 80));
            Txt(dc, L"+  Add element", r, g_fNorm, hot ? C_TEXT : C_MUTED, CENTER);
        }
    }
    RestoreDC(dc, saved);
    PaintScrollbar(dc);

    RECT sr = SaveRect();
    RoundFill(dc, sr, S(8), g_hot.k == HK::Save ? C_ACCENTHT : C_ACCENT);
    Txt(dc, L"Save", sr, g_fBold, RGB(255, 255, 255), CENTER);
    PaintHeader(dc, g_editId == 0 ? L"New group" : L"Edit group", true, 0);
}

static void PaintCards(HDC dc) {
    int n = CardCount();
    int saved = SaveDC(dc);
    IntersectClipRect(dc, 0, HeaderH(), g_W, g_H);
    if (n == 0) {
        Txt(dc, L"This group has no element", R(S(20), HeaderH() + S(70), g_W - S(20), HeaderH() + S(98)), g_fTitle, C_MUTED, CENTER);
        Txt(dc, L"Go back and edit the group to add some", R(S(20), HeaderH() + S(98), g_W - S(20), HeaderH() + S(122)), g_fNorm, C_FAINT, CENTER);
    }
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < n; ++i) {
        RECT r = CardRect(i);
        if (r.bottom < HeaderH() || r.top > g_H) continue;
        COLORREF c = g_cardCol[i];
        bool hot = g_hot.k == HK::Card && g_hot.i == i;
        if (now < g_flashUntil[i] || g_pressCard == i) c = Shade(c, -30);
        else if (hot) c = Shade(c, 14);
        RoundFill(dc, r, S(12), c);
        COLORREF fg = Lum(c) > 140 ? RGB(24, 24, 24) : RGB(250, 250, 250);
        Txt(dc, g_groups[g_cardGroup].elems[i], R(r.left + S(10), r.top + S(8), r.right - S(10), r.top + S(42)), g_fBold, fg, DT_LEFT | DT_TOP | DT_WORDBREAK);
        Txt(dc, std::to_wstring(g_counts[i]), R(r.left + S(10), r.bottom - S(10) - S(32), r.right - S(46), r.bottom - S(10)), g_fBig, fg, DT_LEFT | DT_BOTTOM | DT_SINGLELINE | DT_END_ELLIPSIS);
        Txt(dc, L"F" + std::to_wstring(i + 1), R(r.right - S(48), r.bottom - S(10) - S(18), r.right - S(10), r.bottom - S(10)), g_fSmallB, Mix(fg, c, 70), DT_RIGHT | DT_BOTTOM | DT_SINGLELINE);
    }
    RestoreDC(dc, saved);
    PaintScrollbar(dc);
    PaintHeader(dc, g_cardGroup >= 0 && g_cardGroup < (int)g_groups.size() ? g_groups[g_cardGroup].name : L"", true, 2);
}

static void PaintAll(HDC dc) {
    RECT all = R(0, 0, g_W, g_H);
    HBRUSH b = CreateSolidBrush(C_BG); FillRect(dc, &all, b); DeleteObject(b);
    SetBkMode(dc, TRANSPARENT);
    switch (g_screen) {
    case Screen::Groups: PaintGroups(dc); break;
    case Screen::Edit:   PaintEdit(dc);   break;
    case Screen::Cards:  PaintCards(dc);  break;
    }
    // thin outline, since the window has no frame of its own
    HBRUSH ob = CreateSolidBrush(RGB(72, 76, 84)); FrameRect(dc, &all, ob); DeleteObject(ob);
}

// ------------------------------------------------------------------ icon (GDI)
static HICON MakeIcon(int sz) {
    HDC scr = GetDC(nullptr);
    HDC dc = CreateCompatibleDC(scr);
    HBITMAP color = CreateCompatibleBitmap(scr, sz, sz);
    HBITMAP mask = CreateBitmap(sz, sz, 1, 1, nullptr);
    RECT r{ 0, 0, sz, sz };
    HGDIOBJ old = SelectObject(dc, color);
    FillRect(dc, &r, (HBRUSH)GetStockObject(BLACK_BRUSH));
    HBRUSH face = CreateSolidBrush(C_ACCENT);
    HPEN pen = CreatePen(PS_SOLID, 1, C_ACCENT);
    HGDIOBJ ob = SelectObject(dc, face), op = SelectObject(dc, pen);
    Ellipse(dc, 1, 1, sz - 1, sz - 1);
    HPEN w = CreatePen(PS_SOLID, std::max(2, sz / 8), RGB(255, 255, 255));
    SelectObject(dc, w);
    MoveToEx(dc, sz / 2, sz / 4, nullptr); LineTo(dc, sz / 2, sz * 3 / 4 + 1);
    MoveToEx(dc, sz / 4, sz / 2, nullptr); LineTo(dc, sz * 3 / 4 + 1, sz / 2);
    SelectObject(dc, op); SelectObject(dc, ob);
    SelectObject(dc, mask);
    FillRect(dc, &r, (HBRUSH)GetStockObject(WHITE_BRUSH));
    SelectObject(dc, GetStockObject(BLACK_BRUSH));
    SelectObject(dc, GetStockObject(BLACK_PEN));
    Ellipse(dc, 1, 1, sz - 1, sz - 1);
    SelectObject(dc, old);
    ICONINFO ii{}; ii.fIcon = TRUE; ii.hbmColor = color; ii.hbmMask = mask;
    HICON ico = CreateIconIndirect(&ii);
    DeleteObject(face); DeleteObject(pen); DeleteObject(w);
    DeleteObject(color); DeleteObject(mask);
    DeleteDC(dc); ReleaseDC(nullptr, scr);
    return ico;
}

// ---------------------------------------------------------- edit controls
static void PositionEdits() {
    bool onEdit = g_screen == Screen::Edit;
    if (onEdit) {
        RECT e = InnerEdit(NameBox());
        MoveWindow(g_nameEdit, e.left, e.top, e.right - e.left, e.bottom - e.top, TRUE);
    }
    ShowWindow(g_nameEdit, onEdit ? SW_SHOW : SW_HIDE);

    bool showElem = false;
    if (onEdit && g_adding && (int)g_editElems.size() < kMaxElems) {
        RECT row = ElemRowR((int)g_editElems.size());
        if (row.top >= ListTop() && row.bottom <= ListBottom()) {      // hide while scrolled out of view
            RECT e = InnerEdit(row);
            MoveWindow(g_elemEdit, e.left, e.top, e.right - e.left, e.bottom - e.top, TRUE);
            showElem = true;
        }
    }
    ShowWindow(g_elemEdit, showElem ? SW_SHOW : SW_HIDE);
}

static void EnsureAddRowVisible() {
    int n = (int)g_editElems.size();
    int bottom = (n + 1) * (ERowH() + EGap());
    int view = ListBottom() - ListTop();
    if (bottom - g_scroll > view) g_scroll = bottom - view;
    ClampScroll();
}

// ------------------------------------------------------------------- actions
static void UnregisterGlobal() {
    for (int i = 0; i < kMaxElems; ++i)
        if (g_hkOk[i]) { UnregisterHotKey(g_hwnd, i + 1); g_hkOk[i] = false; }
}
static void RegisterGlobal() {
    UnregisterGlobal();
    if (!g_global || g_screen != Screen::Cards) return;
    int n = std::min(kMaxElems, CardCount());
    // F12 is reserved by Windows for debuggers and cannot be registered; it still works while focused.
    for (int i = 0; i < n; ++i) g_hkOk[i] = RegisterHotKey(g_hwnd, i + 1, MOD_NOREPEAT, VK_F1 + i) != 0;
}

static void SetScreen(Screen s) {
    if (g_screen == Screen::Cards && s != Screen::Cards) UnregisterGlobal();
    g_screen = s;
    g_scroll = 0;
    g_hot = Hit{}; g_down = Hit{};
    g_dragIdx = -1; g_dragMoved = false; g_pressCard = -1;
    if (s != Screen::Edit) g_adding = false;
    if (s == Screen::Cards) RegisterGlobal();
    PositionEdits();
    if (s != Screen::Edit) SetFocus(g_hwnd);
    Redraw();
}

static void OpenEdit(int gi) {
    std::wstring name;
    if (gi < 0) { g_editId = 0; g_editElems.clear(); }
    else        { g_editId = g_groups[gi].id; g_editElems = g_groups[gi].elems; name = g_groups[gi].name; }
    SetWindowTextW(g_nameEdit, name.c_str());
    SetWindowTextW(g_elemEdit, L"");
    g_error.clear();
    g_adding = false;
    SetScreen(Screen::Edit);
    SetFocus(g_nameEdit);
    SendMessageW(g_nameEdit, EM_SETSEL, 0, -1);
}

static std::mt19937& Rng() {
    static std::mt19937 rng = [] {
        std::random_device rd;
        std::seed_seq sq{ rd(), rd(), (unsigned)GetTickCount() };
        return std::mt19937(sq);
    }();
    return rng;
}
// each channel in [80,200] and the spread between channels at most 50 -> low contrast
static COLORREF RandomCardColor() {
    int base = 80 + (int)(Rng()() % 71);                 // 80..150
    int r = base + (int)(Rng()() % 51);                  // base..base+50  (<= 200)
    int g = base + (int)(Rng()() % 51);
    int b = base + (int)(Rng()() % 51);
    return RGB(r, g, b);
}

static void OpenCards(int gi) {
    g_cardGroup = gi;
    for (int i = 0; i < kMaxElems; ++i) { g_counts[i] = 0; g_flashUntil[i] = 0; g_cardCol[i] = RandomCardColor(); }
    SetScreen(Screen::Cards);
}

static void Bump(int i) {
    Touch();
    if (g_screen != Screen::Cards || i < 0 || i >= CardCount()) return;
    ++g_counts[i];
    g_flashUntil[i] = GetTickCount64() + 140;
    SetTimer(g_hwnd, TIMER_FLASH, 40, nullptr);
    Redraw();
}

static void StartAdding() {
    if ((int)g_editElems.size() >= kMaxElems) return;
    g_adding = true;
    SetWindowTextW(g_elemEdit, L"");
    EnsureAddRowVisible();
    PositionEdits();
    SetFocus(g_elemEdit);
    Redraw();
}
static void CancelAdding() {
    g_adding = false;
    SetWindowTextW(g_elemEdit, L"");
    PositionEdits();
    SetFocus(g_hwnd);
    Redraw();
}
static void CommitElement() {
    wchar_t buf[128]; GetWindowTextW(g_elemEdit, buf, 128);
    std::wstring nm = Trim(buf);
    if (nm.empty()) return;
    if (ContainsCI(g_editElems, nm)) { g_error = L"\"" + nm + L"\" is already in this group."; Redraw(); return; }
    g_editElems.push_back(nm);
    g_error.clear();
    SetWindowTextW(g_elemEdit, L"");
    if ((int)g_editElems.size() >= kMaxElems) { g_adding = false; SetFocus(g_hwnd); }   // full
    else EnsureAddRowVisible();                                                       // stay open for the next one
    PositionEdits();
    Redraw();
}

static void SaveGroup() {
    wchar_t buf[128]; GetWindowTextW(g_nameEdit, buf, 128);
    std::wstring nm = Trim(buf);
    if (nm.empty()) { g_error = L"Please enter a group name."; Redraw(); SetFocus(g_nameEdit); return; }
    std::wstring low = Lower(nm);
    for (auto& g : g_groups)
        if (g.id != g_editId && Lower(g.name) == low) { g_error = L"A group with this name already exists."; Redraw(); SetFocus(g_nameEdit); return; }
    Group g; g.id = g_editId; g.name = nm; g.elems = g_editElems;
    if (!DbSaveGroup(g)) { g_error = L"Could not save the group."; Redraw(); return; }
    DbLoadGroups();
    SetScreen(Screen::Groups);
}

static void Activate(const Hit& h) {
    switch (h.k) {
    case HK::Close:    DestroyWindow(g_hwnd); break;
    case HK::Back:     SetScreen(Screen::Groups); break;
    case HK::Plus:     OpenEdit(-1); break;
    case HK::Global:   g_global = !g_global; if (g_global) RegisterGlobal(); else UnregisterGlobal(); Redraw(); break;
    case HK::GroupRow: OpenCards(h.i); break;
    case HK::GroupEdit: OpenEdit(h.i); break;
    case HK::GroupDel: {
        if (h.i < 0 || h.i >= (int)g_groups.size()) break;
        std::wstring msg = L"Delete the group \"" + g_groups[h.i].name + L"\" and its " +
                           std::to_wstring(g_groups[h.i].elems.size()) + L" element(s)?";
        if (MessageBoxW(g_hwnd, msg.c_str(), L"Delete group", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) break;
        DbDeleteGroup(g_groups[h.i].id);
        DbLoadGroups();
        g_hot = Hit{};
        ClampScroll();
        Redraw();
        break;
    }
    case HK::ElemDel:
        if (h.i >= 0 && h.i < (int)g_editElems.size()) {
            g_editElems.erase(g_editElems.begin() + h.i);
            g_error.clear(); g_hot = Hit{};
            ClampScroll(); PositionEdits(); Redraw();
        }
        break;
    case HK::AddElem:  StartAdding(); break;
    case HK::Save:     SaveGroup(); break;
    default: break;
    }
}

// ------------------------------------------------------- edit control subclass
static LRESULT CALLBACK EditSub(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR) {
    if (m == WM_KEYDOWN) {
        if (w == VK_RETURN) { PostMessageW(GetParent(h), WM_EDIT_ENTER, (WPARAM)id, 0); return 0; }
        if (w == VK_ESCAPE) { PostMessageW(GetParent(h), WM_EDIT_ESC, (WPARAM)id, 0); return 0; }
    }
    if (m == WM_CHAR && (w == VK_RETURN || w == VK_ESCAPE)) return 0;      // no beep
    return DefSubclassProc(h, m, w, l);
}

// --------------------------------------------------------------------- window
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {            // any interaction wakes the overlay up
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_MOUSEWHEEL:
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_HOTKEY: case WM_COMMAND:
    case WM_EDIT_ENTER: case WM_EDIT_ESC: case WM_SHOWAPP: case WM_NCLBUTTONDOWN:
        Touch();
        break;
    }
    switch (msg) {
    // The window keeps WS_THICKFRAME only so Windows lets us resize it from the edges. When it loses (or gains)
    // activation, Windows repaints that frame in the inactive/active frame colour, which showed up as a white
    // border over our edges. Suppress all non-client painting; the thin outline is drawn by PaintAll().
    case WM_NCACTIVATE:
        return DefWindowProcW(hwnd, msg, wp, -1);      // lParam = -1: update the state but do not repaint the frame
    case WM_NCPAINT:
        return 0;
    case WM_NCCALCSIZE:                                // no non-client area: the client fills the whole window
        if (wp) return 0;
        break;
    case WM_NCHITTEST: {                               // frameless: our own resize borders + drag by the header
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        ScreenToClient(hwnd, &p);
        int b = S(6);
        bool L = p.x < b, Rr = p.x >= g_W - b, T = p.y < b, B = p.y >= g_H - b;
        if (T && L) return HTTOPLEFT;
        if (T && Rr) return HTTOPRIGHT;
        if (B && L) return HTBOTTOMLEFT;
        if (B && Rr) return HTBOTTOMRIGHT;
        if (L) return HTLEFT;
        if (Rr) return HTRIGHT;
        if (T) return HTTOP;
        if (B) return HTBOTTOM;
        if (p.y >= 0 && p.y < HeaderH() && HitTest(p).k == HK::None) return HTCAPTION;
        return HTCLIENT;
    }
    case WM_CREATE: {
        g_hwnd = hwnd;
        SetTimer(hwnd, TIMER_TICK, 40, nullptr);
        g_nameEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)ID_NAME, g_hInst, nullptr);
        g_elemEdit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | ES_AUTOHSCROLL, 0, 0, 10, 10, hwnd, (HMENU)(INT_PTR)ID_ELEM, g_hInst, nullptr);
        for (HWND e : { g_nameEdit, g_elemEdit }) {
            SendMessageW(e, WM_SETFONT, (WPARAM)g_fNorm, TRUE);
            SendMessageW(e, EM_SETLIMITTEXT, 40, 0);
        }
        SetWindowSubclass(g_nameEdit, EditSub, ID_NAME, 0);
        SetWindowSubclass(g_elemEdit, EditSub, ID_ELEM, 0);
        return 0;
    }
    case WM_SIZE:
        if (wp != SIZE_MINIMIZED) {
            g_W = LOWORD(lp); g_H = HIWORD(lp);
            ClampScroll();
            PositionEdits();
            Redraw();
        }
        return 0;
    case WM_GETMINMAXINFO: {
        MINMAXINFO* mm = (MINMAXINFO*)lp;
        mm->ptMinTrackSize.x = S(320);
        mm->ptMinTrackSize.y = S(380);
        return 0;
    }
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps; HDC hdc = BeginPaint(hwnd, &ps);
        if (g_W > 0 && g_H > 0) {
            HDC mem = CreateCompatibleDC(hdc);
            HBITMAP bmp = CreateCompatibleBitmap(hdc, g_W, g_H);
            HGDIOBJ old = SelectObject(mem, bmp);
            PaintAll(mem);
            BitBlt(hdc, 0, 0, g_W, g_H, mem, 0, 0, SRCCOPY);
            SelectObject(mem, old); DeleteObject(bmp); DeleteDC(mem);
        }
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_CTLCOLOREDIT: {
        HDC dc = (HDC)wp;
        SetTextColor(dc, C_TEXT);
        SetBkColor(dc, C_INPUT);
        return (LRESULT)g_brInput;
    }
    case WM_MOUSEMOVE: {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        TRACKMOUSEEVENT t{ sizeof t, TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&t);
        if (g_dragIdx >= 0) {                              // drag to reorder elements
            if (!g_dragMoved && abs(p.y - g_dragY0) > S(4)) g_dragMoved = true;
            if (g_dragMoved) {
                int n = (int)g_editElems.size(), stride = ERowH() + EGap();
                int num = p.y - ListTop() + g_scroll;
                int t2 = num < 0 ? 0 : std::min(n - 1, num / stride);
                if (t2 != g_dragIdx) {
                    std::wstring e = g_editElems[g_dragIdx];
                    g_editElems.erase(g_editElems.begin() + g_dragIdx);
                    g_editElems.insert(g_editElems.begin() + t2, e);
                    g_dragIdx = t2;
                }
                Redraw();
            }
            return 0;
        }
        Hit h = HitTest(p);
        if (h != g_hot) { g_hot = h; Redraw(); }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_hot = Hit{}; Redraw();
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT) {
            POINT p; GetCursorPos(&p); ScreenToClient(hwnd, &p);
            if (g_dragIdx >= 0 || HitTest(p).k != HK::None) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; }
        }
        break;
    case WM_LBUTTONDOWN: {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        Hit h = HitTest(p);
        g_down = h;
        if (h.k == HK::ElemRow) {
            g_dragIdx = h.i; g_dragY0 = p.y; g_dragMoved = false;
            SetCapture(hwnd);
        } else if (h.k == HK::Card) {
            g_pressCard = h.i;
            Bump(h.i);                                     // click = +1
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT p{ GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
        if (GetCapture() == hwnd) ReleaseCapture();
        bool wasDrag = g_dragIdx >= 0;
        g_dragIdx = -1; g_dragMoved = false; g_pressCard = -1;
        Hit down = g_down; g_down = Hit{};
        Redraw();
        if (!wasDrag) {
            Hit h = HitTest(p);
            if (h == down && h.k != HK::None && h.k != HK::Card) Activate(h);
        }
        return 0;
    }
    case WM_MOUSEWHEEL:
        g_scroll -= GET_WHEEL_DELTA_WPARAM(wp) * S(48) / WHEEL_DELTA;
        ClampScroll(); PositionEdits(); Redraw();
        return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
        // F1..F12 -> +1 on the matching card (ignore key repeat; ignore Alt+F4 etc.)
        if (g_screen == Screen::Cards && wp >= VK_F1 && wp <= VK_F12 && !(lp & (1 << 29))) {
            if (!(lp & (1 << 30))) Bump((int)(wp - VK_F1));
            return 0;
        }
        break;
    case WM_HOTKEY:
        Bump((int)wp - 1);
        return 0;
    case WM_TIMER:
        if (wp == TIMER_TICK) { FadeTick(); return 0; }
        if (wp == TIMER_FLASH) {
            ULONGLONG now = GetTickCount64(); bool any = false;
            for (int i = 0; i < kMaxElems; ++i) if (g_flashUntil[i] > now) any = true;
            if (!any) KillTimer(hwnd, TIMER_FLASH);
            Redraw();
        }
        return 0;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if ((id == ID_NAME || id == ID_ELEM) && code == EN_CHANGE) { if (!g_error.empty()) { g_error.clear(); Redraw(); } }
        if ((id == ID_NAME || id == ID_ELEM) && (code == EN_SETFOCUS || code == EN_KILLFOCUS)) Redraw();
        return 0;
    }
    case WM_EDIT_ENTER:
        if (wp == ID_ELEM) CommitElement();
        else if (wp == ID_NAME) StartAdding();             // Enter in the name field jumps to adding elements
        return 0;
    case WM_EDIT_ESC:
        if (wp == ID_ELEM) CancelAdding();
        return 0;
    case WM_SHOWAPP:
        ShowWindow(hwnd, IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
        SetForegroundWindow(hwnd);
        return 0;
    case WM_DESTROY:
        UnregisterGlobal();
        KillTimer(hwnd, TIMER_FLASH);
        KillTimer(hwnd, TIMER_TICK);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// ------------------------------------------------------------------------ entry
static HFONT MkFont(int px, int weight) {
    return CreateFontW(-S(px), 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                       CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
}

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR, int nShow) {
    g_hInst = hInst;

    HANDLE mutex = CreateMutexW(nullptr, TRUE, L"Local\\TallyOverlay.SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND other = FindWindowW(kClass, nullptr);
        if (other) PostMessageW(other, WM_SHOWAPP, 0, 0);
        return 0;
    }

    SetProcessDPIAware();
    HDC sdc = GetDC(nullptr); g_dpi = (UINT)GetDeviceCaps(sdc, LOGPIXELSX); ReleaseDC(nullptr, sdc);
    INITCOMMONCONTROLSEX icc{ sizeof icc, ICC_STANDARD_CLASSES };
    InitCommonControlsEx(&icc);

    g_fNorm   = MkFont(14, FW_NORMAL);
    g_fBold   = MkFont(14, FW_SEMIBOLD);
    g_fTitle  = MkFont(18, FW_SEMIBOLD);
    g_fBig    = MkFont(26, FW_BOLD);
    g_fSmall  = MkFont(12, FW_NORMAL);
    g_fSmallB = MkFont(12, FW_SEMIBOLD);
    g_brInput = CreateSolidBrush(C_INPUT);

    if (!DbOpen()) {
        MessageBoxW(nullptr, L"Could not open the SQLite database in %APPDATA%\\TallyOverlay.", kTitle, MB_ICONERROR);
        return 1;
    }
    DbLoadGroups();
    g_iconBig = MakeIcon(GetSystemMetrics(SM_CXICON));
    g_iconSmall = MakeIcon(GetSystemMetrics(SM_CXSMICON));

    WNDCLASSEXW wc{ sizeof wc };
    wc.lpfnWndProc = WndProc; wc.hInstance = hInst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;                      // everything is painted in WM_PAINT
    wc.lpszClassName = kClass;
    wc.hIcon = g_iconBig; wc.hIconSm = g_iconSmall;
    RegisterClassExW(&wc);

    // frameless floating overlay: always on top, no taskbar button, starts in the top-right corner
    const DWORD style = WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN;       // THICKFRAME only enables edge resizing
    const DWORD ex = WS_EX_TOPMOST | WS_EX_LAYERED | WS_EX_TOOLWINDOW;
    int w = S(420), h = S(540);
    RECT wa; SystemParametersInfoW(SPI_GETWORKAREA, 0, &wa, 0);
    int x = wa.right - w - S(16), y = wa.top + S(16);

    HWND hwnd = CreateWindowExW(ex, kClass, kTitle, style, x, y, w, h, nullptr, nullptr, hInst, nullptr);
    if (!hwnd) return 1;
    SetLayeredWindowAttributes(hwnd, 0, (BYTE)kFullAlpha, LWA_ALPHA);
    g_lastActive = GetTickCount64();
    ShowWindow(hwnd, nShow);
    UpdateWindow(hwnd);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    sqlite3_close(g_db);
    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
