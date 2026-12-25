// GIF Snip: a GIF mode for the Windows Snipping Tool, with its own recorder and editor.
//   GifSnip.exe            wait in the background and add the button (right-click it for options)
//   GifSnip.exe /install   copy to the user's programs folder, start with Windows, and run
//   For ModNest (or anything else that manages the file itself; the exe stays where it is):
//     /enable    start with Windows from here, add the Start menu entry, and run
//     /disable   close, and undo all of that
//     /stop      close, waiting until the file can be replaced (before an update)
//     /start     run again, keeping the user's "Start with Windows" choice (after an update)
//   These return 0 on success, 1 when it's still open (an unsaved GIF) or something failed.
//   GifSnip.exe /snip      also start picking an area now
//   GifSnip.exe file.gif   also open that GIF in the editor
// The Snipping Tool itself is not modified; its buttons are located through UI Automation.
#include "engine.h"
#include "preload.h"
#include <windowsx.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <uiautomation.h>
#include <utility>

using Gdiplus::Color;
using Gdiplus::Graphics;
using Gdiplus::PointF;
using Gdiplus::RectF;
using Gdiplus::SolidBrush;
using std::wstring;

enum AppMsg { M_SNIP = WM_APP + 1, M_AREA, M_RECORDED, M_CANCEL, M_OPEN, M_SPOT, M_UNMUTE, M_OPTIONS, M_QUIT, M_JOB };
constexpr COLORREF KEY = RGB(1, 2, 3);   // the see-through colour in the area picker
constexpr size_t SIZE_LIMIT = 10'000'000;
constexpr wchar_t TITLE[] = L"GIF Snip";

static HINSTANCE inst;
static HWND app;
static HANDLE wake;   // set when a Snipping Tool window may have appeared
static HANDLE reload;   // set when the Snipping Tool's files may have left memory

static Color rgb(u32 c) { return Color(0xFF000000 | c); }

template <class T> struct Com {   // minimal COM smart pointer
    T *p = nullptr;
    Com() = default;
    Com(const Com &) = delete;
    ~Com() { if (p) p->Release(); }
    T **operator&() { return &p; }
    T *operator->() const { return p; }
    explicit operator bool() const { return p; }
};

// "GIFs", right beside the Screenshots folder the Snipping Tool saves to, wherever that is.
static wstring gifDir() {
    wstring dir;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Screenshots, 0, nullptr, &p))) dir = wstring(p).substr(0, wstring(p).find_last_of(L'\\'));
    CoTaskMemFree(p);
    p = nullptr;
    if (dir.empty() && SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    dir += L"\\GIFs";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    return dir;
}

static wstring defaultName() {
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t s[64];
    swprintf(s, 64, L"snip_%04d-%02d-%02d_%02d-%02d-%02d.gif", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return s;
}

// Puts the file itself on the clipboard, so pasting keeps the animation.
static bool copyFile(HWND owner, const wstring &path) {
    const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GHND, bytes);
    if (!mem) return false;
    auto *d = static_cast<DROPFILES *>(GlobalLock(mem));
    d->pFiles = sizeof(DROPFILES);
    d->fWide = TRUE;
    memcpy(d + 1, path.c_str(), path.size() * sizeof(wchar_t));
    GlobalUnlock(mem);
    bool open = false;
    for (int i = 0; i < 20 && !(open = OpenClipboard(owner)); i++) Sleep(25);
    const bool ok = open && EmptyClipboard() && SetClipboardData(CF_HDROP, mem);
    if (open) CloseClipboard();
    if (!ok) GlobalFree(mem);
    return ok;
}

// ------------------------------------------------------------------ windows and buttons

enum Style { PLAIN, ACCENT, RED, LABEL, CHECK, DROP };

struct Button {
    int id;
    Style style;
    wstring text;
    RectF r{};
    bool on = true, checked = false, show = true;
};

static float textWidth(const wstring &s, float px, bool bold = false) {
    static Gdiplus::Bitmap bmp(1, 1);
    static Graphics g(&bmp);
    Gdiplus::Font f(bold ? L"Segoe UI Semibold" : L"Segoe UI", px, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    RectF box;
    g.MeasureString(s.c_str(), -1, &f, PointF(0, 0), Gdiplus::StringFormat::GenericTypographic(), &box);
    return box.Width;
}

static void drawText(Graphics &g, const wstring &s, float px, Color c, const RectF &r, Gdiplus::StringAlignment align, bool bold = false) {
    Gdiplus::Font f(bold ? L"Segoe UI Semibold" : L"Segoe UI", px, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
    fmt.SetAlignment(align);
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    SolidBrush b(c);
    g.DrawString(s.c_str(), -1, &f, r, &fmt, &b);
}

static void fillRound(Graphics &g, const RectF &r, float radius, Color c) {
    Gdiplus::GraphicsPath p;
    const float d = radius * 2;
    p.AddArc(r.X, r.Y, d, d, 180, 90);
    p.AddArc(r.GetRight() - d, r.Y, d, d, 270, 90);
    p.AddArc(r.GetRight() - d, r.GetBottom() - d, d, d, 0, 90);
    p.AddArc(r.X, r.GetBottom() - d, d, d, 90, 90);
    p.CloseFigure();
    SolidBrush b(c);
    g.FillPath(&b, &p);
}

// The red dot and "GIF" shared by the Snipping Tool button and the picker's bar.
static void gifMark(Graphics &g, const RectF &r, float k, u32 ink) {
    const float px = 13 * k, t = textWidth(L"GIF", px, true), dot = 8 * k, gap = 6 * k, x = r.X + (r.Width - dot - gap - t) / 2;
    SolidBrush red(rgb(0xFF4D4D));
    g.FillEllipse(&red, x, r.Y + (r.Height - dot) / 2, dot, dot);
    drawText(g, L"GIF", px, rgb(ink), {x + dot + gap, r.Y, t + 4 * k, r.Height}, Gdiplus::StringAlignmentNear, true);
}

class Window {   // flicker-free window with simple flat buttons; deletes itself when destroyed
public:
    HWND h = nullptr;
    float k = 1;   // display scale
    std::vector<Button> buttons;

    virtual ~Window() {
        if (dc) { SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc); }
    }

    void create(DWORD ex, DWORD style, const wchar_t *title, RECT r, HWND owner) {
        static const ATOM cls = [] {
            WNDCLASSEXW c{sizeof c};
            c.style = CS_DBLCLKS;
            c.lpfnWndProc = proc;
            c.hInstance = inst;
            c.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
            c.lpszClassName = L"GifSnipWindow";
            return RegisterClassExW(&c);
        }();
        CreateWindowExW(ex, MAKEINTATOM(cls), title, style, r.left, r.top, r.right - r.left, r.bottom - r.top, owner, nullptr, inst, this);
    }

    Button &at(int id) { for (auto &b : buttons) if (b.id == id) return b; return buttons.front(); }
    void redraw() { InvalidateRect(h, nullptr, FALSE); }

    // Places buttons left to right starting at x; returns the x after the last one.
    float flow(float x, float y, float height, std::initializer_list<int> ids, float gap = 8) {
        for (int id : ids) {
            Button &b = at(id);
            if (!b.show) { b.r = {}; continue; }
            float w = textWidth(b.text, 14 * k, b.style == ACCENT || b.style == RED);
            w += (b.style == LABEL ? 0 : b.style == CHECK ? 24 : b.style == DROP ? 34 : b.style == ACCENT ? 40 : 26) * k;
            b.r = {std::round(x), std::round(y), std::ceil(w), std::round(height)};
            x += b.r.Width + gap * k;
        }
        return x;
    }

protected:
    virtual void paint(Graphics &, HDC, const RECT &) {}
    virtual void click(int) {}
    virtual LRESULT handle(UINT m, WPARAM w, LPARAM l) { return DefWindowProcW(h, m, w, l); }
    virtual u32 background() { return 0x1F1F1F; }

    int menu(const Button &b, const std::vector<wstring> &items, const wstring &current) {
        HMENU menu = CreatePopupMenu();
        for (size_t i = 0; i < items.size(); i++)
            AppendMenuW(menu, items[i] == current ? MF_CHECKED : MF_STRING, i + 1, items[i].c_str());
        POINT p{LONG(b.r.X), LONG(b.r.GetBottom() + 2)};
        ClientToScreen(h, &p);
        // a menu needs a foreground owner to close properly; bars that refuse focus borrow the app window
        HWND owner = GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_NOACTIVATE ? app : h;
        SetForegroundWindow(owner);
        const int pick = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, owner, nullptr);
        DestroyMenu(menu);
        return pick - 1;
    }

private:
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    int bw = 0, bh = 0, hot = 0, pressed = 0;
    bool tracking = false;

    int hit(LPARAM l) {
        const float x = float(GET_X_LPARAM(l)), y = float(GET_Y_LPARAM(l));
        for (auto &b : buttons) if (b.show && b.on && b.style != LABEL && b.r.Contains(x, y)) return b.id;
        return 0;
    }

    void drawButton(Graphics &g, const Button &b) {
        const bool lit = b.id == hot;
        const float px = 14 * k;
        const Color ink = rgb(!b.on ? 0x707070 : b.style == ACCENT ? 0x00263A : 0xF3F3F3);
        if (b.style == LABEL) return drawText(g, b.text, px, rgb(0xA0A0A0), b.r, Gdiplus::StringAlignmentNear);
        if (b.style == CHECK) {
            const float s = 16 * k, y = b.r.Y + (b.r.Height - s) / 2;
            fillRound(g, {b.r.X, y, s, s}, 3 * k, rgb(b.checked ? 0x4CC2FF : lit ? 0x5A5A5A : 0x444444));
            if (b.checked) {
                Gdiplus::Pen pen(rgb(0x00263A), 2 * k);
                const PointF p[] = {{b.r.X + 4 * k, y + 8 * k}, {b.r.X + 7 * k, y + 11 * k}, {b.r.X + 12 * k, y + 5 * k}};
                g.DrawLines(&pen, p, 3);
            }
            return drawText(g, b.text, px, ink, {b.r.X + 24 * k, b.r.Y, b.r.Width, b.r.Height}, Gdiplus::StringAlignmentNear);
        }
        u32 fill = b.style == ACCENT ? (lit ? 0x7AD2FF : 0x4CC2FF) : b.style == RED ? (lit ? 0xFF7070 : 0xE84545)
                 : lit || b.checked ? 0x4A4A4A : b.style == DROP ? 0x2B2B2B : 0x383838;
        if (!b.on) fill = 0x303030;
        fillRound(g, b.r, 4 * k, rgb(fill));
        if (b.style != DROP) return drawText(g, b.text, px, ink, b.r, Gdiplus::StringAlignmentCenter, b.style == ACCENT || b.style == RED);
        drawText(g, b.text, px, ink, {b.r.X + 10 * k, b.r.Y, b.r.Width, b.r.Height}, Gdiplus::StringAlignmentNear);
        Gdiplus::Pen pen(rgb(0xA0A0A0), 1.5f * k);
        const float x = b.r.GetRight() - 16 * k, y = b.r.Y + b.r.Height / 2 - 2 * k;
        const PointF p[] = {{x, y}, {x + 4 * k, y + 4 * k}, {x + 8 * k, y}};
        g.DrawLines(&pen, p, 3);
    }

    void onPaint() {
        PAINTSTRUCT ps;
        HDC out = BeginPaint(h, &ps);
        RECT c;
        GetClientRect(h, &c);
        if (c.right > 0 && c.bottom > 0) {
            if (c.right != bw || c.bottom != bh) {
                if (!dc) dc = CreateCompatibleDC(out);
                HBITMAP fresh = CreateCompatibleBitmap(out, c.right, c.bottom);
                HGDIOBJ prev = SelectObject(dc, fresh);
                if (bmp) DeleteObject(bmp); else oldBmp = prev;
                bmp = fresh;
                bw = c.right;
                bh = c.bottom;
                ps.rcPaint = c;
            }
            const RECT &r = ps.rcPaint;
            {
                Graphics g(dc);
                g.SetClip(Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
                g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
                g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
                g.Clear(rgb(background()));
                paint(g, dc, r);
                for (auto &b : buttons)
                    if (b.show && b.r.X < r.right && b.r.GetRight() > r.left && b.r.Y < r.bottom && b.r.GetBottom() > r.top) drawButton(g, b);
            }
            BitBlt(out, r.left, r.top, r.right - r.left, r.bottom - r.top, dc, r.left, r.top, SRCCOPY);
        }
        EndPaint(h, &ps);
    }

    static LRESULT CALLBACK proc(HWND h, UINT m, WPARAM w, LPARAM l) {
        auto *self = reinterpret_cast<Window *>(GetWindowLongPtrW(h, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            self = static_cast<Window *>(reinterpret_cast<CREATESTRUCTW *>(l)->lpCreateParams);
            self->h = h;
            self->k = GetDpiForWindow(h) / 96.f;
            SetWindowLongPtrW(h, GWLP_USERDATA, LONG_PTR(self));
        }
        if (!self) return DefWindowProcW(h, m, w, l);
        switch (m) {
        case WM_PAINT: self->onPaint(); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEMOVE: {
            const int now = self->hit(l);
            if (now != self->hot) { self->hot = now; self->redraw(); }
            if (!self->tracking) { TRACKMOUSEEVENT t{sizeof t, TME_LEAVE, h, 0}; self->tracking = TrackMouseEvent(&t); }
            break;
        }
        case WM_MOUSELEAVE: self->tracking = false; if (self->hot) { self->hot = 0; self->redraw(); } break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK: if ((self->pressed = self->hit(l))) return 0; break;
        case WM_LBUTTONUP: {
            const int id = std::exchange(self->pressed, 0);
            if (id) { if (id == self->hit(l)) self->click(id); return 0; }
            break;
        }
        case WM_SETCURSOR: if (self->hot && LOWORD(l) == HTCLIENT) { SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE; } break;
        case WM_NCDESTROY: SetWindowLongPtrW(h, GWLP_USERDATA, 0); delete self; return 0;
        }
        return self->handle(m, w, l);
    }
};

static void roundCorners(HWND h) {
    const int v = 2;
    DwmSetWindowAttribute(h, 33, &v, sizeof v);
}

static RECT workArea(RECT r) {
    MONITORINFO mi{sizeof mi};
    GetMonitorInfoW(MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST), &mi);
    return mi.rcWork;
}

// ------------------------------------------------------------------ picking an area

class Tip : public Window {   // stands where the Snipping Tool's toolbar was; becomes the size label while dragging
public:
    wstring size;
    explicit Tip(HWND owner) {
        create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, WS_POPUP, L"", {0, 0, 10, 10}, owner);
        roundCorners(h);
        POINT c;
        GetCursorPos(&c);
        MONITORINFO mi{sizeof mi};
        const HMONITOR mon = MonitorFromPoint(c, MONITOR_DEFAULTTONEAREST);
        GetMonitorInfoW(mon, &mi);
        const RECT &m = mi.rcMonitor;
        SetWindowPos(h, nullptr, m.left, m.top, 10, 10, SWP_NOZORDER | SWP_NOACTIVATE);
        k = GetDpiForWindow(h) / 96.f;
        buttons = {{1, LABEL, L"Drag to record an area"}, {2, PLAIN, L"Open a GIF"}, {3, PLAIN, L"✕"}};
        const int w = int(flow(62 * k, 8 * k, 32 * k, {1, 2, 3}, 10) - 2 * k);
        SetWindowPos(h, nullptr, (m.left + m.right - w) / 2, m.top + int(13 * k), w, int(48 * k), SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
    void show(const RECT &r) {   // screen coordinates
        for (auto &b : buttons) b.show = false;
        size = std::to_wstring(r.right - r.left) + L" × " + std::to_wstring(r.bottom - r.top);
        const int hh = int(34 * k), w = int(textWidth(size, 14 * k) + 26 * k);
        SetWindowPos(h, nullptr, r.left, std::max<int>(GetSystemMetrics(SM_YVIRTUALSCREEN), r.top - hh - int(8 * k)), w, hh, SWP_NOZORDER | SWP_NOACTIVATE);
        redraw();
    }
    void click(int id) override { PostMessageW(app, id == 2 ? M_OPEN : M_CANCEL, 0, 0); }
    void paint(Graphics &g, HDC, const RECT &) override {
        RECT c;
        GetClientRect(h, &c);
        if (size.empty()) gifMark(g, {14 * k, 0, 40 * k, float(c.bottom)}, k, 0xFFFFFF);
        else drawText(g, size, 14 * k, rgb(0xF3F3F3), {0, 0, float(c.right), float(c.bottom)}, Gdiplus::StringAlignmentCenter);
    }
};

class Picker : public Window {
public:
    Picker() {
        ox = GetSystemMetrics(SM_XVIRTUALSCREEN);
        oy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const int w = GetSystemMetrics(SM_CXVIRTUALSCREEN), hh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED, WS_POPUP, L"GIF area", {ox, oy, ox + w, oy + hh}, nullptr);
        SetLayeredWindowAttributes(h, KEY, 155 /* as dark as the Snipping Tool */, LWA_ALPHA | LWA_COLORKEY);
        ShowWindow(h, SW_SHOW);
        SetForegroundWindow(h);
        tip = new Tip(h);
        GetAsyncKeyState(VK_ESCAPE);
        SetTimer(h, 1, 40, nullptr);   // Esc must work even if Windows keeps the focus elsewhere
    }

private:
    int ox, oy;
    bool dragging = false;
    POINT from{};
    RECT sel{};
    Tip *tip;   // owned window: Windows destroys it together with this one

    static RECT span(POINT a, POINT b) { return {std::min(a.x, b.x), std::min(a.y, b.y), std::max(a.x, b.x), std::max(a.y, b.y)}; }

    // Plain GDI straight to the window: only the changed strips are touched, even across several monitors.
    LRESULT handle(UINT m, WPARAM w, LPARAM l) override {
        const POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        switch (m) {
        case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_CROSS)); return TRUE;
        case WM_LBUTTONDOWN: from = p; dragging = true; SetCapture(h); return 0;
        case WM_MOUSEMOVE:
            if (dragging) {
                RECT old = sel, all;
                sel = span(from, p);
                InflateRect(&old, 3, 3);
                RECT cur = sel;
                InflateRect(&cur, 3, 3);
                UnionRect(&all, &old, &cur);
                InvalidateRect(h, &all, FALSE);
                RECT s = sel;
                OffsetRect(&s, ox, oy);
                tip->show(s);
            }
            return 0;
        case WM_LBUTTONUP:
            if (!dragging) return 0;
            dragging = false;
            ReleaseCapture();
            sel = span(from, p);
            if (sel.right - sel.left < 10 || sel.bottom - sel.top < 10) { sel = {}; redraw(); return 0; }   // stray click
            OffsetRect(&sel, ox, oy);
            PostMessageW(app, M_AREA, 0, LPARAM(new RECT(sel)));
            return 0;
        case WM_RBUTTONUP: PostMessageW(app, M_CANCEL, 0, 0); return 0;
        case WM_KEYDOWN: if (w == VK_ESCAPE) PostMessageW(app, M_CANCEL, 0, 0); if (w == 'O') PostMessageW(app, M_OPEN, 0, 0); return 0;
        case WM_TIMER: if (GetAsyncKeyState(VK_ESCAPE) & 0x8000) PostMessageW(app, M_CANCEL, 0, 0); return 0;
        }
        return Window::handle(m, w, l);
    }
    u32 background() override { return 0; }
    void paint(Graphics &g, HDC dc, const RECT &) override {
        if (IsRectEmpty(&sel)) return;
        g.Flush();
        RECT frame = sel;
        InflateRect(&frame, 2, 2);
        FillRect(dc, &frame, HBRUSH(GetStockObject(WHITE_BRUSH)));
        HBRUSH hole = CreateSolidBrush(KEY);
        FillRect(dc, &sel, hole);
        DeleteObject(hole);
    }
};

// ------------------------------------------------------------------ recording

class Outline : public Window {   // red ring just outside the recorded area
public:
    explicit Outline(RECT r) {
        InflateRect(&r, 3, 3);
        create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT, WS_POPUP, L"", r, nullptr);
        const int w = r.right - r.left, hh = r.bottom - r.top;
        HRGN ring = CreateRectRgn(0, 0, w, hh), inside = CreateRectRgn(3, 3, w - 3, hh - 3);
        CombineRgn(ring, ring, inside, RGN_DIFF);
        DeleteObject(inside);
        SetWindowRgn(h, ring, FALSE);
        SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);
        ShowWindow(h, SW_SHOWNOACTIVATE);
    }
    u32 background() override { return 0xFF4D4D; }
};

class Bar : public Window {
public:
    std::unique_ptr<Recorder> rec;
    RECT area;

    explicit Bar(RECT a) : area(a) {
        create(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, WS_POPUP, L"GIF recorder", a, nullptr);
        roundCorners(h);
        outline = (new Outline(a))->h;
        SetWindowDisplayAffinity(h, WDA_EXCLUDEFROMCAPTURE);   // never appears in the GIF
        const bool key = RegisterHotKey(h, 1, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'R');
        buttons = {{GO, RED, L"●  Record"}, {FPS, DROP, L"20 fps"}, {MOUSE, CHECK, L"Show mouse"}, {AGAIN, PLAIN, L"Reselect"},
                   {HINT, LABEL, L"Ctrl+Alt+R"}, {CLOSE, PLAIN, L"✕"}};
        at(MOUSE).checked = true;
        at(HINT).show = key;
        place();
    }
    ~Bar() { DestroyWindow(outline); }

private:
    enum { GO = 1, FPS, MOUSE, AGAIN, HINT, CLOSE };
    HWND outline;

    void place() {
        const float x = flow(8 * k, 8 * k, 34 * k, {GO, FPS, MOUSE, AGAIN, HINT, CLOSE}, 10);
        const int w = int(x - 2 * k), hh = int(50 * k), gap = int(10 * k);
        const RECT wa = workArea(area);
        int y = area.bottom + gap;
        if (y + hh > wa.bottom) y = area.top - hh - gap;
        if (y < wa.top) y = wa.bottom - hh - gap;   // no room outside, but the bar is invisible to the recording
        const int left = std::max<int>(wa.left, std::min<int>((area.left + area.right - w) / 2, wa.right - w));
        SetWindowPos(h, HWND_TOPMOST, left, y, w, hh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        redraw();
    }
    void click(int id) override {
        if (id == GO) {
            if (rec) return rec->stop();
            const Rect r{area.left, area.top, area.right, area.bottom};
            for (int i : {FPS, MOUSE, AGAIN}) at(i).show = false;
            at(GO).text = L"■  Stop  0.0s ";
            place();
            HWND self = h;
            rec = std::make_unique<Recorder>(r, _wtoi(at(FPS).text.c_str()), at(MOUSE).checked, [self] { PostMessageW(app, M_RECORDED, WPARAM(self), 0); });
            SetTimer(h, 1, 100, nullptr);
        } else if (id == FPS) {
            const std::vector<wstring> rates{L"10 fps", L"15 fps", L"20 fps", L"30 fps"};
            const int i = menu(at(FPS), rates, at(FPS).text);
            if (i >= 0) { at(FPS).text = rates[i]; redraw(); }
        } else if (id == MOUSE) {
            at(MOUSE).checked ^= true;
            redraw();
        } else PostMessageW(app, id == AGAIN ? M_SNIP : M_CANCEL, 0, 0);
    }
    LRESULT handle(UINT m, WPARAM w, LPARAM l) override {
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        if (m == WM_HOTKEY) { click(GO); return 0; }
        if (m == WM_TIMER && rec) {
            wchar_t s[32];
            swprintf(s, 32, L"■  Stop  %.1fs", now() - rec->started);
            at(GO).text = s;
            redraw();
            return 0;
        }
        return Window::handle(m, w, l);
    }
};

// ------------------------------------------------------------------ editor

class Editor : public Window {
public:
    Editor(std::shared_ptr<const Clip> c, std::vector<Frame> f, int rate, const wstring &note, RECT near_, bool fresh) : clip(std::move(c)) {
        s.frames = std::move(f);
        s.crop = {0, 0, clip->w, clip->h};
        s.b = int(s.frames.size()) - 1;
        const int rates[] = {10, 15, 20, 25, 30, 50};
        const int fps = *std::min_element(rates, rates + 6, [&](int a, int b) { return abs(a - rate) < abs(b - rate); });
        buttons = {{PLAY, PLAIN, L"❚❚  Pause"}, {CROP, PLAIN, L"Crop"}, {DEL, PLAIN, L"Delete frame"}, {CUT, PLAIN, L"Cut out blue part"}, {UNDO, PLAIN, L"Undo"},
                   {INFO, LABEL, L""}, {T_TEXT, LABEL, L"Text"}, {POS, DROP, L"Bottom"}, {T_SPEED, LABEL, L"Speed"}, {SPEED, DROP, L"1x"},
                   {T_SIZE, LABEL, L"Size"}, {SIZE, DROP, L"100%"}, {T_FPS, LABEL, L"FPS"}, {FPS, DROP, std::to_wstring(fps)},
                   {NEW, PLAIN, L"New snip"}, {OPEN, PLAIN, L"Open GIF…"}, {STATUS, LABEL, note.empty() ? L"Drag the blue handles to trim." : note},
                   {FIT, CHECK, L"Keep under 10 MB"}, {SAVE, PLAIN, L"Save as…"}, {COPY, ACCENT, L"Copy GIF"}};
        const RECT wa = workArea(near_);
        const UINT dpi = [&] { UINT x = 96, y; HMODULE m = LoadLibraryW(L"shcore.dll");
            if (auto fn = reinterpret_cast<HRESULT(WINAPI *)(HMONITOR, int, UINT *, UINT *)>(reinterpret_cast<void *>(GetProcAddress(m, "GetDpiForMonitor"))))
                fn(MonitorFromRect(&near_, MONITOR_DEFAULTTONEAREST), 0, &x, &y);
            return x; }();
        const float z = dpi / 96.f;
        const int w = std::min<int>(std::max(clip->w + int(46 * z), int(920 * z)), wa.right - wa.left - 40);
        const int hh = std::min<int>(std::max(clip->h + int(262 * z), int(600 * z)), wa.bottom - wa.top - 40);
        const int x = (wa.left + wa.right - w) / 2, y = (wa.top + wa.bottom - hh) / 2;
        create(0, WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, TITLE, {x, y, x + w, y + hh}, nullptr);
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(h, 20, &dark, sizeof dark);
        edit = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL, 0, 0, 10, 10, h, HMENU(LONG_PTR(EDIT)), inst, nullptr);
        SendMessageW(edit, EM_SETLIMITTEXT, 200, 0);
        SetWindowSubclassed();
        layout();
        ShowWindow(h, SW_SHOW);
        SetForegroundWindow(h);
        SetFocus(h);
        play(true);
        if (fresh) output(gifDir() + L"\\" + defaultName(), true, true);
    }
    ~Editor() {
        if (worker.joinable()) { cancel = true; worker.join(); }
        DeleteObject(font);
        DeleteObject(editBrush);
    }

private:
    enum { PLAY = 1, CROP, DEL, CUT, UNDO, INFO, T_TEXT, POS, T_SPEED, SPEED, T_SIZE, SIZE, T_FPS, FPS, NEW, OPEN, STATUS, FIT, SAVE, COPY, EDIT };
    struct State { std::vector<Frame> frames; Rect crop; int a = 0, b = 0, cur = 0; } s;

    std::shared_ptr<const Clip> clip;
    std::vector<State> undo;
    HWND edit = nullptr;
    HFONT font = nullptr;
    HBRUSH editBrush = CreateSolidBrush(RGB(0x2B, 0x2B, 0x2B));
    RECT view{}, line{};     // preview area and timeline
    RectF pic{};             // where the picture sits inside the preview
    Image shown;             // decoded current picture
    int shownPic = -1;
    Rect shownCrop;
    Caption caption;
    wstring captionKey;
    bool playing = false, cropping = false, drawingCrop = false;
    char grip = 0;
    double clock = 0, offset = 0, clockSpeed = 1;
    PointF cropFrom, cropTo;
    int rev = 0, savedRev = -1, job = 0;
    bool automatic = false;   // the running export is the one made right after recording
    std::thread worker;
    std::atomic<bool> cancel{false}, busy{false};

    struct Result { bool ok; wstring text; int rev; wstring copy; int job; };

    // ---- values
    double speed() { return _wtof(at(SPEED).text.c_str()); }
    double scale() { return _wtoi(at(SIZE).text.c_str()) / 100.0; }
    Place place() { return at(POS).text == L"Top" ? Place::Top : at(POS).text == L"Middle" ? Place::Middle : Place::Bottom; }
    bool cropped() const { return s.crop.w() != clip->w || s.crop.h() != clip->h; }
    wstring text() const {
        wchar_t t[256];
        GetWindowTextW(edit, t, 256);
        return t;
    }
    void say(const wstring &t) { at(STATUS).text = t; redraw(); }

    // ---- layout
    void SetWindowSubclassed() {   // Enter and Esc leave the text box
        SetPropW(edit, L"old", HANDLE(SetWindowLongPtrW(edit, GWLP_WNDPROC, LONG_PTR(+[](HWND e, UINT m, WPARAM w, LPARAM l) -> LRESULT {
            auto old = WNDPROC(GetPropW(e, L"old"));
            if (m == WM_CHAR && (w == VK_RETURN || w == VK_ESCAPE)) { SetFocus(GetParent(e)); return 0; }
            if (m == WM_NCDESTROY) RemovePropW(e, L"old");
            return CallWindowProcW(old, e, m, w, l);
        }))));
    }
    void layout() {
        RECT c;
        GetClientRect(h, &c);
        if (c.right < 50 || c.bottom < 50) return;
        const float W = float(c.right), m = 14 * k, bh = 34 * k;
        const float y3 = c.bottom - m - bh, y2 = y3 - 12 * k - bh, y1 = y2 - 12 * k - bh, tl = y1 - 8 * k - 34 * k;
        flow(m, y1, bh, {PLAY, CROP, DEL, CUT, UNDO});
        at(PLAY).r.Width = std::max(at(PLAY).r.Width, 104 * k);
        flow(at(PLAY).r.GetRight() + 8 * k, y1, bh, {CROP, DEL, CUT, UNDO});
        infoAt();
        float x = flow(m, y2, bh, {T_TEXT});
        const RECT e{LONG(x), LONG(y2 + 7 * k), LONG(x + 190 * k), LONG(y2 + bh - 5 * k)};
        MoveWindow(edit, e.left + int(8 * k), e.top, e.right - e.left - int(16 * k), e.bottom - e.top, TRUE);
        flow(e.right + 8 * k, y2, bh, {POS, T_SPEED, SPEED, T_SIZE, SIZE, T_FPS, FPS}, 10);
        const float left = flow(m, y3, bh, {NEW, OPEN});
        x = W - m;
        for (int id : {COPY, SAVE, FIT}) { flow(0, y3, bh, {id}); at(id).r.X = std::floor(x - at(id).r.Width); x = at(id).r.X - (id == SAVE ? 16 : 8) * k; }
        at(STATUS).r = {left + 4 * k, y3, std::max(0.f, x - left - 8 * k), bh};
        line = {LONG(m), LONG(tl), LONG(W - m), LONG(tl + 34 * k)};
        view = {LONG(m), LONG(m), LONG(W - m), LONG(tl - 8 * k)};
        if (font) DeleteObject(font);
        font = CreateFontW(-int(15 * k), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
        SendMessageW(edit, WM_SETFONT, WPARAM(font), TRUE);
        redraw();
    }
    void infoAt() {
        RECT c;
        GetClientRect(h, &c);
        double secs = 0;
        for (int i = s.a; i <= s.b; i++) secs += s.frames[i].secs;
        wchar_t t[128];
        swprintf(t, 128, L"Frame %d/%d  ·  %.1fs  ·  %ld × %ld", s.cur + 1, int(s.frames.size()), secs / speed(),
                 std::lround(s.crop.w() * scale()), std::lround(s.crop.h() * scale()));
        Button &b = at(INFO);
        b.text = t;
        const float w = textWidth(t, 14 * k) + 2, left = at(UNDO).r.GetRight() + 8 * k;
        const float x = std::max(left, c.right - 14 * k - w);
        b.r = {x, at(UNDO).r.Y, c.right - 14 * k - x, 34 * k};
    }

    // ---- drawing
    void paint(Graphics &g, HDC dc, const RECT &r) override {
        RECT t;
        if (IntersectRect(&t, &r, &view)) paintPreview(g, dc);
        if (IntersectRect(&t, &r, &line)) paintTimeline(g);
        RECT e;
        GetWindowRect(edit, &e);
        MapWindowPoints(nullptr, h, reinterpret_cast<POINT *>(&e), 2);
        fillRound(g, {e.left - 8 * k, at(T_TEXT).r.Y, e.right - e.left + 16 * k, 34 * k}, 4 * k, rgb(0x2B2B2B));
    }
    void paintPreview(Graphics &g, HDC dc) {
        const float vw = float(view.right - view.left), vh = float(view.bottom - view.top);
        SolidBrush back(rgb(0x141414));
        g.FillRectangle(&back, RectF(float(view.left), float(view.top), vw, vh));
        if (vw < 20 || vh < 20) return;
        const Rect crop = cropping ? Rect{0, 0, clip->w, clip->h} : s.crop;
        const int p = s.frames[s.cur].pic;
        if (p != shownPic || memcmp(&crop, &shownCrop, sizeof crop)) {
            clip->get(p, crop, shown, true);
            shownPic = p;
            shownCrop = crop;
        }
        const float z = std::min({vw / shown.w, vh / shown.h, std::max(shown.w, shown.h) > 200 ? 1.f : 3.f});
        const int w = std::max(1, int(shown.w * z)), hh = std::max(1, int(shown.h * z));
        const int x = view.left + int(vw - w) / 2, y = view.top + int(vh - hh) / 2;
        pic = {float(x), float(y), float(w), float(hh)};
        g.Flush(Gdiplus::FlushIntentionSync);
        BITMAPINFO bi{{sizeof(BITMAPINFOHEADER), shown.w, -shown.h, 1, 32, BI_RGB}};
        SetStretchBltMode(dc, z < 1 ? HALFTONE : COLORONCOLOR);
        SetBrushOrgEx(dc, 0, 0, nullptr);
        StretchDIBits(dc, x, y, w, hh, 0, 0, shown.w, shown.h, shown.px.data(), &bi, DIB_RGB_COLORS, SRCCOPY);
        if (cropping) {
            const float zx = pic.Width / clip->w, zy = pic.Height / clip->h;
            Gdiplus::Pen pen(rgb(0x4CC2FF), 2 * k);
            if (drawingCrop) g.DrawRectangle(&pen, RectF(x + std::min(cropFrom.X, cropTo.X) * zx, y + std::min(cropFrom.Y, cropTo.Y) * zy,
                                                         std::fabs(cropFrom.X - cropTo.X) * zx, std::fabs(cropFrom.Y - cropTo.Y) * zy));
            else if (cropped()) {
                pen.SetDashStyle(Gdiplus::DashStyleDash);
                g.DrawRectangle(&pen, RectF(x + s.crop.x0 * zx, y + s.crop.y0 * zy, s.crop.w() * zx, s.crop.h() * zy));
            }
            return;
        }
        const wstring t = text(), key = t + L'|' + at(POS).text + L'|' + std::to_wstring(w) + L'x' + std::to_wstring(hh);
        if (key != captionKey) { caption.draw(t, place(), w, hh); captionKey = key; }
        if (caption.px.w) {
            Gdiplus::Bitmap b(caption.px.w, caption.px.h, caption.px.w * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE *>(caption.px.px.data()));
            g.DrawImage(&b, x, y + caption.y, caption.px.w, caption.px.h);
        }
    }
    float lineX(float i) const { return line.left + 10 * k + (line.right - line.left - 20 * k) * i / s.frames.size(); }
    float lineI(float x) const { return (x - line.left - 10 * k) / std::max(1.f, line.right - line.left - 20 * k) * s.frames.size(); }
    void paintTimeline(Graphics &g) {
        const float y = float(line.top), a = lineX(float(s.a)), b = lineX(float(s.b + 1)), end = lineX(float(s.frames.size()));
        fillRound(g, {lineX(0), y + 9 * k, end - lineX(0), 16 * k}, 3 * k, rgb(0x3A3A3A));
        SolidBrush blue(rgb(0x1D6D96)), white(rgb(0xFFFFFF));
        g.FillRectangle(&blue, RectF(a, y + 9 * k, b - a, 16 * k));
        for (float x : {a, b}) fillRound(g, {x - 5 * k, y + 4 * k, 10 * k, 26 * k}, 3 * k, rgb(0x4CC2FF));
        g.FillRectangle(&white, RectF(lineX(s.cur + 0.5f) - k, y + 2 * k, 2 * k, 30 * k));
    }

    // ---- editing
    void push() {
        undo.push_back(s);
        rev++;
    }
    void refresh() {
        s.cur = std::clamp(s.cur, 0, int(s.frames.size()) - 1);
        restartClock();
        infoAt();
        redraw();
    }
    void showFrame() {   // cheaper than refresh: leaves the option rows alone
        infoAt();
        InvalidateRect(h, &view, FALSE);
        InvalidateRect(h, &line, FALSE);
        const RectF &r = at(INFO).r;
        const RECT i{LONG(at(UNDO).r.GetRight() + 1), LONG(r.Y), LONG(r.GetRight() + 1), LONG(r.GetBottom())};
        InvalidateRect(h, &i, FALSE);
    }
    void restartClock() {
        clock = now();
        clockSpeed = speed();
        if (!playing) return;
        if (s.cur < s.a || s.cur > s.b) s.cur = s.a;
        offset = 0;
        for (int i = s.a; i < s.cur; i++) offset += s.frames[i].secs;
    }
    void play(bool on) {
        playing = on;
        at(PLAY).text = on ? L"❚❚  Pause" : L"▶  Play";
        if (on) { restartClock(); SetTimer(h, 1, 10, nullptr); } else KillTimer(h, 1);
        redraw();
    }
    void tick() {
        double total = 0;
        for (int i = s.a; i <= s.b; i++) total += s.frames[i].secs;
        double t = std::fmod(offset + (now() - clock) * clockSpeed, total);
        int i = s.a;
        while (i < s.b && t >= s.frames[i].secs) t -= s.frames[i++].secs;
        if (i != s.cur) { s.cur = i; showFrame(); }
    }
    void step(int d) {
        if (playing) play(false);
        s.cur = std::clamp(s.cur + d, 0, int(s.frames.size()) - 1);
        showFrame();
    }
    void deleteFrame() {
        if (s.frames.size() < 2) return;
        push();
        s.frames.erase(s.frames.begin() + s.cur);
        if (s.cur < s.a) s.a--;
        if (s.cur <= s.b) s.b--;
        s.b = std::max(s.b, 0);
        s.a = std::min(s.a, s.b);
        refresh();
    }
    void cutRange() {
        if (s.a == 0 && s.b == int(s.frames.size()) - 1) return say(L"Drag the blue handles around the part to remove first.");
        push();
        s.frames.erase(s.frames.begin() + s.a, s.frames.begin() + s.b + 1);
        s.cur = s.a;
        s.a = 0;
        s.b = int(s.frames.size()) - 1;
        refresh();
    }
    void setCropping(bool on) {
        cropping = on;
        drawingCrop = false;
        at(CROP).text = on ? L"Cancel crop" : L"Crop";
        if (on) at(STATUS).text = L"Drag on the picture. Click once to remove the crop.";
        layout();
    }
    PointF picPoint(POINT p) const {
        return {std::clamp((p.x - pic.X) / pic.Width, 0.f, 1.f) * clip->w, std::clamp((p.y - pic.Y) / pic.Height, 0.f, 1.f) * clip->h};
    }
    void dragLine(float x) {
        const int last = int(s.frames.size()) - 1;
        if (grip == 'a') s.a = s.cur = std::clamp(int(std::lround(lineI(x))), 0, s.b);
        else if (grip == 'b') s.b = s.cur = std::clamp(int(std::lround(lineI(x))) - 1, s.a, last);
        else s.cur = std::clamp(int(lineI(x)), 0, last);
        showFrame();
    }

    void pick(int id, std::vector<wstring> items) {
        const int i = menu(at(id), items, at(id).text);
        if (i < 0 || items[i] == at(id).text) return;
        at(id).text = items[i];
        rev++;
        layout();
        refresh();
    }
    void click(int id) override {
        if (GetFocus() == edit) SetFocus(h);
        switch (id) {
        case PLAY: play(!playing); break;
        case CROP: setCropping(!cropping); break;
        case DEL: deleteFrame(); break;
        case CUT: cutRange(); break;
        case UNDO: if (!undo.empty()) { s = std::move(undo.back()); undo.pop_back(); rev++; refresh(); } break;
        case POS: pick(POS, {L"Top", L"Middle", L"Bottom"}); break;
        case SPEED: pick(SPEED, {L"0.25x", L"0.5x", L"0.75x", L"1x", L"1.25x", L"1.5x", L"2x", L"3x", L"4x"}); break;
        case SIZE: pick(SIZE, {L"100%", L"75%", L"50%", L"33%", L"25%"}); break;
        case FPS: pick(FPS, {L"10", L"15", L"20", L"25", L"30", L"50"}); break;
        case FIT: at(FIT).checked ^= true; rev++; redraw(); break;
        case COPY: output(gifDir() + L"\\" + defaultName(), true); break;
        case SAVE: saveAs(); break;
        case NEW: ShowWindow(h, SW_MINIMIZE); SetTimer(app, 2, 300, nullptr); break;   // this GIF stays open
        case OPEN: PostMessageW(app, M_OPEN, WPARAM(h), 0); break;
        }
    }

    // ---- output
    void saveAs() {
        if (busy && !automatic) return;
        wchar_t path[1024];
        lstrcpynW(path, defaultName().c_str(), 1024);
        const wstring dir = gifDir();
        OPENFILENAMEW o{sizeof o};
        o.hwndOwner = h;
        o.lpstrFilter = L"GIF\0*.gif\0";
        o.lpstrFile = path;
        o.nMaxFile = 1024;
        o.lpstrInitialDir = dir.c_str();
        o.lpstrDefExt = L"gif";
        o.Flags = OFN_OVERWRITEPROMPT | OFN_NOCHANGEDIR;
        if (GetSaveFileNameW(&o)) output(path, false);
    }
    bool dropAutomatic() {   // the user wants something else now
        if (!busy || !automatic) return !busy;
        cancel = true;
        worker.join();
        cancel = busy = false;
        job++;
        return true;
    }
    void output(const wstring &path, bool copy, bool first = false) {
        if (!dropAutomatic()) return;
        if (worker.joinable()) worker.join();
        busy = true;
        automatic = first;
        job++;
        at(COPY).on = at(SAVE).on = first;
        say(L"Making GIF…");
        ExportJob work{clip, {s.frames.begin() + s.a, s.frames.begin() + s.b + 1}, s.crop, scale(), speed(), _wtoi(at(FPS).text.c_str()), text(), place()};
        worker = std::thread([this, self = h, job = std::move(work), path, copy, r = rev, id = this->job, fit = at(FIT).checked]() mutable {
            auto *res = new Result{false, L"", r, L"", id};
            try {
                std::vector<u8> gif;
                int shownAt = -1;
                for (int attempt = 0;; attempt++) {
                    double done = 0;
                    const bool last = attempt == 9;
                    gif = makeGif(job, [&](double p) {
                        done = p;
                        const int pc = int(p * 100) | attempt << 8;
                        if (pc != shownAt) PostMessageW(self, M_JOB, WPARAM(shownAt = pc), id);
                        return !cancel;
                    }, fit && !last ? SIZE_LIMIT : SIZE_MAX);
                    if (!gif.empty()) break;
                    // it stopped once it passed the limit; how far it got says how much to shrink
                    const double part = std::max(0.05, (done - 0.25) / 0.75);
                    job.scale *= std::min(0.92, std::sqrt(part) * 0.97);
                }
                res->ok = writeFile(path, gif);
                wchar_t size[32];
                gif.size() < 100000 ? swprintf(size, 32, L"%zu KB", (gif.size() + 999) / 1000) : swprintf(size, 32, L"%.1f MB", gif.size() / 1e6);
                if (!res->ok) res->text = L"Couldn't write to " + path;
                else if (copy) { res->copy = path; res->text = wstring(L"Copied (") + size + L"). Paste it with Ctrl+V."; }
                else res->text = L"Saved " + path.substr(path.find_last_of(L'\\') + 1) + L" (" + size + L").";
            } catch (const std::exception &e) {
                const std::string t = e.what();
                res->text.assign(t.begin(), t.end());
            }
            if (!PostMessageW(self, M_JOB, WPARAM(-1), LPARAM(res))) delete res;
        });
    }
    void jobMessage(WPARAM w, LPARAM l) {
        if (int(w) != -1) {
            if (int(l) != job) return;
            const int pc = int(w) & 255, attempt = int(w) >> 8;
            return say((attempt ? L"Too big, shrinking… " : L"Making GIF… ") + std::to_wstring(pc) + L"%");
        }
        std::unique_ptr<Result> r(reinterpret_cast<Result *>(l));
        if (r->job != job) return;
        busy = false;
        at(COPY).on = at(SAVE).on = true;
        if (r->ok && !r->copy.empty() && !copyFile(h, r->copy)) r->text = L"Saved in your GIFs folder, but the clipboard was busy.";
        if (r->ok) savedRev = r->rev;
        say(r->ok ? r->text : L"That didn't work.");
        if (!r->ok) MessageBoxW(h, r->text.c_str(), TITLE, MB_ICONERROR);
    }

    LRESULT handle(UINT m, WPARAM w, LPARAM l) override {
        const POINT p{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
        switch (m) {
        case WM_SIZE: if (edit) layout(); return 0;
        case WM_DPICHANGED: {
            k = LOWORD(w) / 96.f;
            const RECT &r = *reinterpret_cast<RECT *>(l);
            SetWindowPos(h, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
            layout();
            return 0;
        }
        case WM_GETMINMAXINFO: reinterpret_cast<MINMAXINFO *>(l)->ptMinTrackSize = {LONG(880 * k), LONG(480 * k)}; return 0;
        case WM_TIMER: if (playing && !IsIconic(h)) tick(); return 0;
        case WM_COMMAND: if (HIWORD(w) == EN_CHANGE) { rev++; InvalidateRect(h, &view, FALSE); } return 0;
        case WM_CTLCOLOREDIT: SetTextColor(HDC(w), RGB(243, 243, 243)); SetBkColor(HDC(w), RGB(0x2B, 0x2B, 0x2B)); return LRESULT(editBrush);
        case M_JOB: jobMessage(w, l); return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            SetFocus(h);
            if (cropping && PtInRect(&view, p)) {
                if (playing) play(false);
                cropFrom = cropTo = picPoint(p);
                drawingCrop = true;
                SetCapture(h);
            } else if (PtInRect(&line, p)) {
                const float a = std::fabs(p.x - lineX(float(s.a))), b = std::fabs(p.x - lineX(float(s.b + 1)));
                grip = 'c';
                if (std::min(a, b) <= 12 * k) { push(); grip = a < b ? 'a' : 'b'; }
                if (playing) play(false);
                SetCapture(h);
                dragLine(float(p.x));
            }
            return 0;
        case WM_MOUSEMOVE:
            if (grip) dragLine(float(p.x));
            if (drawingCrop) { cropTo = picPoint(p); InvalidateRect(h, &view, FALSE); }
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == h) ReleaseCapture();
            grip = 0;
            if (drawingCrop) {
                const Rect c{int(std::lround(std::min(cropFrom.X, cropTo.X))), int(std::lround(std::min(cropFrom.Y, cropTo.Y))),
                             int(std::lround(std::max(cropFrom.X, cropTo.X))), int(std::lround(std::max(cropFrom.Y, cropTo.Y)))};
                push();
                const bool real = c.w() >= 8 && c.h() >= 8;
                s.crop = real ? c : Rect{0, 0, clip->w, clip->h};
                at(STATUS).text = real ? L"Cropped." : L"Crop removed.";
                setCropping(false);
            }
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT && HWND(w) == h) {
                POINT c;
                GetCursorPos(&c);
                ScreenToClient(h, &c);
                SetCursor(LoadCursorW(nullptr, cropping && PtInRect(&view, c) ? IDC_CROSS : PtInRect(&line, c) ? IDC_HAND : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_KEYDOWN: {
            const bool ctrl = GetKeyState(VK_CONTROL) < 0;
            if (w == VK_SPACE) click(PLAY);
            else if (w == VK_LEFT) step(-1);
            else if (w == VK_RIGHT) step(1);
            else if (w == VK_DELETE) click(DEL);
            else if (w == VK_ESCAPE && cropping) setCropping(false);
            else if (ctrl && w == 'Z') click(UNDO);
            else if (ctrl && w == 'C') click(COPY);
            else if (ctrl && w == 'S') click(SAVE);
            return 0;
        }
        case WM_CLOSE:
            if (!dropAutomatic()) { say(L"Still making your GIF, one moment."); return 0; }
            if (rev != savedRev && MessageBoxW(h, L"This GIF isn't saved. Throw it away?", TITLE, MB_YESNO | MB_ICONQUESTION) != IDYES) return 0;
            DestroyWindow(h);
            return 0;
        }
        return Window::handle(m, w, l);
    }
};

// ------------------------------------------------------------------ the button in the Snipping Tool

struct Spot {   // where the button belongs, relative to the Snipping Tool window
    HWND target = nullptr;
    bool overlay = false;
    RECT r{};
};
static std::mutex spotLock;
static Spot spot;

static bool topmost(HWND h) { return GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOPMOST; }

static bool isSnippingTool(HWND h) {
    DWORD pid;
    GetWindowThreadProcessId(h, &pid);
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return false;
    wchar_t path[MAX_PATH * 2];
    DWORD n = MAX_PATH * 2;
    const bool ok = QueryFullProcessImageNameW(p, 0, path, &n);
    CloseHandle(p);
    const wchar_t *name = ok ? wcsrchr(path, L'\\') : nullptr;
    return name && !_wcsicmp(name, L"\\SnippingTool.exe");
}

static bool locate(IUIAutomation *ui, IUIAutomationCondition *cond, IUIAutomationCacheRequest *cache, HWND h, Spot &out) {
    Com<IUIAutomationElement> root;
    Com<IUIAutomationElementArray> all;
    int n = 0;
    if (FAILED(ui->ElementFromHandle(h, &root)) || !root || FAILED(root->FindAllBuildCache(TreeScope_Descendants, cond, cache, &all)) || !all) return false;
    all->get_Length(&n);
    std::vector<RECT> boxes;
    RECT close{}, first{}, win;
    GetWindowRect(h, &win);
    for (int i = 0; i < n; i++) {
        Com<IUIAutomationElement> e;
        RECT r;
        BOOL off = FALSE;
        BSTR id = nullptr;
        if (FAILED(all->GetElement(i, &e)) || FAILED(e->get_CachedBoundingRectangle(&r)) || r.right <= r.left) continue;
        e->get_CachedIsOffscreen(&off);
        if (off) continue;
        boxes.push_back(r);
        e->get_CachedAutomationId(&id);
        if (id && !wcscmp(id, L"CloseButton")) close = r;
        if (id && !wcscmp(id, L"NewCaptureButton")) first = r;
        SysFreeString(id);
    }
    const float k = GetDpiForWindow(h) / 96.f;
    auto set = [&](float x, float y, float w, float hh) {
        out = {h, out.overlay, {LONG(std::lround(x)) - win.left, LONG(std::lround(y)) - win.top, LONG(std::lround(x + w)) - win.left, LONG(std::lround(y + hh)) - win.top}};
        return true;
    };
    out.overlay = topmost(h);
    if (out.overlay) {
        if (IsRectEmpty(&close)) return false;   // toolbar is hidden, e.g. while dragging out an area
        // the toolbar has 8px padding around its buttons; sit just past its right end
        return set(close.right + 16 * k, close.top - 8 * k, 64 * k, close.bottom - close.top + 16 * k);
    }
    if (IsRectEmpty(&first)) return false;
    // app window: use the first free gap in the command bar
    const float w = 60 * k, pad = 8 * k;
    const LONG mid = (first.top + first.bottom) / 2;
    std::erase_if(boxes, [&](const RECT &b) { return b.top > mid || b.bottom < mid || b.left < first.left; });
    std::sort(boxes.begin(), boxes.end(), [](const RECT &a, const RECT &b) { return a.left < b.left; });
    LONG x = first.right;
    for (auto &b : boxes) {
        if (b.left - x >= w + 2 * pad) break;
        x = std::max(x, b.right);
    }
    if (x + w + 2 * pad <= win.right) return set(x + pad, float(first.top), w, float(first.bottom - first.top));
    return set(win.right - 150 * k - w, win.top + 4 * k, w, 24 * k);   // bar is full: use the title bar
}

// Sleeps until a Snipping Tool window shows up, then tracks its buttons until it goes away.
static void finder() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Com<IUIAutomation> ui;
    Com<IUIAutomationCondition> isButton, isCombo, cond;
    Com<IUIAutomationCacheRequest> cache;
    if (FAILED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void **>(&ui)))) return;
    VARIANT v;
    v.vt = VT_I4;
    v.lVal = UIA_ButtonControlTypeId;
    ui->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &isButton);
    v.lVal = UIA_ComboBoxControlTypeId;
    ui->CreatePropertyCondition(UIA_ControlTypePropertyId, v, &isCombo);
    ui->CreateOrCondition(isButton.p, isCombo.p, &cond);
    ui->CreateCacheRequest(&cache);
    for (PROPERTYID id : {UIA_AutomationIdPropertyId, UIA_BoundingRectanglePropertyId, UIA_IsOffscreenPropertyId}) cache->AddProperty(id);
    DWORD learned = 0;
    for (int misses = 0;;) {
        Spot best;
        bool any = false;
        for (HWND h = nullptr; (h = FindWindowExW(nullptr, h, L"XamlWindow", nullptr));) {
            if (!IsWindowVisible(h) || IsIconic(h) || !isSnippingTool(h)) continue;
            any = true;
            Spot found;
            if (locate(ui.p, cond.p, cache.p, h, found) && (!best.target || found.overlay)) best = found;
        }
        bool changed;
        {
            std::lock_guard g(spotLock);
            changed = memcmp(&best, &spot, sizeof best) != 0;
            spot = best;
        }
        if (changed) PostMessageW(app, M_SPOT, 0, 0);
        DWORD pid = 0;
        if (best.target) GetWindowThreadProcessId(best.target, &pid);
        if (pid && pid != learned) preload::learn(learned = pid);   // the button is up already, so this delays nothing
        misses = any ? 0 : misses + 1;
        const DWORD wait = misses > 3 ? INFINITE : !best.target || best.overlay ? 120 : GetForegroundWindow() == best.target ? 350 : 1500;
        WaitForSingleObject(wake, wait);
    }
}

static void CALLBACK onWindowEvent(HWINEVENTHOOK, DWORD, HWND h, LONG object, LONG child, DWORD, DWORD) {
    wchar_t c[32];
    if (object == OBJID_WINDOW && !child && h && GetClassNameW(h, c, 32) && (!wcscmp(c, L"XamlWindow") || !wcscmp(c, L"SnipOverlayRootWindow")))
        SetEvent(wake);
}

class GifButton : public Window {
public:
    bool muted = false;   // hidden while one of our own snips is starting
    GifButton() { create(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, WS_POPUP, L"Record a GIF", {0, 0, 10, 10}, nullptr); roundCorners(h); }

    void follow() {
        Spot s;
        { std::lock_guard g(spotLock); s = spot; }
        RECT r, me;
        if (muted || !s.target || !IsWindowVisible(s.target) || IsIconic(s.target) || !GetWindowRect(s.target, &r)) {
            if (IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
            KillTimer(h, 1);
            return;
        }
        const bool showing = IsWindowVisible(h);
        if (!showing) {
            DWORD v = 0, n = sizeof v;
            RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_DWORD, nullptr, &v, &n);
            light = v == 1;
        }
        target = s;
        k = GetDpiForWindow(s.target) / 96.f;
        SetTimer(h, 1, 16, nullptr);
        RECT want = s.r;
        OffsetRect(&want, r.left, r.top);
        GetWindowRect(h, &me);
        if (showing && EqualRect(&me, &want) && above()) return;
        // overlay: join the topmost windows. app: slot in right above it, so other windows still cover both
        HWND after = HWND_TOPMOST;
        UINT flags = SWP_NOACTIVATE | SWP_SHOWWINDOW;
        if (!s.overlay) {
            if (topmost(h)) SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            after = GetWindow(s.target, GW_HWNDPREV);
            if (after == h) flags |= SWP_NOZORDER;
            else if (after && topmost(after)) after = HWND_TOP;
        }
        SetWindowPos(h, after, want.left, want.top, want.right - want.left, want.bottom - want.top, flags);
        redraw();
    }

private:
    Spot target;
    bool light = false, hover = false;

    bool above() const {
        if (!target.overlay) return GetWindow(target.target, GW_HWNDPREV) == h;
        for (HWND w = h; w; w = GetWindow(w, GW_HWNDNEXT)) if (w == target.target) return true;
        return false;
    }
    u32 background() override { return light ? (hover ? 0xE5E5E5 : 0xF9F9F9) : (hover ? 0x323436 : 0x202123); }
    void paint(Graphics &g, HDC, const RECT &) override {
        RECT c;
        GetClientRect(h, &c);
        gifMark(g, {0, 0, float(c.right), float(c.bottom)}, k, light ? 0x1B1B1B : 0xFFFFFF);
    }

    // Closes the Snipping Tool's overlay with its own close button, underneath our picker.
    static void leaveOverlay(HWND overlay) {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        {
            Com<IUIAutomation> ui;
            Com<IUIAutomationElement> root, button;
            Com<IUIAutomationCondition> cond;
            Com<IUIAutomationInvokePattern> invoke;
            VARIANT v;
            v.vt = VT_BSTR;
            v.bstrVal = SysAllocString(L"CloseButton");
            if (SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_IUIAutomation, reinterpret_cast<void **>(&ui)))
                && SUCCEEDED(ui->CreatePropertyCondition(UIA_AutomationIdPropertyId, v, &cond))
                && SUCCEEDED(ui->ElementFromHandle(overlay, &root)) && root
                && SUCCEEDED(root->FindFirst(TreeScope_Descendants, cond.p, &button)) && button
                && SUCCEEDED(button->GetCurrentPatternAs(UIA_InvokePatternId, IID_IUIAutomationInvokePattern, reinterpret_cast<void **>(&invoke))) && invoke)
                invoke->Invoke();
            SysFreeString(v.bstrVal);
        }
        CoUninitialize();
        for (int i = 0; i < 100 && IsWindow(overlay) && IsWindowVisible(overlay); i++) Sleep(20);
        PostMessageW(app, M_UNMUTE, 0, 0);
    }

    LRESULT handle(UINT m, WPARAM w, LPARAM l) override {
        switch (m) {
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_TIMER: follow(); return 0;
        case WM_SETCURSOR: SetCursor(LoadCursorW(nullptr, IDC_HAND)); return TRUE;
        case WM_MOUSEMOVE: if (!hover) { hover = true; redraw(); } return 0;
        case WM_MOUSELEAVE: hover = false; redraw(); return 0;
        case WM_RBUTTONUP: PostMessageW(app, M_OPTIONS, 0, 0); return 0;
        case WM_LBUTTONUP:
            if (muted) return 0;
            muted = true;
            follow();
            if (target.overlay) {
                SendMessageW(app, M_SNIP, 0, 0);
                std::thread(leaveOverlay, target.target).detach();
            }
            else { ShowWindowAsync(target.target, SW_MINIMIZE); SetTimer(app, 2, 300, nullptr); }
            return 0;
        }
        return Window::handle(m, w, l);
    }
};

// ------------------------------------------------------------------ app

static GifButton *gifButton;
static HWND picker, bar;

static void closeSnip() {
    for (HWND *w : {&picker, &bar}) if (*w) DestroyWindow(std::exchange(*w, nullptr));
}

static void openGif(HWND owner, wstring path) {
    if (path.empty()) {
        wchar_t p[1024] = L"";
        const wstring dir = gifDir();
        OPENFILENAMEW o{sizeof o};
        o.hwndOwner = owner;
        o.lpstrFilter = L"GIF\0*.gif\0";
        o.lpstrFile = p;
        o.nMaxFile = 1024;
        o.lpstrInitialDir = dir.c_str();
        o.Flags = OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
        if (!GetOpenFileNameW(&o)) return;
        path = p;
    }
    std::vector<Frame> frames;
    std::shared_ptr<Clip> clip;
    try { clip = loadGif(path, frames); } catch (const std::exception &) {}
    if (!clip) { MessageBoxW(owner, (L"Couldn't open " + path).c_str(), TITLE, MB_ICONERROR); return; }
    double secs = 0;
    for (auto &f : frames) secs += f.secs;
    POINT c;
    GetCursorPos(&c);
    new Editor(clip, frames, int(std::lround(frames.size() / secs)), L"", {c.x, c.y, c.x + 1, c.y + 1}, false);
}

// ---- installing for the current user

constexpr wchar_t RUN_KEY[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

static wstring exePath() {
    wchar_t p[1024];
    GetModuleFileNameW(nullptr, p, 1024);
    return p;
}
static wstring folder(const KNOWNFOLDERID &id) {
    wstring dir;
    PWSTR p = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    return dir;
}
static bool startsWithWindows() { return RegGetValueW(HKEY_CURRENT_USER, RUN_KEY, TITLE, RRF_RT_REG_SZ, nullptr, nullptr, nullptr) == ERROR_SUCCESS; }
static bool startWithWindows(bool on, const wstring &exe) {
    if (!on) return RegDeleteKeyValueW(HKEY_CURRENT_USER, RUN_KEY, TITLE) == ERROR_SUCCESS;
    const wstring v = L"\"" + exe + L"\"";
    return RegSetKeyValueW(HKEY_CURRENT_USER, RUN_KEY, TITLE, REG_SZ, v.c_str(), DWORD((v.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

static wstring programsDir() { return folder(FOLDERID_UserProgramFiles) + L"\\GIF Snip"; }
static wstring shortcut() { return folder(FOLDERID_Programs) + L"\\GIF Snip.lnk"; }

// Closes a running copy and waits for it to let go of its file. It asks about unsaved GIFs first.
static bool stopRunning() {
    HWND w = FindWindowW(L"GifSnipApp", nullptr);
    if (!w) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    AllowSetForegroundWindow(pid);
    PostMessageW(w, M_QUIT, 0, 0);
    if (!p) return false;
    const bool gone = WaitForSingleObject(p, 60000) == WAIT_OBJECT_0;
    CloseHandle(p);
    return gone;
}

static bool run(const wstring &exe) { return INT_PTR(ShellExecuteW(nullptr, nullptr, exe.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32; }

static bool enable(const wstring &exe) {
    if (!startWithWindows(true, exe)) return false;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Com<IShellLinkW> link;   // Start menu entry, to bring it back after closing it
    Com<IPersistFile> file;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, reinterpret_cast<void **>(&link)))
        && SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void **>(&file)))) {
        link->SetPath(exe.c_str());
        link->SetArguments(L"/snip");
        link->SetDescription(L"Record a GIF");
        file->Save(shortcut().c_str(), TRUE);
    }
    return run(exe);
}

static int install() {
    const wstring dir = programsDir(), exe = dir + L"\\GifSnip.exe";
    SHCreateDirectoryExW(nullptr, dir.c_str(), nullptr);
    if (stopRunning() && CopyFileW(exePath().c_str(), exe.c_str(), FALSE) && enable(exe)) return 0;
    MessageBoxW(nullptr, (L"Couldn't install to " + dir).c_str(), TITLE, MB_ICONERROR);
    return 1;
}

// The commands for a mod manager. Returns -1 when `arg` isn't one of them.
static int manage(const wstring &arg) {
    if (arg == L"/install") return install();
    if (arg == L"/stop") return stopRunning() ? 0 : 1;
    if (arg == L"/start") {
        if (startsWithWindows()) startWithWindows(true, exePath());
        return run(exePath()) ? 0 : 1;
    }
    if (arg == L"/enable") {
        if (!stopRunning()) return 1;
        const wstring old = programsDir() + L"\\GifSnip.exe";   // from /install; two copies would fight over the button
        if (_wcsicmp(old.c_str(), exePath().c_str()) && DeleteFileW(old.c_str())) RemoveDirectoryW(programsDir().c_str());
        return enable(exePath()) ? 0 : 1;
    }
    if (arg == L"/disable") {
        if (!stopRunning()) return 1;
        if (startsWithWindows()) startWithWindows(false, L"");
        DeleteFileW(shortcut().c_str());
        preload::forget();
        return 0;
    }
    return -1;
}

static void quit() {   // editors ask about unsaved work first
    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM) -> BOOL {
        if ((GetWindowLongW(w, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) SendMessageW(w, WM_CLOSE, 0, 0);
        return TRUE; }, 0);
    bool open = false;
    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM p) -> BOOL {
        if ((GetWindowLongW(w, GWL_STYLE) & WS_CAPTION) == WS_CAPTION && IsWindowVisible(w)) *reinterpret_cast<bool *>(p) = true;
        return TRUE; }, LPARAM(&open));
    if (!open) DestroyWindow(app);
}

static void options() {
    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, 1, L"New GIF");
    AppendMenuW(menu, MF_STRING, 2, L"Open a GIF…");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, startsWithWindows() ? MF_CHECKED : MF_STRING, 3, L"Start with Windows");
    AppendMenuW(menu, MF_STRING, 4, L"Close GIF Snip");
    POINT p;
    GetCursorPos(&p);
    SetForegroundWindow(app);
    const int pick = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_NONOTIFY, p.x, p.y, app, nullptr);
    DestroyMenu(menu);
    if (pick == 1) SendMessageW(gifButton->h, WM_LBUTTONUP, 0, 0);
    if (pick == 2) PostMessageW(app, M_OPEN, 0, 0);
    if (pick == 3) startWithWindows(!startsWithWindows(), exePath());
    if (pick == 4) quit();
}

static LRESULT CALLBACK appProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case M_UNMUTE: gifButton->muted = false; SetEvent(wake); if (picker) SetForegroundWindow(picker); return 0;
    case M_SNIP:
        if (bar && reinterpret_cast<Bar *>(GetWindowLongPtrW(bar, GWLP_USERDATA))->rec) return 0;   // already recording
        closeSnip();
        picker = (new Picker)->h;
        return 0;
    case M_AREA: {
        std::unique_ptr<RECT> r(reinterpret_cast<RECT *>(l));
        closeSnip();
        bar = (new Bar(*r))->h;
        return 0;
    }
    case M_RECORDED: {
        if (HWND(w) != bar) return 0;
        auto *b = reinterpret_cast<Bar *>(GetWindowLongPtrW(bar, GWLP_USERDATA));
        const std::unique_ptr<Recorder> rec = std::move(b->rec);
        const RECT area = b->area;
        closeSnip();
        if (!rec->error.empty() || rec->frames.empty())
            MessageBoxW(nullptr, (L"Recording failed: " + rec->error).c_str(), TITLE, MB_ICONERROR);
        else new Editor(rec->clip, rec->frames, rec->fps, rec->note, area, true);
        return 0;
    }
    case M_CANCEL: closeSnip(); return 0;
    case M_OPEN: closeSnip(); openGif(HWND(w), L""); return 0;
    case M_SPOT: gifButton->follow(); return 0;
    case WM_TIMER: KillTimer(h, w); PostMessageW(h, M_SNIP, 0, 0); PostMessageW(h, M_UNMUTE, 0, 0); return 0;
    case WM_COPYDATA: {   // a second copy was started; do what it was asked to do here
        const auto &c = *reinterpret_cast<COPYDATASTRUCT *>(l);
        const wstring arg(static_cast<const wchar_t *>(c.lpData), c.cbData / sizeof(wchar_t));
        if (arg.empty() || arg == L"/snip") PostMessageW(h, M_SNIP, 0, 0);
        else openGif(nullptr, arg);
        return TRUE;
    }
    case WM_POWERBROADCAST: if (w == PBT_APMRESUMEAUTOMATIC) SetEvent(reload); return TRUE;
    case M_OPTIONS: options(); return 0;
    case M_QUIT: quit(); return 0;
    case WM_DESTROY: closeSnip(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void darkMenus() {   // undocumented but stable since Windows 10 1903; harmless if missing
    if (HMODULE ux = LoadLibraryW(L"uxtheme.dll"))
        if (auto set = reinterpret_cast<int(WINAPI *)(int)>(reinterpret_cast<void *>(GetProcAddress(ux, MAKEINTRESOURCEA(135))))) set(1);
}

int WINAPI wWinMain(HINSTANCE hi, HINSTANCE, PWSTR, int) {
    inst = hi;
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    int argc = 0;
    PWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    wstring arg = argc > 1 ? argv[1] : L"";
    LocalFree(argv);
    if (const int code = manage(arg); code >= 0) return code;
    if (arg.starts_with(L"/") && arg != L"/snip") return 1;   // a command from a newer version
    if (!arg.empty() && arg != L"/snip") {
        wchar_t full[1024];
        if (GetFullPathNameW(arg.c_str(), 1024, full, nullptr)) arg = full;
    }
    CreateMutexW(nullptr, FALSE, L"GifSnipRunning");
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        for (int i = 0; i < 40; i++, Sleep(50))
            if (HWND other = FindWindowW(L"GifSnipApp", nullptr)) {
                DWORD pid;
                GetWindowThreadProcessId(other, &pid);
                AllowSetForegroundWindow(pid);
                COPYDATASTRUCT c{0, DWORD(arg.size() * sizeof(wchar_t)), arg.data()};
                SendMessageW(other, WM_COPYDATA, 0, LPARAM(&c));
                break;
            }
        return 0;
    }
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    ULONG_PTR token;
    Gdiplus::GdiplusStartupInput in;
    Gdiplus::GdiplusStartup(&token, &in, nullptr);
    darkMenus();

    WNDCLASSW c{};
    c.lpfnWndProc = appProc;
    c.hInstance = inst;
    c.lpszClassName = L"GifSnipApp";
    RegisterClassW(&c);
    app = CreateWindowExW(WS_EX_TOOLWINDOW, c.lpszClassName, TITLE, WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, inst, nullptr);
    gifButton = new GifButton;
    wake = CreateEventW(nullptr, FALSE, TRUE, nullptr);
    std::thread(finder).detach();
    reload = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(preload::keep, reload).detach();
    for (DWORD e : {EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, EVENT_OBJECT_SHOW})
        SetWinEventHook(e, e, nullptr, onWindowEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    if (arg == L"/snip") PostMessageW(app, M_SNIP, 0, 0);
    else if (!arg.empty()) openGif(nullptr, arg);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    ExitProcess(0);   // the finder thread may be waiting; nothing is left to flush
}
