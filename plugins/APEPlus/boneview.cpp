// The preview's bone overlay (Draw Axis, Draw Names, Draw Parenting) redrawn, see boneview.h.
#include "modtools_plugin.hpp"
#include "boneview.h"
#include "previewinfo.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

namespace ba::boneview
{
namespace
{
    const uintptr_t kOverlay = 0x140144440;   // (opts, ModelInst holder): axes, names and parenting of one model
    const uintptr_t kOpts = 0x14118D620;      // previewWindowOpts*
    const uintptr_t kLines = 0x140589010;     // (material handle, line count, pixel width, vertex pairs)
    const uintptr_t kCone = 0x14058D6C0;      // (angles, center, radius, height, color, sides, axis, flip): the tip is on +axis

    const uintptr_t kViewOf = 0x140338A60;    // (camera, view out, float fov)
    const uintptr_t kFont = 0x141312A90;
    const uintptr_t kGlyph = 0x1403C2900;     // (font, char): the glyph, its advance is the byte at +4
    const float kFov = 65;                    // what APE's render passes

    const size_t kOptsCamera = 16, kOptsWidth = 16, kOptsHeight = 20, kOptsLineMaterial = 2424, kOptsAxis = 46393, kOptsAxisSize = 46396, kOptsParents = 46400, kOptsNames = 46401;
    const size_t kInstOrigin = 16, kInstAxis = 28, kInstAnim = 104, kInstPosed = 144, kInstRoot = 192;
    const size_t kModelBones = 120, kModelBind = 144, kModelNames = 216, kNameSize = 32, kBoneSize = 64, kBoneParent = 32, kPoseSize = 32, kPosePos = 16;
    const size_t kMaxBones = 4096;

    // 0xAABBGGRR
    const uint32_t kRootJoint = 0xFF5A5AFF, kRootLink = 0xFF8C8CDC;
    const uint32_t kAxes[3] = {0xFF0000FF, 0xFF00FF00, 0xFFFF0000};

    const uint32_t kPalette[] = {0xFF4EC1F2, 0xFFF2A54E, 0xFF5A66F2, 0xFF68D05F, 0xFFEA7AB4, 0xFFCFD645, 0xFF4E93F2, 0xFFB87AF2, 0xFF4ADBB9, 0xFFF59B8E};
    const float kCosmeticShade = 0.6f;
    const size_t kColors = sizeof kPalette / sizeof kPalette[0];
    uint32_t Shade(uint32_t c, float s)   // under 1 = darker, over 1 = toward white
    {
        uint32_t out = 0xFF000000;
        for (int k = 0; k < 24; k += 8)
        {
            const float v = float((c >> k) & 255), r = s <= 1 ? v * s : v + (255 - v) * (s - 1);
            out |= uint32_t(r) << k;
        }
        return out;
    }

    std::string g_color = "theme";   // theme, limbs or rrggbb
    uint32_t FromRgb(uint32_t rgb) { return 0xFF000000 | (rgb & 0xFF) << 16 | (rgb & 0xFF00) | (rgb >> 16 & 0xFF); }
    // The one color of the skeleton: the theme's accent, lightened when too dark for the preview.
    uint32_t OneColor()
    {
        char* end = nullptr;
        const unsigned long rgb = strtoul(g_color.c_str(), &end, 16);
        if (g_color.size() == 6 && end && !*end) return FromRgb(uint32_t(rgb));
        static uint32_t accent = kPalette[0];
        static ULONGLONG askedAt = 0;
        if (askedAt && GetTickCount64() - askedAt < 500) return accent;
        askedAt = GetTickCount64();
        ModToolsThemeColors t{sizeof t};
        if (!rp::Has(&rp::host->ThemeColors) || !rp::host->ThemeColors || !rp::host->ThemeColors(rp::self, &t)) return accent;
        const float lum = 0.3f * float(t.accent >> 16 & 255) + 0.59f * float(t.accent >> 8 & 255) + 0.11f * float(t.accent & 255);
        accent = FromRgb(t.accent);
        if (lum < 120) accent = Shade(accent, 1 + (120 - lum) / (255 - lum));
        return accent;
    }

    struct Vec { float x, y, z; };
    struct Vert { Vec p; uint32_t color; };
    Vec operator+(Vec a, Vec b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
    Vec operator-(Vec a, Vec b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
    Vec operator*(Vec a, float s) { return {a.x * s, a.y * s, a.z * s}; }
    float Dot(Vec a, Vec b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
    float Length(Vec a) { return std::sqrt(a.x * a.x + a.y * a.y + a.z * a.z); }

    using OverlayFn = void (*)(uint8_t* opts, uint8_t** holder);
    using LinesFn = void (*)(void* material, unsigned count, int width, const Vert* verts);
    using ConeFn = int64_t (*)(const float* angles, const float* center, float radius, float height, const uint32_t* color, int sides, int axis, char flip);
    struct View { Vec origin, forward, left, up; float tanUp, tanLeft; float rest[8]; };
    using ViewFn = void (*)(const void* camera, View* out, float fov);
    using GlyphFn = const uint8_t* (*)(void* font, unsigned ch);
    ViewFn g_viewOf = nullptr;
    GlyphFn g_glyph = nullptr;
    void* g_font = nullptr;
    OverlayFn g_orig = nullptr;
    LinesFn g_lines = nullptr;
    ConeFn g_cone = nullptr;
    bool g_on = false, g_ready = false;
    bool g_showCosmetic = true;
    size_t g_cosmetic = 0, g_cosmeticFrame = 0;   // cosmetic bones in the preview: last frame, this one so far
    void* g_action = nullptr;                     // Show Cosmetic Bones
    std::string g_cosmeticNames;                  // the last model's first and last one, for "boneview"
    int g_bones = 0, g_links = 0, g_rootLinks = 0, g_zero = 0, g_parked = 0, g_roots = 0;   // the last model drawn
    double g_ms = 0;                          // the last model's draw time
    int g_named = 0, g_hidden = 0;            // this frame's names

    // ---- the pose ----
    struct Pose
    {
        std::vector<Vec> joints;     // world space, the roots first
        std::vector<Vec> axes;       // three unit vectors per joint
        std::vector<int> parents;    // index into joints, -1 = none
        std::vector<char> parked;    // hidden by the anim, see Park
        std::vector<char> hidden;    // not drawn: parked, or cosmetic while those are off
        int roots = 0;
        size_t cosmeticFrom = 0;     // the first cosmetic bone, all after it are cosmetic too
    };
    size_t CountRaw(const uint8_t* p, size_t off, size_t item)
    {
        const uint8_t* const* v = reinterpret_cast<const uint8_t* const*>(p + off);
        return v[0] && v[1] > v[0] ? size_t(v[1] - v[0]) / item : 0;
    }
    Vec Rotate(const float* q, Vec v)   // com_math's quat to axis, rows
    {
        const float n = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3], s = n > 0 ? 2 / n : 0;
        const float x = q[0], y = q[1], z = q[2], w = q[3];
        return {v.x * (1 - s * (y * y + z * z)) + v.y * s * (x * y - z * w) + v.z * s * (x * z + y * w),
                v.x * s * (x * y + z * w) + v.y * (1 - s * (x * x + z * z)) + v.z * s * (y * z - x * w),
                v.x * s * (x * z - y * w) + v.y * s * (y * z + x * w) + v.z * (1 - s * (x * x + y * y))};
    }
    Vec Turn(const float* a, Vec p) { return {p.x * a[0] + p.y * a[3] + p.z * a[6], p.x * a[1] + p.y * a[4] + p.z * a[7], p.x * a[2] + p.y * a[5] + p.z * a[8]}; }
    bool CountsRaw(uint8_t** holder, size_t& bones, size_t& bind, size_t& posed)
    {
        __try
        {
            const uint8_t* inst = *holder;
            const uint8_t* wrap = inst ? *reinterpret_cast<uint8_t* const*>(inst) : nullptr;
            const uint8_t* model = wrap ? *reinterpret_cast<uint8_t* const*>(wrap + 104) : nullptr;
            if (!model) return false;
            bones = CountRaw(model, kModelBones, kBoneSize);
            bind = CountRaw(model, kModelBind, kPoseSize);
            posed = *reinterpret_cast<void* const*>(inst + kInstAnim) ? CountRaw(inst, kInstPosed, kPoseSize) : 0;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    bool FillRaw(uint8_t** holder, size_t bones, size_t roots, bool posed, Vec* joints, Vec* axes, int* parents)
    {
        __try
        {
            const uint8_t* inst = *holder;
            const uint8_t* model = *reinterpret_cast<uint8_t* const*>(*reinterpret_cast<uint8_t* const*>(inst) + 104);
            const uint8_t* bone = *reinterpret_cast<uint8_t* const*>(model + kModelBones);
            const uint8_t* bind = *reinterpret_cast<uint8_t* const*>(model + kModelBind);
            const uint8_t* pose = *reinterpret_cast<uint8_t* const*>(inst + kInstPosed);
            const float* a = reinterpret_cast<const float*>(inst + kInstAxis);
            const Vec origin = *reinterpret_cast<const Vec*>(inst + kInstOrigin);
            const float* motion = reinterpret_cast<const float*>(inst + kInstRoot);
            const float n = motion[0] * motion[0] + motion[1] * motion[1] + motion[2] * motion[2] + motion[3] * motion[3];
            for (size_t i = 0; i < roots + bones; ++i)
            {
                const uint8_t* from = i < roots || !posed ? bind + i * kPoseSize : pose + (i - roots) * kPoseSize;
                const float* q = reinterpret_cast<const float*>(from);
                const bool moved = i < roots && posed && n > 0.5f && n < 2.0f;   // the anim's root motion
                Vec p = *reinterpret_cast<const Vec*>(from + kPosePos);
                if (moved) p = Rotate(motion, p) + *reinterpret_cast<const Vec*>(motion + 4);
                joints[i] = Turn(a, p) + origin;
                for (int k = 0; k < 3; ++k)
                {
                    Vec e = Rotate(q, Vec{k == 0 ? 1.f : 0.f, k == 1 ? 1.f : 0.f, k == 2 ? 1.f : 0.f});
                    if (moved) e = Rotate(motion, e);
                    axes[i * 3 + size_t(k)] = Turn(a, e);
                }
                parents[i] = -1;
                if (i < roots) continue;
                const int parent = *reinterpret_cast<const int*>(bone + (i - roots) * kBoneSize + kBoneParent);
                if (parent >= 0 && size_t(parent) < bones) parents[i] = int(roots) + parent;
                else if (roots == 1) parents[i] = 0;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // Anims hide an unused part by moving its bone some 20000 units away. Those and their children are not drawn.
    void Park(Pose& pose)
    {
        const size_t count = pose.joints.size();
        std::vector<float> length(count, 0.f);
        for (size_t i = 0; i < count; ++i)
            if (pose.parents[i] >= 0) length[i] = Length(pose.joints[i] - pose.joints[size_t(pose.parents[i])]);
        std::vector<float> sorted = length;
        std::nth_element(sorted.begin(), sorted.begin() + ptrdiff_t(count / 2), sorted.end());
        const float limit = std::max(5000.f, sorted[count / 2] * 20);
        pose.parked.assign(count, 0);
        for (size_t i = 0; i < count; ++i)
            if (const int p = pose.parents[i]; p >= 0) pose.parked[i] = length[i] > limit || (size_t(p) < i && pose.parked[size_t(p)]);
    }
    const void* MeshRaw(uint8_t** holder)
    {
        __try { return *holder && *reinterpret_cast<uint8_t**>(*holder) ? *reinterpret_cast<void* const*>(*reinterpret_cast<uint8_t**>(*holder) + 104) : nullptr; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
    }
    size_t Cosmetics(uint8_t** holder)
    {
        size_t bones = 0, bind = 0, posed = 0;
        return CountsRaw(holder, bones, bind, posed) ? ba::previewinfo::CosmeticBones(MeshRaw(holder), bind) : 0;
    }
    bool ReadPose(uint8_t** holder, Pose& out)
    {
        size_t bones = 0, bind = 0, posed = 0;
        if (!CountsRaw(holder, bones, bind, posed) || bind < bones || !bind || bind > kMaxBones || (posed && posed < bones)) return false;
        out.roots = int(bind - bones);
        out.joints.resize(bind);
        out.axes.resize(bind * 3);
        out.parents.resize(bind);
        if (!FillRaw(holder, bones, bind - bones, posed != 0, out.joints.data(), out.axes.data(), out.parents.data())) return false;
        Park(out);
        out.cosmeticFrom = bind - Cosmetics(holder);
        out.hidden = out.parked;
        if (!g_showCosmetic) std::fill(out.hidden.begin() + ptrdiff_t(out.cosmeticFrom), out.hidden.end(), char(1));
        return true;
    }
    bool NameRaw(uint8_t** holder, size_t index, char* out, size_t cap)   // the bone's name, bind pose order
    {
        __try
        {
            const uint8_t* model = *reinterpret_cast<uint8_t* const*>(*reinterpret_cast<uint8_t* const*>(*holder) + 104);
            if (index >= CountRaw(model, kModelNames, kNameSize)) return false;
            const uint8_t* s = *reinterpret_cast<uint8_t* const*>(model + kModelNames) + index * kNameSize;
            const size_t size = *reinterpret_cast<const size_t*>(s + 16);
            if (!size || size >= cap) return false;
            memcpy(out, *reinterpret_cast<const size_t*>(s + 24) >= 16 ? *reinterpret_cast<uint8_t* const*>(s) : s, size);
            out[size] = 0;
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }
    // A palette entry per joint: a chain keeps its color, at a fork the largest branch does and the others take new ones.
    std::vector<uint32_t> Colors(const Pose& pose)
    {
        const size_t count = pose.parents.size();
        std::vector<int> size(count, 1), heavy(count, -1), rank(count, 0), forks(count, 0), entry(count, -1), chain;
        for (size_t i = 0; i < count; ++i)
            for (int p = pose.parents[i], n = 0; p >= 0 && n < 256; p = pose.parents[size_t(p)], ++n) ++size[size_t(p)];
        for (size_t i = 0; i < count; ++i)
        {
            const int p = pose.parents[i];
            if (p >= 0 && (heavy[size_t(p)] < 0 || size[i] > size[size_t(heavy[size_t(p)])])) heavy[size_t(p)] = int(i);
        }
        for (size_t i = 0; i < count; ++i)
        {
            const int p = pose.parents[i];
            if (p >= 0 && heavy[size_t(p)] != int(i)) rank[i] = ++forks[size_t(p)];
        }
        std::vector<uint32_t> out(count);
        for (size_t i = 0; i < count; ++i)
        {
            chain.clear();
            for (int k = int(i); k >= 0 && entry[size_t(k)] < 0 && chain.size() < 256; k = pose.parents[size_t(k)]) chain.push_back(k);
            for (size_t c = chain.size(); c-- > 0;)
            {
                const size_t k = size_t(chain[c]);
                const int p = pose.parents[k];
                entry[k] = p < 0 ? 0 : (std::max(entry[size_t(p)], 0) + rank[k]) % int(kColors);
            }
            out[i] = kPalette[entry[i] < 0 ? 0 : entry[i]];
        }
        return out;
    }
    // The distance to the nearest other joint, 0 = none or a model too big to ask.
    std::vector<float> Spacing(const std::vector<Vec>& joints, const std::vector<char>& hidden)
    {
        std::vector<float> out(joints.size(), 0.f);
        if (joints.size() > 1024) return out;
        for (size_t i = 0; i < joints.size(); ++i)
            for (size_t k = i + 1; k < joints.size(); ++k)
            {
                if (hidden[i] || hidden[k]) continue;
                const float d = Length(joints[i] - joints[k]);
                if (!(d > 0.001f)) continue;
                if (!out[i] || d < out[i]) out[i] = d;
                if (!out[k] || d < out[k]) out[k] = d;
            }
        return out;
    }

    // ---- the shapes ----
    std::vector<Vert> g_verts, g_sticks, g_fine;
    void Line(Vec a, Vec b, uint32_t color) { g_verts.push_back({a, color}); g_verts.push_back({b, color}); }
    void Cone(Vec from, Vec to, float radius, uint32_t color)   // the base at from, the tip at to
    {
        const Vec d = to - from, mid = (from + to) * 0.5f;
        const float deg = 57.29578f, angles[3] = {-std::atan2(d.z, std::sqrt(d.x * d.x + d.y * d.y)) * deg, std::atan2(d.y, d.x) * deg, 0};
        g_cone(angles, &mid.x, radius, Length(d), &color, 4, 0, 0);
    }
    void Bone(Vec parent, Vec child, float length, float radius, float pixels, uint32_t color)   // pixels: the radius on screen
    {
        if (pixels < 5) { g_sticks.push_back({parent, color}); g_sticks.push_back({child, color}); return; }   // too thin for faces
        const Vec d = (child - parent) * (1 / length);
        const float flat = std::sqrt(d.x * d.x + d.y * d.y);
        const float cy = flat > 0 ? d.x / flat : 1, sy = flat > 0 ? d.y / flat : 0;
        const Vec right{sy, -cy, 0}, up{-d.z * cy, -d.z * sy, flat};
        const Vec waist = parent + d * std::min(length * 0.15f, radius * 1.5f);
        Cone(waist, child, radius, color);
        Cone(waist, parent, radius, Shade(color, 0.7f));
        const uint32_t edge = Shade(color, 0.5f);
        const float r = radius * 1.03f;      // clear of the faces
        const Vec ring[4] = {waist + right * r, waist + up * r, waist - right * r, waist - up * r};
        for (int i = 0; i < 4; ++i)
        {
            Line(ring[i], ring[(i + 1) % 4], edge);
            Line(parent, ring[i], edge);
            Line(ring[i], child, edge);
        }
    }
    void Joint(Vec p, const View& view, float radius, uint32_t color)   // a ring that faces the camera
    {
        const Vec c = p - view.forward * radius;   // in front of the bones that meet here
        const int kSides = 10;
        Vec last = c + view.left * radius;
        for (int i = 1; i <= kSides; ++i)
        {
            const float t = 6.2831853f * float(i) / float(kSides);
            const Vec next = c + view.left * (radius * std::cos(t)) + view.up * (radius * std::sin(t));
            Line(last, next, color);
            last = next;
        }
    }
    void Flush(uint8_t* opts, int width)
    {
        if (!g_verts.empty()) g_lines(opts + kOptsLineMaterial, unsigned(g_verts.size() / 2), width, g_verts.data());
        g_verts.clear();
    }

    // ---- the names ----
    struct Screen
    {
        View view;
        float width, height;
        float Depth(Vec p) const { return Dot(p - view.origin, view.forward); }
        float Pixels(float size, float depth) const { return depth > 0 ? size / (depth * view.tanUp) * height * 0.5f : 0; }
        float Units(float pixels, float depth) const { return depth > 0 ? pixels * 2 * depth * view.tanUp / height : 0; }
        bool Project(Vec p, float& x, float& y) const
        {
            const float z = Depth(p);
            if (z < 0.01f) return false;
            x = (1 - Dot(p - view.origin, view.left) / (z * view.tanLeft)) * 0.5f * width;
            y = (1 - Dot(p - view.origin, view.up) / (z * view.tanUp)) * 0.5f * height;
            return x >= 0 && y >= 0 && x < width && y < height;
        }
        Vec At(float x, float y, float depth) const
        {
            return view.origin + view.forward * depth + view.left * ((1 - 2 * x / width) * view.tanLeft * depth) + view.up * ((1 - 2 * y / height) * view.tanUp * depth);
        }
    };
    const float kRow = 13;                       // the font's line height
    struct Span { float y, x0, x1; };
    std::vector<std::vector<Span>> g_rows;       // this frame's labels by kRow, every model's
    std::unordered_map<std::string, bool> g_left, g_nextLeft;   // the side each label was on last frame, so it stays put
    // The joint under the mouse. Its label is drawn after every model, the others keep clear of it.
    struct Point { float x, y; uint8_t** holder; int index; };
    struct Rect { float x0 = 0, y0 = 0, x1 = 0, y1 = 0; bool Same(const Rect& o) const { return std::fabs(x0 - o.x0) + std::fabs(y0 - o.y0) + std::fabs(x1 - o.x1) + std::fabs(y1 - o.y1) < 2; } };
    std::vector<Point> g_points;                 // the joints on screen, last frame
    uint8_t** g_hoverHolder = nullptr;
    int g_hoverIndex = -1;
    struct Far { float length; std::string text; };
    std::vector<Far> g_far;                      // the longest links of the last frame, for "boneview far"
    bool g_wantFar = false;
    std::string g_hoverText;                     // set by the hovered model's draw, one line per joint at that place
    Rect g_hoverRect, g_reserved;
    float g_width = 0, g_height = 0;             // the preview, last frame
    float g_testX = -1, g_testY = -1;            // test harness: a mouse position in the preview
    bool Free(float x0, float x1, float y)
    {
        const int row = int(y / kRow);
        for (int r = std::max(0, row - 1); r <= row + 1 && r < int(g_rows.size()); ++r)
            for (const Span& s : g_rows[size_t(r)])
                if (std::fabs(s.y - y) < kRow && x0 < s.x1 && s.x0 < x1) return false;
        return true;
    }
    float TextWidth(const char* text)
    {
        float w = 0;
        for (; *text; ++text)
            if (const uint8_t* g = g_glyph(g_font, static_cast<unsigned char>(*text))) w += g[4];
        return w;
    }
    struct Label { std::string text; float x, y; };
    std::vector<Label> g_labels;                 // drawn after every model, so no bones cover them
    void Reserve(const Rect& r)
    {
        for (float y = r.y0; y < r.y1; y += kRow)
            if (y >= 0 && size_t(y / kRow) < g_rows.size()) g_rows[size_t(y / kRow)].push_back({y, r.x0, r.x1});
    }
    // A name goes right or left of its joint or is left out. Parents come before their children, so the main bones win.
    void Names(uint8_t** holder, const Pose& pose, const Screen& screen)
    {
        const float kGap = 8;
        if (g_rows.empty())
        {
            g_rows.resize(size_t(screen.height / kRow) + 2);
            const float top = ba::previewinfo::TextBottom();   // APE's and Show Model Info's lines, the density line
            for (size_t r = 0; r < g_rows.size(); ++r)
                if (const float y = float(r) * kRow; y < top || y > screen.height - 50) g_rows[r].push_back({y, 0, 250});
            Reserve(g_reserved);
        }
        char name[128];
        for (size_t i = 0; i < pose.joints.size(); ++i)
        {
            float x, y;
            if (pose.hidden[i] || (holder == g_hoverHolder && int(i) == g_hoverIndex)) continue;
            if (!screen.Project(pose.joints[i], x, y) || !NameRaw(holder, i, name, sizeof name)) continue;
            const float w = TextWidth(name), ly = y - kRow / 2;
            const auto fits = [&](bool left)
            {
                const float lx = left ? x - kGap - w : x + kGap;
                return lx >= 2 && lx + w <= screen.width - 2 && ly >= 2 && ly + kRow <= screen.height - 2 && Free(lx - 4, lx + w + 4, ly);
            };
            char key[176];
            snprintf(key, sizeof key, "%p %s", static_cast<void*>(holder), name);
            const auto last = g_left.find(key);
            bool left = last != g_left.end() && last->second;
            if (!fits(left)) left = !left;
            if (!fits(left)) { ++g_hidden; continue; }
            g_nextLeft[key] = left;
            const float lx = left ? x - kGap - w : x + kGap;
            g_rows[std::min(size_t(ly / kRow), g_rows.size() - 1)].push_back({ly, lx - 4, lx + w + 4});
            ++g_named;
            g_labels.push_back({name, std::floor(lx), std::floor(ly + kRow - 3)});
        }
    }
    // The hovered joint: its links up to the first bone over everything, its name and those of the joints at the same place.
    void Hovered(uint8_t* opts, uint8_t** holder, const Pose& pose, const Screen& screen, bool links, uint32_t color)
    {
        const size_t at = size_t(g_hoverIndex);
        float x, y;
        if (at >= pose.joints.size() || pose.hidden[at] || !screen.Project(pose.joints[at], x, y)) return;
        const float kFront = 2;
        const uint32_t bright = Shade(color, 1.75f);
        for (int k = int(at), n = 0; links && n < 256 && pose.parents[size_t(k)] >= pose.roots; k = pose.parents[size_t(k)], ++n)
        {
            float ax, ay, bx, by;
            const Vec from = pose.joints[size_t(k)], to = pose.joints[size_t(pose.parents[size_t(k)])];
            if (screen.Depth(from) < 0.01f || screen.Depth(to) < 0.01f) continue;
            screen.Project(from, ax, ay);
            screen.Project(to, bx, by);
            Line(screen.At(ax, ay, kFront), screen.At(bx, by, kFront), bright);
        }
        Flush(opts, 4);
        Joint(screen.At(x, y, kFront), screen.view, screen.Units(7, kFront), 0xFFFFFFFF);
        Flush(opts, 2);
        g_hoverText.clear();
        float w = 0;
        int lines = 0;
        for (size_t i = 0; i < pose.joints.size() && lines < 6; ++i)
        {
            float px, py;
            char name[128];
            if (i != at && (pose.hidden[i] || !screen.Project(pose.joints[i], px, py) || std::fabs(px - x) + std::fabs(py - y) > 1.5f)) continue;
            if (!NameRaw(holder, i, name, sizeof name)) continue;
            if (lines++) g_hoverText += '\n';
            g_hoverText += name;
            w = std::max(w, TextWidth(name));
        }
        const float h = kRow * float(lines), lx = std::max(2.f, x + 14 + w > screen.width - 2 ? x - 14 - w : x + 14);
        const float ly = std::max(2.f, std::min(y - kRow / 2, screen.height - h - 2));
        g_hoverRect = {std::floor(lx) - 4, std::floor(ly), std::floor(lx) + w + 4, std::floor(ly) + h};
    }
    void DrawLabel(const char* text, float x, float y, bool strong = false)
    {
        static const float black[4] = {0, 0, 0, 1}, white[4] = {1, 1, 1, 1}, yellow[4] = {1, 0.95f, 0.3f, 1};
        ba::previewinfo::Text(text, x + 1, y + 1, black);
        ba::previewinfo::Text(text, x, y, strong ? yellow : white);
    }

    void Draw(uint8_t* opts, uint8_t** holder, bool axes, bool parents, bool names)
    {
        static Pose pose;
        if (!*reinterpret_cast<void**>(opts + kOptsLineMaterial) || !ReadPose(holder, pose)) return;
        Screen screen{};
        g_viewOf(opts + kOptsCamera, &screen.view, kFov);
        screen.width = float(*reinterpret_cast<int*>(opts + kOptsWidth));
        screen.height = float(*reinterpret_cast<int*>(opts + kOptsHeight));
        if (!(screen.view.tanUp > 0) || !(screen.view.tanLeft > 0) || screen.width < 16 || screen.height < 16) return;
        const size_t count = pose.joints.size();
        std::vector<uint32_t> colors = g_color == "limbs" ? Colors(pose) : std::vector<uint32_t>(count, OneColor());
        for (size_t i = pose.cosmeticFrom; i < count; ++i) colors[i] = Shade(colors[i], kCosmeticShade);
        const std::vector<float> spacing = Spacing(pose.joints, pose.hidden);
        Vec lo = pose.joints[0], hi = lo;
        for (size_t i = 0; i < count; ++i)
        {
            if (pose.hidden[i]) continue;
            const Vec& j = pose.joints[i];
            lo = {std::min(lo.x, j.x), std::min(lo.y, j.y), std::min(lo.z, j.z)};
            hi = {std::max(hi.x, j.x), std::max(hi.y, j.y), std::max(hi.z, j.z)};
        }
        const float extent = Length(hi - lo);
        // units: a size on screen, held to a part of the model and of the room to the next joint, never under least pixels
        const auto fit = [&](size_t i, float pixels, float part, float room, float least)
        {
            const float depth = screen.Depth(pose.joints[i]);
            float size = screen.Units(pixels, depth);
            if (extent > 0) size = std::min(size, extent * part);
            if (spacing[i] > 0) size = std::min(size, spacing[i] * room);
            return std::max(size, screen.Units(least, depth));
        };
        g_cosmeticNames.clear();
        if (char a[128], b[128]; pose.cosmeticFrom < count && NameRaw(holder, pose.cosmeticFrom, a, sizeof a) && NameRaw(holder, count - 1, b, sizeof b)) g_cosmeticNames = std::string(a) + " to " + b;
        g_bones = int(count); g_roots = pose.roots; g_links = g_rootLinks = g_zero = g_parked = 0;
        g_verts.clear();
        for (size_t i = 0; i < count; ++i)
        {
            const int parent = pose.parents[i];
            if (parent < 0) continue;
            const Vec from = pose.joints[size_t(parent)], to = pose.joints[i];
            const float length = Length(to - from);
            if (!(length > 0.001f)) { ++g_zero; continue; }
            ++g_links;
            if (parent < pose.roots) ++g_rootLinks;
            if (g_wantFar)
            {
                char a[128] = "?", b[128] = "?", line[400];
                NameRaw(holder, size_t(parent), a, sizeof a);
                NameRaw(holder, i, b, sizeof b);
                snprintf(line, sizeof line, "%.1f units, %s (%.1f %.1f %.1f) to %s (%.1f %.1f %.1f)", length, a, from.x, from.y, from.z, b, to.x, to.y, to.z);
                g_far.push_back({length, line});
            }
            if (pose.parked[i]) ++g_parked;
            if (!parents || pose.hidden[i]) continue;
            const float kNear = 0.5f, da = screen.Depth(from), db = screen.Depth(to);
            if (da < kNear && db < kNear) continue;
            const Vec cut = da < kNear || db < kNear ? from + (to - from) * ((kNear - da) / (db - da)) : from;   // where it meets the camera
            const Vec a = da < kNear ? cut : from, b = db < kNear ? cut : to;
            if (parent < pose.roots) { Line(a, b, kRootLink); continue; }   // the root is a pivot, not a limb
            if (i >= pose.cosmeticFrom) { g_fine.push_back({a, colors[i]}); g_fine.push_back({b, colors[i]}); continue; }   // hundreds in a face, a shape each would cover it
            // The thick part is at the parent's end: held to 9 pixels at the nearest it can be.
            const float depth = std::min(da, screen.Depth(from + (to - from) * 0.15f));
            const float radius = std::min({length * 0.08f, extent * 0.015f, screen.Units(9, depth)});
            const bool whole = da >= kNear && db >= kNear;
            Bone(a, b, length, radius, whole ? screen.Pixels(radius, depth) : 0, colors[i]);
        }
        g_verts.insert(g_verts.end(), g_fine.begin(), g_fine.end());
        g_fine.clear();
        Flush(opts, 1);
        g_verts.swap(g_sticks);
        Flush(opts, 2);
        if (axes)
        {
            const float size = *reinterpret_cast<float*>(opts + kOptsAxisSize) / 10;   // APE's Axis Size, 10 by default
            for (size_t i = 0; i < count; ++i)
            {
                if (pose.hidden[i]) continue;
                const float unit = fit(i, 40, 0.06f, 0.8f, 8) * size;
                for (int k = 0; k < 3; ++k) Line(pose.joints[i], pose.joints[i] + pose.axes[i * 3 + size_t(k)] * unit, kAxes[k]);
            }
            Flush(opts, 2);
        }
        if (parents || names)
        {
            for (size_t i = pose.cosmeticFrom; i < count; ++i)
                if (!pose.hidden[i]) Joint(pose.joints[i], screen.view, fit(i, 3, 0.012f, 0.4f, 1.5f), colors[i]);
            Flush(opts, 1);
            for (size_t i = 0; i < pose.cosmeticFrom; ++i)
                if (!pose.hidden[i]) Joint(pose.joints[i], screen.view, fit(i, 4.5f, 0.012f, 0.4f, 1.5f), int(i) < pose.roots ? kRootJoint : Shade(colors[i], 1.45f));
            Flush(opts, 2);
            g_width = screen.width; g_height = screen.height;
            for (size_t i = 0; i < count; ++i)
            {
                float x, y;
                if (!pose.hidden[i] && screen.Project(pose.joints[i], x, y)) g_points.push_back({x, y, holder, int(i)});
            }
            if (holder == g_hoverHolder) Hovered(opts, holder, pose, screen, parents, size_t(g_hoverIndex) < count ? colors[size_t(g_hoverIndex)] : kRootLink);
        }
        if (names) Names(holder, pose, screen);
    }

    void hk_Overlay(uint8_t* opts, uint8_t** holder)
    {
        const bool axes = opts && opts[kOptsAxis], parents = opts && opts[kOptsParents], names = opts && opts[kOptsNames];
        if (g_on && holder) g_cosmeticFrame += Cosmetics(holder);
        if (!g_on || !holder || !(axes || parents || names)) { g_orig(opts, holder); return; }
        opts[kOptsAxis] = opts[kOptsParents] = opts[kOptsNames] = 0;
        g_orig(opts, holder);        // loads the line material
        opts[kOptsAxis] = axes; opts[kOptsParents] = parents; opts[kOptsNames] = names;
        LARGE_INTEGER t0, t1, f;
        QueryPerformanceCounter(&t0);
        Draw(opts, holder, axes, parents, names);
        QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&f);
        g_ms = 1000.0 * double(t1.QuadPart - t0.QuadPart) / double(f.QuadPart);
    }
    void OnCosmeticClick(void*)
    {
        g_showCosmetic = !g_showCosmetic;
        rp::ConfigSet("boneview", "cosmetic", g_showCosmetic ? "1" : "0");
        ba::previewinfo::Refresh();
    }
    void* Ape(uintptr_t ida) { return rp::Ape() ? rp::Ape()->ApeAddress(rp::self, ida) : nullptr; }
}

void Install()
{
    void* overlay = Ape(kOverlay);
    g_lines = reinterpret_cast<LinesFn>(Ape(kLines));
    g_cone = reinterpret_cast<ConeFn>(Ape(kCone));
    g_viewOf = reinterpret_cast<ViewFn>(Ape(kViewOf));
    g_glyph = reinterpret_cast<GlyphFn>(Ape(kGlyph));
    g_font = Ape(kFont);
    if (!overlay || !g_lines || !g_cone || !g_viewOf || !g_glyph || !g_font) { rp::Log("boneview: APE binary not recognised, off"); return; }
    g_ready = rp::host->Detour(rp::self, overlay, reinterpret_cast<void*>(&hk_Overlay), reinterpret_cast<void**>(&g_orig)) != 0;
    g_on = g_ready && rp::ConfigGetBool("boneview", "enabled", true);
    g_showCosmetic = rp::ConfigGetBool("boneview", "cosmetic", true);
    g_color = rp::ConfigGet("boneview", "color", "theme");
    rp::Log("boneview: %s", g_ready ? "detour ok" : "detour FAILED");
}

void OnBonesMenu(void* widget)
{
    if (g_ready) ba::previewinfo::MenuEntry(widget, g_action, "Show Cosmetic Bones", &OnCosmeticClick, -1, g_showCosmetic, g_on && g_cosmetic);
}
void Shutdown() { ba::previewinfo::DropEntry(g_action); }

void BeforeFrame()
{
    g_cosmeticFrame = 0;
    g_rows.clear();
    g_left.swap(g_nextLeft);
    g_nextLeft.clear();
    g_points.clear();
    g_labels.clear();
    g_far.clear();
    g_reserved = g_hoverRect;
    g_hoverRect = Rect{};
    g_hoverText.clear();
    g_named = g_hidden = 0;
}
void AfterFrame()
{
    g_cosmetic = g_cosmeticFrame;
    for (const Label& l : g_labels) DrawLabel(l.text.c_str(), l.x, l.y);
    if (!g_hoverText.empty()) DrawLabel(g_hoverText.c_str(), g_hoverRect.x0 + 4, g_hoverRect.y0 + kRow - 3, true);
    if (!g_hoverRect.Same(g_reserved)) ba::previewinfo::Refresh();   // the other names make room in the next frame
}

using WinIdFn = unsigned long long (*)(void*);
static WinIdFn PreviewWindowFn() { return reinterpret_cast<WinIdFn>(GetProcAddress(GetModuleHandleW(L"Qt5Widgets64r.dll"), "?effectiveWinId@QWidget@@QEBA_KXZ")); }
static HWND g_window = nullptr;

void Tick(void* widget)
{
    if (!g_on || !widget || g_points.empty()) { g_hoverHolder = nullptr; g_hoverIndex = -1; return; }
    if (g_testX < 0 && (GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON) | GetAsyncKeyState(VK_MBUTTON)) & 0x8000) return;   // the camera moves
    static const auto winId = PreviewWindowFn();
    const HWND window = winId ? reinterpret_cast<HWND>(winId(widget)) : nullptr;
    g_window = window;
    RECT client{};
    POINT p{};
    float x = -1, y = -1;
    if (window && GetClientRect(window, &client) && client.right > 0 && client.bottom > 0)
    {
        if (g_testX >= 0) { x = g_testX; y = g_testY; }
        else if (GetCursorPos(&p) && WindowFromPoint(p) == window && ScreenToClient(window, &p))
        {
            x = float(p.x) * g_width / float(client.right);
            y = float(p.y) * g_height / float(client.bottom);
        }
    }
    const Point* best = nullptr;
    float reach = 12;
    for (const Point& j : g_points)
    {
        const float d = x < 0 ? reach : std::sqrt((j.x - x) * (j.x - x) + (j.y - y) * (j.y - y));
        if (d < reach) { reach = d; best = &j; }
    }
    uint8_t** holder = best ? best->holder : nullptr;
    const int index = best ? best->index : -1;
    if (holder == g_hoverHolder && index == g_hoverIndex) return;
    g_hoverHolder = holder; g_hoverIndex = index;
    ba::previewinfo::Refresh();
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("boneview", 0) != 0) return false;
    const std::string arg = c.size() > 9 ? c.substr(9) : "";
    if (g_ready && (arg == "on" || arg == "off"))
    {
        g_on = arg == "on";
        rp::ConfigSet("boneview", "enabled", g_on ? "1" : "0");
        ba::previewinfo::Refresh();
    }
    if (arg.rfind("color ", 0) == 0)
    {
        g_color = arg.substr(6);
        rp::ConfigSet("boneview", "color", g_color.c_str());
        ba::previewinfo::Refresh();
    }
    if (g_ready && (arg == "cosmetic on" || arg == "cosmetic off") && g_showCosmetic != (arg == "cosmetic on")) OnCosmeticClick(nullptr);
    if (arg == "cosmetic click") ba::previewinfo::ClickEntry(g_action);   // test harness: a click on the menu entry
    // Test harness: "boneview mouse <x> <y>" points at a place in the preview, -1 -1 = the real mouse again.
    if (arg.rfind("mouse ", 0) == 0) sscanf_s(arg.c_str() + 6, "%f %f", &g_testX, &g_testY);
    // Test harness: "boneview far", send it twice: the first call asks for the next frame's links.
    if (arg == "far")
    {
        std::sort(g_far.begin(), g_far.end(), [](const Far& a, const Far& b) { return a.length > b.length; });
        reply = "longest links:";
        for (size_t i = 0; i < g_far.size() && i < 12; ++i) reply += "\n" + g_far[i].text;
        g_wantFar = true;
        ba::previewinfo::Refresh();
        return true;
    }
    // Test harness: "boneview axis|parents|names 0|1" or "boneview show <axis><parents><names>" (101) sets APE's flags, not saved.
    uint8_t** opts = static_cast<uint8_t**>(Ape(kOpts));
    const size_t space = arg.find(' ');
    if (opts && *opts && space != std::string::npos)
    {
        const std::string what = arg.substr(0, space);
        const size_t off = what == "axis" ? kOptsAxis : what == "parents" ? kOptsParents : what == "names" ? kOptsNames : 0;
        const std::string flags = arg.substr(space + 1);
        if (what == "show" && flags.size() == 3)
        {
            (*opts)[kOptsAxis] = flags[0] == '1'; (*opts)[kOptsParents] = flags[1] == '1'; (*opts)[kOptsNames] = flags[2] == '1';
        }
        if (off) (*opts)[off] = arg.substr(space + 1) == "1";
        ba::previewinfo::Refresh();
    }
    RECT client{};
    POINT middle{};
    if (g_window && GetClientRect(g_window, &client)) { middle = {client.right / 2, client.bottom / 2}; ClientToScreen(g_window, &middle); }
    char buf[1024];
    snprintf(buf, sizeof buf, "boneview %s, color %s, last model: %d joints, %d roots, %d links (%d to a root), %d of zero length, %d parked, %zu cosmetic %s (%s), names %d shown %d hidden, %.2f ms, preview %.0fx%.0f, window %ldx%ld, hit %d, pointed at: %s",
             !g_ready ? "FAILED" : g_on ? "on" : "off", g_color.c_str(), g_bones, g_roots, g_links, g_rootLinks, g_zero, g_parked, g_cosmetic, g_showCosmetic ? "shown" : "hidden", g_cosmeticNames.c_str(), g_named, g_hidden, g_ms, g_width, g_height, client.right, client.bottom, WindowFromPoint(middle) == g_window ? 1 : 0, g_hoverText.c_str());
    reply = buf;
    return true;
}
}
