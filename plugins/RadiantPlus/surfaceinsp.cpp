// Surface Inspector field widths: Radiant caps the Step and Repeats in boxes at 50 px, too narrow for their values.
#include "modtools_plugin.hpp"
#include "surfaceinsp.h"
#include "themes.h"
#include <windows.h>
#include <cstdint>
#include <cstdio>

namespace br::surfaceinsp
{
namespace
{
    const int kFields       = 10;          // five rows, value box then step box
    const int kRadiantMax   = 50;
    const int kNoMax        = 16777215;    // QWIDGETSIZE_MAX
    const int kMinWidth     = 80;
    const uint64_t kRetryMs = 1000;

    struct Qt
    {
        void  (*setMinimumWidth)(void*, int);
        void  (*setMaximumWidth)(void*, int);
        void* (*sizePolicy)(const void*, uint32_t*);    // QSizePolicy by hidden pointer
        void  (*setSizePolicy)(void*, uint32_t);
        int   (*width)(const void*);
    } qt = {};

    bool g_enabled = true;      // [surface] wide_fields
    bool g_bound = false;
    bool g_applied = false;
    uint64_t g_nextTry = 0;

    template <class T> bool Get(T& fn, HMODULE m, const char* name)
    {
        fn = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr;
        return fn != nullptr;
    }

    // The ten boxes in creation order, checked against two object names. A closed pane is not under the main window.
    bool FindFields(void* (&fields)[kFields])
    {
        void* pane = br::theme::FindWidgetOfClass("QtSurfaceInspector");
        if (!pane) return false;
        for (int i = 0; i < kFields; ++i)
            if (!(fields[i] = rp::host->ui->FindChild(pane, "QDoubleSpinBox", i))) return false;
        return br::theme::ObjectName(fields[1]) == "horizontalShiftStep" && br::theme::ObjectName(fields[kFields - 1]) == "rotateStep";
    }

    bool SetWidths(bool wide)
    {
        void* fields[kFields];
        if (!FindFields(fields)) return false;
        for (int i = 0; i < kFields; ++i)
        {
            const bool step = i & 1;
            uint32_t policy = 0;
            qt.sizePolicy(fields[i], &policy);
            policy = (policy & ~0xFFu) | (wide ? (step ? 1u : 2u) : 0u);   // low byte = horizontal stretch
            qt.setSizePolicy(fields[i], policy);
            qt.setMinimumWidth(fields[i], wide ? kMinWidth : 0);
            if (step) qt.setMaximumWidth(fields[i], wide ? kNoMax : kRadiantMax);
        }
        return true;
    }
}

void Setup()
{
    g_enabled = rp::host->ConfigGetInt(rp::self, "surface", "wide_fields", 1) != 0;
    const HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll");
    g_bound = rp::host->ui && rp::HasUi(&rp::host->ui->FindChild)
           && Get(qt.setMinimumWidth, w, "?setMinimumWidth@QWidget@@QEAAXH@Z")
           && Get(qt.setMaximumWidth, w, "?setMaximumWidth@QWidget@@QEAAXH@Z")
           && Get(qt.sizePolicy, w, "?sizePolicy@QWidget@@QEBA?AVQSizePolicy@@XZ")
           && Get(qt.setSizePolicy, w, "?setSizePolicy@QWidget@@QEAAXVQSizePolicy@@@Z")
           && Get(qt.width, w, "?width@QWidget@@QEBAHXZ");
    if (!g_bound) rp::Log("surfaceinsp: Radiant's own field widths stay (Qt functions missing)");
}

void Tick()
{
    if (!g_enabled || !g_bound || g_applied) return;
    const uint64_t now = GetTickCount64();
    if (now < g_nextTry) return;
    g_nextTry = now + kRetryMs;
    g_applied = SetWidths(true);
    if (g_applied) rp::Log("surfaceinsp: Step and Repeats in boxes grow with the pane");
}

void Shutdown()
{
    if (g_applied) SetWidths(false);
    g_applied = false;
}

bool Command(const std::string& c, std::string& reply)
{
    if (c != "surfaceinsp" && c.rfind("surfaceinsp ", 0) != 0) return false;
    if (c == "surfaceinsp on" || c == "surfaceinsp off")
    {
        g_enabled = c == "surfaceinsp on";
        rp::host->ConfigSet(rp::self, "surface", "wide_fields", g_enabled ? "1" : "0");
        if (g_bound) g_applied = SetWidths(g_enabled) && g_enabled;
    }
    void* fields[kFields];
    const bool found = g_bound && FindFields(fields);
    reply = std::string("surfaceinsp: ") + (g_enabled ? "on" : "off") + (g_applied ? ", applied" : ", not applied") + (found ? ", widths" : ", no pane");
    for (int i = 0; found && i < kFields; ++i) reply += (i & 1 ? "/" : " ") + std::to_string(qt.width(fields[i]));
    return true;
}
}
