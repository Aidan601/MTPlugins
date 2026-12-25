// CanvasExample: an interactive graph in a pane, drawn by the plugin into its own pixels (CreateCanvas).
// Handles like Radiant's FX Graph (square knots, right or middle drag pans, Shift keeps a drag on one axis) in the colors of the current theme.
// The wheel zooms at the pointer, F frames the knots, Escape cancels a drag.
#define MODTOOLS_PLUGIN_IMPL
#include "modtools_plugin.hpp"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

namespace
{
    struct Dot { double x, y; };
    Dot g_dots[2] = { { 0.2, 0.3 }, { 0.8, 0.7 } };
    double g_left = 0, g_bottom = 0, g_spanX = 1, g_spanY = 1;      // the visible part of the graph

    enum class Drag { None, Dot, Pan };
    Drag   g_drag = Drag::None;
    int    g_dragDot = -1, g_hover = -1, g_selected = -1;
    Dot    g_before = {};                                          // what CANCEL puts back
    double g_panLeft = 0, g_panBottom = 0;
    float  g_downX = 0, g_downY = 0;

    ModToolsPane   g_pane = nullptr;
    ModToolsWidget g_canvas = nullptr, g_info = nullptr;
    int g_commits = 0, g_cancels = 0, g_paints = 0;

    // A 32-bit top-down DIB: GDI draws into it and its bytes are what CanvasSetPixels wants
    HDC g_dc = nullptr; HBITMAP g_bmp = nullptr; HGDIOBJ g_oldBmp = nullptr; void* g_bits = nullptr; int g_w = 0, g_h = 0;

    void FreeRaster()
    {
        if (g_bmp) { SelectObject(g_dc, g_oldBmp); DeleteObject(g_bmp); g_bmp = nullptr; }
        if (g_dc) { DeleteDC(g_dc); g_dc = nullptr; }
        g_bits = nullptr; g_w = g_h = 0;
    }
    bool Raster(int w, int h)
    {
        if (g_bmp && w == g_w && h == g_h) return true;
        FreeRaster();
        BITMAPINFO bi = {};
        bi.bmiHeader = { sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB, 0, 0, 0, 0, 0 };
        g_dc = CreateCompatibleDC(nullptr);
        g_bmp = g_dc ? CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, &g_bits, nullptr, 0) : nullptr;
        if (!g_bmp) { FreeRaster(); return false; }
        g_oldBmp = SelectObject(g_dc, g_bmp);
        g_w = w; g_h = h;
        return true;
    }

    // 0xRRGGBB to GDI's 0xBBGGRR
    COLORREF Gdi(uint32_t c) { return RGB(c >> 16 & 255, c >> 8 & 255, c & 255); }
    uint32_t Mix(uint32_t a, uint32_t b, int percentB)
    {
        uint32_t r = 0;
        for (int s = 0; s < 24; s += 8) r |= (((a >> s & 255) * (100 - percentB) + (b >> s & 255) * percentB) / 100) << s;
        return r;
    }
    void Box(int x, int y, int r, uint32_t color)
    {
        RECT box = { x - r, y - r, x + r + 1, y + r + 1 };
        HBRUSH fill = CreateSolidBrush(Gdi(color));
        FillRect(g_dc, &box, fill); DeleteObject(fill);
    }

    double ToX(double x, double w) { return (x - g_left) / g_spanX * w; }
    double ToY(double y, double h) { return h - (y - g_bottom) / g_spanY * h; }
    double FromX(double px, double w) { return g_left + px / w * g_spanX; }
    double FromY(double py, double h) { return g_bottom + (h - py) / h * g_spanY; }

    void Line(double x0, double y0, double x1, double y1, uint32_t color, int width, int style = PS_SOLID)
    {
        HPEN pen = CreatePen(style, width, Gdi(color));
        HGDIOBJ old = SelectObject(g_dc, pen);
        MoveToEx(g_dc, int(x0), int(y0), nullptr); LineTo(g_dc, int(x1), int(y1));
        SelectObject(g_dc, old); DeleteObject(pen);
    }
    double GridStep(double span)
    {
        const double raw = span / 8, base = pow(10.0, floor(log10(raw))), f = raw / base;
        return base * (f < 2 ? 2 : f < 5 ? 5 : 10);
    }

    void Paint(const ModToolsCanvasEvent& e)
    {
        const int w = int(e.width * e.devicePixelRatio), h = int(e.height * e.devicePixelRatio);
        if (w < 1 || h < 1 || !Raster(w, h)) return;
        ++g_paints;
        ModToolsThemeColors c = {}; c.size = sizeof c;
        rp::host->ThemeColors(rp::self, &c);         // asked on every PAINT, so a theme change needs nothing else
        const uint32_t grid = Mix(c.base, c.text, 22);      // some themes keep their border color close to the background
        RECT all = { 0, 0, w, h };
        HBRUSH back = CreateSolidBrush(Gdi(c.base));
        FillRect(g_dc, &all, back); DeleteObject(back);
        SetBkMode(g_dc, TRANSPARENT); SetTextColor(g_dc, Gdi(c.textDim));
        HGDIOBJ oldFont = SelectObject(g_dc, GetStockObject(DEFAULT_GUI_FONT));
        const double sx = GridStep(g_spanX), sy = GridStep(g_spanY);
        char text[32];
        // two dashed lines per labelled one, as in the FX Graph
        for (double n = ceil(g_left / sx * 2); n <= (g_left + g_spanX) / sx * 2; ++n)
        {
            const bool main = fmod(n, 2.0) == 0;
            const double x = n * sx / 2, px = ToX(x, w);
            Line(px, 0, px, h, grid, 1, main ? PS_SOLID : PS_DASH);
            if (main) TextOutA(g_dc, int(px) + 3, h - 16, text, snprintf(text, sizeof text, "%.4g", x));
        }
        for (double n = ceil(g_bottom / sy * 2); n <= (g_bottom + g_spanY) / sy * 2; ++n)
        {
            const bool main = fmod(n, 2.0) == 0;
            const double y = n * sy / 2, py = ToY(y, h);
            Line(0, py, w, py, grid, 1, main ? PS_SOLID : PS_DASH);
            if (main && py < h - 16) TextOutA(g_dc, 3, int(py) - 14, text, snprintf(text, sizeof text, "%.4g", y));
        }
        Line(ToX(g_dots[0].x, w), ToY(g_dots[0].y, h), ToX(g_dots[1].x, w), ToY(g_dots[1].y, h), c.accent, 2);
        for (int i = 0; i < 2; ++i)
        {
            const int r = int((i == g_hover ? 6 : 4) * e.devicePixelRatio);
            const int x = int(ToX(g_dots[i].x, w)), y = int(ToY(g_dots[i].y, h));
            Box(x, y, r, c.text);
            if (i == g_selected) Box(x, y, r - 2, c.accent);
        }
        SelectObject(g_dc, oldFont);
        GdiFlush();                                  // GDI batches its work: finish it before reading the bits
        rp::host->CanvasSetPixels(rp::self, g_canvas, g_bits, w, h, w * 4, MODTOOLS_CANVAS_BGRA8);
    }

    int Hit(const ModToolsCanvasEvent& e)
    {
        for (int i = 1; i >= 0; --i)
        {
            const double dx = ToX(g_dots[i].x, e.width) - e.x, dy = ToY(g_dots[i].y, e.height) - e.y;
            if (dx * dx + dy * dy <= 11 * 11) return i;
        }
        return -1;
    }
    void Redraw() { rp::host->CanvasUpdate(rp::self, g_canvas); }
    void Cursor(int shape) { rp::host->CanvasSetCursor(rp::self, g_canvas, shape); }
    void Info(const char* what)
    {
        char t[200];
        snprintf(t, sizeof t, "%s. Knots %.3f %.3f / %.3f %.3f, %d commits, %d cancels", what, g_dots[0].x, g_dots[0].y, g_dots[1].x, g_dots[1].y, g_commits, g_cancels);
        rp::host->ui->SetLabelText(g_info, t);
    }
    void Frame()
    {
        const double x0 = std::min(g_dots[0].x, g_dots[1].x), x1 = std::max(g_dots[0].x, g_dots[1].x);
        const double y0 = std::min(g_dots[0].y, g_dots[1].y), y1 = std::max(g_dots[0].y, g_dots[1].y);
        g_spanX = std::max(1e-3, (x1 - x0) * 1.5); g_spanY = std::max(1e-3, (y1 - y0) * 1.5);
        g_left = (x0 + x1 - g_spanX) / 2; g_bottom = (y0 + y1 - g_spanY) / 2;
        Redraw();
    }

    int OnCanvas(void*, ModToolsWidget, const ModToolsCanvasEvent* e)
    {
        switch (e->type)
        {
        case MODTOOLS_CANVAS_PAINT:
            Paint(*e);
            return 1;
        case MODTOOLS_CANVAS_PRESS:
        case MODTOOLS_CANVAS_DOUBLE_CLICK:
            if (g_drag != Drag::None) return 1;      // a second button during a drag
            g_downX = e->x; g_downY = e->y;
            if (e->button == MODTOOLS_BUTTON_LEFT)
            {
                g_selected = g_dragDot = Hit(*e);
                Redraw();
                if (g_dragDot < 0) return 0;
                g_drag = Drag::Dot; g_before = g_dots[g_dragDot];
                Info("Dragging");
                return 1;
            }
            if (e->button == MODTOOLS_BUTTON_MIDDLE || e->button == MODTOOLS_BUTTON_RIGHT)
            {
                g_drag = Drag::Pan; g_panLeft = g_left; g_panBottom = g_bottom;
                Cursor(MODTOOLS_CURSOR_CLOSED_HAND);
                return 1;
            }
            return 0;
        case MODTOOLS_CANVAS_MOVE:
            if (g_drag == Drag::Dot)
            {
                float dx = e->x - g_downX, dy = e->y - g_downY;
                if (e->modifiers & MODTOOLS_MOD_SHIFT) (fabsf(dx) > fabsf(dy) ? dy : dx) = 0;
                g_dots[g_dragDot].x = g_before.x + dx / e->width * g_spanX;
                g_dots[g_dragDot].y = g_before.y - dy / e->height * g_spanY;
                Redraw();
            }
            else if (g_drag == Drag::Pan)
            {
                g_left = g_panLeft - (e->x - g_downX) / e->width * g_spanX;
                g_bottom = g_panBottom + (e->y - g_downY) / e->height * g_spanY;
                Redraw();
            }
            else if (const int hit = Hit(*e); hit != g_hover)
            {
                g_hover = hit;
                Cursor(hit >= 0 ? MODTOOLS_CURSOR_HAND : MODTOOLS_CURSOR_CROSS);
                Redraw();
            }
            return 1;
        case MODTOOLS_CANVAS_RELEASE:
            if (e->buttons) return 1;                // the drag ends with the last button
            if (g_drag == Drag::Dot) { ++g_commits; Info("Moved"); }
            g_drag = Drag::None;
            Cursor(Hit(*e) >= 0 ? MODTOOLS_CURSOR_HAND : MODTOOLS_CURSOR_CROSS);
            Redraw();
            return 1;
        case MODTOOLS_CANVAS_CANCEL:
            if (g_drag == Drag::Dot) g_dots[g_dragDot] = g_before;
            if (g_drag == Drag::Pan) { g_left = g_panLeft; g_bottom = g_panBottom; }
            g_drag = Drag::None; ++g_cancels;
            Cursor(MODTOOLS_CURSOR_CROSS);
            Info("Cancelled"); Redraw();
            return 1;
        case MODTOOLS_CANVAS_LEAVE:
            if (g_hover >= 0) { g_hover = -1; Redraw(); }
            return 1;
        case MODTOOLS_CANVAS_WHEEL:
        {
            if (!e->wheelY || g_drag != Drag::None) return 1;
            const double f = pow(0.8, e->wheelY / 120.0), x = FromX(e->x, e->width), y = FromY(e->y, e->height);
            if (g_spanX * f < 1e-4 || g_spanX * f > 1e4) return 1;
            g_left = x - (x - g_left) * f; g_bottom = y - (y - g_bottom) * f;     // the value under the pointer stays there
            g_spanX *= f; g_spanY *= f;
            Redraw();
            return 1;
        }
        case MODTOOLS_CANVAS_KEY_DOWN:
            if (e->key == 'F' && !e->modifiers) { Frame(); return 1; }
            if (e->key == VK_DELETE) { Info("Delete pressed in the graph"); return 1; }    // 1: Radiant does not delete its selection
            return 0;
        }
        return 0;
    }

    int OnLoad(void)
    {
        if (!rp::HasCanvas() || !rp::Has(&rp::host->ThemeColors)) { rp::Log("this host has no canvas widgets (it needs 1.3.0)"); return 0; }
        const ModToolsUiApi* ui = rp::host->ui;
        ModToolsWidget root = ui->Widget(nullptr), box = ui->VBox(root);
        ui->LayoutMargins(box, 4, 4, 4, 4);
        g_canvas = rp::host->CreateCanvas(rp::self, root, OnCanvas, nullptr);
        if (!g_canvas) { rp::Log("the canvas could not be created"); return 0; }
        ui->SetMinimumSize(g_canvas, 160, 120);
        ui->BoxAddWidget(box, g_canvas, 1);
        g_info = ui->Label("Drag a knot, right or middle button pans, wheel zooms, F frames, Escape cancels", root);
        ui->BoxAddWidget(box, g_info, 0);
        Cursor(MODTOOLS_CURSOR_CROSS);
        g_pane = rp::host->CreatePane(rp::self, "Canvas Example", root, 480, 360);
        if (g_pane)
            if (ModToolsWidget menu = rp::host->AddMenu(rp::self, "Canvas Example"))
                rp::host->AddMenuAction(rp::self, menu, rp::host->PaneToggleAction(rp::self, g_pane));
        return 1;
    }
    void OnUnload(void) { FreeRaster(); }
    void OnSettings(void) { if (g_pane) rp::host->ShowPane(rp::self, g_pane, 1); }

    const char* OnCommand(const char* cmd)
    {
        static char reply[400];
        if (!strcmp(cmd, "show") || !strcmp(cmd, "hide")) { rp::host->ShowPane(rp::self, g_pane, cmd[0] == 's'); return cmd; }
        if (!strcmp(cmd, "crash")) { *static_cast<volatile int*>(nullptr) = 0; }
        if (strcmp(cmd, "status")) return nullptr;
        ModToolsCanvasMetrics m = {}; m.size = sizeof m;
        rp::host->CanvasGetMetrics(rp::self, g_canvas, &m);
        snprintf(reply, sizeof reply, "%dx%d ratio %g dpi %d visible %d focused %d dragging %d, dots %.4f %.4f / %.4f %.4f, view %.4f %.4f span %.4f %.4f, commits %d cancels %d paints %d",
                 m.width, m.height, m.devicePixelRatio, m.dpi, m.visible, m.focused, m.dragging, g_dots[0].x, g_dots[0].y, g_dots[1].x, g_dots[1].y,
                 g_left, g_bottom, g_spanX, g_spanY, g_commits, g_cancels, g_paints);
        return reply;
    }
}

extern "C" MODTOOLS_PLUGIN_EXPORT const ModToolsPluginApi* ModToolsPluginEntry(ModToolsPlugin* self, const ModToolsHostApi* host)
{
    rp::Bind(self, host);
    static ModToolsPluginApi api = {};
    api.size = sizeof api;
    api.apiVersion = MODTOOLS_PLUGIN_API_VERSION;
    api.name = "CanvasExample";
    api.displayName = "Canvas Example";
    api.version = "1.0.0";
    api.author = "you";
    api.description = "An interactive graph in a pane: CreateCanvas, dragging, panning and zooming.";
    api.apps = MODTOOLS_APP_RADIANT | MODTOOLS_APP_APE;
    api.OnLoad = OnLoad;
    api.OnUnload = OnUnload;
    api.OnSettings = OnSettings;
    api.OnCommand = OnCommand;
    return &api;
}
