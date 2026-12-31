// SceneExample: freeze the 3D view's culling camera. What that camera does not see is left out while you fly around, effects included.
// Shows ForEachRenderInstance, MapRevision, OnCameraFrame, SetHiddenInstances and SetFxCullingViewOverride. Menu "Scene Example".
#define MODTOOLS_PLUGIN_IMPL
#include "modtools_plugin.hpp"
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    struct Item { uint64_t id; float mins[3], maxs[3]; };
    std::vector<Item>     g_items;               // the map as of g_revision
    std::vector<uint64_t> g_hidden;
    uint64_t g_revision = 0;
    bool g_frozen = false, g_capture = false;
    ModToolsCameraFrame g_view = {};             // the frozen camera

    // Four planes through the camera, pointing into the picture. Outside = the whole box is behind one of them.
    bool Outside(const ModToolsCameraFrame& v, const Item& b)
    {
        for (int p = 0; p < 4; ++p)
        {
            const float* side = p < 2 ? v.left : v.up;
            const float tan = p < 2 ? v.tanHalfX : v.tanHalfY, sign = p & 1 ? -1.0f : 1.0f;
            float d = 0;
            for (int i = 0; i < 3; ++i)
            {
                const float n = v.forward[i] * tan + side[i] * sign;
                d += n * ((n > 0 ? b.maxs[i] : b.mins[i]) - v.origin[i]);
            }
            if (d < 0) return true;
        }
        return false;
    }

    int Collect(const ModToolsRenderInstance* i, void*)
    {
        Item it{ i->id, {}, {} };
        memcpy(it.mins, i->mins, sizeof it.mins); memcpy(it.maxs, i->maxs, sizeof it.maxs);
        g_items.push_back(it);
        return 1;
    }

    // Called before the frame is filtered: a list set here counts for this frame
    void OnCameraFrame(const ModToolsCameraFrame* frame)
    {
        if (g_capture) { g_capture = false; g_view = *frame; g_revision = 0; rp::host->SetFxCullingViewOverride(rp::self, g_view.origin, 0); }
        if (!g_frozen || g_revision == frame->mapRevision) return;
        g_revision = frame->mapRevision;
        g_items.clear();
        rp::host->ForEachRenderInstance(rp::self, Collect, nullptr);
        g_hidden.clear();
        for (const Item& i : g_items) if (Outside(g_view, i)) g_hidden.push_back(i.id);
        rp::host->SetHiddenInstances(rp::self, g_hidden.data(), g_hidden.size(), g_revision, 0);
    }

    void Freeze(bool on)
    {
        g_frozen = g_capture = on;
        if (!on) { rp::host->SetHiddenInstances(rp::self, nullptr, 0, 0, 0); rp::host->SetFxCullingViewOverride(rp::self, nullptr, 0); }
        rp::host->RequestRedraw(rp::self, MODTOOLS_VIEW_3D);
    }

    void OnDraw(const ModToolsDrawContext* ctx)
    {
        if (!g_frozen || ctx->view != MODTOOLS_VIEW_3D) return;
        for (int c = 0; c < 4; ++c)              // the frozen picture's corners, 512 units out
        {
            float to[3];
            for (int i = 0; i < 3; ++i) to[i] = g_view.origin[i] + 512 * (g_view.forward[i] + g_view.left[i] * g_view.tanHalfX * (c & 1 ? 1 : -1) + g_view.up[i] * g_view.tanHalfY * (c & 2 ? 1 : -1));
            rp::host->DrawWorldLine(rp::self, g_view.origin, to, 0xFFFFE040);
        }
    }

    // Both requests end with the map
    void OnMapLoading(const wchar_t*) { g_frozen = g_capture = false; g_items.clear(); }
    void OnScopeChanged(const wchar_t*, int) { if (g_frozen) Freeze(false); }

    const char* OnCommand(const char* command)   // console: SceneExample freeze 0|1 | status
    {
        static char reply[400];
        const std::string c = command;
        if (c == "freeze 1" || c == "freeze 0") Freeze(c.back() == '1');
        else if (c != "status") return nullptr;
        ModToolsHiddenStatus h = { sizeof h };
        ModToolsFxCullingStatus f = { sizeof f };
        const int hs = rp::host->HiddenInstancesStatus(rp::self, &h), fs = rp::host->FxCullingViewStatus(rp::self, &f);
        snprintf(reply, sizeof reply, "frozen %d | %zu instances, %u asked to hide, %u hidden, %u kept (selected), state %d | effects: state %d, %llu updates, %llu spawn, %llu bounds and %llu fade tests, %llu came out differently",
            g_frozen, g_items.size(), h.requested, h.hidden, h.keptSelected, hs, fs, f.steps, f.spawnTests, f.boundsTests, f.fadeTests, f.changed);
        return reply;
    }

    int OnLoad(void)
    {
        if (!rp::HasScene()) { rp::Log("this host has no render instances (it needs 1.4.0)"); return 0; }
        rp::host->AddMenuItem(rp::self, rp::host->AddMenu(rp::self, "Scene Example"), "Freeze the culling camera (on/off)", [](void*) { Freeze(!g_frozen); }, nullptr);
        return 1;
    }
}

extern "C" MODTOOLS_PLUGIN_EXPORT const ModToolsPluginApi* ModToolsPluginEntry(ModToolsPlugin* self, const ModToolsHostApi* host)
{
    rp::Bind(self, host);
    static ModToolsPluginApi api{};
    api.size = sizeof api;
    api.apiVersion = MODTOOLS_PLUGIN_API_VERSION;
    api.name = "SceneExample";
    api.displayName = "Scene Example";
    api.version = "1.0.0";
    api.author = "Figglebottom";
    api.description = "Freezes the 3D view's culling camera: brushes, patches, models and effects it does not see stay out while you fly.";
    api.apps = MODTOOLS_APP_RADIANT;
    api.OnLoad = OnLoad;
    api.OnDraw = OnDraw;
    api.OnMapLoading = OnMapLoading;
    api.OnScopeChanged = OnScopeChanged;
    api.OnCommand = OnCommand;
    api.OnCameraFrame = OnCameraFrame;
    return &api;
}
