#include "joinwindow.h"
#include <algorithm>
#include <thread>

// MAP
//   Paint, ColorTitle, Place, Proc .... the window, all on its own thread
//   Run ................... thread body: class, window, message loop
//   Show, Hide ............ main thread

namespace
{
    constexpr wchar_t kClass[] = L"TeamCreateLoading";
    constexpr UINT_PTR kFrame = 1;
    constexpr uint64_t kDelayMs = 1000;

    struct State
    {
        HWND over = nullptr;
        std::wstring title, map, line1, line2; joinwindow::Colors colors;
        uint64_t since = 0, placed = 0; int dpi = 96; bool shown = false;
        HFONT font = nullptr;
        HANDLE ready = nullptr; DWORD thread = 0;
    };
    // Never destroyed on their own: Radiant may exit in the middle of a load
    State* g_state = nullptr; std::thread* g_thread = nullptr;

    COLORREF Rgb(uint32_t c) { return RGB((c >> 16) & 255, (c >> 8) & 255, c & 255); }
    HMODULE Module()
    {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&Module), &m);
        return m;
    }
    int Px(const State& s, int v) { return MulDiv(v, s.dpi, 96); }

    // Drawn like the theme's dialogs: Qt's margins, its default font and the sheet's QProgressBar
    void Paint(HWND hwnd, const State& s)
    {
        PAINTSTRUCT ps; HDC out = BeginPaint(hwnd, &ps);
        RECT r; GetClientRect(hwnd, &r);
        HDC dc = CreateCompatibleDC(out); HBITMAP bmp = CreateCompatibleBitmap(out, r.right, r.bottom); HGDIOBJ oldBmp = SelectObject(dc, bmp);
        auto fill = [&](const RECT& at, uint32_t color) { HBRUSH b = CreateSolidBrush(Rgb(color)); FillRect(dc, &at, b); DeleteObject(b); };
        fill(r, s.colors.back);
        SetBkMode(dc, TRANSPARENT); HGDIOBJ oldFont = SelectObject(dc, s.font);
        const int pad = Px(s, 11), width = r.right - 2 * pad; int y = pad;
        auto line = [&](uint32_t color, const std::wstring& text, UINT align)
        {
            SetTextColor(dc, Rgb(color)); RECT at{ pad, y, pad + width, y + Px(s, 16) };
            DrawTextW(dc, text.c_str(), -1, &at, DT_NOPREFIX | DT_SINGLELINE | DT_END_ELLIPSIS | DT_VCENTER | align);
        };
        const uint64_t ms = GetTickCount64() - s.since, secs = ms / 1000;
        wchar_t took[32]; swprintf_s(took, L"%llu:%02llu", secs / 60, secs % 60);
        line(s.colors.text, took, DT_RIGHT); line(s.colors.text, s.map.empty() ? s.title : s.title + L": " + s.map, DT_LEFT); y += Px(s, 16 + 6);
        // How far it is, is not known: a block that wanders
        const RECT bar{ pad, y, pad + width, y + Px(s, 18) }; const int edge = Px(s, s.colors.treyarch ? 2 : 1), round = Px(s, s.colors.treyarch ? 10 : 4);
        HPEN pen = CreatePen(PS_INSIDEFRAME, edge, Rgb(s.colors.treyarch ? 0x808080 : s.colors.border)); HBRUSH inside = CreateSolidBrush(Rgb(s.colors.treyarch ? s.colors.back : s.colors.base));
        HGDIOBJ oldPen = SelectObject(dc, pen), oldBrush = SelectObject(dc, inside);
        RoundRect(dc, bar.left, bar.top, bar.right, bar.bottom, round, round);
        SelectObject(dc, oldPen); SelectObject(dc, oldBrush); DeleteObject(pen); DeleteObject(inside);
        const int in = edge + Px(s, 1), left = bar.left + in, all = width - 2 * in, block = all / 4, room = all - block;
        const int at = int(ms / 8 % uint64_t(std::max(1, 2 * room))), x = left + (at < room ? at : 2 * room - at), top = bar.top + in, bottom = bar.bottom - in;
        if (!s.colors.treyarch) fill(RECT{ x, top, x + block, bottom }, s.colors.accent);
        else for (int i = x; i < x + block; i += Px(s, 3)) fill(RECT{ i, top, std::min(i + Px(s, 2), x + block), bottom }, s.colors.accent);
        y = bar.bottom + Px(s, 8);
        line(s.colors.text, s.line1, DT_LEFT); y += Px(s, 16); line(s.colors.dim, s.line2, DT_LEFT);
        BitBlt(out, 0, 0, r.right, r.bottom, dc, 0, 0, SRCCOPY);
        SelectObject(dc, oldFont); SelectObject(dc, oldBmp); DeleteObject(bmp); DeleteDC(dc); EndPaint(hwnd, &ps);
    }
    // The theme's title bar. Radiant+ colours Radiant's windows from the main thread, which stands still now
    void ColorTitle(HWND hwnd, const State& s)
    {
        HMODULE dwm = LoadLibraryW(L"dwmapi.dll"); if (!dwm) return;
        if (auto set = reinterpret_cast<HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD)>(GetProcAddress(dwm, "DwmSetWindowAttribute")))
        {
            const COLORREF caption = Rgb(s.colors.caption), text = Rgb(s.colors.captionText), border = Rgb(s.colors.captionBorder);
            const BOOL dark = GetRValue(caption) * 299 + GetGValue(caption) * 587 + GetBValue(caption) * 114 < 128000;
            set(hwnd, 20, &dark, sizeof dark); set(hwnd, 34, &border, sizeof border); set(hwnd, 35, &caption, sizeof caption); set(hwnd, 36, &text, sizeof text);
        }
        FreeLibrary(dwm);
    }

    // On top while the user looks at Radiant, else right above Radiant only: never over another program or one of Radiant's own boxes
    void Place(HWND hwnd, State& s)
    {
        const bool visible = IsWindow(s.over) && !IsIconic(s.over);
        if (!s.shown)
        {
            if (!visible || GetTickCount64() - s.since < kDelayMs) return;
            RECT r, own; GetWindowRect(s.over, &r); GetWindowRect(hwnd, &own);
            const int w = own.right - own.left, h = own.bottom - own.top;
            SetWindowPos(hwnd, nullptr, (r.left + r.right - w) / 2, r.top + (r.bottom - r.top - h) / 3, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
            s.shown = true;
        }
        if (visible != (IsWindowVisible(hwnd) != 0)) ShowWindow(hwnd, visible ? SW_SHOWNOACTIVATE : SW_HIDE);
        if (!visible) return;
        // Windows puts a "Ghost" window in the place of one that stopped responding
        const HWND front = GetForegroundWindow(); wchar_t name[16] = L"";
        if (front) GetClassNameW(front, name, 16);
        const bool top = front == s.over || wcscmp(name, L"Ghost") == 0;
        const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        if (top) { SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, flags); return; }
        if (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_TOPMOST) SetWindowPos(hwnd, HWND_NOTOPMOST, 0, 0, 0, 0, flags);
        const HWND before = GetWindow(s.over, GW_HWNDPREV);
        if (before && before != hwnd) SetWindowPos(hwnd, before, 0, 0, 0, 0, flags);
    }

    LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        State* s = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        switch (msg)
        {
        case WM_NCCREATE: SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams)); break;
        case WM_TIMER:
            if (GetTickCount64() - s->placed >= 250) { s->placed = GetTickCount64(); Place(hwnd, *s); }
            if (IsWindowVisible(hwnd)) InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_PAINT: Paint(hwnd, *s); return 0;
        case WM_ERASEBKGND: return 1;
        case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
        case WM_NCHITTEST: return HTCAPTION;      // it can be dragged out of the way
        case WM_DESTROY: PostQuitMessage(0); return 0;
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    void Run(State* s)
    {
        MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);     // the queue exists before Hide posts to it
        s->thread = GetCurrentThreadId(); SetEvent(s->ready);
        WNDCLASSEXW wc{ sizeof wc }; wc.lpfnWndProc = Proc; wc.hInstance = Module(); wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.lpszClassName = kClass;
        RegisterClassExW(&wc);
        HDC screen = GetDC(nullptr); s->dpi = GetDeviceCaps(screen, LOGPIXELSY); ReleaseDC(nullptr, screen);
        // Qt's default font on Windows
        s->font = CreateFontW(-Px(*s, 11), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"MS Shell Dlg 2");
        // No owner: an owned window would share Radiant's input queue and hang with it
        const DWORD style = WS_POPUP | WS_CAPTION, ex = WS_EX_DLGMODALFRAME | WS_EX_NOACTIVATE;
        RECT size{ 0, 0, Px(*s, 380), Px(*s, 11 + 16 + 6 + 18 + 8 + 32 + 11) }; AdjustWindowRectEx(&size, style, FALSE, ex);
        HWND hwnd = CreateWindowExW(ex, kClass, L"Team Create", style, 0, 0, size.right - size.left, size.bottom - size.top, nullptr, nullptr, wc.hInstance, s);
        if (hwnd) ColorTitle(hwnd, *s);
        if (hwnd)
        {
            SetTimer(hwnd, kFrame, 40, nullptr);
            while (GetMessageW(&m, nullptr, 0, 0) > 0)
            {
                if (!m.hwnd && m.message == WM_APP) { DestroyWindow(hwnd); continue; }
                DispatchMessageW(&m);
            }
        }
        DeleteObject(s->font);
        UnregisterClassW(kClass, wc.hInstance);
    }
}

namespace joinwindow
{
    void Show(HWND over, const std::wstring& title, const std::wstring& map, const std::wstring& line1, const std::wstring& line2, const Colors& colors)
    {
        Hide();
        State* s = new State; s->over = over; s->title = title; s->map = map; s->line1 = line1; s->line2 = line2; s->colors = colors; s->since = GetTickCount64();
        s->ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        try { g_thread = new std::thread(Run, s); } catch (...) { if (s->ready) CloseHandle(s->ready); delete s; return; }
        g_state = s; if (s->ready) WaitForSingleObject(s->ready, 5000);
    }
    void Hide()
    {
        if (!g_thread) return;
        PostThreadMessageW(g_state->thread, WM_APP, 0, 0);
        g_thread->join(); delete g_thread; g_thread = nullptr;
        if (g_state->ready) CloseHandle(g_state->ready);
        delete g_state; g_state = nullptr;
    }
}
