#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <vector>
#include "screenshots.h"
#include "browse.h"
#include "log.h"
#include "qt.h"
#include "theme.h"

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")

// MAP: Decode (WIC), Work (download thread), Canvas helpers, DrawStrip, viewer (BuildViewer, DrawViewer, Open), Tick

namespace
{
    constexpr size_t kMaxBytes = 1u << 20;           // per image, the list allows 500 KB
    constexpr size_t kMaxKept = 32u << 20;           // downloaded images kept while the window looks at other plugins
    constexpr UINT   kMaxSide = 4096;
    constexpr int    kThumbW = 480, kThumbH = 270;   // kept per image, drawn smaller
    constexpr int    kGap = 8;

    struct Bits { int w = 0, h = 0; std::vector<uint32_t> px; };      // 0x00RRGGBB
    struct Image { bool ok = false; std::string bytes; Bits thumb; }; // ok = false: could not be loaded
    using ImagePtr = std::shared_ptr<const Image>;

    // never destroyed: Qt may paint after this DLL's statics are gone at process exit, a worker may still run
    std::mutex& g_mu = *new std::mutex;
    std::map<std::string, ImagePtr>& g_images = *new std::map<std::string, ImagePtr>;   // by SHA-256, under g_mu
    std::vector<browse::Shot>& g_wanted = *new std::vector<browse::Shot>;               // the shown plugin's, under g_mu
    bool     g_working = false;                      // under g_mu
    unsigned g_arrived = 0;                          // under g_mu, bumped per image

    // ---- decoding ----
    // PNG or JPEG scaled down to fit maxW x maxH, never up. COM must be initialized on the thread.
    bool Decode(const std::string& bytes, int maxW, int maxH, Bits& out)
    {
        using Microsoft::WRL::ComPtr;
        const auto* b = reinterpret_cast<const unsigned char*>(bytes.data());
        const bool png = bytes.size() > 8 && memcmp(b, "\x89PNG\r\n\x1a\n", 8) == 0, jpg = bytes.size() > 8 && b[0] == 0xFF && b[1] == 0xD8;
        if ((!png && !jpg) || maxW < 1 || maxH < 1) return false;
        ComPtr<IWICImagingFactory> f; ComPtr<IWICStream> stream; ComPtr<IWICBitmapDecoder> dec; ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> conv; ComPtr<IWICBitmapScaler> scale;
        UINT w = 0, h = 0;
        // the decoder is named, so a file never reaches a codec of its own choice
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) || FAILED(f->CreateStream(&stream))
            || FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(b), DWORD(bytes.size())))
            || FAILED(f->CreateDecoder(png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, &GUID_VendorMicrosoftBuiltIn, &dec))
            || FAILED(dec->Initialize(stream.Get(), WICDecodeMetadataCacheOnDemand)) || FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h))
            || !w || !h || w > kMaxSide || h > kMaxSide || FAILED(f->CreateFormatConverter(&conv))
            || FAILED(conv->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGR, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom))) return false;
        const double k = (std::min)({ 1.0, double(maxW) / w, double(maxH) / h });
        out.w = (std::max)(1, int(w * k + 0.5)); out.h = (std::max)(1, int(h * k + 0.5));
        out.px.assign(size_t(out.w) * out.h, 0);
        IWICBitmapSource* src = conv.Get();
        if (out.w != int(w) || out.h != int(h))
        {
            if (FAILED(f->CreateBitmapScaler(&scale)) || FAILED(scale->Initialize(conv.Get(), out.w, out.h, WICBitmapInterpolationModeFant))) return false;
            src = scale.Get();
        }
        return SUCCEEDED(src->CopyPixels(nullptr, UINT(out.w) * 4, UINT(out.px.size() * 4), reinterpret_cast<BYTE*>(out.px.data())));
    }

    // ---- download thread ----
    void Work(void*)
    {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;)
        {
            browse::Shot next;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = std::find_if(g_wanted.begin(), g_wanted.end(), [](const browse::Shot& s) { return !g_images.count(s.sha256); });
                if (it == g_wanted.end()) { g_working = false; break; }
                next = *it;
            }
            auto image = std::make_shared<Image>();
            std::string err;
            if (!browse::Fetch(next.url, next.local, kMaxBytes, image->bytes, err)) {}
            else if (browse::Sha256(image->bytes) != next.sha256) err = "it does not match its SHA-256";
            else if (!Decode(image->bytes, kThumbW, kThumbH, image->thumb)) err = "not a readable PNG or JPEG";
            image->ok = err.empty();
            if (!image->ok) { image->bytes.clear(); LOG("screenshots: %s: %s", next.url.c_str(), err.c_str()); }
            std::lock_guard<std::mutex> lk(g_mu);
            g_images[next.sha256] = image;
            ++g_arrived;
        }
        if (SUCCEEDED(com)) CoUninitialize();
    }

    // ---- Qt ----
    void* (*p_imageCtor)(void*, const unsigned char*, int, int, int, int, void (*)(void*), void*);
    void  (*p_imageDtor)(void*);
    void* (*p_pixmapFromImage)(void*, const void*, int);
    void  (*p_pixmapDtor)(void*);
    void  (*p_labelSetPixmap)(void*, const void*);
    void* (*p_cursorCtor)(void*, int);
    void  (*p_cursorDtor)(void*);
    void  (*p_setCursor)(void*, const void*);

    bool Resolve()
    {
        const wchar_t* w = L"Qt5Widgets64r.dll"; const wchar_t* g = L"Qt5Gui64r.dll";
        auto get = [](auto& out, const wchar_t* dll, const char* name)
        {
            HMODULE m = GetModuleHandleW(dll);
            out = m ? reinterpret_cast<std::remove_reference_t<decltype(out)>>(GetProcAddress(m, name)) : nullptr;
            if (!out) LOG("screenshots: missing %S!%s", dll, name);
            return out != nullptr;
        };
        return qt::PanelBound()
            & get(p_imageCtor, g, "??0QImage@@QEAA@PEBEHHHW4Format@0@P6AXPEAX@Z2@Z")
            & get(p_imageDtor, g, "??1QImage@@UEAA@XZ")
            & get(p_pixmapFromImage, g, "?fromImage@QPixmap@@SA?AV1@AEBVQImage@@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z")
            & get(p_pixmapDtor, g, "??1QPixmap@@UEAA@XZ")
            & get(p_labelSetPixmap, w, "?setPixmap@QLabel@@QEAAXAEBVQPixmap@@@Z")
            & get(p_cursorCtor, g, "??0QCursor@@QEAA@W4CursorShape@Qt@@@Z")
            & get(p_cursorDtor, g, "??1QCursor@@QEAA@XZ")
            & get(p_setCursor, w, "?setCursor@QWidget@@QEAAXAEBVQCursor@@@Z");
    }

    // A label showing a picture. The pixels stay until the next picture is set, the pixmap may share them.
    struct Picture { void* label = nullptr; Bits bits; };
    void SetPicture(Picture& p, Bits&& bits)
    {
        alignas(8) char image[64] = {}, pixmap[64] = {};
        p_imageCtor(image, reinterpret_cast<const unsigned char*>(bits.px.data()), bits.w, bits.h, bits.w * 4, 4 /* Format_RGB32 */, nullptr, nullptr);
        p_pixmapFromImage(pixmap, image, 0);
        p_labelSetPixmap(p.label, pixmap);
        p_pixmapDtor(pixmap);
        p_imageDtor(image);
        p.bits = std::move(bits);
    }
    void SetHandCursor(void* widget)
    {
        alignas(8) char cursor[16] = {};
        p_cursorCtor(cursor, 13 /* PointingHandCursor */);
        p_setCursor(widget, cursor);
        p_cursorDtor(cursor);
    }

    struct Cell { int x, y, w, h; };
    void Fill(Bits& to, const Cell& c, uint32_t rgb)
    {
        for (int y = (std::max)(0, c.y); y < (std::min)(to.h, c.y + c.h); ++y)
            for (int x = (std::max)(0, c.x); x < (std::min)(to.w, c.x + c.w); ++x) to.px[size_t(y) * to.w + x] = rgb;
    }
    // `from` fitted into the cell, averaging the pixels each target pixel covers
    void DrawInto(Bits& to, const Cell& c, const Bits& from)
    {
        if (from.px.empty()) return;
        const double k = (std::min)({ 1.0, double(c.w) / from.w, double(c.h) / from.h });
        const int w = (std::max)(1, int(from.w * k + 0.5)), h = (std::max)(1, int(from.h * k + 0.5));
        const int ox = c.x + (c.w - w) / 2, oy = c.y + (c.h - h) / 2;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
            {
                const int tx = ox + x, ty = oy + y;
                if (tx < 0 || ty < 0 || tx >= to.w || ty >= to.h) continue;
                const int x1 = x * from.w / w, x2 = (std::max)(x1 + 1, (x + 1) * from.w / w), y1 = y * from.h / h, y2 = (std::max)(y1 + 1, (y + 1) * from.h / h);
                unsigned r = 0, g = 0, b = 0, n = 0;
                for (int sy = y1; sy < y2; ++sy)
                    for (int sx = x1; sx < x2; ++sx) { const uint32_t p = from.px[size_t(sy) * from.w + sx]; r += p >> 16 & 255; g += p >> 8 & 255; b += p & 255; ++n; }
                to.px[size_t(ty) * to.w + tx] = (r / n) << 16 | (g / n) << 8 | (b / n);
            }
    }
    ModToolsThemeColors Colors()
    {
        ModToolsThemeColors c{};
        c.size = sizeof c;
        if (!theme::Colors(c)) { c.window = 0xF0F0F0; c.panel = 0xE0E0E0; c.border = 0xA0A0A0; }
        return c;
    }

    // ---- the thumbnails ----
    Picture& g_strip = *new Picture;
    Picture& g_large = *new Picture;                 // the label of the large view
    void* g_owner = nullptr;                         // the Plugins window
    void* g_viewer = nullptr; void* g_caption = nullptr; void* g_prev = nullptr; void* g_next = nullptr;
    void* g_filter = nullptr;
    std::string g_plugin, g_title;
    std::vector<browse::Shot>& g_shots = *new std::vector<browse::Shot>;   // of g_plugin, without the ones that failed
    std::vector<Cell>& g_cells = *new std::vector<Cell>;                   // of g_shots in the strip
    unsigned g_shownArrived = 0;
    int   g_stripW = 0;
    int   g_index = -1;                              // the large one, -1 = closed
    int   g_viewW = 0, g_viewH = 0;
    bool  g_viewDirty = false;
    int   g_clicked = -1, g_step = 0;                // set by events, handled in Tick
    bool  g_close = false;

    // null while it loads and when it failed, which can happen at any moment after Show looked
    ImagePtr Find(const browse::Shot& s)
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_images.find(s.sha256);
        return it == g_images.end() || !it->second->ok ? nullptr : it->second;
    }

    void DrawStrip()
    {
        g_cells.clear();
        qt::SetVisible(g_strip.label, !g_shots.empty());
        if (g_shots.empty() || g_stripW < 60) return;
        const int n = int(g_shots.size()), cols = (std::max)(2, g_stripW / 190);
        const int cw = (std::min)(240, (g_stripW - kGap * (cols - 1)) / cols), ch = cw * 9 / 16;
        const ModToolsThemeColors c = Colors();
        Bits b;
        b.w = (std::min)(n, cols) * (cw + kGap) - kGap; b.h = ((n + cols - 1) / cols) * (ch + kGap) - kGap;
        b.px.assign(size_t(b.w) * b.h, c.window);
        for (int i = 0; i < n; ++i)
        {
            const Cell cell{ (i % cols) * (cw + kGap), (i / cols) * (ch + kGap), cw, ch };
            Fill(b, cell, c.border);
            Fill(b, { cell.x + 1, cell.y + 1, cw - 2, ch - 2 }, c.panel);
            if (ImagePtr image = Find(g_shots[i])) DrawInto(b, { cell.x + 1, cell.y + 1, cw - 2, ch - 2 }, image->thumb);
            g_cells.push_back(cell);
        }
        qt::SetMinimumSize(g_strip.label, 1, b.h);
        SetPicture(g_strip, std::move(b));
    }

    // ---- the large view ----
    void DrawViewer()
    {
        int x, y, w, h;
        qt::Geometry(g_large.label, x, y, w, h);
        if (w < 16 || h < 16 || g_index < 0 || g_index >= int(g_shots.size())) return;
        g_viewW = w; g_viewH = h; g_viewDirty = false;
        Bits b; b.w = w; b.h = h;
        b.px.assign(size_t(w) * h, Colors().window);
        Bits full;
        if (ImagePtr image = Find(g_shots[g_index]))
        {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
            if (Decode(image->bytes, w, h, full)) DrawInto(b, { 0, 0, w, h }, full);
            if (SUCCEEDED(com)) CoUninitialize();
        }
        SetPicture(g_large, std::move(b));
        qt::SetLabelText(g_caption, (std::to_string(g_index + 1) + " of " + std::to_string(g_shots.size()) + (full.px.empty() ? "  Loading..." : "")).c_str());
    }

    void OnPrev(void*, void**) { g_step = -1; }
    void OnNext(void*, void**) { g_step = 1; }
    void OnClose(void*, void**) { g_close = true; }

    bool OnEvent(void*, void* watched, int type)
    {
        if (watched == g_strip.label)
        {
            if (type != 3 /* MouseButtonRelease */) return false;
            int x = 0, y = 0;
            qt::CursorIn(watched, x, y);
            for (size_t i = 0; i < g_cells.size(); ++i)
                if (x >= g_cells[i].x && y >= g_cells[i].y && x < g_cells[i].x + g_cells[i].w && y < g_cells[i].y + g_cells[i].h) g_clicked = int(i);
            return false;
        }
        if (type == 3 && watched == g_large.label) g_step = 1;
        if (type == 18 /* Hide */ && watched == g_viewer) g_index = -1;
        if (type == 6 /* KeyPress */ || type == 51 /* ShortcutOverride */)
        {
            const bool left = GetKeyState(VK_LEFT) < 0, right = GetKeyState(VK_RIGHT) < 0, esc = GetKeyState(VK_ESCAPE) < 0;
            if (!left && !right && !esc) return false;
            // Esc is a shortcut in Radiant, the accepted override turns it into a KeyPress here
            if (type == 51) qt::AcceptFilterEvent();
            else if (esc) g_close = true;
            else g_step = left ? -1 : 1;
            return true;
        }
        return false;
    }

    bool BuildViewer()
    {
        if (g_viewer) return true;
        g_viewer = qt::Dialog("Screenshots", g_owner);
        void* box = qt::VBox(g_viewer);
        qt::LayoutMargins(box, 8, 8, 8, 8);
        g_large.label = qt::Label("", g_viewer);
        qt::SetMinimumSize(g_large.label, 320, 180);
        qt::BoxAddWidget(box, g_large.label, 1);
        void* row = qt::HBox();
        g_prev = qt::PushButton("Previous", g_viewer);
        g_next = qt::PushButton("Next", g_viewer);
        g_caption = qt::Label("", g_viewer);
        void* close = qt::PushButton("Close", g_viewer);
        qt::Connect(g_prev, qt::Signal::ButtonClicked, OnPrev, nullptr);
        qt::Connect(g_next, qt::Signal::ButtonClicked, OnNext, nullptr);
        qt::Connect(close, qt::Signal::ButtonClicked, OnClose, nullptr);
        for (void* b : { g_prev, g_next, close }) { qt::NoAutoDefault(b); qt::InstallFilter(b, g_filter); }
        qt::BoxAddWidget(row, g_prev);
        qt::BoxAddWidget(row, g_next);
        qt::BoxAddWidget(row, g_caption);
        qt::BoxAddStretch(row);
        qt::BoxAddWidget(row, close);
        qt::BoxAddLayout(box, row);
        qt::InstallFilter(g_large.label, g_filter);
        qt::InstallFilter(g_viewer, g_filter);
        // 1280 x 720 pictures where the monitor has the room, over the Plugins window
        RECT o{}; MONITORINFO mi{ sizeof mi };
        const HWND owner = reinterpret_cast<HWND>(qt::WinId(g_owner));
        GetWindowRect(owner, &o);
        GetMonitorInfoW(MonitorFromWindow(owner, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& a = mi.rcWork;
        const int w = (std::min)(1296L, (a.right - a.left) * 9 / 10), h = (std::min)(775L, (a.bottom - a.top) * 8 / 10);
        qt::Resize(g_viewer, w, h);
        qt::Move(g_viewer, (std::max)(a.left, (std::min)(a.right - w, (o.left + o.right - w) / 2)), (std::max)(a.top + 30, (std::min)(a.bottom - h, (o.top + o.bottom - h) / 2)));
        return true;
    }

    void Open(int index)
    {
        if (index < 0 || index >= int(g_shots.size()) || !BuildViewer()) return;
        const bool open = g_index >= 0;
        g_index = index;
        g_viewDirty = true;
        qt::SetWindowTitle(g_viewer, (g_title + " - Screenshots").c_str());
        for (void* b : { g_prev, g_next }) qt::SetVisible(b, g_shots.size() > 1);
        if (open) return;
        qt::SetVisible(g_viewer, true);
        qt::Raise(g_viewer);
        qt::ActivateWindow(g_viewer);
    }

    void Step(int by)
    {
        const int n = int(g_shots.size());
        if (g_index >= 0 && n > 1) Open((g_index + by + n) % n);
    }
}

namespace screenshots
{
    void* BuildStrip(void* parent, void* dialog)
    {
        if (!Resolve()) return nullptr;
        g_owner = dialog;
        g_strip.label = qt::Label("", parent);
        qt::SetObjectName(g_strip.label, "PluginScreenshots");
        qt::SetMinimumSize(g_strip.label, 1, 0);
        qt::SetToolTip(g_strip.label, "Click a screenshot to see it large");
        SetHandCursor(g_strip.label);
        g_filter = qt::MakeEventFilter(OnEvent, nullptr);
        qt::InstallFilter(g_strip.label, g_filter);
        qt::SetVisible(g_strip.label, false);
        return g_strip.label;
    }

    void Show(const std::string& plugin, const std::string& title)
    {
        if (!g_strip.label) return;
        std::vector<browse::Shot> all = plugin.empty() ? std::vector<browse::Shot>() : browse::Screenshots(plugin), keep;
        const bool other = plugin != g_plugin;
        bool work = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            // a failed image is tried again when the plugin is picked again
            if (other)
                for (const browse::Shot& s : all) { auto it = g_images.find(s.sha256); if (it != g_images.end() && !it->second->ok) g_images.erase(it); }
            size_t kept = 0;
            for (const auto& i : g_images) kept += i.second->bytes.size() + i.second->thumb.px.size() * 4;
            if (other && kept > kMaxKept) g_images.clear();
            for (const browse::Shot& s : all)
            {
                auto it = g_images.find(s.sha256);
                if (it == g_images.end()) work = true;
                if (it == g_images.end() || it->second->ok) keep.push_back(s);
            }
            g_wanted = all;
            work = work && !g_working;
            if (work) g_working = true;
            g_shownArrived = g_arrived;
        }
        const bool same = !other && keep.size() == g_shots.size() && std::equal(keep.begin(), keep.end(), g_shots.begin(), [](const browse::Shot& a, const browse::Shot& b) { return a.sha256 == b.sha256; });
        if (!same) Hide();
        g_plugin = plugin; g_title = title; g_shots = keep;
        g_viewDirty = true;
        if (work && !browse::StartWorker(Work, nullptr)) { std::lock_guard<std::mutex> lk(g_mu); g_working = false; }
        DrawStrip();
    }

    void Hide() { g_index = -1; if (g_viewer) qt::SetVisible(g_viewer, false); }

    void Tick()
    {
        if (!g_strip.label) return;
        unsigned arrived;
        { std::lock_guard<std::mutex> lk(g_mu); arrived = g_arrived; }
        if (arrived != g_shownArrived) Show(g_plugin, g_title);
        int x, y, w, h;
        qt::Geometry(g_strip.label, x, y, w, h);
        if (!g_shots.empty() && w != g_stripW) { g_stripW = w; DrawStrip(); }
        if (g_close) { g_close = false; Hide(); }
        if (g_clicked >= 0) { const int i = g_clicked; g_clicked = -1; Open(i); }
        if (g_step) { const int by = g_step; g_step = 0; Step(by); }
        if (g_index < 0) return;
        qt::Geometry(g_large.label, x, y, w, h);
        if (g_viewDirty || w != g_viewW || h != g_viewH) DrawViewer();
    }

    std::string Command(const std::string& arg)
    {
        if (!g_strip.label) return "no window";
        if (arg == "next") Step(1); else if (arg == "prev") Step(-1); else if (arg == "close") Hide(); else if (!arg.empty()) Open(atoi(arg.c_str()) - 1);
        std::string out = g_plugin + ": " + std::to_string(g_shots.size()) + " screenshot(s), " + (g_index < 0 ? "none open" : std::to_string(g_index + 1) + " open");
        for (const browse::Shot& s : g_shots) { ImagePtr i = Find(s); out += "\n" + s.url + (i ? " " + std::to_string(i->bytes.size()) + " bytes" : " loading"); }
        return out;
    }
}
