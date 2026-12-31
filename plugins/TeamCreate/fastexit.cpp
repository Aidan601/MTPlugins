#include "fastexit.h"
#include "compat.h"
#include "assets.h"
#include <windows.h>
#include <cstring>

namespace fastexit
{
namespace
{
    const wchar_t* kClosingProp = L"MTPlugins.Closing";   // read by Radiant+'s gdtreload.cpp
    struct Slot { const char* name; void** at; void* real; };
    Slot g_slots[] = { { "free", nullptr, nullptr }, { "??3@YAXPEAX@Z", nullptr, nullptr }, { "??_V@YAXPEAX@Z", nullptr, nullptr } };
    HWND g_window = nullptr;
    bool g_skipping = false;

    void __cdecl Nothing(void*) {}

    // Radiant's own imports of the C runtime's free and delete. Other modules keep theirs
    void FindSlots()
    {
        auto base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
        auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + reinterpret_cast<IMAGE_DOS_HEADER*>(base)->e_lfanew);
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress) return;
        for (auto d = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); d->Name; ++d)
        {
            if (_stricmp(reinterpret_cast<char*>(base + d->Name), "MSVCR110.dll") != 0 || !d->OriginalFirstThunk) continue;
            auto name = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->OriginalFirstThunk); auto at = reinterpret_cast<IMAGE_THUNK_DATA*>(base + d->FirstThunk);
            for (; name->u1.AddressOfData; ++name, ++at)
            {
                if (IMAGE_SNAP_BY_ORDINAL(name->u1.Ordinal)) continue;
                const char* text = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + name->u1.AddressOfData)->Name;
                for (Slot& s : g_slots) if (strcmp(text, s.name) == 0) s.at = reinterpret_cast<void**>(&at->u1.Function);
            }
        }
    }
    bool Put(void** at, void* value)
    {
        DWORD old = 0; if (!VirtualProtect(at, sizeof(void*), PAGE_READWRITE, &old)) return false;
        InterlockedExchangePointer(at, value); VirtualProtect(at, sizeof(void*), old, &old); return true;
    }
}
    void Announce()
    {
        g_window = mt::MainWindow(); if (g_window) SetPropW(g_window, kClosingProp, reinterpret_cast<HANDLE>(1));
        assets::SetClosing(true);
    }
    void SkipFrees()
    {
        if (g_skipping) return;
        // The replacement has to outlive the plugin, which Radiant's exit unloads before the last frees
        HMODULE self = nullptr;
        if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, reinterpret_cast<LPCWSTR>(&Nothing), &self)) return;
        FindSlots(); int n = 0;
        for (Slot& s : g_slots) if (s.at) { s.real = *s.at; if (Put(s.at, reinterpret_cast<void*>(&Nothing))) ++n; else s.at = nullptr; }
        g_skipping = n != 0;
        LOG("fastexit: Radiant is closing, its memory is left to Windows (%d import(s))", n);
    }
    void Cancel()
    {
        if (g_window) { RemovePropW(g_window, kClosingProp); g_window = nullptr; }
        assets::SetClosing(false);
        if (!g_skipping) return;
        for (Slot& s : g_slots) if (s.at) Put(s.at, s.real);
        g_skipping = false; LOG("fastexit: Radiant stayed open, memory is freed as usual");
    }
}
