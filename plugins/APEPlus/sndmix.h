#pragma once
// BO3's level, distance and pan rules for one sound.
#include <algorithm>
#include <cmath>

namespace ba::sndmix
{
struct Curve { float x[8] = {}, y[8] = {}; };   // y as a gain
struct Pan { float front = 1, back = 0, surround = 0, center = 0, lfe = 0, left = 1, right = 1; };

// the csv scale, 0 to 100, as a gain
inline float Gain(float percent)
{
    const float g = std::pow(10.0f, (std::clamp(percent, 0.0f, 100.0f) - 100.0f) * 0.05f);
    return g < 0.0000152879f ? 0.0f : g;
}

inline float Lerp(float a, float b, float t) { return a + (b - a) * t; }

// PitchMin to PitchMax in cents at 0..1, blended as ratios
inline float Pitch(float minCents, float maxCents, float t) { return std::clamp(Lerp(std::pow(2.0f, minCents / 1200), std::pow(2.0f, maxCents / 1200), t), 0.01f, 1.9f); }

inline float At(const Curve& c, float t)
{
    t = std::clamp(t, 0.0f, 1.0f);
    if (t <= c.x[0]) return c.y[0];
    if (t >= c.x[7]) return c.y[7];
    for (int i = 1; i < 8; ++i)
        if (t <= c.x[i]) { const float span = c.x[i] - c.x[i - 1]; return span > 0 ? Lerp(c.y[i - 1], c.y[i], (t - c.x[i - 1]) / span) : c.y[i]; }
    return 0;
}

// the min curve up to DistMin, the max curve from there to DistMaxDry
inline float Distance(const Curve& nearby, const Curve& away, float distMin, float distMax, float d)
{
    if (d < distMin) return At(nearby, d / distMin);
    return At(away, (d - distMin) / std::max(0.5f, distMax + 0.5f - distMin));
}

// out[sources * output + source], BO3's 8 speakers (FL FR C LFE and two rear pairs) folded to the outputs
inline void Matrix(const Pan& p, float centerSend, bool threeD, float distance, int sources, int outs, float* out)
{
    for (int s = 0; s < sources; ++s)
    {
        float v[8] = {};
        const bool l = sources == 1 || s == 0, r = sources == 1 || s == 1;
        if (s > 1) { }
        else if (threeD)
        {
            // straight ahead, spread over all speakers within 10 units
            const float even = std::sqrt(1.0f / 8), near10 = std::clamp(1 - distance / 10, 0.0f, 1.0f), share = sources == 1 ? 1.0f : 0.5f;
            for (int i = 0; i < 8; ++i) v[i] = Lerp(i < 2 ? std::sqrt(0.5f) : 0.0f, even, near10);
            v[2] = std::max(v[2], centerSend);
            for (float& x : v) x *= share;
        }
        else
        {
            const float left = l ? p.left : 0, right = r ? p.right : 0, middle = sources == 1 ? 1.0f : 0.5f;
            v[0] = p.front * left; v[1] = p.front * right;
            v[2] = std::max(p.center * middle, centerSend * (sources == 1 ? 1.0f : std::sqrt(0.5f)));
            v[3] = p.lfe * middle;
            v[4] = p.surround * left; v[5] = p.surround * right;
            v[6] = p.back * left; v[7] = p.back * right;
        }
        const float half = std::sqrt(0.5f);
        const float stereoL = half * v[0] + 0.5f * (v[2] + v[4] + v[6]), stereoR = half * v[1] + 0.5f * (v[2] + v[5] + v[7]);
        for (int o = 0; o < outs; ++o)
        {
            float g = 0;
            if (outs == 8) g = v[o];
            else if (outs == 6) g = o < 4 ? v[o] : half * (v[o] + v[o + 2]);
            else if (outs == 1) g = 0.5f * (stereoL + stereoR);
            else g = o == 0 ? stereoL : o == 1 ? stereoR : 0;
            out[sources * o + s] = g;
        }
    }
}
}
