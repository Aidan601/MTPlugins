// Model and anim data over APE's preview, see previewinfo.h.
#include "modtools_plugin.hpp"
#include "previewinfo.h"
#include "boneview.h"
#include "weaponpreview.h"
#include "xanimbin.h"
#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace ba::previewinfo
{
namespace
{
    const uintptr_t kOpts = 0x14118D620;         // previewWindowOpts*
    const uintptr_t kModelFrame = 0x14012B300;   // (widget, record): one frame of the xmodel view
    const uintptr_t kText = 0x140589F20;         // (text, font, x, y, color): queues overlay text, '\n' starts a line
    const uintptr_t kText3D = 0x1403AA6A0;       // (text, origin, -1, camera, scale, ?, color): text in the scene, only the frame labels use it
    const uintptr_t kFont = 0x141312A90;
    const uintptr_t kWhite = 0x140887198;

    const size_t kOptsKind = 8, kOptsHeight = 20, kOptsLod = 2108, kOptsModel = 2168;   // the shown LOD, the xmodel view's ModelInst holder
    const size_t kEntries = 2440, kEntryStride = 1336, kEntryName = 8, kEntryEnabled = 776, kEntryInst = 792, kEntryAnimNames = 1080, kEntryAnimIndex = 1304;
    const size_t kInstAnim = 104;
    const size_t kLods = 104, kLodStride = 40;   // model: 8 LODs (mesh shared_ptr, material vector), then the bullet mesh
    const int kBulletMesh = 8;

    using FrameFn = void (*)(void* widget, void* rec);
    using TextFn = int64_t (*)(const char* text, void* font, float x, float y, const float* color);
    FrameFn g_origFrame = nullptr;
    TextFn g_text = nullptr;
    using Text3DFn = int64_t (*)(const char* text, const float* at, int, const float* camera, float scale, float, const float* color);
    Text3DFn g_text3D = nullptr;
    std::string g_frame, g_lastFrame;            // "Frame: 12", this frame's and the last one's
    uint8_t** g_opts = nullptr;
    bool g_on = false, g_ready = false, g_inFrame = false;
    int g_shownLod = -1;         // the LOD APE's own line is about, 8 = the bullet mesh
    float g_bottom = 0;          // the lowest line APE wrote at the top left for this asset

    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }

    // ---- reading the preview (SEH: APE's memory) ----
    bool Copy(void* to, const void* from, size_t n)
    {
        __try { memcpy(to, from, n); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    template <class T> T At(const void* p, size_t off, T def = {})
    {
        T v;
        return p && Copy(&v, static_cast<const uint8_t*>(p) + off, sizeof v) ? v : def;
    }
    size_t Count(const void* p, size_t off, size_t item)   // a std::vector's size
    {
        const uintptr_t b = At<uintptr_t>(p, off), e = At<uintptr_t>(p, off + 8);
        return b && e > b && (e - b) % item == 0 ? (e - b) / item : 0;
    }
    std::string Str(const void* p, size_t off)             // msvcr110's std::string
    {
        const size_t size = At<size_t>(p, off + 16), cap = At<size_t>(p, off + 24);
        if (!p || !size || size > 512 || cap < size) return {};
        std::string s(size, '\0');
        const void* from = cap >= 16 ? At<const void*>(p, off) : static_cast<const uint8_t*>(p) + off;
        return from && Copy(&s[0], from, size) ? s : std::string();
    }

    struct Mesh { size_t surfaces = 0, verts = 0, tris = 0, bones = 0; };
    bool ReadMesh(const void* mesh, Mesh& out)
    {
        out = Mesh{};
        if (!mesh) return false;
        out.surfaces = Count(mesh, 96, 64);
        out.bones = Count(mesh, 144, 32);
        const uint8_t* s = At<const uint8_t*>(mesh, 96);
        if (out.surfaces > 65536) return false;
        for (size_t i = 0; i < out.surfaces; ++i, s += 64)
        {
            out.verts += Count(s, 16, 64);
            out.tris += Count(s, 40, 2) / 3;
        }
        return out.surfaces || out.bones;
    }
    const void* MeshOf(const void* inst, int lod) { return At<const void*>(At<const void*>(inst, 0), kLods + size_t(lod) * kLodStride); }

    std::string Hex(const void* p, size_t n)
    {
        std::string s; char b[80];
        for (size_t i = 0; i + 8 <= n; i += 8)
        {
            const uint64_t v = At<uint64_t>(p, i, 0xDEAD);
            char text[9] = {}; memcpy(text, &v, 8);
            for (int k = 0; k < 8; ++k) if (text[k] < 32 || text[k] > 126) text[k] = '.';
            const std::string str = Str(p, i);
            snprintf(b, sizeof b, "\n  +%zu %016llx %s", i, static_cast<unsigned long long>(v), text); s += b;
            if (!str.empty()) s += " str '" + str + "'";
        }
        return s;
    }
    std::string Dump()
    {
        const uint8_t* o = g_opts ? *g_opts : nullptr;
        if (!o) return "no preview";
        std::string s = "kind " + std::to_string(At<int>(o, kOptsKind)) + " lod " + std::to_string(At<int>(o, kOptsLod));
        auto one = [&](const char* what, const void* inst)
        {
            const void* w = At<const void*>(inst, 0);
            s += std::string("\n") + what + " wrapper" + Hex(w, 104);
            for (int l = 0; l <= kBulletMesh; ++l)
            {
                Mesh m;
                if (!ReadMesh(MeshOf(inst, l), m)) continue;
                s += "\n lod " + std::to_string(l) + ": surfaces " + std::to_string(m.surfaces) + " verts " + std::to_string(m.verts) + " tris " + std::to_string(m.tris) + " bones " + std::to_string(m.bones);
            }
            const void* mesh = MeshOf(inst, 0);
            s += "\n mesh" + Hex(mesh, 280) + "\n surface" + Hex(At<const void*>(mesh, 96), 64) + "\n surface's first" + Hex(At<const void*>(At<const void*>(mesh, 96), 0), 64);
        };
        if (const void* inst = At<const void*>(o, kOptsModel)) one("model view", inst);
        for (int i = 0; i < 32; ++i)
        {
            const uint8_t* e = o + kEntries + size_t(i) * kEntryStride;
            const void* inst = At<const void*>(e, kEntryInst);
            if (!inst || !At<uint8_t>(e, kEntryEnabled)) continue;
            one(("entry " + std::to_string(i) + " " + reinterpret_cast<const char*>(e + kEntryName)).c_str(), inst);
            if (i == 0) s += "\n anim" + Hex(At<const void*>(inst, kInstAnim), 232);
        }
        return s;
    }

    // ---- the lines ----
    std::string Num(size_t n)
    {
        std::string s = std::to_string(n);
        for (int i = int(s.size()) - 3; i > 0; i -= 3) s.insert(size_t(i), ",");
        return s;
    }
    std::string Plural(size_t n, const char* one) { return Num(n) + " " + one + (n == 1 ? "" : "s"); }
    std::string Geometry(const Mesh& m) { return Num(m.tris) + " Tris - " + Num(m.verts) + " Verts"; }   // as APE's LOD line

    // the export's cosmetic bones, 0 without the token. Read once per file and write time, asked once a second
    struct Known { ULONGLONG askedAt = 0; uint64_t stamp = 0; size_t count = 0, total = 0; };
    Known Cosmetic(const std::string& path)
    {
        static std::map<std::string, Known> known;
        if (known.size() > 512) known.clear();
        Known& k = known[path];
        if (k.askedAt && GetTickCount64() - k.askedAt < 1000) return k;
        k.askedAt = GetTickCount64();
        const std::string full = path.size() > 1 && path[1] == ':' ? path : ba::weaponpreview::ToolsPath(path);
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (path.empty() || !GetFileAttributesExA(full.c_str(), GetFileExInfoStandard, &a)) return k = Known{k.askedAt};
        const uint64_t stamp = uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime;
        if (k.stamp != stamp) { k.stamp = stamp; k.count = ba::xanimbin::CosmeticBones(full, k.total); }
        return k;
    }

    struct Model { std::string name; Mesh mesh; size_t cosmetic = 0, materials = 0; };
    bool ReadModel(const void* inst, Model& out)
    {
        const void* wrapper = At<const void*>(inst, 0);
        const void* mesh = MeshOf(inst, 0);
        if (!wrapper || !ReadMesh(mesh, out.mesh)) return false;
        out.name = Str(wrapper, 0);
        out.cosmetic = Cosmetic(Str(mesh, 0)).count;
        std::vector<const void*> seen;   // one material per surface, a shared_ptr each
        const size_t n = std::min<size_t>(Count(wrapper, kLods + 16, 16), 4096);
        const uint8_t* m = At<const uint8_t*>(wrapper, kLods + 16);
        for (size_t i = 0; i < n; ++i) seen.push_back(At<const void*>(m, i * 16));
        std::sort(seen.begin(), seen.end());
        out.materials = size_t(std::unique(seen.begin(), seen.end()) - seen.begin());
        return true;
    }
    std::string Bones(const Model& m) { return Plural(m.mesh.bones, "Bone") + (m.cosmetic ? " (" + Num(m.cosmetic) + " Cosmetic)" : ""); }

    std::string ModelText(const void* inst)
    {
        Model m;
        if (!ReadModel(inst, m)) return {};
        std::string s = "Bones: " + Num(m.mesh.bones);
        if (m.mesh.bones) s += " (" + Num(m.cosmetic) + " Cosmetic)";
        s += "\nMaterials: " + Num(m.materials) + " - Surfaces: " + Num(m.mesh.surfaces);
        const std::string type = ba::weaponpreview::AssetField("xmodel", m.name, "type");
        const std::string bullet = ba::weaponpreview::AssetField("xmodel", m.name, "BulletCollisionLOD");
        if (!type.empty()) s += "\nType: " + type + (bullet.empty() ? "" : " - Bullet Collision: " + bullet);
        for (int l = 0; l <= kBulletMesh; ++l)
        {
            Mesh mesh;
            if (l == g_shownLod || !ReadMesh(MeshOf(inst, l), mesh)) continue;   // APE names that one above
            s += "\n" + (l == kBulletMesh ? std::string("Bullet Mesh") : "LOD " + std::to_string(l)) + ": " + Geometry(mesh);
            if (l != kBulletMesh && mesh.bones != m.mesh.bones) s += " - " + Plural(mesh.bones, "Bone");
        }
        return s;
    }

    std::string AnimText(const void* anim, const std::string& name)
    {
        const float fps = At<float>(anim, 72);
        const int frames = At<int>(anim, 76);
        if (!anim || frames <= 0 || frames > 1000000 || !(fps > 0)) return {};
        char b[120];
        snprintf(b, sizeof b, "Anim: %d Frame%s - %.4g FPS - %.2f Seconds", frames, frames == 1 ? "" : "s", fps, double(frames) / fps);
        std::string s = b;
        if (ba::weaponpreview::AssetField("xanim", name, "looping") == "1") s += " - Looping";
        return s + "\nMoves: " + Plural(Count(anim, 208, 104), "Bone") + " - " + Plural(Count(anim, 136, 112), "Note");
    }

    std::string SceneText(const uint8_t* opts)
    {
        std::string s;
        std::vector<Model> models;
        for (int i = 0; i < 32; ++i)
        {
            const uint8_t* e = opts + kEntries + size_t(i) * kEntryStride;
            const void* inst = At<const void*>(e, kEntryInst);
            if (!inst || !At<uint8_t>(e, kEntryEnabled) || !(At<int>(e, 4) & 1) || ba::weaponpreview::IsShellEntry(e)) continue;
            const int at = At<int>(e, kEntryAnimIndex, -1);
            const std::string anim = at >= 0 && at < 6 ? Str(e, kEntryAnimNames + size_t(at) * 32) : std::string();
            if (s.empty()) s = AnimText(At<const void*>(inst, kInstAnim), anim);
            Model m;
            if (ReadModel(inst, m)) models.push_back(std::move(m));
        }
        Mesh all;
        for (size_t i = 0; i < models.size(); ++i)
        {
            const Model& m = models[i];
            all.bones += m.mesh.bones; all.tris += m.mesh.tris; all.verts += m.mesh.verts;
            if (i < 12) s += "\n" + m.name + ": " + Bones(m) + " - " + Geometry(m.mesh) + " - " + Plural(m.materials, "Material");
        }
        if (models.size() > 12) s += "\nAnd " + Num(models.size() - 12) + " More";
        if (models.size() > 1) s += "\nTotal: " + Plural(all.bones, "Bone") + " - " + Geometry(all);
        return s.empty() || s[0] != '\n' ? s : s.substr(1);
    }

    // ---- drawing ----
    const float kLineHeight = 13;
    void* g_widget = nullptr;
    std::string g_lines;
    const void* g_subject = nullptr;   // what the lines are about, a change starts the place anew
    ULONGLONG g_builtAt = 0;

    int64_t hk_Text(const char* text, void* font, float x, float y, const float* color)
    {
        const uint8_t* o = g_inFrame && g_opts ? *g_opts : nullptr;
        if (o && x < 100 && y < float(At<int>(o, kOptsHeight)) / 2) g_bottom = std::max(g_bottom, y);
        if (o && text && (!strncmp(text, "LOD ", 4) || !strncmp(text, "Bullet Mesh", 11)))
        {
            const int lod = text[0] == 'L' ? atoi(text + 4) : kBulletMesh;
            if (lod != g_shownLod) { g_shownLod = lod; g_builtAt = 0; }
        }
        return g_text(text, font, x, y, color);
    }
    // APE writes "Frame: N" on each model, over its bones. Kept for the corner instead, the first model's.
    int64_t hk_Text3D(const char* text, const float* at, int a3, const float* camera, float scale, float a6, const float* color)
    {
        if (!g_inFrame || !text || strncmp(text, "Frame: ", 7)) return g_text3D(text, at, a3, camera, scale, a6, color);
        if (g_frame.empty()) g_frame = "Frame: " + std::to_string(atoi(text + 7));
        return 0;
    }
    std::string g_note;
    bool DrawSafe(const char* text, float x, float y)
    {
        __try
        {
            g_text(text, Ape(kFont), x, y, static_cast<const float*>(Ape(kWhite)));
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    void Draw(bool modelView)
    {
        const uint8_t* o = g_opts ? *g_opts : nullptr;
        if (o && !g_note.empty()) DrawSafe(g_note.c_str(), 10, float(At<int>(o, kOptsHeight)) - 32);
        if (!o || (!g_on && g_frame.empty())) return;
        const void* subject = At<const void*>(o, 0);
        if (subject != g_subject) { g_subject = subject; g_builtAt = 0; g_bottom = 0; g_shownLod = -1; }
        if (g_on && (!g_builtAt || GetTickCount64() - g_builtAt > 250))
        {
            g_lines = modelView ? ModelText(At<const void*>(o, kOptsModel)) : SceneText(o);
            g_builtAt = GetTickCount64();
        }
        std::string lines = g_on ? g_lines : std::string();
        if (!g_frame.empty())
        {
            const size_t end = std::min(lines.find('\n'), lines.size());
            if (lines.compare(0, 6, "Anim: ") == 0) lines.insert(end, " - " + g_frame);
            else lines = lines.empty() ? g_frame : g_frame + "\n" + lines;
        }
        if (lines.empty()) return;
        if (!DrawSafe(lines.c_str(), 10, g_bottom > 0 ? g_bottom + kLineHeight : 20)) { g_on = false; rp::Log("previewinfo: exception while drawing, off"); }
    }
    void NewFrame() { g_lastFrame.swap(g_frame); g_frame.clear(); ba::boneview::BeforeFrame(); }
    void hk_ModelFrame(void* widget, void* rec)
    {
        g_widget = widget;
        NewFrame();
        g_inFrame = true;
        g_origFrame(widget, rec);
        g_inFrame = false;
        ba::boneview::AfterFrame();
        Draw(true);
    }

    // ---- the menu entries ----
    struct ListData { int ref, alloc, begin, end; void* array[1]; };
    struct
    {
        void* (*sender)(const void* obj) = nullptr;
        void (*setParent)(void* obj, void* parent) = nullptr;
        ListData** (*actions)(const void* w, ListData** ret) = nullptr;   // QWidget::actions, hidden return
        void (*disposeList)(ListData* d) = nullptr;
        void (*insertAction)(void* w, void* before, void* action) = nullptr;
        void (*removeAction)(void* w, void* action) = nullptr;
        void (*deleteLater)(void* obj) = nullptr;
        void (*trigger)(void* action, int event) = nullptr;
    } qt;
    void* g_action = nullptr;
    template <class T> bool Get(T& fn, HMODULE m, const char* name) { fn = m ? reinterpret_cast<T>(GetProcAddress(m, name)) : nullptr; return fn != nullptr; }
    bool Bind()
    {
        HMODULE w = GetModuleHandleW(L"Qt5Widgets64r.dll"), c = GetModuleHandleW(L"Qt5Core64r.dll");
        return Get(qt.sender, c, "?sender@QObject@@IEBAPEAV1@XZ")
            && Get(qt.setParent, c, "?setParent@QObject@@QEAAXPEAV1@@Z")
            && Get(qt.deleteLater, c, "?deleteLater@QObject@@QEAAXXZ")
            && Get(qt.trigger, w, "?activate@QAction@@QEAAXW4ActionEvent@1@@Z")
            && Get(qt.actions, w, "?actions@QWidget@@QEBA?AV?$QList@PEAVQAction@@@@XZ")
            && Get(qt.disposeList, c, "?dispose@QListData@@SAXPEAUData@1@@Z")
            && Get(qt.insertAction, w, "?insertAction@QWidget@@QEAAXPEAVQAction@@0@Z")
            && Get(qt.removeAction, w, "?removeAction@QWidget@@QEAAXPEAVQAction@@@Z");
    }
    void OnMenuClick(void*) { SetOn(!g_on); }
}

void Install()
{
    g_opts = static_cast<uint8_t**>(Ape(kOpts));
    void* frame = Ape(kModelFrame); void* text = Ape(kText);
    if (!g_opts || !frame || !text) { rp::Log("previewinfo: APE binary not recognised, off"); return; }
    g_ready = rp::host->Detour(rp::self, text, reinterpret_cast<void*>(&hk_Text), reinterpret_cast<void**>(&g_text))
           && rp::host->Detour(rp::self, frame, reinterpret_cast<void*>(&hk_ModelFrame), reinterpret_cast<void**>(&g_origFrame));
    if (void* label = Ape(kText3D); g_ready && label && !rp::host->Detour(rp::self, label, reinterpret_cast<void*>(&hk_Text3D), reinterpret_cast<void**>(&g_text3D)))
        rp::Log("previewinfo: frame label detour FAILED, APE's stays");
    g_on = g_ready && rp::ConfigGetBool("previewinfo", "enabled", false);
    rp::Log("previewinfo: %s", g_ready ? "detours ok" : "detour FAILED");
}

void MenuEntry(void* widget, void*& action, const char* text, ModToolsCallback click, int place, bool checked, bool enabled)
{
    const ModToolsUiApi* ui = rp::host->ui;
    if (!ui || !rp::HasUi(&ui->SetActionChecked) || !Bind()) return;
    void* menu = qt.sender(widget);
    if (!menu) return;
    if (!action)
    {
        action = rp::host->AddMenuItem(rp::self, menu, text, click, nullptr);
        if (!action) return;
        qt.setParent(action, widget);   // the menu's clear() must not delete it
    }
    qt.removeAction(menu, action);
    ListData* l = nullptr;
    qt.actions(menu, &l);
    void* before = l && place >= 0 && l->end - l->begin > place ? l->array[l->begin + place] : nullptr;
    if (l && l->ref != -1 && InterlockedDecrement(reinterpret_cast<volatile LONG*>(&l->ref)) == 0) qt.disposeList(l);
    qt.insertAction(menu, before, action);
    ui->SetActionChecked(action, 1, checked);
    ui->SetActionEnabled(action, enabled);
}
void DropEntry(void*& action)
{
    if (action) qt.deleteLater(action);
    action = nullptr;
}
void ClickEntry(void* action) { if (action) qt.trigger(action, 0); }

void OnLodMenu(void* widget)
{
    if (g_ready) MenuEntry(widget, g_action, "Show Model Info", &OnMenuClick, 1, g_on, true);   // after Show Bounding Box
}

size_t CosmeticBones(const void* mesh, size_t bones)
{
    const Known k = mesh ? Cosmetic(Str(mesh, 0)) : Known{};
    return k.total == bones && k.count < bones ? k.count : 0;
}

bool On() { return g_on; }

void SetOn(bool on)
{
    if (on == g_on || !g_ready) return;
    g_on = on;
    g_builtAt = 0;
    rp::ConfigSet("previewinfo", "enabled", on ? "1" : "0");
    Refresh();
}

void SetNote(const std::string& text) { g_note = text; }
void Refresh()
{
    HMODULE qw = GetModuleHandleW(L"Qt5Widgets64r.dll");
    auto update = qw ? reinterpret_cast<void (*)(void*)>(GetProcAddress(qw, "?update@QWidget@@QEAAXXZ")) : nullptr;
    if (g_widget && update) update(g_widget);
}

void BeforeFrame(void* widget) { g_widget = widget; g_inFrame = true; NewFrame(); }
void AfterFrame() { g_inFrame = false; ba::boneview::AfterFrame(); Draw(false); }
float TextBottom()   // with room for a frame number of its own line
{
    const float top = g_bottom > 0 ? g_bottom : 20 - kLineHeight;
    return top + kLineHeight * ((g_on ? float(std::count(g_lines.begin(), g_lines.end(), '\n') + 1) : 0) + (g_lastFrame.empty() ? 0 : 1)) + 4;
}
void Text(const char* text, float x, float y, const float* color) { if (g_text) g_text(text, Ape(kFont), x, y, color); }
void Tick() { ba::boneview::Tick(g_widget); }
void Shutdown()
{
    g_on = false;
    DropEntry(g_action);
    ba::boneview::Shutdown();
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("previewinfo", 0) != 0) return false;
    const std::string arg = c.size() > 12 ? c.substr(12) : "";
    if (arg == "on" || arg == "off") SetOn(arg == "on");
    if (arg == "click") ClickEntry(g_action);   // test harness: a click on the menu entry
    reply = arg == "dump" ? Dump() : std::string("previewinfo ") + (!g_ready ? "FAILED" : g_on ? "on" : "off") + "\n" + g_lines;
    return true;
}
}
