#include <windows.h>
#include <cstdlib>
#include <string>
#include "dock.h"
#include "qt.h"
#include "theme.h"

namespace
{
    const void* (*p_palette)(const void*);                         // QWidget::palette
    const void* (*p_paletteColor)(const void*, int, int);          // QPalette::color(group, role)
    unsigned    (*p_rgb)(const void*);                             // QColor::rgb

    bool Resolve()
    {
        static int state = -1;
        if (state >= 0) return state == 1;
        HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll"), g = GetModuleHandleW(L"Qt5Gui64r.dll");
        p_palette = reinterpret_cast<decltype(p_palette)>(GetProcAddress(w, "?palette@QWidget@@QEBAAEBVQPalette@@XZ"));
        p_paletteColor = reinterpret_cast<decltype(p_paletteColor)>(GetProcAddress(g, "?color@QPalette@@QEBAAEBVQColor@@W4ColorGroup@1@W4ColorRole@1@@Z"));
        p_rgb = reinterpret_cast<decltype(p_rgb)>(GetProcAddress(g, "?rgb@QColor@@QEBAIXZ"));
        state = p_palette && p_paletteColor && p_rgb ? 1 : 0;
        return state == 1;
    }

    uint32_t Mix(uint32_t a, uint32_t b, int percentB)
    {
        uint32_t r = 0;
        for (int s = 0; s < 24; s += 8) r |= (((a >> s & 255) * (100 - percentB) + (b >> s & 255) * percentB) / 100) << s;
        return r;
    }
    int Lum(uint32_t c) { return int((c >> 16 & 255) * 30 + (c >> 8 & 255) * 59 + (c & 255) * 11) / 100; }

    // "palette: bg=#202225 panel=#... */" in the sheet's header
    bool FromSheet(const std::string& sheet, ModToolsThemeColors& c)
    {
        const size_t at = sheet.find("palette:");
        if (at == std::string::npos || at > 4096) return false;
        const std::string line = " " + sheet.substr(at + 8, sheet.find_first_of("\r\n*", at) - at - 8);
        const struct { const char* key; uint32_t* to; } keys[] = {
            { "bg", &c.window }, { "panel", &c.panel }, { "base", &c.base }, { "alt", &c.alternate }, { "border", &c.border },
            { "text", &c.text }, { "dim", &c.textDim }, { "disabled", &c.textDisabled }, { "accent", &c.accent },
            { "sel", &c.selection }, { "seltext", &c.selectionText }, { "button", &c.button } };
        for (const auto& k : keys)
        {
            const std::string tag = std::string(" ") + k.key + "=#";
            const size_t i = line.find(tag);
            if (i == std::string::npos) return false;
            *k.to = uint32_t(strtoul(line.c_str() + i + tag.size(), nullptr, 16)) & 0xFFFFFF;
        }
        return true;
    }

    bool FromQt(ModToolsThemeColors& c)
    {
        void* mw = dock::MainWindowWidget();
        if (!mw || !Resolve()) return false;
        const void* pal = p_palette(mw);
        // QPalette roles: 0 WindowText, 1 Button, 9 Base, 10 Window, 12 Highlight, 13 HighlightedText, 16 AlternateBase
        auto role = [pal](int r, int group = 0) { return uint32_t(p_rgb(p_paletteColor(pal, group, r))) & 0xFFFFFF; };
        c.window = role(10); c.text = role(0); c.textDisabled = role(0, 1);
        c.button = role(1); c.panel = Mix(c.window, c.text, 6);
        c.base = role(9); c.alternate = role(16);
        if ((Lum(c.base) < 128) != (Lum(c.window) < 128))      // a sheet that colors the window and leaves Qt's input colors
        {
            c.base = Lum(c.window) < 128 ? Mix(c.window, 0x000000, 25) : 0xFFFFFF;
            c.alternate = Mix(c.base, c.text, 5);
        }
        c.border = Mix(c.window, c.text, 25); c.textDim = Mix(c.text, c.window, 30);
        c.accent = c.selection = role(12); c.selectionText = role(13);
        return true;
    }
}

namespace theme
{
    bool Colors(ModToolsThemeColors& out)
    {
        static ModToolsThemeColors sheet;
        static bool fromSheet = false;
        if (!qt::Bind()) return false;
        std::string text;
        if (qt::AppStyleSheetIfChanged(text)) fromSheet = FromSheet(text, sheet);
        ModToolsThemeColors c = sheet;
        if (!fromSheet && !FromQt(c)) return false;
        c.size = out.size;
        c.dark = Lum(c.window) < 128 ? 1 : 0;
        out = c;
        return true;
    }
}
