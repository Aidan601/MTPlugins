// The game's screen in the weapon preview, see gameframe.h.
#include "modtools_plugin.hpp"
#include "gameframe.h"
#include "previewinfo.h"
#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>

namespace ba::gameframe
{
namespace
{
    const uintptr_t kQuad = 0x14058FC90;    // (x, y, width, height, glyph, color*): one glyph's quad in pane pixels
    const uintptr_t kGlyph = 0x1403C2900;   // (font, char)
    const uintptr_t kFont = 0x141312A90;

    const float kAspect = 16.0f / 9.0f;
    const float kSensorHalf = 7.0f;         // mm, half the height of the game's sensor
    const float kMargin = 1.08f;            // the room around the frame
    const uint32_t kShade = 0x8C000000, kLine = 0xD0FFFFFF, kOutline = 0xA0000000, kDot = 0xFFFFFFFF, kCross = 0xFF30D0FF;   // 0xAABBGGRR

    struct Glyph { uint8_t head[8]; float u0, v0, u1, v1; };
    using QuadFn = void (*)(float x, float y, float w, float h, const Glyph* glyph, const uint32_t* color);
    using GlyphFn = const Glyph* (*)(void* font, unsigned ch);
    QuadFn g_quad = nullptr;
    GlyphFn g_glyph = nullptr;
    void* g_font = nullptr;

    bool g_on = true, g_dot = true;
    int g_fov = kDefaultFov;
    ULONGLONG g_saveAt = 0;
    float g_zoomLength = 0, g_zoomFrac = 0;
    int g_char = '+';                       // a glyph whose middle is solid
    int g_trace = 0;                        // test harness: log the next n lens changes
    float g_rect[4] = {};                   // test harness: the last frame drawn
    float g_aim[2] = {};                    // test harness: the cross's distance from the dot in pixels

    float TanUp()   // of the game's own screen
    {
        const float hip = tanf(float(g_fov) * 0.0087266462f) / kAspect;
        const float length = kSensorHalf / hip, aimed = std::max(length, g_zoomLength);
        return kSensorHalf / (length + (aimed - length) * g_zoomFrac);
    }

    // The stock sky dome shows a line where one of its upright edges runs through the middle of a pixel column.
    // Returns how much wider the view has to be to miss them all.
    float ClearOfSkyEdges(float width, float tanLeft)
    {
        const double kFirst = 3.75, kStep = 11.25, kRadian = 0.017453292519943295, kNear = 0.01;
        for (int step = 0; step < 50; ++step)
        {
            const double scale = 1 + step * 0.0002;
            bool clear = true;
            for (int i = -8; i < 8 && clear; ++i)
            {
                const double t = tan((kFirst + kStep * i) * kRadian) / (tanLeft * scale);
                const double x = width * 0.5 * (1 - t);
                clear = fabs(t) >= 1 || fabs(x - floor(x) - 0.5) > kNear;
            }
            if (clear) return float(scale);
        }
        return 1;
    }
}

void Install()
{
    g_on = rp::ConfigGetBool("weaponpreview", "frame", true);
    g_dot = rp::ConfigGetBool("weaponpreview", "center_dot", false);
    g_fov = std::clamp(atoi(rp::ConfigGet("weaponpreview", "fov_1p", "80").c_str()), kMinFov, kMaxFov);
    if (!rp::Ape()) return;
    g_quad = reinterpret_cast<QuadFn>(rp::Ape()->ApeAddress(rp::self, kQuad));
    g_glyph = reinterpret_cast<GlyphFn>(rp::Ape()->ApeAddress(rp::self, kGlyph));
    g_font = rp::Ape()->ApeAddress(rp::self, kFont);
}

bool On() { return g_on; }
void SetOn(bool on)
{
    if (on == g_on) return;
    g_on = on;
    rp::ConfigSet("weaponpreview", "frame", on ? "1" : "0");
    ba::previewinfo::Refresh();
}

bool DotOn() { return g_dot; }
void SetDot(bool on)
{
    if (on == g_dot) return;
    g_dot = on;
    rp::ConfigSet("weaponpreview", "center_dot", on ? "1" : "0");
    ba::previewinfo::Refresh();
}

int Fov() { return g_fov; }
void SetFov(int fov)
{
    fov = std::clamp(fov, kMinFov, kMaxFov);
    if (fov == g_fov) return;
    g_fov = fov;
    g_saveAt = GetTickCount64() + 500;
    ba::previewinfo::Refresh();
}

int GameFov(const std::string& toolsRoot)
{
    std::ifstream in(toolsRoot + "\\players\\config.ini");
    for (std::string line; std::getline(in, line);)
    {
        int fov = 0;
        if (sscanf(line.c_str(), " FOV = \"%d", &fov) == 1) return std::clamp(fov, kMinFov, kMaxFov);
    }
    return 0;
}

void SetZoom(float focalLength, float frac)
{
    frac = std::clamp(frac, 0.0f, 1.0f);
    const bool changed = focalLength != g_zoomLength || frac != g_zoomFrac;
    g_zoomLength = focalLength;
    g_zoomFrac = frac;
    if (changed && g_trace > 0) { --g_trace; rp::Log("gameframe: lens %.2f mm at %.3f, tangent %.4f", g_zoomLength, g_zoomFrac, TanUp()); }
}

void View(float width, float height, float& tanUp, float& tanLeft)
{
    if (!(width > 0) || !(height > 0)) return;
    const float aspect = width / height, up = TanUp() * (g_on ? kMargin : 1.0f);
    tanUp = aspect < kAspect ? up * kAspect / aspect : up;
    tanLeft = tanUp * aspect;
    const float clear = ClearOfSkyEdges(width, tanLeft);
    tanUp *= clear;
    tanLeft *= clear;
}

void Draw(float width, float height, const float* view)
{
    if ((!g_on && !g_dot) || !g_quad || !g_glyph || !g_font || width < 64 || height < 64) return;
    const Glyph* solid = g_glyph(g_font, unsigned(g_char));
    if (!solid) return;
    float up = 0, left = 0;
    View(width, height, up, left);
    const float h = std::round(height * TanUp() / up / 2) * 2, w = std::round(h * kAspect / 2) * 2;
    const float x0 = std::floor((width - w) / 2), y0 = std::floor((height - h) / 2), x1 = x0 + w, y1 = y0 + h;
    g_rect[0] = x0; g_rect[1] = y0; g_rect[2] = x1; g_rect[3] = y1;

    Glyph dot = *solid;
    dot.u0 = dot.u1 = (solid->u0 + solid->u1) / 2;
    dot.v0 = dot.v1 = (solid->v0 + solid->v1) / 2;
    const float white[4] = {1, 1, 1, 1};
    ba::previewinfo::Text("", 0, 0, white);   // sets the font's 2D state the quads are drawn with
    const auto fill = [&](float ax, float ay, float bx, float by, uint32_t color) { if (bx > ax && by > ay) g_quad(ax, ay, bx - ax, by - ay, &dot, &color); };
    if (g_dot)
    {
        const float cx = std::round(width / 2), cy = std::round(height / 2);
        // the cross: straight ahead (+X) from the eye at rest, far away
        const float ahead = view[3], toLeft = view[6], toUp = view[9];
        if (ahead > 0.1f)
        {
            const float ax = std::round(width / 2 * (1 - toLeft / ahead / left)), ay = std::round(height / 2 * (1 - toUp / ahead / up));
            g_aim[0] = ax - cx; g_aim[1] = ay - cy;
            for (const float grow : {1.0f, 0.0f})
            {
                const uint32_t color = grow > 0 ? kOutline : kCross;
                const float in = 7 - grow, out = 15 + grow, half = 1 + grow;
                fill(ax - out, ay - half, ax - in, ay + half, color);
                fill(ax + in, ay - half, ax + out, ay + half, color);
                fill(ax - half, ay - out, ax + half, ay - in, color);
                fill(ax - half, ay + in, ax + half, ay + out, color);
            }
        }
        const auto round = [&](float r, uint32_t color)   // a square without its corners
        {
            fill(cx - r + 1, cy - r, cx + r - 1, cy - r + 1, color);
            fill(cx - r, cy - r + 1, cx + r, cy + r - 1, color);
            fill(cx - r + 1, cy + r - 1, cx + r - 1, cy + r, color);
        };
        round(4, kOutline);
        round(3, kDot);
    }
    if (!g_on) return;
    fill(0, 0, width, y0, kShade);
    fill(0, y1, width, height, kShade);
    fill(0, y0, x0, y1, kShade);
    fill(x1, y0, width, y1, kShade);
    // outside the screen's edge, so the frame covers nothing of the picture
    const auto border = [&](float in, float out, uint32_t color)
    {
        fill(x0 - out, y0 - out, x1 + out, y0 - in, color);
        fill(x0 - out, y1 + in, x1 + out, y1 + out, color);
        fill(x0 - out, y0 - in, x0 - in, y1 + in, color);
        fill(x1 + in, y0 - in, x1 + out, y1 + in, color);
    };
    border(0, 1, kLine);
    border(1, 2, kOutline);
}

void Tick()
{
    if (!g_saveAt || GetTickCount64() < g_saveAt) return;
    g_saveAt = 0;
    rp::ConfigSet("weaponpreview", "fov_1p", std::to_string(g_fov));
}

void Shutdown()
{
    if (g_saveAt) { g_saveAt = 1; Tick(); }
}

bool Command(const std::string& arg, std::string& reply)
{
    const bool fov = arg == "fov" || !arg.compare(0, 4, "fov "), frame = arg == "frame" || !arg.compare(0, 6, "frame "), dot = arg == "dot" || arg == "dot on" || arg == "dot off";
    if (!fov && !frame && !dot) return false;
    if (dot && arg.size() > 4) SetDot(arg == "dot on");
    if (fov && arg.size() > 4) SetFov(atoi(arg.c_str() + 4));
    if (arg == "frame on" || arg == "frame off") SetOn(arg == "frame on");
    if (!arg.compare(0, 11, "frame char ")) { g_char = atoi(arg.c_str() + 11); ba::previewinfo::Refresh(); }   // test harness: the glyph drawn as a solid
    if (!arg.compare(0, 12, "frame trace ")) g_trace = atoi(arg.c_str() + 12);
    char b[320];
    snprintf(b, sizeof b, "fov %d, dot %s with the cross %.0f %.0f px off, frame %s at %.0f %.0f to %.0f %.0f, zoom lens %.2f mm at %.2f, hip lens %.2f mm, half height tangent %.4f", g_fov, g_dot ? "on" : "off", g_aim[0], g_aim[1], g_on ? "on" : "off",
             g_rect[0], g_rect[1], g_rect[2], g_rect[3], g_zoomLength, g_zoomFrac, kSensorHalf * kAspect / tanf(float(g_fov) * 0.0087266462f), TanUp());
    reply = b;
    return true;
}
}
