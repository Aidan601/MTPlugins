#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>
#include "festive.h"
#include "app.h"
#include "config.h"
#include "dock.h"
#include "log.h"
#include "qt.h"
#include "theme.h"

namespace
{
    int g_force = -1;                    // command channel, for tests: 1 December, 0 not, -1 by date
    int g_enabled = -1;                  // [holiday] enabled as last read, -1 = not yet
    bool ReadEnabled() { return GetPrivateProfileIntW(L"holiday", L"enabled", 1, Cfg().iniPath.c_str()) != 0; }

    // ---- Qt painting, resolved on first use ----
    struct QRect { int x1, y1, x2, y2; };
    void  (*p_update)(void*);
    void* (*p_painterCtor)(void*, void*);
    void  (*p_painterDtor)(void*);
    void  (*p_drawImage)(void*, const QRect*, const void*);
    void* (*p_imageCtor)(void*, const unsigned char*, int, int, int, int, void (*)(void*), void*);
    void  (*p_imageDtor)(void*);

    template <typename T> bool Get(T& out, const wchar_t* dll, const char* name)
    {
        HMODULE m = GetModuleHandleW(dll);
        out = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
        if (!out) LOG("festive: missing %S!%s", dll, name);
        return out != nullptr;
    }
    bool Resolve()
    {
        static const bool ok = qt::Bind()
            && Get(p_update, L"Qt5Widgets64r.dll", "?update@QWidget@@QEAAXXZ")
            && Get(p_painterCtor, L"Qt5Gui64r.dll", "??0QPainter@@QEAA@PEAVQPaintDevice@@@Z")
            && Get(p_painterDtor, L"Qt5Gui64r.dll", "??1QPainter@@QEAA@XZ")
            && Get(p_drawImage, L"Qt5Gui64r.dll", "?drawImage@QPainter@@QEAAXAEBVQRect@@AEBVQImage@@@Z")
            && Get(p_imageCtor, L"Qt5Gui64r.dll", "??0QImage@@QEAA@PEBEHHHW4Format@0@P6AXPEAX@Z2@Z")
            && Get(p_imageDtor, L"Qt5Gui64r.dll", "??1QImage@@UEAA@XZ");
        return ok;
    }

    // ---- flakes, in pixels of the visible part of the widget ----
    struct Flake { float x, y, r, speed, sway, phase, alpha; bool star; };
    struct Surface
    {
        void* content = nullptr;         // painted behind its children
        void* window = nullptr;          // its dialog, the same widget when nothing scrolls
        std::vector<Flake> flakes;
        std::vector<uint32_t> pixels;    // premultiplied ARGB
        int w = 0, h = 0, top = 0;       // visible size, top = the scroll offset
        unsigned frames = 0;
    };
    constexpr UINT kFrameMs = 33;
    std::vector<Surface>& g_surfaces = *new std::vector<Surface>;   // never destroyed: Qt can paint after this DLL's statics are gone
    UINT_PTR g_timer = 0;
    LARGE_INTEGER g_last{};
    double g_drawMs = 0;
    unsigned g_seed = 1;

    float Rand(float a, float b)
    {
        g_seed = g_seed * 1664525u + 1013904223u;
        return a + (b - a) * float(g_seed >> 8) / 16777216.0f;
    }
    Flake NewFlake(const Surface& s, bool anywhere)
    {
        Flake f;
        f.star = Rand(0, 1) < 0.14f;
        f.r = f.star ? Rand(4.0f, 6.0f) : Rand(0.9f, 2.6f);
        f.speed = f.star ? Rand(24, 36) : 12 + f.r * 13;
        f.x = Rand(0, float(s.w));
        f.y = anywhere ? Rand(-10, float(s.h)) : -f.r - Rand(2, 30);
        f.sway = Rand(4, 14);
        f.phase = Rand(0, 6.28f);
        f.alpha = Rand(0.35f, 0.8f);
        return f;
    }

    // false = nothing to draw on
    bool Measure(Surface& s)
    {
        int x, y, w, h, wx, wy, ww, wh;
        qt::Geometry(s.content, x, y, w, h);
        qt::Geometry(s.window, wx, wy, ww, wh);
        const bool scrolls = s.content != s.window;
        const int top = scrolls ? std::max(0, -y) : 0, vh = std::min(h - top, wh);
        if (w <= 0 || vh <= 0 || w > 4096 || vh > 4096) return false;
        s.top = top;
        if (w == s.w && vh == s.h) return true;
        s.w = w; s.h = vh;
        s.pixels.assign(size_t(w) * vh, 0);
        s.flakes.clear();
        for (int i = std::min(160, w * vh / 4200); i > 0; --i) s.flakes.push_back(NewFlake(s, true));
        return true;
    }

    void Stamp(Surface& s, const Flake& f, uint32_t rgb)
    {
        const float cx = f.x + f.sway * std::sin(f.phase);
        const int x1 = std::max(0, int(cx - f.r - 1)), x2 = std::min(s.w - 1, int(cx + f.r + 2));
        const int y1 = std::max(0, int(f.y - f.r - 1)), y2 = std::min(s.h - 1, int(f.y + f.r + 2));
        const float turn = f.phase * 0.35f;
        const float alpha = f.alpha * (1 - 0.6f * std::clamp((f.y + s.top - 140) / 60, 0.0f, 1.0f));   // full behind the logo, faint behind the text
        for (int y = y1; y <= y2; ++y)
            for (int x = x1; x <= x2; ++x)
            {
                const float dx = x + 0.5f - cx, dy = y + 0.5f - f.y, d = std::sqrt(dx * dx + dy * dy);
                float cover = f.r + 0.5f - d;
                if (f.star)                                  // three lines through the center, thin at the tips
                {
                    float line = 9;
                    for (int k = 0; k < 3; ++k) line = std::min(line, std::fabs(dx * std::sin(turn + k * 1.0472f) - dy * std::cos(turn + k * 1.0472f)));
                    cover = std::min(cover, 1.15f - line);
                }
                cover = std::clamp(cover, 0.0f, 1.0f) * alpha;
                if (cover <= 0) continue;
                uint32_t& p = s.pixels[size_t(y) * s.w + x];
                const uint32_t a = uint32_t(cover * 255 + 0.5f);
                if (a <= (p >> 24)) continue;                // the denser of two overlapping flakes
                p = a << 24 | (((rgb >> 16) & 255) * a / 255) << 16 | (((rgb >> 8) & 255) * a / 255) << 8 | (rgb & 255) * a / 255;
            }
    }

    bool OnEvent(void*, void* watched, int type)
    {
        if (type != 12 /* Paint */ || !festive::Season()) return false;
        for (Surface& s : g_surfaces)
        {
            if (s.content != watched || !Measure(s)) continue;
            LARGE_INTEGER t0, t1, freq; QueryPerformanceCounter(&t0);
            ModToolsThemeColors colors{ sizeof(ModToolsThemeColors) };
            const uint32_t rgb = theme::Colors(colors) && !colors.dark ? 0x7FA6D6 : 0xFFFFFF;   // white is lost on a light window
            std::fill(s.pixels.begin(), s.pixels.end(), 0u);
            for (const Flake& f : s.flakes) Stamp(s, f, rgb);
            alignas(16) char image[64], painter[16];
            p_imageCtor(image, reinterpret_cast<const unsigned char*>(s.pixels.data()), s.w, s.h, s.w * 4, 6 /* Format_ARGB32_Premultiplied */, nullptr, nullptr);
            p_painterCtor(painter, static_cast<char*>(watched) + 16);   // QWidget's QPaintDevice base
            const QRect to{ 0, s.top, s.w - 1, s.top + s.h - 1 };
            p_drawImage(painter, &to, image);
            p_painterDtor(painter);
            p_imageDtor(image);
            ++s.frames;
            QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&freq);
            g_drawMs += (double(t1.QuadPart - t0.QuadPart) * 1000 / freq.QuadPart - g_drawMs) * 0.1;
        }
        return false;
    }

    void CALLBACK Step(HWND, UINT, UINT_PTR, DWORD)
    {
        LARGE_INTEGER now, freq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&freq);
        const float dt = std::min(0.1f, float(double(now.QuadPart - g_last.QuadPart) / freq.QuadPart));
        g_last = now;
        bool any = false;
        for (Surface& s : g_surfaces)
        {
            if (!qt::IsVisible(s.window)) continue;
            any = true;
            for (Flake& f : s.flakes)
            {
                f.y += f.speed * dt;
                f.phase += dt * (f.star ? 0.7f : 1.1f);
                if (f.y - f.r > s.h) f = NewFlake(s, false);
            }
            p_update(s.content);         // once more after the season ends, to clear the flakes
        }
        if (!any || !festive::Season()) { KillTimer(nullptr, g_timer); g_timer = 0; }
    }

    // ---- program icons ----
    // Set on the native windows only: Qt and the theme's own logo keep their icon and never see this one.
    struct Icons { HICON small_, big; };
    std::unordered_map<HWND, Icons> g_own;   // what each window had
    Icons g_festive{};
    HICON Icon(HWND h, WPARAM which)
    {
        DWORD_PTR r = 0;
        SendMessageTimeoutW(h, WM_GETICON, which, 0, SMTO_ABORTIFHUNG, 200, &r);
        return reinterpret_cast<HICON>(r);
    }
    void SetIcon(HWND h, WPARAM which, HICON icon) { SendMessageTimeoutW(h, WM_SETICON, which, reinterpret_cast<LPARAM>(icon), SMTO_ABORTIFHUNG, 200, nullptr); }

    BOOL CALLBACK Dress(HWND h, LPARAM)
    {
        wchar_t cls[8] = {};
        if (!IsWindowVisible(h) || !(GetWindowLongW(h, GWL_STYLE) & WS_SYSMENU) || !GetClassNameW(h, cls, 8) || wcsncmp(cls, L"Qt5", 3) != 0) return TRUE;
        const Icons now{ Icon(h, ICON_SMALL), Icon(h, ICON_BIG) };
        // no icon of its own: the title bar shows the program's, or none when the frame says so
        if (!now.small_ && !now.big && !g_own.count(h) && (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_DLGMODALFRAME)) return TRUE;
        // an icon that is not ours was set by Qt or a theme in the meantime: that is the one to put back
        Icons& own = g_own[h];
        if (now.small_ != g_festive.small_) { own.small_ = now.small_; SetIcon(h, ICON_SMALL, g_festive.small_); }
        if (now.big != g_festive.big) { own.big = now.big; SetIcon(h, ICON_BIG, g_festive.big); }
        return TRUE;
    }
    HMODULE Self()
    {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&g_force), &self);
        return self;
    }

    // ---- the launcher's buttons for APE and Radiant ----
    struct Button { const char* text; int icon; const char* file; void* action; };
    Button g_buttons[] = { { "Asset Editor", 302, ":/resources/AssetEditor.png", nullptr }, { "Open in Radiant", 301, ":/resources/Radiant.png", nullptr } };
    bool g_buttonsOn = false;

    // The pixels live forever: a QPixmap made from them may share the memory.
    bool AddPicture(void* icon, int id, int size)
    {
        static void* (*fromImage)(void*, const void*, int) = nullptr;
        static void (*addPixmap)(void*, const void*, int, int) = nullptr;
        static void (*pixmapDtor)(void*) = nullptr;
        static const bool ok = Resolve() && Get(fromImage, L"Qt5Gui64r.dll", "?fromImage@QPixmap@@SA?AV1@AEBVQImage@@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z")
            && Get(addPixmap, L"Qt5Gui64r.dll", "?addPixmap@QIcon@@QEAAXAEBVQPixmap@@W4Mode@1@W4State@1@@Z") && Get(pixmapDtor, L"Qt5Gui64r.dll", "??1QPixmap@@UEAA@XZ");
        if (!ok) return false;
        HICON h = static_cast<HICON>(LoadImageW(Self(), MAKEINTRESOURCEW(id), IMAGE_ICON, size, size, 0));
        if (!h) return false;
        BITMAPINFO bi{};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), size, -size, 1, 32, BI_RGB };
        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(nullptr);
        HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
        bool done = false;
        if (bmp)
        {
            HGDIOBJ old = SelectObject(dc, bmp);
            done = DrawIconEx(dc, 0, 0, h, size, size, 0, nullptr, DI_NORMAL) != 0;   // premultiplied on an empty DIB
            GdiFlush();
            SelectObject(dc, old);
            if (done)
            {
                auto* px = new uint32_t[size_t(size) * size];
                memcpy(px, bits, size_t(size) * size * 4);
                alignas(16) unsigned char image[64] = {}, pixmap[64] = {};
                p_imageCtor(image, reinterpret_cast<const unsigned char*>(px), size, size, size * 4, 6 /* Format_ARGB32_Premultiplied */, nullptr, nullptr);
                fromImage(pixmap, image, 0);
                addPixmap(icon, pixmap, 0, 1);   // Normal, Off
                pixmapDtor(pixmap);
                p_imageDtor(image);
            }
            DeleteObject(bmp);
        }
        DeleteDC(dc);
        DestroyIcon(h);
        return done;
    }
    void DressButtons(bool on)
    {
        if (!app::IsLauncher() || on == g_buttonsOn) return;
        static void* (*iconCtor)(void*) = nullptr;
        static void* (*iconFromFile)(void*, const void*) = nullptr;
        static void (*iconDtor)(void*) = nullptr;
        static void (*setIcon)(void*, const void*) = nullptr;
        static const bool ok = qt::Bind() && Get(iconCtor, L"Qt5Gui64r.dll", "??0QIcon@@QEAA@XZ") && Get(iconFromFile, L"Qt5Gui64r.dll", "??0QIcon@@QEAA@AEBVQString@@@Z")
            && Get(iconDtor, L"Qt5Gui64r.dll", "??1QIcon@@QEAA@XZ") && Get(setIcon, L"Qt5Widgets64r.dll", "?setIcon@QAction@@QEAAXAEBVQIcon@@@Z");
        void* main = ok ? dock::MainWindowWidget() : nullptr;
        if (!main) return;
        g_buttonsOn = on;
        int set = 0;
        for (Button& b : g_buttons)
        {
            if (!b.action)
                for (void* c : qt::Children(main))
                {
                    if (!qt::IsA(c, "QAction")) continue;
                    std::string t = qt::ActionText(c);
                    t.erase(std::remove(t.begin(), t.end(), '&'), t.end());
                    if (t == b.text) b.action = c;
                }
            if (!b.action) continue;
            alignas(16) unsigned char icon[16] = {};
            if (on)
            {
                iconCtor(icon);
                bool all = true;
                for (int size : { 16, 24, 32, 48, 64 }) all &= AddPicture(icon, b.icon, size);
                if (all) { setIcon(b.action, icon); ++set; }
            }
            else
            {
                // loaded again by name, so a theme picked meanwhile gives its own icon
                qt::QStr file(b.file);
                iconFromFile(icon, &file.d);
                setIcon(b.action, icon);
                ++set;
            }
            iconDtor(icon);
        }
        LOG("festive: %d launcher button(s) %s", set, on ? "with the holiday icon" : "with their own icon back");
    }

    void DressWindows(bool on)
    {
        if (on)
        {
            if (!g_festive.big)
            {
                const LPCWSTR id = MAKEINTRESOURCEW(app::IsLauncher() ? 303 : app::IsApe() ? 302 : 301);
                auto load = [&](int metric) { return static_cast<HICON>(LoadImageW(Self(), id, IMAGE_ICON, GetSystemMetrics(metric), GetSystemMetrics(metric), 0)); };
                g_festive = { load(SM_CXSMICON), load(SM_CXICON) };
                if (!g_festive.small_ || !g_festive.big) { static bool once = false; if (!once) LOG("festive: no icons (Win32 %lu)", GetLastError()); once = true; return; }
            }
            EnumThreadWindows(GetCurrentThreadId(), Dress, 0);
            for (auto it = g_own.begin(); it != g_own.end();) it = IsWindow(it->first) ? std::next(it) : g_own.erase(it);
            return;
        }
        for (auto& [h, own] : g_own)
        {
            if (!IsWindow(h)) continue;
            if (Icon(h, ICON_SMALL) == g_festive.small_) SetIcon(h, ICON_SMALL, own.small_);
            if (Icon(h, ICON_BIG) == g_festive.big) SetIcon(h, ICON_BIG, own.big);
        }
        g_own.clear();
    }
}

namespace festive
{
    bool December()
    {
        if (g_force >= 0) return g_force == 1;
        SYSTEMTIME t; GetLocalTime(&t);
        return t.wMonth == 12;
    }
    bool Enabled()
    {
        if (g_enabled < 0) g_enabled = ReadEnabled();
        return g_enabled == 1;
    }
    bool Season() { return December() && Enabled(); }

    void SetEnabled(bool on)
    {
        if (on == Enabled()) return;
        WritePrivateProfileStringW(L"holiday", L"enabled", on ? L"1" : L"0", Cfg().iniPath.c_str());
        g_enabled = on;
    }

    bool Tick()
    {
        static ULONGLONG next = 0;
        static int shown = -1;               // the look last reported: 0 none, 1 December but off, 2 on
        const ULONGLONG now = GetTickCount64();
        const int state = Season() ? 2 : December() ? 1 : 0;
        if (now < next && state == shown) return false;
        next = now + 500;
        if (state) g_enabled = ReadEnabled();    // the other programs share the switch
        const int look = Season() ? 2 : December() ? 1 : 0;
        DressWindows(look == 2);
        DressButtons(look == 2);
        Shortcuts(look == 2);
        const bool changed = look != shown && shown >= 0;
        shown = look;
        return changed;
    }

    const char* Preference(const char* cmd)
    {
        if (!cmd || strncmp(cmd, "holiday", 7) != 0) return nullptr;
        if (!December()) return "";
        if (cmd[7] == ' ') SetEnabled(cmd[8] != '0');
        return Enabled() ? "1" : "0";
    }

    void Snow(void* content, void* window)
    {
        if (!content || !window || !Season() || !Resolve()) return;
        bool known = false;
        for (Surface& s : g_surfaces) known = known || s.content == content;
        if (!known)
        {
            static void* filter = qt::MakeEventFilter(OnEvent, nullptr);
            Surface s; s.content = content; s.window = window;
            g_surfaces.push_back(s);
            qt::InstallFilter(content, filter);
        }
        if (g_timer) return;
        g_seed = GetTickCount() | 1;
        QueryPerformanceCounter(&g_last);
        g_timer = SetTimer(nullptr, 0, kFrameMs, Step);
    }

    std::string Command(const std::string& args)
    {
        if (args == "on") g_force = 1;
        else if (args == "off") g_force = 0;
        else if (args == "auto") g_force = -1;
        else if (args == "enable" || args == "disable") SetEnabled(args == "enable");
        else if (!args.empty() && args != "status") return "festive [on|off|auto|enable|disable]";
        char text[200];
        snprintf(text, sizeof text, "%s (%s), switch %s, %zu window icons, %d shortcuts, timer %s, %.2f ms a frame", December() ? "December" : "not December", g_force < 0 ? "by date" : "forced", Enabled() ? "on" : "off", g_own.size(), DressedShortcuts(), g_timer ? "on" : "off", g_drawMs);
        std::string r = text;
        for (const Surface& s : g_surfaces)
        {
            snprintf(text, sizeof text, "\n%dx%d at %d, %zu flakes, %u frames", s.w, s.h, s.top, s.flakes.size(), s.frames);
            r += text;
        }
        return r;
    }
}
