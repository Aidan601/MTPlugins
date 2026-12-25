#include <windows.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>
#include "canvas.h"
#include "log.h"
#include "mainthread.h"
#include "plugins.h"
#include "qt.h"

// A canvas is a plain QWidget whose vtable is a copy of Qt's with two slots replaced: event() and the destructor.
// MAP: Resolve (exports), Canvas + Find, Deliver (plugin callback), Cancel, Event (Qt event -> SDK event), Paint, API functions

namespace
{
    struct QPoint { int x, y; };
    struct QPointF { double x, y; };
    struct QRect { int x1, y1, x2, y2; };

    void  (*p_update)(void*);
    int   (*p_width)(const void*);
    int   (*p_height)(const void*);
    bool  (*p_hasFocus)(const void*);
    void  (*p_setFocusPolicy)(void*, int);
    void  (*p_setMouseTracking)(void*, bool);
    void  (*p_setSizePolicy)(void*, int, int);
    void  (*p_setCursor)(void*, const void*);
    void* (*p_parent)(const void*);
    void* (*p_cursorCtor)(void*, int);
    void  (*p_cursorDtor)(void*);
    int   (*p_dpr)(const void*);                         // QPaintDevice
    int   (*p_dpiX)(const void*);                        // QPaintDevice
    const QPointF* (*p_mousePos)(const void*);
    int   (*p_mouseButton)(const void*);
    void* (*p_mouseButtons)(const void*, int* out);      // QFlags: hidden return pointer
    void* (*p_inputMods)(const void*, int* out);
    const QPointF* (*p_wheelPos)(const void*);
    void* (*p_wheelAngle)(const void*, QPoint* out);
    void* (*p_wheelButtons)(const void*, int* out);
    void* (*p_keyMods)(const void*, int* out);
    unsigned (*p_keyNativeVk)(const void*);
    bool  (*p_keyRepeat)(const void*);
    void  (*p_setAccepted)(void*, bool);
    void* (*p_painterCtor)(void*, void*);
    void  (*p_painterDtor)(void*);
    void  (*p_drawImage)(void*, const QRect*, const void*);
    void* (*p_imageCtor)(void*, const unsigned char*, int, int, int, int, void (*)(void*), void*);
    void  (*p_imageDtor)(void*);

    template <typename T> void Get(T& out, const wchar_t* dll, const char* name, bool& ok)
    {
        HMODULE m = GetModuleHandleW(dll);
        out = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
        if (!out) { LOG("canvas: missing %S!%s", dll, name); ok = false; }
    }

    bool Resolve()
    {
        static int state = -1;
        if (state >= 0) return state == 1;
        bool ok = qt::Bind();
        const wchar_t *w = L"Qt5Widgets64r.dll", *g = L"Qt5Gui64r.dll", *c = L"Qt5Core64r.dll";
        Get(p_update, w, "?update@QWidget@@QEAAXXZ", ok);
        Get(p_width, w, "?width@QWidget@@QEBAHXZ", ok);
        Get(p_height, w, "?height@QWidget@@QEBAHXZ", ok);
        Get(p_hasFocus, w, "?hasFocus@QWidget@@QEBA_NXZ", ok);
        Get(p_setFocusPolicy, w, "?setFocusPolicy@QWidget@@QEAAXW4FocusPolicy@Qt@@@Z", ok);
        Get(p_setMouseTracking, w, "?setMouseTracking@QWidget@@QEAAX_N@Z", ok);
        Get(p_setSizePolicy, w, "?setSizePolicy@QWidget@@QEAAXW4Policy@QSizePolicy@@0@Z", ok);
        Get(p_setCursor, w, "?setCursor@QWidget@@QEAAXAEBVQCursor@@@Z", ok);
        Get(p_parent, c, "?parent@QObject@@QEBAPEAV1@XZ", ok);
        Get(p_cursorCtor, g, "??0QCursor@@QEAA@W4CursorShape@Qt@@@Z", ok);
        Get(p_cursorDtor, g, "??1QCursor@@QEAA@XZ", ok);
        Get(p_dpr, g, "?devicePixelRatio@QPaintDevice@@QEBAHXZ", ok);
        Get(p_dpiX, g, "?logicalDpiX@QPaintDevice@@QEBAHXZ", ok);
        Get(p_mousePos, g, "?localPos@QMouseEvent@@QEBAAEBVQPointF@@XZ", ok);
        Get(p_mouseButton, g, "?button@QMouseEvent@@QEBA?AW4MouseButton@Qt@@XZ", ok);
        Get(p_mouseButtons, g, "?buttons@QMouseEvent@@QEBA?AV?$QFlags@W4MouseButton@Qt@@@@XZ", ok);
        Get(p_inputMods, g, "?modifiers@QInputEvent@@QEBA?AV?$QFlags@W4KeyboardModifier@Qt@@@@XZ", ok);
        Get(p_wheelPos, g, "?posF@QWheelEvent@@QEBAAEBVQPointF@@XZ", ok);
        Get(p_wheelAngle, g, "?angleDelta@QWheelEvent@@QEBA?AVQPoint@@XZ", ok);
        Get(p_wheelButtons, g, "?buttons@QWheelEvent@@QEBA?AV?$QFlags@W4MouseButton@Qt@@@@XZ", ok);
        Get(p_keyMods, g, "?modifiers@QKeyEvent@@QEBA?AV?$QFlags@W4KeyboardModifier@Qt@@@@XZ", ok);
        Get(p_keyNativeVk, g, "?nativeVirtualKey@QKeyEvent@@QEBAIXZ", ok);
        Get(p_keyRepeat, g, "?isAutoRepeat@QKeyEvent@@QEBA_NXZ", ok);
        Get(p_setAccepted, c, "?setAccepted@QEvent@@QEAAX_N@Z", ok);
        Get(p_painterCtor, g, "??0QPainter@@QEAA@PEAVQPaintDevice@@@Z", ok);
        Get(p_painterDtor, g, "??1QPainter@@QEAA@XZ", ok);
        Get(p_drawImage, g, "?drawImage@QPainter@@QEAAXAEBVQRect@@AEBVQImage@@@Z", ok);
        Get(p_imageCtor, g, "??0QImage@@QEAA@PEBEHHHW4Format@0@P6AXPEAX@Z2@Z", ok);
        Get(p_imageDtor, g, "??1QImage@@UEAA@XZ", ok);
        state = ok ? 1 : 0;
        return ok;
    }

    constexpr int kMaxSide = 8192;
    constexpr long long kMaxPixels = 7680LL * 4320;

    struct Canvas
    {
        void* widget = nullptr;
        ModToolsPlugin* p = nullptr;              // null once the plugin is gone
        ModToolsCanvasEventFn fn = nullptr;
        void* user = nullptr;
        std::vector<uint32_t> pixels;             // 0xXXRRGGBB, top row first
        int pw = 0, ph = 0;
        float x = 0, y = 0;                       // last pointer position
        bool wantPaint = true, inPaint = false, shown = false;
        bool gesture = false;                     // between a consumed press and its release or cancel
        bool muted = false;                       // swallow the rest of a cancelled or refused press
        unsigned overrideKey = 0;                 // key already delivered as ShortcutOverride
        bool overrideUsed = false;
        unsigned events = 0, paints = 0;
    };
    // never destroyed: Qt deletes widgets after this DLL's statics at process exit
    std::vector<Canvas*>& g_all = *new std::vector<Canvas*>;

    using EventFn = bool (*)(void*, void*);
    using DtorFn = void* (*)(void*, unsigned);
    constexpr int kVtSlots = 64;
    void* g_vt[kVtSlots + 1] = {};                // [0] is the RTTI pointer in front of the table
    EventFn g_baseEvent = nullptr;
    DtorFn  g_baseDtor = nullptr;

    Canvas* Find(void* widget)
    {
        for (Canvas* c : g_all) if (c->widget == widget) return c;
        return nullptr;
    }
    Canvas* Owned(ModToolsPlugin* p, void* widget)
    {
        if (!p || !widget || !mt::IsMainThread()) return nullptr;
        Canvas* c = Find(widget);
        return c && c->p == p ? c : nullptr;
    }
    void* Device(void* widget) { return static_cast<char*>(widget) + 16; }   // QWidget's QPaintDevice base

    struct Call { Canvas* c; ModToolsCanvasEvent e; int result; };
    void RunEvent(void* a) { auto* k = static_cast<Call*>(a); k->result = k->c->fn(k->c->user, k->c->widget, &k->e); }

    ModToolsCanvasEvent Make(Canvas* c, uint32_t type)
    {
        ModToolsCanvasEvent e = {};
        e.size = sizeof e; e.type = type;
        e.x = c->x; e.y = c->y;
        e.width = p_width(c->widget); e.height = p_height(c->widget);
        e.devicePixelRatio = float(p_dpr(Device(c->widget)));
        return e;
    }
    bool Deliver(Canvas* c, const ModToolsCanvasEvent& e)
    {
        if (!c->fn || !c->p || c->p->state != ModToolsPlugin::Loaded) return false;
        ++c->events;
        Call k{ c, e, 0 };
        plugins::Call(c->p, "canvas event", RunEvent, &k);
        return k.result != 0;
    }
    bool Send(Canvas* c, uint32_t type) { return Deliver(c, Make(c, type)); }

    void Cancel(Canvas* c)
    {
        if (!c->gesture) return;
        c->gesture = false;
        c->muted = true;
        Send(c, MODTOOLS_CANVAS_CANCEL);
    }

    uint32_t Mods(int qtMods)
    {
        return ((qtMods & 0x04000000) ? MODTOOLS_MOD_CTRL : 0) | ((qtMods & 0x02000000) ? MODTOOLS_MOD_SHIFT : 0) | ((qtMods & 0x08000000) ? MODTOOLS_MOD_ALT : 0);
    }

    void Pointer(Canvas* c, void* ev, int type)
    {
        const QPointF* at = p_mousePos(ev);
        c->x = float(at->x); c->y = float(at->y);
        int buttons = 0, mods = 0;
        p_mouseButtons(ev, &buttons); p_inputMods(ev, &mods);
        const int button = type == 5 ? 0 : p_mouseButton(ev);
        const bool press = type == 2 || type == 4;
        // a release this widget never saw (it went to another window)
        if (c->gesture && (buttons == 0 && type == 5 || press && buttons == button)) Cancel(c);
        if (c->muted)
        {
            if (press ? buttons == button : buttons == 0) c->muted = false;
            if (c->muted || type == 3) { p_setAccepted(ev, true); return; }
        }
        ModToolsCanvasEvent e = Make(c, type == 2 ? MODTOOLS_CANVAS_PRESS : type == 4 ? MODTOOLS_CANVAS_DOUBLE_CLICK : type == 3 ? MODTOOLS_CANVAS_RELEASE : MODTOOLS_CANVAS_MOVE);
        e.button = uint32_t(button); e.buttons = uint32_t(buttons); e.modifiers = Mods(mods);
        const bool first = press && !c->gesture;
        if (first) c->gesture = true;                        // a cancel inside the callback must find it
        if (type == 3 && buttons == 0) c->gesture = false;
        const bool used = Deliver(c, e);
        if (first && !used && c->gesture) { c->gesture = false; c->muted = true; }
        p_setAccepted(ev, used || !press);
    }

    bool Wheel(Canvas* c, void* ev)
    {
        const QPointF* at = p_wheelPos(ev);
        c->x = float(at->x); c->y = float(at->y);
        QPoint angle{}; int buttons = 0, mods = 0;
        p_wheelAngle(ev, &angle); p_wheelButtons(ev, &buttons); p_inputMods(ev, &mods);
        ModToolsCanvasEvent e = Make(c, MODTOOLS_CANVAS_WHEEL);
        e.wheelX = angle.x; e.wheelY = angle.y; e.buttons = uint32_t(buttons); e.modifiers = Mods(mods);
        const bool used = Deliver(c, e);
        p_setAccepted(ev, used);
        return used;
    }

    bool KeyDown(Canvas* c, void* ev, unsigned vk)
    {
        if (c->gesture && vk == VK_ESCAPE) { Cancel(c); return true; }
        int mods = 0; p_keyMods(ev, &mods);
        ModToolsCanvasEvent e = Make(c, MODTOOLS_CANVAS_KEY_DOWN);
        e.key = int(vk); e.modifiers = Mods(mods); e.repeat = p_keyRepeat(ev) ? 1 : 0;
        return Deliver(c, e);
    }

    void Paint(Canvas* c)
    {
        ++c->paints;
        if (c->wantPaint)
        {
            c->wantPaint = false;
            c->inPaint = true;
            Send(c, MODTOOLS_CANVAS_PAINT);
            c->inPaint = false;
        }
        if (c->pixels.empty()) return;
        const int dpr = std::max(1, p_dpr(Device(c->widget)));
        alignas(16) char image[64], painter[16];
        p_imageCtor(image, reinterpret_cast<const unsigned char*>(c->pixels.data()), c->pw, c->ph, c->pw * 4, 4 /* Format_RGB32 */, nullptr, nullptr);
        p_painterCtor(painter, Device(c->widget));
        const QRect to{ 0, 0, c->pw / dpr - 1, c->ph / dpr - 1 };
        p_drawImage(painter, &to, image);
        p_painterDtor(painter);
        p_imageDtor(image);
    }

    // QEvent: the type is a ushort at +16
    bool __fastcall Event(void* self, void* ev)
    {
        const int type = *reinterpret_cast<unsigned short*>(static_cast<char*>(ev) + 16);
        Canvas* c = Find(self);
        if (!c || !c->fn) return g_baseEvent(self, ev);
        switch (type)
        {
        case 2: case 3: case 4: case 5:          // press, release, double click, move
            Pointer(c, ev, type);
            return true;
        case 31:
            Wheel(c, ev);
            return true;
        case 51:                                 // ShortcutOverride: accepting it keeps the editor's shortcut from firing
        {
            const unsigned vk = p_keyNativeVk(ev);
            // Qt sends an accepted override twice before the KeyPress
            if (!c->overrideUsed || c->overrideKey != vk) { c->overrideKey = vk; c->overrideUsed = KeyDown(c, ev, vk); }
            p_setAccepted(ev, c->overrideUsed);
            return c->overrideUsed;
        }
        case 6:                                  // KeyPress, already delivered when the override came first
        {
            const unsigned vk = p_keyNativeVk(ev);
            const bool used = c->overrideKey && c->overrideKey == vk ? c->overrideUsed : KeyDown(c, ev, vk);
            c->overrideKey = 0; c->overrideUsed = false;
            if (!used) return g_baseEvent(self, ev);
            p_setAccepted(ev, true);
            return true;
        }
        case 7:
        {
            c->overrideKey = 0; c->overrideUsed = false;
            int mods = 0; p_keyMods(ev, &mods);
            ModToolsCanvasEvent e = Make(c, MODTOOLS_CANVAS_KEY_UP);
            e.key = int(p_keyNativeVk(ev)); e.modifiers = Mods(mods); e.repeat = p_keyRepeat(ev) ? 1 : 0;
            if (!Deliver(c, e)) return g_baseEvent(self, ev);
            p_setAccepted(ev, true);
            return true;
        }
        case 82:                                 // ContextMenu: the right button belongs to the canvas
            p_setAccepted(ev, true);
            return true;
        case 12:
            Paint(c);
            return true;
        }
        const bool r = g_baseEvent(self, ev);
        switch (type)
        {
        case 8:  Send(c, MODTOOLS_CANVAS_FOCUS_IN); break;
        case 9:  Cancel(c); c->overrideKey = 0; c->overrideUsed = false; Send(c, MODTOOLS_CANVAS_FOCUS_OUT); break;
        case 11: if (!c->gesture) Send(c, MODTOOLS_CANVAS_LEAVE); break;
        case 14: c->wantPaint = true; Send(c, MODTOOLS_CANVAS_RESIZE); break;
        case 17: if (!c->shown) { c->shown = true; c->wantPaint = true; Send(c, MODTOOLS_CANVAS_SHOW); } break;
        case 18: Cancel(c); if (c->shown) { c->shown = false; Send(c, MODTOOLS_CANVAS_HIDE); } break;
        case 25: case 98: Cancel(c); break;      // WindowDeactivate, EnabledChange
        case 39: case 100: c->wantPaint = true; p_update(self); break;      // PaletteChange, StyleChange: a new theme
        }
        return r;
    }

    void* __fastcall Dtor(void* self, unsigned flags)
    {
        for (size_t i = 0; i < g_all.size(); ++i)
            if (g_all[i]->widget == self) { delete g_all[i]; g_all.erase(g_all.begin() + i); break; }
        return g_baseDtor(self, flags);
    }

    void Drop(Canvas* c)
    {
        c->fn = nullptr; c->user = nullptr; c->p = nullptr;
        c->gesture = false;
        std::vector<uint32_t>().swap(c->pixels);
        c->pw = c->ph = 0;
    }
}

namespace canvas
{
    void* Create(ModToolsPlugin* p, void* parent, ModToolsCanvasEventFn fn, void* user)
    {
        if (!p || !fn || !mt::IsMainThread() || !Resolve()) return nullptr;
        void* w = qt::Widget(parent);
        if (!w) return nullptr;
        void*** vptr = reinterpret_cast<void***>(w);
        if (!g_baseEvent)
        {
            // QObject vtable: 0 metaObject, 1 qt_metacast, 2 qt_metacall, 3 destructor, 4 event
            memcpy(g_vt, *vptr - 1, sizeof g_vt);
            g_baseDtor = reinterpret_cast<DtorFn>(g_vt[1 + 3]);
            g_baseEvent = reinterpret_cast<EventFn>(g_vt[1 + 4]);
            g_vt[1 + 3] = reinterpret_cast<void*>(&Dtor);
            g_vt[1 + 4] = reinterpret_cast<void*>(&Event);
        }
        auto* c = new Canvas;
        c->widget = w; c->p = p; c->fn = fn; c->user = user;
        g_all.push_back(c);
        *vptr = g_vt + 1;
        p_setFocusPolicy(w, 11 /* StrongFocus */);
        p_setMouseTracking(w, true);
        p_setSizePolicy(w, 7, 7 /* Expanding */);
        qt::SetMinimumSize(w, 32, 32);
        return w;
    }

    bool Metrics(ModToolsPlugin* p, void* widget, ModToolsCanvasMetrics* out)
    {
        Canvas* c = Owned(p, widget);
        if (!c || !out || out->size < sizeof(uint32_t)) return false;
        ModToolsCanvasMetrics m = {};
        m.size = out->size;
        m.width = p_width(widget); m.height = p_height(widget);
        m.devicePixelRatio = float(p_dpr(Device(widget)));
        m.dpi = p_dpiX(Device(widget));
        m.visible = c->shown ? 1 : 0;
        m.focused = p_hasFocus(widget) ? 1 : 0;
        m.dragging = c->gesture ? 1 : 0;
        memcpy(out, &m, std::min<size_t>(out->size, sizeof m));
        return true;
    }

    bool SetPixels(ModToolsPlugin* p, void* widget, const void* pixels, int width, int height, int strideBytes, int format)
    {
        Canvas* c = Owned(p, widget);
        if (!c || !pixels || width < 1 || height < 1 || width > kMaxSide || height > kMaxSide || (long long)width * height > kMaxPixels) return false;
        if (strideBytes < width * 4 || (format != MODTOOLS_CANVAS_BGRA8 && format != MODTOOLS_CANVAS_RGBA8)) return false;
        const size_t count = size_t(width) * height;
        // a much smaller raster gives the memory back
        if (c->pixels.capacity() > count * 4) std::vector<uint32_t>().swap(c->pixels);
        try { c->pixels.resize(count); } catch (...) { std::vector<uint32_t>().swap(c->pixels); c->pw = c->ph = 0; return false; }
        c->pw = width; c->ph = height;
        auto* from = static_cast<const unsigned char*>(pixels);
        for (int y = 0; y < height; ++y, from += strideBytes)
        {
            uint32_t* to = &c->pixels[size_t(y) * width];
            memcpy(to, from, size_t(width) * 4);
            if (format == MODTOOLS_CANVAS_RGBA8)
                for (int x = 0; x < width; ++x) to[x] = (to[x] & 0x0000FF00) | ((to[x] & 0xFF) << 16) | ((to[x] >> 16) & 0xFF);
        }
        if (!c->inPaint) p_update(widget);
        return true;
    }

    bool Update(ModToolsPlugin* p, void* widget)
    {
        Canvas* c = Owned(p, widget);
        if (!c) return false;
        c->wantPaint = true;
        p_update(widget);
        return true;
    }

    bool CancelDrag(ModToolsPlugin* p, void* widget)
    {
        Canvas* c = Owned(p, widget);
        if (!c || !c->gesture) return false;
        Cancel(c);
        return true;
    }

    bool SetCursor(ModToolsPlugin* p, void* widget, int shape)
    {
        if (!Owned(p, widget) || shape < 0 || shape > 18) return false;      // Qt::CursorShape up to ClosedHandCursor
        alignas(8) char cursor[16] = {};
        p_cursorCtor(cursor, shape);
        p_setCursor(widget, cursor);
        p_cursorDtor(cursor);
        return true;
    }

    void BeforeUnload(ModToolsPlugin* p)
    {
        const std::vector<Canvas*> all = g_all;
        for (Canvas* c : all) if (c->p == p) Cancel(c);
    }

    void Forget(ModToolsPlugin* p)
    {
        std::vector<void*> orphans;
        for (Canvas* c : g_all)
        {
            if (c->p != p) continue;
            Drop(c);
            if (p_parent(c->widget)) p_update(c->widget); else orphans.push_back(c->widget);
        }
        for (void* w : orphans) qt::DeleteLater(w);
    }

    std::string Describe()
    {
        std::string out = std::to_string(g_all.size()) + " canvases";
        for (Canvas* c : g_all)
            out += "\n" + (c->p ? c->p->name : std::string("(unloaded)")) + " " + std::to_string(p_width(c->widget)) + "x" + std::to_string(p_height(c->widget))
                 + (c->shown ? " shown" : " hidden") + " raster " + std::to_string(c->pw) + "x" + std::to_string(c->ph)
                 + " events " + std::to_string(c->events) + " paints " + std::to_string(c->paints) + (c->gesture ? " dragging" : "");
        return out;
    }
}
