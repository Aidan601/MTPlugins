// Sound and FX switches and the playback speed in the preview's tool bar, see previewbar.h.
// They are QActions, so the tool bar makes its own buttons for them. The icons are drawn here unless the theme's icon pack has them.
#include "modtools_plugin.hpp"
#include "previewbar.h"
#include "notefx.h"
#include "notesounds.h"
#include "playspeed.h"
#include "themeicons.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace ba::previewbar
{
namespace
{
    struct ListData { int ref, alloc, begin, end; void* array[1]; };
    struct List { ListData* d = nullptr; };
    struct
    {
        List* (*actions)(const void* w, List* ret) = nullptr;                          // QWidget::actions, hidden return
        void (*disposeList)(ListData* d) = nullptr;
        void (*insertAction)(void* w, void* before, void* action) = nullptr;
        void (*removeAction)(void* w, void* action) = nullptr;
        void* (*insertWidget)(void* bar, void* before, void* w) = nullptr;             // QToolBar::insertWidget
        void* (*widgetForAction)(const void* bar, void* action) = nullptr;
        void (*trigger)(void* action, int event) = nullptr;
        bool (*isEnabled)(const void* w) = nullptr;
        void (*click)(void* button) = nullptr;                                         // QAbstractButton::click
        void (*setIcon)(void* action, const void* icon) = nullptr;
        void (*deleteLater)(void* obj) = nullptr;
        void* (*imageCtor)(void* img, const unsigned char* data, int w, int h, int bpl, int format, void* cleanup, void* info) = nullptr;
        void (*imageDtor)(void* img) = nullptr;
        void* (*imageFromFile)(void* img, const void* path, const char* format) = nullptr;
        void* (*imageConvert)(const void* img, void* ret, int format, int flags) = nullptr;   // hidden return
        const unsigned char* (*imageBits)(const void* img) = nullptr;
        int (*imageWidth)(const void* img) = nullptr;
        int (*imageHeight)(const void* img) = nullptr;
        int (*imageStride)(const void* img) = nullptr;
        void* (*fromUtf8)(void* ret, const char* s, int n) = nullptr;                  // hidden return
        void (*stringDtor)(void* s) = nullptr;
        void* (*pixmapFromImage)(void* ret, const void* img, int flags) = nullptr;     // hidden return
        void (*pixmapDtor)(void* pixmap) = nullptr;
        void* (*iconCtor)(void* icon, const void* pixmap) = nullptr;
        void (*iconDtor)(void* icon) = nullptr;
    } qt;

    template <class T> bool Get(T& fn, HMODULE m, const char* name) { fn = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr; return fn != nullptr; }

    bool Bind()
    {
        HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll"), c = GetModuleHandleW(L"Qt5Core64r.dll"), g = GetModuleHandleW(L"Qt5Gui64r.dll");
        return Get(qt.actions, w, "?actions@QWidget@@QEBA?AV?$QList@PEAVQAction@@@@XZ")
            && Get(qt.disposeList, c, "?dispose@QListData@@SAXPEAUData@1@@Z")
            && Get(qt.insertAction, w, "?insertAction@QWidget@@QEAAXPEAVQAction@@0@Z")
            && Get(qt.removeAction, w, "?removeAction@QWidget@@QEAAXPEAVQAction@@@Z")
            && Get(qt.insertWidget, w, "?insertWidget@QToolBar@@QEAAPEAVQAction@@PEAV2@PEAVQWidget@@@Z")
            && Get(qt.widgetForAction, w, "?widgetForAction@QToolBar@@QEBAPEAVQWidget@@PEAVQAction@@@Z")
            && Get(qt.trigger, w, "?activate@QAction@@QEAAXW4ActionEvent@1@@Z")
            && Get(qt.isEnabled, w, "?isEnabled@QWidget@@QEBA_NXZ")
            && Get(qt.click, w, "?click@QAbstractButton@@QEAAXXZ")
            && Get(qt.setIcon, w, "?setIcon@QAction@@QEAAXAEBVQIcon@@@Z")
            && Get(qt.deleteLater, c, "?deleteLater@QObject@@QEAAXXZ")
            && Get(qt.imageCtor, g, "??0QImage@@QEAA@PEBEHHHW4Format@0@P6AXPEAX@Z2@Z")
            && Get(qt.imageDtor, g, "??1QImage@@UEAA@XZ")
            && Get(qt.imageFromFile, g, "??0QImage@@QEAA@AEBVQString@@PEBD@Z")
            && Get(qt.imageConvert, g, "?convertToFormat@QImage@@QEBA?AV1@W4Format@1@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z")
            && Get(qt.imageBits, g, "?constBits@QImage@@QEBAPEBEXZ")
            && Get(qt.imageWidth, g, "?width@QImage@@QEBAHXZ")
            && Get(qt.imageHeight, g, "?height@QImage@@QEBAHXZ")
            && Get(qt.imageStride, g, "?bytesPerLine@QImage@@QEBAHXZ")
            && Get(qt.fromUtf8, c, "?fromUtf8@QString@@SA?AV1@PEBDH@Z")
            && Get(qt.stringDtor, c, "??1QString@@QEAA@XZ")
            && Get(qt.pixmapFromImage, g, "?fromImage@QPixmap@@SA?AV1@AEBVQImage@@V?$QFlags@W4ImageConversionFlag@Qt@@@@@Z")
            && Get(qt.pixmapDtor, g, "??1QPixmap@@UEAA@XZ")
            && Get(qt.iconCtor, g, "??0QIcon@@QEAA@AEBVQPixmap@@@Z")
            && Get(qt.iconDtor, g, "??1QIcon@@QEAA@XZ");
    }

    // ---- icons, drawn on a 24 x 24 grid ----
    const int kIcon = 24, kSub = 6;
    const unsigned kBlue = 0x4A90F5, kOrange = 0xEC7F14, kGrey = 0x8C8C8C, kRed = 0xD93A2B;

    // distance to the red cross in the lower right corner
    float Cross(float x, float y)
    {
        const float dx = fabsf(x - 18.0f), dy = fabsf(y - 18.0f);
        const float along = std::clamp((dx + dy) * 0.5f, 0.0f, 3.6f);
        return hypotf(dx - along, dy - along);
    }
    bool Speaker(float x, float y, bool waves)
    {
        if (x >= 2.5f && x <= 7 && y >= 8.5f && y <= 15.5f) return true;
        if (x > 7 && x <= 12 && fabsf(y - 12) <= 3.5f + (x - 7) * 0.9f) return true;
        if (!waves || x < 12.5f || fabsf(y - 12) > (x - 10.5f) * 1.1f) return false;
        const float r = hypotf(x - 10.5f, y - 12);
        return fabsf(r - 5.5f) < 0.9f || fabsf(r - 9.5f) < 0.9f;
    }
    bool Star(float x, float y, float cx, float cy, float r) { return sqrtf(fabsf(x - cx)) + sqrtf(fabsf(y - cy)) <= sqrtf(r) || hypotf(x - cx, y - cy) < r * 0.3f; }
    bool Spark(float x, float y) { return Star(x, y, 10, 13, 9.5f) || Star(x, y, 19, 5.5f, 4.5f); }

    // the theme icon pack's own picture for the button, empty when it has none (the path exists only in packs)
    std::vector<uint32_t> FromPack(bool sound)
    {
        std::vector<uint32_t> px;
        void* path = nullptr;
        alignas(16) uint8_t file[64] = {}, img[64] = {};
        qt.fromUtf8(&path, sound ? ":/AEMainWindow/Resources/previewsound.png" : ":/AEMainWindow/Resources/previewfx.png", -1);
        qt.imageFromFile(file, &path, nullptr);
        qt.imageConvert(file, img, 5, 0);   // Format_ARGB32
        const int w = qt.imageWidth(img), h = qt.imageHeight(img), stride = qt.imageStride(img);
        if (const unsigned char* bits = w > 0 && h > 0 ? qt.imageBits(img) : nullptr)
            for (int i = 0; i < kIcon * kIcon; ++i)
                px.push_back(reinterpret_cast<const uint32_t*>(bits + size_t(i / kIcon * h / kIcon) * stride)[i % kIcon * w / kIcon]);
        qt.imageDtor(img);
        qt.imageDtor(file);
        qt.stringDtor(&path);
        return px;
    }

    std::vector<uint32_t> Draw(bool sound, bool on)
    {
        const std::vector<uint32_t> pack = FromPack(sound);
        std::vector<uint32_t> px(size_t(kIcon) * kIcon);
        for (int py = 0; py < kIcon; ++py)
            for (int ix = 0; ix < kIcon; ++ix)
            {
                unsigned n = 0, r = 0, g = 0, b = 0;
                for (int s = 0; s < kSub * kSub; ++s)
                {
                    const float x = ix + (s % kSub + 0.5f) / kSub, y = py + (s / kSub + 0.5f) / kSub;
                    unsigned c = 0;
                    const float cross = on ? 99.0f : Cross(x, y);
                    if (cross < 1.2f) c = kRed;
                    else if (!pack.empty()) c = pack[size_t(py) * kIcon + ix] >> 24 ? pack[size_t(py) * kIcon + ix] & 0xFFFFFF : 0;
                    else if (cross > 2.4f && (sound ? Speaker(x, y, on) : Spark(x, y))) c = on ? (sound ? kBlue : kOrange) : kGrey;
                    if (!c) continue;
                    ++n; r += c >> 16; g += c >> 8 & 255; b += c & 255;
                }
                if (n) px[size_t(py) * kIcon + ix] = (n * 255 / (kSub * kSub)) << 24 | (r / n) << 16 | (g / n) << 8 | (b / n);
            }
        return px;
    }

    void SetIcon(void* action, bool sound, bool on)
    {
        const std::vector<uint32_t> px = Draw(sound, on);
        alignas(16) uint8_t img[64] = {}, pix[64] = {}, icon[16] = {};
        qt.imageCtor(img, reinterpret_cast<const unsigned char*>(px.data()), kIcon, kIcon, kIcon * 4, 5, nullptr, nullptr);   // Format_ARGB32
        qt.pixmapFromImage(pix, img, 0);
        qt.iconCtor(icon, pix);
        qt.setIcon(action, icon);
        qt.iconDtor(icon);
        qt.pixmapDtor(pix);
        qt.imageDtor(img);
    }

    // ---- the buttons ----
    struct Button { void* action = nullptr; int shown = -1; };
    Button g_sound, g_fx;
    void* g_bar = nullptr;
    bool g_failed = false;
    unsigned g_switches = 0;             // the icon pack the icons were made with
    ULONGLONG g_nextTry = 0;

    void OnSound(void*) { ba::notesounds::SetOn(!ba::notesounds::On()); }
    const double kSpeeds[] = {0.1, 0.25, 0.5, 0.75, 1, 1.5, 2};
    const char* const kSpeedNames[] = {"0.1x", "0.25x", "0.5x", "0.75x", "1x", "1.5x", "2x"};
    const int kSpeedCount = 7;
    void* g_speedAction = nullptr;
    void* g_speedBox = nullptr;
    void OnSpeed(void*, int at) { if (at >= 0 && at < kSpeedCount) ba::playspeed::Set(kSpeeds[at]); }

    void OnFx(void*) { ba::notefx::SetOn(!ba::notefx::On()); }

    // APE greys its slider for an asset without an anim, the speed box follows
    void SyncSpeed()
    {
        static int enabled = -1;
        static void* of = nullptr;
        void* slider = g_bar && g_speedBox ? rp::host->ui->FindChild(g_bar, "QSlider", 0) : nullptr;
        const int on = slider && qt.isEnabled(slider);
        if (slider && (on != enabled || of != g_speedBox)) { rp::host->ui->SetEnabled(g_speedBox, on); enabled = on; of = g_speedBox; }
        for (int i = 0; g_speedBox && i < kSpeedCount; ++i)
            if (std::fabs(kSpeeds[i] - ba::playspeed::Speed()) < 0.001 && rp::host->ui->ComboCurrent(g_speedBox) != i) rp::host->ui->ComboSetCurrent(g_speedBox, i);
    }

    void Sync(Button& b, bool sound, bool on)
    {
        if (!b.action || b.shown == int(on)) return;
        b.shown = on;
        SetIcon(b.action, sound, on);
        rp::host->ui->SetActionText(b.action, sound ? (on ? "Mute Sounds" : "Unmute Sounds") : (on ? "Hide FX" : "Show FX"));   // also the tool tip
    }

    // three buttons (previous frame, play / pause, next frame) and the time slider end APE's bar: back = steps before the slider
    void* PlayControl(void* bar, void* slider, int back)
    {
        List l;
        qt.actions(bar, &l);
        void* at = nullptr;
        if (l.d)
        {
            for (int i = l.d->begin; i < l.d->end && !at; ++i)
                if (qt.widgetForAction(bar, l.d->array[i]) == slider) at = l.d->array[std::max(l.d->begin, i - back)];
            if (l.d->ref != -1 && InterlockedDecrement(reinterpret_cast<volatile LONG*>(&l.d->ref)) == 0) qt.disposeList(l.d);
        }
        return at;
    }

    void Add()
    {
        const ModToolsUiApi* ui = rp::host->ui;
        if (!ui || !rp::HasUi(&ui->SetActionText) || !Bind()) { g_failed = true; rp::Log("previewbar: Qt exports missing, no sound and fx buttons"); return; }
        void* dock = ui->FindEditorWidget("PreviewToolBar");
        void* mw = dock ? ui->FindChild(dock, "QMainWindow", 0) : nullptr;
        void* bar = nullptr; void* slider = nullptr;
        for (int i = 0; mw && i < 8 && !slider; ++i)
        {
            bar = ui->FindChild(mw, "QToolBar", i);
            if (!bar) return;
            slider = ui->FindChild(bar, "QSlider", 0);
        }
        void* before = slider ? PlayControl(bar, slider, 3) : nullptr;
        if (!before) return;
        g_bar = bar;
        for (Button* b : {&g_sound, &g_fx})
        {
            b->action = rp::host->AddMenuItem(rp::self, bar, b == &g_sound ? "Mute Sounds" : "Hide FX", b == &g_sound ? &OnSound : &OnFx, nullptr);
            if (!b->action) { g_failed = true; return; }
            qt.removeAction(bar, b->action);   // AddMenuItem appended it
            qt.insertAction(bar, before, b->action);
        }
        g_speedBox = ui->ComboBox(bar);
        for (const char* n : kSpeedNames) ui->ComboAdd(g_speedBox, n);
        SyncSpeed();
        ui->SetToolTip(g_speedBox, "Playback speed of the animation, with its effects. Sounds keep their pitch.");
        rp::host->OnChanged(rp::self, g_speedBox, &OnSpeed, nullptr);
        g_speedAction = qt.insertWidget(bar, before, g_speedBox);
        rp::Log("previewbar: sound and fx buttons and the speed box added");
    }
}

void Tick()
{
    if (g_failed) return;
    if (!g_bar)
    {
        const ULONGLONG now = GetTickCount64();
        if (now < g_nextTry) return;
        g_nextTry = now + 500;
        Add();
    }
    if (g_switches != themeicons::Switches()) { g_switches = themeicons::Switches(); g_sound.shown = g_fx.shown = -1; }
    Sync(g_sound, true, ba::notesounds::On());
    Sync(g_fx, false, ba::notefx::On());
    SyncSpeed();
}

bool ClickPlay()
{
    void* slider = g_bar ? rp::host->ui->FindChild(g_bar, "QSlider", 0) : nullptr;
    void* at = slider ? PlayControl(g_bar, slider, 2) : nullptr;
    void* play = at ? qt.widgetForAction(g_bar, at) : nullptr;
    if (play) qt.click(play);   // APE listens to the button's clicked(), not to the action
    return play != nullptr;
}

void Shutdown()
{
    for (Button* b : {&g_sound, &g_fx})
    {
        if (b->action) { qt.removeAction(g_bar, b->action); qt.deleteLater(b->action); }
        *b = Button{};
    }
    if (g_speedAction) { qt.removeAction(g_bar, g_speedAction); qt.deleteLater(g_speedAction); }   // the action owns the box
    g_speedAction = g_speedBox = nullptr;
    g_bar = nullptr;
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("previewbar", 0) != 0) return false;
    Button* b = c == "previewbar click sound" ? &g_sound : c == "previewbar click fx" ? &g_fx : nullptr;
    if (b && b->action) qt.trigger(b->action, 0);   // test harness: QAction::Trigger, as a click
    if (c == "previewbar click play") ClickPlay();
    reply = std::string("buttons ") + (g_failed ? "FAILED" : g_bar ? "added" : "waiting for the pane") + ", sound " + (ba::notesounds::On() ? "on" : "off")
          + ", fx " + (ba::notefx::On() ? "on" : "off");
    return true;
}
}
