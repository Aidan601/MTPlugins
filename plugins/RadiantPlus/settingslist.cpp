// Radiant+ settings on the host's Settings panel, and how a change takes effect.
#include "modtools_plugin.hpp"
#include "settingslist.h"
#include <cstring>
#include <string>
#include <vector>

namespace br::settingslist
{
namespace
{
    // live: a Radiant+ command (%v = the value, %o = on/off), "@config" = LoadConfig again, "@gamefov", null = after a restart
    struct Entry
    {
        int type; const char* section; const char* key; const char* def; const char* label; const char* tip; const char* group;
        uint32_t flags; double minimum, maximum; const char* choices; const char* live;
    };
    constexpr int B = MODTOOLS_SETTING_BOOL, I = MODTOOLS_SETTING_INT, N = MODTOOLS_SETTING_NUMBER, C = MODTOOLS_SETTING_CHOICE, T = MODTOOLS_SETTING_TEXT;
    constexpr uint32_t R = MODTOOLS_SETTING_RESTART, A = MODTOOLS_SETTING_ADVANCED;
    const char* const kOnVerifyOff = "1=On|verify=On, compare with Radiant's|0=Off";

    const Entry kList[] = {
        { B, "fps", "uncap", "1", "Honour Max FPS", "Shorten Radiant's 17 ms idle tick so Preferences > Camera > Max FPS is the real limit", "Frame rate", 0, 0, 0, nullptr, "@config" },
        { B, "fps", "pace", "1", "Pace every view redraw to Max FPS", "Each redraw waits for its Max FPS slot, camera moves included", "Frame rate", 0, 0, 0, nullptr, "@config" },
        { I, "fps", "tick_ms", "0", "Idle tick (ms)", "0 = derived from Max FPS", "Frame rate", A, 0, 1000, nullptr, "@config" },

        { B, "performance", "dynamic_buffers", "1", "Stall-free dynamic buffers", "Direct3D 11: the big dynamic vertex and index buffers are drawn from twins that get only the written parts, so a moving camera does not stall", "Views", 0, 0, 0, nullptr, "dynbuf %v" },
        { B, "performance", "cubic_clip_lit", "0", "Cubic Clipping also in the lit 3D view", "Radiant's Cubic Clipping (View menu) also hides far objects in the lit view, not only in wireframe", "Views", 0, 0, 0, nullptr, "reccull cubic %v" },
        { B, "performance", "xy_lod", "1", "Simpler 2D views while moving", "While panning, zooming or dragging, the 2D views leave out small and off-view objects. Full detail at rest", "Views", 0, 0, 0, nullptr, "xylod %v" },
        { I, "performance", "xy_drag_hz", "10", "2D redraws per second while dragging", "0 = Radiant's own", "Views", 0, 0, 120, nullptr, "@config" },
        { B, "performance", "record_cull", "1", "Skip 3D records outside the view", "Records whose surfaces are all outside the 3D view are skipped before their data is read", "Views", A, 0, 0, nullptr, "reccull %v" },
        { B, "performance", "shadow_walks", "1", "Faster shadows in the 3D view", "Shadow passes look only at the records that can cast a shadow there, not at every one in the map", "Views", 0, 0, 0, nullptr, "reccull walks %v" },
        { B, "fx", "smoke_atlas", "1", "Steady smoke while materials load", "Smoke effects keep their look while a material loads, they could flash wrong for one frame", "Views", 0, 0, 0, nullptr, "smokeatlas %v" },
        { B, "performance", "cam_prefetch", "1", "Prefetch what the 3D view walks", "Prefetch the objects the 3D view walks each frame (game view off)", "Views", A, 0, 0, nullptr, "camwalk %v" },
        { I, "performance", "xy_lod_budget_ms", "16", "2D frame budget while moving (ms)", nullptr, "Views", A, 1, 1000, nullptr, "xylod budget %v" },
        { I, "performance", "xy_lod_max_px", "96", "Largest object left out while moving (px)", nullptr, "Views", A, 1, 1024, nullptr, "xylod max %v" },
        { I, "performance", "xy_drag_share", "20", "Share of a drag spent on 2D frames (%)", "100 = only the rate cap", "Views", A, 0, 100, nullptr, "@config" },
        { I, "performance", "xy_focus_hz", "60", "Redraw cap for a drag inside a 2D view", "0 = no exception", "Views", A, 0, 240, nullptr, "@config" },

        { B, "performance", "load_prefetch", "1", "Prefetch the map's files", "Read the files the last load of this map used on worker threads first", "Map loading", 0, 0, 0, nullptr, "loadprefetch %v" },
        { C, "performance", "file_search_cache", "1", "Techset search cache", "Keep the answers of the techset include searches during a map load", "Map loading", A, 0, 0, kOnVerifyOff, "filesearch %v" },
        { B, "performance", "mesh_load_grid", "1", "Mesh load grid", "A mesh read from a map skips the 128x128 grid Radiant allocates before it knows the size", "Map loading", A, 0, 0, nullptr, "meshload %v" },
        { B, "performance", "light_bounds", "1", "Light bounds on all cores", "The box around each light's shadow is measured on all cores while a map loads", "Map loading", A, 0, 0, nullptr, "lightbounds %v" },
        { B, "performance", "light_pairs", "1", "Fast light and object matching", "Which objects a light reaches is tested four at a time, same result", "Map loading", A, 0, 0, nullptr, "lightpairs %v" },
        { B, "performance", "parse_face_array", "1", "Brush parser face array", "The parser's 512 stack faces come from one constructed image, only used ones are destroyed", "Map loading", A, 0, 0, nullptr, "facearray %v" },
        { B, "performance", "load_material_pin", "1", "Keep materials during a load", "Material entries stay alive until a map load ends, so a name asked for again is not rebuilt", "Map loading", A, 0, 0, nullptr, "matpin %v" },
        { B, "performance", "map_skip_asset_timestamp", "1", "Asset access times in the background", "Set the last-access time of converted assets on a worker thread, held during a map load", "Map loading", A, 0, 0, nullptr, "@config" },
        { C, "performance", "filter_cache", "1", "Filter cache", "Cache entity key tests and material name compares during a prefab rebuild or map load", "Map loading", A, 0, 0, kOnVerifyOff, "filtercache %v" },
        { B, "performance", "filter_memo", "1", "Shared filter answers", "Inside one cache pass, objects with the same filter inputs share one evaluated answer", "Map loading", A, 0, 0, nullptr, "filtercache memo %v" },

        { C, "bake", "adaptive", "map", "Adaptive sampling", "Probe sampling level for a light bake", "Light bake", 0, 0, 0, "map=Each probe's own key|low=At least Low|medium=At least Medium|high=At least High", "bake adaptive %v" },
        { B, "bake", "cone", "1", "Cone correction", "Rescale Low and Medium probes to High's brightness (about 5 % more bake time at Low)", "Light bake", 0, 0, 0, nullptr, "bake cone %v" },
        { B, "bake", "draft_radio", "1", "Draft tier (LL)", "An LL radio in front of L / M / H: 64 rays per voxel instead of 256, faster and noisier", "Light bake", R, 0, 0, nullptr, nullptr },
        { B, "bake", "boost", "1", "Bake boost", "While a bake runs, redraw the 3D view less often and step the bake more per tick", "Light bake", 0, 0, 0, nullptr, "@config" },
        { B, "bake", "cancel_guard", "1", "Cancel guard", "Hold a Build or Reload lighting until a cancelled bake's probe jobs finish", "Light bake", 0, 0, 0, nullptr, "@config" },
        { I, "bake", "budget_ms", "8", "Bake step budget per tick (ms)", nullptr, "Light bake", A, 0, 200, nullptr, "@config" },
        { I, "bake", "redraw_ms", "500", "3D redraw interval while baking (ms)", nullptr, "Light bake", A, 0, 10000, nullptr, "@config" },
        { C, "bake", "world_cache", "1", "Worldspawn search cache", "Large maps start baking sooner: the worldspawn is searched once per bake", "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { C, "bake", "export_lean", "1", "Lean light export", "Writes the finished light without extra copies in memory: gigabytes less at the end of a large bake", "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { B, "bake", "sun_memory", "1", "Let the sun's work go early", "The sun stage's tables take memory only where used and go once its result is written: gigabytes less through the bounces", "Light bake", A | R, 0, 0, nullptr, nullptr },
        { B, "bake", "hits_memory", "1", "Free the lost copy of the traced hits", "Radiant packs each probe's traced hits twice and loses the first copy: a gigabyte less through a large map's bounces", "Light bake", A | R, 0, 0, nullptr, nullptr },
        { B, "bake", "probe_pack", "1", "Probe arrays let go between jobs", "Same light, less memory through the bounces", "Light bake", A | R, 0, 0, nullptr, nullptr },
        { C, "bake", "half_images", "1", "Light images in 16 bits", "Same light, half the memory of the probes' images", "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { B, "bake", "share_depth", "1", "Depth pictures held once", "Same light, 1.5 MB less a probe", "Light bake", A | R, 0, 0, nullptr, nullptr },
        { C, "bake", "fill_cache", "1", "Free-space fill neighbour cache", nullptr, "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { C, "bake", "fill_fast", "1", "Fast fill plane fits", nullptr, "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { C, "bake", "gather_fast", "1", "Fast voxel gather", "Bit-identical, about 30 % faster per bounce", "Light bake", A | R, 0, 0, kOnVerifyOff, nullptr },
        { C, "bake", "trace_cache", "1", "Traced-hit cache", "Rebakes with unchanged geometry skip the probe traces (plugins\\RadiantPlus\\trace_cache)", "Light bake", A | R, 0, 0, "1=On|verify=On, trace anyway and compare|diag=Log only|0=Off", nullptr },
        { I, "bake", "trace_cache_mb", "4096", "Traced-hit cache size cap (MB)", nullptr, "Light bake", A | R, 0, 1048576, nullptr, nullptr },
        { I, "bake", "trace_min_free_mb", "3072", "Traced-hit cache needs free memory (MB)", "The cache stores and loads nothing while the machine's free commit is below this", "Light bake", A | R, 0, 1048576, nullptr, nullptr },

        { B, "gizmo", "rotate", "1", "Rotation rings", "Rings around the pivot while Mouse Rotate is on (Shift snaps, right click cancels the drag)", "Editing", 0, 0, 0, nullptr, "gizmo %v" },
        { I, "gizmo", "size_px", "90", "Ring radius (px)", nullptr, "Editing", 0, 30, 400, nullptr, "gizmo size %v" },
        { I, "gizmo", "snap_degrees", "15", "Ring snap step (degrees)", "With Radiant's snap to grid on, 0 = Shift does nothing", "Editing", R, 0, 90, nullptr, nullptr },
        { B, "gizmo", "size_wheel", "1", "Mouse wheel on a ring resizes it", "Off = the wheel moves the camera", "Editing", R, 0, 0, nullptr, nullptr },
        { B, "gizmo", "radiant_handles", "0", "Keep Radiant's straight handles too", nullptr, "Editing", 0, 0, 0, nullptr, "gizmo handles %v" },
        { B, "selection", "model_outline", "1", "Outline selected models", "A selected model shows its outline in the 3D view, seen through walls. Off = its wireframe", "Editing", 0, 0, 0, nullptr, "seloutline %v" },
        { I, "selection", "model_outline_px", "2", "Outline width (px)", nullptr, "Editing", R, 1, 8, nullptr, nullptr },
        { T, "selection", "model_outline_key", "Alt+J", "Toggle Model Outline key", "e.g. Alt+J or Ctrl+Shift+F5, empty = menu only", "Editing", R, 0, 0, nullptr, nullptr },
        { B, "preview", "anim_at_origin", "1", "Animation previews at the entity's origin", "A selected entity with previewmdl1 and previewanim1 plays where script would put it, path nodes still drop to the ground. Off = Radiant drops every preview", "Editing", 0, 0, 0, nullptr, "animpreview %v" },
        { I, "camera", "game_fov", "65", "Game view field of view", "cg_fov convention, 65 = Radiant's own", "Editing", 0, 30, 150, nullptr, "@gamefov" },
        { B, "prefabs", "show_in_explorer", "1", "Show in Explorer in the Prefab Browser", "A right-click entry on prefab and folder rows", "Editing", 0, 0, 0, nullptr, "prefabexplore %o" },
        { B, "browsers", "live_icon_size", "1", "Live Icon Size sliders", "The Models and Textures Icon Size sliders resize the view while dragged", "Editing", 0, 0, 0, nullptr, "iconsize %o" },
        { B, "surface", "wide_fields", "1", "Wider Surface Inspector fields", "The Step and Repeats in boxes grow with the pane. Off = Radiant's 50 px", "Editing", 0, 0, 0, nullptr, "surfaceinsp %o" },
        { B, "colorpicker", "extras", "1", "Color dialog extras", "Hex, 0-1 float and Kelvin rows, copy buttons and an eyedropper in Radiant's color dialog", "Editing", R, 0, 0, nullptr, nullptr },
        { B, "colorpicker", "keep_recent", "1", "Keep recent colors", "The color dialog's recent colors row is kept between sessions", "Editing", R, 0, 0, nullptr, nullptr },

        { B, "newmap", "templates", "1", "New Map templates", "File > New Map offers Empty map and the installed map templates", "Files and windows", 0, 0, 0, nullptr, "newmap %o" },
        { T, "newmap", "extra_dirs", "", "More template folders", "Folders of template .map files, separated by ;, relative to the BO3 folder or absolute", "Files and windows", R, 0, 0, nullptr, nullptr },
        { B, "files", "windows_dialogs", "0", "Windows file dialogs", "Open, Save and Import use the Windows file dialog in place of Radiant's own", "Files and windows", 0, 0, 0, nullptr, "filedialogs %o" },
        { B, "preferences", "modeless", "1", "Preferences without blocking", "Settings > Preferences leaves the main window usable while it is open", "Files and windows", 0, 0, 0, nullptr, "prefswin %o" },
        { T, "images", "extra_formats", "jpg,jpeg", "Extra image source formats", "Beyond TIFF, PNG and EXR, comma separated, empty = Radiant's own", "Files and windows", A | R, 0, 0, nullptr, nullptr },
        { B, "gdtdb", "offload", "1", "Free old asset data on a worker", "After a gdt.db reload (APE saved) the old copies are freed off the main thread", "Files and windows", A, 0, 0, nullptr, "gdtreload %o" },
        { I, "gdtdb", "quiet_ms", "2000", "gdt.db reload delay (ms)", "Reload once gdt.db has been unchanged this long, 0 = on every change", "Files and windows", A, 0, 60000, nullptr, "gdtreload quiet %v" },

        { B, "fx", "browser_apply", "1", "Click an effect to set the selected fx", "A click in the FX Browser sets the selected fx entities' fxdef", "FX Browser", 0, 0, 0, nullptr, "fxswap %o" },
        { B, "fxpreview", "browser", "1", "Previews box in the FX Browser", "Off = Radiant's own browser only", "FX Browser", R, 0, 0, nullptr, nullptr },
        { B, "fxpreview", "animate", "1", "Animated thumbnails", "Every thumbnail plays its effect on a loop. Off = still pictures", "FX Browser", 0, 0, 0, nullptr, "fxpreview animate %v" },
        { B, "fxpreview", "loop", "1", "Loop the preview", "The preview starts over when the effect ends", "FX Browser", R, 0, 0, nullptr, nullptr },
        { B, "fxpreview", "grid", "1", "Grid in previews", "The ground grid and axes in the preview box and the thumbnails", "FX Browser", R, 0, 0, nullptr, nullptr },
        { I, "fxpreview", "box_fps", "30", "Preview box frames per second", nullptr, "FX Browser", R, 5, 60, nullptr, nullptr },
        { I, "fxpreview", "icon_size", "128", "Thumbnail size (px)", nullptr, "FX Browser", R, 100, 512, nullptr, nullptr },
        { N, "fxpreview", "exposure", "15.6", "Preview exposure (EV)", "0 = use the 3D view's", "FX Browser", A | R, 0, 30, nullptr, nullptr },

        { B, "actionlog", "enabled", "0", "Show actions in the Output pane", "Selections and edits, with how they were made (the Log actions box)", "Action log and crash guard", 0, 0, 0, nullptr, "actionlog %v" },
        { B, "actionlog", "in_reports", "1", "Keep the last 15 minutes for problem reports", "Off = nothing recorded unless shown", "Action log and crash guard", 0, 0, 0, nullptr, "actionlog reports %v" },
        { I, "actionlog", "max_lines", "2000", "Action log entries kept", nullptr, "Action log and crash guard", A | R, 100, 100000, nullptr, nullptr },
        { C, "crashguard", "asserts", "ask", "Radiant asserts", nullptr, "Action log and crash guard", 0, 0, 0, "ask=Ask (continue or exit)|continue=Log and continue|radiant=Radiant's own box", "crashguard asserts %v" },
        { B, "crashguard", "enabled", "1", "Crash guard", "Off turns every guard below off", "Action log and crash guard", R, 0, 0, nullptr, nullptr },

        { B, "colors", "follow_theme", "1", "Color preset follows the theme", "Picking a theme in Preferences also picks the color preset of the same name", "Theme and Discord", R, 0, 0, nullptr, nullptr },
        { B, "colors", "shared", "1", "Presets set the Shared colors", nullptr, "Theme and Discord", A | R, 0, 0, nullptr, nullptr },
        { C, "discord", "mode", "tool", "Discord presence", nullptr, "Theme and Discord", 0, 0, 0, "off=Off|tool=Which tool is open|detail=Also the map, asset or build step", "discord %v" },
    };

    std::string Expand(const char* tmpl, const char* value)
    {
        std::string out;
        const bool on = std::strcmp(value, "0") != 0;
        for (const char* c = tmpl; *c; ++c)
        {
            if (c[0] == '%' && c[1] == 'v') { out += value; ++c; }
            else if (c[0] == '%' && c[1] == 'o') { out += on ? "on" : "off"; ++c; }
            else out += *c;
        }
        return out;
    }
    bool Refused(const std::string& reply)
    {
        for (const char* w : { "usage", "a bake is running", "could not", "unavailable", "missing", "not installed" })
            if (reply.find(w) != std::string::npos) return true;
        return false;
    }
}

void Register()
{
    if (!rp::HasSettings()) return;
    std::vector<ModToolsSetting> list;
    for (const Entry& e : kList)
        list.push_back(rp::Setting(e.type, e.section, e.key, e.def, e.label, e.tip, e.group, e.flags, e.minimum, e.maximum, e.choices));
    rp::host->RegisterSettings(rp::self, list.data(), list.size());
}

int Changed(const char* section, const char* key, const char* value, const Hooks& hooks)
{
    for (const Entry& e : kList)
    {
        if (_stricmp(e.section, section) != 0 || _stricmp(e.key, key) != 0) continue;
        if (!e.live) return 0;
        if (std::strcmp(e.live, "@config") == 0) { hooks.loadConfig(); return 1; }
        if (std::strcmp(e.live, "@gamefov") == 0) { hooks.setGameFov(float(atof(value))); return 1; }
        const std::string reply = hooks.command(Expand(e.live, value));
        rp::Log("settings: %s.%s = %s -> %s", section, key, value, reply.substr(0, reply.find('\n')).c_str());
        return Refused(reply) ? 0 : 1;
    }
    return 0;
}
}
