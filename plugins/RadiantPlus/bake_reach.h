#pragma once
// Where a probe's rays went: nested bit grids around the probe, filled while it is traced. An edit whose bounds touch no
// marked cell cannot change the trace.
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>

namespace br::bakereach
{
const int kSide = 128, kLevels = 4;
const float kCell[kLevels] = {32.0f, 128.0f, 512.0f, 2048.0f};
const size_t kWords = size_t(kSide) * kSide * kSide / 64;
const float kMargin = 2.0f;   // covers the walk's rounding at cell borders

struct Box { float lo[3], hi[3]; };

class Reach
{
public:
    Reach() : m_bits(new std::atomic<uint64_t>[kWords * kLevels]) {}
    void Reset(const float center[3])
    {
        std::memcpy(m_c, center, sizeof m_c);
        m_open = false;
        for (size_t i = 0; i < kWords * kLevels; ++i) m_bits[i].store(0, std::memory_order_relaxed);
    }
    static size_t Bytes() { return kWords * kLevels * 8; }
    const float* Center() const { return m_c; }
    bool Open() const { return m_open.load(std::memory_order_relaxed); }   // a ray left the outer grid's origin range
    void CopyTo(uint64_t* out) const { for (size_t i = 0; i < kWords * kLevels; ++i) out[i] = m_bits[i].load(std::memory_order_relaxed); }
    void CopyFrom(const uint64_t* in) { for (size_t i = 0; i < kWords * kLevels; ++i) m_bits[i].store(in[i], std::memory_order_relaxed); }

    // Marks every cell the segment org + dir * [0, t] passes, each part on the finest grid that holds it.
    void Mark(const float org[3], const float dir[3], float t)
    {
        if (!(t > 0.0f)) return;
        float at = 0.0f;
        bool inside = false;
        for (int l = 0; l < kLevels && at < t; ++l)
        {
            const float half = kCell[l] * float(kSide / 2);
            if (!inside)
            {
                for (int a = 0; a < 3; ++a) if (!(std::fabs(org[a] - m_c[a]) < half)) goto next;
                inside = true;
            }
            {
                float out = t;
                for (int a = 0; a < 3; ++a)
                {
                    if (dir[a] == 0.0f) continue;
                    const float e = ((dir[a] > 0.0f ? half : -half) - (org[a] - m_c[a])) / dir[a];
                    if (e < out) out = e;
                }
                if (out > at) Walk(l, org, dir, at, out);
                at = out;
            }
        next:;
        }
        if (!inside) m_open.store(true, std::memory_order_relaxed);
    }

    bool Touches(const Box& b) const
    {
        const float outer = kCell[kLevels - 1] * float(kSide / 2);
        for (int a = 0; a < 3; ++a)
            if (!(b.lo[a] - kMargin - m_c[a] > -outer) || !(b.hi[a] + kMargin - m_c[a] < outer)) return true;
        for (int l = 0; l < kLevels; ++l)
        {
            int lo[3], hi[3];
            bool any = true;
            for (int a = 0; a < 3; ++a)
            {
                lo[a] = int(std::floor((b.lo[a] - kMargin - m_c[a]) / kCell[l])) + kSide / 2;
                hi[a] = int(std::floor((b.hi[a] + kMargin - m_c[a]) / kCell[l])) + kSide / 2;
                if (hi[a] < 0 || lo[a] >= kSide) any = false;
                if (lo[a] < 0) lo[a] = 0;
                if (hi[a] >= kSide) hi[a] = kSide - 1;
            }
            if (!any) continue;
            for (int z = lo[2]; z <= hi[2]; ++z)
                for (int y = lo[1]; y <= hi[1]; ++y)
                    for (int x = lo[0]; x <= hi[0]; ++x)
                    {
                        const size_t i = Index(l, x, y, z);
                        if (m_bits[i >> 6].load(std::memory_order_relaxed) >> (i & 63) & 1) return true;
                    }
        }
        return false;
    }

private:
    static size_t Index(int l, int x, int y, int z) { return ((size_t(l) * kSide + size_t(z)) * kSide + size_t(y)) * kSide + size_t(x); }
    void Set(int l, const int c[3])
    {
        const size_t i = Index(l, c[0], c[1], c[2]);
        const uint64_t bit = uint64_t(1) << (i & 63);
        std::atomic<uint64_t>& w = m_bits[i >> 6];
        if (!(w.load(std::memory_order_relaxed) & bit)) w.fetch_or(bit, std::memory_order_relaxed);
    }
    void Walk(int l, const float org[3], const float dir[3], float from, float to)
    {
        const float inv = 1.0f / kCell[l];
        int c[3], end[3], step[3];
        float next[3], delta[3];
        int left = 0;
        for (int a = 0; a < 3; ++a)
        {
            const float o = (org[a] - m_c[a]) * inv + float(kSide / 2), d = dir[a] * inv;
            c[a] = Clamp(int(std::floor(o + d * from)));
            end[a] = Clamp(int(std::floor(o + d * to)));
            step[a] = end[a] > c[a] ? 1 : -1;
            left += step[a] * (end[a] - c[a]);
            delta[a] = d != 0.0f ? std::fabs(1.0f / d) : 1e30f;
            next[a] = d != 0.0f ? (float(c[a] + (d > 0.0f ? 1 : 0)) - o) / d : 1e30f;
        }
        Set(l, c);
        for (; left > 0; --left)
        {
            int a = -1;
            for (int k = 0; k < 3; ++k) if (c[k] != end[k] && (a < 0 || next[k] < next[a])) a = k;
            c[a] += step[a];
            next[a] += delta[a];
            Set(l, c);
        }
    }
    static int Clamp(int v) { return v < 0 ? 0 : v >= kSide ? kSide - 1 : v; }

    float m_c[3]{};
    std::atomic<bool> m_open{false};
    std::unique_ptr<std::atomic<uint64_t>[]> m_bits;
};
}
