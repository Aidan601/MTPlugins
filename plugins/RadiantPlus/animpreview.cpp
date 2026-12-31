// Animation previews at their entity's own origin, see animpreview.h. Radiant drops every preview up to 200 units to
// the surface below it, which is right for AI path nodes only.
#include "modtools_plugin.hpp"
#include "animpreview.h"
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace br::animpreview
{
namespace
{
    const uintptr_t kDrawPreview  = 0x1401A7C40;   // Anim_DrawPathnodeModels (instance, pass, view)
    const uintptr_t kEntityMatrix = 0x140C8EC00;   // (entity, float out[12]): origin, then the 3x3 axis
    const uintptr_t kInstances    = 0x1443DDAA0;
    const uintptr_t kCount        = 0x1443D5CB4;   // int, 4 at most
    const size_t kInstanceSize = 352;
    const int kMaxInstances = 4;
    const size_t off_Matrix = 16;                  // float[12]
    const size_t off_Entity = 336;
    const size_t off_Fixed  = 344;                 // char, the placement came from a parent matrix
    const size_t off_Moved  = 345;                 // char, place again at the next draw
    const size_t off_Entity_EClass = 240;
    const size_t off_Entity_Origin = 280;          // float[3]

    using DrawFn = int64_t (__fastcall*)(uint8_t* instance, int pass, void* view);
    using MatrixFn = int64_t (__fastcall*)(void* entity, float* out);
    DrawFn g_oDraw = nullptr;
    MatrixFn g_matrix = nullptr;
    uint8_t* g_instances = nullptr;
    const int* g_count = nullptr;

    bool g_enabled = true;                         // [preview] anim_at_origin

    // The class name is the std::string at the start of the entity class.
    bool IsPathNode(const uint8_t* entity)
    {
        const char* s = *reinterpret_cast<const char* const*>(entity + off_Entity_EClass);
        if (!s) return true;
        const size_t size = *reinterpret_cast<const size_t*>(s + 16), cap = *reinterpret_cast<const size_t*>(s + 24);
        const char* text = cap >= 16 ? *reinterpret_cast<const char* const*>(s) : s;
        return text && size >= 5 && std::memcmp(text, "node_", 5) == 0;
    }

    // Every draw, because Radiant sets off_Moved only when a drag or nudge is committed.
    int64_t __fastcall hk_Draw(uint8_t* instance, int pass, void* view)
    {
        uint8_t* entity = *reinterpret_cast<uint8_t**>(instance + off_Entity);
        if (g_enabled && entity && !instance[off_Fixed] && !IsPathNode(entity))
        {
            g_matrix(entity, reinterpret_cast<float*>(instance + off_Matrix));
            instance[off_Moved] = 0;               // Radiant's own placement and its traces are skipped
        }
        return g_oDraw(instance, pass, view);
    }

    int Count()
    {
        const int n = g_count ? *g_count : 0;
        return n < 0 ? 0 : n > kMaxInstances ? kMaxInstances : n;
    }
    void PlaceAgain()
    {
        for (int i = 0; i < Count(); ++i) g_instances[i * kInstanceSize + off_Moved] = 1;
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("preview", "anim_at_origin", true);
    void* const draw = rp::host->RadiantAddress(rp::self, kDrawPreview);
    g_matrix = reinterpret_cast<MatrixFn>(rp::host->RadiantAddress(rp::self, kEntityMatrix));
    g_instances = static_cast<uint8_t*>(rp::host->RadiantAddress(rp::self, kInstances));
    g_count = static_cast<const int*>(rp::host->RadiantAddress(rp::self, kCount));
    if (draw && g_matrix && g_instances && g_count)
        rp::host->Detour(rp::self, draw, reinterpret_cast<void*>(&hk_Draw), reinterpret_cast<void**>(&g_oDraw));
    rp::Log("animpreview: at the entity origin enabled=%d hook=%d", g_enabled ? 1 : 0, g_oDraw ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("animpreview", 0) != 0 || (c.size() > 11 && c[11] != ' ')) return false;
    const std::string arg = c.size() > 12 ? c.substr(12) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("preview", "anim_at_origin", arg);
        if (g_oDraw) PlaceAgain();
    }
    else if (arg != "status")
    {
        reply = "animpreview [status|0|1]";
        return true;
    }
    char line[200];
    snprintf(line, sizeof line, "animpreview: enabled=%d hook=%d; %d previews", g_enabled ? 1 : 0, g_oDraw ? 1 : 0, Count());
    reply = line;
    for (int i = 0; g_oDraw && i < Count(); ++i)
    {
        const uint8_t* inst = g_instances + i * kInstanceSize;
        const float* m = reinterpret_cast<const float*>(inst + off_Matrix);
        const uint8_t* e = *reinterpret_cast<uint8_t* const*>(inst + off_Entity);
        const float* o = e ? reinterpret_cast<const float*>(e + off_Entity_Origin) : m;
        snprintf(line, sizeof line, "\n  %d: model at %.1f %.1f %.1f, entity at %.1f %.1f %.1f", i, m[0], m[1], m[2], o[0], o[1], o[2]);
        reply += line;
    }
    return true;
}
}
