// APE+ settings on the host's Settings panel.
#include "settingslist.h"
#include "settingstable.h"

namespace ba::settingslist
{
namespace
{
    using settingstable::Entry; using settingstable::kOnVerifyOff;
    constexpr int B = MODTOOLS_SETTING_BOOL, I = MODTOOLS_SETTING_INT, C = MODTOOLS_SETTING_CHOICE, N = MODTOOLS_SETTING_NUMBER, T = MODTOOLS_SETTING_TEXT;
    constexpr uint32_t A = MODTOOLS_SETTING_ADVANCED, R = MODTOOLS_SETTING_RESTART;

    const Entry kList[] = {
        { B, "filter", "fast", "1", "Fast name filter", "Off = APE's own engine, seconds per keystroke on a big gdt.db", "Asset tree", 0, 0, 0, nullptr, "filter fast %v" },
        { B, "filter", "fast_value", "1", "Fast value filter", "The key=value filter", "Asset tree", 0, 0, 0, nullptr, "filter value %v" },
        { I, "filter", "debounce_ms", "150", "Wait after typing (ms)", "Before filtering, 0 = filter on every keystroke", "Asset tree", 0, 0, 2000, nullptr, "filter debounce %v" },
        { I, "preview", "max_fps", "60", "Frame cap while an animation plays", "0 = uncapped like APE", "Preview", 0, 0, 1000, nullptr, "preview fps %v" },
        { B, "weaponpreview", "enabled", "1", "Weapon preview", "Selecting a weapon previews it with its 1P and 3P anims, fx and sounds", "Preview", 0, 0, 0, nullptr, "weaponpreview %o" },
        { N, "weaponpreview", "fov_1p", "80", "First-person field of view", nullptr, "Preview", R, 20, 140, nullptr, nullptr },
        { B, "weaponpreview", "fx", "1", "Fx in the weapon preview", nullptr, "Preview", R, 0, 0, nullptr, nullptr },
        { B, "notesounds", "enabled", "1", "Sounds in the preview", "Same as the speaker button in the Preview bar", "Preview", 0, 0, 0, nullptr, "notesounds %o" },
        { N, "notesounds", "volume", "1", "Sound volume", "On top of the alias's own volume", "Preview", R, 0, 4, nullptr, nullptr },
        { B, "notefx", "enabled", "1", "Fx in the preview", "Same as the spark button in the Preview bar", "Preview", 0, 0, 0, nullptr, "notefx %o" },
        { B, "xanimpreview", "enabled", "1", "Viewmodel anims without warping", "Also fixes the attached model in Preview Options", "Preview", 0, 0, 0, nullptr, "xanimpreview %o" },
        { T, "weaponpreview", "playeranim", "", "Usermap or mod for 3P anims", "Its gamedata\\playeranim scripts pick the 3P anims first. Empty = stock, then every usermap and mod", "Preview", A | R, 0, 0, nullptr, nullptr },
        { B, "xanimpreview", "attach_anim", "1", "Attached model plays the anim too", "When it has bones the anim moves", "Preview", A | R, 0, 0, nullptr, nullptr },
        { B, "notesounds", "gdt", "1", "Sounds of the GDT notes", nullptr, "Preview", A | R, 0, 0, nullptr, nullptr },
        { B, "notesounds", "exported", "1", "Sounds of the exported notes", "The sndnt#<alias> notetracks in the anim file", "Preview", A | R, 0, 0, nullptr, nullptr },
        { B, "preview", "fast_convert", "1", "Fast model convert", "Faces are sorted once per material and LOD, same output", "Preview", A, 0, 0, nullptr, "convert %v" },
        { B, "preview", "fast_reorder", "1", "Fast vertex order", "Same output", "Preview", A, 0, 0, nullptr, "reorder %v" },
        { B, "open", "lazy_popups", "1", "Completer lists on first use", "Opening an asset does not build every list up front", "Opening assets", 0, 0, 0, nullptr, "open %o" },
        { B, "open", "fast_swap", "1", "Fast property grid swap", nullptr, "Opening assets", 0, 0, 0, nullptr, "open swap %o" },
        { B, "open", "thumb_cache", "1", "Keep decoded thumbnails", nullptr, "Opening assets", 0, 0, 0, nullptr, "open thumbs %o" },
        { I, "open", "thumb_cache_mb", "128", "Memory for thumbnails (MB)", nullptr, "Opening assets", A | R, 16, 2048, nullptr, nullptr },
        { B, "deffiles", "override", "1", "APE+ weapon and camo layouts", "The .awi files of plugins\\APEPlus\\deffiles in place of the installed ones. An open tab keeps its layout until reopened", "Files and reloads", 0, 0, 0, nullptr, "awi %o" },
        { T, "images", "extra_formats", "jpg,jpeg", "Extra image formats", "Beyond TIFF, PNG and EXR, comma separated. The linker converts jpg, others are unchecked", "Files and reloads", R, 0, 0, nullptr, nullptr },
        { B, "reload", "batch", "1", "Batch big reloads", "New GDT files update the completer lists once at the end", "Files and reloads", 0, 0, 0, nullptr, "reload %o" },
        { I, "commit", "scan_min_s", "10", "Seconds between rescans", "Only when the folder cannot be watched, 0 = never skip", "Files and reloads", A, 0, 3600, nullptr, "commit min %v" },
        { B, "commit", "fast_rescan", "1", "Rescan only folders with GDTs", nullptr, "Files and reloads", A | R, 0, 0, nullptr, nullptr },
        { B, "commit", "gdt_only", "1", "Only GDT files count as a change", nullptr, "Files and reloads", A | R, 0, 0, nullptr, nullptr },
        { T, "commit", "ignore_dirs", "radiant,bin,gdtdb,share", "Folders whose changes do not count", "Top-level folders, comma separated", "Files and reloads", A | R, 0, 0, nullptr, nullptr },
        { C, "startup", "techset_search_cache", "1", "Techset search cache at startup", nullptr, "Files and reloads", A | R, 0, 0, kOnVerifyOff, nullptr },
        { B, "colorpicker", "extras", "1", "Color picker extras", "Hex, 0-1 floats, Kelvin and copy buttons in Select Color", "Color picker, log and crash guard", R, 0, 0, nullptr, nullptr },
        { B, "actionlog", "enabled", "0", "Show the action log", "Same as \"Log actions\" in the Output pane", "Color picker, log and crash guard", 0, 0, 0, nullptr, "actionlog %v" },
        { B, "actionlog", "in_reports", "1", "Actions in problem reports", "Keeps the last 15 minutes for \"Report a problem...\"", "Color picker, log and crash guard", 0, 0, 0, nullptr, "actionlog reports %v" },
        { I, "actionlog", "max_lines", "2000", "Action log entries kept", nullptr, "Color picker, log and crash guard", A | R, 100, 100000, nullptr, nullptr },
        { C, "crashguard", "asserts", "ask", "When APE fails a check", "APE's own box closes APE whichever button is pressed", "Color picker, log and crash guard", 0, 0, 0, "ask=Ask, APE can stay open|continue=Log it and go on|ape=APE's own box", "crashguard %v" },
        { B, "crashguard", "slerp", "1", "Repair broken preview rotations", nullptr, "Color picker, log and crash guard", A, 0, 0, nullptr, "crashguard slerp %o" },
        { C, "discord", "mode", "tool", "Discord presence", nullptr, "Discord", 0, 0, 0, "off=Off|tool=Which tool is open|detail=Also the map, asset or build step", "discord %v" },
    };
}

void Register() { settingstable::Register(kList); }

int Changed(const char* section, const char* key, const char* value, const char* (*command)(const char*))
{
    return settingstable::Changed(kList, section, key, value, command);
}
}
