// Notetrack sounds in APE's preview, see notesounds.h.
// APE's preview holds the play position and every note of the anim (GDT notes and exported notetracks), the plugin only listens.
#include "modtools_plugin.hpp"
#include "notesounds.h"
#include "sndmix.h"
#include "notefx.h"
#include "fxplayer.h"
#include "previewfix.h"
#include "weaponpreview.h"
#include <windows.h>
#include <xaudio2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace ba::notesounds
{
namespace
{
    // ---- APE preview layout (IDA addresses, base 0x140000000) ----
    const uintptr_t kOpts = 0x14118D620;         // previewWindowOpts (pointer)
    const size_t kOptsHasAnim = 0xB41D;          // byte: the preview holds an animation
    const size_t kOptsTime = 0xB528;             // double: play position in seconds, wrapped at the anim length
    const size_t kOptsPaused = 0xB530;           // byte: 1 = paused
    const size_t kSlots = 0xCA0;                 // 32 slots of 1336 bytes, slot +0 = preview object
    const size_t kSlotStride = 1336;
    const int kSlotCount = 32;
    const size_t kObjAnim = 104;                 // object: the anim
    const size_t kObjT = 224;                    // object: float play position 0..1
    const size_t kAnimFrames = 76;               // anim: int frame count
    const size_t kAnimNotes[3] = {136, 160, 184};   // anim: std::vector of 112-byte notes (custom, startup, shutdown)
    const size_t kNoteSize = 112;                // note: +4 int frame, +8 action, +40 param1, +72 param2 (std::string)

    enum Kind { kCustom = 0, kStartup = 1, kShutdown = 2 };

    // ---- settings and state ----
    bool g_on = true;                // [notesounds] enabled
    bool g_exported = true;          // [notesounds] exported: sndnt#<alias> notetracks of the anim file
    bool g_gdt = true;               // [notesounds] gdt: the asset's SOUND / Notetracks actions
    float g_volume = 1.0f;           // [notesounds] volume
    uint8_t** g_opts = nullptr;
    std::string g_root;              // BO3 root, utf-8, no trailing slash

    struct Note { double frame = 0; int kind = kCustom; std::string action, alias, tag; bool exported = false, fx = false; };   // fx: alias is the fx path, tag its bone

    void* g_anim = nullptr;          // the anim the notes belong to
    std::vector<Note> g_notes;
    std::string g_asset;             // the asset selected when the anim loaded (status only)
    int g_frames = 0;
    double g_prev = 0;
    bool g_prevValid = false;
    bool g_wasPlaying = false;
    uint64_t g_fired = 0, g_played = 0, g_missing = 0;
    std::string g_lastMissing;

    std::string Lower(std::string s) { for (char& c : s) c = char(tolower(static_cast<unsigned char>(c))); return s; }
    std::string Trim(const std::string& s)
    {
        size_t a = 0, b = s.size();
        while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n' || s[a] == '"')) ++a;
        while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n' || s[b - 1] == '"')) --b;
        return s.substr(a, b - a);
    }
    std::wstring Widen(const std::string& s)
    {
        if (s.empty()) return {};
        int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
        std::wstring w(size_t(n), L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
        return w;
    }
    std::string Narrow(const std::wstring& w)
    {
        if (w.empty()) return {};
        int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
        std::string s(size_t(n), '\0'); WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), s.data(), n, nullptr, nullptr);
        return s;
    }
    bool ReadFile(const fs::path& p, std::vector<uint8_t>& out)
    {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{}; bool ok = GetFileSizeEx(h, &size) && size.QuadPart < (1ll << 31);
        if (ok) { out.resize(size_t(size.QuadPart)); DWORD got = 0; ok = out.empty() || (::ReadFile(h, out.data(), DWORD(out.size()), &got, nullptr) && got == out.size()); }
        CloseHandle(h);
        return ok;
    }

    // the alias a note names, empty when it is not a sound note
    std::string SoundAlias(const std::string& note)
    {
        std::string l = Lower(note);
        if (l.rfind("sndnt#", 0) != 0) return {};
        std::string a = note.substr(6);
        size_t cut = a.find_first_of("#, ");
        return Trim(cut == std::string::npos ? a : a.substr(0, cut));
    }

    // ---- alias index: share\raw\sound\aliases\**.csv with share\raw\sound\templates ----
    struct Alias { std::string fileSpec, sustain, release, secondary; float volMin = 92, volMax = 92, pitchMin = 0, pitchMax = 0; int startDelay = 0; bool looping = false; bool shipped = false;
                   std::vector<std::pair<std::string, std::string>> contexts; bool failsafe = false;   // ContextType -> ContextValue, lower case
                   std::string stopAlias;
                   float level = 1;                  // volume group and bus, 1 = a first person weapon's
                   bool threeD = false, keepVolume = false, keepPitch = false, keepRow = false;   // PanType, RandomizeType
                   int pan = -1, nearCurve = -1, farCurve = -1;   // in the Index, -1 = none
                   float centerSend = 0, distMin = 0, distMax = 0, probability = 1;
                   int fadeIn = 0, fadeOut = 0, limit = 0, entityLimit = 0;
                   char limitType = 0, entityLimitType = 0; };   // o(ldest) r(eject) p(riority), 0 = no limit

    // the stock sounds APE+ ships for its player anims: plugins\APEPlus\sounds\aliases, files under sounds\assets
    fs::path ShippedSounds() { return fs::path(rp::PluginDir()) / L"sounds"; }

    std::vector<std::string> CsvLine(const std::string& s)
    {
        std::vector<std::string> out; std::string cur; bool q = false;
        for (size_t i = 0; i < s.size(); ++i)
        {
            char c = s[i];
            if (q) { if (c == '"') { if (i + 1 < s.size() && s[i + 1] == '"') { cur += '"'; ++i; } else q = false; } else cur += c; }
            else if (c == '"') q = true;
            else if (c == ',') { out.push_back(cur); cur.clear(); }
            else if (c != '\r') cur += c;
        }
        out.push_back(cur);
        return out;
    }

    using Row = std::unordered_map<std::string, std::string>;   // lower-case column -> value

    template <class Fn> void EachCsvRow(const fs::path& p, Fn fn)
    {
        std::vector<uint8_t> raw; if (!ReadFile(p, raw)) return;
        std::string text(raw.begin(), raw.end());
        std::vector<std::string> header; size_t pos = 0;
        while (pos < text.size())
        {
            size_t end = text.find('\n', pos); if (end == std::string::npos) end = text.size();
            std::string line = text.substr(pos, end - pos); pos = end + 1;
            if (line.empty()) continue;
            std::vector<std::string> cells = CsvLine(line);
            if (header.empty()) { if (Lower(Trim(cells[0])) == "name") for (auto& c : cells) header.push_back(Lower(Trim(c))); continue; }
            std::string name = Trim(cells[0]);
            if (name.empty() || name[0] == '#') continue;
            fn(header, cells);
        }
    }

    float ToF(const std::string& s, float def) { std::string t = Trim(s); if (t.empty()) return def; char* e = nullptr; float v = strtof(t.c_str(), &e); return e == t.c_str() ? def : v; }

    struct Index
    {
        std::unordered_map<std::string, std::vector<Alias>> aliases;
        std::unordered_map<std::string, bool> contexts;   // the types of sound\contexts -> DefaultAlwaysPlay
        std::vector<ba::sndmix::Curve> curves;
        std::vector<ba::sndmix::Pan> pans;
        std::unordered_map<std::string, int> curve, pan;
        std::unordered_map<std::string, float> groups, buses;   // gains, a group's with its parents'
        float Level(const std::string& group, const std::string& bus) const
        {
            auto of = [](const std::unordered_map<std::string, float>& m, const std::string& k) { auto it = m.find(k); return it == m.end() ? 1.0f : it->second; };
            const float unit = of(groups, "grp_weapon") * of(buses, "bus_fx");
            return unit > 0 ? of(groups, group) * of(buses, bus.empty() ? "bus_fx" : bus) / unit : 1.0f;
        }
        size_t files = 0;
        uint64_t stamp = 0;
    };

    uint64_t TreeStamp(const fs::path& dir)
    {
        uint64_t h = 1469598103934665603ull; std::error_code ec;
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec))
        {
            if (ec) { ec.clear(); continue; }
            if (!it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".csv") continue;
            auto t = fs::last_write_time(it->path(), ec).time_since_epoch().count();
            h = (h ^ uint64_t(t) ^ it->file_size(ec)) * 1099511628211ull;
        }
        return h;
    }

    // the .ctx files are flat JSON with one CtxType and one DefaultAlwaysPlay each
    void ReadContexts(const fs::path& dir, std::unordered_map<std::string, bool>& out)
    {
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; it != end; it.increment(ec))
        {
            if (ec || !it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".ctx") continue;
            std::vector<uint8_t> raw;
            if (!ReadFile(it->path(), raw)) continue;
            const std::string text = Lower(std::string(raw.begin(), raw.end()));
            auto after = [&](const char* key) { size_t p = text.find(key); return p == std::string::npos ? p : text.find(':', p); };
            const size_t type = after("\"ctxtype\""), always = after("\"defaultalwaysplay\"");
            const size_t q0 = type == std::string::npos ? type : text.find('"', type), q1 = q0 == std::string::npos ? q0 : text.find('"', q0 + 1);
            if (q1 == std::string::npos) continue;
            out[Trim(text.substr(q0 + 1, q1 - q0 - 1))] = always != std::string::npos && Trim(text.substr(always + 1, 8)).rfind("true", 0) == 0;
        }
    }

    // sound\globals: the volume groups (zombies column), the bus gains, the pans and the distance curves
    void ReadGlobals(const fs::path& dir, Index& idx)
    {
        using Head = std::vector<std::string>;
        auto cell = [](const Head& h, const Head& c, const char* key) { for (size_t i = 0; i < h.size() && i < c.size(); ++i) if (h[i] == key) return Trim(c[i]); return std::string(); };
        std::unordered_map<std::string, std::pair<float, std::string>> groups;
        EachCsvRow(dir / L"volume_group.csv", [&](const Head& h, const Head& c) { groups[Lower(Trim(c[0]))] = {ba::sndmix::Gain(ToF(cell(h, c, "attenuationzm"), 100)), Lower(cell(h, c, "parent"))}; });
        for (const auto& [name, own] : groups)
        {
            float g = own.first; std::string up = own.second;
            for (int guard = 0; guard < 100 && !up.empty(); ++guard) { auto it = groups.find(up); if (it == groups.end()) break; g *= it->second.first; up = it->second.second; }
            idx.groups[name] = g;
        }
        EachCsvRow(dir / L"master.csv", [&](const Head& h, const Head& c)
        {
            if (Lower(Trim(c[0])) != "default") return;
            static const char* const kBus[][2] = {{"bus_fx", "busfx"}, {"bus_voice", "busvoice"}, {"bus_pfutz", "buspfutz"}, {"bus_hdrfx", "bushdrfx"}, {"bus_ui", "busui"}, {"bus_music", "busmusic"}, {"bus_movie", "busmovie"}, {"bus_license", "busmusic"}};
            for (const auto& b : kBus) idx.buses[b[0]] = ToF(cell(h, c, (std::string(b[1]) + "e").c_str()), 1) != 0 ? ToF(cell(h, c, (std::string(b[1]) + "g").c_str()), 1) : 0;
        });
        EachCsvRow(dir / L"pan.csv", [&](const Head& h, const Head& c)
        {
            auto g = [&](const char* key) { return ba::sndmix::Gain(ToF(cell(h, c, key), 0)); };
            if (idx.pan.emplace(Lower(Trim(c[0])), int(idx.pans.size())).second) idx.pans.push_back({g("front"), g("back"), g("surround"), g("center"), g("lfe"), g("left"), g("right")});
        });
        EachCsvRow(dir / L"curve.csv", [&](const Head&, const Head& c)
        {
            if (c.size() < 17 || !idx.curve.emplace(Lower(Trim(c[0])), int(idx.curves.size())).second) return;
            ba::sndmix::Curve v;
            for (int i = 0; i < 8; ++i) { v.x[i] = ToF(c[1 + i * 2], 0); v.y[i] = ba::sndmix::Gain(ToF(c[2 + i * 2], 0)); }
            idx.curves.push_back(v);
        });
    }

    uint64_t SoundStamp()
    {
        const fs::path sound = fs::path(Widen(g_root)) / L"share" / L"raw" / L"sound";
        return TreeStamp(sound / L"aliases") ^ (TreeStamp(sound / L"templates") * 31) ^ (TreeStamp(ShippedSounds() / L"aliases") * 131) ^ (TreeStamp(sound / L"globals") * 17);
    }

    std::shared_ptr<Index> BuildIndex()
    {
        auto idx = std::make_shared<Index>();
        const fs::path sound = fs::path(Widen(g_root)) / L"share" / L"raw" / L"sound";
        idx->stamp = SoundStamp();
        ReadGlobals(sound / L"globals", *idx);
        std::unordered_map<std::string, Row> templates;
        std::error_code ec;
        ReadContexts(sound / L"contexts", idx->contexts);
        for (fs::directory_iterator it(sound / L"templates", ec), end; it != end; it.increment(ec))
        {
            if (ec || !it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".csv") continue;
            EachCsvRow(it->path(), [&](const std::vector<std::string>& h, const std::vector<std::string>& c)
            {
                Row r; for (size_t i = 0; i < h.size() && i < c.size(); ++i) if (!Trim(c[i]).empty()) r[h[i]] = c[i];
                templates[Lower(Trim(c[0]))] = std::move(r);
            });
        }
        // the user's aliases first, the shipped ones only for names the user has none of
        std::unordered_set<std::string> own;
        auto load = [&](const fs::path& dir, bool shipped)
        {
        for (fs::recursive_directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec), end; it != end; it.increment(ec))
        {
            if (ec) { ec.clear(); continue; }
            if (!it->is_regular_file(ec) || Lower(it->path().extension().string()) != ".csv") continue;
            ++idx->files;
            std::unordered_map<std::string, size_t> column;
            EachCsvRow(it->path(), [&](const std::vector<std::string>& h, const std::vector<std::string>& c)
            {
                if (shipped && own.count(Lower(Trim(c[0])))) return;
                const Row* tpl = nullptr;
                if (column.empty()) for (size_t i = 0; i < h.size(); ++i) column.emplace(h[i], i);
                auto cell = [&](const char* key) -> std::string
                {
                    auto at = column.find(key);
                    if (at != column.end() && at->second < c.size() && !Trim(c[at->second]).empty()) return c[at->second];
                    if (tpl) { auto f = tpl->find(key); if (f != tpl->end()) return f->second; }
                    return {};
                };
                std::string t = Lower(Trim(cell("template")));
                if (!t.empty()) { auto f = templates.find(t); if (f != templates.end()) tpl = &f->second; }
                Alias a;
                a.fileSpec = Trim(cell("filespec")); a.sustain = Trim(cell("filespecsustain")); a.release = Trim(cell("filespecrelease"));
                if (a.fileSpec.empty()) a.fileSpec = a.sustain;
                a.secondary = Trim(cell("secondary"));
                a.volMin = ToF(cell("volmin"), 92); a.volMax = ToF(cell("volmax"), a.volMin);
                a.pitchMin = ToF(cell("pitchmin"), 0); a.pitchMax = ToF(cell("pitchmax"), a.pitchMin);
                a.startDelay = int(ToF(cell("startdelay"), 0));
                a.looping = Lower(Trim(cell("looping"))) == "looping";
                a.stopAlias = Trim(cell("stopalias"));
                a.level = idx->Level(Lower(Trim(cell("volumegroup"))), Lower(Trim(cell("bus"))));
                a.threeD = Lower(Trim(cell("pantype"))) == "3d";
                auto row = [&](const std::unordered_map<std::string, int>& m, const char* key, const char* def) { auto f = m.find(Lower(Trim(cell(key)))); if (f == m.end()) f = m.find(def); return f == m.end() ? -1 : f->second; };
                a.pan = row(idx->pan, "pan", "default"); a.nearCurve = row(idx->curve, "drymincurve", "allon"); a.farCurve = row(idx->curve, "drymaxcurve", "default");
                a.centerSend = ba::sndmix::Gain(ToF(cell("centersend"), 0));
                a.distMin = ToF(cell("distmin"), 0); a.distMax = ToF(cell("distmaxdry"), 0);
                a.probability = ToF(cell("probability"), 1);
                a.fadeIn = int(ToF(cell("fadein"), 0)); a.fadeOut = int(ToF(cell("fadeout"), 0));
                auto limit = [&](const char* count, const char* type, int& n, char& how) { const std::string t = Lower(Trim(cell(type))); n = int(ToF(cell(count), 0)); how = t == "oldest" || t == "reject" || t == "priority" ? t[0] : 0; };
                limit("limitcount", "limittype", a.limit, a.limitType); limit("entitylimitcount", "entitylimittype", a.entityLimit, a.entityLimitType);
                const std::string keyed = Lower(cell("randomizetype"));
                a.keepVolume = keyed.find("volume") != std::string::npos; a.keepPitch = keyed.find("pitch") != std::string::npos; a.keepRow = keyed.find("variant") != std::string::npos;
                a.shipped = shipped;
                static const char* const kContext[4][2] = {{"contexttype", "contextvalue"}, {"contexttype1", "contextvalue1"}, {"contexttype2", "contextvalue2"}, {"contexttype3", "contextvalue3"}};
                for (const auto& k : kContext)
                {
                    std::string type = Lower(Trim(cell(k[0])));
                    if (!type.empty()) a.contexts.emplace_back(std::move(type), Lower(Trim(cell(k[1]))));
                }
                const std::string failsafe = Lower(Trim(cell("contextfailsafe")));
                a.failsafe = failsafe == "yes" || failsafe == "true";
                idx->aliases[Lower(Trim(c[0]))].push_back(std::move(a));
            });
        }
        };
        load(sound / L"aliases", false);
        for (const auto& [name, list] : idx->aliases) own.insert(name);
        load(ShippedSounds() / L"aliases", true);
        return idx;
    }

    // ---- decoded audio ----
    struct Pcm { std::vector<uint8_t> fmt; std::vector<uint8_t> data; int64_t stamp = 0; const WAVEFORMATEX* Format() const { return reinterpret_cast<const WAVEFORMATEX*>(fmt.data()); } };

    bool LoadWav(const std::vector<uint8_t>& f, Pcm& out)
    {
        if (f.size() < 12 || memcmp(f.data(), "RIFF", 4) != 0 || memcmp(f.data() + 8, "WAVE", 4) != 0) return false;
        size_t p = 12; bool fmt = false, data = false;
        while (p + 8 <= f.size())
        {
            uint32_t cb; memcpy(&cb, f.data() + p + 4, 4);
            const uint8_t* body = f.data() + p + 8;
            size_t avail = std::min<size_t>(cb, f.size() - p - 8);
            if (memcmp(f.data() + p, "fmt ", 4) == 0 && avail >= 16) { out.fmt.assign(body, body + avail); if (out.fmt.size() < sizeof(WAVEFORMATEX)) out.fmt.resize(sizeof(WAVEFORMATEX), 0); fmt = true; }
            else if (memcmp(f.data() + p, "data", 4) == 0) { out.data.assign(body, body + avail); data = true; }
            p += 8 + size_t(cb) + (cb & 1);
        }
        if (!fmt || !data || out.data.empty()) return false;
        WAVEFORMATEX* w = reinterpret_cast<WAVEFORMATEX*>(out.fmt.data());
        if (w->wFormatTag == WAVE_FORMAT_PCM || w->wFormatTag == 3 /* IEEE float */) { w->cbSize = 0; return true; }
        return w->wFormatTag == WAVE_FORMAT_EXTENSIBLE && out.fmt.size() >= sizeof(WAVEFORMATEXTENSIBLE);
    }

    // Media Foundation, loaded on demand (absent on N editions): anything LoadWav does not take, to 16-bit PCM
    bool LoadMf(const fs::path& p, Pcm& out)
    {
        static HMODULE plat = LoadLibraryW(L"mfplat.dll"), rw = LoadLibraryW(L"mfreadwrite.dll");
        static bool started = false;
        if (!plat || !rw) return false;
        using StartupFn = HRESULT (WINAPI*)(ULONG, DWORD); using ReaderFn = HRESULT (WINAPI*)(LPCWSTR, IMFAttributes*, IMFSourceReader**);
        using TypeFn = HRESULT (WINAPI*)(IMFMediaType**);
        auto startup = reinterpret_cast<StartupFn>(GetProcAddress(plat, "MFStartup")); auto makeType = reinterpret_cast<TypeFn>(GetProcAddress(plat, "MFCreateMediaType"));
        auto reader = reinterpret_cast<ReaderFn>(GetProcAddress(rw, "MFCreateSourceReaderFromURL"));
        if (!startup || !makeType || !reader) return false;
        if (!started) { if (FAILED(startup(MF_VERSION, MFSTARTUP_LITE))) return false; started = true; }
        IMFSourceReader* r = nullptr; if (FAILED(reader(p.c_str(), nullptr, &r)) || !r) return false;
        bool ok = false;
        IMFMediaType* type = nullptr;
        if (SUCCEEDED(makeType(&type)))
        {
            type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio); type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM); type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            if (SUCCEEDED(r->SetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), nullptr, type)))
            {
                IMFMediaType* cur = nullptr;
                if (SUCCEEDED(r->GetCurrentMediaType(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), &cur)) && cur)
                {
                    UINT32 ch = 0, rate = 0; cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch); cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
                    cur->Release();
                    if (ch && rate)
                    {
                        out.fmt.assign(sizeof(WAVEFORMATEX), 0);
                        WAVEFORMATEX* w = reinterpret_cast<WAVEFORMATEX*>(out.fmt.data());
                        w->wFormatTag = WAVE_FORMAT_PCM; w->nChannels = WORD(ch); w->nSamplesPerSec = rate; w->wBitsPerSample = 16;
                        w->nBlockAlign = WORD(ch * 2); w->nAvgBytesPerSec = rate * ch * 2;
                        for (;;)
                        {
                            DWORD flags = 0; IMFSample* s = nullptr;
                            if (FAILED(r->ReadSample(DWORD(MF_SOURCE_READER_FIRST_AUDIO_STREAM), 0, nullptr, &flags, nullptr, &s))) break;
                            if (s)
                            {
                                IMFMediaBuffer* b = nullptr;
                                if (SUCCEEDED(s->ConvertToContiguousBuffer(&b)) && b)
                                {
                                    BYTE* d = nullptr; DWORD len = 0;
                                    if (SUCCEEDED(b->Lock(&d, nullptr, &len))) { out.data.insert(out.data.end(), d, d + len); b->Unlock(); }
                                    b->Release();
                                }
                                s->Release();
                            }
                            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) break;
                        }
                        ok = !out.data.empty();
                    }
                }
            }
            type->Release();
        }
        r->Release();
        return ok;
    }

    // ---- the loader thread: alias index and decoding ----
    struct Job { int what = 0; std::string text; };   // 0 alias index, 1 decode file `text`

    std::thread g_thread;
    // APE's exit skips OnUnload: a joinable thread here would std::terminate in the static destructors, so detach it (declared after g_thread).
    struct ExitThreadGuard { ~ExitThreadGuard() { if (g_thread.joinable()) g_thread.detach(); } } g_exitThreadGuard;
    std::mutex g_mutex;
    std::condition_variable g_cv;
    bool g_stop = false;
    std::deque<Job> g_jobs;
    std::shared_ptr<Index> g_index;                                          // under g_mutex
    bool g_indexing = false;
    std::unordered_map<std::string, std::shared_ptr<Pcm>> g_pcm;              // lower-case path -> decoded, no data = failed
    std::unordered_set<std::string> g_decoding;
    size_t g_pcmBytes = 0;
    std::string g_indexNote;
    bool g_rebuilt = false;              // under g_mutex: the index changed, the missing-alias notes start over
    ULONGLONG g_lastStampCheck = 0;

    const size_t kPcmCap = size_t(256) << 20;

    void RunJob(const Job& j)
    {
        if (j.what == 0)
        {
            std::shared_ptr<Index> cur;
            { std::lock_guard<std::mutex> l(g_mutex); cur = g_index; }
            if (cur)
            {
                if (SoundStamp() == cur->stamp)
                {
                    std::lock_guard<std::mutex> l(g_mutex); g_indexing = false; return;
                }
            }
            auto t0 = std::chrono::steady_clock::now();
            auto idx = BuildIndex();
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            char buf[160]; snprintf(buf, sizeof buf, "%zu aliases from %zu csv files in %.0f ms", idx->aliases.size(), idx->files, ms);
            rp::Log("notesounds: %s", buf);
            std::lock_guard<std::mutex> l(g_mutex);
            g_index = idx; g_indexing = false; g_indexNote = buf;
            g_rebuilt = true;
        }
        else if (j.what == 1)
        {
            auto pcm = std::make_shared<Pcm>();
            fs::path p(Widen(j.text));
            std::error_code ec;
            const int64_t stamp = int64_t(fs::last_write_time(p, ec).time_since_epoch().count());
            std::vector<uint8_t> raw;
            bool ok = ReadFile(p, raw) && LoadWav(raw, *pcm);
            if (!ok) { *pcm = Pcm(); ok = LoadMf(p, *pcm); }
            if (!ok) rp::Log("notesounds: cannot decode %s", j.text.c_str());
            pcm->stamp = stamp;
            std::lock_guard<std::mutex> l(g_mutex);
            g_decoding.erase(Lower(j.text));
            if (!ok) pcm->data.clear();
            g_pcm[Lower(j.text)] = pcm;
            if (ok) g_pcmBytes += pcm->data.size();
        }
    }

    void ThreadMain()
    {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        for (;;)
        {
            Job j;
            {
                std::unique_lock<std::mutex> l(g_mutex);
                g_cv.wait(l, [] { return g_stop || !g_jobs.empty(); });
                if (g_stop) break;
                j = std::move(g_jobs.front()); g_jobs.pop_front();
            }
            try { RunJob(j); }
            catch (...) { rp::Log("notesounds: loader job %d failed", j.what); std::lock_guard<std::mutex> l(g_mutex); if (j.what == 0) g_indexing = false; if (j.what == 1) g_decoding.erase(Lower(j.text)); }
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }

    void Post(Job j)
    {
        try { if (!g_thread.joinable()) g_thread = std::thread(ThreadMain); }
        catch (...) { return; }
        std::lock_guard<std::mutex> l(g_mutex);
        if (j.what == 0) { if (g_indexing) return; g_indexing = true; }
        if (j.what == 1) { std::string k = Lower(j.text); if (g_decoding.count(k) || g_pcm.count(k)) return; g_decoding.insert(k); }
        g_jobs.push_back(std::move(j));
        g_cv.notify_one();
    }

    // drops decoded files nothing plays once the cache is over its cap. Main thread.
    void TrimPcm()
    {
        std::lock_guard<std::mutex> l(g_mutex);
        if (g_pcmBytes <= kPcmCap) return;
        for (auto it = g_pcm.begin(); it != g_pcm.end() && g_pcmBytes > kPcmCap / 2;)
        {
            if (it->second.use_count() == 1) { g_pcmBytes -= it->second->data.size(); it = g_pcm.erase(it); }
            else ++it;
        }
    }

    // ---- playback (XAudio2 2.9, main thread) ----
    IXAudio2* g_xa = nullptr;
    IXAudio2MasteringVoice* g_master = nullptr;
    int g_outs = 2;
    ULONGLONG g_xaRetry = 0;             // a refused output device is asked for again after this
    struct Voice { IXAudio2SourceVoice* v = nullptr; std::string alias, root; bool loop = false, keep = false; std::shared_ptr<Pcm> pcm, sustain; std::string release; Alias def;   // keep: survives an anim change, root: the alias that started it
        // a fire loop's own voice: the silence before it, one shot and the end in its samples (0 = none), and the silence itself
        UINT64 lead = 0, shot = 0, cut = 0; float volume = 1, ratio = 1; std::shared_ptr<std::vector<uint8_t>> silence;
        float fade = 1, fadeRate = 0; };   // the fade squared is the gain, rate per second, below 0 = on its way out
    std::vector<Voice> g_voices;
    struct Pending { std::string alias, root; std::string path, sustain, release; Alias def; bool loop = false, keep = false; ULONGLONG due = 0, until = 0; int depth = 0; double every = 0;   // every: seconds from shot to shot of a fire loop
        float volume = 1, ratio = 1; ULONGLONG born = 0; };
    std::vector<Pending> g_pending;
    std::mt19937 g_rng{std::random_device{}()};

    bool StartAudio()
    {
        if (g_xa) return true;
        if (GetTickCount64() < g_xaRetry) return false;
        const bool again = g_xaRetry != 0;
        g_xaRetry = GetTickCount64() + 3000;
        HMODULE m = LoadLibraryW(L"xaudio2_9.dll");
        using CreateFn = HRESULT (WINAPI*)(IXAudio2**, UINT32, XAUDIO2_PROCESSOR);
        auto create = m ? reinterpret_cast<CreateFn>(GetProcAddress(m, "XAudio2Create")) : nullptr;
        HRESULT hr = create ? create(&g_xa, 0, XAUDIO2_DEFAULT_PROCESSOR) : E_NOINTERFACE;
        if (FAILED(hr) || !g_xa) { if (!again) rp::Log("notesounds: XAudio2 not available (0x%08lX)", hr); g_xa = nullptr; return false; }
        hr = g_xa->CreateMasteringVoice(&g_master);
        if (FAILED(hr) || !g_master) { if (!again) rp::Log("notesounds: no audio output device (0x%08lX)", hr); g_master = nullptr; g_xa->Release(); g_xa = nullptr; return false; }
        if (again) rp::Log("notesounds: audio output is back");
        XAUDIO2_VOICE_DETAILS d{}; g_master->GetVoiceDetails(&d);
        g_outs = int(d.InputChannels);
        return true;
    }

    // the fold to fewer than six speakers halves the power, this brings a front sound back to 1
    float FoldUnit() { return g_outs >= 6 ? 1.0f : 1.4142136f; }
    // the voice's volume with its fade
    void SetLevel(Voice& v) { v.v->SetVolume(v.volume * v.fade * v.fade * g_volume); }
    // level, pitch, pan and FadeIn of a new voice
    void Dress(Voice& v)
    {
        const int sources = v.pcm->Format()->nChannels;
        static const ba::sndmix::Pan front;
        std::shared_ptr<Index> idx; { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        const ba::sndmix::Pan& pan = idx && v.def.pan >= 0 && v.def.pan < int(idx->pans.size()) ? idx->pans[v.def.pan] : front;
        std::vector<float> m(size_t(sources) * g_outs);
        ba::sndmix::Matrix(pan, v.def.centerSend, v.def.threeD, ba::weaponpreview::ListenerDistance(), sources, g_outs, m.data());
        for (float& x : m) x *= FoldUnit();
        v.v->SetOutputMatrix(nullptr, sources, g_outs, m.data());
        v.v->SetFrequencyRatio(v.ratio);
        if (v.def.fadeIn > 0 && v.fadeRate == 0) { v.fade = 0; v.fadeRate = 1000.0f / v.def.fadeIn; }
        SetLevel(v);
    }

    void StopWhere(bool (*match)(const Voice&, const std::string&), const std::string& arg)
    {
        for (auto it = g_voices.begin(); it != g_voices.end();)
        {
            if (match(*it, arg)) { it->v->DestroyVoice(); it = g_voices.erase(it); }
            else ++it;
        }
    }
    void StopAll() { StopWhere([](const Voice&, const std::string&) { return true; }, {}); g_pending.clear(); }
    void StopAnimVoices()
    {
        StopWhere([](const Voice& v, const std::string&) { return !v.keep; }, {});
        g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(), [](const Pending& p) { return !p.keep; }), g_pending.end());
    }
    void StopLoops() { StopWhere([](const Voice& v, const std::string&) { return v.loop; }, {}); }
    // a stopped sound with FadeOut goes that way, true when it does
    bool FadeAway(Voice& v)
    {
        if (v.def.fadeOut <= 0 || !v.release.empty()) return false;
        if (v.fadeRate >= 0) v.fadeRate = -1000.0f / v.def.fadeOut;
        return true;
    }
    void StopAlias(const std::string& alias)
    {
        const std::string key = Lower(alias);
        std::vector<Pending> tails;   // a stopped loop ends with its release file
        for (const Voice& v : g_voices)
            if (v.loop && !v.release.empty() && (v.alias == key || v.root == key))
            {
                Pending p; p.alias = v.alias + " release"; p.path = v.release; p.def = v.def; p.def.fadeIn = 0; p.volume = v.volume; p.ratio = v.ratio; p.keep = v.keep; p.due = GetTickCount64(); p.until = p.due + 400;
                tails.push_back(std::move(p));
            }
        for (Voice& v : g_voices) if (v.alias == key || v.root == key) FadeAway(v);
        StopWhere([](const Voice& v, const std::string& a) { return (v.alias == a || v.root == a) && v.fadeRate >= 0; }, key);
        g_pending.erase(std::remove_if(g_pending.begin(), g_pending.end(), [&](const Pending& p) { return p.alias == key || p.root == key; }), g_pending.end());
        for (Pending& p : tails) { Post(Job{1, p.path}); g_pending.push_back(std::move(p)); }
    }

    float Unit() { return std::uniform_real_distribution<float>(0, 1)(g_rng); }

    // RandomizeType volume and pitch: an alias played again within 30 seconds keeps its number
    float KeptUnit(const std::string& key)
    {
        struct Kept { float unit; ULONGLONG at; };
        static std::unordered_map<std::string, Kept> kept;
        const ULONGLONG now = GetTickCount64();
        if (kept.size() > 192) kept.clear();
        Kept& k = kept.try_emplace(key, Kept{Unit(), now}).first->second;
        if (now - k.at > 30000) k.unit = Unit();
        k.at = now;
        return k.unit;
    }
    float LevelOf(const Index& idx, const Alias& a, float unit)
    {
        float v = ba::sndmix::Lerp(ba::sndmix::Gain(a.volMin), ba::sndmix::Gain(a.volMax), unit) * a.level;
        if (a.threeD && a.nearCurve >= 0 && a.farCurve >= 0)
            v *= ba::sndmix::Distance(idx.curves[a.nearCurve], idx.curves[a.farCurve], a.distMin, a.distMax, ba::weaponpreview::ListenerDistance());
        return std::min(v, 1.0f);   // where the game's limiter comes in
    }

    // <root>\sound_assets\<FileSpec> (shipped aliases: plugins\APEPlus\sounds\assets), a folder gives one of its files
    fs::path SpecPath(const Alias& a, const std::string& spec) { return (a.shipped ? ShippedSounds() / L"assets" : fs::path(Widen(g_root)) / L"sound_assets") / Widen(spec); }
    std::vector<std::string> FilesOf(const Alias& a, const std::string& spec)
    {
        std::vector<std::string> files;
        if (spec.empty()) return files;
        fs::path p = SpecPath(a, spec);
        std::error_code ec;
        if (fs::is_directory(p, ec))
        {
            for (fs::directory_iterator it(p, ec), end; it != end; it.increment(ec))
            {
                if (ec) break;
                std::string ext = Lower(it->path().extension().string());
                if (it->is_regular_file(ec) && (ext == ".wav" || ext == ".flac")) files.push_back(Narrow(it->path().wstring()));
            }
            std::sort(files.begin(), files.end());
            return files;
        }
        if (!fs::exists(p, ec) && p.extension().empty()) p += L".wav";
        if (fs::exists(p, ec)) files.push_back(Narrow(p.wstring()));
        return files;
    }
    std::string FileOf(const Alias& a, const std::string& spec)
    {
        const std::vector<std::string> files = FilesOf(a, spec);
        return files.empty() ? std::string() : files[std::uniform_int_distribution<size_t>(0, files.size() - 1)(g_rng)];
    }
    std::string FileOf(const Alias& a) { return FileOf(a, a.fileSpec); }

    bool Plain(const std::shared_ptr<Pcm>& p)
    {
        const WORD tag = p->Format()->wFormatTag;
        return p->Format()->nBlockAlign && (tag == WAVE_FORMAT_PCM || tag == WAVE_FORMAT_IEEE_FLOAT || tag == WAVE_FORMAT_EXTENSIBLE);
    }
    // a file on a voice of its own after some seconds of silence, so files started together stay in step
    bool StartAfter(Voice& voice, const std::shared_ptr<Pcm>& pcm, double seconds, UINT32 set)
    {
        const WAVEFORMATEX* f = pcm->Format();
        if (FAILED(g_xa->CreateSourceVoice(&voice.v, f, 0, XAUDIO2_DEFAULT_FREQ_RATIO)) || !voice.v) return false;
        voice.pcm = pcm;
        voice.lead = UINT64(std::max(0.0, seconds) * f->nSamplesPerSec * voice.ratio);
        bool ok = true;
        if (voice.lead)
        {
            voice.silence = std::make_shared<std::vector<uint8_t>>(size_t(voice.lead) * f->nBlockAlign, uint8_t(f->wBitsPerSample == 8 ? 0x80 : 0));
            XAUDIO2_BUFFER quiet{}; quiet.AudioBytes = UINT32(voice.silence->size()); quiet.pAudioData = voice.silence->data();
            ok = SUCCEEDED(voice.v->SubmitSourceBuffer(&quiet));
        }
        XAUDIO2_BUFFER b{};
        b.AudioBytes = UINT32(pcm->data.size()); b.pAudioData = pcm->data.data(); b.Flags = XAUDIO2_END_OF_STREAM;
        if (voice.loop) b.LoopCount = XAUDIO2_LOOP_INFINITE;
        if (!ok || FAILED(voice.v->SubmitSourceBuffer(&b))) { voice.v->DestroyVoice(); voice.v = nullptr; return false; }
        Dress(voice);
        voice.v->Start(0, set);
        return true;
    }
    // the start file with the loop file over its tail from the second shot on
    bool StartShots(const Pending& p, const std::shared_ptr<Pcm>& pcm, const std::shared_ptr<Pcm>& sustain)
    {
        const UINT32 set = 1;
        Voice first; first.alias = p.alias; first.root = p.root; first.keep = p.keep; first.def = p.def;
        first.volume = p.volume; first.ratio = p.ratio;
        Voice loop = first;
        loop.loop = true; loop.release = p.release;
        if (!StartAfter(first, pcm, 0, set)) return false;
        if (StartAfter(loop, sustain, p.every, set)) { loop.shot = std::max<UINT64>(1, loop.lead); g_voices.push_back(std::move(loop)); }
        g_xa->CommitChanges(set);
        g_voices.push_back(std::move(first));
        ++g_played;
        return true;
    }
    // ends the fire loops of an alias at their next shot, one whose loop file has not come in yet leaves only its start file
    void EndShots(const std::string& alias)
    {
        const std::string key = Lower(alias);
        std::vector<Voice> tails;
        for (auto it = g_voices.begin(); it != g_voices.end();)
        {
            if (!it->shot || it->cut || (it->alias != key && it->root != key)) { ++it; continue; }
            XAUDIO2_VOICE_STATE st{}; it->v->GetState(&st);
            if (st.SamplesPlayed < it->lead) { it->v->DestroyVoice(); it = g_voices.erase(it); continue; }
            const UINT64 length = std::max<UINT64>(1, it->pcm->data.size() / it->pcm->Format()->nBlockAlign);
            const UINT64 left = length < it->shot ? 0 : it->shot - (st.SamplesPlayed - it->lead) % length % it->shot;
            it->cut = st.SamplesPlayed + std::max<UINT64>(1, left);
            std::shared_ptr<Pcm> release;
            { std::lock_guard<std::mutex> l(g_mutex); auto f = g_pcm.find(Lower(it->release)); if (f != g_pcm.end()) release = f->second; }
            if (release && !release->data.empty() && Plain(release))
            {
                Voice tail; tail.alias = it->alias + " release"; tail.root = it->root; tail.keep = it->keep; tail.def = it->def; tail.def.fadeIn = 0; tail.volume = it->volume; tail.ratio = it->ratio;
                if (StartAfter(tail, release, double(left) / (it->pcm->Format()->nSamplesPerSec * double(it->ratio)), XAUDIO2_COMMIT_NOW)) tails.push_back(std::move(tail));
            }
            ++it;
        }
        for (Voice& t : tails) g_voices.push_back(std::move(t));
        for (Pending& p : g_pending) if (p.every > 0 && p.loop && (p.alias == key || p.root == key)) { p.loop = false; p.every = 0; p.sustain.clear(); }
    }

    void Start(const Pending& p, std::shared_ptr<Pcm> pcm, std::shared_ptr<Pcm> sustain)
    {
        if (!pcm || pcm->data.empty() || !StartAudio()) return;
        if (sustain && sustain->data.empty()) sustain = nullptr;
        if (p.every > 0 && p.loop && sustain && Plain(pcm) && Plain(sustain) && StartShots(p, pcm, sustain)) return;
        // one voice plays both files, so they need one format
        if (sustain && memcmp(sustain->Format(), pcm->Format(), sizeof(WAVEFORMATEX)) != 0) { pcm = sustain; sustain = nullptr; }
        IXAudio2SourceVoice* v = nullptr;
        if (FAILED(g_xa->CreateSourceVoice(&v, pcm->Format(), 0, XAUDIO2_DEFAULT_FREQ_RATIO)) || !v) { rp::Log("notesounds: voice for %s refused", p.path.c_str()); return; }
        XAUDIO2_BUFFER b{};
        b.AudioBytes = UINT32(pcm->data.size()); b.pAudioData = pcm->data.data(); b.Flags = XAUDIO2_END_OF_STREAM;
        XAUDIO2_BUFFER hold = b;
        if (sustain) { b.Flags = 0; hold.AudioBytes = UINT32(sustain->data.size()); hold.pAudioData = sustain->data.data(); hold.LoopCount = XAUDIO2_LOOP_INFINITE; }
        else if (p.loop) b.LoopCount = XAUDIO2_LOOP_INFINITE;
        if (FAILED(v->SubmitSourceBuffer(&b)) || (sustain && FAILED(v->SubmitSourceBuffer(&hold)))) { v->DestroyVoice(); return; }
        Voice voice; voice.v = v; voice.alias = p.alias; voice.root = p.root; voice.loop = p.loop; voice.keep = p.keep; voice.pcm = pcm; voice.sustain = sustain; voice.release = p.release; voice.def = p.def;
        voice.volume = p.volume; voice.ratio = p.ratio;
        Dress(voice);
        v->Start();
        g_voices.push_back(std::move(voice));
        ++g_played;
    }

    // once per alias and session in the log and APE's Output pane
    std::unordered_set<std::string> g_told;
    size_t g_entity = 0;                 // RandomizeType variant: one row per entity, here per picked asset
    void Missing(const std::string& alias, const std::string& why)
    {
        ++g_missing;
        g_lastMissing = alias + ": " + why;
        if (!g_told.insert(Lower(alias)).second) return;
        rp::Log("notesounds: %s", g_lastMissing.c_str());
        if (rp::Ape()) rp::Ape()->Print(rp::self, ("Preview sound " + g_lastMissing).c_str());
    }

    // ---- sound contexts: which rows of an alias play here. ----
    const char* const kEnvironments[] = {"outdoor", "indoor", "underwater"};
    int g_environment = 0;

    std::string ContextNow(const std::string& type, bool player)
    {
        if (type == "ringoff_plr") return kEnvironments[g_environment];
        if (type == "water") return g_environment == 2 ? "under" : "over";
        if (type == "perspective") return player ? "player" : "npc";
        static const std::unordered_map<std::string, std::string> fixed = {{"mature", "explicit"}, {"movement", "normal"}, {"foley", "normal"},
            {"plr_stance", "stand"}, {"plr_gender", "male"}, {"vehicle", "exterior"}, {"healthstate", "human"}};
        auto it = fixed.find(type);
        return it == fixed.end() ? std::string() : it->second;
    }

    // as SND_PickSoundAliasFromList: rows without a context win over matching ones, a row whose value is empty joins
    // either when its type has DefaultAlwaysPlay, ContextFailsafe rows only when nothing else is left
    std::vector<const Alias*> Candidates(const Index& idx, const std::vector<Alias>& rows, bool player)
    {
        std::vector<const Alias*> plain, matched, always;
        for (const Alias& a : rows)
        {
            bool all = true, value = false;
            for (const auto& [type, want] : a.contexts)
            {
                auto known = idx.contexts.find(type);
                if (known == idx.contexts.end() && !idx.contexts.empty()) { all = false; break; }
                if (want == ContextNow(type, player)) value = true;
                else if (!want.empty() || !(known == idx.contexts.end() || known->second)) { all = false; break; }
            }
            if (all) (a.contexts.empty() ? plain : value ? matched : always).push_back(&a);
        }
        std::vector<const Alias*>& out = plain.empty() ? matched : plain;
        out.insert(out.end(), always.begin(), always.end());
        if (out.empty()) for (const Alias& a : rows) if (a.failsafe) out.push_back(&a);
        return out;
    }

    // a weapon scene knows who is heard, a plain anim is taken for the player's when it is a viewmodel one, then for the other
    std::vector<const Alias*> CandidatesHere(const Index& idx, const std::vector<Alias>& rows)
    {
        const int scene = ba::weaponpreview::Perspective();
        const bool player = scene ? scene > 0 : Lower(ba::previewfix::NameOfAnim(g_anim)).rfind("vm_", 0) == 0;
        std::vector<const Alias*> out = Candidates(idx, rows, player);
        if (out.empty() && !scene) out = Candidates(idx, rows, !player);
        return out;
    }

    void NoRowHere(const std::string& alias, const std::vector<Alias>& rows)
    {
        const int scene = ba::weaponpreview::Perspective();
        const std::string here = std::string(kEnvironments[g_environment]) + (scene > 0 ? ", first person" : scene < 0 ? ", third person" : "");
        if (!g_told.insert(Lower(alias) + "|" + here).second) return;
        std::string has;
        for (const Alias& a : rows)
        {
            std::string one;
            for (const auto& [type, want] : a.contexts) one += (one.empty() ? "" : " + ") + type + " " + (want.empty() ? "(empty)" : want);
            if (has.find(one) == std::string::npos) has += (has.empty() ? "" : ", ") + one;
        }
        const std::string text = "Preview sound " + alias + ": silent here (" + here + "), its rows are for " + has;
        rp::Log("notesounds: %s", text.c_str());
        if (rp::Ape()) rp::Ape()->Print(rp::self, text.c_str());
    }

    // LimitCount and EntityLimitCount, the whole preview is one entity. Two starts at one moment are one sound.
    bool Admit(const std::string& key, const Alias& a, ULONGLONG now)
    {
        for (int pass = 0; pass < 2; ++pass)
        {
            const char how = pass ? a.entityLimitType : a.limitType;
            const int most = pass ? a.entityLimit : a.limit;
            if (!how) continue;
            for (;;)
            {
                int n = 0; Voice* oldest = nullptr;   // g_voices and g_pending are in the order they started
                for (Voice& v : g_voices) if (v.alias == key && v.fadeRate >= 0 && !v.cut) { ++n; if (!oldest) oldest = &v; }
                const Voice* const playing = oldest;
                auto waiting = g_pending.end();
                for (auto it = g_pending.begin(); it != g_pending.end(); ++it) if (it->alias == key && !it->path.empty()) { ++n; if (pass && it->born == now) return false; if (waiting == g_pending.end()) waiting = it; }
                if (n < most) break;
                if (how != 'o') return false;   // the same alias never outranks itself
                if (playing) { if (!FadeAway(*oldest)) { oldest->v->DestroyVoice(); g_voices.erase(g_voices.begin() + (oldest - g_voices.data())); } }
                else if (waiting != g_pending.end()) g_pending.erase(waiting);
                else break;
            }
        }
        return true;
    }

    // queues an alias: its Secondary first, then one of the rows for this place at random
    void Play(const std::string& alias, bool loop, int depth = 0, bool keep = false, const std::string& root = {}, double every = 0)
    {
        if (!g_on || alias.empty() || depth >= 10) return;
        std::string key = Lower(alias);
        if (loop) for (const Voice& v : g_voices) if (v.loop && !v.cut && v.fadeRate >= 0 && v.alias == key) return;
        if (loop) for (const Pending& p : g_pending) if (p.loop && p.alias == key) return;
        std::shared_ptr<Index> idx;
        { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        ULONGLONG now = GetTickCount64();
        if (!idx)
        {
            Post(Job{0});
            Pending p; p.alias = key; p.root = root; p.loop = loop; p.keep = keep; p.due = now; p.until = now + 3000; p.depth = depth; p.every = every;
            g_pending.push_back(std::move(p));
            return;
        }
        auto it = idx->aliases.find(key);
        if (it == idx->aliases.end() || it->second.empty()) { Missing(alias, "not in share\\raw\\sound\\aliases (a stock alias has no source files)"); return; }
        const std::vector<const Alias*> here = CandidatesHere(*idx, it->second);
        if (here.empty()) { NoRowHere(alias, it->second); return; }
        // every file of a FileSpec folder is a row of its own in the game
        std::vector<std::pair<const Alias*, std::string>> rows;
        for (const Alias* row : here) for (std::string& f : FilesOf(*row, row->fileSpec)) rows.emplace_back(row, std::move(f));
        if (rows.empty()) { Missing(alias, here[0]->fileSpec.empty() ? std::string("the alias has no FileSpec") : "sound_assets\\" + here[0]->fileSpec + " not found"); if (!here[0]->secondary.empty()) Play(here[0]->secondary, false, depth + 1, keep, root.empty() ? key : root, every); return; }
        static std::unordered_map<std::string, size_t> last;
        size_t pick = size_t(Unit() * rows.size()) % rows.size();
        if (rows[0].first->keepRow) pick = (std::hash<std::string>()(key) ^ g_entity) % rows.size();
        else if (auto was = last.find(key); was != last.end() && rows.size() > 2 && was->second == pick) pick = (pick + 1 + size_t(Unit() * (rows.size() - 1)) % (rows.size() - 1)) % rows.size();
        last[key] = pick;
        const Alias& a = *rows[pick].first;
        const std::string path = rows[pick].second;
        if (!a.secondary.empty()) Play(a.secondary, false, depth + 1, keep, root.empty() ? key : root, every);
        if (a.probability > 0 && Unit() > a.probability) return;
        if (!Admit(key, a, now)) return;
        std::error_code ec;
        const int64_t stamp = int64_t(fs::last_write_time(fs::path(Widen(path)), ec).time_since_epoch().count());
        {
            std::lock_guard<std::mutex> l(g_mutex);
            auto f = g_pcm.find(Lower(path));
            if (f != g_pcm.end() && f->second->stamp != stamp) { g_pcmBytes -= f->second->data.size(); g_pcm.erase(f); }
        }
        Pending p; p.alias = key; p.root = root; p.path = path; p.def = a; p.every = every; p.born = now;
        p.volume = LevelOf(*idx, a, a.keepVolume ? KeptUnit(key + "|v") : Unit());
        p.ratio = ba::sndmix::Pitch(a.pitchMin, a.pitchMax, a.keepPitch ? KeptUnit(key + "|p") : Unit());
        p.loop = loop || a.looping || (every > 0 && !a.sustain.empty());
        p.due = now + ULONGLONG(std::max(0, a.startDelay)); p.until = p.due + 400; p.depth = depth; p.keep = keep;
        if (p.loop && a.sustain != a.fileSpec) p.sustain = FileOf(a, a.sustain);
        if (p.loop) p.release = FileOf(a, a.release);
        for (const std::string* f : { &p.path, &p.sustain, &p.release }) if (!f->empty()) Post(Job{1, *f});
        const std::string stop = a.stopAlias;
        g_pending.push_back(std::move(p));
        if (!stop.empty() && Lower(stop) != key) StopAlias(stop);
    }

    std::vector<std::string> g_wanted;   // aliases to load once the index is built
    // decodes the files of an alias and its Secondary ahead of the first play
    void Load(const std::string& alias, int depth = 0)
    {
        std::shared_ptr<Index> idx; { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        if (!idx) { Post(Job{0}); g_wanted.push_back(alias); return; }
        const auto it = idx->aliases.find(Lower(alias));
        if (it == idx->aliases.end() || depth > 3) return;
        StartAudio();
        for (const Alias& a : it->second)
        {
            for (const std::string* spec : {&a.fileSpec, &a.sustain, &a.release})
            {
                std::error_code ec;
                if (spec->empty() || fs::is_directory(SpecPath(a, *spec), ec)) continue;
                if (const std::string f = FileOf(a, *spec); !f.empty()) Post(Job{1, f});
            }
            if (!a.secondary.empty() && (&a == &it->second.front() || a.secondary != it->second.front().secondary)) Load(a.secondary, depth + 1);
        }
    }

    // pending sounds whose file is decoded and whose start delay is over, finished voices freed
    void Pump()
    {
        if (!g_wanted.empty())
        {
            bool ready; { std::lock_guard<std::mutex> l(g_mutex); ready = g_index != nullptr; }
            if (ready) { std::vector<std::string> now; now.swap(g_wanted); for (const std::string& a : now) Load(a); }
        }
        ULONGLONG now = GetTickCount64();
        for (size_t i = 0; i < g_pending.size();)
        {
            Pending p = g_pending[i];
            if (p.path.empty())
            {
                bool ready; { std::lock_guard<std::mutex> l(g_mutex); ready = g_index != nullptr; }
                if (ready) { g_pending.erase(g_pending.begin() + i); Play(p.alias, p.loop, p.depth, p.keep, p.root, p.every); continue; }
                if (now > p.until) { g_pending.erase(g_pending.begin() + i); continue; }
                ++i; continue;
            }
            std::shared_ptr<Pcm> pcm, sustain; bool known = false;
            {
                std::lock_guard<std::mutex> l(g_mutex);
                auto f = g_pcm.find(Lower(p.path)), h = p.sustain.empty() ? g_pcm.end() : g_pcm.find(Lower(p.sustain));
                known = f != g_pcm.end() && (p.sustain.empty() || h != g_pcm.end());
                if (known) pcm = f->second;
                if (known && h != g_pcm.end()) sustain = h->second;
            }
            if (known && now >= p.due) { g_pending.erase(g_pending.begin() + i); if (now <= p.until + 600) Start(p, pcm, sustain); continue; }
            if (!known && now > p.until + 600) { g_pending.erase(g_pending.begin() + i); continue; }
            ++i;
        }
        static ULONGLONG lastFade = 0;
        const float dt = std::min<ULONGLONG>(now - lastFade, 100) / 1000.0f;
        lastFade = now;
        for (Voice& v : g_voices) if (v.fadeRate != 0 && (v.fadeRate < 0 || v.fade < 1)) { v.fade = std::clamp(v.fade + v.fadeRate * dt, 0.0f, 1.0f); SetLevel(v); }
        StopWhere([](const Voice& v, const std::string&) { return v.fadeRate < 0 && v.fade <= 0; }, {});
        for (auto it = g_voices.begin(); it != g_voices.end();)
        {
            XAUDIO2_VOICE_STATE st{}; it->v->GetState(&st, it->cut ? 0 : XAUDIO2_VOICE_NOSAMPLESPLAYED);
            if (it->cut ? st.SamplesPlayed >= it->cut : !it->loop && st.BuffersQueued == 0) { it->v->DestroyVoice(); it = g_voices.erase(it); }
            else ++it;
        }
    }

    // ---- reading the preview (SEH: APE's memory) ----
    struct Live { bool hasAnim = false, paused = true; void* anim = nullptr; float t = 0; int frames = 0; double time = 0; };

    bool ReadLive(Live& out)
    {
        __try
        {
            uint8_t* o = g_opts ? *g_opts : nullptr;
            if (!o) return false;
            out.hasAnim = o[kOptsHasAnim] != 0; out.paused = o[kOptsPaused] != 0;
            out.time = *reinterpret_cast<double*>(o + kOptsTime);
            out.anim = nullptr;
            for (int i = 0; i < kSlotCount; ++i)
            {
                uint8_t* obj = *reinterpret_cast<uint8_t**>(o + kSlots + size_t(i) * kSlotStride);
                if (!obj) continue;
                uint8_t* anim = *reinterpret_cast<uint8_t**>(obj + kObjAnim);
                if (!anim) continue;
                out.anim = anim; out.t = *reinterpret_cast<float*>(obj + kObjT); out.frames = *reinterpret_cast<int*>(anim + kAnimFrames);
                break;
            }
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    struct RawNote { int kind; int frame; char action[64]; char p1[192]; char p2[64]; };
    RawNote g_raw[256];

    void CopyStr(const uint8_t* s, char* out, size_t cap)
    {
        size_t size = *reinterpret_cast<const size_t*>(s + 16), capa = *reinterpret_cast<const size_t*>(s + 24);
        const char* p = capa >= 16 ? *reinterpret_cast<const char* const*>(s) : reinterpret_cast<const char*>(s);
        size_t n = std::min(size, cap - 1);
        memcpy(out, p, n); out[n] = 0;
    }

    int ReadNotes(void* anim)
    {
        int n = 0;
        __try
        {
            const uint8_t* a = static_cast<const uint8_t*>(anim);
            for (int k = 0; k < 3; ++k)
            {
                const uint8_t* b = *reinterpret_cast<const uint8_t* const*>(a + kAnimNotes[k]);
                const uint8_t* e = *reinterpret_cast<const uint8_t* const*>(a + kAnimNotes[k] + 8);
                if (!b || e < b || size_t(e - b) % kNoteSize || size_t(e - b) / kNoteSize > 128) continue;
                for (const uint8_t* r = b; r < e && n < 256; r += kNoteSize, ++n)
                {
                    g_raw[n].kind = k; g_raw[n].frame = *reinterpret_cast<const int*>(r + 4);
                    CopyStr(r + 8, g_raw[n].action, sizeof g_raw[n].action);
                    CopyStr(r + 40, g_raw[n].p1, sizeof g_raw[n].p1);
                    CopyStr(r + 72, g_raw[n].p2, sizeof g_raw[n].p2);
                }
            }
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { }
        return n;
    }

    // ---- notes of the current anim ----
    void Fire(const Note& n, bool keep = false)
    {
        ++g_fired;
        if (n.fx) { ba::notefx::Fire(n.action, n.alias, n.tag); return; }
        std::string a = Lower(n.action);
        if (n.exported || a == "sound" || a == "2d sound" || a == "vox") Play(n.alias, false, 0, keep);
        else if (a == "start looping sound") Play(n.alias, true);
        else if (a == "stop looping sound" || a == "stop sound") StopAlias(n.alias);
    }

    bool IsSoundAction(const std::string& action)
    {
        std::string a = Lower(action);
        return a == "sound" || a == "2d sound" || a == "vox" || a == "start looping sound" || a == "stop looping sound" || a == "stop sound";
    }

    void Preload(const std::vector<Note>& notes)
    {
        std::shared_ptr<Index> idx; { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        if (!idx) return;
        for (const Note& n : notes)
        {
            if (n.fx) continue;
            auto it = idx->aliases.find(Lower(n.alias));
            if (it == idx->aliases.end()) continue;
            for (const Alias& a : it->second)
            {
                if (a.fileSpec.empty()) continue;
                fs::path p = SpecPath(a, a.fileSpec);
                std::error_code ec;
                if (!fs::is_directory(p, ec)) { std::string f = FileOf(a); if (!f.empty()) Post(Job{1, f}); }
            }
        }
    }

    std::string AssetName()
    {
        if (!rp::Ape()) return {};
        ModToolsApeAsset sel[4] = {};
        if (rp::Ape()->SelectedAssets(rp::self, sel, 4)) return sel[0].name;
        ModToolsApeAsset cur = {};
        return rp::Ape()->CurrentAsset(rp::self, &cur) ? cur.name : std::string();
    }

    // exported notetracks sit in the custom list with their name as the action and the frame relative to 0
    int ParseNotes(void* anim, std::vector<Note>& out)
    {
        out.clear();
        const int n = ReadNotes(anim);
        for (int i = 0; i < n; ++i)
        {
            Note note; note.kind = g_raw[i].kind; note.frame = g_raw[i].frame; note.action = g_raw[i].action;
            note.alias = SoundAlias(note.action);
            if (!note.alias.empty()) { if (!g_exported) continue; note.exported = true; }
            else if (g_gdt && IsSoundAction(note.action)) note.alias = Trim(g_raw[i].p1);
            else if (ba::notefx::IsFxAction(note.action)) { note.alias = Trim(g_raw[i].p1); note.tag = Trim(g_raw[i].p2); note.fx = true; }
            if (!note.alias.empty()) out.push_back(std::move(note));
        }
        return n;
    }

    void LoadNotes(void* anim)
    {
        g_notes.clear();
        if (!anim) return;
        const std::string was = std::exchange(g_asset, AssetName());
        if (g_asset != was) g_entity = g_rng();
        const int n = ParseNotes(anim, g_notes);
        rp::Log("notesounds: %s: %d notes, %zu with sound or fx", g_asset.c_str(), n, g_notes.size());
        if (g_on) { Post(Job{0}); Preload(g_notes); }
    }

    void FireRange(double from, double to, bool inclusiveFrom)
    {
        for (const Note& n : g_notes)
            if (n.kind == kCustom && (inclusiveFrom ? n.frame >= from : n.frame > from) && n.frame <= to) Fire(n);
    }
    void FireKind(int kind) { for (const Note& n : g_notes) if (n.kind == kind) Fire(n); }

    // the other hand of a dual wield pair plays its own anim on its own clock, its voices outlive the scene's anim changes
    void* g_sideAnim = nullptr;
    std::vector<Note> g_sideNotes;
    double g_sidePrev = -1;
    void FollowSide(bool playing)
    {
        float t = 0; int frames = 0;
        void* anim = ba::previewfix::SideAnim(t, frames);
        if (anim != g_sideAnim)
        {
            g_sideAnim = anim; g_sidePrev = -1;
            g_sideNotes.clear();
            if (anim) ParseNotes(anim, g_sideNotes);
            if (anim && g_on) Preload(g_sideNotes);
        }
        if (!anim || frames <= 0 || !playing) return;
        const double pos = double(t) * frames;
        auto range = [&](double from, double to) { for (const Note& n : g_sideNotes) if (n.kind == kCustom && n.frame > from && n.frame <= to) Fire(n, true); };
        if (g_sidePrev < 0) { if (pos < frames * 0.5) range(-1, pos); }
        else if (pos >= g_sidePrev) range(g_sidePrev, pos);
        else { if (g_sidePrev > frames * 0.5) range(g_sidePrev, frames); range(-1, pos); }
        g_sidePrev = pos;
    }
}

const char* Environment() { return kEnvironments[g_environment]; }
bool SetEnvironment(const std::string& name)
{
    for (int i = 0; i < 3; ++i) if (Lower(Trim(name)) == kEnvironments[i]) { g_environment = i; return true; }
    return false;
}

void Install()
{
    g_on = rp::ConfigGetBool("notesounds", "enabled", true);
    g_exported = rp::ConfigGetBool("notesounds", "exported", true);
    g_gdt = rp::ConfigGetBool("notesounds", "gdt", true);
    g_volume = std::clamp(float(atof(rp::ConfigGet("notesounds", "volume", "1").c_str())), 0.0f, 4.0f);
    SetEnvironment(rp::ConfigGet("notesounds", "environment", "outdoor"));
    if (rp::Ape()) g_opts = static_cast<uint8_t**>(rp::Ape()->ApeAddress(rp::self, kOpts));
    wchar_t exe[MAX_PATH] = {}; GetModuleFileNameW(nullptr, exe, MAX_PATH);
    g_root = Narrow(fs::path(exe).parent_path().parent_path().wstring());
    rp::Log("notesounds: %s, root %s%s", g_on ? "on" : "off", g_root.c_str(), g_opts ? "" : ", preview globals NOT found");
}

void Tick()
{
    if (!g_opts) return;
    // an edited alias csv is picked up within a second: the worker compares the csv stamps and rebuilds only on a change
    const ULONGLONG now = GetTickCount64();
    if (now - g_lastStampCheck >= 1000)
    {
        g_lastStampCheck = now;
        bool have, rebuilt;
        { std::lock_guard<std::mutex> l(g_mutex); have = g_index != nullptr; rebuilt = g_rebuilt; g_rebuilt = false; }
        if (have) Post(Job{0});
        if (rebuilt) g_told.clear();
    }
    Pump();
    Live live;
    if (!ReadLive(live)) return;
    void* anim = live.hasAnim ? live.anim : nullptr;
    FollowSide(anim && !live.paused);
    if (anim != g_anim)
    {
        StopAnimVoices();
        ba::notefx::StopAll();
        g_anim = anim; g_prevValid = false; g_wasPlaying = false;
        LoadNotes(anim);
        TrimPcm();
    }
    if (!anim || live.frames <= 0) return;
    g_frames = live.frames;
    const double pos = double(std::clamp(live.t, 0.0f, 1.0f)) * live.frames;
    const bool playing = !live.paused;
    ba::notefx::Pause(!playing);
    if (!playing)
    {
        if (g_wasPlaying) StopAll();
        if (g_prevValid && pos > g_prev && pos - g_prev <= 1.5) FireRange(g_prev, pos, false);   // the one-frame step button
        g_prev = pos; g_prevValid = true; g_wasPlaying = false;
        return;
    }
    if (!g_wasPlaying || !g_prevValid)
    {
        if (pos < 1.0) { FireKind(kStartup); FireRange(0, pos, true); }
        g_prev = pos; g_prevValid = true; g_wasPlaying = true;
        return;
    }
    if (pos >= g_prev) { if (pos - g_prev < live.frames * 0.5) FireRange(g_prev, pos, false); }
    else if (g_prev - pos > live.frames * 0.5)
    {
        FireRange(g_prev, double(live.frames), false);
        FireKind(kShutdown);
        FireKind(kStartup);
        FireRange(0, pos, true);
    }
    g_prev = pos;
}

bool On() { return g_on; }

// the notes are followed while muted too: the fx notes run on them
void SetOn(bool on)
{
    if (on == g_on) return;
    g_on = on;
    rp::ConfigSet("notesounds", "enabled", on ? "1" : "0");
    if (!on) { StopAll(); return; }
    if (g_anim) { Post(Job{0}); Preload(g_notes); }
    ba::fxplayer::RestartSounds();
}

void PlayAlias(const std::string& alias, bool keep) { if (g_opts) Play(alias, false, 0, keep); }
void PlayAliasLoop(const std::string& alias, bool keep) { if (g_opts) Play(alias, true, 0, keep); }
void StopAliasVoices(const std::string& alias) { StopAlias(alias); }
void LoadAlias(const std::string& alias) { if (g_opts && g_on && !alias.empty()) Load(alias); }
void PlayAliasShots(const std::string& alias, double seconds) { if (g_opts) Play(alias, true, 0, true, {}, seconds); }
void EndAliasShots(const std::string& alias, bool last)
{
    EndShots(alias);
    const std::string key = Lower(alias);
    if (last && std::any_of(g_voices.begin(), g_voices.end(), [&](const Voice& v) { return v.loop && !v.shot && (v.alias == key || v.root == key); })) StopAlias(alias);
}

int SoundNoteCount()
{
    if (!g_anim) return -1;
    int n = 0;
    for (const Note& note : g_notes) if (!note.fx) ++n;
    return n;
}

void Shutdown()
{
    StopAll();
    {
        std::lock_guard<std::mutex> l(g_mutex);
        g_stop = true; g_jobs.clear();
    }
    g_cv.notify_all();
    if (g_thread.joinable()) g_thread.join();
    if (g_master) { g_master->DestroyVoice(); g_master = nullptr; }
    if (g_xa) { g_xa->Release(); g_xa = nullptr; }
    std::lock_guard<std::mutex> l(g_mutex);
    g_pcm.clear(); g_pcmBytes = 0; g_index.reset();
}

bool Command(const std::string& c, std::string& reply)
{
    if (c.rfind("notesounds", 0) != 0) return false;
    std::string arg = Trim(c.substr(10));
    char buf[512];
    if (arg == "on" || arg == "off")
    {
        SetOn(arg == "on");
        reply = std::string("notesounds ") + (g_on ? "on" : "off");
        return true;
    }
    if (arg == "env" || arg.rfind("env ", 0) == 0)
    {
        const std::string name = Trim(arg.substr(3));
        if (!name.empty() && !SetEnvironment(name)) { reply = "env outdoor|indoor|underwater"; return true; }
        if (!name.empty()) rp::ConfigSet("notesounds", "environment", Environment());
        reply = std::string("sound environment ") + Environment();
        return true;
    }
    if (arg.rfind("rows ", 0) == 0)   // test harness: an alias's rows, * = can play here
    {
        std::shared_ptr<Index> idx;
        { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        if (!idx) { Post(Job{0}); reply = "building the alias index"; return true; }
        auto it = idx->aliases.find(Lower(Trim(arg.substr(5))));
        if (it == idx->aliases.end()) { reply = "no such alias"; return true; }
        const std::vector<const Alias*> here = CandidatesHere(*idx, it->second);
        for (const Alias& a : it->second)
        {
            reply += std::find(here.begin(), here.end(), &a) != here.end() ? "* " : "  ";
            for (const auto& [type, want] : a.contexts) reply += type + "=" + want + " ";
            reply += (a.failsafe ? "failsafe " : "") + a.fileSpec + "\n";
        }
        return true;
    }
    if (arg.rfind("mix ", 0) == 0)   // test harness: each row's level at both ends of its volume, its speakers and its limits
    {
        std::shared_ptr<Index> idx; { std::lock_guard<std::mutex> l(g_mutex); idx = g_index; }
        if (!idx) { Post(Job{0}); reply = "building the alias index"; return true; }
        auto it = idx->aliases.find(Lower(Trim(arg.substr(4))));
        if (it == idx->aliases.end()) { reply = "no such alias"; return true; }
        snprintf(buf, sizeof buf, "distance %.1f, %d outputs\n", ba::weaponpreview::ListenerDistance(), g_outs); reply = buf;
        for (const Alias& a : it->second)
        {
            float m[2] = {};
            ba::sndmix::Matrix(a.pan >= 0 ? idx->pans[a.pan] : ba::sndmix::Pan(), a.centerSend, a.threeD, ba::weaponpreview::ListenerDistance(), 1, 2, m);
            snprintf(buf, sizeof buf, "level %.5f %.5f pan %.4f %.4f pitch %.5f %.5f limit %d%c %d%c fade %d %d chance %.2f%s%s\n", LevelOf(*idx, a, 0), LevelOf(*idx, a, 1), m[0] * FoldUnit(), m[1] * FoldUnit(),
                     ba::sndmix::Pitch(a.pitchMin, a.pitchMax, 0), ba::sndmix::Pitch(a.pitchMin, a.pitchMax, 1), a.limit, a.limitType ? a.limitType : '-', a.entityLimit, a.entityLimitType ? a.entityLimitType : '-',
                     a.fadeIn, a.fadeOut, a.probability, a.stopAlias.empty() ? "" : " stops ", a.stopAlias.c_str());
            reply += buf;
        }
        return true;
    }
    if (arg == "stop") { StopAll(); reply = "stopped"; return true; }
    if (arg == "reindex") { { std::lock_guard<std::mutex> l(g_mutex); g_index.reset(); } Post(Job{0}); reply = "rebuilding the alias index"; return true; }
    if (arg.rfind("play ", 0) == 0 && !g_on) { reply = "sounds are off"; return true; }
    if (arg.rfind("play ", 0) == 0) { Play(Trim(arg.substr(5)), false); reply = "queued " + Trim(arg.substr(5)); return true; }
    if (arg == "dump")
    {
        Live live; bool ok = ReadLive(live);
        snprintf(buf, sizeof buf, "read %d hasAnim %d paused %d time %.4f anim %p t %.5f frames %d pos %.2f\n", ok, live.hasAnim, live.paused, live.time, live.anim,
                 live.t, live.frames, double(live.t) * live.frames);
        reply = buf;
        if (live.anim)
        {
            int n = ReadNotes(live.anim);
            for (int i = 0; i < n; ++i)
            {
                snprintf(buf, sizeof buf, "  raw %d frame %d action '%s' p1 '%s'\n", g_raw[i].kind, g_raw[i].frame, g_raw[i].action, g_raw[i].p1);
                reply += buf;
            }
        }
        for (const Note& n : g_notes)
        {
            snprintf(buf, sizeof buf, "  note %s kind %d frame %.0f %s -> %s%s%s\n", n.exported ? "file" : "gdt", n.kind, n.frame, n.action.c_str(), n.alias.c_str(),
                     n.fx ? " on " : "", n.fx ? (n.tag.empty() ? "origin" : n.tag.c_str()) : "");
            reply += buf;
        }
        return true;
    }
    if (arg == "voices")   // test harness: what plays, a fire loop's times in ms
    {
        reply = std::to_string(g_voices.size()) + " voices";
        for (const Voice& v : g_voices)
        {
            XAUDIO2_VOICE_STATE st{}; v.v->GetState(&st);
            const double ms = 1000.0 / (v.pcm->Format()->nSamplesPerSec * double(v.ratio));
            snprintf(buf, sizeof buf, "\n%s%s at %.0f, lead %.0f, shot %.0f, cut %.0f, level %.4f, pitch %.4f, fade %.2f", v.alias.c_str(), v.loop ? " (loop)" : "", st.SamplesPlayed * ms, v.lead * ms, v.shot * ms, v.cut * ms, v.volume, v.ratio, v.fade);
            reply += buf;
        }
        return true;
    }
    std::lock_guard<std::mutex> l(g_mutex);
    snprintf(buf, sizeof buf, "notesounds %s (gdt %d, exported %d, volume %.2f); asset '%s' %zu sound notes, %d frames\n"
             "index: %s; decoded %zu files (%zu KB); voices %zu, pending %zu; fired %llu, played %llu, missing %llu%s%s",
             g_on ? "on" : "off", g_gdt, g_exported, g_volume, g_asset.c_str(), g_notes.size(), g_frames, g_index ? g_indexNote.c_str() : (g_indexing ? "building" : "not built"),
             g_pcm.size(), g_pcmBytes >> 10, g_voices.size(), g_pending.size(), (unsigned long long)g_fired, (unsigned long long)g_played,
             (unsigned long long)g_missing, g_lastMissing.empty() ? "" : ", last: ", g_lastMissing.c_str());
    reply = buf;
    return true;
}
}
