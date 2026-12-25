// Mesh parse without the throwaway grid, see meshload.h. The mesh parser 0x1407947E0 builds a patch whose constructor
// allocates and zeroes a 128x128 grid (92 bytes a vertex), then sizes the grid again from the file before any vertex is read.
// Inside the parser the constructor's grid is 1x1.
#include "modtools_plugin.hpp"
#include "meshload.h"
#include <windows.h>
#include <atomic>
#include <cstdint>
#include <cstdio>

namespace br::meshload
{
namespace
{
    const uintptr_t kParseMesh = 0x1407947E0;   // patch* (parser, int version, char terrain)
    const uintptr_t kSetGrid   = 0x14078E000;   // (patch, rows, cols): frees patch+672, allocates and zeroes rows * cols vertices
    const int kDefaultGrid = 128;               // the constructor's rows and cols

    using ParseFn = void* (__fastcall*)(void* parser, int version, char terrain);
    using GridFn = char* (__fastcall*)(void* patch, int rows, int cols);
    ParseFn g_oParse = nullptr;
    GridFn g_oGrid = nullptr;

    bool g_enabled = true;                      // [performance] mesh_load_grid
    bool g_hooked = false;
    thread_local int t_pending = 0;             // parser entered, constructor grid not yet seen
    std::atomic<long long> g_meshes{0}, g_small{0};

    void* __fastcall hk_Parse(void* parser, int version, char terrain)
    {
        const int saved = t_pending;
        t_pending = g_enabled ? 1 : 0;
        g_meshes.fetch_add(1, std::memory_order_relaxed);
        void* patch = g_oParse(parser, version, terrain);
        t_pending = saved;
        return patch;
    }

    char* __fastcall hk_Grid(void* patch, int rows, int cols)
    {
        if (t_pending)
        {
            t_pending = 0;
            if (rows == kDefaultGrid && cols == kDefaultGrid)
            {
                g_small.fetch_add(1, std::memory_order_relaxed);
                return g_oGrid(patch, 1, 1);
            }
        }
        return g_oGrid(patch, rows, cols);
    }
}

void Setup()
{
    g_enabled = rp::ConfigGetBool("performance", "mesh_load_grid", true);
    void* parse = rp::host->RadiantAddress(rp::self, kParseMesh);
    void* grid = rp::host->RadiantAddress(rp::self, kSetGrid);
    if (parse && grid && rp::host->Detour(rp::self, grid, reinterpret_cast<void*>(&hk_Grid), reinterpret_cast<void**>(&g_oGrid)) != 0)
        g_hooked = rp::host->Detour(rp::self, parse, reinterpret_cast<void*>(&hk_Parse), reinterpret_cast<void**>(&g_oParse)) != 0;
    rp::Log("meshload: mesh load grid enabled=%d hook=%d", g_enabled ? 1 : 0, g_hooked ? 1 : 0);
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("meshload", 0) != 0 || (c.size() > 8 && c[8] != ' ')) return false;
    const std::string arg = c.size() > 9 ? c.substr(9) : "status";
    if (arg == "0" || arg == "1")
    {
        g_enabled = arg == "1";
        rp::ConfigSet("performance", "mesh_load_grid", arg);
    }
    else if (arg != "status")
    {
        reply = "meshload [status|0|1]";
        return true;
    }
    char line[200];
    snprintf(line, sizeof line, "meshload: enabled=%d hook=%d; %lld meshes parsed, %lld with a 1x1 first grid",
             g_enabled ? 1 : 0, g_hooked ? 1 : 0, g_meshes.load(), g_small.load());
    reply = line;
    return true;
}
}
