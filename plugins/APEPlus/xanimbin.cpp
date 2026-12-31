// Source xanim export reader. (ADS export tracks).
#include "xanimbin.h"
#include <cctype>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>

namespace ba::xanimbin
{
namespace
{
    bool Lz4Block(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t size, size_t enough = SIZE_MAX)   // stops early once `enough` bytes are out
    {
        out.clear();
        out.reserve(size);
        size_t i = 0;
        while (i < n && out.size() < enough)
        {
            const uint8_t tok = src[i++];
            size_t lit = tok >> 4;
            if (lit == 15) { uint8_t b; do { if (i >= n) return false; b = src[i++]; lit += b; } while (b == 255); }
            if (i + lit > n) { out.insert(out.end(), src + i, src + n); return false; }   // the head of a file stored as one run
            out.insert(out.end(), src + i, src + i + lit);
            i += lit;
            if (i >= n || out.size() >= size) break;
            if (i + 2 > n) return false;
            const size_t off = size_t(src[i]) | (size_t(src[i + 1]) << 8);
            i += 2;
            size_t ml = tok & 15;
            if (ml == 15) { uint8_t b; do { if (i >= n) return false; b = src[i++]; ml += b; } while (b == 255); }
            ml += 4;
            if (!off || off > out.size()) return false;
            const size_t st = out.size() - off;
            for (size_t k = 0; k < ml; ++k) out.push_back(out[st + k]);
        }
        return out.size() == size || out.size() >= enough;
    }

    template <class T> T At(const std::vector<uint8_t>& d, size_t i) { T v; memcpy(&v, d.data() + i, sizeof v); return v; }

    // record tags (u16 at 4-byte aligned offsets)
    enum : uint16_t
    {
        kString = 0xC355, kBoneName = 0x360B, kFrame = 0xC723, kBone = 0x745A, kOffset = 0x9383, kScale = 0x1C56,
        kAxisX = 0xDCFD, kAxisY = 0xCCDC, kAxisZ = 0xFCBF, kFrameCount = 0xB917,
        kModelBone = 0xF099, kModelBoneCount = 0x76BA, kModelCosmetic = 0x7836, kModelBoneIndex = 0xDD9A,
        kNote = 0x1675, kVertCount = 0x950D, kVertCount32 = 0x2AEC, kFaceCount = 0xBE92,
    };

    void AxisRow(const std::vector<uint8_t>& d, size_t i, uint16_t tag, Pose& p)
    {
        const int row = tag == kAxisX ? 0 : tag == kAxisY ? 1 : 2;
        for (int c = 0; c < 3; ++c) p.axis[row][c] = float(At<int16_t>(d, i + 2 + size_t(c) * 2)) / 32767.0f;
    }
}

bool Load(const std::string& path, Export& out, std::string& err)
{
    out = Export{};
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::vector<uint8_t> d;
    if (file.size() > 9 && !memcmp(file.data(), "*LZ4*", 5))
    {
        const uint32_t size = At<uint32_t>(file, 5);
        if (size > (64u << 20) || !Lz4Block(file.data() + 9, file.size() - 9, d, size)) { err = "bad LZ4 data in " + path; return false; }
    }
    else d = std::move(file);
    std::vector<Pose>* frame = nullptr;
    Pose* bone = nullptr;
    size_t i = 0;
    auto skipString = [&](size_t from) { const void* z = memchr(d.data() + from, 0, d.size() - from); if (!z) return d.size(); return ((static_cast<const uint8_t*>(z) - d.data()) + 4) & ~size_t(3); };
    while (i + 4 <= d.size())
    {
        const uint16_t tag = At<uint16_t>(d, i);
        if (tag == kString) { i = skipString(i + 4); continue; }
        if (tag == kBoneName)
        {
            const uint16_t idx = At<uint16_t>(d, i + 2);
            const void* z = memchr(d.data() + i + 4, 0, d.size() - i - 4);
            if (!z) break;
            std::string name(reinterpret_cast<const char*>(d.data() + i + 4), static_cast<const uint8_t*>(z) - d.data() - i - 4);
            for (char& c : name) c = char(tolower(static_cast<unsigned char>(c)));
            if (idx >= out.bones.size()) out.bones.resize(size_t(idx) + 1);
            out.bones[idx] = name;
            i = skipString(i + 4);
            continue;
        }
        if (tag == kFrame && i + 8 <= d.size())
        {
            out.frames.emplace_back(out.bones.size());
            if (out.frames.size() > 1)   // a bone a frame leaves out keeps its last pose
                for (size_t b = 0; b < out.bones.size(); ++b) out.frames.back()[b] = out.frames[out.frames.size() - 2][b];
            frame = &out.frames.back();
            bone = nullptr;
            i += 8;
            continue;
        }
        if (tag == kBone)
        {
            const uint16_t idx = At<uint16_t>(d, i + 2);
            bone = frame && idx < frame->size() ? &(*frame)[idx] : nullptr;
            i += 4;
            continue;
        }
        if (tag == kOffset && i + 16 <= d.size()) { if (bone) { memcpy(bone->o, d.data() + i + 4, 12); bone->set = true; } i += 16; continue; }
        if (tag == kScale && i + 16 <= d.size()) { i += 16; continue; }
        if ((tag == kAxisX || tag == kAxisY || tag == kAxisZ) && i + 8 <= d.size())
        {
            if (bone) AxisRow(d, i, tag, *bone);
            i += 8;
            continue;
        }
        if (tag == kFrameCount) { i += 8; continue; }
        if (tag == kNote && !out.frames.empty() && i + 8 < d.size())
        {
            const size_t end = skipString(i + 8); if (end >= d.size() + 4) break;
            out.notes.push_back({ At<int32_t>(d, i + 4), std::string(reinterpret_cast<const char*>(d.data() + i + 8), strnlen(reinterpret_cast<const char*>(d.data() + i + 8), d.size() - i - 8)) });
            i = end; continue;
        }
        i += 4;
    }
    if (out.bones.empty() || out.frames.empty()) { err = "no bones or frames in " + path; return false; }
    return true;
}

bool ModelBox(const std::string& path, float mins[3], float maxs[3], std::string& err)
{
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> file((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()), d;
    if (file.size() > 9 && !memcmp(file.data(), "*LZ4*", 5))
    {
        const uint32_t size = At<uint32_t>(file, 5);
        if (size > (256u << 20) || !Lz4Block(file.data() + 9, file.size() - 9, d, size)) { err = "bad LZ4 data in " + path; return false; }
    }
    else d = std::move(file);
    bool verts = false, any = false;
    for (size_t i = 0; i + 4 <= d.size();)
    {
        const uint16_t tag = At<uint16_t>(d, i);
        const size_t text = tag == kString ? i + 4 : tag == kModelBone ? i + 12 : 0;
        if (text && !verts)
        {
            const void* z = text < d.size() ? memchr(d.data() + text, 0, d.size() - text) : nullptr;
            if (!z) break;
            i = (size_t(static_cast<const uint8_t*>(z) - d.data()) + 4) & ~size_t(3);
            continue;
        }
        if (tag == kVertCount || tag == kVertCount32) { verts = true; i += tag == kVertCount ? 4 : 8; continue; }
        if (verts && tag == kFaceCount) break;
        if (tag != kOffset || i + 16 > d.size()) { i += 4; continue; }
        for (int c = 0; verts && c < 3; ++c)
        {
            const float v = At<float>(d, i + 4 + size_t(c) * 4);
            mins[c] = any && mins[c] < v ? mins[c] : v; maxs[c] = any && maxs[c] > v ? maxs[c] : v;
        }
        any = any || verts; i += 16;
    }
    if (!any) err = "no vertices in " + path;
    return any;
}

size_t CosmeticBones(const std::string& path, size_t& total)
{
    total = 0;
    const size_t kHead = 64u << 10;   // the record follows the bone count, after the export's comments
    std::ifstream f(path, std::ios::binary);
    std::vector<uint8_t> file(kHead), d;
    f.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size()));
    file.resize(size_t(f.gcount()));
    if (file.size() > 9 && !memcmp(file.data(), "*LZ4*", 5)) Lz4Block(file.data() + 9, file.size() - 9, d, At<uint32_t>(file, 5), kHead);
    else d = std::move(file);
    for (size_t i = 0; i + 12 <= d.size();)
    {
        const uint16_t tag = At<uint16_t>(d, i);
        if (tag == kModelBone) return 0;
        if (tag == kModelBoneCount)
        {
            total = At<uint16_t>(d, i + 2);
            return At<uint16_t>(d, i + 4) == kModelCosmetic ? At<uint32_t>(d, i + 8) : 0;
        }
        if (tag != kString) { i += 4; continue; }
        const void* z = memchr(d.data() + i + 4, 0, d.size() - i - 4);
        if (!z) return 0;
        i = (size_t(static_cast<const uint8_t*>(z) - d.data()) + 4) & ~size_t(3);
    }
    return 0;
}

bool LoadSkeleton(const std::string& path, std::vector<Bone>& out, std::string& err)
{
    const size_t kHead = 4u << 20;   // the bones come before the vertices
    out.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) { err = "cannot open " + path; return false; }
    std::vector<uint8_t> file(kHead), d;
    f.read(reinterpret_cast<char*>(file.data()), std::streamsize(file.size()));
    file.resize(size_t(f.gcount()));
    if (file.size() > 9 && !memcmp(file.data(), "*LZ4*", 5))
    {
        if (!Lz4Block(file.data() + 9, file.size() - 9, d, At<uint32_t>(file, 5), kHead) && d.empty()) { err = "bad LZ4 data in " + path; return false; }
    }
    else d = std::move(file);
    Bone* bone = nullptr;
    size_t posed = 0;
    for (size_t i = 0; i + 4 <= d.size();)
    {
        const uint16_t tag = At<uint16_t>(d, i);
        const size_t text = tag == kString ? i + 4 : tag == kModelBone ? i + 12 : 0;
        if (text)
        {
            const void* z = text < d.size() ? memchr(d.data() + text, 0, d.size() - text) : nullptr;
            if (!z) break;
            const size_t end = size_t(static_cast<const uint8_t*>(z) - d.data());
            if (tag == kModelBone)
            {
                Bone b;
                b.parent = At<int32_t>(d, i + 8);
                b.name.assign(reinterpret_cast<const char*>(d.data() + text), end - text);
                for (char& c : b.name) c = char(tolower(static_cast<unsigned char>(c)));
                if (b.parent >= int(out.size())) { err = "bad bone order in " + path; out.clear(); return false; }
                out.push_back(std::move(b));
            }
            i = (end + 4) & ~size_t(3);
            continue;
        }
        if (tag == kModelBoneIndex)
        {
            const uint16_t idx = At<uint16_t>(d, i + 2);
            bone = idx < out.size() ? &out[idx] : nullptr;
        }
        else if (tag == kOffset && i + 16 <= d.size())
        {
            if (bone) memcpy(bone->bind.o, d.data() + i + 4, 12);
            i += 16;
            continue;
        }
        else if (tag == kScale) { i += 16; continue; }
        else if ((tag == kAxisX || tag == kAxisY || tag == kAxisZ) && i + 8 <= d.size())
        {
            if (bone) AxisRow(d, i, tag, bone->bind);
            if (bone && tag == kAxisZ && !bone->bind.set) { bone->bind.set = true; if (++posed == out.size()) return true; }
            i += 8;
            continue;
        }
        i += 4;
    }
    err = "no complete skeleton in " + path;
    out.clear();
    return false;
}
}
