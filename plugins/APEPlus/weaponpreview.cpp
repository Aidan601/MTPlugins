// Weapon preview, see weaponpreview.h. APE previews nothing for a weapon: the scene is built through APE's own xanim
// preview (preview Model, Attach Model and tags answered for the weapon), then anims are swapped with SetAnim.
#include "modtools_plugin.hpp"
#include "weaponpreview.h"
#include "assetlist.h"
#include "playeranim.h"
#include "notefx.h"
#include "notesounds.h"
#include "fxlights.h"
#include "fxplayer.h"
#include "playspeed.h"
#include "previewbar.h"
#include "previewfix.h"
#include "camopreview.h"
#include "gameframe.h"
#include "previewinfo.h"
#include "recoil.h"
#include "texstream.h"
#include "xanimbin.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <regex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

namespace ba::weaponpreview
{
static bool RedrawPreview();
namespace
{
    // IDA addresses (base 0x140000000), rebased through ApeAddress
    const uintptr_t kDispatch = 0x140131EA0;   // (apePreviewWidget*, asset record*): picks the preview by the asset's type
    const uintptr_t kRawGet = 0x14012D3F0;     // apeGfxGdtEntry vtable[1]: (entry, std::string* out, const std::string* key)
    const uintptr_t kAssign = 0x140050060;     // std::string::assign(const char*, size_t) with APE's allocator
    const uintptr_t kIntern = 0x14005FBC0;     // (uint64_t* out, const char*): the interned name handle
    const uintptr_t kTypeIndex = 0x14007CBC0;  // (asset db, const uint64_t* type handle) -> type index, -1 unknown
    const uintptr_t kField = 0x140062190;      // (record, const char** out, const char* key): the value, "" when unset
    const uintptr_t kLookup = 0x14007B690;     // (asset db, const uint64_t* name handle, int type, char 0) -> record or null
    const uintptr_t kDb = 0x14118D298;         // the asset db (pointer)
    const uintptr_t kOpts = 0x14118D620;       // previewWindowOpts (pointer)
    const uintptr_t kGfxThread = 0x14118D630;  // HANDLE: the thread that starts the renderer
    const uintptr_t kGfxFailed = 0x14118D62B;  // byte: the renderer did not start, previews stay off
    const uintptr_t kLength = 0x1406328D0;     // (entries) -> float: the longest anim of the preview entries in seconds
    const uintptr_t kSetAnim = 0x14047EA90;    // (holder, const std::string& anim name, int mode)
    const uintptr_t kViewOf = 0x140338A60;     // (camera, view out, float fov): origin, axes, +48 tan of the half height, +52 of the half width
    const uintptr_t kClockCall = 0x14012A197;  // frame function: call [clock], the msvcr110 import the play time runs on
    const uintptr_t kFrameModel = 0x14012C120; // (apePreviewWidget*): fits the camera to the preview model's sphere, keeping its angles
    const uintptr_t kAttach = 0x140632170;     // (entries, parent entry, model, parent tag, child tag): attach a model to a preview entry

    const size_t kRecName = 16, kRecType = 32;        // asset record: char* name, int type index
    const size_t kEntryRecord = 8;                    // apeGfxGdtEntry: the record
    const size_t kOptsCamOrigin = 24, kOptsCamAngles = 36;   // camera at opts +16: origin +8, angles (pitch down negative, yaw, roll) +20
    const size_t kOptsTime = 0xB528, kOptsPaused = 0xB530, kOptsClock = 0xB534;
    const uintptr_t kClearSkeleton = 0x1401463E5, kClearFrameNumber = 0x14012A70F;   // calls of the depth clear after the scene
    const size_t kEntries = 2440, kEntryStride = 1336, kEntryEnabled = 776, kEntryInUse = 777, kEntryHolder = 792;
    const size_t kInstAnim = 104;
    const size_t kEntryAnimNames = 1080, kEntryAnimIndex = 1304;   // std::string[], int: the entry's anim names, the play time's length comes from these

    struct MsvcStr
    {
        union { char buf[16]; const char* ptr; };
        size_t size, cap;
    };
    MsvcStr Str(const char* s)
    {
        MsvcStr m; memset(&m, 0, sizeof m);
        m.size = strlen(s);
        if (m.size < 16) { memcpy(m.buf, s, m.size); m.cap = 15; } else { m.ptr = s; m.cap = m.size; }
        return m;
    }
    std::string ReadStr(const void* s)
    {
        const uint8_t* p = static_cast<const uint8_t*>(s);
        const size_t size = *reinterpret_cast<const size_t*>(p + 16), cap = *reinterpret_cast<const size_t*>(p + 24);
        const char* c = cap >= 16 ? *reinterpret_cast<const char* const*>(p) : reinterpret_cast<const char*>(p);
        return size < 4096 ? std::string(c, size) : std::string();
    }

    using DispatchFn = void (*)(void* widget, uint8_t* record);
    using RawGetFn = void* (*)(uint8_t* entry, void* out, const void* key);
    using AssignFn = void* (*)(void* str, const char* s, size_t n);
    using InternFn = uint64_t* (*)(uint64_t* out, const char* s);
    using TypeIndexFn = int (*)(void* db, const uint64_t* type);
    using FieldFn = const char** (*)(uint8_t* record, const char** out, const char* key);
    using LookupFn = uint8_t* (*)(void* db, const uint64_t* name, int type, char flag);
    using LengthFn = float (*)(uint8_t* entries);
    using SetAnimFn = void* (*)(void* holder, const MsvcStr* name, unsigned mode);
    using ClockFn = long (*)();
    using ViewOfFn = void* (*)(int* cam, float* out, float fov);
    using AttachFn = char (*)(uint8_t* entries, uint8_t* parent, const void* model, const void* ptag, const void* ctag);

    DispatchFn g_origDispatch = nullptr;
    RawGetFn g_origRawGet = nullptr;
    AssignFn g_assign = nullptr;
    InternFn g_intern = nullptr;
    TypeIndexFn g_typeIndex = nullptr;
    FieldFn g_field = nullptr;
    LookupFn g_lookup = nullptr;
    LengthFn g_length = nullptr;
    SetAnimFn g_setAnim = nullptr;
    ClockFn g_clock = nullptr;
    ViewOfFn g_origViewOf = nullptr;
    AttachFn g_attach = nullptr;
    bool g_fxOn = true;                  // [weaponpreview] fx
    unsigned long long (*g_winId)(void* widget) = nullptr;   // QWidget::effectiveWinId
    void** g_db = nullptr;
    uint8_t** g_opts = nullptr;
    HANDLE* g_gfxThread = nullptr;
    const uint8_t* g_gfxFailed = nullptr;
    bool g_ready = false;
    bool g_on = true;                    // [weaponpreview] enabled

    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }
    void Say(const std::string& text)
    {
        rp::Log("weaponpreview: %s", text.c_str());
        if (rp::Ape()) rp::Ape()->Print(rp::self, ("Weapon preview: " + text).c_str());
    }

    // ---- the asset db (SEH: APE's memory) ----
    bool InternSafe(const char* s, uint64_t& h)
    {
        __try { h = 0; g_intern(&h, s); return h != 0; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    int TypeIndex(const char* type)
    {
        uint64_t h = 0;
        if (!InternSafe(type, h)) return -1;
        __try { return g_typeIndex(*g_db, &h); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    uint8_t* LookupSafe(const uint64_t* h, int type)
    {
        __try { return g_lookup(*g_db, h, type, 0); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    uint8_t* Find(const std::string& name, int type)
    {
        uint64_t h = 0;
        if (name.empty() || type < 0 || !InternSafe(name.c_str(), h)) return nullptr;
        return LookupSafe(&h, type);
    }
    const char* FieldSafe(uint8_t* rec, const char* key)
    {
        __try { const char* v = nullptr; g_field(rec, &v, key); return v; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    std::string Field(uint8_t* rec, const char* key)
    {
        const char* v = rec ? FieldSafe(rec, key) : nullptr;
        return v ? std::string(v) : std::string();
    }
    int RecType(uint8_t* rec)
    {
        __try { return *reinterpret_cast<int*>(rec + kRecType); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
    }
    const char* RecNamePtr(uint8_t* rec)
    {
        __try { return *reinterpret_cast<const char**>(rec + kRecName); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    std::string RecName(uint8_t* rec) { const char* n = RecNamePtr(rec); return n ? std::string(n) : std::string(); }

    std::string Lower(std::string s) { for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }

    // ---- settings ----
    struct Settings
    {
        std::string arms = "c_t7_mp_warrior_viewarms1";
        std::string body = "c_t7_mp_warrior_fb1";
        bool grip = true;                    // the 3P left hand on the weapon's grip
    } g_set;
    const std::string kTpIdle = "pb_rifle_endgame_3rdplace_idle";   // when a Player Anim Type has no idle

    // ---- the selected weapon ----
    const char* const kWeaponTypes[] = {"bulletweapon", "projectileweapon", "dualwieldweapon", "dualwieldprojectileweapon",
                                        "grenadeweapon", "meleeweapon", "gasweapon", "cybercomweapon"};
    const int kWeaponTypeCount = int(sizeof kWeaponTypes / sizeof *kWeaponTypes);
    int g_types[kWeaponTypeCount] = {-2, -2, -2, -2, -2, -2, -2, -2};
    unsigned g_dispatches = 0;
    int g_lastType = -9;
    std::string g_dispLog;
    int g_xanimType = -2;
    uint8_t* g_weapon = nullptr;         // the weapon record, null when the selection is no weapon
    std::string g_weaponName, g_weaponType;
    void* g_widget = nullptr;            // apePreviewWidget, from the dispatch
    bool g_firstPerson = true;
    bool g_ads = false;
    bool g_tpAimed = false;              // 3P: the scene plays the ADS idle (set once the aim-in blend is done)
    bool g_tpSwitch = false;             // 3P: the aim-in blend finished, Tick switches the scene to the ADS idle
    float g_adsFrac = 0;                 // the aim fraction, 0 hip to 1 aimed
    float g_adsUpWeight = 0;             // ADS Up's weight, ADS Down has the rest
    ULONGLONG g_adsTick = 0;
    bool g_adsSet = false;

    // ---- the scene: the xanim record whose fields are answered for the weapon ----
    uint8_t* g_overRecord = nullptr;
    std::vector<std::pair<std::string, std::string>> g_over;
    bool g_inBuild = false;
    unsigned g_overHits = 0;
    // ---- a camo asset's view: the gun alone at rest, no anims, sounds or fx ----
    bool g_still = false;
    bool g_stillWorld = false;           // the World Gun in place of the View Gun
    std::string g_stillGun;              // its model, "" when there is none to show
    ULONGLONG g_stillDraw = 0;           // a paused preview is drawn until then
    int g_stillFit = 0;                  // frames left until the parts are placed and the whole gun is measured, -1 done
    bool g_stillFrame = false;           // the camera is fitted to it then
    float g_stillSphere[4] = {};         // its center and radius
    void (*g_frameModel)(void* widget) = nullptr;   // the preview's Frame button
    std::string g_camoUser;              // the weapon a camo asset is shown on (CamoUserLabel)
    std::unordered_map<std::string, std::vector<std::string>> g_stillPick;   // the attachments picked for each of those
    std::string g_sceneAnim;             // the anim on the preview Model now
    bool g_sceneFirstPerson = true;
    uint8_t* g_camWeapon = nullptr;      // the weapon and view the camera was last placed for
    bool g_camFirstPerson = true;
    std::string g_status;
    bool g_statusProblem = false;        // the status is a message, it stays until another action plays
    std::string g_trace;                 // "weaponpreview trace": the last switches and step ends
    float LengthSafe(uint8_t* e);

    uint8_t* EntryRecord(uint8_t* entry)
    {
        __try { return *reinterpret_cast<uint8_t**>(entry + kEntryRecord); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }

    void* hk_RawGet(uint8_t* entry, void* out, const void* key)
    {
        if (g_overRecord && entry && out && key && EntryRecord(entry) == g_overRecord)
        {
            const std::string k = ReadStr(key);
            for (const auto& o : g_over)
                if (!_stricmp(o.first.c_str(), k.c_str()))
                {
                    uint8_t* s = static_cast<uint8_t*>(out);
                    memset(s, 0, 32);
                    *reinterpret_cast<size_t*>(s + 24) = 15;
                    g_assign(out, o.second.c_str(), o.second.size());
                    ++g_overHits;
                    return out;
                }
        }
        return g_origRawGet(entry, out, key);
    }

    uint8_t* Entries() { return g_opts && *g_opts ? *g_opts + kEntries : nullptr; }

    void SetCamera(bool firstPerson)
    {
        uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o) return;
        float* org = reinterpret_cast<float*>(o + kOptsCamOrigin);
        float* ang = reinterpret_cast<float*>(o + kOptsCamAngles);
        if (firstPerson) { org[0] = 0; org[1] = 0; org[2] = 0; ang[0] = 0; ang[1] = 0; ang[2] = 0; }
        else { org[0] = 110; org[1] = 40; org[2] = 62; ang[0] = -10.5f; ang[1] = 200.0f; ang[2] = 0; }
    }

    // the camera is where Reset camera puts it: the view is the player's
    bool AtEye()
    {
        const uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o) return false;
        const float* org = reinterpret_cast<const float*>(o + kOptsCamOrigin);
        const float* ang = reinterpret_cast<const float*>(o + kOptsCamAngles);
        for (int i = 0; i < 3; ++i) if (std::fabs(org[i]) > 0.001f || std::fabs(ang[i]) > 0.001f) return false;
        return true;
    }

    // the player's own view: the game's FOV, the anim's camera and the frame belong to it alone
    bool g_broken = false;               // an exception turned the weapon preview off
    bool GameView() { return g_weapon && !g_broken && !g_still && !g_sceneAnim.empty() && g_sceneFirstPerson && AtEye(); }

    // APE poses a model again only when its anim or its play position changes, so the first pose after a switch, made before
    // the attached models and the ADS anims are ready, stays in a paused preview. SettleFrame moves the position off and back.
    int g_settle = 0;                    // frames left to draw
    ULONGLONG g_settleEnd = 0;           // no longer waits for a model that does not load
    void ResetTime()
    {
        uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o) return;
        g_settle = 3;
        g_settleEnd = GetTickCount64() + 10000;
        *reinterpret_cast<double*>(o + kOptsTime) = 0.0;
        if (g_clock) *reinterpret_cast<int*>(o + kOptsClock) = int(g_clock());
    }

    void DispatchSafe(void* widget, uint8_t* rec)
    {
        __try { g_origDispatch(widget, rec); }
        __except (EXCEPTION_EXECUTE_HANDLER) { rp::Log("weaponpreview: exception in APE's preview dispatch"); }
    }

    // builds the scene through APE's xanim preview: the anim on the arms (body), the gun on tag_weapon_right
    void DropShells();
    ULONGLONG g_warmShotAt = 0;                // when the built scene loads its flash and shell, 0 = done
    int g_warmFrames = 0;                      // frames that still draw a speck of each shell model, which loads its textures
    void AttachParts(bool fp);
    std::string W(const char* key);
    std::string AnimW(const char* key);
    std::string TagW(const char* key);
    bool LeftHand();
    bool SetEntryName(uint8_t* entry, const char* name, size_t n);
    void AttachMate(bool fp);

    // ---- dual wield: the other half of the selected weapon's pair ----
    struct Mate { std::string name, type; uint8_t* rec = nullptr; } g_mate;
    std::vector<Mate> g_mains;                                  // the weapons that use the selected left hand weapon
    std::unordered_map<std::string, std::string> g_mateChoice;  // left hand weapon -> the main weapon picked for it
    std::vector<std::string> g_mateTold;
    uint8_t* g_mateGun = nullptr;                               // the other half's gun entry
    bool g_fromMate = false;                                    // W() reads the other half
    struct FromMate
    {
        bool was;
        explicit FromMate(bool on) : was(g_fromMate) { g_fromMate = on && g_mate.rec; }
        ~FromMate() { g_fromMate = was; }
    };
    // ---- the melee weapon a gun without Use As Melee swings. ----
    Mate g_knife;
    bool g_fromKnife = false;                                   // W() reads it
    bool g_knifeOn = false, g_sceneKnife = false;               // the running step's scene, the drawn one
    struct FromKnife
    {
        bool was;
        explicit FromKnife(bool on) : was(g_fromKnife) { g_fromKnife = on && g_knife.rec; }
        ~FromKnife() { g_fromKnife = was; }
    };
    // ---- equipped attachments: the attachmentunique assets the game picks for them, of the weapon [0] and its other half [1] ----
    // one per attachment: own is its asset, rec the combined asset that stands in for it, shown is off when an earlier one brings its models
    struct Equipped { std::string name; uint8_t* rec; std::vector<std::string> types; uint8_t* own; bool shown; };
    std::vector<Equipped> g_equipped[2];
    bool IsMateEntry(uint8_t* entry) { return g_mateGun && (entry == g_mateGun || *reinterpret_cast<uint8_t**>(entry + 1312) == g_mateGun); }

    // the hand's tag on the arms or the body, and the gun's own root bone there
    std::string HandTag(bool fp)
    {
        const bool left = LeftHand();
        const std::string tag = fp ? TagW("viewmodelTag") : left ? TagW("worldModelTagLeft") : TagW("worldModelTagRight");
        return !tag.empty() ? tag : left ? "tag_weapon_left" : "tag_weapon_right";
    }
    const char* GunRoot(bool fp) { return !fp ? "tag_origin" : LeftHand() ? "tag_weapon_le" : "tag_weapon"; }

    // an attached model without an anim of its own keeps no name: APE times the preview by the longest named entry
    void ClearStillNames()
    {
        uint8_t* e = Entries();
        for (int i = 1; e && i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            uint8_t* inst = entry[kEntryInUse] ? *reinterpret_cast<uint8_t**>(entry + kEntryHolder) : nullptr;
            if (inst && !*reinterpret_cast<void**>(inst + kInstAnim)) SetEntryName(entry, "", 0);
        }
    }

    void LoadTravel(const std::string& anim);
    void AttachKnife();
    bool Build(const std::string& anim)
    {
        if (!g_weapon || !g_widget) return false;
        uint8_t* xr = Find(anim, g_xanimType);
        if (!xr) { g_status = "anim '" + anim + "' is not in gdt.db"; Say(g_status); return false; }
        const bool fp = g_firstPerson;
        if (!fp) LoadTravel(anim);
        FromKnife src(g_knifeOn);
        // 3P holds the World Gun on its World Model Tag, still: the game never plays player anims on a world model
        const std::string gun = W(fp ? "gunModel" : "worldModel");
        g_over = {{"previewModel", fp ? g_set.arms : g_set.body},
                  {"previewAttachModel", gun},
                  {"previewAlignParentTag", HandTag(fp)},
                  {"previewAlignChildTag", GunRoot(fp)}};
        g_overRecord = xr;
        DropShells();
        g_mateGun = nullptr;
        ba::previewfix::SetSideGun(nullptr);
        ba::previewfix::ClearLayers();
        ba::previewfix::SetAttachStill(!fp);
        // APE's scene load moves the camera, a rebuild of the same weapon keeps it
        float cam[2][3] = {};
        if (uint8_t* o = g_opts ? *g_opts : nullptr) { memcpy(cam[0], o + kOptsCamOrigin, 12); memcpy(cam[1], o + kOptsCamAngles, 12); }
        g_inBuild = true;
        DispatchSafe(g_widget, xr);
        g_inBuild = false;
        if (g_knifeOn) ba::previewfix::ClearSide();
        else
        {
            if (!gun.empty()) AttachParts(fp);
            AttachMate(fp);
            if (!fp) AttachKnife();
        }
        g_sceneKnife = g_knifeOn;
        ClearStillNames();
        if (g_camWeapon != g_weapon || g_camFirstPerson != fp) { SetCamera(fp); g_camWeapon = g_weapon; g_camFirstPerson = fp; }
        else if (uint8_t* o = g_opts ? *g_opts : nullptr) { memcpy(o + kOptsCamOrigin, cam[0], 12); memcpy(o + kOptsCamAngles, cam[1], 12); }
        g_sceneAnim = anim;
        g_sceneFirstPerson = fp;
        if (!g_knifeOn) g_warmShotAt = GetTickCount64() + 300;
        ResetTime();
        if (gun.empty()) Say(std::string(fp ? "View Gun (gunModel)" : "World Gun (worldModel)") + " is empty, the preview shows no gun");
        return true;
    }

    bool SetAnimSafe(void* holder, const MsvcStr* s)
    {
        __try { g_setAnim(holder, s, 0); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // the entry's current anim name, which APE's anim length reads
    bool SetEntryName(uint8_t* entry, const char* name, size_t n)
    {
        __try
        {
            const int idx = *reinterpret_cast<int*>(entry + kEntryAnimIndex);
            if (idx < 0 || idx > 5) return false;
            uint8_t* str = entry + kEntryAnimNames + size_t(idx) * 32;
            g_assign(str, name, n);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    double FadeSeconds(const std::string& from, const std::string& to);
    double g_fadeLength = 0, g_fadeTime = 0;   // the 3P crossfade into the scene's anim, seconds
    void EndFade() { g_fadeLength = 0; ba::previewfix::SetFade(1); }

    // the anim on the preview Model and, in 1P, on every attached model that plays one (the view gun)
    bool SwitchAnim(const std::string& anim)
    {
        if (anim == g_sceneAnim && g_sceneFirstPerson == g_firstPerson && g_sceneKnife == g_knifeOn) { ResetTime(); return true; }
        // the gun is built on its idle: APE never animates an attached model whose bones the build's anim leaves alone
        if (const std::string idle = AnimW("idleAnim"); g_sceneKnife && !g_knifeOn && g_firstPerson && idle != anim && Find(idle, g_xanimType) && !Build(idle)) return false;
        uint8_t* e = Entries();
        if (!e || g_sceneKnife != g_knifeOn || g_sceneAnim.empty() || g_sceneFirstPerson != g_firstPerson || !Find(anim, g_xanimType)) return Build(anim);
        if (!g_firstPerson) LoadTravel(anim);
        // before SetAnim, which poses the model in the new anim at once
        if (!g_firstPerson && (g_fadeLength = FadeSeconds(g_sceneAnim, anim)) > 0) { g_fadeTime = 0; ba::previewfix::StartFade(); }
        const MsvcStr s = Str(anim.c_str());
        bool ok = true;
        for (int i = 0; i < 32 && ok; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            uint8_t* inst = entry[kEntryInUse] || i == 0 ? *reinterpret_cast<uint8_t**>(entry + kEntryHolder) : nullptr;
            if (!inst || !entry[kEntryEnabled]) continue;
            if (i > 0 && IsMateEntry(entry)) { SetEntryName(entry, "", 0); continue; }   // previewfix gives it its anim
            if (i > 0 && (!g_firstPerson || !*reinterpret_cast<void**>(inst + kInstAnim))) { SetEntryName(entry, "", 0); continue; }
            ok = SetAnimSafe(entry + kEntryHolder, &s) && SetEntryName(entry, anim.c_str(), anim.size());
        }
        if (!ok) { g_trace += "switch " + anim + ": SetAnim failed, rebuilt; "; return Build(anim); }
        g_sceneAnim = anim;
        ResetTime();
        char b[160]; snprintf(b, sizeof b, "switch %s: length %.3f; ", anim.c_str(), double(LengthSafe(e)));
        g_trace += b;
        return true;
    }

    // ---- fx: materials for the player, the flash on the gun ----
    int g_materialType = -2, g_imageType = -2;
    bool ResolveMaterial(const std::string& material, std::string& image, std::string& type, int& cols, int& rows)
    {
        if (g_materialType == -2) g_materialType = TypeIndex("material");
        if (g_imageType == -2) g_imageType = TypeIndex("image");
        uint8_t* m = Find(material, g_materialType);
        if (!m) return false;
        type = Field(m, "materialType");
        cols = atoi(Field(m, "textureAtlasColumnCount").c_str());
        rows = atoi(Field(m, "textureAtlasRowCount").c_str());
        uint8_t* img = Find(Field(m, "colorMap"), g_imageType);
        image = img ? Field(img, "baseImage") : std::string();
        return !image.empty();
    }

    int g_beamType = -2;
    bool ResolveBeam(const std::string& beam, const char* key, std::string& value)
    {
        if (g_beamType == -2) g_beamType = TypeIndex("beam");
        uint8_t* b = Find(beam, g_beamType);
        if (!b) return false;
        value = Field(b, key);
        return true;
    }

    bool IsShell(uint8_t* entry);
    uint8_t* GunEntry()
    {
        uint8_t* e = Entries();
        if (!e || g_still) return e;
        for (int i = 1; i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            if (entry[kEntryInUse] && entry[kEntryEnabled] && *reinterpret_cast<void**>(entry + kEntryHolder) && *reinterpret_cast<uint8_t**>(entry + 1312) == e && entry != g_mateGun && !IsShell(entry)) return entry;
        }
        return nullptr;
    }

    // the gun, or its first attached part with the tag: a gun of parts has tag_flash on its barrel
    uint8_t* TagEntry(uint8_t* gun, const std::string& tag)
    {
        float x[12];
        uint8_t* e = Entries();
        if (!gun || !e || ba::previewfix::TagWorld(gun, tag.c_str(), x)) return gun;
        for (int i = 1; i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            if (entry[kEntryInUse] && entry[kEntryEnabled] && *reinterpret_cast<void**>(entry + kEntryHolder) && *reinterpret_cast<uint8_t**>(entry + 1312) == gun
                && !IsShell(entry) && ba::previewfix::TagWorld(entry, tag.c_str(), x)) return entry;
        }
        return gun;
    }

    std::string g_flashTag, g_brassTag;      // what the last anchors came from (status)

    // a tag of the gun or its parts as the anim poses it, a left hand gun's tags end in _le
    bool GunTagWorld(uint8_t* gun, const std::string& tag, float* out)
    {
        auto at = [&](const std::string& t) { uint8_t* e = TagEntry(gun, t); return ba::previewfix::AnimTagWorld(e, t.c_str(), out) || ba::previewfix::TagWorld(e, t.c_str(), out); };
        return (LeftHand() && at(tag + "_le")) || at(tag);
    }

    // where the gun is
    bool GunWorld(float* out)
    {
        uint8_t* gun = GunEntry();
        if (!gun) return false;
        for (const char* tag : {"tag_flash", "tag_weapon", "tag_origin"}) if (GunTagWorld(gun, tag, out)) return true;
        return false;
    }

    // tag_flash of the gun plus the weapon's flash offset (forward, right, up)
    bool FlashAnchor(ba::fxplayer::Xform& x, bool mate = false)
    {
        FromMate src(mate);
        uint8_t* gun = mate ? g_mateGun : GunEntry();
        if (!gun) { g_flashTag = "no gun entry"; return false; }
        g_flashTag = "tag_flash";
        if (!GunTagWorld(gun, "tag_flash", x.o))
        {
            g_flashTag = "tag_origin (no tag_flash)";
            if (!ba::previewfix::TagWorld(gun, "tag_origin", x.o) && !GunTagWorld(gun, "tag_weapon", x.o)) { g_flashTag = "none"; return false; }
        }
        const char* p = g_sceneFirstPerson ? "view" : "world";
        const float f = float(atof(W((std::string(p) + "FlashOffsetF").c_str()).c_str()));
        const float r = float(atof(W((std::string(p) + "FlashOffsetR").c_str()).c_str()));
        const float u = float(atof(W((std::string(p) + "FlashOffsetU").c_str()).c_str()));
        for (int j = 0; j < 3; ++j) x.o[j] += f * x.a[j] - r * x.a[3 + j] + u * x.a[6 + j];
        return true;
    }

    // fx anchors: 0 flash and 1 brass of the selected weapon, 2 and 3 of the other half
    void Flash(bool mate = false)
    {
        FromMate src(mate);
        if (!g_fxOn || !ba::notefx::On() || !g_weapon) return;
        const std::string path = W(g_sceneFirstPerson ? "viewFlashEffect" : "worldFlashEffect");
        if (path.empty()) return;
        ba::fxplayer::Xform x{};
        const int anchor = mate ? 2 : 0;
        if (FlashAnchor(x, mate)) ba::fxplayer::SetAnchor(anchor, x);
        ba::fxplayer::Play(path, anchor);
    }

    // tag_brass of the gun, moved by the weapon's shell eject offset (forward, right, up) and turned by its rotation
    bool BrassAnchor(ba::fxplayer::Xform& x, bool mate = false)
    {
        FromMate src(mate);
        uint8_t* gun = mate ? g_mateGun : GunEntry();
        if (!gun) return false;
        g_brassTag = "tag_brass";
        if (!GunTagWorld(gun, "tag_brass", x.o)) { g_brassTag = "none (no tag_brass)"; return false; }
        const std::string p = g_sceneFirstPerson ? "viewShellEject" : "worldShellEject";
        auto num = [&](const char* k) { return float(atof(W((p + k).c_str()).c_str())); };
        const float f = num("OffsetF"), r = num("OffsetR"), u = num("OffsetU");
        for (int j = 0; j < 3; ++j) x.o[j] += f * x.a[j] - r * x.a[3 + j] + u * x.a[6 + j];
        const float pitch = num("RotationP"), yaw = num("RotationY"), roll = num("RotationR");
        if (pitch || yaw || roll)
        {
            const float d = 0.017453292f;
            const float sp = sinf(pitch * d), cp = cosf(pitch * d), sy = sinf(yaw * d), cy = cosf(yaw * d), sr = sinf(roll * d), cr = cosf(roll * d);
            const float m[9] = {cp * cy, cp * sy, -sp, sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, sr * cp, cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp};
            float a[9];
            for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) a[i * 3 + j] = m[i * 3] * x.a[j] + m[i * 3 + 1] * x.a[3 + j] + m[i * 3 + 2] * x.a[6 + j];
            memcpy(x.a, a, sizeof a);
        }
        return true;
    }

    // Optic 1 gives way to its ADS model once the gun is aimed
    struct Optic { uint8_t* hip; uint8_t* ads; };
    std::vector<Optic> g_optics;

    // ---- shell models: preview entries APE draws, placed by previewfix where the fx player's model particles are ----
    struct Shell { uint8_t* entry = nullptr; std::string model; bool used = false; };
    std::vector<Shell> g_shells;
    const int kShellsPerModel = 8;

    // the magazine of a 3P reload: on the gun, in the left hand, on the floor.
    struct Clip
    {
        std::vector<uint8_t*> gun;                 // what the gun shows of it
        uint8_t* hand = nullptr;
        uint8_t* fallen = nullptr;
        float half[3] = {1, 1, 1}, mid[3] = {};    // the model's box
        std::vector<std::pair<double, char>> notes;   // the anim's: seconds, d(rop) a(ttach) r(emove from the hand)
        bool dropped = false;                      // by the running step
        float at[3] = {}, axis[9] = {}, speed = 0; // the fallen one: middle of the box, axes, speed down
    };
    Clip g_clip;
    uint8_t* g_handKnife = nullptr;            // 3P: the melee weapon in the left hand, shown while its swipe plays

    bool IsShell(uint8_t* entry)
    {
        if (entry && (entry == g_clip.hand || entry == g_clip.fallen || entry == g_handKnife)) return true;
        for (const Shell& sh : g_shells) if (sh.entry == entry) return true;
        return false;
    }

    // APE's reset frees only enabled entries, so a hidden shell is enabled again before any reset. APE itself never
    // leaves a model on a disabled entry, so every such entry is one of ours (also from an earlier load of the plugin).
    void DropShells()
    {
        uint8_t* e = Entries();
        for (int i = 1; e && i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            if (entry[kEntryInUse] && !entry[kEntryEnabled] && *reinterpret_cast<void**>(entry + kEntryHolder)) entry[kEntryEnabled] = 1;
        }
        g_shells.clear();
        g_warmShotAt = 0; g_warmFrames = 0;
        g_clip = Clip{};
        g_handKnife = nullptr;
        g_optics.clear();
        ba::previewfix::ClearFree();
        ba::previewfix::ClearSlots();
    }

    char AttachToSafe(uint8_t* e, uint8_t* parent, const MsvcStr* m, const MsvcStr* pt, const MsvcStr* ct)
    {
        __try { return g_attach(e, parent, m, pt, ct); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    // attaches a model to the preview model, or to `parent`, and returns its entry: the one whose model holder changed to
    // a model of this name (APE+ may free stale slots first)
    uint8_t* AttachNew(const std::string& model, const std::string& parentTag, const std::string& childTag, uint8_t* parent = nullptr)
    {
        uint8_t* e = Entries();
        if (!e || !g_attach) return nullptr;
        const MsvcStr m = Str(model.c_str()), pt = Str(parentTag.c_str()), ct = Str(childTag.c_str());
        void* before[32];
        for (int i = 0; i < 32; ++i) before[i] = *reinterpret_cast<void**>(e + size_t(i) * kEntryStride + kEntryHolder);
        AttachToSafe(e, parent ? parent : e, &m, &pt, &ct);
        for (int i = 1; i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            void* h = *reinterpret_cast<void**>(entry + kEntryHolder);
            if (h && h != before[i] && entry[kEntryInUse] && !_stricmp(reinterpret_cast<const char*>(entry + 8), model.c_str())) return entry;
        }
        return nullptr;
    }

    std::vector<std::string> TagList(const std::string& text)
    {
        std::vector<std::string> tags(1);
        for (size_t i = 0; i < text.size(); ++i)
        {
            const bool esc = text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == 'r' || text[i + 1] == 'n');   // gdt.db keeps the line breaks escaped
            if (!esc && static_cast<unsigned char>(text[i]) > ' ') { tags.back() += char(tolower(static_cast<unsigned char>(text[i]))); continue; }
            i += esc;
            if (!tags.back().empty()) tags.emplace_back();
        }
        if (tags.back().empty()) tags.pop_back();
        return tags;
    }

    std::string ExportPath(const std::string& file, const char* dir);

    // the magazine models a 3P reload needs next to the one on the gun, hidden until its notes ask for them
    void AttachClip(const std::string& model)
    {
        uint8_t* rec = model.empty() ? nullptr : Find(model, TypeIndex("xmodel"));
        if (!rec) return;
        g_clip.hand = AttachNew(model, "tag_weapon_left", "");
        if (g_clip.hand) g_clip.hand[kEntryEnabled] = 0;
        g_clip.fallen = AttachNew(model, "clear", "");
        if (g_clip.fallen) g_clip.fallen[kEntryEnabled] = 0;
        float lo[3], hi[3];
        std::string why;
        if (!ba::xanimbin::ModelBox(ExportPath(Field(rec, "filename"), "model_export"), lo, hi, why)) return;
        for (int c = 0; c < 3; ++c) { g_clip.half[c] = (hi[c] - lo[c]) / 2; g_clip.mid[c] = (hi[c] + lo[c]) / 2; }
    }

    // the weapon's attachment slots (Optic 1, Optic 1 ADS, Optic 2, Ironsights, Clip), the models of the equipped attachments
    // and the Hide Tags on its gun.
    void AttachParts(bool fp)
    {
        uint8_t* gun = g_fromMate ? g_mateGun : GunEntry();
        if (!gun || !g_attach) return;
        const std::vector<std::string> gunTags = LeftHand() ? std::vector<std::string>{"tag_weapon_le", "tag_weapon"} : std::vector<std::string>{"tag_weapon"};
        const std::string idle = fp ? AnimW("idleAnim") : std::string();
        // slot 1 is a hip model, 2 its ADS twin, 3 and up are always drawn
        auto attach = [&](int slot, const std::string& model, std::string tag, const float (&off)[6]) -> uint8_t*
        {
            // APE would draw its placeholder, a wall in first person
            if (!Find(model, TypeIndex("xmodel")))
            {
                static std::vector<std::string> told;
                if (std::find(told.begin(), told.end(), model) == told.end()) { told.push_back(model); Say("the attachment model '" + model + "' is not in gdt.db, it is left out"); }
                return nullptr;
            }
            for (char c : tag) if (static_cast<unsigned char>(c) <= ' ') { tag.clear(); break; }
            uint8_t* entry = AttachNew(model, tag, "", gun);
            if (entry) ba::previewfix::SetSlot(entry, slot, off, gunTags, idle);
            else Say("the preview could not attach " + model);
            return entry;
        };
        auto slots = [&](auto&& field, bool noOptic, bool noClip, uint8_t* override)
        {
            const std::string base = fp ? "attachViewModel" : "attachWorldModel";
            uint8_t* slot[6] = {};
            for (int n = 1; n <= 5; ++n)
            {
                const std::string i = std::to_string(n), model = field(base + i);
                if (model.empty() || (noOptic && n <= 2) || (noClip && n == 5)) continue;
                float off[6]; int k = 0;
                for (const char* f : {"OffsetX", "OffsetY", "OffsetZ", "OffsetPitch", "OffsetYaw", "OffsetRoll"}) off[k++] = float(atof(field(base + f + i).c_str()));
                if (n == 1 && override)
                    for (int a = 0; a < 3; ++a) off[a] = float(atof(Field(override, (std::string(fp ? "viewModel" : "worldModel") + "OffsetBaseAttachment" + char('X' + a)).c_str()).c_str()));
                slot[n] = attach(n, model, field(base + "Tag" + i), off);
            }
            if (slot[2]) { slot[2][kEntryEnabled] = 0; g_optics.push_back(Optic{slot[1], slot[2]}); }
            return slot[5];
        };
        const bool clip = !fp && !g_still && !LeftHand();   // the game moves the magazine of the right hand's gun alone
        std::vector<Equipped> equipped;
        for (const Equipped& e : g_equipped[g_fromMate]) if (e.shown) equipped.push_back(e);
        auto flagged = [&](const char* key) -> uint8_t* { for (const Equipped& e : equipped) if (Field(e.rec, key) == "1") return e.rec; return nullptr; };
        uint8_t* const mag = slots([](const std::string& key) { return W(key.c_str()); }, flagged("disableBaseWeaponAttachment"), flagged("disableBaseWeaponClip"), flagged("overrideBaseWeaponAttachmentOffsets"));
        for (const Equipped& e : equipped) slots([&](const std::string& key) { return Field(e.rec, key.c_str()); }, false, false, nullptr);
        for (const Equipped& e : equipped)
            for (int set = 0; set < 2; ++set)
            {
                const std::string prefix = "attachment" + std::to_string(set) + "_", base = prefix + (fp ? "ViewModel" : "WorldModel");
                const std::string type = Field(e.rec, (prefix + "ModelAssociation").c_str());
                for (int m = 0; m < 2 && !type.empty() && type != "none"; ++m)
                {
                    const std::string i = "_model" + std::to_string(m);
                    const std::string hip = Field(e.rec, (base + i).c_str()), ads = fp ? Field(e.rec, (base + "ADS" + i).c_str()) : std::string();
                    const std::string tag = Field(e.rec, (base + "Tag" + i).c_str());
                    float off[6]; int k = 0;
                    for (const char* f : {"OffsetX", "OffsetY", "OffsetZ", "OffsetPitch", "OffsetYaw", "OffsetRoll"}) off[k++] = float(atof(Field(e.rec, (base + f + i).c_str()).c_str()));
                    uint8_t* a = hip.empty() ? nullptr : attach(ads.empty() ? 3 : 1, hip, tag, off);
                    uint8_t* b = ads.empty() ? nullptr : attach(2, ads, tag, off);
                    if (b) { b[kEntryEnabled] = 0; g_optics.push_back(Optic{a, b}); }
                    if (a && clip && Field(e.rec, "disableBaseWeaponClip") == "1") g_clip.gun.push_back(a);
                }
            }
        if (clip)
        {
            if (mag) g_clip.gun.push_back(mag);
            uint8_t* own = flagged("disableBaseWeaponClip");
            AttachClip(own ? Field(own, "attachWorldModel5") : W("attachWorldModel5"));
        }
        // a Hide Tag of the weapon itself holds only when every equipped attachment hides it too
        std::vector<std::string> tags, own = TagList(Field(g_fromMate ? g_mate.rec : g_weapon, "hideTags"));
        if (equipped.empty()) own = TagList(W("hideTags"));
        for (const Equipped& e : equipped)
        {
            const std::vector<std::string> theirs = TagList(Field(e.rec, "hideTags"));
            own.erase(std::remove_if(own.begin(), own.end(), [&](const std::string& t) { return std::find(theirs.begin(), theirs.end(), t) == theirs.end(); }), own.end());
            tags.insert(tags.end(), theirs.begin(), theirs.end());
        }
        tags.insert(tags.end(), own.begin(), own.end());
        ba::previewfix::SetHiddenTags(gun, tags);
    }

    // the game swaps the models at 90 % of the aim (cg_opticAttachmentViewmodelSwitch)
    void SyncOptics()
    {
        const bool aimed = !g_still && g_sceneFirstPerson && (g_adsFrac >= 0.9f || (g_ads && W("adsUpAnim").empty()));
        for (Optic& o : g_optics)
        {
            if (o.hip) o.hip[kEntryEnabled] = aimed ? 0 : 1;
            o.ads[kEntryEnabled] = aimed ? 1 : 0;
        }
    }

    // the other half's gun with its attachments, in its own hand
    void AttachMate(bool fp)
    {
        if (!g_mate.rec) return;
        FromMate src(true);
        const std::string model = W(fp ? "gunModel" : "worldModel");
        if (model.empty()) { Say(g_mate.name + ": " + (fp ? "View Gun (gunModel)" : "World Gun (worldModel)") + " is empty, that hand shows no gun"); return; }
        g_mateGun = AttachNew(model, HandTag(fp), GunRoot(fp));
        if (!g_mateGun) { Say("the preview could not attach " + model + " of " + g_mate.name); return; }
        AttachParts(fp);
        if (fp) ba::previewfix::SetSideGun(g_mateGun);
    }

    void EnsureShells(const std::string& model)
    {
        if (!Entries() || !g_attach) return;
        int have = 0;
        for (const Shell& sh : g_shells) have += sh.model == model;
        for (; have < kShellsPerModel; ++have)
        {
            uint8_t* got = AttachNew(model, "clear", "");
            if (!got) { Say("no free preview slot for the shell model " + model); return; }
            got[kEntryEnabled] = 0;
            g_shells.push_back(Shell{got, model, false});
        }
    }

    std::string EjectEffect(bool last) { return W(g_sceneFirstPerson ? last ? "viewLastShotEjectEffect" : "viewShellEjectEffect" : last ? "worldLastShotEjectEffect" : "worldShellEjectEffect"); }

    // the flash and the shells of a new scene load before its first shot.
    void WarmShot()
    {
        if (!g_warmShotAt || GetTickCount64() < g_warmShotAt) return;
        g_warmShotAt = 0;
        if (!g_fxOn || !ba::notefx::On() || g_sceneKnife) return;
        for (int i = 0; i < (g_mate.rec ? 2 : 1); ++i)
        {
            FromMate src(i != 0);
            ba::fxplayer::Preload(W(g_sceneFirstPerson ? "viewFlashEffect" : "worldFlashEffect"));
            for (bool last : {false, true})
            {
                const std::string path = EjectEffect(last);
                ba::fxplayer::Preload(path);
                for (const std::string& m : ba::fxplayer::ModelNames(path)) EnsureShells(m);
            }
        }
        if (!g_shells.empty()) g_warmFrames = 2;
        RedrawPreview();
    }

    bool LastRound(bool mate);
    void Eject(bool mate = false)
    {
        FromMate src(mate);
        if (!g_fxOn || !ba::notefx::On() || !g_weapon) return;
        const std::string path = EjectEffect(LastRound(mate));
        if (path.empty()) return;
        for (const std::string& m : ba::fxplayer::ModelNames(path)) EnsureShells(m);
        ba::fxplayer::Xform x{};
        if (!BrassAnchor(x, mate)) { Say(std::string(g_sceneFirstPerson ? "the View Gun" : "the World Gun") + " has no tag_brass, no shell eject"); return; }
        ba::fxplayer::SetAnchor(mate ? 3 : 1, x);
        ba::fxplayer::Play(path, mate ? 3 : 1);
        g_trace += "step: shell out; ";
    }

    // after a frame: the newest live model particles get a shell entry of their model (older shells have fallen out of
    // view long before their life ends), the rest are hidden
    void PlaceShells()
    {
        if (g_shells.empty()) return;
        for (Shell& sh : g_shells) sh.used = false;
        const std::vector<ba::fxplayer::ModelPart>& parts = ba::fxplayer::Models();
        for (auto it = parts.rbegin(); it != parts.rend(); ++it)
            for (Shell& sh : g_shells)
                if (!sh.used && sh.model == it->model)
                {
                    sh.used = true;
                    sh.entry[kEntryEnabled] = 1;
                    ba::previewfix::SetFree(sh.entry, it->x.o);
                    break;
                }
        float at[12] = {};
        if (g_warmFrames > 0 && parts.empty() && GunWorld(at))
        {
            for (int k = 3; k < 12; ++k) at[k] *= 0.0001f;
            std::vector<std::string> done;
            for (Shell& sh : g_shells)
            {
                if (std::find(done.begin(), done.end(), sh.model) != done.end()) continue;
                done.push_back(sh.model);
                sh.used = true; sh.entry[kEntryEnabled] = 1;
                ba::previewfix::SetFree(sh.entry, at);
            }
        }
        if (g_warmFrames > 0) --g_warmFrames;
        for (Shell& sh : g_shells) if (!sh.used) { sh.entry[kEntryEnabled] = 0; ba::previewfix::SetFree(sh.entry, nullptr); }
    }

    // the magazine notes of a player anim: its Notetracks actions in the gdt, else those of the game's own anims,
    // which the shipped copies come without. An anim that is not listed leaves the magazine on the gun, as pistols do.
    std::vector<std::pair<double, char>> ClipNotes(const std::string& anim)
    {
        std::vector<std::pair<double, char>> out;
        uint8_t* rec = Find(anim, g_xanimType);
        for (int i = 0; rec && i < 50; ++i)
        {
            const std::string n = "customnote" + std::to_string(i), action = Lower(Field(rec, (n + "action").c_str()));
            const char kind = action == "clip drop" ? 'd' : action == "clip attach left" ? 'a' : action == "clip detach left" ? 'r' : 0;
            if (kind) out.emplace_back(atof(Field(rec, (n + "frame").c_str()).c_str()) / 30, kind);
        }
        struct Stock { const char* anim; int drop, attach, detach; };
        static const Stock stock[] = {{"pt_reload_stand_rifle", 1, 13, 28}, {"pt_rifle_stand_reload_partial", 1, 13, 28},
            {"pt_rifle_stand_reload_handleclip", 11, 27, 41}, {"pt_rifle_stand_reload_handleclip_partial", 11, 27, 41},
            {"pt_rifle_stand_reload_rearclip", 17, 37, 56}, {"pt_rifle_stand_reload_rearclip_partial", 17, 37, 56}, {"pt_lmg_stand_reload", 45, 68, 82}};
        const std::string name = Lower(anim.rfind("apeplus_", 0) == 0 ? anim.substr(8) : anim);
        for (const Stock& s : stock)
            if (out.empty() && name == s.anim) out = {{s.drop / 30.0, 'd'}, {s.attach / 30.0, 'a'}, {s.detach / 30.0, 'r'}};
        std::stable_sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
        return out;
    }

    // turns the fallen magazine about a unit axis through its middle
    void TurnClip(const float (&v)[3], float angle)
    {
        const float s = sinf(angle), c = cosf(angle);
        for (int i = 0; i < 3; ++i)
        {
            float* a = g_clip.axis + i * 3;
            const float d = (a[0] * v[0] + a[1] * v[1] + a[2] * v[2]) * (1 - c);
            const float x[3] = {v[1] * a[2] - v[2] * a[1], v[2] * a[0] - v[0] * a[2], v[0] * a[1] - v[1] * a[0]};
            for (int j = 0; j < 3; ++j) a[j] = a[j] * c + x[j] * s + v[j] * d;
        }
    }

    // it falls with the game's gravity, bounces a little and tips over onto its broad side (the game leaves this to its physics)
    void FallClip(float seconds)
    {
        if (!g_clip.fallen || !g_clip.fallen[kEntryEnabled]) return;
        float floor[12] = {};
        if (!ba::previewfix::TagWorld(Entries(), "tag_origin", floor)) floor[2] = 0;
        g_clip.speed += 800 * seconds;
        g_clip.at[2] -= g_clip.speed * seconds;
        auto reach = [] { float r = 0; for (int c = 0; c < 3; ++c) r += g_clip.half[c] * std::fabs(g_clip.axis[c * 3 + 2]); return r; };
        if (g_clip.at[2] <= floor[2] + reach())
        {
            const int thin = int(std::min_element(g_clip.half, g_clip.half + 3) - g_clip.half);
            const float* a = g_clip.axis + thin * 3;
            const float up = a[2] < 0 ? -1.0f : 1.0f, len = std::sqrt(a[0] * a[0] + a[1] * a[1]);
            if (len > 0.001f) TurnClip({a[1] / len * up, -a[0] / len * up, 0}, std::min(atan2f(len, std::fabs(a[2])), 9 * seconds));
            g_clip.at[2] = floor[2] + reach();
            g_clip.speed = g_clip.speed > 80 ? -g_clip.speed * 0.2f : 0;
        }
        float x[12];
        memcpy(x + 3, g_clip.axis, sizeof g_clip.axis);
        for (int j = 0; j < 3; ++j) x[j] = g_clip.at[j] - g_clip.mid[0] * x[3 + j] - g_clip.mid[1] * x[6 + j] - g_clip.mid[2] * x[9 + j];
        ba::previewfix::SetFree(g_clip.fallen, x);
    }

    // once a frame in 3P: the magazine where the notes up to the play time have it
    void ClipFrame()
    {
        static ULONGLONG last = 0;
        const ULONGLONG now = ba::playspeed::Ticks();
        const uint8_t* o = g_opts ? *g_opts : nullptr;
        const float seconds = !o || o[kOptsPaused] || !last ? 0.0f : float(std::min<ULONGLONG>(now - last, 50)) / 1000;
        last = now;
        if (!o || g_sceneFirstPerson || (g_clip.gun.empty() && !g_clip.hand)) return;
        const double time = *reinterpret_cast<const double*>(o + kOptsTime);
        bool hidden = false, held = false;
        for (const auto& [at, kind] : g_clip.notes)
        {
            if (at > time) break;
            hidden = kind != 'r';
            held = kind == 'a' || (held && kind == 'd');
            if (kind != 'd' || g_clip.dropped) continue;
            g_clip.dropped = true;
            float x[12];
            const bool found = std::any_of(g_clip.gun.begin(), g_clip.gun.end(), [&](uint8_t* e) { return ba::previewfix::TagWorld(e, "tag_clip", x); }) || (GunEntry() && ba::previewfix::TagWorld(GunEntry(), "tag_clip", x));
            if (!found || !g_clip.fallen) continue;
            memcpy(g_clip.axis, x + 3, sizeof g_clip.axis);
            for (int j = 0; j < 3; ++j) g_clip.at[j] = x[j] + g_clip.mid[0] * x[3 + j] + g_clip.mid[1] * x[6 + j] + g_clip.mid[2] * x[9 + j];
            g_clip.speed = 0;
            g_clip.fallen[kEntryEnabled] = 1;
            g_trace += "step: magazine dropped; ";
        }
        for (uint8_t* e : g_clip.gun) e[kEntryEnabled] = hidden ? 0 : 1;
        if (g_clip.hand) g_clip.hand[kEntryEnabled] = held ? 1 : 0;
        FallClip(seconds);
    }

    // ---- actions ----
    struct Step
    {
        std::string anim;        // empty: keep the current anim
        bool loop = false;       // loops until the next action
        bool stay = false;       // holds its last frame until the next action
        double hold = 0;         // seconds, ends the step before the anim does (fire rate) or times a step without anim
        double time = 0;         // the state timer the anim is stretched to, 0 = its own speed
        std::string sound;
        bool flash = false;
        bool shot = false;       // plays the gun's fire sounds in place of sound
        bool mate = false;       // the flash and shell are the other half's
        bool both = false;       // the other half fires with it
        bool atEnd = false;      // starts on its last frame
        bool knife = false;      // the hands hold the melee weapon in place of the gun
        bool rechamber = false;  // works the bolt, left out while no shot asks for it
        double eject = -1;       // seconds into it when the shell comes out, below 0 for never
    };
    std::vector<Step> g_steps;
    ULONGLONG g_silentCheck = 0;         // when to tell that an action plays no sound (its fields and its anim's notes are empty)
    std::string g_silentAnim, g_silentAction;
    std::vector<std::string> g_silentTold;
    size_t g_step = 0;
    bool g_stepOn = false, g_atEnd = false, g_clampEnd = false;
    double g_ejectAt = -1;               // the running step's shell, -1 once it is out
    ULONGLONG g_stepStart = 0;
    std::string g_action;

    // the first equipped attachment that sets an anim, a sound or a flash of its own, null for the weapon's
    uint8_t* Overrider(const char* key)
    {
        const std::vector<Equipped>& equipped = g_equipped[g_fromMate];
        if (equipped.empty()) return nullptr;
        const std::string k = key;
        const bool flash = k.rfind("viewFlash", 0) == 0 || k.rfind("worldFlash", 0) == 0;
        const bool anim = k.find("Anim") != std::string::npos || k.rfind("slide_", 0) == 0 || k.rfind("swim", 0) == 0 || k.rfind("cast", 0) == 0;
        if (!flash && !anim && k.find("Sound") == std::string::npos) return nullptr;
        if (k == "playerAnimType" || k == "sharedWeaponSounds") return nullptr;
        const std::string sets = flash ? std::string(k[0] == 'v' ? "viewFlashEffect" : "worldFlashEffect") : k;   // a flash brings its offset
        for (const Equipped& e : equipped)
            if (uint8_t* rec = flash ? e.own : e.rec; !Field(rec, sets.c_str()).empty()) return rec;
        return nullptr;
    }

    // the open tab's unsaved values win over gdt.db's, refreshed at each action (RefreshLive)
    std::unordered_map<std::string, std::string> g_live;   // lower-case GDT key -> grid value
    std::string W(const char* key)
    {
        if (g_fromKnife) return Field(g_knife.rec, key);
        if (uint8_t* rec = Overrider(key)) return Field(rec, key);
        if (g_fromMate) return Field(g_mate.rec, key);
        if (!g_live.empty())
        {
            const auto it = g_live.find(Lower(key));
            if (it != g_live.end()) return it->second;
        }
        return Field(g_weapon, key);
    }
    // an anim field, or its Left twin on the left hand weapon of a dual wield pair
    std::string AnimW(const char* key)
    {
        const std::string v = W(key);
        return v.empty() ? W((std::string(key) + "Left").c_str()) : v;
    }
    // a tag field, "" when it holds no bone name (some stock tags are a control character)
    std::string TagW(const char* key)
    {
        const std::string v = W(key);
        for (char c : v) if (static_cast<unsigned char>(c) <= ' ') return {};
        return v;
    }
    // the left half of a pair: its Idle is Idle Left, or it has none and names a Dual Wield Weapon
    bool LeftHand() { return W("idleAnim").empty() && !(W("idleAnimLeft").empty() && W("DualWieldWeapon").empty()); }
    bool IsGrenade() { return g_weaponType == "grenadeweapon"; }
    double AwiDefault(const std::string& type, const std::string& key);
    // a number field, the awi's default when the GDT leaves it out
    double Num(const char* key)
    {
        const std::string v = W(key), k = key;
        double value = v.empty() ? AwiDefault(g_fromKnife ? g_knife.type : g_fromMate ? g_mate.type : g_weaponType, Lower(key)) : atof(v.c_str());
        // the game multiplies a time by the Time Scale of each equipped attachment
        if (!g_fromKnife && k.size() > 4 && !k.compare(k.size() - 4, 4, "Time"))
            for (const Equipped& e : g_equipped[g_fromMate])
                for (const std::string& type : e.types)
                {
                    const double scale = atof(Field(Find(type, TypeIndex("attachment")), (k + "Scale").c_str()).c_str());
                    if (scale > 0) value *= scale;
                }
        return value;
    }
    double Seconds(const char* key, double def) { const double d = Num(key); return d > 0 ? d : def; }

    // The timer field the game stretches a viewmodel anim to, "" for one it plays at its own speed.
    std::string TimerKey(const std::string& animKey)
    {
        static const std::unordered_map<std::string, std::string> odd = {
            {"idleAnim", ""}, {"fireAnim", ""}, {"fireAnimLeft", ""}, {"detonateAnim", ""}, {"meleeCharge2AnimLeft", ""}, {"meleeChargeAnimHit", ""},
            {"adsRechamberAnim", "rechamberTime"}, {"sprintInEmptyAnim", "sprintInTime"}, {"sprintLoopEmptyAnim", "sprintLoopTime"}, {"sprintOutEmptyAnim", "sprintOutTime"},
            {"crawlEmptyInAnim", "crawlInTime"}, {"crawlEmptyForwardAnim", "crawlForwardTime"}, {"crawlEmptyBackAnim", "crawlBackTime"},
            {"crawlEmptyRightAnim", "crawlRightTime"}, {"crawlEmptyLeftAnim", "crawlLeftTime"}, {"crawlEmptyOutAnim", "crawlOutTime"},
            {"slide_in", "slideInTime"}, {"slide_in_air", "slideInTime"}, {"slide_loop", "slideLoopTime"}, {"slide_out", "slideOutTime"},
            {"leap_in", "leapInTime"}, {"leap_loop", "leapLoopTime"}, {"leap_cancel", "leapCancelTime"}, {"leap_out", "leapOutTime"},
            {"meleeMissAnim", "meleeTime"}, {"meleeAnimEmpty", "meleeTime"}, {"meleePowerAnimLeft", "meleePowerTimeLeft"},
            {"meleeChargeAnimFatal", "meleeChargeFatalTime"}, {"meleeChargeAnimFatalClose", "meleeChargeFatalCloseTime"},
            {"meleeChargeAnimMiss", "meleeChargeMissTime"}, {"meleeChargeAnimAbove", "meleeChargeTimeAbove"},
            {"meleeCharge2AnimIn", "meleeCharge2Time"}, {"meleeCharge2AnimFatal", "meleeCharge2FatalTime"},
            {"meleeCharge2AnimFatalClose", "meleeCharge2FatalCloseTime"}, {"meleeCharge2AnimMiss", "meleeCharge3MissTime"},
            {"meleeCharge3AnimIn", "meleeCharge3Time"}, {"meleeCharge3AnimFatal", "meleeCharge3FatalTime"},
            {"meleeCharge3AnimFatalClose", "meleeCharge3FatalCloseTime"}, {"meleeCharge3AnimMiss", "meleeCharge3MissTime"},
            {"swimTransitionFromLand", "swimFromLandTime"}, {"swimTransitionToLand", "swimToLandTime"}, {"swimCombatIdleIn", "swimCombatInTime"},
            {"swimIdleLoopLeft", "swimIdleLoopTime"}, {"swimRaise", "raiseTime"}, {"swimQuickRaise", "quickRaiseTime"}};
        const auto it = odd.find(animKey);
        if (it != odd.end()) return it->second;
        std::string k = animKey;
        for (const char* end : {"AnimLeft", "Anim"})
            if (const size_t n = strlen(end); k.size() > n && !k.compare(k.size() - n, n, end)) { k.resize(k.size() - n); break; }
        return k + "Time";
    }
    double AnimTimer(const std::string& animKey)
    {
        const std::string key = TimerKey(animKey);
        const double t = key.empty() ? 0 : Num(key.c_str());
        // the game also scales the sprint loop's timer by the weapon's Move Speed Scale
        const double move = animKey == "sprintLoopAnim" ? Num("moveSpeedScale") : 1;
        return t > 0 ? t * (move > 0 ? move : 1) : 0;
    }
    std::string Sound(const std::string& base)
    {
        const std::string player = W((base + "Player").c_str()), npc = W(base.c_str());
        return g_firstPerson ? (player.empty() ? npc : player) : (npc.empty() ? player : npc);
    }

    // a shot's sounds as the game plays them: the burst sound with the first shot of a burst, a full auto gun's
    // loop while it fires and the end sound after it.
    struct FireLoop { std::string alias, end; ULONGLONG half = 0, next = 0; bool ending = false; };   // half a Fire Time after the last shot, and a whole one
    FireLoop g_fireLoop[2];   // the picked gun, the other half
    int g_burstShot[2] = {};
    int g_shotCount[2] = {};  // shots before this one since the trigger was pulled
    int g_unchambered = 0;    // shots since the bolt was worked
    bool g_emptyClip = false; // the Empty clip box
    bool g_emptyOn = false;   // it is ticked and the weapon has something of its own for an empty clip
    void CountShot(bool mate, bool held)
    {
        const int count = std::max(1, atoi(W("burstCount").c_str()));
        g_burstShot[mate] = held ? (g_burstShot[mate] + 1) % count : 0;
        g_shotCount[mate] = held ? g_shotCount[mate] + 1 : 0;
        if (!mate) ++g_unchambered;
    }
    bool IsBurst() { return W("fireType").find("Burst") != std::string::npos; }
    // this shot empties the clip: the last one of a burst
    bool LastRound(bool mate) { return g_emptyOn && (!IsBurst() || g_burstShot[mate] + 1 >= atoi(W("burstCount").c_str())); }
    bool IntroShot(bool mate) { return g_shotCount[mate] < int(Num("introFireLength")); }
    // the anim field of this shot.
    const char* FireKey(bool mate, bool ads)
    {
        const char* const own = LastRound(mate) ? ads ? "adsLastShotAnim" : "lastShotAnim" : IntroShot(mate) ? ads ? "adsFireIntroAnim" : "fireIntroAnim" : nullptr;
        if (own && !AnimW(own).empty()) return own;
        return ads && !W("adsFireAnim").empty() ? "adsFireAnim" : "fireAnim";
    }
    void StopFireLoop(FireLoop& f)
    {
        if (!f.alias.empty()) ba::notesounds::StopAliasVoices(f.alias);
        f = {};
    }
    bool MoreShots(bool mate);
    // the loop is told to end before its next shot, when no other shot follows
    void FireLoopTick()
    {
        static ULONGLONG last = 0;
        const ULONGLONG now = ba::playspeed::Ticks();
        const bool late = now > last + 60;   // a loading anim held the tick up, the shot that is due comes right after this
        last = now;
        for (int i = 0; i < 2; ++i)
        {
            FireLoop& f = g_fireLoop[i];
            if (f.alias.empty()) continue;
            const bool more = MoreShots(i != 0);
            if (!f.ending && now >= f.half && !more) { ba::notesounds::EndAliasShots(f.alias, false); f.ending = true; }
            if (now < f.next + (more ? 60 : 0) || (more && late)) continue;   // a held shot comes in before this
            ba::notesounds::EndAliasShots(f.alias, true);
            if (!f.end.empty()) ba::notesounds::PlayAlias(f.end);
            f = {};
        }
    }
    void ShotSounds(bool mate)
    {
        const std::string type = W("fireType"), loop = Sound("loopFireSound"), burst = Sound("fireBurstSound"), last = LastRound(mate) ? Sound("lastShotSound") : std::string();
        const std::string shot = last.empty() ? Sound("fireSound") : last;
        if (!shot.empty()) ba::notesounds::PlayAlias(shot);
        if (type.find("Burst") != std::string::npos && !burst.empty() && g_burstShot[mate] == 0) ba::notesounds::PlayAlias(burst);
        FireLoop& f = g_fireLoop[mate];
        if (loop.empty() || (type != "Full Auto" && type != "Minigun")) return;
        if (f.alias != loop) StopFireLoop(f);
        const double each = Seconds("fireTime", 0.1);
        f.alias = loop;
        f.end = Sound("loopFireEndSound");
        f.ending = false;
        const ULONGLONG now = ba::playspeed::Ticks();
        f.half = now + ULONGLONG(each * 500);
        f.next = now + ULONGLONG(each * 1000);
        ba::notesounds::PlayAliasShots(loop, each / std::max(0.01, ba::playspeed::Speed()));
    }

    // the weapon's Shared Weapon Sounds asset (raise, putaway, melee and ADS sounds the weapon leaves empty)
    int g_sharedType = -2;
    std::string SharedSound(const std::string& base)
    {
        if (g_sharedType == -2) g_sharedType = TypeIndex("sharedweaponsounds");
        uint8_t* rec = Find(W("sharedWeaponSounds"), g_sharedType);
        if (!rec) return {};
        const std::string player = Field(rec, (base + "Player").c_str()), npc = Field(rec, base.c_str());
        return g_firstPerson ? (player.empty() ? npc : player) : (npc.empty() ? player : npc);
    }

    // ---- third person: the anims the weapon's Player Anim Type plays, from the player anim scripts ----
    struct Tp
    {
        std::string type, prefix;
        std::string idle, idleAds, fire, fireAds, raise, firstRaise, drop, melee, meleeCharge, prime, reload, reloadEmpty, rechamber, sprint, slide, slideOut, swipe;
        std::string found, missing;
        std::vector<std::string> timed;   // the ones a script marks weaponTimeScale
        std::unordered_map<std::string, int> blends;   // the ones a script gives a blendtime, ms
    } g_tp;
    std::vector<std::string> g_tpTold;
    std::string ToolsRoot();
    // the stock player anim scripts APE+ ships, for installs without share\raw\gamedata\playeranim
    std::string ShippedScripts()
    {
        const std::wstring w = rp::PluginDir() + L"\\playeranim";
        char buf[MAX_PATH * 2] = {};
        return WideCharToMultiByte(CP_ACP, 0, w.c_str(), -1, buf, int(sizeof buf), nullptr, nullptr) > 0 ? std::string(buf) : std::string();
    }

    // a player anim in gdt.db under its own name, else APE+'s shipped copy (apeplus_<name>), else ""
    std::string PlayerAnim(const std::string& name)
    {
        if (name.empty()) return {};
        if (Find(name, g_xanimType)) return name;
        const std::string shipped = "apeplus_" + name;
        return Find(shipped, g_xanimType) ? shipped : std::string();
    }
    bool IsTorso(const std::string& anim) { return anim.rfind("pt_", 0) == 0 || anim.rfind("apeplus_pt_", 0) == 0; }

    bool FindKnife();
    // MP and CP swing the gun in third person, zombies the knife
    bool SwipeMode()
    {
        const std::string mode = g_weaponName.size() > 3 ? Lower(g_weaponName.substr(g_weaponName.size() - 3)) : std::string();
        return mode != "_mp" && mode != "_cp";
    }

    void ResolveTp()
    {
        FromMate src(LeftHand());   // the game animates the player by the main weapon
        Tp t;
        t.type = Lower(W("playerAnimType"));
        const std::string prefix = rp::ConfigGet("weaponpreview", ("prefix_" + t.type).c_str(), "");
        t.prefix = !prefix.empty() ? prefix : t.type.empty() || t.type == "default" || t.type == "other" || t.type == "none" ? "rifle" : t.type;
        ba::playeranim::Query q;
        q.type = t.type.empty() ? "default" : t.type;
        q.weapon = Lower(g_fromMate ? g_mate.name : g_weaponName);
        q.weaponClass = Lower(W("weaponClass"));
        std::replace(q.weaponClass.begin(), q.weaponClass.end(), ' ', '_');
        q.weaponType = Lower(W("weaponType"));
        const std::vector<std::string> dirs = ba::playeranim::Dirs(ToolsRoot(), rp::ConfigGet("weaponpreview", "playeranim", ""), ShippedScripts());
        // an explicit prefix_<type> wins, then the scripts (map and mod overrides before stock, as the game reads them), then the prefix names
        auto pick = [&](std::string& out, const char* label, const char* block, bool ads, std::initializer_list<const char*> names)
        {
            auto guess = [&]()
            {
                for (const char* n : names)
                {
                    const std::string name = std::string(n[1] == 'b' ? "pb_" : "pt_") + t.prefix + "_stand_" + (n + 3);
                    if (const std::string have = PlayerAnim(name); !have.empty()) return have;
                }
                return std::string();
            };
            if (!prefix.empty()) out = guess();
            std::string scripted;
            q.ads = ads;
            for (const char* game : {"zm", "mp", "cp"})   // a type the ZM blocks leave to the defaults can have its own anims in MP
            {
                q.gametype = game;
                for (size_t i = 0; out.empty() && i < dirs.size(); ++i)
                {
                    const std::string name = ba::playeranim::Resolve(dirs[i], block, q);
                    if (name.empty()) continue;
                    if (const std::string have = PlayerAnim(name); !have.empty()) out = have;
                    else if (scripted.empty()) scripted = name;
                }
            }
            if (out.empty()) out = guess();
            if (!out.empty())
            {
                const std::string name = out.rfind("apeplus_", 0) == 0 ? out.substr(8) : out;
                for (const char* game : {"zm", "mp", "cp"})
                    for (const std::string& d : dirs)
                        if (const int ms = ba::playeranim::BlendTime(d, game, name); ms >= 0) t.blends.emplace(out, ms);
                for (const char* game : {"zm", "mp", "cp"})
                    if (std::any_of(dirs.begin(), dirs.end(), [&](const std::string& d) { return ba::playeranim::TimeScaled(d, game, name); })) { t.timed.push_back(out); break; }
            }
            if (!out.empty()) { t.found += std::string(t.found.empty() ? "" : ", ") + label + " " + out; return; }
            t.missing += std::string(t.missing.empty() ? "" : ", ") + label + (scripted.empty() ? std::string(" (no script entry)") : " " + scripted);
        };
        pick(t.idle, "idle", "idle", false, {"pb_idle"});
        pick(t.idleAds, "ads idle", "idle", true, {"pb_idle_ads"});
        pick(t.fire, "fire", "fireweapon", false, {"pt_fire"});
        pick(t.fireAds, "ads fire", "fireweapon", true, {"pt_fire_ads"});
        pick(t.raise, "raise", "raiseweapon", false, {"pt_raise"});
        pick(t.firstRaise, "first raise", "firstraiseweapon", false, {"pt_firstraise"});
        pick(t.drop, "putaway", "dropweapon", false, {"pt_putaway"});
        pick(t.melee, "melee", "meleeattack", false, {"pt_melee"});
        if (g_weaponType == "meleeweapon") pick(t.meleeCharge, "melee charge", "melee_charge", false, {"pt_melee_charge"});
        if (IsGrenade()) pick(t.prime, "pull pin", "prime_grenade", false, {"pt_prime"});
        pick(t.reload, "reload", "reload", false, {"pt_reload"});
        pick(t.reloadEmpty, "empty reload", "reload_empty", false, {"pt_reload_empty"});
        if (W("boltAction") == "1") pick(t.rechamber, "rechamber", "rechamber", false, {"pt_rechamber"});
        pick(t.sprint, "sprint", "sprint", false, {"pb_sprint_f", "pb_sprint"});
        pick(t.slide, "slide", "slide_move", false, {});
        pick(t.slideOut, "slide out", "slide_out_crouch", false, {});
        // a gun without Use As Melee: the conditions read the melee weapon.
        if (SwipeMode() && FindKnife())
        {
            q.type = Lower(Field(g_knife.rec, "playerAnimType"));
            q.weapon = Lower(g_knife.name);
            q.weaponClass = Lower(Field(g_knife.rec, "weaponClass"));
            q.weaponType = Lower(Field(g_knife.rec, "weaponType"));
            pick(t.swipe, "knife swipe", "offhand_melee", false, {});
        }
        g_tp = t;
        if (std::find(g_tpTold.begin(), g_tpTold.end(), t.type) == g_tpTold.end())
        {
            g_tpTold.push_back(t.type);
            Say("Player Anim Type '" + t.type + "': third person anims " + (t.found.empty() ? std::string("none found") : "found: " + t.found)
                + (t.missing.empty() ? std::string() : "; not in gdt.db: " + t.missing + " (the mod tools ship few player anims, add them to a gdt to see them)"));
        }
    }

    std::string TpReload(bool empty) { return empty && !g_tp.reloadEmpty.empty() ? g_tp.reloadEmpty : g_tp.reload; }
    std::string TpIdle() { return g_tpAimed && !g_tp.idleAds.empty() ? g_tp.idleAds : !g_tp.idle.empty() ? g_tp.idle : kTpIdle; }

    // the empty clip's own field while the Empty clip box counts, else the usual one
    const char* EmptyKey(const char* empty, const char* key) { return g_emptyOn && !AnimW(empty).empty() ? empty : key; }
    bool HasEmptyState()
    {
        FromMate src(LeftHand());
        static const std::pair<const char*, const char*> pairs[] = {{"emptyIdleAnim", "idleAnim"}, {"emptyRaiseAnim", "raiseAnim"}, {"emptyDropAnim", "dropAnim"}, {"sprintInEmptyAnim", "sprintInAnim"},
            {"sprintLoopEmptyAnim", "sprintLoopAnim"}, {"sprintOutEmptyAnim", "sprintOutAnim"}, {"lastShotAnim", "fireAnim"}, {"adsLastShotAnim", "adsFireAnim"}};
        return std::any_of(std::begin(pairs), std::end(pairs), [](const auto& p) { const std::string a = AnimW(p.first); return !a.empty() && a != AnimW(p.second); });
    }

    Step IdleStep()
    {
        Step s;
        if (g_firstPerson)
        {
            s.anim = AnimW(EmptyKey("emptyIdleAnim", "idleAnim")); s.loop = true;
            const std::string ads = W("adsUpAnim");
            if (s.anim.empty() && g_ads && !ads.empty()) { s.anim = ads; s.loop = false; s.stay = true; }
            // a left half without an Idle Left rests where its Raise ends
            if (s.anim.empty() && LeftHand()) { s.anim = W("raiseAnim"); s.loop = false; s.stay = s.atEnd = true; }
        }
        else { s.anim = TpIdle(); s.loop = true; }
        return s;
    }

    // one segment: the 1P anim field stretched to its timer, its sound, 3P keeps the idle pose for the time unless a 3P anim is set
    Step Segment(const char* animKey, const char* timeKey, double defTime, const char* soundBase, const std::string& tpAnim, bool first)
    {
        Step s;
        if (soundBase) s.sound = Sound(soundBase);
        if (g_firstPerson)
        {
            s.anim = AnimW(animKey);
            s.time = AnimTimer(animKey);
            // an action that reuses the idle anim lasts its time field, not the whole idle
            if (s.anim.empty() || s.anim == AnimW("idleAnim")) s.hold = Seconds(timeKey, defTime);
        }
        else if (!tpAnim.empty() && first)
        {
            s.anim = tpAnim;
            if (std::find(g_tp.timed.begin(), g_tp.timed.end(), tpAnim) != g_tp.timed.end()) s.time = Num(timeKey);
        }
        else s.hold = Seconds(timeKey, defTime);
        return s;
    }

    // the actions each half of a pair has its own anims for
    bool OneHanded(const std::string& action) { return action == "idle" || action == "fire" || action == "reload" || action == "emptyreload" || action == "reloadempty"; }

    bool IsReload(const std::string& action) { return action == "reload" || action == "emptyreload" || action == "reloadempty"; }

    int g_hands = 0;                     // the pair's Fire and Reload: 0 both hands, 1 right, 2 left
    bool PlaysMate() { return g_mate.rec && (g_hands == 0 || (g_hands == 2) != LeftHand()); }
    bool PlaysSelected() { return !g_mate.rec || g_hands == 0 || (g_hands == 2) == LeftHand(); }

    // ---- the other half in first person: its hand plays beside the scene's anim on its own clock ----
    struct SidePlay
    {
        std::string action, anim;
        double time = 0, hold = 0, length = 0;   // as in Step, the anim's own length
        double at = 0;                           // seconds since its start
        bool loop = false, stay = false;
        bool linked = false;                     // follows the scene's time while the scene plays the same action
    } g_side;
    int g_sideClock = 0;

    double SideRate() { return g_side.time > 0 && g_side.length > 0.01 ? g_side.length / g_side.time : 1; }

    // ---- the trigger: what the Fire button does while it is held, by the weapon's Fire Type ----
    bool g_trigger = false;
    // another shot follows this one: the rest of a burst, or the button is down on a weapon that keeps firing
    bool MoreShots(bool mate)
    {
        FromMate src(mate);
        const std::string type = W("fireType");
        if (IsBurst() && g_burstShot[mate] + 1 < atoi(W("burstCount").c_str())) return true;
        return !g_emptyOn && g_trigger && (type == "Full Auto" || type == "Auto Burst" || type == "Minigun" || type == "Jetgun" || g_weaponType == "gasweapon");
    }
    // from this shot to the next one, an auto burst waits longer after its last shot
    double ShotSeconds(bool mate)
    {
        FromMate src(mate);
        const bool last = W("fireType") == "Auto Burst" && g_burstShot[mate] + 1 >= atoi(W("burstCount").c_str());
        const double own = g_emptyOn ? Num("lastFireTime") : IntroShot(mate) ? Num("introFireTime") : 0;
        return (own > 0 ? own : Seconds("fireTime", 0.1)) + (last ? Num("burstFireDelay") : 0);
    }
    // the bolt is worked after each shot or after Shots Before Rechamber of them, an empty clip is reloaded instead
    bool RechamberDue() { return !g_emptyOn && g_unchambered >= std::max(1, atoi(W("shotsBeforeRechamber").c_str())); }

    void PlaySide(const std::string& action, bool held = false)
    {
        if (!g_mate.rec || !g_firstPerson) { g_side = SidePlay{}; ba::previewfix::ClearSide(); return; }
        FromMate src(true);
        SidePlay s;
        s.action = action;
        const std::string idle = AnimW(EmptyKey("emptyIdleAnim", "idleAnim"));
        if (action == "idle")
        {
            s.anim = idle; s.loop = true;
            if (idle.empty()) { s.anim = W("raiseAnim"); s.loop = false; s.stay = true; s.at = 1e6; }
        }
        else
        {
            const bool fire = action == "fire", empty = action == "emptyreload" || action == "reloadempty";
            if (fire) CountShot(true, held);
            const char* animKey = fire ? FireKey(true, false) : empty ? "reloadEmptyAnim" : "reloadAnim";
            const char* timeKey = fire ? "fireTime" : empty ? "reloadEmptyTime" : "reloadTime";
            s.anim = AnimW(animKey);
            if (s.anim.empty() && empty) s.anim = AnimW("reloadAnim");
            s.time = AnimTimer(animKey);
            s.linked = !fire;
            if (s.anim.empty() || s.anim == idle) { s.anim = idle; s.hold = Seconds(timeKey, fire ? 0.1 : 2); }
            if (fire) ShotSounds(true);
            else if (const std::string sound = Sound(empty ? "reloadEmptySound" : "reloadSound"); !sound.empty()) ba::notesounds::PlayAlias(sound);
        }
        if (s.anim.empty() || !Find(s.anim, g_xanimType) || !ba::previewfix::SetSide(s.anim))
        {
            const std::string key = g_mate.name + "|" + action + "|" + s.anim;
            if (std::find(g_mateTold.begin(), g_mateTold.end(), key) == g_mateTold.end())
            {
                g_mateTold.push_back(key);
                Say(g_mate.name + " " + action + ": " + (s.anim.empty() ? std::string("no anim set") : "anim '" + s.anim + "' is not in gdt.db") + ", that hand keeps its pose");
            }
            s.anim.clear();
        }
        s.length = double(ba::previewfix::SideLength());
        g_side = s;
        if (g_clock) g_sideClock = int(g_clock());
    }

    // its place in the anim, inside APE's frame function after the scene's time is set
    double StepRate(double length);
    void SideFrame()
    {
        uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o || !g_mate.rec || g_side.anim.empty() || g_side.length <= 0.01) return;
        const int now = int(g_clock());
        const bool paused = o[kOptsPaused] != 0;
        g_side.linked = g_side.linked && g_action == g_side.action;
        if (g_side.linked)
        {
            const double rate = StepRate(double(LengthSafe(o + kEntries)));
            const double t = *reinterpret_cast<double*>(o + kOptsTime) + (paused ? 0 : rate * double(now - *reinterpret_cast<int*>(o + kOptsClock)) / 1000.0);
            g_side.at = t / rate;
        }
        else if (!paused) g_side.at += std::min(0.1, double(now - g_sideClock) / 1000.0) * ba::playspeed::Speed();   // a frame that loads models does not skip the anim
        g_sideClock = now;
        const double t = g_side.at * SideRate();
        ba::previewfix::SetSideTime(float(g_side.loop ? std::fmod(t, g_side.length) / g_side.length : std::min(1.0, t / g_side.length)));
    }

    // the kick of a shot from the selected weapon or its other half, by the hand that holds it
    bool g_recoilOn = true;
    void Kick(bool mate, bool held)
    {
        if (g_weapon && g_sceneFirstPerson && !IsGrenade()) ba::recoil::Shot(g_mate.rec && mate != LeftHand() ? 1 : 0, !held);
    }

    void FireSide(bool held = false)
    {
        Kick(true, held);
        // the first shot loads the fx and shell models, the anim starts after that
        Flash(true);
        PlaySide("fire", held);
        Eject(true);
    }

    void SideTick()
    {
        if (!g_mate.rec || !g_firstPerson || g_side.action.empty() || g_side.loop || g_side.stay) return;
        if (g_side.anim.empty() && g_side.hold <= 0) { PlaySide("idle"); return; }
        const bool more = g_side.action == "fire" && PlaysMate() && MoreShots(true);
        if (g_side.at < (more ? ShotSeconds(true) : g_side.hold > 0 ? g_side.hold : g_side.length / SideRate() - 0.004)) return;
        { char b[200]; snprintf(b, sizeof b, "other hand's %s %s done after %.3f s; ", g_side.action.c_str(), g_side.anim.c_str(), g_side.at); g_trace += b; }
        const double late = more ? std::min(g_side.at - ShotSeconds(true), 0.1) : 0;
        const int clock = g_sideClock;
        if (more) { FireSide(true); g_side.at = late; g_sideClock = clock; } else PlaySide("idle");
    }

    // the game's blend into a new player anim.
    double FadeSeconds(const std::string& from, const std::string& to)
    {
        const auto idle = [](const std::string& a) { return a == g_tp.idle || a == g_tp.idleAds || a == kTpIdle; };
        if (from.empty() || (idle(from) && idle(to))) return 0;   // UpdateAds blends the two idles
        if (IsTorso(from) && !IsTorso(to)) return 0.2;
        if (const auto it = g_tp.blends.find(to); it != g_tp.blends.end()) return it->second / 1000.0;
        if (to == g_tp.fire || to == g_tp.fireAds) return 0.03;
        return to == g_tp.slide ? 0.133 : from == g_tp.slide ? 0.267 : 0.167;
    }

    // a move that loops until its button is pressed again
    bool IsInspect();
    bool Lasts(const std::string& action) { return action == "sprint" || (action == "lowready" && !IsInspect()); }
    bool g_leaving = false;              // its button was pressed again
    std::vector<Step> InLoopOut(const char* in, const char* inTime, const char* loop, const char* loopTime, const char* out, const char* outTime)
    {
        Step mid = Segment(loop, loopTime, 1, nullptr, {}, false);
        mid.loop = true;
        mid.hold = 0;
        return {Segment(in, inTime, 0.2, nullptr, {}, false), mid, Segment(out, outTime, 0.2, nullptr, {}, false)};
    }
    constexpr double kSlideSeconds = 0.75;   // a full slide in zombies, the way out comes after it
    constexpr double kSlideOutSeconds = 0.5;   // the script's duration for the 3P way out

    // Many weapons keep an inspect in the Low Ready anims.
    bool HasLowReady()
    {
        FromMate src(LeftHand());
        const std::string idle = AnimW("idleAnim");
        for (const char* key : {"lowReadyInAnim", "lowReadyLoopAnim", "lowReadyOutAnim"})
            if (const std::string a = AnimW(key); !a.empty() && a != idle) return true;
        return false;
    }
    bool IsInspect()
    {
        FromMate src(LeftHand());
        return Lower(AnimW("lowReadyLoopAnim")).find("inspect") != std::string::npos;
    }
    const char* LowReadyTitle() { return IsInspect() ? "Inspect" : "Low Ready"; }

    std::string ExportPath(const std::string& file, const char* dir);
    // a melee weapon with a swing and a view model whose files are on this PC
    bool HasKnifeFiles(uint8_t* rec)
    {
        auto have = [](uint8_t* asset, const char* dir) { const std::string p = ExportPath(Field(asset, "filename"), dir); return !p.empty() && GetFileAttributesA(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
        return rec && have(Find(Field(rec, "meleeAnim"), g_xanimType), "xanim_export") && have(Find(Field(rec, "gunModel"), TypeIndex("xmodel")), "model_export");
    }

    // the weapon the game swings for the Melee button, none when it is the gun itself
    bool FindKnife()
    {
        g_knife = Mate{};
        if (g_weaponType == "meleeweapon" || g_weaponType == "cybercomweapon" || W("useAsMelee") == "1") return false;
        for (const Equipped& e : g_equipped[g_fromMate])
            for (const std::string& type : e.types) if (Field(Find(type, TypeIndex("attachment")), "useAsMelee") == "1") return false;
        const std::string name = rp::ConfigGet("weaponpreview", "melee_weapon", "knife");
        if (name.empty()) return false;
        // the gun's own mode ending first, a name can be a meleeweapon and an empty bulletweapon at once
        const std::string mode = g_weaponName.size() > 3 ? Lower(g_weaponName.substr(g_weaponName.size() - 3)) : std::string();
        std::vector<std::string> names = {name + "_zm", name + "_mp", name + "_cp", name};
        std::stable_partition(names.begin(), names.end(), [&](const std::string& n) { return n == name + mode; });
        for (const std::string& n : names)
            for (const char* type : {"meleeweapon", "bulletweapon"})
                if (uint8_t* rec = Find(n, TypeIndex(type)); HasKnifeFiles(rec)) { g_knife = {RecName(rec), type, rec}; return true; }
        // the mod tools ship no anims for the game's knife: APE+ brings its own copy of it
        if (uint8_t* rec = Find("apeplus_knife", TypeIndex("meleeweapon")); HasKnifeFiles(rec)) g_knife = {"apeplus_knife", "meleeweapon", rec};
        if (g_knife.rec && Lower(name) == "knife") return true;
        static std::string told;
        if (told != name + g_knife.name)
        {
            told = name + g_knife.name;
            Say("the melee weapon '" + name + "' has no melee anim or model files on this PC, " + (g_knife.rec ? "the stock knife stands in for it" : std::string("guns play their own melee anim")));
        }
        return g_knife.rec != nullptr;
    }

    // the knife shows while the swipe plays, a pair's left gun is away meanwhile
    void KnifeFrame()
    {
        if (!g_handKnife) return;
        const bool on = !g_sceneFirstPerson && !g_tp.swipe.empty() && g_sceneAnim == g_tp.swipe, was = g_handKnife[kEntryEnabled] != 0;
        g_handKnife[kEntryEnabled] = on ? 1 : 0;
        uint8_t* e = Entries();
        for (int i = 1; e && g_mateGun && (on || was) && i < 32; ++i)
            if (uint8_t* entry = e + size_t(i) * kEntryStride; IsMateEntry(entry)) entry[kEntryEnabled] = on ? 0 : 1;
    }

    void AttachKnife()
    {
        if (!SwipeMode() || !FindKnife()) return;
        FromKnife with(true);
        if (const std::string model = W("worldModel"); Find(model, TypeIndex("xmodel"))) g_handKnife = AttachNew(model, HandTag(false), "");
        if (g_handKnife) g_handKnife[kEntryEnabled] = 0;
    }

    // the reload anims of a weapon with grip, fast reload and extended clip together
    bool SpecialCombo()
    {
        for (const char* need : {"grip", "fastreload", "extclip"})
        {
            const auto& on = g_equipped[g_fromMate];
            if (std::none_of(on.begin(), on.end(), [&](const Equipped& e) { return std::find(e.types.begin(), e.types.end(), need) != e.types.end(); })) return false;
        }
        return !AnimW("reloadSpecialComboAnim").empty();
    }
    // rounds in a full clip with the equipped attachments
    int ClipSize()
    {
        const int own = int(Num("clipSize"));
        double scale = 1;
        for (const Equipped& e : g_equipped[g_fromMate])
            for (const std::string& type : e.types)
            {
                uint8_t* const rec = Find(type, TypeIndex("attachment"));
                if (type == "stackfire") return atoi(Field(rec, "clipSize").c_str());
                if (const double s = atof(Field(rec, "clipSizeScale").c_str()); s > 0) scale *= s;
            }
        return own <= 1 ? own : std::max(1, int(std::lround(own * scale)));
    }
    // rounds a reload step loads, an equipped attachment's own number wins
    int ReloadAdd(const char* key)
    {
        for (const Equipped& e : g_equipped[g_fromMate]) if (const int own = atoi(Field(e.own, key).c_str()); own > 0) return own;
        return int(Num(key));
    }
    // Start, a loop per Reload Ammo Add rounds, End. Reload starts with one round left in the clip.
    std::vector<Step> SegmentedReload(bool empty)
    {
        std::vector<Step> steps;
        const int clip = ClipSize(), add = ReloadAdd("reloadAmmoAdd");
        int rounds = empty || clip <= 1 ? 0 : 1;
        // the game skips the start and end states when their timer is 0
        if (Num("reloadStartTime") > 0)
        {
            steps.push_back(Segment("reloadStartAnim", "reloadStartTime", 0.5, "reloadStartSound", {}, false));
            rounds += ReloadAdd("reloadStartAdd");
        }
        do
        {
            const bool first = empty && rounds == 0 && !AnimW("reloadEmptyAnim").empty();
            steps.push_back(first ? Segment("reloadEmptyAnim", "reloadEmptyTime", 0.5, "reloadEmptySound", {}, false) : Segment("reloadAnim", "reloadTime", 0.5, "reloadSound", {}, false));
            rounds += add > 0 && add < clip ? add : clip;
        } while (rounds < clip);
        if (Num("reloadEndTime") > 0) steps.push_back(Segment("reloadEndAnim", "reloadEndTime", 0.5, "reloadEndSound", {}, false));
        return steps;
    }

    bool MakeAction(const std::string& name, std::vector<Step>& steps, std::string& why)
    {
        steps.clear();
        const std::string n = Lower(name);
        // what both hands do together is the main weapon's, what the other hand does alone in third person is that weapon's
        FromMate src(OneHanded(n) ? n != "idle" && !PlaysSelected() : LeftHand());
        if (n == "idle") { steps.push_back(IdleStep()); return true; }
        if (n == "fire")
        {
            const bool ads = g_firstPerson && g_ads && !W("adsFireAnim").empty(), bolt = W("boltAction") == "1" && !AnimW("rechamberAnim").empty();
            const std::string tpFire = g_ads && !g_tp.fireAds.empty() ? g_tp.fireAds : g_tp.fire;
            Step s = Segment(ads ? "adsFireAnim" : "fireAnim", "fireTime", 0.1, "fireSound", tpFire, true);
            s.flash = true;
            s.shot = !IsGrenade();
            for (const char* key : { "fireBurstSound", "loopFireSound" }) if (s.shot && s.sound.empty()) s.sound = Sound(key);   // for the no sound message
            s.mate = !PlaysSelected();
            s.both = !g_firstPerson && g_mate.rec && g_hands == 0;   // one third person anim fires both guns
            if (IsGrenade())
            {
                if (g_firstPerson ? !W("holdFireAnim").empty() : !g_tp.prime.empty())
                    steps.push_back(Segment("holdFireAnim", "holdFireTime", 0.1, "pullbackSound", g_tp.prime, true));
                steps.push_back(s);
                return true;
            }
            auto rest = [](Step& x) { x.anim = g_firstPerson ? IdleStep().anim : TpIdle(); x.loop = true; };   // a state without an anim shows the idle
            if (const double delay = Num("fireDelay"); delay > 0)
            {
                const char* const key = g_ads && !AnimW("adsFireDelayAnim").empty() ? "adsFireDelayAnim" : "fireDelayAnim";
                steps.push_back(Segment(key, "fireDelay", delay, "fireDelayStartSound", {}, false));
                if (steps.back().anim.empty()) rest(steps.back());
                steps.back().hold = delay;
            }
            steps.push_back(s);
            if (!bolt) return true;
            Step work = Segment("rechamberAnim", "rechamberTime", 0.1, "rechamberSound", g_tp.rechamber, true);
            if (work.anim.empty()) rest(work);
            work.rechamber = true;
            work.eject = Num("rechamberBoltTime") < Num("rechamberTime") ? std::max(0.0, Num("rechamberBoltTime")) : 0;
            steps.push_back(work);
            return true;
        }
        if (IsReload(n) && W("segmentedReload") == "1" && (g_firstPerson || TpReload(n != "reload").empty())) { steps = SegmentedReload(n != "reload"); return true; }
        if (n == "reload")
        {
            const bool combo = SpecialCombo();
            steps.push_back(Segment(combo ? "reloadSpecialComboAnim" : "reloadAnim", combo ? "reloadSpecialComboTime" : "reloadTime", 2, "reloadSound", TpReload(false), true));
            return true;
        }
        if (n == "emptyreload" || n == "reloadempty")
        {
            const bool combo = SpecialCombo() && !AnimW("reloadSpecialComboEmptyAnim").empty();
            steps.push_back(Segment(combo ? "reloadSpecialComboEmptyAnim" : "reloadEmptyAnim", combo ? "reloadSpecialComboEmptyTime" : "reloadEmptyTime", 2, "reloadEmptySound", TpReload(true), true));
            return true;
        }
        auto shared = [&](Step s, const char* key) { if (s.sound.empty()) s.sound = SharedSound(key); return s; };
        if (n == "raise") { const char* const key = EmptyKey("emptyRaiseAnim", "raiseAnim"); steps.push_back(shared(Segment(key, *key == 'e' ? "emptyRaiseTime" : "raiseTime", 0.5, "raiseSound", g_tp.raise, true), "raiseWeapon")); return true; }
        if (n == "firstraise") { steps.push_back(shared(Segment("firstRaiseAnim", "firstRaiseTime", 1, "firstRaiseSound", g_tp.firstRaise.empty() ? g_tp.raise : g_tp.firstRaise, true), "firstRaiseWeapon")); return true; }
        if (n == "drop") { const char* const key = EmptyKey("emptyDropAnim", "dropAnim"); Step s = shared(Segment(key, *key == 'e' ? "emptyDropTime" : "dropTime", 0.5, "putawaySound", g_tp.drop, true), "putAway"); s.stay = true; steps.push_back(s); return true; }
        if (n == "melee" && !g_firstPerson && !g_tp.swipe.empty() && FindKnife())
        {
            FromKnife with(true);
            steps.push_back(shared(Segment("meleeAnim", "meleeTime", 0.5, nullptr, g_tp.swipe, true), "meleeWhoosh"));
            return true;
        }
        if (n == "melee" && g_firstPerson && FindKnife())
        {
            {
                FromKnife with(true);
                steps.push_back(shared(Segment("meleeAnim", "meleeTime", 0.5, nullptr, {}, false), "meleeWhoosh"));
                steps.back().knife = true;
            }
            const char* const raise = AnimW("quickRaiseAnim").empty() ? "raiseAnim" : "quickRaiseAnim";
            if (AnimW(raise).empty()) return true;
            steps.push_back(Segment(raise, "quickRaiseTime", 0.25, nullptr, {}, false));
            steps.back().time = Seconds("quickRaiseTime", 0.25);
            return true;
        }
        if (n == "melee") { steps.push_back(shared(Segment("meleeAnim", "meleeTime", 0.8, nullptr, g_tp.melee, true), "meleeWhoosh")); return true; }
        if (n == "meleecharge") { steps.push_back(shared(Segment("meleeChargeAnim", "meleeChargeTime", 0.8, nullptr, g_tp.meleeCharge.empty() ? g_tp.melee : g_tp.meleeCharge, true), "meleeWhoosh")); return true; }
        if (n == "quicktoss") { steps.push_back(Segment("quickTossAnim", "quickTossTime", 0.4, "fireSound", g_tp.fire, true)); return true; }
        if (n == "detonate") { steps.push_back(Segment("detonateAnim", "detonateTime", 0.2, "detonateSound", {}, false)); return true; }
        if (n == "sprint")
        {
            if (!g_firstPerson)
            {
                if (g_tp.sprint.empty()) { why = "no 3P sprint anim for Player Anim Type '" + g_tp.type + "' in gdt.db"; return false; }
                Step s; s.anim = g_tp.sprint; s.loop = true;
                steps.push_back(s);
                return true;
            }
            steps = InLoopOut(EmptyKey("sprintInEmptyAnim", "sprintInAnim"), "sprintInTime", EmptyKey("sprintLoopEmptyAnim", "sprintLoopAnim"), "sprintLoopTime", EmptyKey("sprintOutEmptyAnim", "sprintOutAnim"), "sprintOutTime");
            return true;
        }
        if (n == "slide")
        {
            if (!g_firstPerson)
            {
                if (g_tp.slide.empty()) { why = "no 3P slide anim for Player Anim Type '" + g_tp.type + "' in gdt.db"; return false; }
                Step s; s.anim = g_tp.slide; s.hold = kSlideSeconds;
                steps.push_back(s);
                if (g_tp.slideOut.empty()) return true;
                s.anim = g_tp.slideOut; s.hold = kSlideOutSeconds;
                steps.push_back(s);
                return true;
            }
            if (AnimW("slide_in").empty() && AnimW("slide_loop").empty() && AnimW("slide_out").empty()) { why = g_weaponName + " has no slide anims set"; return false; }
            steps = InLoopOut("slide_in", "slideInTime", "slide_loop", "slideLoopTime", "slide_out", "slideOutTime");
            steps[1].hold = kSlideSeconds - Seconds("slideInTime", 0.2);
            if (steps[1].hold <= 0) steps.erase(steps.begin() + 1);
            return true;
        }
        if (n == "lowready")
        {
            if (!g_firstPerson) { why = "the Low Ready anims are first person only"; return false; }
            if (!HasLowReady()) { why = g_weaponName + " has no Low Ready anims set"; return false; }
            std::vector<Step> all = InLoopOut("lowReadyInAnim", "lowReadyInTime", "lowReadyLoopAnim", "lowReadyLoopTime", "lowReadyOutAnim", "lowReadyOutTime");
            if (IsInspect())   // each part once, a time of 0 leaves it away
            {
                all[1] = Segment("lowReadyLoopAnim", "lowReadyLoopTime", 1, nullptr, {}, false);
                const char* const times[] = {"lowReadyInTime", "lowReadyLoopTime", "lowReadyOutTime"};
                for (int i = 0; i < 3; ++i) if (Num(times[i]) > 0) steps.push_back(all[i]);
                if (steps.empty()) why = g_weaponName + " has no inspect to play, its Low Ready In, Loop and Out times are 0";
                return !steps.empty();
            }
            // a time of 0 leaves the way in or out away
            if (Num("lowReadyInTime") > 0) steps.push_back(all[0]);
            if (!all[1].anim.empty()) steps.push_back(all[1]);
            if (Num("lowReadyOutTime") > 0) steps.push_back(all[2]);
            if (steps.empty()) why = g_weaponName + " has no Low Ready Loop anim and no In or Out time";
            return !steps.empty();
        }
        why = "unknown action '" + name + "'";
        return false;
    }

    void StartStep(bool held = false)
    {
        if (g_step >= g_steps.size()) return;
        Step& s = g_steps[g_step];
        if (s.shot)
        {
            FromMate src(s.mate);
            CountShot(s.mate, held);
            if (g_firstPerson && s.hold <= 0) { const char* const key = FireKey(s.mate, g_ads); s.anim = AnimW(key); s.time = AnimTimer(key); }
        }
        if (s.rechamber)
        {
            g_unchambered = 0;
            // the game asks for three quarters aimed
            if (g_firstPerson && !AnimW("adsRechamberAnim").empty()) s.anim = AnimW(g_adsFrac > 0.75f ? "adsRechamberAnim" : "rechamberAnim");
        }
        g_ejectAt = s.eject;
        g_knifeOn = s.knife;
        if (g_sceneKnife && !s.knife && g_mate.rec) PlaySide("idle");   // the pair's other hand comes back with the gun
        if (!s.anim.empty())
        {
            SwitchAnim(s.anim);
            // a torso anim plays over the body idle, as the game layers them
            if (!g_sceneFirstPerson && IsTorso(s.anim)) ba::previewfix::SetLayer(s.anim, TpIdle());
            g_clip.notes = g_sceneFirstPerson ? std::vector<std::pair<double, char>>() : ClipNotes(s.anim);
            g_clip.dropped = false;
            if (s.atEnd && g_opts && *g_opts) *reinterpret_cast<double*>(*g_opts + kOptsTime) = 1e6;   // the frame hook clamps it
        }
        if (s.shot) { FromMate src(s.mate); ShotSounds(s.mate); }
        else if (!s.sound.empty()) ba::notesounds::PlayAlias(s.sound);
        if (s.flash) { Kick(s.mate, held); Flash(s.mate); }
        if (s.flash && !(g_step + 1 < g_steps.size() && g_steps[g_step + 1].rechamber)) Eject(s.mate);
        if (s.both)
        {
            FromMate src(true);
            CountShot(true, held);
            Flash(true);
            Eject(true);
            ShotSounds(true);
        }
        g_stepStart = ba::playspeed::Ticks();
        if (s.sound.empty() && !s.anim.empty() && g_action != "idle" && g_action != "lowready" && !Lasts(g_action) && g_action.rfind("anim ", 0) != 0) { g_silentCheck = GetTickCount64() + 250; g_silentAnim = s.anim; g_silentAction = g_action; }
        g_atEnd = false;
        g_clampEnd = !s.anim.empty() && !s.loop;
        g_stepOn = true;
    }

    void Run(const std::vector<Step>& steps, const std::string& name)
    {
        g_steps = steps;
        g_step = 0;
        g_action = name;
        g_leaving = false;
        g_stepOn = false;
        if (!g_steps.empty()) StartStep();
    }

    void RefreshLive();
    void SyncLowReady();
    bool BuildStill();
    bool Action(const std::string& name, std::string* why = nullptr)
    {
        RefreshLive();
        if (!g_weapon) { if (why) *why = "no weapon selected"; return false; }
        SyncLowReady();
        const std::string n = Lower(name);
        if (g_still)
        {
            if (n == "idle") return BuildStill();
            if (why) *why = "a camo asset shows the gun at rest";
            return false;
        }
        if (Lasts(n) && n == g_action && !g_leaving && g_stepOn)
        {
            g_leaving = true;   // the way in plays to its end first
            if (g_steps.size() == 1) Run({IdleStep()}, "idle");
            else if (g_steps[g_step].loop && g_step + 1 == g_steps.size()) Run({IdleStep()}, "idle");
            else if (g_steps[g_step].loop) { ++g_step; StartStep(); }
            return true;
        }
        const bool byHand = n == "fire" || IsReload(n), mateToo = !byHand || PlaysMate();
        if (g_firstPerson && g_mate.rec && n == "fire" && mateToo)
        {
            // an anim that moves both hands ends first
            if (!OneHanded(g_action)) Run({IdleStep()}, "idle");
            FireSide();
        }
        // one hand plays, the other goes on with what it does
        if (g_firstPerson && byHand && !PlaysSelected())
        {
            if (!OneHanded(g_action)) Run({IdleStep()}, "idle");
            if (n != "fire") PlaySide(n);
            g_side.linked = false;
            return true;
        }
        if (IsReload(n)) g_unchambered = 0;
        std::vector<Step> steps;
        std::string w;
        if (!MakeAction(name, steps, w)) { if (why) *why = w; Say(w); return false; }
        if (n != "fire" && (mateToo || !OneHanded(g_action))) PlaySide(OneHanded(n) && mateToo ? n : "idle");
        Run(steps, n);
        return true;
    }

    // a single anim from the list, looping at its field's timer, first person
    void PlayAnim(const std::string& anim, const std::string& animKey)
    {
        if (!g_weapon || g_still || anim.empty()) return;
        RefreshLive();
        Step s; s.anim = anim; s.loop = true; s.time = AnimTimer(animKey);
        if (!g_firstPerson) g_firstPerson = true;
        PlaySide("idle");
        Run({s}, "anim " + anim);
    }

    // play speed of the current step's anim: its length over the state timer, 3P within the game's bg_maxWeaponAnimScale (0.66)
    double StepRate(double length)
    {
        if (!g_stepOn || g_step >= g_steps.size() || length <= 0.01) return 1;
        const Step& s = g_steps[g_step];
        if (s.time <= 0 || s.anim.empty() || s.anim != g_sceneAnim) return 1;
        const double r = length / s.time;
        return g_sceneFirstPerson ? r : std::clamp(r, 1 - 0.66, 1 + 0.66);
    }

    void StepTick()
    {
        if (!g_stepOn || g_step >= g_steps.size() || !g_weapon) return;
        uint8_t* o = g_opts ? *g_opts : nullptr;
        static ULONGLONG last = 0;
        const ULONGLONG now = ba::playspeed::Ticks();
        if (o && o[kOptsPaused]) { g_stepStart += last ? now - last : 0; last = now; return; }   // a paused preview stops the step timer
        last = now;
        const Step& s = g_steps[g_step];
        const double elapsed = double(now - g_stepStart) / 1000.0;
        if (g_ejectAt >= 0 && elapsed >= g_ejectAt) { g_ejectAt = -1; Eject(s.mate); }
        const bool chamber = s.shot && g_step + 1 < g_steps.size() && g_steps[g_step + 1].rechamber && RechamberDue();
        const bool more = g_action == "fire" && s.shot && !chamber && (PlaysSelected() || !g_firstPerson) && MoreShots(s.mate);
        if (IsGrenade() && g_action == "fire" && !s.shot && g_trigger && g_step + 1 < g_steps.size()) return;   // a grenade is held with its pin out
        bool done = false;
        if (more || chamber) done = elapsed >= ShotSeconds(s.mate);
        else if (s.hold > 0) done = elapsed >= s.hold;
        else if (!s.loop && !s.stay) done = g_atEnd || s.anim.empty();
        if (!done) return;
        { char b[240]; snprintf(b, sizeof b, "step %zu of %s %s done after %.3f s (hold %.3f, at end %d, aimed %.2f); ", g_step, g_action.c_str(), s.anim.c_str(), elapsed, s.hold, g_atEnd ? 1 : 0, g_adsFrac); g_trace += b; }
        if (g_trace.size() > 4000) g_trace.erase(0, g_trace.size() - 3000);
        if (more)
        {
            const ULONGLONG due = g_stepStart + ULONGLONG(ShotSeconds(s.mate) * 1000);   // the ticks are coarser than a fire time
            StartStep(true);
            g_stepStart = std::max(due, g_stepStart - 100);
            return;
        }
        if (g_leaving && g_step + 1 < g_steps.size() && g_steps[g_step + 1].loop) ++g_step;
        if (s.shot && !chamber && g_step + 1 < g_steps.size()) ++g_step;   // no bolt to work after this shot
        if (s.rechamber && MoreShots(s.mate)) { --g_step; StartStep(true); return; }
        if (++g_step < g_steps.size()) { StartStep(); return; }
        g_stepOn = false;
        if (!OneHanded(g_action)) PlaySide("idle");   // both hands start their idle together
        Run({IdleStep()}, "idle");
    }

    // ---- the awi's anim fields, in its order with its titles ----
    struct AnimField { std::string key, title; };
    std::unordered_map<std::string, std::vector<AnimField>> g_awi;

    std::string PluginDir()
    {
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&PluginDir), &m);
        char p[MAX_PATH] = {};
        GetModuleFileNameA(m, p, MAX_PATH);
        std::string s = p;
        return s.substr(0, s.find_last_of("\\/"));
    }

    const std::vector<AnimField>& AwiFields(const std::string& type)
    {
        auto it = g_awi.find(type);
        if (it != g_awi.end()) return it->second;
        std::vector<AnimField>& out = g_awi[type];
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string root = exe; root = root.substr(0, root.find_last_of("\\/")); root = root.substr(0, root.find_last_of("\\/"));
        std::ifstream f(PluginDir() + "\\deffiles\\" + type + ".awi");
        if (!f) f.open(root + "\\deffiles\\" + type + ".awi");
        if (!f) return out;
        std::stringstream ss; ss << f.rdbuf();
        const std::string text = ss.str();
        static const std::regex re("AddEntry_AssetCombo\\(\\s*\"([A-Za-z0-9_]+)\"\\s*,\\s*\"xanim\"\\s*\\)(\\s*\\.SetTitle\\(\\s*\"([^\"]*)\"\\s*\\))?");
        for (std::sregex_iterator m(text.begin(), text.end(), re), end; m != end; ++m)
            out.push_back({(*m)[1].str(), (*m)[3].matched ? (*m)[3].str() : (*m)[1].str()});
        return out;
    }

    // GDT keys of the type's .awi with their titles, in script order (the property grid lists its entries in the same order)
    std::unordered_map<std::string, std::vector<std::pair<std::string, std::string>>> g_awiKeys;
    std::unordered_map<std::string, std::unordered_map<std::string, double>> g_awiNumbers;   // type -> lower-case key -> default
    const std::vector<std::pair<std::string, std::string>>& AwiKeys(const std::string& type)
    {
        auto it = g_awiKeys.find(type);
        if (it != g_awiKeys.end()) return it->second;
        auto& out = g_awiKeys[type];
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string root = exe; root = root.substr(0, root.find_last_of("\\/")); root = root.substr(0, root.find_last_of("\\/"));
        std::ifstream f(PluginDir() + "\\deffiles\\" + type + ".awi");
        if (!f) f.open(root + "\\deffiles\\" + type + ".awi");
        static const std::regex entry("AddEntry_[A-Za-z]+\\(\\s*\"([A-Za-z0-9_]+)\"\\s*[,)]");
        static const std::regex title("\\.SetTitle\\(\\s*\"([^\"]*)\"");
        static const std::regex number("AddEntry_(?:Float|Int)\\(\\s*\"[A-Za-z0-9_]+\"\\s*,\\s*(-?[0-9.]+)");
        std::string line;
        while (std::getline(f, line))
        {
            std::smatch m, t;
            if (!std::regex_search(line, m, entry)) continue;
            out.emplace_back(Lower(m[1].str()), std::regex_search(line, t, title) ? t[1].str() : m[1].str());
            if (std::regex_search(line, t, number)) g_awiNumbers[type].emplace(Lower(m[1].str()), atof(t[1].str().c_str()));
        }
        return out;
    }
    double AwiDefault(const std::string& type, const std::string& key)
    {
        AwiKeys(type);
        const auto& n = g_awiNumbers[type];
        const auto it = n.find(key);
        return it == n.end() ? 0 : it->second;
    }

    std::string g_liveNote;              // test harness: how the last refresh went
    // the open tab's grid values by lower-case GDT key, empty when another asset is open
    std::unordered_map<std::string, std::string> LiveGrid(const std::string& name, const std::string& type)
    {
        std::unordered_map<std::string, std::string> out;
        g_liveNote = "not the open tab";
        const ULONGLONG t0 = GetTickCount64();
        const ModToolsApeApi* ape = rp::Ape();
        if (!ape || name.empty() || reinterpret_cast<const char*>(&ape->Properties) >= reinterpret_cast<const char*>(ape) + ape->size) return out;
        ModToolsApeAsset cur = {};
        if (!ape->CurrentAsset(rp::self, &cur) || _stricmp(cur.name, name.c_str()) || _stricmp(cur.type, type.c_str())) return out;
        std::string buf(size_t(1) << 20, '\0');
        size_t need = ape->Properties(rp::self, buf.data(), buf.size());
        if (need >= buf.size()) { buf.assign(need + 1, '\0'); need = ape->Properties(rp::self, buf.data(), buf.size()); }
        buf.resize(std::min(need, buf.size()));
        struct Row { std::string title, value, key; };
        std::vector<Row> grid;                                    // in grid order, key from the tooltip's "(key)" APE appends
        size_t at = 0;
        while (at < buf.size())
        {
            size_t nl = buf.find('\n', at); if (nl == std::string::npos) nl = buf.size();
            const std::string ln = buf.substr(at, nl - at);
            at = nl + 1;
            std::vector<std::string> c;
            for (size_t a = 0, b; a <= ln.size(); a = b + 1) { b = ln.find('\t', a); if (b == std::string::npos) b = ln.size(); c.push_back(ln.substr(a, b - a)); }
            if (c.size() < 5) continue;
            Row r{c[2], c[4], {}};
            if (c.size() >= 6 && !c[5].empty() && c[5].back() == ')')
            {
                const size_t o = c[5].rfind('(');
                const std::string k = o == std::string::npos ? std::string() : c[5].substr(o + 1, c[5].size() - o - 2);
                if (!k.empty() && k.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") == std::string::npos) r.key = Lower(k);
            }
            grid.push_back(std::move(r));
        }
        // entries without a key in their tooltip: the next awi key with that title, from where the last match was
        const auto& awi = AwiKeys(type);
        size_t cursor = 0;
        for (const Row& r : grid)
        {
            if (!r.key.empty()) { out.emplace(r.key, r.value); continue; }
            for (size_t k = cursor; k < awi.size(); ++k)
                if (awi[k].second == r.title) { out.emplace(awi[k].first, r.value); cursor = k + 1; break; }
        }
        g_liveNote = std::to_string(grid.size()) + " grid entries, " + std::to_string(awi.size()) + " awi keys, " + std::to_string(GetTickCount64() - t0) + " ms";
        return out;
    }
    // ---- recoil: the weapon's kick, sway and idle fields with its attachments. ----
    ba::recoil::Weapon RecoilOf(bool mate)
    {
        FromMate src(mate);
        ba::recoil::Weapon w{};
        const auto both = [](const char* key) { return std::pair<double, double>(Num((std::string("hip") + key).c_str()), Num((std::string("ads") + key).c_str())); };
        const auto put = [&](double (&to)[2], const char* key) { const auto v = both(key); to[0] = v.first; to[1] = v.second; };
        for (int i = 0; i < 2; ++i)
        {
            const std::string at = i ? "ads" : "hip", sway = i ? "adsSway" : "sway";
            const auto num = [](const std::string& key) { return Num(key.c_str()); };
            const auto kick = [&](const char* of) { const std::string k = at + of; return ba::recoil::Weapon::Kick{num(k + "PitchMin"), num(k + "PitchMax"), num(k + "YawMin"), num(k + "YawMax")}; };
            w.view[i] = kick("ViewKick");
            w.gun[i] = kick("GunKick");
            w.sway[i] = {num(sway + "MaxAngle"), num(sway + "LerpSpeed"), num(sway + "PitchScale"), num(sway + "YawScale"), num(sway + "HorizScale"), num(sway + "VertScale")};
        }
        put(w.minMagnitude, "ViewKickMinMagnitude");
        put(w.centerSpeed, "ViewKickCenterSpeed");
        put(w.accel, "GunKickAccel");
        put(w.speedMax, "GunKickSpeedMax");
        put(w.speedDecay, "GunKickSpeedDecay");
        put(w.staticDecay, "GunKickStaticDecay");
        put(w.reducedBullets, "GunKickReducedKickBullets");
        put(w.reducedPercent, "GunKickReducedKickPercent");
        put(w.idleAmount, "IdleAmount");
        put(w.idleSpeed, "IdleSpeed");
        w.centerScale = 1;
        w.reductionRate = Num("adsRecoilReductionRate");
        w.reductionLimit = Num("adsRecoilReductionLimit");
        w.returnRate = Num("adsRecoilReturnRate");
        w.maxPitch = Num("gunMaxPitch");
        w.maxYaw = Num("gunMaxYaw");
        w.fireTransition = Num("idleSpeedFromFireTransitionTime");
        w.fireTime = Seconds("fireTime", 0.1);
        w.transitionLerp = Num("adsSwayTransitionLerpSpeed");
        w.aims = W("aimDownSight") != "0";
        w.swayView = atoi(W("adsSwayViewInsteadOfGun").c_str()) != 0;
        if (g_equipped[g_fromMate].empty()) return w;

        // an attachment sets a value when it differs from defaultattachment's
        const int type = TypeIndex("attachment");
        uint8_t* const none = Find("defaultattachment", type);
        const auto number = [](uint8_t* rec, const std::string& key)
        {
            const std::string v = Field(rec, key.c_str());
            return v.empty() ? AwiDefault("attachment", Lower(key)) : atof(v.c_str());
        };
        bool hipIdle = false, transition = false, limit = false, swayed[2] = {};
        for (const Equipped& e : g_equipped[g_fromMate])
            for (const std::string& name : e.types)
            {
                uint8_t* rec = Find(name, type);
                if (!rec) continue;
                const auto differs = [&](const char* key) { return number(rec, key) != number(none, key); };
                w.centerScale *= number(rec, "adsViewKickCenterSpeedScale");
                w.idleAmount[1] *= number(rec, "adsIdleAmountScale");
                if (differs("adsRecoilReductionRate")) w.reductionRate = number(rec, "adsRecoilReductionRate");
                if (differs("adsRecoilReductionLimit"))
                {
                    w.reductionLimit = (limit ? w.reductionLimit : 0) + number(rec, "adsRecoilReductionLimit");   // they add up, without the weapon's
                    limit = true;
                }
                if (!hipIdle && differs("hipIdleAmount")) { w.idleAmount[0] = number(rec, "hipIdleAmount"); hipIdle = true; }
                if (!transition && differs("idleSpeedFromFireTransitionTime")) { w.fireTransition = number(rec, "idleSpeedFromFireTransitionTime"); transition = true; }
                if (number(rec, "adsSwayViewInsteadOfGun") != 0) w.swayView = true;
                for (int i = 0; i < 2; ++i)
                {
                    const std::string k = i ? "adsSway" : "sway";
                    if (swayed[i] || number(rec, k + "Override") == 0) continue;
                    swayed[i] = true;
                    w.sway[i] = {number(rec, k + "MaxAngle"), number(rec, k + "LerpSpeed"), number(rec, k + "PitchScale"), number(rec, k + "YawScale"), number(rec, k + "HorizScale"), number(rec, k + "VertScale")};
                    if (i) w.transitionLerp = number(rec, "adsSwayTransitionLerpSpeed");
                }
            }
        return w;
    }
    void ReadRecoil()
    {
        if (!g_weapon || g_still) return;
        const bool left = g_mate.rec && LeftHand();
        const ba::recoil::Weapon mine = RecoilOf(false), other = g_mate.rec ? RecoilOf(true) : ba::recoil::Weapon{};
        ba::recoil::Set(left ? other : mine, g_mate.rec ? left ? &mine : &other : nullptr);
    }

    void RefreshLive()
    {
        if (g_mate.rec) g_mate.rec = Find(g_mate.name, TypeIndex(g_mate.type.c_str()));
        g_live = LiveGrid(g_weapon ? g_weaponName : std::string(), g_weaponType);
        g_emptyOn = g_emptyClip && g_weapon && !g_still && g_firstPerson && HasEmptyState();
        ReadRecoil();
    }

    // ---- the attachments a weapon can have: <Attachment Unique>_<type>, a combined asset is <Attachment Unique>_<type>+<type> ----
    std::vector<std::string> g_attachTypes;                     // the selected weapon's
    std::unordered_map<std::string, std::vector<std::string>> g_attachPick;   // weapon -> the picked types
    std::vector<std::string> Split(const std::string& s, const char* at)
    {
        std::vector<std::string> out;
        for (size_t a = 0; a < s.size();)
        {
            size_t b = s.find_first_of(at, a);
            if (b == std::string::npos) b = s.size();
            if (b > a) out.push_back(s.substr(a, b - a));
            a = b + 1;
        }
        return out;
    }
    std::vector<std::vector<std::string>> AttachmentSets(const std::string& base)
    {
        std::vector<std::vector<std::string>> out;
        const ModToolsApeApi* ape = rp::Ape();
        if (!ape || base.empty()) return out;
        std::vector<ModToolsApeAsset> all(4096);
        all.resize(ape->FindAssets(rp::self, base.c_str(), "attachmentunique", all.data(), all.size()));
        for (const ModToolsApeAsset& a : all)
        {
            const std::string name = Lower(a.name), start = Lower(base) + "_";
            if (name.rfind(start, 0) || name.find('_', start.size()) != std::string::npos) continue;
            const std::vector<std::string> types = Split(name.substr(start.size()), "+");
            if (!types.empty() && types != std::vector<std::string>{"none"}) out.push_back(types);
        }
        return out;
    }

    // which attachments fit together: both rows of attachmentTable.csv list the other, a type without a row fits all
    bool Compatible(const std::string& a, const std::string& b)
    {
        static std::unordered_map<std::string, std::vector<std::string>> table;
        static bool read = false;
        if (!read)
        {
            read = true;
            std::ifstream in(ToolsRoot() + "\\share\\raw\\gamedata\\weapons\\common\\attachmentTable.csv");
            for (std::string line; std::getline(in, line);)
            {
                std::vector<std::string> c(1);
                bool quoted = false;
                for (char ch : line) { if (ch == '"') quoted = !quoted; else if (ch == ',' && !quoted) c.emplace_back(); else c.back() += ch; }
                if (c.size() > 12 && c[1] != "camo" && !c[12].empty()) table[Lower(c[4])] = Split(Lower(c[12]), " ");
            }
        }
        auto lists = [&](const std::string& x, const std::string& y) { const auto it = table.find(x); return it == table.end() || std::find(it->second.begin(), it->second.end(), y) != it->second.end(); };
        return lists(a, b) && lists(b, a);
    }

    // the assets for the picked types, a combined one stands in for the type it belongs to only.
    std::vector<Equipped> Equip(const std::string& base, const std::vector<std::string>& picked)
    {
        std::vector<Equipped> out;
        if (base.empty() || picked.empty()) return out;
        const int kind = TypeIndex("attachmentunique");
        const std::vector<std::vector<std::string>> sets = AttachmentSets(base);
        const auto has = [](const std::vector<std::string>& v, const std::string& t) { return std::find(v.begin(), v.end(), t) != v.end(); };
        std::vector<std::string> covered;   // types whose models an earlier asset brings
        for (const std::string& type : picked)
        {
            uint8_t* const own = Find(base + "_" + type, kind);
            std::string name = base + "_" + type;
            uint8_t* rec = own;
            std::vector<std::string> brings{type};
            for (const auto& set : sets)
            {
                if (set.size() < 2 || !has(set, type) || !std::all_of(set.begin(), set.end(), [&](const std::string& t) { return has(picked, t); })) continue;
                std::string both = base + "_";
                for (const std::string& t : set) both += (&t == &set.front() ? "" : "+") + t;
                uint8_t* const combined = Find(both, kind);
                std::string of = Lower(Field(combined, "attachmenttype"));
                if (!has(set, of)) of = set.front();
                if (!combined || of != type) continue;
                name = both; rec = combined; brings = set;
                break;
            }
            if (!rec) continue;
            const bool shown = !has(covered, type);
            if (shown) covered.insert(covered.end(), brings.begin(), brings.end());
            out.push_back({name, rec, {type}, own ? own : rec, shown});
        }
        return out;
    }
    std::vector<std::string>& Picked() { return g_still ? g_stillPick[g_camoUser] : g_attachPick[g_weaponName]; }
    void SyncEquipped()
    {
        g_equipped[0].clear(); g_equipped[1].clear();
        g_attachTypes.clear();
        if (!g_weapon) return;
        const std::string base = W("attachmentUnique");
        for (const auto& set : AttachmentSets(base))
            for (const std::string& t : set) if (std::find(g_attachTypes.begin(), g_attachTypes.end(), t) == g_attachTypes.end()) g_attachTypes.push_back(t);
        std::sort(g_attachTypes.begin(), g_attachTypes.end());
        std::vector<std::string>& picked = Picked();
        std::sort(picked.begin(), picked.end());
        g_equipped[0] = Equip(base, picked);
        if (g_mate.rec) g_equipped[1] = Equip(Field(g_mate.rec, "attachmentUnique"), picked);
        if (g_still) return;
        for (int i = 0; i < (g_mate.rec ? 2 : 1); ++i)
        {
            FromMate src(i != 0);
            for (const char* key : {"fireSound", "fireSoundPlayer", "fireBurstSound", "fireBurstSoundPlayer", "loopFireSound", "loopFireSoundPlayer"}) ba::notesounds::LoadAlias(W(key));
        }
    }
    std::string EquippedText()
    {
        std::string s;
        for (const Equipped& e : g_equipped[0]) for (const std::string& t : e.types) s += (s.empty() ? "" : " + ") + t;
        return s;
    }

    // The gun as the preview model of APE's xanim preview, with the parts the weapon attaches to it. The View Gun holds the
    // first frame of its Idle, which puts spare parts away, the World Gun its bind pose. APE's xmodel preview draws no attached models.
    bool BuildStill()
    {
        const std::string before = g_stillGun;
        g_stillGun.clear();
        if (!g_weapon || !g_widget) return false;
        bool world = g_stillWorld;
        std::string gun = W(world ? "worldModel" : "gunModel");
        if (gun.empty()) { world = !world; gun = W(world ? "worldModel" : "gunModel"); }
        if (!Find(gun, TypeIndex("xmodel"))) { Say(g_weaponName + ": " + (gun.empty() ? std::string("it sets no gun model") : "its gun model '" + gun + "' is not in gdt.db")); return false; }
        uint8_t* pose = world ? nullptr : Find(AnimW("idleAnim"), g_xanimType);
        const bool bind = !pose;
        if (!pose) pose = Find(kTpIdle, g_xanimType);
        if (!pose) { Say("the anim '" + kTpIdle + "' is not in gdt.db, the gun is not shown"); return false; }
        DropShells();
        g_over = {{"previewModel", gun}, {"previewAttachModel", ""}, {"previewAlignParentTag", ""}, {"previewAlignChildTag", ""}};
        g_overRecord = pose;
        ba::previewfix::SetAttachStill(world);
        // APE fits the camera to the model and keeps its angles: side on at first, then the user's
        float* cam = g_opts && *g_opts ? reinterpret_cast<float*>(*g_opts + kOptsCamOrigin) : nullptr;
        float was[6] = {};
        if (cam && before.empty()) { cam[3] = 0; cam[4] = 90; cam[5] = 0; }
        if (cam) memcpy(was, cam, sizeof was);
        g_inBuild = true;
        DispatchSafe(g_widget, pose);
        g_inBuild = false;
        g_stillFrame = gun != before;
        if (cam && !g_stillFrame) memcpy(cam, was, sizeof was);
        g_stillFit = 2;
        g_stillGun = gun;
        if (bind) ba::previewfix::SetBindPose(Entries());
        else ba::previewfix::HideParked(Entries());
        AttachParts(!world);
        ResetTime();
        g_stillDraw = GetTickCount64() + 3000;
        return true;
    }
    // before each frame: no entry keeps an anim name, so APE plays nothing and every model stays on its first frame
    void HoldStill()
    {
        uint8_t* e = Entries();
        for (int i = 0; e && i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            if (*reinterpret_cast<void**>(entry + kEntryHolder)) SetEntryName(entry, "", 0);
        }
        if (e) *reinterpret_cast<double*>(*g_opts + kOptsTime) = 0.0;
    }

    // after each frame: APE frames and orbits by the gun alone, this counts its parts in
    void FitStill()
    {
        uint8_t* e = Entries();
        if (g_stillGun.empty()) return;
        if (g_stillFit > 0 && ba::previewfix::Placed()) --g_stillFit;
        if (g_stillFit == 0) ba::previewfix::HideParkedModels(e);
        if (g_stillFit == 0 && ba::previewfix::SceneSphere(e, g_stillSphere, g_stillSphere[3]))
        {
            g_stillFit = -1;
            ba::previewfix::SetSphere(e, g_stillSphere, g_stillSphere[3]);
            if (g_stillFrame && g_frameModel) g_frameModel(g_widget);
        }
        if (g_stillFit < 0) ba::previewfix::SetSphere(e, g_stillSphere, g_stillSphere[3]);
    }

    // ---- camos: a weapon's Camo field names a weaponcamotable or one weaponcamo, a camo's number counts through the table ----
    struct Camo { int number; std::string asset; int index; std::string label; };   // index: the camo's place in its weaponcamo, from 1
    struct CamoAsset { std::string name, type; uint8_t* rec = nullptr; } g_camoAsset;  // the open camo asset, none when a weapon is selected
    std::unordered_map<std::string, std::string> g_camoLive;    // its unsaved grid values
    ULONGLONG g_camoLiveAt = 0;
    struct CamoUser { std::string name; uint8_t* rec; std::vector<std::string> with; };   // with: the attachment whose camo it is
    std::vector<CamoUser> g_camoUsers;                          // the weapons that use it
    std::unordered_map<std::string, std::string> g_camoUserPick;   // camo asset -> the weapon picked for it (CamoUserLabel)
    ULONGLONG g_camoUsersMs = 0;                                // test harness: how long the search took
    std::unordered_map<std::string, int> g_camoPick;            // camo asset -> the camo picked in it
    std::vector<Camo> g_camos;                                  // the Camo box
    int g_camo = 0;                                             // the camo number shown, 0 none
    int g_weaponCamo = 0;                                       // the pick that stays from weapon to weapon

    std::string CamoField(uint8_t* rec, const std::string& key)
    {
        if (rec && rec == g_camoAsset.rec && !g_camoLive.empty())
        {
            // the linker reads a switch written as True or False as off, the grid shows both as ticked
            const std::string db = Field(rec, key.c_str());
            const auto it = g_camoLive.find(Lower(key));
            if (it != g_camoLive.end() && db != "True" && db != "False") return it->second;
        }
        return Field(rec, key.c_str());
    }
    std::string CamoKey(int part, int index, const char* key) { return "material" + std::to_string(part) + "_" + std::to_string(index) + "_" + key; }

    // the weaponcamo assets behind a Camo field
    std::vector<std::string> CamoSets(const std::string& name)
    {
        uint8_t* table = Find(name, TypeIndex("weaponcamotable"));
        if (!table) return Find(name, TypeIndex("weaponcamo")) ? std::vector<std::string>{name} : std::vector<std::string>{};
        std::vector<std::string> sets;
        const int n = atoi(CamoField(table, "numCamoTables").c_str());
        for (int i = 1; i <= n && i < 100; ++i)
        {
            char key[32]; snprintf(key, sizeof key, "table_%02d_name", i);
            const std::string set = CamoField(table, key);
            if (!set.empty()) sets.push_back(set);
        }
        return sets;
    }

    std::vector<Camo> CamosOf(const std::string& name)
    {
        std::vector<Camo> out;
        for (const std::string& set : CamoSets(name))
        {
            uint8_t* rec = Find(set, TypeIndex("weaponcamo"));
            const int base = std::max(1, atoi(CamoField(rec, "baseIndex").c_str())), n = atoi(CamoField(rec, "numCamos").c_str());
            for (int c = 1; rec && c <= n && c <= 200; ++c)
            {
                const std::string a = CamoField(rec, CamoKey(1, c, "material")), b = CamoField(rec, CamoKey(2, c, "material"));
                if (a.empty() && b.empty()) continue;
                const int number = base + c - 1;
                out.push_back({number, set, c, std::to_string(number) + "  " + a + (!a.empty() && !b.empty() && a != b ? " + " : "") + (a != b ? b : std::string())});
            }
        }
        return out;
    }

    float CamoNumber(uint8_t* rec, int part, int index, const char* key, float def)
    {
        const std::string v = CamoField(rec, CamoKey(part, index, key));
        return v.empty() ? def : float(atof(v.c_str()));
    }
    float MaterialNumber(uint8_t* rec, const char* key, float def)
    {
        const std::string v = Field(rec, key);
        return v.empty() ? def : float(atof(v.c_str()));
    }
    std::string MaterialImage(uint8_t* rec, const char* key, const char* def)
    {
        const std::string v = Field(rec, key);
        return v.empty() ? def : v;
    }

    // the camo materials of one camo, facts:
    void AddCamo(const std::string& name, int number, std::vector<ba::camopreview::Part>& parts)
    {
        if (g_materialType == -2) g_materialType = TypeIndex("material");
        const ptrdiff_t others = ptrdiff_t(parts.size());
        for (const Camo& camo : CamosOf(name))
        {
            if (camo.number != number) continue;
            uint8_t* rec = Find(camo.asset, TypeIndex("weaponcamo"));
            for (int p = 1; p <= 2; ++p)
            {
                ba::camopreview::Part part;
                part.material = CamoField(rec, CamoKey(p, camo.index, "material"));
                if (part.material.empty()) continue;
                uint8_t* m = Find(part.material, g_materialType);
                if (!m) { Say("camo " + std::to_string(number) + " of " + camo.asset + ": material '" + part.material + "' is not in gdt.db"); continue; }
                const std::string type = Field(m, "materialType");
                part.forward = type.rfind("lit_weapon_camo", 0) != 0;
                part.colorMap = MaterialImage(m, "colorMap", "$white_diffuse");
                part.specMap = MaterialImage(m, "specColorMap", "$specular");
                part.glossMap = MaterialImage(m, "cosinePowerMap", "$white_gloss");
                part.normalMap = MaterialImage(m, "normalMap", "$identitynormalmap");
                part.aoMap = MaterialImage(m, "occMap", "$white_ao");
                part.glossMin = MaterialNumber(m, "glossRangeMin", 0);
                part.glossMax = MaterialNumber(m, "glossRangeMax", 17);
                part.normalHeight = MaterialNumber(m, "normalHeightScale", 1);
                auto num = [&](const char* key, float def) { return CamoNumber(rec, p, camo.index, key, def); };
                part.transX = num("trans_x", 0); part.transY = num("trans_y", 0);
                part.scaleX = num("scale_x", 1); part.scaleY = num("scale_y", 1);
                part.rotation = num("rotation", 0);
                part.useNormal = num("useNormalMap", 0) != 0; part.normalAmount = num("normal_amount", 0);
                part.useGloss = num("useGlossMap", 0) != 0; part.glossBlend = num("gloss_blend", 0);
                if (type == "lit_weapon_camo_detail") part.detailMap = CamoField(rec, CamoKey(p, camo.index, "detail_normal_map"));
                part.detailHeight = num("detail_normal_height", 1);
                part.detailScaleX = num("detail_normal_scale_x", 8); part.detailScaleY = num("detail_normal_scale_y", 8);
                const int bases = int(num("numBaseMaterials", 0));
                for (int b = 1; b <= bases && b <= 32; ++b)
                {
                    ba::camopreview::Base base;
                    base.material = CamoField(rec, CamoKey(p, camo.index, ("base_material_" + std::to_string(b)).c_str()));
                    if (base.material.empty()) continue;
                    uint8_t* bm = Find(base.material, g_materialType);
                    base.mask = CamoField(rec, CamoKey(p, camo.index, ("camo_mask_" + std::to_string(b)).c_str()));
                    if (base.mask.empty()) base.mask = Field(bm, "camoMaskMap");
                    base.normalMap = Field(bm, "normalMap");
                    base.glossMap = Field(bm, "cosinePowerMap");
                    // a pair of guns or an attachment may name the same base material, the first asset counts
                    const bool taken = std::any_of(parts.begin(), parts.begin() + others, [&](const auto& o) {
                        return std::any_of(o.bases.begin(), o.bases.end(), [&](const auto& x) { return !_stricmp(x.material.c_str(), base.material.c_str()); }); });
                    if (!taken) part.bases.push_back(std::move(base));
                }
                if (!part.bases.empty()) parts.push_back(std::move(part));
            }
        }
    }

    std::string CamoSource() { return g_camoAsset.rec ? g_camoAsset.name : W("camo"); }
    void ApplyCamo()
    {
        g_stillDraw = GetTickCount64() + 1000;
        std::vector<ba::camopreview::Part> parts;
        if (g_weapon && g_camo > 0)
        {
            // each model wears its own asset's camo of that number
            std::vector<std::string> sources{CamoSource(), W("camo"), g_mate.rec ? Field(g_mate.rec, "camo") : std::string()};
            for (const auto& equipped : g_equipped) for (const Equipped& e : equipped) if (e.shown) sources.push_back(Field(e.rec, "camo"));
            for (size_t i = 0; i < sources.size(); ++i)
                if (!sources[i].empty() && std::find(sources.begin(), sources.begin() + ptrdiff_t(i), sources[i]) == sources.begin() + ptrdiff_t(i)) AddCamo(sources[i], g_camo, parts);
        }
        if (!ba::camopreview::SetParts(std::move(parts))) Say("this APE build is not recognised, no camos");
    }

    // the weapons whose Camo field reaches a camo asset, straight or through a table
    void FindCamoUsers()
    {
        g_camoUsers.clear();
        const ULONGLONG t0 = GetTickCount64();
        const ModToolsApeApi* ape = rp::Ape();
        if (!ape || !g_camoAsset.rec) return;
        std::unordered_map<std::string, bool> known;
        auto reaches = [&](const std::string& camo)
        {
            if (camo.empty()) return false;
            auto it = known.find(camo);
            if (it == known.end())
            {
                bool hit = !_stricmp(camo.c_str(), g_camoAsset.name.c_str());
                if (!hit && g_camoAsset.type == "weaponcamo") for (const std::string& set : CamoSets(camo)) hit = hit || !_stricmp(set.c_str(), g_camoAsset.name.c_str());
                it = known.emplace(camo, hit).first;
            }
            return it->second;
        };
        auto each = [&](const char* type, auto&& fn)
        {
            std::vector<ModToolsApeAsset> all(4096);
            all.resize(ape->FindAssets(rp::self, "", type, all.data(), all.size()));
            const int index = TypeIndex(type);
            for (const ModToolsApeAsset& a : all) if (uint8_t* rec = Find(a.name, index)) fn(std::string(a.name), rec);
        };
        std::unordered_map<std::string, std::vector<std::vector<std::string>>> byAttachment;   // Attachment Unique -> the types that wear it
        each("attachmentunique", [&](const std::string& name, uint8_t* rec)
        {
            const size_t at = name.rfind('_');
            if (at == std::string::npos || !reaches(Lower(Field(rec, "camo")))) return;
            const std::vector<std::string> types = Split(Lower(name.substr(at + 1)), "+");
            if (types != std::vector<std::string>{"none"}) byAttachment[Lower(name.substr(0, at))].push_back(types);
        });
        for (const char* type : kWeaponTypes)
            each(type, [&](const std::string& name, uint8_t* rec)
            {
                if (Field(rec, "gunModel").empty()) return;
                if (reaches(Lower(Field(rec, "camo")))) g_camoUsers.push_back({name, rec, {}});
                if (byAttachment.empty()) return;
                const auto it = byAttachment.find(Lower(Field(rec, "attachmentUnique")));
                if (it != byAttachment.end()) for (const auto& types : it->second) g_camoUsers.push_back({name, rec, types});
            });
        std::sort(g_camoUsers.begin(), g_camoUsers.end(), [](const CamoUser& a, const CamoUser& b) { return a.name != b.name ? a.name < b.name : a.with < b.with; });
        g_camoUsersMs = GetTickCount64() - t0;
    }
    std::string CamoUserLabel(const CamoUser& u)
    {
        std::string s = u.name;
        for (const std::string& t : u.with) s += (&t == &u.with.front() ? " with " : "+") + t;
        return s;
    }

    // ---- the bar under the preview ----
    struct QtFns
    {
        void* (*addToolBarTitle)(void* mw, const void* title) = nullptr;    // QMainWindow::addToolBar(const QString&)
        void (*addToolBarArea)(void* mw, int area, void* tb) = nullptr;     // QMainWindow::addToolBar(Qt::ToolBarArea, QToolBar*)
        void* (*toolBarAddWidget)(void* tb, void* w) = nullptr;             // QToolBar::addWidget
        void (*toolBarSetMovable)(void* tb, bool) = nullptr;
        void (*setCheckable)(void* button, bool) = nullptr;
        void (*deleteLater)(void* obj) = nullptr;
        void* (*fromUtf8)(void* ret, const char* s, int n) = nullptr;       // QString::fromUtf8, hidden return
        void (*qsDtor)(void* qs) = nullptr;
        void* (*windowTitle)(void* w, void* ret) = nullptr;                 // QWidget::windowTitle, hidden return
        void* (*toUtf8)(const void* qs, void* ret) = nullptr;               // QString::toUtf8, hidden return (QByteArray)
        const char* (*baData)(const void* ba) = nullptr;
        void (*baDtor)(void* ba) = nullptr;
        int (*width)(const void* w) = nullptr;
        bool (*isHidden)(const void* w) = nullptr;
        int* (*buttonHint)(const void* button, int* size) = nullptr;        // QPushButton::sizeHint, hidden return
        int* (*comboHint)(const void* combo, int* size) = nullptr;
        int* (*minimumHint)(const void* w, int* size) = nullptr;            // QWidget::minimumSizeHint
        void (*sendPosted)(void* receiver, int type) = nullptr;             // QCoreApplication::sendPostedEvents
        void (*repaint)(void* w) = nullptr;                                 // QWidget::repaint, at once
        uintptr_t (*winId)(const void* w) = nullptr;
    } qf;

    struct Bar
    {
        ModToolsWidget window = nullptr, toolbar = nullptr, root = nullptr;   // window: the preview's QMainWindow
        ModToolsWidget recoil = nullptr, lowReady = nullptr, empty = nullptr;
        ModToolsWidget fp = nullptr, tp = nullptr, view = nullptr, lens = nullptr, frame = nullptr, dot = nullptr, fovLabel = nullptr, fov = nullptr, fovValue = nullptr, gameFov = nullptr, ads = nullptr, fire = nullptr, list = nullptr, status = nullptr;
        ModToolsWidget arms = nullptr, body = nullptr, armsLabel = nullptr, bodyLabel = nullptr;
        ModToolsWidget hands = nullptr, pairLabel = nullptr, pair = nullptr, environment = nullptr;
        ModToolsWidget how = nullptr, play = nullptr, gunView = nullptr;   // how: the rows of the weapon's view, play: its actions, hidden for a camo asset
        ModToolsWidget camoRow = nullptr, camoLabel = nullptr, camo = nullptr, attachLabel = nullptr, attach = nullptr, attachFirst = nullptr, attachBelow = nullptr, camoWeaponLabel = nullptr, camoWeapon = nullptr;
        const char* environmentShown = nullptr;
        bool tried = false;
        struct Item { ModToolsWidget w; const char* keys; const char* types; };
        struct Toggle { ModToolsWidget w; const char* action; int shown; };
        std::vector<Toggle> toggles;         // the moves that last, down while they do
        std::vector<Item> items;             // shown by the type's fields (SyncItems)
        struct Entry { std::string anim, field; const char* action; };
        std::vector<Entry> entries;          // the rows of the list: one anim with its field, or an action
        std::vector<ModToolsWidget> buttons; // the row of actions
        ModToolsWidget wideRow = nullptr, narrowRow = nullptr;        // the list ends the actions or has a row of its own
        bool narrow = false;
        int least = 0;                       // the bar's least width
        bool filling = false;
    } g_bar;

    bool BindQtFns()
    {
        HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll"), c = GetModuleHandleW(L"Qt5Core64r.dll");
        if (!w || !c) return false;
        qf.addToolBarTitle = reinterpret_cast<decltype(qf.addToolBarTitle)>(GetProcAddress(w, "?addToolBar@QMainWindow@@QEAAPEAVQToolBar@@AEBVQString@@@Z"));
        qf.addToolBarArea = reinterpret_cast<decltype(qf.addToolBarArea)>(GetProcAddress(w, "?addToolBar@QMainWindow@@QEAAXW4ToolBarArea@Qt@@PEAVQToolBar@@@Z"));
        qf.toolBarAddWidget = reinterpret_cast<decltype(qf.toolBarAddWidget)>(GetProcAddress(w, "?addWidget@QToolBar@@QEAAPEAVQAction@@PEAVQWidget@@@Z"));
        qf.toolBarSetMovable = reinterpret_cast<decltype(qf.toolBarSetMovable)>(GetProcAddress(w, "?setMovable@QToolBar@@QEAAX_N@Z"));
        qf.setCheckable = reinterpret_cast<decltype(qf.setCheckable)>(GetProcAddress(w, "?setCheckable@QAbstractButton@@QEAAX_N@Z"));
        qf.deleteLater = reinterpret_cast<decltype(qf.deleteLater)>(GetProcAddress(c, "?deleteLater@QObject@@QEAAXXZ"));
        qf.fromUtf8 = reinterpret_cast<decltype(qf.fromUtf8)>(GetProcAddress(c, "?fromUtf8@QString@@SA?AV1@PEBDH@Z"));
        qf.qsDtor = reinterpret_cast<decltype(qf.qsDtor)>(GetProcAddress(c, "??1QString@@QEAA@XZ"));
        qf.windowTitle = reinterpret_cast<decltype(qf.windowTitle)>(GetProcAddress(w, "?windowTitle@QWidget@@QEBA?AVQString@@XZ"));
        qf.toUtf8 = reinterpret_cast<decltype(qf.toUtf8)>(GetProcAddress(c, "?toUtf8@QString@@QEBA?AVQByteArray@@XZ"));
        qf.baData = reinterpret_cast<decltype(qf.baData)>(GetProcAddress(c, "?constData@QByteArray@@QEBAPEBDXZ"));
        qf.baDtor = reinterpret_cast<decltype(qf.baDtor)>(GetProcAddress(c, "??1QByteArray@@QEAA@XZ"));
        qf.width = reinterpret_cast<decltype(qf.width)>(GetProcAddress(w, "?width@QWidget@@QEBAHXZ"));
        qf.isHidden = reinterpret_cast<decltype(qf.isHidden)>(GetProcAddress(w, "?isHidden@QWidget@@QEBA_NXZ"));
        qf.buttonHint = reinterpret_cast<decltype(qf.buttonHint)>(GetProcAddress(w, "?sizeHint@QPushButton@@UEBA?AVQSize@@XZ"));
        qf.comboHint = reinterpret_cast<decltype(qf.comboHint)>(GetProcAddress(w, "?sizeHint@QComboBox@@UEBA?AVQSize@@XZ"));
        qf.minimumHint = reinterpret_cast<decltype(qf.minimumHint)>(GetProcAddress(w, "?minimumSizeHint@QWidget@@UEBA?AVQSize@@XZ"));
        qf.sendPosted = reinterpret_cast<decltype(qf.sendPosted)>(GetProcAddress(c, "?sendPostedEvents@QCoreApplication@@SAXPEAVQObject@@H@Z"));
        qf.repaint = reinterpret_cast<decltype(qf.repaint)>(GetProcAddress(w, "?repaint@QWidget@@QEAAXXZ"));
        qf.winId = reinterpret_cast<decltype(qf.winId)>(GetProcAddress(w, "?winId@QWidget@@QEBA_KXZ"));
        return qf.addToolBarTitle && qf.addToolBarArea && qf.toolBarAddWidget && qf.deleteLater && qf.fromUtf8 && qf.qsDtor;
    }

    std::string TitleOf(void* w)
    {
        if (!qf.windowTitle || !qf.toUtf8 || !qf.baData || !qf.baDtor) return {};
        void* qs = nullptr; void* ba = nullptr;
        qf.windowTitle(w, &qs);
        qf.toUtf8(&qs, &ba);
        std::string r = qf.baData(&ba);
        qf.baDtor(&ba);
        qf.qsDtor(&qs);
        return r;
    }

    // a bar left by an earlier load of the plugin (hot reload)
    void RemoveOldBars(ModToolsWidget mw)
    {
        std::vector<ModToolsWidget> old;
        for (int i = 0; i < 32; ++i)
        {
            ModToolsWidget tb = rp::host->ui->FindChild(mw, "QToolBar", i);
            if (!tb) break;
            if (TitleOf(tb) == "Weapon preview") old.push_back(tb);
        }
        for (ModToolsWidget tb : old) { rp::host->ui->SetVisible(tb, 0); qf.deleteLater(tb); }
    }

    // the action's name as APE titles the weapon field it plays
    std::string ActionTitle(const std::string& a)
    {
        static const std::pair<const char*, const char*> titles[] = {{"idle", "Idle"}, {"fire", "Fire"}, {"reload", "Reload"}, {"emptyreload", "Reload Empty"},
                                                                     {"raise", "Raise"}, {"firstraise", "First Raise"}, {"drop", "Drop"}, {"sprint", "Sprint"}, {"slide", "Slide"}, {"melee", "Melee"},
                                                                     {"meleecharge", "Melee Charge"}, {"quicktoss", "Quick Toss"}, {"detonate", "Detonate"}};
        if (a == "lowready") return LowReadyTitle();
        for (const auto& [k, t] : titles) if (a == k) return t;
        return a.rfind("anim ", 0) == 0 ? a.substr(5) : a;
    }
    std::string AnimLabel(const std::string& anim)
    {
        return anim.rfind("apeplus_", 0) == 0 ? anim.substr(8) + " (APE+ stock copy)" : anim;
    }
    std::string StatusLine(const std::string& action)
    {
        std::string s = g_weaponName + (g_mate.rec ? " + " + g_mate.name : std::string()) + "  |  " + (g_firstPerson ? "first person" : "third person") + (g_ads ? ", ADS" : "") + "  |  " + ActionTitle(action);
        if (!g_sceneAnim.empty() && g_sceneAnim != ActionTitle(action)) s += ": " + AnimLabel(g_sceneAnim);
        uint8_t* e = Entries();
        const double length = e ? double(LengthSafe(e)) : 0, rate = StepRate(length);
        if (g_sceneKnife) s += " with " + g_knife.name;
        if (const std::string on = EquippedText(); !on.empty()) s += "  |  " + on;
        if (g_camo > 0) s += "  |  camo " + std::to_string(g_camo);
        if (std::abs(rate - 1) >= 0.005)
        {
            char b[96];
            snprintf(b, sizeof b, "  |  %.2f s, anim %.2f s at %.2fx", length / rate, length, rate);
            s += b;
        }
        if (g_firstPerson && g_mate.rec && !g_side.action.empty() && g_side.action != "idle") s += "  |  other hand: " + ActionTitle(g_side.action);
        return s;
    }

    std::string StillStatus()
    {
        std::string s = g_weaponName + "  |  " + (g_stillGun.empty() ? "no gun model" : g_stillGun);
        if (const std::string on = EquippedText(); !on.empty()) s += "  |  " + on;
        if (g_camo > 0) s += "  |  camo " + std::to_string(g_camo);
        return s;
    }

    const std::string kGunViewTip = "The model shown: the View Gun held in first person, or the World Gun others see";
    const std::string kListTip = "Raise, First Raise and Drop as the game plays them, and any anim the weapon sets, played once on its own in first person";
    void SetStatus(const std::string& s, bool problem = false)
    {
        g_status = s;
        g_statusProblem = problem;
        if (!g_bar.status) return;
        const ModToolsUiApi* ui = rp::host->ui;
        ui->SetLabelText(g_bar.status, s.c_str());
        // the line shows only what is wrong, the boxes and their tool tips say the rest
        ui->SetVisible(g_bar.status, problem ? 1 : 0);
        ui->SetToolTip(g_bar.list, (kListTip + (g_still || problem ? "" : "\nPlaying: " + s)).c_str());
        if (g_still) ui->SetToolTip(g_bar.gunView, (kGunViewTip + (g_stillGun.empty() ? "" : "\n" + g_stillGun)).c_str());
    }

    // the FOV slider, the frame and dot boxes, the Settings window can change them too
    void SyncLens()
    {
        static ModToolsWidget synced = nullptr;
        static int fov = 0;
        static bool frame = false, dot = false, view = false, recoil = false;
        if (!g_bar.lens || (synced == g_bar.lens && view == GameView() && fov == ba::gameframe::Fov() && frame == ba::gameframe::On() && dot == ba::gameframe::DotOn() && recoil == g_recoilOn)) return;
        synced = g_bar.lens; view = GameView(); fov = ba::gameframe::Fov(); frame = ba::gameframe::On(); dot = ba::gameframe::DotOn(); recoil = g_recoilOn;
        const ModToolsUiApi* ui = rp::host->ui;
        ui->SliderSetValue(g_bar.fov, fov);
        ui->SetLabelText(g_bar.fovValue, std::to_string(fov).c_str());
        ui->SetChecked(g_bar.frame, frame ? 1 : 0);
        ui->SetChecked(g_bar.dot, dot ? 1 : 0);
        ui->SetChecked(g_bar.recoil, recoil ? 1 : 0);
        for (ModToolsWidget w : {g_bar.fovLabel, g_bar.fov, g_bar.fovValue, g_bar.gameFov}) ui->SetEnabled(w, view ? 1 : 0);
    }
    void SyncItems();
    void FitList(bool move);
    void SyncBar()
    {
        if (!g_bar.root) return;
        const ModToolsUiApi* ui = rp::host->ui;
        ui->SetChecked(g_bar.fp, g_firstPerson ? 1 : 0);
        ui->SetChecked(g_bar.tp, g_firstPerson ? 0 : 1);
        ui->SetVisible(g_bar.view, g_firstPerson ? 1 : 0);   // in third person APE's Frame button does it
        ui->SetVisible(g_bar.lens, g_firstPerson ? 1 : 0);
        SyncLens();
        ui->SetVisible(g_bar.how, g_still ? 0 : 1);
        ui->SetVisible(g_bar.play, g_still ? 0 : 1);
        if (g_still) ui->SetVisible(g_bar.lens, 0);
        for (ModToolsWidget w : {g_bar.armsLabel, g_bar.arms}) ui->SetVisible(w, !g_still && g_firstPerson ? 1 : 0);
        for (ModToolsWidget w : {g_bar.bodyLabel, g_bar.body}) ui->SetVisible(w, !g_still && !g_firstPerson ? 1 : 0);
        if (g_weapon && !g_still) SyncItems();
        FitList(false);
    }

    // an action shows when the weapon type has one of its fields (keys, lower case) and is one of its types ("" = any, "!" = all but)
    void SyncItems()
    {
        const auto& awi = AwiKeys(g_weaponType);
        auto listed = [](const char* list, const std::string& word) { return (" " + std::string(list) + " ").find(" " + word + " ") != std::string::npos; };
        for (const Bar::Item& it : g_bar.items)
        {
            const bool allBut = *it.types == '!';
            bool on = !*it.types || listed(it.types + (allBut ? 1 : 0), g_weaponType) != allBut;
            if (on && !awi.empty()) on = std::any_of(awi.begin(), awi.end(), [&](const auto& k) { return listed(it.keys, k.first); });
            if (it.w == g_bar.lowReady) on = on && g_firstPerson && HasLowReady();
            rp::host->ui->SetVisible(it.w, on ? 1 : 0);
        }
        if (g_bar.lowReady) rp::host->ui->SetButtonText(g_bar.lowReady, LowReadyTitle());
        if (g_bar.empty) rp::host->ui->SetVisible(g_bar.empty, g_firstPerson && HasEmptyState() ? 1 : 0);
    }
    bool g_barHold = false;   // a scene is loading, the bar changes after it
    bool g_barDue = false;    // the bar changed in a dispatch, PaintBar runs at its end
    // the button and the Empty clip box follow edits of the anim fields
    void SyncLowReady()
    {
        if (g_barHold) return;
        static std::string shown;
        const std::string now = g_weaponName + (HasLowReady() ? LowReadyTitle() : "") + (HasEmptyState() ? "|empty" : "");
        if (now == shown || !g_bar.lowReady || g_still) return;
        shown = now;
        SyncItems();
        FitList(false);
    }

    const int kListWidth = 130;              // the least the list needs beside the buttons
    // The list goes below the buttons in a narrow pane. The bar asks for the width of that layout, or it would widen the pane.
    void FitList(bool move)
    {
        if (!g_bar.root || !qf.width || !qf.isHidden || !qf.buttonHint || !qf.comboHint || !qf.minimumHint) return;
        const ModToolsUiApi* ui = rp::host->ui;
        int buttons = 0, least = 0;
        for (ModToolsWidget b : g_bar.buttons)
        {
            if (g_still || qf.isHidden(b)) continue;
            int size[2] = {};
            (b == g_bar.hands ? qf.comboHint : qf.buttonHint)(b, size);
            buttons += size[0] + 6;
        }
        for (ModToolsWidget w : {g_bar.how, g_bar.lens, g_bar.camoRow})
        {
            int size[2] = {};
            if (!qf.isHidden(w)) least = std::max(least, qf.minimumHint(w, size)[0]);
        }
        least = std::max(least, buttons) + 4;
        if (least != g_bar.least) ui->SetMinimumSize(g_bar.root, g_bar.least = least, 0);
        const bool narrow = qf.width(g_bar.toolbar) < buttons + kListWidth + 12;
        if (!move || g_still || narrow == g_bar.narrow) return;
        g_bar.narrow = narrow;
        ui->BoxAddWidget(narrow ? g_bar.narrowRow : g_bar.wideRow, g_bar.list, 1);   // Qt takes it out of the other row
    }

    // While it lives, a native window that is moved or resized leaves the screen as it is until it paints. The outermost one counts.
    class KeepPicture
    {
    public:
        explicit KeepPicture(ModToolsWidget w) : h(w && qf.winId ? reinterpret_cast<HWND>(qf.winId(w)) : nullptr)
        {
            if (h && GetPropW(h, kProp)) h = nullptr;
            if (h) SetPropW(h, kProp, reinterpret_cast<HANDLE>(SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&Proc))));
        }
        ~KeepPicture() { if (h) SetWindowLongPtrW(h, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(RemovePropW(h, kProp))); }
        KeepPicture(const KeepPicture&) = delete;
    private:
        static constexpr const wchar_t* kProp = L"APEPlusKeepPicture";
        static LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM w, LPARAM l)
        {
            const LRESULT r = CallWindowProcW(reinterpret_cast<WNDPROC>(GetPropW(h, kProp)), h, m, w, l);
            if (m == WM_WINDOWPOSCHANGING) reinterpret_cast<WINDOWPOS*>(l)->flags |= SWP_NOCOPYBITS;
            return r;
        }
        HWND h;
    };
    struct KeepBarPicture { KeepPicture bar{g_bar.toolbar}, view{g_widget}; };   // held over every change of the bar: some lay it out at once
    // Lays the bar out, then draws the scene and the bar at once: the old picture stays whole until both are new.
    // Call it after the scene's load, which holds up every paint.
    void PaintBar()
    {
        if (!g_bar.root || !g_widget || !qf.sendPosted || !qf.repaint) return;
        {
            const KeepBarPicture keep;
            const int kLayoutRequest = 76;   // QEvent::LayoutRequest, sent from the inside out
            for (ModToolsWidget w : {g_bar.how, g_bar.lens, g_bar.camoRow, g_bar.play, g_bar.root, g_bar.toolbar, g_bar.window}) qf.sendPosted(w, kLayoutRequest);
        }
        qf.repaint(g_widget);
        qf.repaint(g_bar.toolbar);
    }

    // the pair's controls: which hand plays, and the main weapon to show a shared left hand weapon with
    void SyncPair()
    {
        if (!g_bar.root) return;
        const ModToolsUiApi* ui = rp::host->ui;
        ui->SetVisible(g_bar.hands, g_mate.rec ? 1 : 0);
        const bool pick = g_mains.size() > 1;
        ui->SetVisible(g_bar.pairLabel, pick ? 1 : 0);
        ui->SetVisible(g_bar.pair, pick ? 1 : 0);
        g_bar.filling = true;
        ui->ComboClear(g_bar.pair);
        for (size_t i = 0; pick && i < g_mains.size(); ++i)
        {
            ui->ComboAdd(g_bar.pair, g_mains[i].name.c_str());
            if (g_mains[i].name == g_mate.name) ui->ComboSetCurrent(g_bar.pair, int(i));
        }
        g_bar.filling = false;
    }

    // the camos of the weapon or the open camo asset, and the one to show
    void FindCamos()
    {
        g_camos = CamosOf(CamoSource());
        const int wanted = g_camoAsset.rec ? (g_camoPick.count(g_camoAsset.name) ? g_camoPick[g_camoAsset.name] : g_camos.empty() ? 0 : g_camos.front().number) : g_weaponCamo;
        g_camo = std::any_of(g_camos.begin(), g_camos.end(), [&](const Camo& c) { return c.number == wanted; }) ? wanted : 0;
        ApplyCamo();
    }
    // the Camo box, and the weapons that use the open camo asset
    void SyncCamo()
    {
        if (!g_bar.root) return;
        const ModToolsUiApi* ui = rp::host->ui;
        ui->SetVisible(g_bar.camoRow, g_still && g_camos.empty() ? 0 : 1);
        for (ModToolsWidget w : {g_bar.camoLabel, g_bar.camo}) ui->SetVisible(w, g_camos.empty() ? 0 : 1);
        g_bar.filling = true;
        ui->ComboClear(g_bar.camo);
        ui->ComboAdd(g_bar.camo, "No camo");
        int at = 0;
        for (size_t i = 0; i < g_camos.size(); ++i)
        {
            ui->ComboAdd(g_bar.camo, g_camos[i].label.c_str());
            if (g_camos[i].number == g_camo) at = int(i) + 1;
        }
        ui->ComboSetCurrent(g_bar.camo, at);
        const bool users = g_camoAsset.rec != nullptr;
        ui->SetVisible(g_bar.camoWeaponLabel, users ? 1 : 0);
        ui->SetVisible(g_bar.camoWeapon, users ? 1 : 0);
        ui->SetVisible(g_bar.gunView, users ? 1 : 0);
        ui->ComboClear(g_bar.camoWeapon);
        for (size_t i = 0; users && i < g_camoUsers.size(); ++i)
        {
            const std::string label = CamoUserLabel(g_camoUsers[i]);
            ui->ComboAdd(g_bar.camoWeapon, label.c_str());
            if (label == g_camoUser) ui->ComboSetCurrent(g_bar.camoWeapon, int(i));
        }
        g_bar.filling = false;
    }
    void FillList();
    void Rebuild();
    const std::string kAttachTip = "The attachments of the weapon's Attachment Unique: pick one to put it on or take it off";
    // the Attachments box: its first row says what is on, picking a type puts it on or takes it off
    void SyncAttachments()
    {
        if (!g_bar.root) return;
        const ModToolsUiApi* ui = rp::host->ui;
        // a camo asset's row is full, the box goes below it (Qt takes a widget out of its old row)
        ui->BoxAddWidget(g_still ? g_bar.attachBelow : g_bar.attachFirst, g_bar.attachLabel, 0);
        ui->BoxAddWidget(g_still ? g_bar.attachBelow : g_bar.attachFirst, g_bar.attach, 1);
        const bool none = g_attachTypes.empty();
        const std::string base = W("attachmentUnique");
        for (ModToolsWidget w : {g_bar.attachLabel, g_bar.attach}) ui->SetEnabled(w, none ? 0 : 1);
        ui->SetToolTip(g_bar.attach, !none ? kAttachTip.c_str() : base.empty() ? "This weapon's Attachment Unique field is empty, so it has no attachments"
                                     : ("No attachmentunique asset is named " + base + "_<attachment>").c_str());
        g_bar.filling = true;
        ui->ComboClear(g_bar.attach);
        if (none)
        {
            ui->ComboAdd(g_bar.attach, "None available");
            g_bar.filling = false;
            return;
        }
        const std::string on = EquippedText();
        ui->ComboAdd(g_bar.attach, on.empty() ? "None" : on.c_str());
        ui->ComboAdd(g_bar.attach, "Remove all");
        const std::vector<std::string>& picked = Picked();
        for (const std::string& t : g_attachTypes) ui->ComboAdd(g_bar.attach, ((std::find(picked.begin(), picked.end(), t) != picked.end() ? "[x]  " : "[  ]  ") + t).c_str());
        ui->ComboSetCurrent(g_bar.attach, 0);
        g_bar.filling = false;
    }
    void ShowAttachments()
    {
        SyncEquipped();
        SyncAttachments();
        if (!g_still) FillList();
        Rebuild();
        ApplyCamo();
    }
    // puts a type on, taking off the ones it does not fit with, or takes it off
    void ToggleAttachment(const std::string& type)
    {
        std::vector<std::string>& picked = Picked();
        const auto it = std::find(picked.begin(), picked.end(), type);
        if (it != picked.end()) { picked.erase(it); return; }
        picked.erase(std::remove_if(picked.begin(), picked.end(), [&](const std::string& t) { return !Compatible(t, type); }), picked.end());
        picked.push_back(type);
    }
    // a camo asset keeps the attachment its camo belongs to
    void RemoveAttachments()
    {
        std::vector<std::string>& picked = Picked();
        picked.clear();
        if (g_still) for (const CamoUser& u : g_camoUsers) if (CamoUserLabel(u) == g_camoUser) picked = u.with;
    }
    void PickCamo(int number)
    {
        g_camo = number;
        if (g_camoAsset.rec) g_camoPick[g_camoAsset.name] = number; else g_weaponCamo = number;
        ApplyCamo();
    }

    void FillList()
    {
        if (!g_bar.list || !g_weapon) return;
        const ModToolsUiApi* ui = rp::host->ui;
        g_bar.filling = true;
        ui->ComboClear(g_bar.list);
        g_bar.entries.clear();
        ui->ComboAdd(g_bar.list, "More animations");
        g_bar.entries.push_back({});
        static const struct { const char* title; const char* action; const char* field; } moves[] = {
            {"Raise", "raise", "raiseanim"}, {"First Raise", "firstraise", "firstraiseanim"}, {"Drop", "drop", "dropanim"}};
        const std::vector<AnimField>& fields = AwiFields(g_weaponType);
        for (const auto& m : moves)
            for (const AnimField& f : fields)
            {
                if (Lower(f.key) != m.field) continue;
                const std::string v = W(f.key.c_str());
                ui->ComboAdd(g_bar.list, (m.title + (v.empty() ? std::string() : "  (" + v + ")")).c_str());
                g_bar.entries.push_back({v, f.key, m.action});
            }
        for (const AnimField& f : fields)
        {
            const std::string v = W(f.key.c_str()), key = Lower(f.key);
            if (v.empty() || std::any_of(std::begin(moves), std::end(moves), [&](const auto& m) { return key == m.field; })) continue;
            ui->ComboAdd(g_bar.list, (f.title + "  (" + v + ")").c_str());
            g_bar.entries.push_back({v, f.key, nullptr});
        }
        ui->ComboSetCurrent(g_bar.list, 0);
        g_bar.filling = false;
    }

    void Rebuild()
    {
        if (!g_weapon) return;
        g_sceneAnim.clear();
        std::string why;
        Action("idle", &why);
    }

    void SaveSettings()
    {
        rp::ConfigSet("weaponpreview", "arms", g_set.arms);
        rp::ConfigSet("weaponpreview", "body", g_set.body);
    }

    // the scene in g_firstPerson's view, then the bar
    void SwitchView()
    {
        Rebuild();
        const KeepBarPicture keep;
        SyncBar();
        PaintBar();
    }
    void OnMode(void* user, int on)
    {
        if (!on) return;
        const bool fp = user != nullptr;
        if (fp == g_firstPerson) return;
        g_firstPerson = fp;
        rp::ConfigSet("weaponpreview", "view", fp ? "1p" : "3p");
        SwitchView();
    }
    // the bar's buttons play in a paused preview too
    void Unpause()
    {
        const uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o || !o[kOptsPaused]) return;
        ba::previewbar::ClickPlay();
        if (o[kOptsPaused]) SetPaused(false);
    }
    void Press(const char* action) { if (Action(action)) Unpause(); }
    void OnAction(void* user) { Press(static_cast<const char*>(user)); }
    void OnAds(void*, int on)
    {
        g_ads = on != 0;
        if (!g_weapon) return;
        Unpause();
        const std::string snd = SharedSound(g_ads ? "raiseADSWeapon" : "lowerADSWeapon");
        if (!snd.empty()) ba::notesounds::PlayAlias(snd);
        // 3P aims in from the hip idle (UpdateAds blends, then switches), aiming out starts from the hip idle at once
        if (!g_firstPerson) { g_tpSwitch = false; if (g_ads) return; g_tpAimed = false; }
        if (g_action.empty() || g_action == "idle") Action("idle");
    }
    void OnEmpty(void*, int on)
    {
        g_emptyClip = on != 0;
        if (!g_weapon) return;
        Unpause();
        Action("idle");
    }
    // Fire acts on the press and follows the button while it is down (TriggerTick), a click between two ticks comes in here
    bool g_fireSeen = false, g_triggerTest = false;
    void OnFire(void*)
    {
        if (!g_fireSeen) Press("fire");
        g_fireSeen = false;
    }
    void TriggerTick()
    {
        const bool down = g_bar.fire && rp::host->ui->IsDown(g_bar.fire);
        g_trigger = down || g_triggerTest;
        if (down && !g_fireSeen) Press("fire");
        g_fireSeen = down;
        for (Bar::Toggle& t : g_bar.toggles)
        {
            const int on = g_action == t.action && !g_leaving;
            if (on != t.shown) rp::host->ui->SetChecked(t.w, t.shown = on);
        }
    }
    void OnToggle(void* user)
    {
        for (Bar::Toggle& t : g_bar.toggles) if (t.action == user) t.shown = -1;   // Qt flipped it
        OnAction(user);
    }
    void OnList(void*, int index)
    {
        if (g_bar.filling || index <= 0 || size_t(index) >= g_bar.entries.size()) return;
        const Bar::Entry e = g_bar.entries[size_t(index)];
        g_bar.filling = true;
        rp::host->ui->ComboSetCurrent(g_bar.list, 0);   // the same row can be picked again
        g_bar.filling = false;
        if (e.action) { Press(e.action); return; }
        const bool wasTp = !g_firstPerson;
        PlayAnim(e.anim, e.field);
        Unpause();
        if (!wasTp) return;
        const KeepBarPicture keep;
        SyncBar();
        PaintBar();
    }
    void OnEdit(void* user, int)
    {
        std::string* field = static_cast<std::string*>(user);
        std::string v = rp::EditText(field == &g_set.arms ? g_bar.arms : g_bar.body);
        while (!v.empty() && v.back() == ' ') v.pop_back();
        while (!v.empty() && v.front() == ' ') v.erase(v.begin());
        if (v == *field) return;
        *field = v;
        SaveSettings();
        const bool affects = field == &g_set.arms ? g_firstPerson : !g_firstPerson;
        if (affects) Rebuild();
    }
    void OnHands(void*, int index)
    {
        g_hands = std::clamp(index, 0, 2);
    }
    const char* const kEnvironments[] = {"outdoor", "indoor", "underwater"};
    void SyncEnvironment()
    {
        const char* now = ba::notesounds::Environment();
        if (!g_bar.environment || now == g_bar.environmentShown) return;
        g_bar.environmentShown = now;
        for (int i = 0; i < 3; ++i) if (!strcmp(now, kEnvironments[i])) rp::host->ui->ComboSetCurrent(g_bar.environment, i);
    }
    void OnEnvironment(void*, int index)
    {
        if (index < 0 || index > 2 || !strcmp(ba::notesounds::Environment(), kEnvironments[index])) return;
        ba::notesounds::SetEnvironment(kEnvironments[index]);
        rp::ConfigSet("notesounds", "environment", kEnvironments[index]);
    }
    void OnPair(void*, int index)
    {
        if (g_bar.filling || !g_weapon || index < 0 || size_t(index) >= g_mains.size() || g_mains[size_t(index)].name == g_mate.name) return;
        g_mate = g_mains[size_t(index)];
        g_mateChoice[g_weaponName] = g_mate.name;
        SyncEquipped();
        ResolveTp();
        Rebuild();
        ApplyCamo();
    }
    void OnCamo(void*, int index)
    {
        if (g_bar.filling || !g_weapon || index < 0 || size_t(index) > g_camos.size()) return;
        PickCamo(index ? g_camos[size_t(index) - 1].number : 0);
    }
    void OnAttach(void*, int index)
    {
        if (g_bar.filling || !g_weapon || index < 1 || size_t(index) > g_attachTypes.size() + 1) return;
        if (index == 1) RemoveAttachments(); else ToggleAttachment(g_attachTypes[size_t(index) - 2]);
        ShowAttachments();
    }
    void ShowCamoAgain();
    void OnCamoWeapon(void*, int index)
    {
        if (g_bar.filling || !g_camoAsset.rec || index < 0 || size_t(index) >= g_camoUsers.size()) return;
        const std::string label = CamoUserLabel(g_camoUsers[size_t(index)]);
        if (label == g_camoUser) return;
        g_camoUserPick[g_camoAsset.name] = label;
        ShowCamoAgain();
    }
    void OnGunView(void*, int index)
    {
        if (g_bar.filling || index < 0 || (index == 1) == g_stillWorld) return;
        g_stillWorld = index == 1;
        ShowCamoAgain();
    }
    void OnView(void*) { SetCamera(g_firstPerson); ba::previewinfo::Refresh(); }
    void OnFrame(void*, int on) { ba::gameframe::SetOn(on != 0); }
    void OnRecoil(void*, int on)
    {
        if (g_recoilOn == (on != 0)) return;
        g_recoilOn = on != 0;
        rp::ConfigSet("weaponpreview", "recoil", on ? "1" : "0");
        ba::previewinfo::Refresh();   // a paused preview draws again
    }
    void OnDot(void*, int on) { ba::gameframe::SetDot(on != 0); }
    void OnFov(void*, int fov) { ba::gameframe::SetFov(fov); SyncLens(); }
    void OnGameFov(void*)
    {
        const int fov = ba::gameframe::GameFov(ToolsRoot());
        if (!fov) Say("no FOV in players\\config.ini, the game's default is used");
        ba::gameframe::SetFov(fov ? fov : ba::gameframe::kDefaultFov);
        SyncLens();
    }

    ModToolsWidget Button(ModToolsWidget row, const char* text, const char* action, const char* tip)
    {
        const ModToolsUiApi* ui = rp::host->ui;
        ModToolsWidget b = ui->PushButton(text, g_bar.play);
        if (tip) ui->SetToolTip(b, tip);
        rp::host->OnClicked(rp::self, b, &OnAction, const_cast<char*>(action));
        ui->BoxAddWidget(row, b, 0);
        g_bar.buttons.push_back(b);
        return b;
    }
    bool MakeBar()
    {
        if (g_bar.root) return true;
        if (g_bar.tried) return false;
        g_bar.tried = true;
        const ModToolsUiApi* ui = rp::host->ui;
        if (!ui || !rp::HasUi(&ui->ComboBox) || !BindQtFns()) { rp::Log("weaponpreview: Qt widgets unavailable, no preview bar"); return false; }
        ModToolsWidget dock = ui->FindEditorWidget("PreviewToolBar");
        ModToolsWidget mw = dock ? ui->FindChild(dock, "QMainWindow", 0) : nullptr;
        if (!mw) { rp::Log("weaponpreview: the preview's QMainWindow not found, no preview bar"); return false; }
        RemoveOldBars(mw);
        void* title = nullptr;
        qf.fromUtf8(&title, "Weapon preview", -1);
        void* tb = qf.addToolBarTitle(mw, &title);
        qf.qsDtor(&title);
        if (!tb) return false;
        qf.addToolBarArea(mw, 8, tb);   // Qt::BottomToolBarArea
        if (qf.toolBarSetMovable) qf.toolBarSetMovable(tb, false);
        g_bar.window = mw;
        g_bar.toolbar = tb;
        g_bar.root = ui->Widget(nullptr);
        ModToolsWidget col = ui->VBox(g_bar.root);
        ui->LayoutMargins(col, 2, 2, 2, 2);
        ui->LayoutSpacing(col, 3);
        ModToolsWidget row1 = ui->HBox(), row2 = ui->HBox(), row3 = ui->HBox();
        auto box = [&]
        {
            ModToolsWidget w = ui->Widget(g_bar.root), in = ui->VBox(w);
            ui->LayoutMargins(in, 0, 0, 0, 0);
            ui->LayoutSpacing(in, 3);
            return std::pair<ModToolsWidget, ModToolsWidget>{w, in};
        };
        const auto how = box(), play = box();
        g_bar.how = how.first;
        g_bar.play = play.first;
        ui->BoxAddLayout(how.second, row1, 0);
        ui->BoxAddLayout(play.second, row2, 0);
        ui->BoxAddLayout(play.second, row3, 0);
        ui->BoxAddWidget(col, g_bar.how, 0);
        g_bar.lens = ui->Widget(g_bar.root);
        ModToolsWidget lensCol = ui->VBox(g_bar.lens), lensRow = ui->HBox();
        ui->LayoutMargins(lensCol, 0, 0, 0, 0);
        ui->BoxAddLayout(lensCol, lensRow, 0);
        ui->BoxAddWidget(col, g_bar.lens, 0);
        g_bar.frame = ui->CheckBox("Game screen", g_bar.lens);
        ui->SetToolTip(g_bar.frame, "The edges of the player's 16:9 screen, shown until the camera moves (Reset camera brings them back)");
        rp::host->OnChanged(rp::self, g_bar.frame, &OnFrame, nullptr);
        ui->BoxAddWidget(lensRow, g_bar.frame, 0);
        g_bar.dot = ui->CheckBox("Center dot", g_bar.lens);
        ui->SetToolTip(g_bar.dot, "A dot in the middle of the screen and a cross where the player aims: they part when the animation moves the camera");
        rp::host->OnChanged(rp::self, g_bar.dot, &OnDot, nullptr);
        ui->BoxAddWidget(lensRow, g_bar.dot, 0);
        g_bar.recoil = ui->CheckBox("Recoil", g_bar.lens);
        ui->SetToolTip(g_bar.recoil, "Moves the view and the gun as the game does: view kick and gun kick of each shot, sway behind the kick and the idle wobble, from the weapon's fields and its attachments");
        rp::host->OnChanged(rp::self, g_bar.recoil, &OnRecoil, nullptr);
        ui->BoxAddWidget(lensRow, g_bar.recoil, 0);
        g_bar.fovLabel = ui->Label("FOV", g_bar.lens);
        ui->BoxAddWidget(lensRow, g_bar.fovLabel, 0);
        g_bar.fov = ui->Slider(1, ba::gameframe::kMinFov, ba::gameframe::kMaxFov, g_bar.lens);
        ui->SetToolTip(g_bar.fov, "The game's Field of View option (80 by default). Aiming zooms in by the weapon's ADS focal length. A moved camera has the preview's own FOV until Reset camera");
        ui->SliderSetValue(g_bar.fov, ba::gameframe::Fov());
        rp::host->OnChanged(rp::self, g_bar.fov, &OnFov, nullptr);
        ui->BoxAddWidget(lensRow, g_bar.fov, 1);
        g_bar.fovValue = ui->Label("", g_bar.lens);
        ui->BoxAddWidget(lensRow, g_bar.fovValue, 0);
        g_bar.gameFov = ui->PushButton("My FOV", g_bar.lens);
        ui->SetToolTip(g_bar.gameFov, "The FOV set in your Black Ops III options (players\\config.ini)");
        rp::host->OnClicked(rp::self, g_bar.gameFov, &OnGameFov, nullptr);
        ui->BoxAddWidget(lensRow, g_bar.gameFov, 0);
        g_bar.camoRow = ui->Widget(g_bar.root);
        ModToolsWidget camoCol = ui->VBox(g_bar.camoRow), camoRow = ui->HBox();
        ui->LayoutMargins(camoCol, 0, 0, 0, 0);
        ui->BoxAddLayout(camoCol, camoRow, 0);
        ui->BoxAddWidget(col, g_bar.camoRow, 0);
        g_bar.attachFirst = ui->HBox();
        g_bar.attachBelow = ui->HBox();
        ui->BoxAddLayout(camoRow, g_bar.attachFirst, 1);
        ui->BoxAddLayout(camoCol, g_bar.attachBelow, 0);
        g_bar.attachLabel = ui->Label("Attachments", g_bar.camoRow);
        g_bar.attach = ui->ComboBox(g_bar.camoRow);
        rp::host->OnChanged(rp::self, g_bar.attach, &OnAttach, nullptr);
        ui->BoxAddWidget(g_bar.attachFirst, g_bar.attachLabel, 0);
        ui->BoxAddWidget(g_bar.attachFirst, g_bar.attach, 1);
        g_bar.camoLabel = ui->Label("Camo", g_bar.camoRow);
        ui->BoxAddWidget(camoRow, g_bar.camoLabel, 0);
        g_bar.camo = ui->ComboBox(g_bar.camoRow);
        ui->SetToolTip(g_bar.camo, "The weapon's camos by their number in game (weapon options), drawn over the materials the camo names");
        rp::host->OnChanged(rp::self, g_bar.camo, &OnCamo, nullptr);
        ui->BoxAddWidget(camoRow, g_bar.camo, 1);
        g_bar.camoWeaponLabel = ui->Label("on", g_bar.camoRow);
        g_bar.camoWeapon = ui->ComboBox(g_bar.camoRow);
        ui->SetToolTip(g_bar.camoWeapon, "The weapons that use this camo asset");
        rp::host->OnChanged(rp::self, g_bar.camoWeapon, &OnCamoWeapon, nullptr);
        ui->BoxAddWidget(camoRow, g_bar.camoWeaponLabel, 0);
        ui->BoxAddWidget(camoRow, g_bar.camoWeapon, 1);
        g_bar.gunView = ui->ComboBox(g_bar.camoRow);
        for (const char* t : {"View model", "World model"}) ui->ComboAdd(g_bar.gunView, t);
        ui->ComboSetCurrent(g_bar.gunView, g_stillWorld ? 1 : 0);
        ui->SetToolTip(g_bar.gunView, kGunViewTip.c_str());
        rp::host->OnChanged(rp::self, g_bar.gunView, &OnGunView, nullptr);
        ui->BoxAddWidget(camoRow, g_bar.gunView, 0);
        ui->BoxAddWidget(col, g_bar.play, 0);

        // ---- row 1: how the weapon is shown ----
        g_bar.fp = ui->RadioButton("First person", g_bar.how);
        g_bar.tp = ui->RadioButton("Third person", g_bar.how);
        ui->SetToolTip(g_bar.fp, "The arms and the View Gun, seen from the eye");
        ui->SetToolTip(g_bar.tp, "The body holding the World Gun on its World Model Tag (tag_weapon_right when empty), anims from the Player Anim Type");
        rp::host->OnChanged(rp::self, g_bar.fp, &OnMode, reinterpret_cast<void*>(1));
        rp::host->OnChanged(rp::self, g_bar.tp, &OnMode, nullptr);
        ui->BoxAddWidget(row1, g_bar.fp, 0);
        ui->BoxAddWidget(row1, g_bar.tp, 0);
        g_bar.ads = ui->CheckBox("Aim down sights", g_bar.how);
        ui->SetToolTip(g_bar.ads, "Idle and Fire play aimed: the ADS Up pose and ADS Fire in first person, the ADS anims in third person");
        rp::host->OnChanged(rp::self, g_bar.ads, &OnAds, nullptr);
        ui->BoxAddWidget(row1, g_bar.ads, 0);
        g_bar.empty = ui->CheckBox("Empty clip", g_bar.how);
        ui->SetToolTip(g_bar.empty, "Idle, Raise, Drop and Sprint play their empty versions and Fire is the last shot, where the weapon has an anim of its own for it");
        ui->SetChecked(g_bar.empty, g_emptyClip ? 1 : 0);
        rp::host->OnChanged(rp::self, g_bar.empty, &OnEmpty, nullptr);
        ui->BoxAddWidget(row1, g_bar.empty, 0);
        g_bar.environment = ui->ComboBox(g_bar.how);
        for (const char* t : {"Outdoor sounds", "Indoor sounds", "Underwater sounds"}) ui->ComboAdd(g_bar.environment, t);
        ui->SetToolTip(g_bar.environment, "Where the weapon is heard: only the alias rows whose contexts fit play, as in game (ringoff_plr, water)");
        SyncEnvironment();
        rp::host->OnChanged(rp::self, g_bar.environment, &OnEnvironment, nullptr);
        ui->BoxAddWidget(row1, g_bar.environment, 0);
        g_bar.pairLabel = ui->Label("Right hand", g_bar.how);
        g_bar.pair = ui->ComboBox(g_bar.how);
        ui->SetToolTip(g_bar.pair, "Several weapons use this left hand weapon as their Dual Wield Weapon: the one to show it with");
        rp::host->OnChanged(rp::self, g_bar.pair, &OnPair, nullptr);
        ui->BoxAddWidget(row1, g_bar.pairLabel, 0);
        ui->BoxAddWidget(row1, g_bar.pair, 0);
        ui->BoxAddStretch(row1, 1);
        g_bar.view = ui->PushButton("Reset camera", g_bar.how);
        ui->SetToolTip(g_bar.view, "Camera back to the player's eye");
        rp::host->OnClicked(rp::self, g_bar.view, &OnView, nullptr);
        ui->BoxAddWidget(row1, g_bar.view, 0);

        // ---- what it plays, named like the weapon's anim fields ----
        g_bar.wideRow = row2; g_bar.narrowRow = row3;
        Button(row2, "Idle", "idle", "Ends what plays and goes back to the idle");
        auto item = [&](ModToolsWidget w, const char* keys, const char* types) { g_bar.items.push_back({w, keys, types}); };
        g_bar.hands = ui->ComboBox(g_bar.play);
        for (const char* t : {"Both hands", "Right hand", "Left hand"}) ui->ComboAdd(g_bar.hands, t);
        ui->ComboSetCurrent(g_bar.hands, g_hands);
        ui->SetToolTip(g_bar.hands, "Which weapon of the dual wield pair Fire, Reload and Reload Empty play");
        rp::host->OnChanged(rp::self, g_bar.hands, &OnHands, nullptr);
        ui->BoxAddWidget(row2, g_bar.hands, 0);
        g_bar.buttons.push_back(g_bar.hands);
        g_bar.fire = ui->PushButton("Fire", g_bar.play);
        ui->SetToolTip(g_bar.fire, "Fires on the press. Held, it goes on as the weapon's Fire Type does in the game (Full Auto, Auto Burst, Minigun), a grenade is thrown on release. Bolt Action works the bolt after the shot, Fire Delay comes before it");
        rp::host->OnClicked(rp::self, g_bar.fire, &OnFire, nullptr);
        ui->BoxAddWidget(row2, g_bar.fire, 0);
        g_bar.buttons.push_back(g_bar.fire);
        item(g_bar.fire, "fireanim fireanimleft", "");
        item(Button(row2, "Quick Toss", "quicktoss", "Quick Toss (thrown without holding)"), "quicktossanim", "");
        item(Button(row2, "Detonate", "detonate", "Detonate"), "detonateanim", "grenadeweapon");
        item(Button(row2, "Reload", "reload", "Reload with a round left in the clip. Segmented Reload: Reload Start, a loop per Reload Ammo Add rounds, Reload End"), "reloadanim reloadanimleft", "");
        item(Button(row2, "Reload Empty", "emptyreload", "Reload with an empty clip. Segmented Reload: Reload Empty is the first loop while Reload Start loads nothing, then Reload"), "reloademptyanim reloademptyanimleft", "");
        item(Button(row2, "Melee", "melee", "Melee as the game does it: a weapon without Use As Melee swings the knife, then comes back with its Quick Raise"), "meleeanim", "");
        item(Button(row2, "Melee Charge", "meleecharge", "Melee Charge (the lunge)"), "meleechargeanim", "meleeweapon cybercomweapon");
        auto toggle = [&](const char* text, const char* action, const char* tip)
        {
            ModToolsWidget b = ui->PushButton(text, g_bar.play);
            ui->SetToolTip(b, tip);
            if (qf.setCheckable) { qf.setCheckable(b, true); g_bar.toggles.push_back({b, action, 0}); }
            rp::host->OnClicked(rp::self, b, &OnToggle, const_cast<char*>(action));
            ui->BoxAddWidget(row2, b, 0);
            g_bar.buttons.push_back(b);
            return b;
        };
        item(toggle("Sprint", "sprint", "Sprint in and loop, press again to sprint out"), "sprintloopanim", "");
        item(Button(row2, "Slide", "slide", "The whole slide: in, loop for the rest of the game's 0.75 s, out. Third person has its own slide and way out"), "slide_loop", "");
        g_bar.lowReady = toggle("Low Ready", "lowready", "The weapon's Low Ready anims. An inspect plays once, a low ready loops until you press again");
        item(g_bar.lowReady, "lowreadyloopanim", "");
        g_bar.list = ui->ComboBox(g_bar.play);
        ui->SetToolTip(g_bar.list, kListTip.c_str());
        rp::host->OnChanged(rp::self, g_bar.list, &OnList, nullptr);
        ui->SetMinimumSize(g_bar.list, kListWidth, 0);   // its anims' names would set the least width of the pane
        ui->BoxAddWidget(row2, g_bar.list, 1);

        // ---- the player's model of the view, beside the camo ----
        auto edit = [&](const char* text, std::string* field, const char* tip, ModToolsWidget& label)
        {
            label = ui->Label(text, g_bar.camoRow);
            ui->BoxAddWidget(camoRow, label, 0);
            ModToolsWidget e = ui->LineEdit(field->c_str(), g_bar.camoRow);
            ui->SetToolTip(e, tip);
            rp::host->OnChanged(rp::self, e, &OnEdit, field);
            ba::AttachAssetList(e, "xmodel");
            ui->BoxAddWidget(camoRow, e, 1);
            return e;
        };
        g_bar.arms = edit("Arms model", &g_set.arms, "First person arms (xmodel)", g_bar.armsLabel);
        g_bar.body = edit("Body model", &g_set.body, "Third person body (a full body xmodel)", g_bar.bodyLabel);
        for (ModToolsWidget w : {g_bar.attach, g_bar.camo}) ui->SetMinimumSize(w, 90, 0);

        g_bar.status = ui->Label("", g_bar.root);
        ui->SetWordWrap(g_bar.status, 0);
        ui->BoxAddWidget(col, g_bar.status, 0);
        qf.toolBarAddWidget(tb, g_bar.root);
        SyncBar();
        return true;
    }

    void ShowBar(bool on)
    {
        if (on && !MakeBar()) return;
        if (g_bar.toolbar) rp::host->ui->SetVisible(g_bar.toolbar, on ? 1 : 0);
    }

    // the game's first person view is the arms' tag_camera as the anim poses it.
    float g_view[12] = {};               // the last first person view: origin, forward, left, up
    float g_viewTan[2] = {};             // test harness: the last view's half height and width tangents, any asset
    void AnimCamera(float* view)
    {
        float tag[12];
        if (ba::previewfix::DrawnTagUnmoved(Entries(), "tag_camera", tag)) memcpy(view, tag, sizeof tag);
        memcpy(g_view, view, sizeof g_view);
        if (!g_recoilOn) return;
        // the player's view turns about the eye, the anim's camera motion rides on it
        float turn[9];
        ba::recoil::View(turn);
        for (int r = 0; r < 4; ++r)
            for (int c = 0; c < 3; ++c) view[r * 3 + c] = g_view[r * 3] * turn[c] + g_view[r * 3 + 1] * turn[3 + c] + g_view[r * 3 + 2] * turn[6 + c];
    }

    // APE's 65 degree view is 16:9 high: a pane narrower than 16:9 loses the sides, so the weapon preview fits 16:9 into the pane
    void* g_frameWidget = nullptr;       // apePreviewWidget from the frame hook: the fx camera's window when no weapon was dispatched

    void* hk_ViewOf(int* cam, float* out, float fov)
    {
        if (!g_weapon || g_broken || g_sceneAnim.empty())
        {
            void* r = g_origViewOf(cam, out, fov);
            memcpy(g_viewTan, out + 12, sizeof g_viewTan);
            const float right[3] = {-out[6], -out[7], -out[8]};
            void* widget = g_widget ? g_widget : g_frameWidget;
            void* hwnd = g_winId && widget ? reinterpret_cast<void*>(g_winId(widget)) : nullptr;
            ba::fxplayer::SetCamera(out, out + 3, right, out + 9, out[12], out[13], hwnd);
            return r;
        }
        void* r = g_origViewOf(cam, out, fov);
        const float w = float(cam[0]), h = float(cam[1]);
        if (GameView()) { AnimCamera(out); ba::gameframe::View(w, h, out[12], out[13]); }
        else if (w > 0 && h > 0)
        {
            const float aspect = w / h, tx = tanf(fov * 0.0087266462f);
            const float ty = aspect < 16.0f / 9.0f ? tx / aspect : tx * 0.5625f;
            out[12] = ty;
            out[13] = aspect * ty;
        }
        memcpy(g_viewTan, out + 12, sizeof g_viewTan);
        // origin, forward, left, up, then the two tangents: the fx player projects with it
        const float right[3] = {-out[6], -out[7], -out[8]};
        void* hwnd = g_winId && g_widget ? reinterpret_cast<void*>(g_winId(g_widget)) : nullptr;
        ba::fxplayer::SetCamera(out, out + 3, right, out + 9, out[12], out[13], hwnd);
        return r;
    }

    // ---- dispatch: a weapon gets the scene, anything else turns the weapon preview off ----
    bool IsWeapon(int type, std::string& name)
    {
        for (int i = 0; i < kWeaponTypeCount; ++i)
        {
            if (g_types[i] == -2) g_types[i] = TypeIndex(kWeaponTypes[i]);
            if (type >= 0 && type == g_types[i]) { name = kWeaponTypes[i]; return true; }
        }
        return false;
    }

    // a Dual Wield Weapon name leaves out the mode ending of the weapon that names it, a full name works too
    Mate PairAsset(const std::string& named, const std::string& from)
    {
        std::string ending;
        for (const char* m : {"_zm", "_mp", "_cp", "_sp"})
            if (from.size() > 3 && !_stricmp(from.c_str() + from.size() - 3, m)) ending = from.substr(from.size() - 3);
        for (const std::string& name : {named + ending, named})
            for (const char* type : kWeaponTypes)
                if (uint8_t* rec = named.empty() ? nullptr : Find(name, TypeIndex(type))) return {RecName(rec), type, rec};
        return {};
    }

    // the selected weapon's other half: the Dual Wield Weapon it names, for a left half one of the weapons that name it
    std::string g_mateNote;              // test harness: how long the search took
    void FindMate()
    {
        const ULONGLONG t0 = GetTickCount64();
        g_mate = Mate{};
        g_mains.clear();
        const bool left = LeftHand();
        const std::string named = W("DualWieldWeapon");
        if (left ? named.empty() && g_weaponType.rfind("dualwield", 0) != 0 : named.empty() || W("dualWield") != "1") return;
        const Mate own = PairAsset(named, g_weaponName);
        const ModToolsApeApi* ape = rp::Ape();
        if (left && ape)
            for (const char* type : kWeaponTypes)
            {
                if (!strncmp(type, "dualwield", 9)) continue;
                std::vector<ModToolsApeAsset> all(4096);
                all.resize(ape->FindAssets(rp::self, "", type, all.data(), all.size()));
                const int index = TypeIndex(type);
                for (const ModToolsApeAsset& a : all)
                {
                    uint8_t* rec = Find(a.name, index);
                    const std::string other = Field(rec, "DualWieldWeapon");
                    if (!other.empty() && !Field(rec, "idleAnim").empty() && !_stricmp(PairAsset(other, a.name).name.c_str(), g_weaponName.c_str())) g_mains.push_back({a.name, type, rec});
                }
            }
        g_mate = own;
        if (left && !g_mains.empty())
        {
            // the main weapon it names comes first, unless another was picked
            std::sort(g_mains.begin(), g_mains.end(), [&](const Mate& a, const Mate& b) { return (a.name != own.name) != (b.name != own.name) ? a.name == own.name : a.name < b.name; });
            g_mate = g_mains.front();
            const auto pick = g_mateChoice.find(g_weaponName);
            for (const Mate& m : g_mains) if (pick != g_mateChoice.end() && m.name == pick->second) g_mate = m;
        }
        g_mateNote = std::to_string(GetTickCount64() - t0) + " ms, " + std::to_string(g_mains.size()) + " mains";
        const std::string key = g_weaponName + "|" + named;
        if (!g_mate.rec && std::find(g_mateTold.begin(), g_mateTold.end(), key) == g_mateTold.end())
        {
            g_mateTold.push_back(key);
            Say(g_weaponName + ": " + (named.empty() ? std::string("no weapon uses it as its Dual Wield Weapon") : "its Dual Wield Weapon '" + named + "' is not in gdt.db") + ", one gun is shown");
        }
    }

    void LeaveScene();
    // true when the bar is to be hidden
    bool Deactivate()
    {
        g_camoAsset = CamoAsset{};
        g_camoLive.clear();
        g_camo = 0;
        ba::camopreview::SetParts({});
        if (!g_weapon && !g_overRecord) return false;
        LeaveScene();
        return true;
    }
    void LeaveScene()
    {
        g_still = false;
        g_stillGun.clear();
        g_mate = Mate{};
        g_mains.clear();
        g_equipped[0].clear(); g_equipped[1].clear();
        g_mateGun = nullptr;
        g_side = SidePlay{};
        ba::previewfix::ClearSide();
        g_weapon = nullptr;
        g_camWeapon = nullptr;   // the next asset's preview moves the camera
        g_overRecord = nullptr;
        g_weaponName.clear(); g_weaponType.clear(); g_action.clear();
        g_steps.clear();
        g_stepOn = false;
        g_sceneAnim.clear();
        ba::fxplayer::StopAll();
        DropShells();
        ba::previewfix::ClearLayers();
        ba::previewfix::ClearAds(); g_adsSet = false; g_adsFrac = 0; g_adsUpWeight = 0;
        ba::previewfix::SetMoved(nullptr, nullptr);
        ba::recoil::Reset();
        ba::previewfix::SetAttachStill(false);
    }

    // melee and grenade idles hold the hands out of view, so selecting one plays what it does once
    std::string ShowAction()
    {
        if (!g_firstPerson) return {};
        const std::string idle = AnimW("idleAnim");
        auto plays = [&](const char* key) { const std::string a = W(key); return !a.empty() && a != idle && Find(a, g_xanimType); };
        if (g_weaponType == "meleeweapon") return plays("meleeAnim") ? "melee" : "";
        if (IsGrenade()) return plays("fireAnim") ? "fire" : plays("raiseAnim") ? "raise" : "";
        return {};
    }

    // a selected weaponcamotable or weaponcamo, with the weapons that use it
    bool IsCamo(uint8_t* rec)
    {
        const int type = RecType(rec);
        const bool table = type >= 0 && type == TypeIndex("weaponcamotable");
        if (!table && (type < 0 || type != TypeIndex("weaponcamo"))) return false;
        g_camoAsset = CamoAsset{RecName(rec), table ? "weaponcamotable" : "weaponcamo", rec};
        FindCamoUsers();
        g_camoLive = LiveGrid(g_camoAsset.name, g_camoAsset.type);
        g_camoLiveAt = GetTickCount64();
        return true;
    }

    // the whole bar for a newly picked asset, called once its scene stands
    void FillBar(bool list)
    {
        g_barHold = false;
        if (!MakeBar()) return;
        const KeepBarPicture keep;
        ShowBar(true);
        if (list) { SyncItems(); FillList(); }
        SyncPair();
        SyncCamo();
        SyncAttachments();
        SyncBar();
        g_barDue = true;
    }

    // a camo asset on one of the weapons that use it: the gun alone, with the picked attachments, at first the one whose camo it is
    void ShowStill(uint8_t* rec, const std::string& type, const std::vector<std::string>& with, uint8_t* selected)
    {
        if (g_xanimType == -2) g_xanimType = TypeIndex("xanim");
        const std::string gun = g_still ? g_stillGun : std::string();
        LeaveScene();
        g_still = true;
        g_stillGun = gun;
        g_knifeOn = g_sceneKnife = false;
        ba::previewfix::SetGrip(nullptr, nullptr);
        g_stillPick.emplace(g_camoUser, with);
        g_weapon = rec;
        g_weaponType = type;
        g_weaponName = RecName(rec);
        RefreshLive();
        SyncEquipped();
        FindCamos();
        if (!BuildStill()) g_origDispatch(g_widget, selected);
        FillBar(false);
        SetStatus(StillStatus(), g_stillGun.empty());
    }

    void DispatchInner(void* widget, uint8_t* rec)
    {
        g_widget = widget;
        ++g_dispatches;
        g_lastType = rec ? RecType(rec) : -9;
        g_dispLog += (rec ? RecName(rec) : std::string("null")) + ":" + std::to_string(g_lastType) + " ";
        if (g_dispLog.size() > 600) g_dispLog.erase(0, 300);
        std::string type;
        uint8_t* const selected = rec;
        g_camoAsset = CamoAsset{};
        g_camoLive.clear();
        if (g_on && rec && IsCamo(rec))
        {
            const CamoUser* user = g_camoUsers.empty() ? nullptr : &g_camoUsers.front();
            for (const CamoUser& u : g_camoUsers) if (CamoUserLabel(u) == g_camoUserPick[g_camoAsset.name]) user = &u;
            rec = user ? user->rec : nullptr;
            g_camoUser = user ? CamoUserLabel(*user) : std::string();
            if (!rec) Say(g_camoAsset.name + ": no weapon uses this camo, nothing to show it on");
            else if (IsWeapon(RecType(rec), type)) { ShowStill(rec, type, user->with, selected); return; }
        }
        if (!g_on || !rec || !IsWeapon(RecType(rec), type))
        {
            const bool shown = Deactivate();
            g_origDispatch(widget, selected);
            if (!shown) return;
            const KeepBarPicture keep;
            ShowBar(false);
            g_barDue = true;
            return;
        }
        if (g_xanimType == -2) g_xanimType = TypeIndex("xanim");
        if (g_still) LeaveScene();
        const bool same = rec == g_weapon;
        g_weapon = rec;
        g_weaponType = type;
        g_weaponName = RecName(rec);
        g_mate = Mate{};
        g_equipped[0].clear(); g_equipped[1].clear();
        RefreshLive();
        FindMate();
        SyncEquipped();
        ResolveTp();
        g_sceneAnim.clear();
        if (!same) { g_ads = false; g_tpAimed = false; g_unchambered = 0; }
        g_barHold = true;
        if (!same && g_bar.ads) rp::host->ui->SetChecked(g_bar.ads, 0);
        FindCamos();
        std::string why;
        g_status.clear();
        if (!Action("idle", &why) || g_sceneAnim.empty())
        {
            g_overRecord = nullptr;
            g_origDispatch(widget, selected);
            if (why.empty()) why = g_status;
            FillBar(!same);
            SetStatus(g_weaponName + ": no Idle anim to show" + (why.empty() ? "" : " (" + why + ")"), true);
            return;
        }
        SetStatus(StatusLine("idle"));
        const std::string show = same ? std::string() : ShowAction();
        if (!show.empty()) Action(show);
        FillBar(!same);
        SetStatus(g_status, g_statusProblem);   // a new bar has no line yet
    }

    void ShowCamoAgain() { if (g_widget && g_camoAsset.rec) DispatchInner(g_widget, g_camoAsset.rec); }

    // an edit in the open camo asset shows at once
    void SyncCamoLive()
    {
        if (!g_camoAsset.rec || GetTickCount64() - g_camoLiveAt < 1000) return;
        std::unordered_map<std::string, std::string> now = LiveGrid(g_camoAsset.name, g_camoAsset.type);
        g_camoLiveAt = GetTickCount64();
        if (now.empty() || now == g_camoLive) return;
        g_camoLive = std::move(now);
        FindCamos();
        SyncCamo();
    }

    // runs inside APE's selection handling, outside the host's isolation: an exception here turns the weapon preview off
    bool DispatchGuarded(void* widget, uint8_t* rec)
    {
        __try { DispatchInner(widget, rec); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { g_broken = true; return false; }
    }
    // APE drops a selection until its renderer has started, image loads assert before that.
    bool RendererReady() { return *g_gfxThread && WaitForSingleObject(*g_gfxThread, 0) == WAIT_OBJECT_0 && !*g_gfxFailed; }

    void hk_Dispatch(void* widget, uint8_t* rec)
    {
        if (g_inBuild || !RendererReady()) { g_origDispatch(widget, rec); return; }
        if (g_broken) g_origDispatch(widget, rec);
        else if (!DispatchGuarded(widget, rec))
        {
            rp::Log("weaponpreview: exception in the weapon preview, off until the plugin reloads");
            g_weapon = nullptr; g_overRecord = nullptr; g_inBuild = g_barHold = false;
            g_origDispatch(widget, rec);
        }
        ba::texstream::Settle();
        if (g_barDue && !g_broken) PaintBar();
        g_barDue = false;
    }

    bool StartsFunction(void* target)
    {
        DWORD64 base = 0;
        PRUNTIME_FUNCTION fn = target ? RtlLookupFunctionEntry(DWORD64(target), &base, nullptr) : nullptr;
        return fn && DWORD64(fn->BeginAddress) + base == DWORD64(target);
    }

    ClockFn ResolveClock()
    {
        const uint8_t* p = static_cast<const uint8_t*>(Ape(kClockCall));
        if (!p || p[0] != 0xFF || p[1] != 0x15) return nullptr;
        const int32_t rel = *reinterpret_cast<const int32_t*>(p + 2);
        return *reinterpret_cast<ClockFn const*>(p + 6 + rel);
    }

    float LengthSafe(uint8_t* e)
    {
        __try { return g_length(e); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }
}

static void InstallHooks();
static bool g_hooksTried = false;

void Install()
{
    g_on = rp::ConfigGetBool("weaponpreview", "enabled", true);
    g_set.arms = rp::ConfigGet("weaponpreview", "arms", g_set.arms.c_str());
    g_recoilOn = rp::ConfigGetBool("weaponpreview", "recoil", true);
    g_set.body = rp::ConfigGet("weaponpreview", "body", g_set.body.c_str());
    g_firstPerson = rp::ConfigGet("weaponpreview", "view", "1p") != "3p";
    g_set.grip = rp::ConfigGetBool("weaponpreview", "hand_grip_ik", true);
    g_fxOn = rp::ConfigGetBool("weaponpreview", "fx", true);
    ba::gameframe::Install();
    if (g_on) InstallHooks();
    else rp::Log("weaponpreview: off (enabled=0), no hooks installed");
}

static bool g_apiTried = false, g_apiFound = false, g_viewHooked = false, g_fxTried = false, g_fxReady = false;

// APE's functions and globals the preview code calls, resolved once
static bool ResolveApi()
{
    if (g_apiTried) return g_apiFound;
    g_apiTried = true;
    void* dispatch = Ape(kDispatch);
    void* rawGet = Ape(kRawGet);
    void* viewOf = Ape(kViewOf);
    g_assign = reinterpret_cast<AssignFn>(Ape(kAssign));
    g_intern = reinterpret_cast<InternFn>(Ape(kIntern));
    g_typeIndex = reinterpret_cast<TypeIndexFn>(Ape(kTypeIndex));
    g_field = reinterpret_cast<FieldFn>(Ape(kField));
    g_lookup = reinterpret_cast<LookupFn>(Ape(kLookup));
    g_length = reinterpret_cast<LengthFn>(Ape(kLength));
    g_setAnim = reinterpret_cast<SetAnimFn>(Ape(kSetAnim));
    g_db = static_cast<void**>(Ape(kDb));
    g_opts = static_cast<uint8_t**>(Ape(kOpts));
    g_gfxThread = static_cast<HANDLE*>(Ape(kGfxThread));
    g_gfxFailed = static_cast<const uint8_t*>(Ape(kGfxFailed));
    g_clock = ResolveClock();
    g_attach = reinterpret_cast<AttachFn>(Ape(kAttach));
    if (void* f = Ape(kFrameModel); StartsFunction(f)) g_frameModel = reinterpret_cast<decltype(g_frameModel)>(f);
    if (HMODULE qw = GetModuleHandleW(L"Qt5Widgets64r.dll")) g_winId = reinterpret_cast<decltype(g_winId)>(GetProcAddress(qw, "?effectiveWinId@QWidget@@QEBA_KXZ"));
    g_apiFound = StartsFunction(dispatch) && StartsFunction(rawGet) && StartsFunction(viewOf) && StartsFunction(reinterpret_cast<void*>(g_assign))
              && StartsFunction(reinterpret_cast<void*>(g_intern)) && StartsFunction(reinterpret_cast<void*>(g_typeIndex))
              && StartsFunction(reinterpret_cast<void*>(g_field)) && StartsFunction(reinterpret_cast<void*>(g_lookup))
              && StartsFunction(reinterpret_cast<void*>(g_length)) && StartsFunction(reinterpret_cast<void*>(g_setAnim))
              && g_db && g_opts && g_gfxThread && g_gfxFailed && g_clock;
    return g_apiFound;
}

// the camera detour feeds the fx player every frame; one detour for the weapon preview and the notetrack fx
static bool HookView()
{
    if (g_viewHooked) return true;
    if (!ResolveApi()) return false;
    g_viewHooked = rp::host->Detour(rp::self, Ape(kViewOf), reinterpret_cast<void*>(&hk_ViewOf), reinterpret_cast<void**>(&g_origViewOf)) != 0;
    return g_viewHooked;
}

bool EnsureFx()
{
    if (g_fxTried) return g_fxReady;
    g_fxTried = true;
    if (!HookView()) { rp::Log("weaponpreview: %s, no fx player", g_apiFound ? "camera detour FAILED" : "APE binary not recognised"); return false; }
    ba::fxplayer::SetResolver(&ResolveMaterial);
    ba::fxplayer::SetBeamResolver(&ResolveBeam);
    g_fxReady = ba::fxplayer::Install();
    if (g_fxReady) ba::fxlights::Install();
    const uint8_t* clears[2] = {static_cast<const uint8_t*>(Ape(kClearSkeleton)), static_cast<const uint8_t*>(Ape(kClearFrameNumber))};
    const bool known = clears[0] && clears[1] && *clears[0] == 0xE8 && *clears[1] == 0xE8;
    if (!known) rp::Log("weaponpreview: APE's overlay depth clears not found, fx may show over the models");
    ba::fxplayer::SetOverlayClears(known ? clears[0] + 5 : nullptr, known ? clears[1] + 5 : nullptr);
    return g_fxReady;
}

// the APE detours and the fx player, only while the feature is on (enabled=1, or "weaponpreview on")
static void InstallHooks()
{
    if (g_ready || g_hooksTried) return;
    g_hooksTried = true;
    const bool found = ResolveApi();
    if (found)
        g_ready = HookView()
               && rp::host->Detour(rp::self, Ape(kDispatch), reinterpret_cast<void*>(&hk_Dispatch), reinterpret_cast<void**>(&g_origDispatch))
               && rp::host->Detour(rp::self, Ape(kRawGet), reinterpret_cast<void*>(&hk_RawGet), reinterpret_cast<void**>(&g_origRawGet));
    if (g_ready && g_fxOn) EnsureFx();
    rp::Log("weaponpreview: %s", !found ? "APE binary not recognised, off" : g_ready ? "detours ok" : "detour FAILED");
}

// the player anim scripts load one per idle tick once APE is up, a first weapon click then finds them ready
static void WarmTick()
{
    static ULONGLONG next = GetTickCount64() + 3000;
    static bool done = false;
    if (done || !g_ready || GetTickCount64() < next) return;
    next = GetTickCount64() + 100;
    done = ba::playeranim::Warm(ba::playeranim::Dirs(ToolsRoot(), rp::ConfigGet("weaponpreview", "playeranim", ""), ShippedScripts()));
}

namespace { void SyncGripLive(); }

void Tick()
{
    FireLoopTick();
    WarmTick();
    ba::gameframe::Tick();
    if (!g_ready || !g_weapon) return;
    SyncLens();
    SyncEnvironment();   // the Settings window can change it too
    SyncCamoLive();
    SyncGripLive();
    FitList(true);
    if (g_still)
    {
        if (const std::string s = StillStatus(); s != g_status) SetStatus(s, g_stillGun.empty());
        const ULONGLONG now = GetTickCount64();
        if ((now < g_stillDraw || (g_stillFit >= 0 && now < g_settleEnd)) && g_opts && *g_opts && (*g_opts)[kOptsPaused]) RedrawPreview();
        return;
    }
    if (g_silentCheck && GetTickCount64() >= g_silentCheck)
    {
        g_silentCheck = 0;
        const std::string key = g_weaponName + "|" + g_silentAction + "|" + (g_firstPerson ? "1" : "3");
        if (ba::notesounds::SoundNoteCount() == 0 && std::find(g_silentTold.begin(), g_silentTold.end(), key) == g_silentTold.end())
        {
            g_silentTold.push_back(key);
            Say(g_weaponName + " " + g_silentAction + ": no sound to play, the weapon's sound field for it is empty and " + g_silentAnim
                + " has no sound notes (GDT Sound notes or exported sndnt# notetracks)");
        }
    }
    if (g_tpSwitch)
    {
        g_tpSwitch = false;
        if (g_ads && !g_firstPerson && g_action == "idle") { g_tpAimed = true; Action("idle"); }
    }
    WarmShot();
    TriggerTick();
    StepTick();
    SideTick();
    if (g_settle && g_opts && *g_opts && (*g_opts)[kOptsPaused]) RedrawPreview();
    if (g_weapon && g_stepOn && g_step < g_steps.size())
    {
        const std::string s = StatusLine(g_action);
        if (s != g_status && !(g_statusProblem && g_action == "idle")) SetStatus(s);
    }
}

void Shutdown()
{
    ba::gameframe::Shutdown();
    DropShells();
    g_overRecord = nullptr;
    ba::camopreview::Shutdown();
    ba::fxlights::Shutdown();
    ba::fxplayer::Shutdown();
    if (g_bar.toolbar && qf.deleteLater) { rp::host->ui->SetVisible(g_bar.toolbar, 0); qf.deleteLater(g_bar.toolbar); }
    g_bar = Bar{};
}

// ---- ADS anims from their source exports: bones local to their nearest exported ancestor, as the linker converts them ----
namespace
{
    struct ExportCache
    {
        std::string path, arms;
        FILETIME stamp{};
        ULONGLONG checked = 0;
        bool ok = false;
        ba::previewfix::AdsTracks tracks;
        std::string why;
    };
    std::unordered_map<std::string, ExportCache> g_exports;   // anim name -> its export tracks
    bool g_exportsChanged = false;

    std::string ToolsRoot()
    {
        char exe[MAX_PATH] = {};
        GetModuleFileNameA(nullptr, exe, MAX_PATH);
        std::string root = exe;
        root = root.substr(0, root.find_last_of("\\/"));
        return root.substr(0, root.find_last_of("\\/"));
    }

    void QuatFromMatrix(const float m[3][3], float* q)
    {
        const float t = m[0][0] + m[1][1] + m[2][2];
        if (t > 0) { const float s = std::sqrt(t + 1) * 2; q[3] = s / 4; q[0] = (m[2][1] - m[1][2]) / s; q[1] = (m[0][2] - m[2][0]) / s; q[2] = (m[1][0] - m[0][1]) / s; }
        else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) { const float s = std::sqrt(1 + m[0][0] - m[1][1] - m[2][2]) * 2; q[3] = (m[2][1] - m[1][2]) / s; q[0] = s / 4; q[1] = (m[0][1] + m[1][0]) / s; q[2] = (m[0][2] + m[2][0]) / s; }
        else if (m[1][1] > m[2][2]) { const float s = std::sqrt(1 + m[1][1] - m[0][0] - m[2][2]) * 2; q[3] = (m[0][2] - m[2][0]) / s; q[0] = (m[0][1] + m[1][0]) / s; q[1] = s / 4; q[2] = (m[1][2] + m[2][1]) / s; }
        else { const float s = std::sqrt(1 + m[2][2] - m[0][0] - m[1][1]) * 2; q[3] = (m[1][0] - m[0][1]) / s; q[0] = (m[0][2] + m[2][0]) / s; q[1] = (m[1][2] + m[2][1]) / s; q[2] = s / 4; }
        float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
        len = len > 0 ? 1.0f / std::sqrt(len) : 1.0f;
        const float sgn = q[3] < 0 ? -len : len;
        for (int c = 0; c < 4; ++c) q[c] *= sgn;
    }

    bool BuildExportTracks(const std::string& path, ExportCache& c)
    {
        ba::xanimbin::Export ex;
        if (!ba::xanimbin::Load(path, ex, c.why)) return false;
        std::vector<std::pair<std::string, std::string>> h;
        if (!ba::previewfix::Hierarchy(Entries(), h)) { c.why = "no arms hierarchy"; return false; }
        const std::unordered_map<std::string, std::string> parent(h.begin(), h.end());
        std::unordered_map<std::string, size_t> index;
        for (size_t b = 0; b < ex.bones.size(); ++b) if (!ex.bones[b].empty()) index[ex.bones[b]] = b;
        for (size_t b = 0; b < ex.bones.size(); ++b)
        {
            auto pit = parent.find(ex.bones[b]);
            if (pit == parent.end()) continue;
            std::string a = pit->second;
            while (!a.empty() && !index.count(a)) { auto q = parent.find(a); a = q == parent.end() ? std::string() : q->second; }
            if (a.empty()) continue;   // a root of the export: the converter drops it
            const size_t ai = index[a];
            std::vector<ba::previewfix::AdsKey> keys;
            for (const auto& frame : ex.frames)
            {
                const ba::xanimbin::Pose& P = frame[ai];
                const ba::xanimbin::Pose& B = frame[b];
                if (!P.set || !B.set) continue;
                float m[3][3];
                for (int i = 0; i < 3; ++i)
                    for (int j = 0; j < 3; ++j) m[i][j] = P.axis[i][0] * B.axis[j][0] + P.axis[i][1] * B.axis[j][1] + P.axis[i][2] * B.axis[j][2];
                ba::previewfix::AdsKey k{};
                QuatFromMatrix(m, k.q);
                const float d[3] = {B.o[0] - P.o[0], B.o[1] - P.o[1], B.o[2] - P.o[2]};
                for (int i = 0; i < 3; ++i) k.v[i] = P.axis[i][0] * d[0] + P.axis[i][1] * d[1] + P.axis[i][2] * d[2];
                keys.push_back(k);
            }
            if (!keys.empty()) c.tracks[ex.bones[b]] = std::move(keys);
        }
        if (c.tracks.empty()) { c.why = "no bone of " + path + " is under an exported ancestor"; return false; }
        return true;
    }

    // a gdt file value as a full path: single backslashes, relative to <root>\<dir>
    std::string ExportPath(const std::string& file, const char* dir)
    {
        std::string rel;
        for (char ch : file)
        {
            if (ch == '/') ch = '\\';
            if (ch == '\\' && !rel.empty() && rel.back() == '\\') continue;
            rel += ch;
        }
        return rel.empty() ? std::string() : rel.size() > 1 && rel[1] == ':' ? rel : ToolsRoot() + "\\" + dir + "\\" + rel;
    }

    // gives previewfix the tag_origin track of a player anim, which APE drops, read again when the export changes
    void LoadTravel(const std::string& anim)
    {
        static std::unordered_map<std::string, std::pair<std::string, FILETIME>> read;
        const std::string path = ExportPath(Field(Find(anim, g_xanimType), "filename"), "xanim_export");
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (path.empty() || !GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa)) return;
        auto& last = read[anim];
        if (last.first == path && CompareFileTime(&last.second, &fa.ftLastWriteTime) == 0) return;
        last = {path, fa.ftLastWriteTime};
        ba::xanimbin::Export ex;
        std::string why;
        std::vector<ba::previewfix::AdsKey> keys;
        bool moves = false;
        if (ba::xanimbin::Load(path, ex, why))
            if (const size_t b = std::find(ex.bones.begin(), ex.bones.end(), "tag_origin") - ex.bones.begin(); b < ex.bones.size())
                for (const auto& frame : ex.frames)
                {
                    const ba::xanimbin::Pose& P = frame[b];
                    float m[3][3];
                    for (int i = 0; i < 3; ++i) for (int j = 0; j < 3; ++j) m[i][j] = P.axis[j][i];
                    ba::previewfix::AdsKey k{};
                    QuatFromMatrix(m, k.q);
                    memcpy(k.v, P.o, sizeof k.v);
                    moves = moves || std::fabs(P.o[0]) + std::fabs(P.o[1]) + std::fabs(P.o[2]) > 0.01f || std::fabs(k.q[3]) < 0.99999f;
                    keys.push_back(k);
                }
        if (!moves) keys.clear();
        ba::previewfix::SetTravel(anim, std::move(keys));
    }

    // the anim's export tracks, rechecked once a second for edits, null when there is no readable export
    const ba::previewfix::AdsTracks* ExportTracks(const std::string& anim)
    {
        if (anim.empty()) return nullptr;
        ExportCache& c = g_exports[anim];
        const ULONGLONG now = GetTickCount64();
        if (c.checked && now - c.checked < 1000 && c.arms == g_set.arms) return c.ok ? &c.tracks : nullptr;
        c.checked = now;
        const std::string path = ExportPath(Field(Find(anim, g_xanimType), "filename"), "xanim_export");
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        const bool have = !path.empty() && GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fa);
        if (c.path == path && c.arms == g_set.arms && have && CompareFileTime(&fa.ftLastWriteTime, &c.stamp) == 0) return c.ok ? &c.tracks : nullptr;
        const bool had = c.ok;
        c.path = path; c.arms = g_set.arms; c.stamp = fa.ftLastWriteTime; c.tracks.clear(); c.why.clear();
        c.ok = have ? BuildExportTracks(path, c) : (c.why = "no export file '" + path + "'", false);
        g_exportsChanged = g_exportsChanged || had || c.ok;
        return c.ok ? &c.tracks : nullptr;
    }
}

bool IsShellEntry(const void* entry) { return IsShell(static_cast<uint8_t*>(const_cast<void*>(entry))); }
int Perspective() { return !g_weapon || g_still ? 0 : g_firstPerson ? 1 : -1; }
float ListenerDistance()
{
    uint8_t* const o = g_opts ? *g_opts : nullptr;
    float x[12] = {};
    if (!o || Perspective() >= 0 || !GunWorld(x)) return 0;
    const float* cam = reinterpret_cast<const float*>(o + kOptsCamOrigin);
    return std::sqrt((cam[0] - x[0]) * (cam[0] - x[0]) + (cam[1] - x[1]) * (cam[1] - x[1]) + (cam[2] - x[2]) * (cam[2] - x[2]));
}

std::string AssetField(const char* type, const std::string& name, const char* key)
{
    if (!ResolveApi()) return {};
    static std::unordered_map<std::string, int> types;
    const auto it = types.emplace(type, -1).first;
    if (it->second < 0) it->second = TypeIndex(type);
    return Field(Find(name, it->second), key);
}
std::string ToolsPath(const std::string& relative) { return ToolsRoot() + "\\" + relative; }

std::string AnimModelFile(const std::string& anim)
{
    if (!ResolveApi()) return {};
    if (g_xanimType == -2) g_xanimType = TypeIndex("xanim");
    return ExportPath(Field(Find(anim, g_xanimType), "model"), "model_export");
}

// ADS as the game runs it: the aim fraction moves linearly, ADS Up plays at time frac while aiming and ADS Down at
// 1 - frac otherwise, the two crossfading over 0.1 s.
static void UpdateAds()
{
    FromKnife knife(g_sceneKnife);
    FromMate src(g_mate.rec && LeftHand());   // the pair's ADS anims move both hands, the main weapon's are used
    const ULONGLONG now = ba::playspeed::Ticks();
    const double dt = g_adsTick ? std::min(0.25, double(now - g_adsTick) / 1000.0) : 0.0;
    g_adsTick = now;
    const bool fp = g_weapon && g_sceneFirstPerson;
    const uint8_t* o3 = g_opts ? *g_opts : nullptr;
    if (g_weapon && !fp)
    {
        // 3P: the hip idle crossfades to the ADS idle over the weapon's ADS times, as the game blends the two idle states
        const std::string hip = !g_tp.idle.empty() ? g_tp.idle : kTpIdle, aimed = g_tp.idleAds;
        if (aimed.empty() || aimed == hip || g_action != "idle")
        {
            if (g_adsSet) ba::previewfix::ClearAds();
            g_adsSet = false; g_adsFrac = g_ads ? 1.0f : 0.0f; g_tpAimed = g_ads; g_adsUpWeight = 0;
            return;
        }
        if (!(o3 && o3[kOptsPaused]))
        {
            const double rate = g_ads ? 1.0 / Seconds("adsTransInTime", 0.2) : -1.0 / Seconds("adsTransOutTime", 0.2);
            g_adsFrac = float(std::clamp(g_adsFrac + dt * rate, 0.0, 1.0));
        }
        if (g_ads && g_adsFrac >= 1.0f && !g_tpAimed) g_tpSwitch = true;
        ba::previewfix::SetAdsLerp(true);
        g_adsSet = ba::previewfix::SetAds(aimed, g_adsFrac, 0.0f, nullptr, std::string(), 0.0f, 0.0f, nullptr);
        return;
    }
    ba::previewfix::SetAdsLerp(false);
    const std::string up = fp && W("aimDownSight") != "0" ? W("adsUpAnim") : std::string();
    const std::string down = fp ? W("adsDownAnim") : std::string();
    if (up.empty() && down.empty())
    {
        if (g_adsSet) ba::previewfix::ClearAds();
        g_adsSet = false; g_adsFrac = 0; g_adsUpWeight = 0;
        return;
    }
    const uint8_t* o = g_opts ? *g_opts : nullptr;
    const bool paused = o && o[kOptsPaused];
    const bool aim = g_ads && !up.empty() && (g_action == "idle" || g_action == "fire") && !(g_stepOn && g_step < g_steps.size() && g_steps[g_step].rechamber && W("rechamberWhileAds") == "0");
    if (!paused)
    {
        const double rate = aim ? 1.0 / Seconds("adsTransInTime", 0.2) : -1.0 / Seconds("adsTransOutTime", 0.2);
        g_adsFrac = float(std::clamp(g_adsFrac + dt * rate, 0.0, 1.0));
        const float blend = float(dt / 0.1);
        g_adsUpWeight = aim ? std::min(1.0f, g_adsUpWeight + blend) : std::max(0.0f, g_adsUpWeight - blend);
    }
    const ba::previewfix::AdsTracks* upTracks = ExportTracks(up);
    const ba::previewfix::AdsTracks* downTracks = ExportTracks(down);
    if (g_exportsChanged) { ba::previewfix::ClearAds(); g_exportsChanged = false; }
    g_adsSet = ba::previewfix::SetAds(up, g_adsUpWeight, g_adsFrac, upTracks, down, 1 - g_adsUpWeight, 1 - g_adsFrac, downTracks);
}

// The aimed weapon's lens as the game picks it: the last attachment with a lens of its own, else the weapon's low zoom,
// blended in over the last Zoom In (Out) Frac of the aim.
static void UpdateLens()
{
    if (!g_weapon || !g_sceneFirstPerson || g_adsFrac <= 0) { ba::gameframe::SetZoom(0, 0); return; }
    FromMate src(g_mate.rec && LeftHand());
    const int type = TypeIndex("attachment");
    const auto number = [](uint8_t* rec, const char* key)
    {
        const std::string v = Field(rec, key);
        return v.empty() ? AwiDefault("attachment", Lower(key)) : atof(v.c_str());
    };
    const char* const frac = g_ads ? "adsZoomInFrac" : "adsZoomOutFrac";
    uint8_t* const none = Find("defaultattachment", type);   // an attachment without a lens of its own holds its values
    double length = Num("adsZoom3_focalLength"), part = Num(frac);
    bool first = true;
    for (const Equipped& e : g_equipped[g_fromMate])
        for (const std::string& name : e.types)
        {
            uint8_t* rec = Find(name, type);
            if (!rec) continue;
            const auto differs = [&](const char* key) { return number(rec, key) != number(none, key); };
            if (differs("adsZoom3_focalLength") || differs("adsZoom3_fStop")) length = number(rec, "adsZoom3_focalLength");
            if (first && differs(frac)) part = number(rec, frac);
            first = false;
        }
    const double in = g_adsFrac - (1 - part);
    ba::gameframe::SetZoom(float(length), part > 0 ? float(in / part) : g_adsFrac >= 1 ? 1.0f : 0.0f);
}

// a one-shot anim stops 4 ms before its end and stays there (the frame function wraps the time with fmodf)
static void SceneTime()
{
    uint8_t* o = g_opts ? *g_opts : nullptr;
    if (!o || o[kOptsPaused]) return;
    const float len = LengthSafe(o + kEntries);
    if (len <= 0.01f) return;
    const int now = int(g_clock());
    const double rate = StepRate(double(len));
    const double next = *reinterpret_cast<double*>(o + kOptsTime) + rate * double(now - *reinterpret_cast<int*>(o + kOptsClock)) / 1000.0;
    if (!g_clampEnd || (!g_atEnd && next < double(len) - 0.004))
    {
        if (rate == 1) return;
        // the frame function adds the real time since its clock, so the scaled time goes in here
        *reinterpret_cast<double*>(o + kOptsTime) = next;
        *reinterpret_cast<int*>(o + kOptsClock) = now;
        return;
    }
    *reinterpret_cast<double*>(o + kOptsTime) = std::max(0.0, double(len) - 0.004);
    *reinterpret_cast<int*>(o + kOptsClock) = now;
    g_atEnd = true;
}

static double Millis()
{
    static const LARGE_INTEGER hz = [] { LARGE_INTEGER f; QueryPerformanceFrequency(&f); return f; }();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return double(now.QuadPart) * 1000.0 / double(hz.QuadPart);
}

// test harness: the hand and the gun's muzzle in every drawn frame ("poselog"), the fade off
static bool g_fadeOff = false;
struct PoseLine { double ms; std::string anim; double time, fade; float hand[3], muzzle[3], chest[2], hips[3], foot[3]; };
static std::vector<PoseLine> g_poseLines;
static size_t g_poseWanted = 0;
static void LogPose()
{
    if (g_poseLines.size() >= g_poseWanted || !g_opts || !*g_opts) return;
    PoseLine l{Millis(), g_sceneAnim, *reinterpret_cast<double*>(*g_opts + kOptsTime), g_fadeLength > 0 ? g_fadeTime / g_fadeLength : 1, {}, {}, {}, {}, {}};
    float x[12] = {};
    if (ba::previewfix::DrawnTagWorld(Entries(), "tag_weapon_right", x)) memcpy(l.hand, x, 12);
    if (ba::previewfix::DrawnTagWorld(Entries(), "pelvis", x)) memcpy(l.hips, x, 12);
    if (ba::previewfix::DrawnTagWorld(Entries(), "j_ankle_le", x)) memcpy(l.foot, x, 12);
    if (ba::previewfix::DrawnTagWorld(Entries(), "j_spine4", x))   // lean forward and to the side, degrees
        for (int c = 0; c < 2; ++c) l.chest[c] = std::atan2(x[3 + c], x[5]) * 57.29578f;
    uint8_t* gun = TagEntry(GunEntry(), "tag_flash");
    if (gun && (ba::previewfix::DrawnTagWorld(gun, "tag_flash", x) || ba::previewfix::TagWorld(gun, "tag_flash", x))) memcpy(l.muzzle, x, 12);
    g_poseLines.push_back(l);
}

// The fade runs on real time at the playback speed and stops with a paused preview, a play position moved by hand ends it.
static void FadeFrame()
{
    static double last = 0, at = 0;
    const double now = Millis(), dt = (now - last) / 1000.0;
    last = now;
    ba::previewfix::SetFadeEntry(g_sceneFirstPerson || g_sceneAnim.empty() ? nullptr : Entries());
    const uint8_t* o = g_opts ? *g_opts : nullptr;
    const double time = o ? *reinterpret_cast<const double*>(o + kOptsTime) : 0;
    const bool paused = o && o[kOptsPaused], moved = paused && std::fabs(time - at) > 0.002;
    at = time;
    if (g_fadeOff) EndFade();
    if (g_fadeLength <= 0) return;
    if (!paused) g_fadeTime += std::min(dt, 0.1) * ba::playspeed::Speed();
    if (moved || g_fadeTime >= g_fadeLength) EndFade();
    else ba::previewfix::SetFade(float(g_fadeTime / g_fadeLength));
}

static ULONGLONG g_freezeAt = 0;   // test harness: pauses the preview at this tick

static void SettleFrame()
{
    static double at = 0;
    uint8_t* o = g_opts ? *g_opts : nullptr;
    if (!g_settle || !o) return;
    if (!o[kOptsPaused]) { g_settle = 0; return; }
    if (!ba::previewfix::Placed() && GetTickCount64() < g_settleEnd) return;
    double& time = *reinterpret_cast<double*>(o + kOptsTime);
    const double off = 0.001;
    if (g_settle == 3) { at = time; time = at + off; }
    else if (g_settle == 2 && time == at + off) time = at;
    --g_settle;                          // the last frame places the attached models on the pose of the one before
}

// ---- third person: the left hand on the weapon's grip, as the game's IK puts it ----
namespace
{
    ULONGLONG g_gripLiveAt = 0;
    bool g_gripForced = false;               // test harness: as if the playing anims had the flag

    bool GripFlag(const std::string& anim) { return Field(Find(anim, g_xanimType), "leftHandGripIK") == "1"; }
    // any playing player anim with Use Left Hand Grip IK turns it on, the idle under a torso anim too
    bool GripPlays()
    {
        return g_set.grip && !g_sceneFirstPerson && !g_sceneAnim.empty()
            && (g_gripForced || GripFlag(g_sceneAnim) || (IsTorso(g_sceneAnim) && GripFlag(TpIdle())));
    }
    void SyncGrip()
    {
        if (!GripPlays()) { ba::previewfix::SetGrip(nullptr, nullptr); return; }
        ba::previewfix::Grip g{};
        uint8_t* over = nullptr;
        for (const Equipped& e : g_equipped[0]) if (!over && Field(e.own, "overrideLeftHandIK") == "1") over = e.own;
        auto read = [&](const std::string& key, const char* const (&axes)[3], float* out, uint8_t* rec)
        {
            for (int i = 0; i < 3; ++i) out[i] = float(atof((rec ? Field(rec, (key + axes[i]).c_str()) : W((key + axes[i]).c_str())).c_str()));
        };
        const char* const fru[3] = {"F", "R", "U"}; const char* const pyr[3] = {"P", "Y", "R"};
        read("ikLeftHandOffset", fru, g.offset, over);
        read("ikLeftHandRotation", pyr, g.rotation, over);
        read("ikLeftHandIdlePos", fru, g.center, nullptr);
        if (g.center[0] == 0 && g.center[1] == 0 && g.center[2] == 0)
        {
            const std::string cls = Lower(W("weaponClass"));
            const float held[3] = {6.1f, 1.4f, 0.3f}, shoulder[3] = {-18.0f, 1.6f, 0.0f}, thrown[3] = {1.0f, 7.0f, 0.4f};
            const bool rocket = g_weaponType == "projectileweapon" && cls != "grenade" && cls != "rifle" && cls != "mg" && cls.rfind("pistol", 0) != 0;
            memcpy(g.center, IsGrenade() ? thrown : rocket ? shoulder : held, sizeof g.center);
        }
        ba::previewfix::SetGrip(Entries(), &g);
    }
    // an edit of the grip fields in the open weapon shows within a second
    void SyncGripLive()
    {
        if (g_firstPerson || !g_set.grip || GetTickCount64() - g_gripLiveAt < 1000) return;
        g_gripLiveAt = GetTickCount64();
        RefreshLive();
    }
}

// one frame of the recoil: it moves on with the play time, and shows in the player's own view alone
static void RecoilFrame()
{
    static ULONGLONG last = 0;
    static std::string weapon;
    const ULONGLONG now = ba::playspeed::Ticks();
    const uint8_t* o = g_opts ? *g_opts : nullptr;
    const double ms = last && !(o && o[kOptsPaused]) ? double(now - last) : 0;
    last = now;
    if (weapon != g_weaponName) { weapon = g_weaponName; ba::recoil::Reset(); }
    if (!g_recoilOn || !GameView())
    {
        ba::recoil::Reset();
        ba::previewfix::SetMoved(nullptr, nullptr);
        return;
    }
    ba::recoil::Step(ms, g_adsFrac);
    float arms[12];
    ba::recoil::Arms(arms);
    ba::previewfix::SetMoved(Entries(), arms);
}

static void BeforeFrameInner()
{
    if (g_ready && g_still) { SyncOptics(); HoldStill(); return; }
    if (g_ready) { UpdateAds(); UpdateLens(); }
    if (!g_ready || !g_weapon || !g_clock) return;
    SyncOptics();
    SceneTime();
    SideFrame();
    SettleFrame();
    ClipFrame();
    KnifeFrame();
    FadeFrame();
    SyncGrip();
    RecoilFrame();
    if (g_freezeAt && GetTickCount64() >= g_freezeAt && g_opts && *g_opts) { (*g_opts)[kOptsPaused] = 1; g_freezeAt = 0; }
}

static bool RedrawPreview()
{
    void* widget = g_widget ? g_widget : g_frameWidget;
    HMODULE qw = GetModuleHandleW(L"Qt5Widgets64r.dll");
    auto update = qw ? reinterpret_cast<void (*)(void*)>(GetProcAddress(qw, "?update@QWidget@@QEAAXXZ")) : nullptr;
    if (!widget || !update) return false;
    update(widget);
    return true;
}

void ClearFx()
{
    ba::fxplayer::StopAll();
    if (g_ready && g_weapon) PlaceShells();
    RedrawPreview();
}

bool SetPaused(bool paused)
{
    if (!ResolveApi()) return false;
    uint8_t* o = g_opts ? *g_opts : nullptr;
    if (!o) return false;
    const uint8_t was = o[kOptsPaused];
    o[kOptsPaused] = paused ? 1 : 0;
    if (!RedrawPreview()) { o[kOptsPaused] = was; return false; }
    if (g_clock) *reinterpret_cast<int*>(o + kOptsClock) = int(g_clock());
    return true;
}

static void AfterFrameInner()
{
    if (!g_ready && !g_fxReady) return;
    if (g_ready && g_weapon) LogPose();
    if (g_ready && g_still && Entries())
    {
        *reinterpret_cast<double*>(*g_opts + kOptsTime) = 0.0;   // NaN after a frame without a length
        FitStill();
    }
    if (g_ready && g_weapon && ba::fxplayer::Active())
    {
        ba::fxplayer::Xform x{};
        if (FlashAnchor(x)) ba::fxplayer::SetAnchor(0, x);
        if (BrassAnchor(x)) ba::fxplayer::SetAnchor(1, x);
        if (g_mateGun && FlashAnchor(x, true)) ba::fxplayer::SetAnchor(2, x);
        if (g_mateGun && BrassAnchor(x, true)) ba::fxplayer::SetAnchor(3, x);
    }
    if (g_fxReady) ba::fxplayer::Update();
    if (g_ready && g_weapon) PlaceShells();
    const int* size = g_opts && *g_opts ? reinterpret_cast<const int*>(*g_opts + 16) : nullptr;   // the camera's width and height
    if (g_ready && size && GameView()) ba::gameframe::Draw(float(size[0]), float(size[1]), g_view);
}

// both run inside APE's frame function, outside the host's isolation
void BeforeFrame(void* widget)
{
    g_frameWidget = widget;
    if (g_broken) return;
    __try { BeforeFrameInner(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_broken = true; }
}
void AfterFrame()
{
    if (g_broken) return;
    __try { AfterFrameInner(); }
    __except (EXCEPTION_EXECUTE_HANDLER) { g_broken = true; }
}

bool Command(const std::string& command, std::string& reply)
{
    if (command.compare(0, 13, "weaponpreview") != 0) return false;
    const std::string arg = command.size() > 14 ? command.substr(14) : std::string();
    if (arg == "on" && !g_ready) InstallHooks();
    if (!g_ready) { reply = g_hooksTried ? "weaponpreview unavailable" : "weaponpreview off (enabled=0, no hooks installed; \"weaponpreview on\" turns it on)"; return true; }
    if (arg == "on" || arg == "off")
    {
        g_on = arg == "on";
        rp::ConfigSet("weaponpreview", "enabled", g_on ? "1" : "0");
        if (!g_on && Deactivate()) ShowBar(false);
        reply = "weaponpreview " + arg + " (select the weapon again)";
        return true;
    }
    if (arg.compare(0, 4, "grip") == 0)
    {
        if (arg == "grip on" || arg == "grip off")
        {
            g_set.grip = arg == "grip on";
            rp::ConfigSet("weaponpreview", "hand_grip_ik", g_set.grip ? "1" : "0");
            RedrawPreview();
        }
        if (arg == "grip open")   // test harness: opens the weapon's tab
        {
            char why[200] = {};
            const int ok = g_weapon && rp::Ape() ? rp::Ape()->OpenAsset(rp::self, g_weaponName.c_str(), g_weaponType.c_str(), why, sizeof why) : 0;
            reply = ok ? "opened" : why;
            return true;
        }
        if (arg.compare(0, 10, "grip force") == 0) { g_gripForced = arg == "grip force on"; RedrawPreview(); }
        reply = std::string("left hand grip IK ") + (g_set.grip ? "1" : "0") + ", " + ba::previewfix::GripStatus() + "; live: " + g_liveNote;
        return true;
    }
    if (arg.compare(0, 6, "recoil") == 0)   // recoil [on|off|seed <n>|trace on|trace off|trace]: the settings and the motion now
    {
        const std::string what = arg.size() > 7 ? arg.substr(7) : std::string();
        if (what == "on" || what == "off") { OnRecoil(nullptr, what == "on"); SyncLens(); }
        else if (what.compare(0, 5, "seed ") == 0) ba::recoil::Seed(unsigned(atoi(what.c_str() + 5)));
        else if (what == "trace on" || what == "trace off") ba::recoil::Trace(what == "trace on");
        else if (what == "trace") { reply = ba::recoil::TraceText(); return true; }
        reply = std::string("recoil ") + (g_recoilOn ? "on" : "off") + (GameView() ? ", " : " (not the player's view), ") + ba::recoil::Status();
        return true;
    }
    if (arg == "mode 1p" || arg == "mode 3p")
    {
        g_firstPerson = arg == "mode 1p";
        rp::ConfigSet("weaponpreview", "view", g_firstPerson ? "1p" : "3p");
        SwitchView();
        reply = "mode " + arg.substr(5);
        return true;
    }
    if (arg.compare(0, 7, "action ") == 0)
    {
        std::string why;
        reply = Action(arg.substr(7), &why) ? "action " + arg.substr(7) : why;
        return true;
    }
    if (arg.compare(0, 4, "list") == 0)   // test harness: picks a row of the list, "list" prints the rows
    {
        const int row = arg.size() > 5 ? atoi(arg.c_str() + 5) : 0;
        if (row > 0 && g_bar.list) rp::host->ui->ComboSetCurrent(g_bar.list, row);
        reply = std::string(g_bar.narrow ? "narrow" : "wide") + ", least width " + std::to_string(g_bar.least) + ", action '" + g_action + "', " + (g_firstPerson ? "1P" : "3P") + ", row " + std::to_string(g_bar.list ? rp::host->ui->ComboCurrent(g_bar.list) : -1);
        for (size_t i = 1; row <= 0 && i < g_bar.entries.size(); ++i)
            reply += "\n" + std::to_string(i) + " " + (g_bar.entries[i].action ? g_bar.entries[i].action : "anim") + " " + g_bar.entries[i].field + " " + g_bar.entries[i].anim;
        return true;
    }
    if (arg.compare(0, 5, "anim ") == 0)
    {
        const std::string v = W(arg.substr(5).c_str());
        if (v.empty()) { reply = "field " + arg.substr(5) + " is empty"; return true; }
        PlayAnim(v, arg.substr(5));
        SyncBar();
        reply = "anim " + v;
        return true;
    }
    if (arg == "empty on" || arg == "empty off")   // test harness: the Empty clip box
    {
        rp::host->ui->SetChecked(g_bar.empty, arg == "empty on" ? 1 : 0);
        OnEmpty(nullptr, arg == "empty on" ? 1 : 0);
        reply = std::string("empty clip ") + (g_emptyClip ? "ticked" : "clear") + (g_emptyOn ? ", counts" : ", nothing of its own here") + ", scene anim '" + g_sceneAnim + "'";
        return true;
    }
    if (arg == "ads on" || arg == "ads off")   // test harness: the ADS box
    {
        const int on = arg == "ads on" ? 1 : 0;
        if (g_bar.ads && rp::host->ui) rp::host->ui->SetChecked(g_bar.ads, on);
        if (g_ads != (on != 0)) OnAds(nullptr, on);
        reply = std::string("ads ") + (g_ads ? "on" : "off") + ", action '" + g_action + "', scene anim '" + g_sceneAnim + "'";
        return true;
    }
    if (arg == "view") { OnView(nullptr); reply = "camera reset"; return true; }
    if (arg == "fov game") { OnGameFov(nullptr); reply = "fov " + std::to_string(ba::gameframe::Fov()); return true; }
    if (ba::gameframe::Command(arg, reply)) { SyncLens(); return true; }
    if (arg == "camos")   // test harness: the Camo box
    {
        reply = CamoSource() + ", " + std::to_string(g_camos.size()) + " camos, " + std::to_string(g_camoUsers.size()) + " weapons in " + std::to_string(g_camoUsersMs) + " ms";
        for (const Camo& c : g_camos) reply += "\n" + c.label + " (" + c.asset + ")";
        return true;
    }
    if (arg == "attach" || arg.compare(0, 7, "attach ") == 0)   // test harness: the Attachments box, attach <type>... toggles each, attach none
    {
        if (!g_weapon) { reply = "no weapon"; return true; }
        const std::string type = arg.size() > 7 ? Lower(arg.substr(7)) : std::string();
        if (type == "none") RemoveAttachments();
        else for (const std::string& t : Split(type, " ")) if (std::find(g_attachTypes.begin(), g_attachTypes.end(), t) != g_attachTypes.end()) ToggleAttachment(t);
        if (!type.empty()) ShowAttachments();
        reply = "on:";
        for (const auto& half : g_equipped) for (const Equipped& e : half) reply += " " + e.name;
        reply += "\nof:";
        for (const std::string& t : g_attachTypes) reply += " " + t;
        return true;
    }
    if (arg == "gunview" || arg == "gunview view" || arg == "gunview world")   // test harness: the model box of a camo asset, and what is hidden
    {
        if (arg != "gunview") OnGunView(nullptr, arg == "gunview world" ? 1 : 0);
        reply = g_still ? StillStatus() + "\nhidden: " + ba::previewfix::ParkedList() : "no camo asset";
        return true;
    }
    if (arg == "camouser" || arg.compare(0, 9, "camouser ") == 0)   // test harness: the weapon box of a camo asset, by number
    {
        if (arg.size() > 9) OnCamoWeapon(nullptr, atoi(arg.c_str() + 9));
        for (size_t i = 0; i < g_camoUsers.size(); ++i) reply += std::to_string(i) + (CamoUserLabel(g_camoUsers[i]) == g_camoUser ? "* " : "  ") + CamoUserLabel(g_camoUsers[i]) + "\n";
        return true;
    }
    if (arg == "camo") { reply = "camo " + std::to_string(g_camo) + " of " + CamoSource() + " on " + g_weaponName + ", live: " + std::to_string(g_camoLive.size()) + "\n" + ba::camopreview::Report(); return true; }
    if (arg.compare(0, 5, "camo ") == 0)   // test harness: pick a camo by number
    {
        PickCamo(atoi(arg.c_str() + 5));
        reply = "camo " + std::to_string(g_camo) + "\n" + ba::camopreview::Report();
        return true;
    }
    if (arg.compare(0, 7, "freeze ") == 0)   // test harness: freeze <ms> <action>, runs it and pauses the preview after that time
    {
        const size_t sp = arg.find(' ', 7);
        if (sp == std::string::npos) { reply = "freeze <ms> <action>"; return true; }
        std::string why;
        SetPaused(false);
        reply = Action(arg.substr(sp + 1), &why) ? arg : why;
        g_freezeAt = GetTickCount64() + ULONGLONG(std::max(0, atoi(arg.c_str() + 7)));
        return true;
    }
    if (arg == "fade on" || arg == "fade off") { g_fadeOff = arg == "fade off"; reply = arg + ", " + ba::previewfix::FadeStatus(); return true; }   // test harness
    if (arg.compare(0, 8, "poselog ") == 0) { g_poseLines.clear(); g_poseWanted = size_t(std::max(0, atoi(arg.c_str() + 8))); reply = arg; return true; }
    if (arg == "poselog")
    {
        for (size_t i = 0; i < g_poseLines.size(); ++i)
        {
            const PoseLine& l = g_poseLines[i]; const PoseLine& p = g_poseLines[i ? i - 1 : 0];
            const auto apart = [](const float* a, const float* b) { return std::sqrt((a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1]) + (a[2] - b[2]) * (a[2] - b[2])); };
            char b[360];
            snprintf(b, sizeof b, "%3zu %7.1f ms %-34s t %.3f fade %.2f hand %7.2f %7.2f %7.2f (%.2f) muzzle %7.2f %7.2f %7.2f (%.2f) chest %.1f %.1f hips %.1f %.1f %.1f foot %.1f %.1f %.1f\n", i, l.ms - g_poseLines[0].ms, l.anim.c_str(), l.time, l.fade,
                     l.hand[0], l.hand[1], l.hand[2], apart(l.hand, p.hand), l.muzzle[0], l.muzzle[1], l.muzzle[2], apart(l.muzzle, p.muzzle),
                     l.chest[0], l.chest[1], l.hips[0], l.hips[1], l.hips[2], l.foot[0], l.foot[1], l.foot[2]);
            reply += b;
        }
        if (reply.empty()) reply = "no frames";
        return true;
    }
    if (arg.compare(0, 7, "joints ") == 0)   // test harness: the body's joints as drawn (origin, X axis lean forward and sideways)
    {
        std::istringstream in(arg.substr(7));
        for (std::string n; in >> n;)
        {
            float x[12] = {}; char b[200];
            if (!ba::previewfix::DrawnTagWorld(Entries(), n.c_str(), x)) { reply += n + ": none\n"; continue; }
            snprintf(b, sizeof b, "%s o %.2f %.2f %.2f x %.3f %.3f %.3f lean %.1f %.1f t %.3f\n", n.c_str(), x[0], x[1], x[2], x[3], x[4], x[5], std::atan2(x[3], x[5]) * 57.29578f, std::atan2(x[4], x[5]) * 57.29578f,
                     g_opts && *g_opts ? *reinterpret_cast<double*>(*g_opts + kOptsTime) : 0.0);
            reply += b;
        }
        return true;
    }
    if (arg == "guntags")   // test harness: the gun's fx tags at rest, by the anim and as drawn (origin, X axis)
    {
        uint8_t* guns[2] = {GunEntry(), g_mateGun};
        for (uint8_t* gun : guns)
            for (const char* tag : {"tag_flash", "tag_brass"})
            {
                if (!gun) continue;
                using Get = bool (*)(void*, const char*, float*);
                const std::pair<const char*, Get> ways[] = {{"rest", &ba::previewfix::TagWorld}, {"anim", &ba::previewfix::AnimTagWorld}, {"drawn", &ba::previewfix::DrawnTagWorld}};
                for (const auto& w : ways)
                {
                    float x[12] = {};
                    char b[200];
                    if (w.second(TagEntry(gun, tag), tag, x)) snprintf(b, sizeof b, "%s %-5s %8.2f %8.2f %8.2f  x %5.2f %5.2f %5.2f\n", tag, w.first, x[0], x[1], x[2], x[3], x[4], x[5]);
                    else snprintf(b, sizeof b, "%s %-5s none\n", tag, w.first);
                    reply += b;
                }
            }
        if (reply.empty()) reply = "no gun";
        return true;
    }
    if (arg == "pair")   // test harness: the other half, how it was found and what its hand plays
    {
        char b[400];
        snprintf(b, sizeof b, "selected %s (%s), other half '%s' (%s), %s\nside action '%s' anim '%s' at %.3f length %.3f time %.3f linked %d, scene length %.3f\n", g_weaponName.c_str(), LeftHand() ? "left" : "right",
                 g_mate.name.c_str(), g_mate.type.c_str(), g_mateNote.c_str(), g_side.action.c_str(), g_side.anim.c_str(), g_side.at, g_side.length, g_side.time, g_side.linked ? 1 : 0, Entries() ? double(LengthSafe(Entries())) : 0.0);
        reply = b;
        for (const Mate& m : g_mains) reply += "main " + m.name + " (" + m.type + ")\n";
        return true;
    }
    if (arg == "hold on" || arg == "hold off") { g_triggerTest = arg == "hold on"; reply = arg; return true; }   // test harness: the Fire button stays down for a running shot
    if (arg.compare(0, 6, "hands ") == 0)   // test harness: hands both|right|left, the hands drop-down
    {
        OnHands(nullptr, arg == "hands right" ? 1 : arg == "hands left" ? 2 : 0);
        if (g_bar.hands) rp::host->ui->ComboSetCurrent(g_bar.hands, g_hands);
        reply = arg;
        return true;
    }
    if (arg.compare(0, 5, "pair ") == 0)   // test harness: the Right hand drop-down
    {
        for (size_t i = 0; i < g_mains.size(); ++i)
            if (g_mains[i].name == arg.substr(5)) { OnPair(nullptr, int(i)); SyncPair(); reply = "paired with " + g_mate.name; return true; }
        reply = "not a main weapon of " + g_weaponName;
        return true;
    }
    if (arg == "trace") { reply = g_trace; g_trace.clear(); return true; }
    if (arg.compare(0, 8, "fxorbit ") == 0) { ba::fxplayer::SetOrbit(float(atof(arg.c_str() + 8))); reply = "fx orbit " + arg.substr(8); return true; }
    if (arg.compare(0, 7, "fxslow ") == 0) { ba::fxplayer::SetTimeScale(atof(arg.c_str() + 7)); reply = "fx time scale " + arg.substr(7); return true; }
    if (arg == "play" || arg == "pause")   // test harness: the preview's pause flag (the tool bar icon is not updated)
    {
        uint8_t* o = g_opts ? *g_opts : nullptr;
        HMODULE qw = GetModuleHandleW(L"Qt5Widgets64r.dll");
        auto update = qw ? reinterpret_cast<void (*)(void*)>(GetProcAddress(qw, "?update@QWidget@@QEAAXXZ")) : nullptr;
        if (!o || !g_widget || !update) { reply = "no preview"; return true; }
        o[kOptsPaused] = arg == "pause" ? 1 : 0;
        if (g_clock) *reinterpret_cast<int*>(o + kOptsClock) = int(g_clock());
        update(g_widget);
        reply = "preview " + arg;
        return true;
    }
    if (arg == "adsexport")   // test harness: each ADS anim's export, its tracks and their last key
    {
        reply.clear();
        for (auto& [name, c] : g_exports)
        {
            reply += name + ": " + (c.ok ? std::to_string(c.tracks.size()) + " tracks from " + c.path : "none (" + c.why + ")") + "\n";
            for (auto& [bone, keys] : c.tracks)
            {
                const ba::previewfix::AdsKey& k = keys.back();
                char b[200]; snprintf(b, sizeof b, "  %s %zu keys, last q %.3f %.3f %.3f %.3f v %.2f %.2f %.2f\n", bone.c_str(), keys.size(), k.q[0], k.q[1], k.q[2], k.q[3], k.v[0], k.v[1], k.v[2]);
                reply += b;
            }
        }
        return true;
    }
    if (arg.compare(0, 6, "bones ") == 0)   // test harness: bones of entry <i>, * = moved by the current anim
    {
        uint8_t* e = Entries();
        const int i = atoi(arg.c_str() + 6);
        void* anim = e && *reinterpret_cast<uint8_t**>(e + kEntryHolder) ? *reinterpret_cast<void**>(*reinterpret_cast<uint8_t**>(e + kEntryHolder) + kInstAnim) : nullptr;
        reply = e && i >= 0 && i < 32 ? ba::previewfix::BoneList(e + size_t(i) * kEntryStride, anim) : std::string("bones <entry index>");
        return true;
    }
    if (arg == "parents") { reply = ba::previewfix::BoneParents(Entries()); return true; }   // test harness: the arms' first bones and their parent field
    if (arg == "bones")   // test harness: the arms' and the gun's bones, * = moved by the current anim
    {
        uint8_t* e = Entries();
        void* anim = e && *reinterpret_cast<uint8_t**>(e + kEntryHolder) ? *reinterpret_cast<void**>(*reinterpret_cast<uint8_t**>(e + kEntryHolder) + kInstAnim) : nullptr;
        reply = "model: " + ba::previewfix::BoneList(e, anim) + "\ngun: " + (GunEntry() ? ba::previewfix::BoneList(GunEntry(), anim) : std::string("none"));
        return true;
    }
    if (arg == "clip")   // test harness: the 3P magazine, its notes and which of its models show
    {
        uint8_t* e = Entries();
        auto id = [&](uint8_t* x) { return x && e ? std::to_string(int((x - e) / kEntryStride)) + (x[kEntryEnabled] ? " shown" : " hidden") : std::string("none"); };
        reply = "gun";
        for (uint8_t* x : g_clip.gun) reply += " " + id(x);
        reply += ", hand " + id(g_clip.hand) + ", floor " + id(g_clip.fallen) + "; notes";
        char b[200];
        for (const auto& [at, kind] : g_clip.notes) { snprintf(b, sizeof b, " %c %.3f", kind, at); reply += b; }
        snprintf(b, sizeof b, "; %s at %.3f; box %.1f %.1f %.1f; fallen at %.1f %.1f %.1f speed %.0f", g_sceneAnim.c_str(), g_opts && *g_opts ? *reinterpret_cast<double*>(*g_opts + kOptsTime) : 0.0,
                 g_clip.half[0] * 2, g_clip.half[1] * 2, g_clip.half[2] * 2, g_clip.at[0], g_clip.at[1], g_clip.at[2], g_clip.speed);
        reply += b;
        float t[12] = {}, w[12] = {};
        uint8_t* inst = g_clip.hand ? *reinterpret_cast<uint8_t**>(g_clip.hand + kEntryHolder) : nullptr;
        if (inst && ba::previewfix::DrawnTagWorld(e, "tag_weapon_left", t) && ba::previewfix::DrawnTagWorld(e, "j_wrist_le", w))
        {
            const float* m = reinterpret_cast<const float*>(inst + 16);
            auto gap = [](const float* p, const float* q) { return std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2])); };
            snprintf(b, sizeof b, "; hand magazine %.2f from the drawn tag, tag %.2f from the wrist", gap(m, t), gap(t, w));
            reply += b;
        }
        return true;
    }
    if (arg == "shells")   // test harness: each shell entry, its state and where APE has its model
    {
        uint8_t* e = Entries();
        char b[256];
        reply.clear();
        for (const ba::fxplayer::ModelPart& mp : ba::fxplayer::Models())
        {
            snprintf(b, sizeof b, "particle %s at %.1f %.1f %.1f\n", mp.model.c_str(), mp.x.o[0], mp.x.o[1], mp.x.o[2]);
            reply += b;
        }
        for (const Shell& sh : g_shells)
        {
            uint8_t* inst = *reinterpret_cast<uint8_t**>(sh.entry + kEntryHolder);
            const float* o = inst ? reinterpret_cast<const float*>(inst + 16) : nullptr;
            snprintf(b, sizeof b, "entry %d %s used %d enabled %d flags %u inst %p origin %.1f %.1f %.1f scale %.2f\n", e ? int((sh.entry - e) / kEntryStride) : -1, sh.model.c_str(), sh.used ? 1 : 0,
                     sh.entry[kEntryEnabled], *reinterpret_cast<uint32_t*>(sh.entry + 4), inst, o ? o[0] : 0, o ? o[1] : 0, o ? o[2] : 0, inst ? *reinterpret_cast<const float*>(inst + 64) : 0.0f);
            reply += b;
        }
        if (reply.empty()) reply = "no shells";
        return true;
    }
    if (arg == "fxprobe" || arg == "fxprobe brass")   // test harness: the scene depth where the flash (or brass) anchor projects, read at the next Present
    {
        ba::fxplayer::Xform x{};
        if (FlashAnchor(x)) ba::fxplayer::SetAnchor(0, x);
        if (BrassAnchor(x)) ba::fxplayer::SetAnchor(1, x);
        ba::fxplayer::ProbeDepth(arg == "fxprobe" ? 0 : 1);
        reply = "probe queued";
        return true;
    }
    if (arg.compare(0, 4, "cam ") == 0)   // test harness: cam <x> <y> <z> <pitch> <yaw>
    {
        float v[5] = {};
        if (sscanf(arg.c_str() + 4, "%f %f %f %f %f", &v[0], &v[1], &v[2], &v[3], &v[4]) != 5 || !g_opts || !*g_opts) { reply = "cam <x> <y> <z> <pitch> <yaw>"; return true; }
        float* org = reinterpret_cast<float*>(*g_opts + kOptsCamOrigin);
        float* ang = reinterpret_cast<float*>(*g_opts + kOptsCamAngles);
        org[0] = v[0]; org[1] = v[1]; org[2] = v[2]; ang[0] = v[3]; ang[1] = v[4]; ang[2] = 0;
        reply = "camera set";
        return true;
    }
    if (arg == "entries")   // test harness: each entry with a model: its anim, the anim name APE times it by, its play position
    {
        uint8_t* e = Entries();
        char b[300];
        reply.clear();
        for (int i = 0; e && i < 32; ++i)
        {
            uint8_t* entry = e + size_t(i) * kEntryStride;
            uint8_t* inst = *reinterpret_cast<uint8_t**>(entry + kEntryHolder);
            if (!inst || !entry[kEntryEnabled]) continue;
            const int idx = *reinterpret_cast<int*>(entry + kEntryAnimIndex);
            const std::string nm = idx >= 0 && idx < 6 ? ReadStr(entry + kEntryAnimNames + size_t(idx) * 32) : std::string("?");
            const float* o = reinterpret_cast<const float*>(inst + 16);
            snprintf(b, sizeof b, "entry %d model '%s' anim %p name[%d] '%s' t %.3f origin %.2f %.2f %.2f\n", i, reinterpret_cast<const char*>(entry + 8), *reinterpret_cast<void**>(inst + kInstAnim), idx, nm.c_str(),
                     *reinterpret_cast<float*>(inst + 224), o[0], o[1], o[2]);
            reply += b;
        }
        return true;
    }
    if (arg == "camolive")   // test harness: opens the camo asset's tab and compares its grid with gdt.db
    {
        char why[200] = {};
        const int ok = g_camoAsset.rec && rp::Ape() ? rp::Ape()->OpenAsset(rp::self, g_camoAsset.name.c_str(), g_camoAsset.type.c_str(), why, sizeof why) : 0;
        reply = g_camoAsset.name + (ok ? " opened" : std::string(" not opened ") + why) + ", " + std::to_string(g_camoLive.size()) + " live values, " + g_liveNote;
        int differ = 0;
        for (const auto& [k, v] : g_camoLive)
            if (const std::string db = Field(g_camoAsset.rec, k.c_str()); db != v && db != "True" && db != "False" && !(atof(db.c_str()) == atof(v.c_str()) && (db.empty() || isdigit(static_cast<unsigned char>(db.back())))) && ++differ <= 12) reply += "\n" + k + ": '" + v + "' gdt.db '" + db + "'";
        reply += "\n" + std::to_string(differ) + " differ";
        return true;
    }
    if (arg == "livecheck")   // test harness: live grid values that differ from gdt.db (an unedited asset should list none)
    {
        RefreshLive();
        int same = 0, diff = 0;
        reply.clear();
        for (const auto& [k, v] : g_live)
        {
            const std::string g = Field(g_weapon, k.c_str());
            const bool eq = g == v || (!g.empty() && !v.empty() && strtod(g.c_str(), nullptr) == strtod(v.c_str(), nullptr) && isdigit(static_cast<unsigned char>(v.back())));
            if (eq) { ++same; continue; }
            if (++diff <= 25) reply += k + ": grid '" + v + "' gdt '" + g + "'\n";
        }
        reply += std::to_string(same) + " same, " + std::to_string(diff) + " differ";
        return true;
    }
    if (arg.compare(0, 6, "field ") == 0) { RefreshLive(); reply = g_liveNote + ", " + std::to_string(g_live.size()) + " live values, " + arg.substr(6) + " = '" + W(arg.substr(6).c_str()) + "'"; return true; }   // test harness: a weapon field as the preview reads it
    if (arg == "fxdepth") { reply = ba::fxplayer::DepthReport(); return true; }
    if (arg == "fxdump") { reply = ba::fxplayer::Dump(); return true; }
    if (arg == "raise")   // test harness: the Preview dock's tab to the front
    {
        HMODULE qw = GetModuleHandleW(L"Qt5Widgets64r.dll");
        auto raise = qw ? reinterpret_cast<void (*)(void*)>(GetProcAddress(qw, "?raise@QWidget@@QEAAXXZ")) : nullptr;
        ModToolsWidget dock = rp::host->ui ? rp::host->ui->FindEditorWidget("PreviewToolBar") : nullptr;
        if (dock) rp::host->ui->SetVisible(dock, 1);
        if (raise && dock) raise(dock);
        reply = dock && raise ? "preview raised" : "no preview dock";
        return true;
    }
    if (arg.compare(0, 4, "set ") == 0)   // set arms|body <value>, as typed in the bar
    {
        const std::string rest = arg.substr(4);
        const size_t sp = rest.find(' ');
        const std::string key = rest.substr(0, sp), value = sp == std::string::npos ? std::string() : rest.substr(sp + 1);
        if (key == "prefix")   // test harness: the 3P anim prefix for this weapon's Player Anim Type
        {
            rp::ConfigSet("weaponpreview", ("prefix_" + g_tp.type).c_str(), value);
            ResolveTp();
            Rebuild();
            reply = "prefix_" + g_tp.type + " = " + value + "; found [" + g_tp.found + "]";
            return true;
        }
        std::string* f = key == "arms" ? &g_set.arms : key == "body" ? &g_set.body : nullptr;
        if (!f) { reply = "set arms|body <value>"; return true; }
        *f = value;
        SaveSettings();
        ModToolsWidget w = f == &g_set.arms ? g_bar.arms : g_bar.body;
        if (w) rp::host->ui->SetEditText(w, value.c_str());
        Rebuild();
        reply = key + " = " + value;
        return true;
    }
    char line[512];
    uint8_t* o = g_opts ? *g_opts : nullptr;
    const float* org = o ? reinterpret_cast<const float*>(o + kOptsCamOrigin) : nullptr;
    const float* ang = o ? reinterpret_cast<const float*>(o + kOptsCamAngles) : nullptr;
    snprintf(line, sizeof line, "weaponpreview %s%s; weapon '%s' (%s), %s, action '%s' step %zu/%zu%s%s, scene anim '%s', field overrides answered %u, bar %s\n"
             "camera origin %.1f %.1f %.1f angles %.1f %.1f %.1f; time %.3f s, length %.3f s\n",
             g_on ? "on" : "off", g_broken ? " (BROKEN: exception, reload the plugin)" : "", g_weaponName.c_str(), g_weaponType.c_str(), g_firstPerson ? "1P" : "3P", g_action.c_str(), g_step, g_steps.size(),
             g_atEnd ? " (at end)" : "", o && o[kOptsPaused] ? " (paused)" : "", g_sceneAnim.c_str(), g_overHits, g_bar.root ? "shown" : (g_bar.tried ? "FAILED" : "not built"),
             org ? org[0] : 0, org ? org[1] : 0, org ? org[2] : 0, ang ? ang[0] : 0, ang ? ang[1] : 0, ang ? ang[2] : 0,
             o ? *reinterpret_cast<double*>(o + kOptsTime) : -1.0, o ? double(LengthSafe(o + kEntries)) : -1.0);
    reply = line;
    reply += "arms '" + g_set.arms + "', body '" + g_set.body + "'\n";
    snprintf(line, sizeof line, "1P view origin %.3f %.3f %.3f forward %.4f %.4f %.4f up %.4f %.4f %.4f\n", g_view[0], g_view[1], g_view[2], g_view[3], g_view[4], g_view[5], g_view[9], g_view[10], g_view[11]);
    reply += line;
    snprintf(line, sizeof line, "view tangents %.4f %.4f, game view %s\n", g_viewTan[0], g_viewTan[1], GameView() ? "yes" : "no");
    reply += line;
    if (!g_status.empty()) reply += "status: " + g_status + "\n";
    reply += "dispatches " + std::to_string(g_dispatches) + ", last type " + std::to_string(g_lastType) + ", weapon types" + [] { std::string t; for (int i : g_types) t += " " + std::to_string(i); return t; }() + ", log " + g_dispLog + "\n";
    {
        char b[256];
        uint8_t* gun = GunEntry();
        snprintf(b, sizeof b, "gun entry %d, flash anchor from %s, brass anchor from %s\n", gun && Entries() ? int((gun - Entries()) / kEntryStride) : -1, g_flashTag.c_str(), g_brassTag.c_str());
        reply += b;
    }
    reply += "3P set: Player Anim Type '" + g_tp.type + "', prefix '" + g_tp.prefix + "', found [" + g_tp.found + "], missing [" + g_tp.missing + "]; shell entries " + std::to_string(g_shells.size()) + "\n";
    reply += ba::fxplayer::Status() + "\n" + ba::fxlights::Status() + "\n";
    return true;
}
}
