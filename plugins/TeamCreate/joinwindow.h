#pragma once
#include <windows.h>
#include <cstdint>
#include <string>

// A small window over Radiant while it opens the host's map or finishes a session: Radiant itself draws nothing meanwhile.
// It lives on a thread of its own.
namespace joinwindow
{
    // 0xRRGGBB. caption*: the title bar. treyarch: the bar of Radiant's own sheet, thin blocks in a thick border
    struct Colors
    {
        uint32_t back = 0x323232, base = 0x242424, border = 0x1E1E1E, text = 0xB1B1B1, dim = 0x8C8C8C, accent = 0xD7801A;
        uint32_t caption = 0x323232, captionText = 0xB1B1B1, captionBorder = 0x1E1E1E; bool treyarch = true;
    };

    // Main thread. It appears after a second, so a small map does not flash it
    void Show(HWND over, const std::wstring& title, const std::wstring& map, const std::wstring& line1, const std::wstring& line2, const Colors& colors);
    void Hide();      // main thread, returns when the thread is gone
}
