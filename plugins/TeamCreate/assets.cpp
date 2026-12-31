// MAP: wire validation/serialization, worker (host arbitration, pull transfers, by-hash downloads: fetching/startFetch/install, save promotion), public lifecycle.
#include "compat.h"
#include "assets.h"
#include "assetfiles.h"
#include "assetresolver.h"
#include "assetshaders.h"
#include "assetconverted.h"
#include "mapsync.h"
#include "presence.h"
#include "net.h"
#include "blobs.h"
#include "xpress.h"
#include "../common/diskcap.h"
#include <algorithm>
#include <atomic>
#include <functional>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>
#include <commctrl.h>
#include <shellapi.h>
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")

namespace
{
    using namespace assetfiles;
    constexpr uint32_t Chunk = 256 * 1024;
    constexpr uintptr_t kAddr_g_signatureDb = 0x145418E58;   // sqlite3*: Radiant's handle of ToolsGfx\filesignature.db (same value as src/radiant_addrs.h)
    constexpr size_t Window = 6;           // chunk requests in flight per file (1.5 MB)
    constexpr uint64_t LargeAsset = 100ull * 1024 * 1024;   // warn once about a source set this big
    constexpr uint64_t CacheMax = 8ull * 1024 * 1024 * 1024; // received-file cache, oldest trimmed at load and session start
    constexpr unsigned CacheDays = 14;                       // and files unused this long
    constexpr size_t MaxBundle = 512ull * 1024 * 1024;
    constexpr size_t GraphMax = 65536;     // assets one scan follows (map references, then their materials and images, stock ones included)
    constexpr size_t QueueMax = 65536;     // manifests waiting for a transfer
    constexpr size_t InboxMessages = 131072, InboxBytes = 256ull * 1024 * 1024;   // undelivered messages (a host announces 2 per asset in one burst)
    std::mutex g_mutex;
    std::condition_variable g_wake;
    std::deque<net::Message> g_messages;
    struct Saved { std::wstring path; std::string text; };
    std::deque<Saved> g_saves;
    uint64_t g_statusTick = 0;   // when g_status last changed
    std::string g_map, g_text, g_status = "asset streaming off", g_progress;
    std::atomic<uint64_t> g_stalled{0};   // ms the main thread took no ticks, summed up
    std::atomic<uint64_t> g_opened{0};    // the same while the host's map opened, for its size
    bool g_hold = false;   // under g_mutex: g_map is the host's map, not open here yet
    // g_progress: live transfer line, shown instead of g_status while set
    size_t g_queueBytes = 0;
    std::atomic<bool> g_fileReady{false};        // a by-hash fetch ended: the worker looks at its downloads
    bool g_host = false;
    std::atomic<bool> g_sendConverted{true};   // [assets] send_converted
    std::atomic<unsigned> g_backupDays{30}, g_backupKeep{10};   // [backup] asset_days / asset_keep
    std::atomic<bool> g_stop{false}, g_running{false};   // both set: the worker finishes the session that ended, on its own
    std::atomic<bool> g_settled{false};                  // the ended session's files are all back, only its memory is left to free
    void (*g_waitNotice)(bool) = nullptr;
    void (*g_editNotice)(const std::string&, bool) = nullptr;
    std::atomic<bool> g_closing{false};                  // Radiant is closing, an ended worker keeps its memory
    std::atomic<uint64_t> g_arriving{0};                 // when the host's assets were last on their way or not shown yet
    std::atomic<bool> g_leaving{false};                  // the worker is being joined: gdtdb is started but not waited for
    std::atomic<bool> g_dropped{false};   // a frame was dropped (queue full): ask senders to resend manifests
    struct WorkerThread
    {
        std::thread thread;
        ~WorkerThread() { g_stop = true; g_wake.notify_all(); if (thread.joinable()) thread.join(); }
    } g_worker;
    uint64_t g_lastSnapshot = 0;
    // Session end (EndSession): the worker reports which streamed assets the saved maps use, g_keep is saved when it stops
    struct EndSummary { std::vector<std::string> ids, replaces, missing; std::string backup; };
    EndSummary g_summary;                         // under g_mutex
    uint64_t g_summaryWanted = 0, g_summaryDone = 0;
    std::set<std::string> g_keep;
    std::atomic<int> g_startNext{-1};             // a session that began while the last one was finishing: 0 client, 1 host
    std::deque<net::Message> g_early; size_t g_earlyBytes = 0;   // its messages until then, under g_mutex
    uint64_t g_endAsked = 0, g_endSince = 0;      // Tick waits for this summary before EndSession asks the user
    bool g_ending = false;                        // EndSession's box is up (its modal loop runs the tick)
    int g_endAnswer = -1;                         // SetEndAnswer: -1 ask, 0 discard, 1 keep
    std::atomic<size_t> g_streamed{0};            // temporary assets the worker holds (HasStreamed)

    void Event(const std::string& status)
    {
        { std::lock_guard<std::mutex> lock(g_mutex); g_status = status; g_statusTick = GetTickCount64(); }
        LOG("assets: %s", status.c_str());
    }
    // Log only: sender-side housekeeping (stock models naming fastfile-only materials, placeholder files)
    void Note(const std::string& text) { LOG("assets: %s", text.c_str()); }
    void Check(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
    std::string Size(uint64_t bytes)
    {
        char buf[32];
        if (bytes >= 1024ull * 1024 * 1024) snprintf(buf, sizeof buf, "%.1f GB", bytes / (1024.0 * 1024 * 1024));
        else if (bytes >= 1024 * 1024) snprintf(buf, sizeof buf, "%.1f MB", bytes / (1024.0 * 1024));
        else if (bytes >= 1024) snprintf(buf, sizeof buf, "%llu KB", (unsigned long long)(bytes / 1024));
        else snprintf(buf, sizeof buf, "%llu B", (unsigned long long)bytes);
        return buf;
    }
    uint64_t TotalBytes(const Asset& a) { uint64_t n = 0; for (const auto& f : a.files) n += f.size; return n; }
    using xpress::Codec;
    // Received-file cache: <hash>-<size> under %LOCALAPPDATA%\RadiantPlugins\TeamCreate\asset_cache (RTC_ASSET_CACHE
    // overrides the folder, empty disables)
    std::string CacheName(const File& f) { return f.hash + "-" + std::to_string(f.size); }
    bool FromCache(const fs::path& cache, const File& f, std::string& bytes)
    {
        if (cache.empty()) return false;
        std::error_code ec; fs::path p = cache / CacheName(f);
        if (!fs::is_regular_file(p, ec) || fs::file_size(p, ec) != f.size) return false;
        try { bytes = Read(p); } catch (...) { return false; }
        if (Hash(bytes) != f.hash) { fs::remove(p, ec); bytes.clear(); return false; }
        fs::last_write_time(p, fs::file_time_type::clock::now(), ec);   // recently used, trimmed last
        return true;
    }
    void ToCache(const fs::path& cache, const File& f, const std::string& bytes)
    {
        if (cache.empty() || bytes.size() != f.size) return;
        std::error_code ec; fs::path p = cache / CacheName(f); if (fs::exists(p, ec)) return;
        try { fs::create_directories(cache); Write(p, bytes, false); } catch (...) {}
    }
    void TrimCache(const fs::path& cache, uint64_t maxBytes)
    {
        if (cache.empty()) return; std::error_code ec; if (!fs::is_directory(cache, ec)) return;
        struct Entry { fs::path path; fs::file_time_type time; uint64_t size; }; std::vector<Entry> entries; uint64_t total = 0;
        for (const auto& e : fs::directory_iterator(cache, ec)) { if (!e.is_regular_file(ec)) continue; uint64_t s = e.file_size(ec); entries.push_back({e.path(), e.last_write_time(ec), s}); total += s; }
        std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) { return a.time < b.time; });
        maxBytes = diskcap::CacheCap(cache.wstring(), maxBytes, total);
        const auto expired = fs::file_time_type::clock::now() - std::chrono::hours(24 * CacheDays);
        for (const auto& e : entries) { if (total <= maxBytes && e.time >= expired) break; if (fs::remove(e.path, ec)) total -= e.size; }
    }
    bool DataPath(const std::string& p, bool gdt = false)
    {
        if (!SafeRelative(p) || p != Lower(p)) return false;
        auto slash = p.find('/'); if (slash == std::string::npos) return false;
        // any top-level source folder (mappers add their own to converter_gdt_dirs), never the engine's or ours
        static const std::set<std::string> engine = {"bin", "share", "zone", "zone_source", "raw", "video", "players", "radiant", "sound", "lpc", "gdtdb", "deffiles", "win64", "pc", "docs_modtools", "crash_reports", "__streamed_assets"};
        if (engine.count(p.substr(0, slash))) return false;
        auto ext = fs::u8path(p).extension().u8string();
        if (gdt) return ext == ".gdt";
        static const std::set<std::string> exts = {".xmodel_bin", ".xmodel_export", ".xanim_bin", ".xanim_export", ".tga", ".tif", ".tiff", ".dds", ".png", ".jpg", ".jpeg", ".exr", ".hdr", ".wav", ".flac", ".fbx", ".obj", ".smd", ".xmodel_json"};
        return exts.count(ext) != 0;
    }
    bool IdValid(const std::string& id)
    {
        auto p = id.find(':'); if (p == std::string::npos) return false;
        std::string type = id.substr(0, p), name = id.substr(p + 1);
        return StreamedType(type) && name.size() < 128 && SafeRelative(name) && name == Lower(name);
    }
    std::vector<uint8_t> Encode(const Asset& a)
    {
        net::Writer w; w.str(a.Id()); w.str(a.gdt); w.blob("{\r\n" + Emit(a.block) + "}\r\n");
        w.u16(uint16_t(a.files.size()));
        for (const auto& f : a.files) { w.str(f.path); w.str(f.hash); w.u32(f.size); }
        w.u16(uint16_t(a.paths.size())); for (const auto& p : a.paths) { w.str(p.first); w.str(p.second); }
        w.u16(uint16_t(a.dependencies.size())); for (const auto& d : a.dependencies) w.str(d);
        return w.buf;
    }
    std::string Fingerprint(const Asset& a)
    {
        // Storage location is provenance, not content: identical assets in other GDTs stay local
        Asset content = a; content.gdt.clear();
        for (const auto& p : content.paths) content.block.values[p.first] = p.second;
        auto b = Encode(content); return Hash(std::string(b.begin(), b.end()));
    }
    Asset Decode(net::Reader& r)
    {
        Asset a; std::string id = r.str(); a.gdt = r.str(); std::string definition = r.blob();
        Check(r.ok && IdValid(id) && DataPath(a.gdt, true) && definition.size() <= 1024 * 1024, "invalid asset manifest");
        auto blocks = Parse(definition); Check(blocks.size() == 1, "asset manifest must contain one definition"); a.block = blocks.front();
        Check(a.Id() == id && a.block.parent.empty(), "asset definition identity mismatch");
        size_t total = 0; uint16_t count = r.u16(); Check(count <= 128, "too many asset source files");
        std::set<std::string> paths;
        for (unsigned i = 0; i < count; ++i)
        {
            File f; f.path = r.str(); f.hash = r.str(); f.size = r.u32();
            Check(r.ok && DataPath(f.path) && f.hash.size() == 16 && paths.insert(f.path).second, "invalid asset source path/hash");
            total += f.size; Check(total <= MaxBundle, "asset bundle size limit"); a.files.push_back(std::move(f));
        }
        count = r.u16(); Check(count <= 128, "too many asset file properties");
        for (unsigned i = 0; i < count; ++i)
        {
            std::string k = r.str(), p = r.str(); Check(r.ok && paths.count(p) && a.block.values.count(k), "invalid asset file property");
            Check(a.paths.emplace(k, p).second, "duplicate asset file property");
        }
        count = r.u16(); Check(count <= 1024, "too many asset dependencies");
        for (unsigned i = 0; i < count; ++i) { std::string id2 = r.str(); Check(IdValid(id2), "invalid dependency id"); a.dependencies.push_back(id2); }
        Check(r.ok && r.pos == r.buf.size(), "truncated or trailing asset manifest"); return a;
    }
    // MSG_ASSET_CONVERTED body after the map: id, revision, then Radiant's converted files made from the sources
    void EncodeConverted(net::Writer& w, const std::string& id, const std::string& signature, const std::vector<File>& files)
    {
        w.str(id); w.str(signature); w.u16(uint16_t(files.size()));
        for (const auto& f : files) { w.str(f.path); w.str(f.hash); w.u32(f.size); }
    }
    std::vector<File> DecodeConverted(net::Reader& r)
    {
        uint16_t count = r.u16(); Check(r.ok && count <= ConvertedCount, "too many converted files");
        std::vector<File> files; std::set<std::string> paths;
        for (unsigned i = 0; i < count; ++i)
        {
            File f; f.path = r.str(); f.hash = r.str(); f.size = r.u32();
            Check(r.ok && ConvertedPath(f.path) && f.hash.size() == 16 && f.size <= ConvertedMax && paths.insert(Lower(f.path)).second, "invalid converted file");
            files.push_back(std::move(f));
        }
        Check(r.ok && r.pos == r.buf.size(), "truncated or trailing converted file list"); return files;
    }
    bool SameFiles(const std::vector<File>& a, const std::vector<File>& b)
    {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) if (a[i].path != b[i].path || a[i].hash != b[i].hash || a[i].size != b[i].size) return false;
        return true;
    }
    void Send(uint32_t peer, uint16_t type, const net::Writer& w)
    {
        if (g_host && peer) net::SendTo(peer, type, w.buf); else net::Send(type, w.buf);
    }
    // mirror: a client's copy that matched the host's manifest, never offered back
    struct Record { Asset asset; std::string signature; bool local = true, mirror = false; };
    struct Download
    {
        uint32_t peer = 0; Record record;
        size_t index = 0; std::vector<std::string> bytes;   // completed files
        std::string current;                                // file being received, preallocated
        std::set<uint32_t> pending; size_t received = 0; uint32_t next = 0;   // offsets requested and unanswered, chunks stored, next offset
        uint64_t transferred = 0, started = GetTickCount64(), asked = 0, progressed = GetTickCount64();
        size_t fromCache = 0, zipped = 0;                   // files from the cache, compressed chunks accepted
        bool blob = false; size_t direct = 0; uint64_t sourcesAt = 0;   // fetched by hash (blobs.cpp): pieces over the direct link, when the sources were all in
        std::vector<File> offeredConverted; bool previewed = false;     // every converted file the sender has, staged ahead of its source
        // Radiant's converted files, pulled after the sources (wire index 0x8000 | k), installed into share\assetconvert before the refresh
        std::vector<File> converted; size_t convertedInstalled = 0; bool convertedOnly = false;
        std::vector<File> convertedWritten;                 // written by this download (root-relative), so a discard removes them
        size_t Sources() const { return record.asset.files.size(); }
        size_t Count() const { return Sources() + converted.size(); }
        const File& At(size_t i) const { return i < Sources() ? record.asset.files[i] : converted[i - Sources()]; }
        uint16_t Wire() const { return index < Sources() ? uint16_t(index) : uint16_t(0x8000 | (index - Sources())); }
        uint64_t Total() const { uint64_t n = 0; for (size_t i = convertedOnly ? Sources() : 0; i < Count(); ++i) n += At(i).size; return n; }
    };
    // Manifests waiting for a transfer: assets this PC lacks first, then those to compare with its own, the smallest first
    class Waiting
    {
        struct Entry { uint32_t peer; Record record; uint64_t bytes; bool here; };
        std::map<std::string, Entry> items_; std::set<std::tuple<bool, uint64_t, std::string>> order_;
    public:
        bool empty() const { return items_.empty(); }
        size_t size() const { return items_.size(); }
        void clear() { items_.clear(); order_.clear(); }
        // cost: the bytes until it can be seen, 0 = all of its files
        void Put(const std::string& id, uint32_t peer, const Record& record, bool here, uint64_t cost = 0)
        {
            Erase(id); const uint64_t bytes = cost ? cost : TotalBytes(record.asset);
            items_[id] = {peer, record, bytes, here}; order_.insert({here, bytes, id});
        }
        void Erase(const std::string& id) { auto i = items_.find(id); if (i == items_.end()) return; order_.erase({i->second.here, i->second.bytes, id}); items_.erase(i); }
        const Record* Find(const std::string& id) const { auto i = items_.find(id); return i == items_.end() ? nullptr : &i->second.record; }
        void Reprice(const std::string& id, uint64_t cost) { auto i = items_.find(id); if (i == items_.end()) return; Entry e = i->second; Put(id, e.peer, e.record, e.here, cost); }
        uint32_t Peer() const { return items_.at(std::get<2>(*order_.begin())).peer; }      // of the first one
        uint64_t Bytes() const { return std::get<1>(*order_.begin()); }
        bool Free() const { return !std::get<0>(*order_.begin()) && Bytes() == 0; }   // the first one has no files
        // The next asset this PC has too, comparing it needs no room among the downloads
        bool TakeHere(std::string& id, uint32_t& peer, Record& r)
        {
            auto i = order_.lower_bound({true, 0, std::string()}); if (i == order_.end()) return false;
            id = std::get<2>(*i); Entry& e = items_.at(id); peer = e.peer; r = std::move(e.record); Erase(id); return true;
        }
        Record Take() { const std::string id = std::get<2>(*order_.begin()); Record r = std::move(items_.at(id).record); Erase(id); return r; }
    };
    // Prefabs can reference more assets, including ones never entered in this editor
    std::string WithPrefabs(const fs::path& root, std::string text)
    {
        std::set<std::string> visited;
        std::string pending = text;
        for (unsigned depth = 0; depth < 32 && !pending.empty(); ++depth)
        {
            std::string next;
            // Map prefab paths contain backslashes
            std::string normalized = Lower(pending);
            for (size_t p = 0; (p = normalized.find("_prefabs/", p)) != std::string::npos;)
            {
                size_t end = normalized.find(".map", p); if (end == std::string::npos) break;
                std::string key = normalized.substr(p, end + 4 - p); p = end + 4;
                if (!SafeRelative(key) || !visited.insert(key).second || visited.size() > 512) continue;
                fs::path file = Under(root, "map_source/" + key);
                auto mirror = Under(root, "map_source/_teamcreate_temp/" + key); if (fs::exists(mirror)) file = mirror;
                if (fs::exists(file)) { auto bytes = Read(file, 32 * 1024 * 1024); if (text.size() + next.size() + bytes.size() < 64 * 1024 * 1024) next += bytes; }
            }
            text += next; pending = std::move(next);
        }
        return text;
    }
    // gdtdb /update as a child process, started asynchronously (the worker keeps answering chunk requests),
    // waited for at exit, never killed because it writes the database
    struct Refresh
    {
        HANDLE process = nullptr, output = INVALID_HANDLE_VALUE; std::string problem;
        ~Refresh() { if (process) CloseHandle(process); CloseOutput(); }
        void CloseOutput() { if (output != INVALID_HANDLE_VALUE) CloseHandle(output); output = INVALID_HANDLE_VALUE; }
        bool Running() const { return process != nullptr; }
        bool Start(const fs::path& root)   // false: no gdtdb.exe
        {
            fs::path exe = root / L"gdtdb/gdtdb.exe"; if (!fs::exists(exe)) return false;
            std::wstring cmd = L"\"" + exe.wstring() + L"\" /update";
            // Its text goes to a file that is gone once closed. The handle list keeps the editor's other handles out of the child.
            wchar_t dir[MAX_PATH], name[MAX_PATH]; CloseOutput(); problem.clear();
            SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
            if (GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"rtc", 0, name))
                output = CreateFileW(name, GENERIC_READ | GENERIC_WRITE | DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &inherit, CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            STARTUPINFOEXW si{}; si.StartupInfo.cb = sizeof(si); si.StartupInfo.dwFlags = STARTF_USESHOWWINDOW; si.StartupInfo.wShowWindow = SW_HIDE;
            SIZE_T size = 0; InitializeProcThreadAttributeList(nullptr, 1, 0, &size); std::vector<uint8_t> list(size);
            auto attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(list.data()); BOOL handles = FALSE;
            const bool ready = InitializeProcThreadAttributeList(attributes, 1, 0, &size) != 0;
            if (ready && output != INVALID_HANDLE_VALUE && UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &output, sizeof(output), nullptr, nullptr))
            {
                si.StartupInfo.dwFlags |= STARTF_USESTDHANDLES; si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = output; handles = TRUE;
            }
            if (ready) si.lpAttributeList = attributes;
            PROCESS_INFORMATION pi{};
            const BOOL started = CreateProcessW(exe.c_str(), &cmd[0], nullptr, nullptr, handles, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr, root.c_str(), &si.StartupInfo, &pi);
            if (ready) DeleteProcThreadAttributeList(attributes);
            if (!started) { CloseOutput(); throw std::runtime_error("cannot start gdtdb /update"); }
            CloseHandle(pi.hThread); process = pi.hProcess; return true;
        }
        void ReadProblem()   // the first complaint in its text and how many there are
        {
            std::string text(256 * 1024, '\0'); DWORD got = 0;
            if (output == INVALID_HANDLE_VALUE || SetFilePointer(output, 0, nullptr, FILE_BEGIN) == INVALID_SET_FILE_POINTER || !ReadFile(output, &text[0], DWORD(text.size()), &got, nullptr)) return;
            text.resize(got); std::istringstream lines(text); std::string line; size_t n = 0;
            while (std::getline(lines, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
                if (line.find("Error:") == std::string::npos && line.find("ERROR:") == std::string::npos && line.find("GDT may be") == std::string::npos && line.find("Failed:") == std::string::npos) continue;
                if (!n++) problem = line.substr(0, 400);
            }
            if (n > 1) problem += " (and " + std::to_string(n - 1) + " more)";
        }
        int Poll()   // 0 still running, 1 finished, -1 finished with complaints: what it could read is in the database
        {
            if (!process || WaitForSingleObject(process, 0) == WAIT_TIMEOUT) return process ? 0 : -1;
            DWORD code = 1; GetExitCodeProcess(process, &code); CloseHandle(process); process = nullptr;
            if (code) ReadProblem(); CloseOutput(); return code == 0 ? 1 : -1;
        }
        int Wait(DWORD ms) { if (process) WaitForSingleObject(process, ms); return Poll(); }
    };
    void RefreshDatabase(const fs::path& root)
    {
        Refresh r; if (!r.Start(root)) return;
        int result = 0;
        for (uint64_t since = GetTickCount64(); (result = r.Poll()) == 0 && !g_leaving && GetTickCount64() - since < 30000;) Sleep(50);
        if (g_leaving) return;
        if (result == 0) throw std::runtime_error("gdtdb /update is still running; asset refresh pending");
        if (result != 1) throw std::runtime_error(r.problem.empty() ? "gdtdb /update failed" : "asset database updated, gdtdb reports: " + r.problem);
    }
    void Run(const fs::path& root, const fs::path& backup, const fs::path& cache)
    {
        std::unique_ptr<Store> store;
        try
        {
            HashCache hashes(cache.empty() ? fs::path() : backup.parent_path().parent_path() / L"asset_hashes.txt");
            store.reset(new Store(root, backup)); Resolver resolver(root, &hashes);
            if (!store->Recovered().empty()) Event(store->Recovered());
            try
            {
                // after the recovery above, which may need an earlier session's copies
                Pruned p = PruneBackups(backup.parent_path(), backup, g_backupDays, g_backupKeep);
                if (p.sessions) Note("backups of " + std::to_string(p.sessions) + " session(s) older than " + std::to_string(g_backupDays.load()) + " days removed (" + std::to_string(p.bytes / (1024 * 1024)) + " MB), " + std::to_string(p.kept) + " kept");
            }
            catch (const std::exception& e) { Note(std::string("old backups not removed: ") + e.what()); }
            TrimCache(cache, CacheMax);
            Codec codec; const bool zip = codec.SelfTest();   // caps bit 0: sends and accepts compressed chunks
            std::set<uint32_t> zipPeers, seenCaps;            // peers with bit 0, peers whose caps arrived
            // Caps bit 2: files travel by hash (blobs.cpp), several assets at once and on the direct link when there is one
            struct BlobSession { bool on; ~BlobSession() { if (on) blobs::Stop(); } } blobSession{ rp::ConfigGetBool("assets", "by_hash", true) && blobs::Start(cache, g_host) };
            blobs::SetNotify([] { { std::lock_guard<std::mutex> lock(g_mutex); g_fileReady = true; } g_wake.notify_all(); });
            const bool blobOn = blobSession.on; const uint8_t capBits = uint8_t((zip ? 1 : 0) | (blobOn ? 4 | 8 : 0));   // 8: takes shader files, fetched by hash
            std::set<uint32_t> blobPeers, shaderPeers;
            // Shader files of the material types in use. A material waits for the ones on their way
            Shaders shaders(root); struct ShaderWait { uint32_t peer = 0; std::vector<File> files; uint64_t since = 0; int tries = 3; };
            std::map<std::string, ShaderWait> shaderWaits; std::map<std::string, std::vector<std::string>> shaderFiles; std::set<std::string> shaderNoted;
            std::map<std::pair<uint32_t, std::string>, std::string> shadersSent;
            auto materialType = [](const Asset& a) { auto t = a.block.values.find("materialType"); return a.block.type == "material" && t != a.block.values.end() ? Lower(t->second) : std::string(); };
            std::vector<std::unique_ptr<Download>> fetching;  // by-hash downloads under way
            std::set<std::string> refetched;
            constexpr size_t FetchAssets = 256; constexpr uint64_t FetchBytes = 96ull * 1024 * 1024;   // assets and bytes asked for ahead
            constexpr size_t HoldAssets = 4096; constexpr uint64_t HoldBytes = 512ull * 1024 * 1024;   // the same while nothing can be installed
            auto keyOf = [](const File& f) { return blobs::Key{f.hash, f.size}; };
            std::map<std::string, Record> records;
            Waiting waiting;
            std::unique_ptr<Download> download;
            struct SavePlan { std::set<std::string> tokens, processed; };
            std::vector<SavePlan> savedTexts;
            std::string map, text, lastMap;
            bool hold = false;   // the host's map is still being opened: files are fetched, nothing is installed yet
            bool again = false; uint64_t commitAt = 0, commitEvery = 2000; std::string commitError;   // pass again without waiting, last write of the streamed GDT
            uint64_t scanned = 0, announced = 0, refreshAt = 0, receivedAt = 0, progressAt = 0, sendingAt = 0, refreshSince = 0;
            RefreshPace pace; pace.before = g_stalled;
            bool refresh = false; Refresh refreshing; std::string problemNoted; std::string sending;
            auto source = [&](const Record& r, const File& f)
            {
                return Under(root, (!r.local && store->Has(r.asset.Id()) ? "__streamed_assets/" : "") + f.path);
            };
            // Converted files: what this PC offers (recomputed at most every 8 s), what peers offer (by id), installed records still missing some
            ConvertedCache convertedCache(root / L"share" / L"assetconvert", &hashes);
            struct Offer { uint32_t peer = 0; std::string signature; uint64_t at = 0; std::vector<File> files; };
            std::map<std::string, Offer> offered, offers;
            std::set<std::string> convertQueue;
            // Converted lists go out once per receiver and change (key: receiver, 0 = everyone), all again every 2 minutes
            std::map<std::pair<uint32_t, std::string>, std::string> convertedSent; uint64_t convertedSentReset = GetTickCount64();
            // Manifests go out once per receiver and revision (0 = everyone): periodic re-sends filled the host's upload.
            // A receiver that dropped frames asks for a resend (caps bit 1).
            std::map<std::pair<uint32_t, std::string>, std::string> manifestSent;
            std::map<uint32_t, uint64_t> resyncServed; uint64_t resyncAsked = 0; bool wasConnected = false, wasViewer = false, helloSent = false;
            auto offer = [&](const Record& r) -> const std::vector<File>&
            {
                Offer& o = offered[r.asset.Id()];
                if (o.signature == r.signature && o.at && GetTickCount64() - o.at < 8000) return o.files;
                o.signature = r.signature; o.at = GetTickCount64(); o.files.clear();
                if (!g_sendConverted) return o.files;
                uint64_t total = 0; std::set<std::string> seen;
                for (const auto& f : r.asset.files)
                {
                    fs::path src; try { src = source(r, f); } catch (...) { continue; }
                    bool mesh = Lower(src.extension().u8string()) == ".xmodel_bin";
                    for (const auto& path : convertedCache.For(src))
                    {
                        File c; if (!seen.insert(Lower(path)).second || !convertedCache.Describe(path, c)) continue;
                        // A converted PNG can be bigger than its source: send an image's only when not bigger or the source is big
                        if (!mesh && c.size > f.size && f.size < 2 * 1024 * 1024) continue;
                        if (o.files.size() >= ConvertedCount || total + c.size > MaxBundle) break;
                        total += c.size; o.files.push_back(std::move(c));
                    }
                }
                return o.files;
            };
            auto sendShaders = [&](const Record& record, uint32_t peer)
            {
                const std::string type = materialType(record.asset); if (type.empty() || !blobOn || !shaderPeers.count(g_host ? peer : net::kHostPeerId)) return;
                const auto files = shaders.Files(type); if (files.empty()) return;
                net::Writer w; w.str(map); w.str(type); w.u16(uint16_t(files.size())); for (const auto& f : files) { w.str(f.path); w.str(f.hash); w.u32(f.size); }
                std::string& sent = shadersSent[{peer, type}], tag = Hash(std::string(w.buf.begin(), w.buf.end())); if (sent == tag) return;
                sent = tag; for (const auto& f : files) { try { blobs::Provide(keyOf(f), Under(root, f.path)); } catch (...) {} }
                Send(peer, net::MSG_ASSET_SHADERS, w);
            };
            std::function<void(const Record&, uint32_t, bool)> announce = [&](const Record& record, uint32_t peer, bool force)
            {
                // The host addresses each client that sent caps on its own (one ledger per client), a client's peer 0 is the host
                if (g_host && peer == 0) { for (uint32_t client : seenCaps) announce(record, client, force); return; }
                std::string& sentManifest = manifestSent[{peer, record.asset.Id()}];
                if (!force && sentManifest == record.signature) return;
                sentManifest = record.signature;
                if (force) convertedSent.erase({peer, record.asset.Id()});
                sendShaders(record, peer);   // ahead of the material
                net::Writer w; w.str(map); auto b = Encode(record.asset); w.buf.insert(w.buf.end(), b.begin(), b.end()); Send(peer, net::MSG_ASSET_MANIFEST, w);
                if (blobOn) for (const auto& f : record.asset.files) { try { blobs::Provide(keyOf(f), source(record, f)); } catch (...) {} }
                const auto& files = offer(record); if (files.empty()) return;
                if (blobOn) for (const auto& f : files) { try { blobs::Provide(keyOf(f), Under(convertedCache.Root(), f.path)); } catch (...) {} }
                net::Writer c; c.str(map); EncodeConverted(c, record.asset.Id(), record.signature, files);
                std::string& sent = convertedSent[{peer, record.asset.Id()}], tag = Hash(std::string(c.buf.begin(), c.buf.end()));
                if (sent != tag) { sent = tag; Send(peer, net::MSG_ASSET_CONVERTED, c); }
            };
            auto absent = [&](const std::vector<File>& files)
            {
                std::vector<File> out; std::error_code ec;
                for (const auto& f : files) { try { if (!fs::exists(Under(convertedCache.Root(), f.path), ec)) out.push_back(f); } catch (...) {} }
                return out;
            };
            auto request = [&](uint32_t offset)
            {
                net::Writer w; w.str(map); w.str(download->record.asset.Id()); w.str(download->record.signature);
                w.u16(download->Wire()); w.u32(offset);
                if (download->index >= download->Sources()) w.str(download->At(download->index).path);   // 0x8000 index
                Send(download->peer, zip && zipPeers.count(download->peer) ? net::MSG_ASSET_REQUEST_Z : net::MSG_ASSET_REQUEST, w);
            };
            // Keep up to Window chunk requests in flight, resend repeats the unanswered ones
            auto ask = [&](bool resend = false)
            {
                if (!download) return;
                const auto& f = download->At(download->index);
                if (resend) for (uint32_t o : download->pending) request(o);
                while (download->pending.size() < Window && download->next < f.size)
                { request(download->next); download->pending.insert(download->next); download->next += Chunk; }
                download->asked = GetTickCount64();
            };
            std::set<std::string> previewOnly;   // images staged early, their source is still on its way
            auto finish = [&]()
            {
                if (download->convertedOnly)
                {
                    if (download->convertedInstalled) Event("received " + std::to_string(download->convertedInstalled) + " converted file(s) for " + download->record.asset.Id() + ": Radiant skips converting them");
                    store->NoteConverted(download->record.asset.Id(), download->convertedWritten);   // ignored for an identical local asset
                    download.reset(); return;
                }
                if (g_host)
                {
                    // host files win collisions between assets sharing a source path
                    for (size_t i = 0; i < download->record.asset.files.size(); ++i)
                    {
                        auto& f = download->record.asset.files[i]; fs::path p = Under(root, f.path);
                        if (!fs::exists(p)) p = Under(root, "__streamed_assets/" + f.path);
                        // an image shown from its converted files has an empty source staged, that one is no version of its own
                        if (fs::exists(p) && (fs::file_size(p) || !f.size)) { download->bytes[i] = Read(p); f.hash = Hash(download->bytes[i]); f.size = uint32_t(download->bytes[i].size()); }
                    }
                    download->record.signature = Fingerprint(download->record.asset);
                }
                Asset local; std::string localGdt;
                if (resolver.Find(download->record.asset.Id(), local)) localGdt = local.gdt;
                store->Stage(download->record.asset, download->bytes, localGdt); resolver.Touched();
                store->NoteConverted(download->record.asset.Id(), download->convertedWritten);
                for (size_t i = 0; i < download->bytes.size(); ++i) ToCache(cache, download->record.asset.files[i], download->bytes[i]);
                Record record = download->record; record.local = false; records[record.asset.Id()] = record;
                if (g_host) announce(record, 0, false);
                std::string how = download->fromCache ? std::to_string(download->fromCache) + " file(s) from the cache" : "";
                if (download->zipped) how += (how.empty() ? "" : ", ") + std::to_string(download->zipped) + " compressed chunk(s)";
                if (download->direct) how += std::string(how.empty() ? "" : ", ") + "direct link";
                if (download->convertedInstalled) how += (how.empty() ? "" : ", ") + std::to_string(download->convertedInstalled) + " converted file(s)";
                Event("received " + record.asset.Id() + (how.empty() ? "" : " (" + how + ")") + "; " + std::to_string(store->Count()) + " temporary assets");
                download.reset();
                // the source of an image shown already changes no definition, and every refresh makes Radiant reload the asset database
                if (!previewOnly.count(record.asset.Id())) { refresh = true; refreshAt = GetTickCount64() + 1500; }
            };
            // Prepare the current file, from the cache when present. True when chunks must be requested
            auto prepare = [&]()
            {
                const auto& f = download->At(download->index);
                download->pending.clear(); download->received = 0; download->next = 0; download->progressed = GetTickCount64();
                if (FromCache(cache, f, download->current)) { download->transferred += f.size; ++download->fromCache; return false; }
                download->current.assign(f.size, '\0'); return f.size != 0;
            };
            // The current file is complete: verify and keep a source, or install a converted file
            auto complete = [&]()
            {
                const auto& f = download->At(download->index);
                if (download->index < download->Sources())
                {
                    Check(Hash(download->current) == f.hash, "received asset checksum failed");
                    download->bytes.push_back(std::move(download->current));
                }
                else if (Hash(download->current) == f.hash)
                {
                    // named by content: an existing file has the same bytes
                    std::error_code ec; fs::path p = Under(convertedCache.Root(), f.path);
                    try { if (!fs::exists(p, ec)) { Write(p, download->current, false); ++download->convertedInstalled; download->convertedWritten.push_back({"share/assetconvert/" + f.path, f.hash, f.size}); } }
                    catch (const std::exception& e) { Note("could not install converted file " + f.path + ": " + e.what()); }
                    ToCache(cache, f, download->current); download->current.clear();
                }
                else { Note("converted file " + f.path + " changed on the sender; Radiant converts it here"); download->current.clear(); }
                ++download->index;
            };
            // Continue at the index: skip converted files already here, use the cache, request the rest, install when all is in
            std::function<void()> pump = [&]()
            {
                for (;;)
                {
                    std::error_code ec;
                    while (download->index >= download->Sources() && download->index < download->Count() && fs::exists(Under(convertedCache.Root(), download->At(download->index).path), ec)) ++download->index;
                    if (download->index == download->Count()) { finish(); return; }
                    if (prepare()) { ask(); return; }
                    complete();
                }
            };
            const bool previewFirst = rp::ConfigGetBool("assets", "preview_first", true);
            constexpr uint64_t PreviewWorth = 1024 * 1024;   // smaller sources arrive soon enough
            // An image Radiant can draw from its converted files: the source is the last thing needed
            auto previewable = [&](const Download& d)
            {
                const Asset& a = d.record.asset;
                return previewFirst && !d.convertedOnly && !d.offeredConverted.empty() && a.block.type == "image" && a.files.size() == 1 && a.files[0].size >= PreviewWorth;
            };
            // Bytes until an image is seen: its converted files when they go ahead of the source, 0 = everything
            auto shownAfter = [&](const Asset& a, const Offer& o) -> uint64_t
            {
                if (!previewFirst || a.block.type != "image" || a.files.size() != 1 || a.files[0].size < PreviewWorth || o.files.empty()) return 0;
                uint64_t n = 1; for (const auto& f : o.files) n += f.size; return n;
            };
            // The source of an image comes after everything else, its converted files may still be offered
            auto bigImage = [&](const Download& d)
            {
                const Asset& a = d.record.asset;
                return previewFirst && !d.convertedOnly && a.block.type == "image" && a.files.size() == 1 && a.files[0].size >= PreviewWorth;
            };
            auto underWay = [&]() { size_t n = 0; for (const auto& d : fetching) if (!d->previewed || !previewable(*d)) ++n; return n; };
            // Such sources do not fill the budget, else the converted files of the images behind them wait
            auto fetchBytes = [&]() { uint64_t n = 0; for (const auto& d : fetching) n += d->Total() - (bigImage(*d) ? d->record.asset.files[0].size : 0); return n; };
            auto startFetch = [&](std::unique_ptr<Download> d)
            {
                d->blob = true;
                // Both kinds in one rank: assets get complete one after the other, not all of them at the very end
                if (!d->convertedOnly) for (const auto& f : d->record.asset.files) blobs::Want(keyOf(f), d->peer, bigImage(*d) ? blobs::Later : blobs::Now);
                for (const auto& c : d->converted) blobs::Want(keyOf(c), d->peer, blobs::Now);
                fetching.push_back(std::move(d));
            };
            auto forgetFetch = [&](const Download& d) { for (size_t i = 0; i < d.Count(); ++i) blobs::Forget(keyOf(d.At(i))); };
            // Converted files that arrived go into Radiant's cache
            auto installConverted = [&](Download& d)
            {
                for (const auto& f : d.converted)
                {
                    std::string bytes; std::error_code ec; fs::path p = Under(convertedCache.Root(), f.path);
                    if (blobs::Query(keyOf(f)) != blobs::State::Done || fs::exists(p, ec) || !FromCache(cache, f, bytes)) continue;
                    try { Write(p, bytes, false); ++d.convertedInstalled; d.convertedWritten.push_back({"share/assetconvert/" + f.path, f.hash, f.size}); }
                    catch (const std::exception& e) { Note("could not install converted file " + f.path + ": " + e.what()); }
                }
            };
            // An image whose converted files are all here is staged with an empty source file and a signature row naming
            // the real file's hash: Radiant draws it from the converted files while the source is still on its way.
            auto preview = [&](Download& d)
            {
                const Asset& a = d.record.asset; const std::string id = a.Id();
                if (d.offeredConverted.empty()) return;   // the list may still come
                d.previewed = true;
                if (!previewable(d) || store->Has(id)) return;
                const std::string name = fs::u8path(a.files[0].path).filename().u8string(); std::string hash;
                for (const auto& c : d.offeredConverted) { std::string h = ImageKeyHash(c.path, name); if (h.empty() || (!hash.empty() && h != hash)) return; hash = h; }
                std::error_code ec; installConverted(d);
                for (const auto& c : d.offeredConverted) if (!fs::exists(Under(convertedCache.Root(), c.path), ec)) return;
                if (!fs::is_regular_file(root / L"share" / L"assetconvert" / L"ToolsGfx" / L"filesignature.db", ec)) return;
                try
                {
                    Asset placeholder = a; placeholder.files[0].size = 0; placeholder.files[0].hash = Hash(std::string());
                    Asset local; std::string localGdt; if (resolver.Find(id, local)) localGdt = local.gdt;
                    store->Stage(placeholder, {std::string()}, localGdt); resolver.Touched();
                    store->NoteConverted(id, d.convertedWritten);
                    previewOnly.insert(id);
                    void* db = nullptr;
                    if (rp::host->RadiantAddress) { void** p = static_cast<void**>(rp::host->RadiantAddress(rp::self, kAddr_g_signatureDb)); if (p) db = *p; }
                    if (!WriteSignature(root, Under(root, "__streamed_assets/" + a.files[0].path), hash, db)) Note("no signature row for " + id + ": it shows once its source file is here");
                    else Note("showing " + id + " from its converted files, " + Size(a.files[0].size) + " of source still on the way");
                    refresh = true; refreshAt = GetTickCount64() + 1500;
                }
                catch (const std::exception& e) { Note("no early preview of " + id + ": " + e.what()); }
            };
            // Shader files that arrived go into the mod tools' shared folders, only where this PC has none
            auto installShaders = [&]()
            {
                for (auto i = shaderWaits.begin(); i != shaderWaits.end();)
                {
                    bool ready = true, failed = GetTickCount64() - i->second.since > 60000;
                    for (const auto& f : i->second.files) if (f.size)
                    {
                        auto s = blobs::Query(keyOf(f));
                        if (s == blobs::State::None) { blobs::Want(keyOf(f), i->second.peer, blobs::First); ready = false; }   // forgotten by a type sharing the file
                        else if (s == blobs::State::Failed) { if (--i->second.tries <= 0) failed = true; else { blobs::Forget(keyOf(f)); ready = false; } }
                        else if (s != blobs::State::Done) ready = false;
                    }
                    if (!ready && !failed) { ++i; continue; }
                    size_t added = 0; std::string why = failed ? "a file did not arrive" : "";
                    // the type itself comes last, Radiant looks for it by name
                    if (!failed) try
                    {
                        for (auto f = i->second.files.rbegin(); f != i->second.files.rend(); ++f)
                        { std::string bytes; Check(!f->size || FromCache(cache, *f, bytes), "a received file is not in the cache any more"); if (store->AddShader(f->path, bytes)) ++added; }
                    }
                    catch (const std::exception& e) { why = e.what(); }
                    for (const auto& f : i->second.files) if (f.size) blobs::Forget(keyOf(f));
                    if (added) { shaders.Touched(); Event("received shader " + i->first + " (" + std::to_string(added) + " file(s))"); }
                    if (!why.empty()) Event("shader " + i->first + " not installed: " + why);
                    i = shaderWaits.erase(i);
                }
            };
            // Every file of a by-hash download is in the cache: stage it like a pulled one
            auto install = [&](std::unique_ptr<Download> d)
            {
                std::unique_ptr<Download> held = std::move(download); download = std::move(d);
                const std::string id = download->record.asset.Id(); const uint32_t peer = download->peer; const Record record = download->record;
                bool lost = false;
                try
                {
                    if (!download->convertedOnly) for (const auto& f : download->record.asset.files)
                    {
                        blobs::Detail detail; blobs::Query(keyOf(f), &detail);
                        std::string bytes; if (!FromCache(cache, f, bytes)) { lost = true; throw std::runtime_error("a received file is not in the cache any more"); }
                        if (detail.stored) ++download->fromCache;
                        download->zipped += detail.packed; download->direct += detail.direct; download->transferred += f.size;
                        download->bytes.push_back(std::move(bytes));
                    }
                    installConverted(*download);
                    forgetFetch(*download);
                    finish();
                    previewOnly.erase(id);
                }
                catch (const std::exception& e)
                {
                    if (download) forgetFetch(*download);
                    // a cache file that went bad is fetched once more
                    if (lost && refetched.insert(id + " " + record.signature).second) waiting.Put(id, peer, record, false);
                    else Event("asset install failed: " + id + ": " + e.what());
                }
                download = std::move(held);
            };
            std::set<std::string> missing;   // dependency ids reported as undefined on this PC (once per session)
            std::set<std::string> editNoted; uint64_t editsChecked = 0;   // streamed assets changed on this PC
            std::set<std::string> returnedNoted; uint64_t hiddenChecked = 0;   // hidden local entries found back in their GDT (once per asset)
            struct Scanned { uint64_t serial = 0; std::string signature; };
            std::map<std::string, Scanned> scannedAssets;    // an unchanged asset is not worked out again
            std::string refsOf; std::set<std::string> refs;  // the map's references, for one text and one gdt.db
            uint64_t hashesSaved = GetTickCount64();
            // The references are worked through in slices: hashing this PC's own files takes minutes on a big map, peers and downloads go on meanwhile
            std::deque<std::string> todo; std::set<std::string> visited; bool scanning = false; uint64_t scanSince = 0;
            auto scan = [&](uint64_t sliceMs)
            {
                const uint64_t slice = GetTickCount64();
                if (!scanning)
                {
                std::string all = WithPrefabs(root, text), key = Hash(all) + " " + resolver.Version();
                if (key != refsOf) { refs = resolver.References(all); refsOf = key; }
                todo.assign(refs.begin(), refs.end()); visited.clear(); scanning = true; scanSince = slice;
                }
                while (!todo.empty() && !g_stop && GetTickCount64() - slice < sliceMs)
                {
                    std::string id = todo.front(); todo.pop_front(); if (!visited.insert(id).second) continue;
                    // past the cap the rest stays unstreamed, the worker lives on (a throw here ended every session on real maps)
                    if (visited.size() > GraphMax) { if (missing.insert("graph limit").second) Event("asset scan stopped at " + std::to_string(GraphMax) + " assets: the rest of the map's assets are not streamed"); break; }
                    auto old = records.find(id);
                    if (old != records.end() && !old->second.local) continue; // the host's accepted revision is authoritative
                    try
                    {
                        uint64_t serial = 0; const Asset* known = resolver.Look(id, &serial);
                        if (known && old != records.end())
                        {
                            auto s = scannedAssets.find(id);
                            if (s != scannedAssets.end() && s->second.serial == serial && s->second.signature == old->second.signature)
                            { for (const auto& d : known->dependencies) todo.push_back(d); continue; }
                        }
                        if (!known)
                        {
                            // a dependency named inside a model export (map references are pre-filtered by gdt.db)
                            if (missing.insert(id).second) Note("cannot stream " + id + ": no GDT definition on this PC");
                            continue;
                        }
                        const Asset a = *known;
                        for (const auto& u : a.undefined)
                            if (missing.insert(id + " " + u).second) Note("cannot stream " + u + " for " + id + ": no GDT definition on this PC; " + id + " is sent without it");
                        for (const auto& f : a.missingFiles)
                            if (missing.insert(id + " file " + f).second) Note("streaming " + id + " without " + f + " (no such file on this PC)");
                        Record r{a, Fingerprint(a), true};
                        // same path/count checks on our own exports as on received metadata
                        auto encoded = Encode(a); net::Reader validate(encoded); Decode(validate);
                        if (old == records.end() || old->second.signature != r.signature) { records[id] = r; announce(r, 0, false); }
                        scannedAssets[id] = {serial, r.signature};
                        for (const auto& d : a.dependencies) todo.push_back(d);
                    }
                    catch (const std::exception& e) { if (missing.insert(id + " err " + e.what()).second) Event("cannot stream " + id + ": " + e.what()); }
                }
                if (!todo.empty()) return;
                scanning = false; scanned = GetTickCount64();
                if (scanned - scanSince > 5000) Note("looked through " + std::to_string(visited.size()) + " of this map's assets in " + std::to_string((scanned - scanSince) / 1000) + " s");
            };
            LOG("assets: external backup directory (made when a local asset is first replaced): %s", backup.u8string().c_str());
            Event(std::string("asset streaming ready (compressed chunks: ") + (zip ? "yes" : "no") + (cache.empty() ? ", no cache)" : ")"));
            uint64_t summaryWanted = 0;
            while (true)
            {
                std::deque<net::Message> incoming; std::deque<Saved> saves;
                {
                    std::unique_lock<std::mutex> lock(g_mutex);
                    g_wake.wait_for(lock, std::chrono::milliseconds(again ? 0 : 100), [] { return g_stop || g_fileReady || !g_messages.empty() || !g_saves.empty() || g_summaryWanted > g_summaryDone; });
                    again = false; g_fileReady = false;
                    incoming.swap(g_messages); saves.swap(g_saves); g_queueBytes = 0; map = g_map; text = g_text; hold = g_hold;
                    summaryWanted = g_summaryWanted;   // read with the saves
                }
                g_streamed = store->Count();
                if (map != lastMap && !map.empty() && !lastMap.empty() && mapsync::SameMap(map, lastMap)) lastMap = map;   // the copy of the host's map is open now
                if (map != lastMap)
                {
                    todo.clear(); scanning = false; shaderWaits.clear(); shadersSent.clear();
                    // switching maps does not end the session's ownership of unsaved assets
                    waiting.clear(); download.reset(); fetching.clear(); if (blobOn) blobs::Clear(); offered.clear(); offers.clear(); convertQueue.clear(); convertedSent.clear(); manifestSent.clear();
                    lastMap = map; scanned = announced = 0; helloSent = false;
                }
                for (const auto& saved : saves)
                {
                    auto tokens = Tokens(WithPrefabs(root, saved.text)); bool found = false;
                    for (auto& plan : savedTexts) if (plan.tokens == tokens) { plan.processed.clear(); found = true; break; }
                    if (!found) savedTexts.push_back({std::move(tokens), {}});
                }
                // A local GDT entry written again while hidden (APE Save All): gdtdb sees a duplicate until the session ends, said once per asset
                if (!g_stop && GetTickCount64() - hiddenChecked >= 5000)
                {
                    hiddenChecked = GetTickCount64();
                    for (const auto& id : store->HiddenReturned()) if (returnedNoted.insert(id).second)
                        Event("your GDT defines " + id + " again while the streamed one is active (saved from APE?): the asset database sees two until the session ends; yours stays as it is");
                }
                // A streamed asset changed here (APE's Save All): it stays changed on this PC only
                if (!g_stop && GetTickCount64() - editsChecked >= 3000)
                {
                    editsChecked = GetTickCount64(); std::vector<std::string> fresh;
                    try { for (const auto& id : store->Edited()) { resolver.Touched(); if (editNoted.insert(id).second) fresh.push_back(id); } }
                    catch (const std::exception& e) { if (missing.insert(std::string("edits ") + e.what()).second) Event(std::string("cannot read the changed streamed assets: ") + e.what()); }
                    if (!fresh.empty())
                    {
                        std::string names; for (size_t i = 0; i < fresh.size() && i < 5; ++i) names += (names.empty() ? "" : ", ") + fresh[i].substr(fresh[i].find(':') + 1);
                        if (fresh.size() > 5) names += " and " + std::to_string(fresh.size() - 5) + " more";
                        Event("changed on this PC only: " + names); if (g_editNotice) g_editNotice(names, g_host);
                    }
                }
                // caps go out before the first manifests of a link
                if (!g_stop && net::IsConnected() && !map.empty() && !helloSent) { helloSent = true; net::Writer w; w.str(map); w.u8(capBits); Send(0, net::MSG_ASSET_CAPS, w); }
                if (!g_stop && net::IsConnected() && !map.empty() && !hold && (scanning || GetTickCount64() - scanned >= 5000))
                { scan(g_host || waiting.empty() ? 500 : 100); again = again || scanning; }
                if (GetTickCount64() - hashesSaved >= 30000) { hashesSaved = GetTickCount64(); hashes.Save(); }
                for (const auto& message : incoming)
                {
                    try
                    {
                        net::Reader r(message.payload); std::string scope = r.str(); if (!r.ok || !mapsync::SameMap(scope, map)) continue;
                        if (message.type == net::MSG_ASSET_MANIFEST)
                        {
                            if (!g_host && message.from != net::kHostPeerId) continue;
                            Asset a = Decode(r); std::string id = a.Id(); Record candidate{a, Fingerprint(a), false};
                            receivedAt = GetTickCount64();
                            auto current = records.find(id);
                            // an offer can add an asset but never replace a host asset: an offering peer gets the host's revision when its offer differs
                            if (g_host && current != records.end()) { if (current->second.signature != candidate.signature) announce(current->second, message.from, true); continue; }
                            if (current != records.end() && current->second.signature == candidate.signature) continue;
                            if (download && download->record.asset.Id() == id && download->record.signature == candidate.signature) continue;
                            if (std::any_of(fetching.begin(), fetching.end(), [&](const std::unique_ptr<Download>& d) { return d->record.asset.Id() == id && d->record.signature == candidate.signature; })) continue;
                            // a full queue drops the manifest, the sender repeats it within 15 minutes
                            if (waiting.size() >= QueueMax) { if (missing.insert("queue limit").second) Event("asset queue full (" + std::to_string(QueueMax) + "): later assets wait for the sender's next announce"); continue; }
                            // this PC's own copy is compared when the asset is picked (hashing its files): the inbox drains at network speed
                            auto known = offers.find(id);
                            waiting.Put(id, message.from, candidate, resolver.Named(id), known != offers.end() && known->second.signature == candidate.signature ? shownAfter(a, known->second) : 0);
                            if (TotalBytes(a) > LargeAsset && missing.insert(id + " large").second) Event("queued " + id + " (" + Size(TotalBytes(a)) + " of source files): a long transfer");
                        }
                        else if (message.type == net::MSG_ASSET_CONVERTED)
                        {
                            if (!g_host && message.from != net::kHostPeerId) continue;
                            std::string id = r.str(), signature = r.str(); auto files = DecodeConverted(r); Check(IdValid(id), "invalid converted file asset id");
                            auto record = records.find(id);
                            if (g_host && record != records.end() && record->second.local) continue;   // the host converts its own assets
                            Offer& o = offers[id];
                            if (o.peer == message.from && o.signature == signature && SameFiles(o.files, files)) continue;
                            bool sameRevision = download && download->record.asset.Id() == id && download->record.signature == signature && download->peer == message.from;
                            // already pulling this asset's converted files: keep that list
                            if (sameRevision && download->index >= download->Sources()) continue;
                            o.peer = message.from; o.signature = signature; o.files = files;
                            for (auto& d : fetching) if (!d->sourcesAt && !d->convertedOnly && d->converted.empty() && d->peer == message.from && d->record.asset.Id() == id && d->record.signature == signature)
                            { d->converted = absent(files); d->offeredConverted = files; for (const auto& c : d->converted) blobs::Want(keyOf(c), d->peer, blobs::First); if (previewable(*d)) blobs::Postpone(keyOf(d->record.asset.files[0])); }
                            if (const Record* w = waiting.Find(id)) if (w->signature == signature && w->asset.block.type == "image") waiting.Reprice(id, shownAfter(w->asset, o));
                            if (sameRevision) download->converted = absent(files);
                            else if (record != records.end() && record->second.signature == signature && !absent(files).empty()) convertQueue.insert(id);
                        }
                        else if (message.type == net::MSG_ASSET_SHADERS)
                        {
                            if (!g_host && message.from != net::kHostPeerId) continue;
                            const std::string type = r.str(); const unsigned count = r.u16(); Check(r.ok && !type.empty() && type.size() < 128 && count <= Shaders::MaxCount, "invalid shader list");
                            std::vector<File> files; std::set<std::string> paths; std::vector<std::string> names, other;
                            for (unsigned i = 0; i < count; ++i)
                            {
                                File f; f.path = r.str(); f.hash = r.str(); f.size = r.u32();
                                Check(r.ok && ShaderPath(f.path) && f.hash.size() == 16 && f.size <= Shaders::MaxSize && paths.insert(Lower(f.path)).second, "invalid shader file");
                                names.push_back(f.path); files.push_back(std::move(f));
                            }
                            Check(r.pos == r.buf.size(), "truncated or trailing shader list");
                            shaderFiles[type] = names; ShaderWait wait; wait.peer = message.from; wait.since = GetTickCount64(); wait.files = shaders.Missing(files, &other);
                            for (const auto& o : other) if (shaderNoted.insert(o).second) Note(o + " differs from the other PC's, yours stays");
                            if (wait.files.empty() || !blobOn) continue;
                            for (const auto& f : wait.files) if (f.size) blobs::Want(keyOf(f), wait.peer, blobs::First);
                            shaderWaits[type] = std::move(wait); again = true;
                        }
                        else if (message.type == net::MSG_ASSET_CAPS)
                        {
                            if (!g_host && message.from != net::kHostPeerId) continue;
                            uint8_t caps = r.u8(); if (!r.ok) continue;
                            if (caps & 1) zipPeers.insert(message.from); else zipPeers.erase(message.from);
                            if (caps & 4) blobPeers.insert(message.from); else blobPeers.erase(message.from);
                            if (!(caps & 8)) shaderPeers.erase(message.from);
                            else if (shaderPeers.insert(message.from).second && !g_host)
                                for (const auto& record : records) if (record.second.local && !record.second.mirror) sendShaders(record.second, 0);
                            // a peer's first caps is its hello: give it every manifest now, not at the next 10 s announce
                            if (g_host && seenCaps.insert(message.from).second)
                            {
                                // our caps first: the peer picks how to fetch when the manifests arrive
                                { net::Writer w; w.str(map); w.u8(capBits); Send(message.from, net::MSG_ASSET_CAPS, w); }
                                for (const auto& record : records) announce(record.second, message.from, true);
                            }
                            // bit 1: the peer dropped frames and asks for everything again (at most every 30 s per peer)
                            else if ((caps & 2) && GetTickCount64() - resyncServed[message.from] >= 30000)
                            {
                                resyncServed[message.from] = GetTickCount64();
                                for (const auto& record : records) if (g_host || (record.second.local && !record.second.mirror)) announce(record.second, message.from, true);
                                Note("resent manifests to peer " + std::to_string(message.from) + " (it dropped messages)");
                            }
                        }
                        else if (message.type == net::MSG_ASSET_REQUEST || message.type == net::MSG_ASSET_REQUEST_Z)
                        {
                            if (!g_host && message.from != net::kHostPeerId) continue;
                            std::string id = r.str(), signature = r.str(); unsigned index = r.u16(); uint32_t offset = r.u32();
                            std::string convertedPath; if (index & 0x8000) convertedPath = r.str();
                            auto it = records.find(id); if (!r.ok || r.pos != r.buf.size() || it == records.end() || it->second.signature != signature) continue;
                            if (index & 0x8000)
                            {
                                // a converted file this PC offered, looked up by path, a vanished one is left unanswered (the peer times out)
                                auto o = offered.find(id); if (o == offered.end() || o->second.signature != signature) continue;
                                auto c = std::find_if(o->second.files.begin(), o->second.files.end(), [&](const File& x) { return x.path == convertedPath; });
                                if (c == o->second.files.end() || offset > c->size) continue;
                                std::string bytes(std::min(Chunk, c->size - offset), '\0');
                                {
                                    std::ifstream file(Under(convertedCache.Root(), c->path), std::ios::binary); if (!file) continue;
                                    file.seekg(offset); if (!bytes.empty()) file.read(&bytes[0], std::streamsize(bytes.size())); if (!file) continue;
                                }
                                net::Writer w; w.str(map); w.str(id); w.str(signature); w.u16(uint16_t(index)); w.u32(offset);
                                std::string z;
                                if (message.type == net::MSG_ASSET_REQUEST_Z && zip && codec.Compress(bytes, z)) { w.u32(uint32_t(bytes.size())); w.blob(z); Send(message.from, net::MSG_ASSET_CHUNK_Z, w); }
                                else { w.blob(bytes); Send(message.from, net::MSG_ASSET_CHUNK, w); }
                                sending = "sending converted files for " + id; sendingAt = GetTickCount64();
                                continue;
                            }
                            if (index >= it->second.asset.files.size()) continue;
                            const auto& f = it->second.asset.files[index]; if (offset > f.size) continue;
                            // log a big one only once a peer really asks (identical stock files are never requested)
                            if (index == 0 && offset == 0 && TotalBytes(it->second.asset) > LargeAsset && missing.insert(id + " sending").second)
                                Event("sending " + id + " (" + Size(TotalBytes(it->second.asset)) + " of source files) to a peer: a long transfer");
                            auto path = source(it->second, f); std::ifstream file(path, std::ios::binary); Check(bool(file), "asset source no longer exists"); file.seekg(offset);
                            std::string bytes(std::min(Chunk, f.size - offset), '\0'); if (!bytes.empty()) file.read(&bytes[0], std::streamsize(bytes.size())); Check(bool(file), "short streamed source read");
                            net::Writer w; w.str(map); w.str(id); w.str(signature); w.u16(uint16_t(index)); w.u32(offset);
                            std::string z;
                            if (message.type == net::MSG_ASSET_REQUEST_Z && zip && codec.Compress(bytes, z)) { w.u32(uint32_t(bytes.size())); w.blob(z); Send(message.from, net::MSG_ASSET_CHUNK_Z, w); }
                            else { w.blob(bytes); Send(message.from, net::MSG_ASSET_CHUNK, w); }
                            uint64_t total = TotalBytes(it->second.asset), before = 0; for (unsigned i = 0; i < index; ++i) before += it->second.asset.files[i].size;
                            sending = "sending " + id + " (" + Size(before + offset + bytes.size()) + " of " + Size(total) + ")"; sendingAt = GetTickCount64();
                        }
                        else if (message.type == net::MSG_ASSET_CHUNK || message.type == net::MSG_ASSET_CHUNK_Z)
                        {
                            std::string id = r.str(), signature = r.str(); unsigned index = r.u16(); uint32_t offset = r.u32();
                            uint32_t raw = message.type == net::MSG_ASSET_CHUNK_Z ? r.u32() : 0; std::string bytes = r.blob();
                            if (!r.ok || r.pos != r.buf.size() || !download || message.from != download->peer || id != download->record.asset.Id() || signature != download->record.signature || index != download->Wire() || !download->pending.count(offset)) continue;
                            const auto& f = download->At(download->index);
                            if (message.type == net::MSG_ASSET_CHUNK_Z)
                            {
                                Check(raw == std::min<size_t>(Chunk, f.size - offset) && bytes.size() < raw, "invalid compressed asset chunk");
                                std::string plain; Check(codec.Decompress(bytes, raw, plain), "asset chunk decompression failed"); bytes.swap(plain); ++download->zipped;
                            }
                            Check(bytes.size() == std::min<size_t>(Chunk, f.size - offset), "invalid asset chunk size");
                            download->current.replace(offset, bytes.size(), bytes); download->pending.erase(offset); ++download->received;
                            download->transferred += bytes.size(); download->progressed = GetTickCount64();
                            if (download->received == (f.size + Chunk - 1) / Chunk) { complete(); pump(); } else ask();
                        }
                    }
                    catch (const std::exception& e) { Event(std::string("asset transfer rejected: ") + e.what()); download.reset(); }
                }
                // Picks run for at most half a second per pass so chunk requests from peers keep being answered
                for (uint64_t picking = GetTickCount64(); !g_stop && !waiting.empty() && GetTickCount64() - picking < 500;)
                {
                    // By hash several assets are under way at once, up to a count and a byte budget. The old pull takes one at a time
                    const bool byHash = blobOn && blobPeers.count(waiting.Peer()) != 0;
                    const bool wide = hold && !cache.empty();
                    const bool full = byHash ? underWay() >= (wide ? HoldAssets : FetchAssets) || (!fetching.empty() && fetchBytes() + waiting.Bytes() > (wide ? HoldBytes : FetchBytes)) : hold || download;
                    // Full: an asset without files (a material) costs nothing, and the ones this PC has too are compared meanwhile
                    const bool compareOnly = full && !(byHash && waiting.Free());
                    uint32_t from = 0; Record candidate; std::string id;
                    if (compareOnly) { if (!byHash || !waiting.TakeHere(id, from, candidate)) break; }
                    else { from = waiting.Peer(); candidate = waiting.Take(); id = candidate.asset.Id(); }
                    try
                    {
                        // Compared with this PC's own definition now, not when the manifest arrived: hashing the files is the slow part
                        Asset local;
                        if (resolver.Find(id, local))
                        {
                            Record own{local, Fingerprint(local), true};
                            if (g_host) { records[id] = own; announce(own, 0, false); if (own.signature != candidate.signature) announce(own, from, true); continue; }
                            if (own.signature == candidate.signature) { candidate.local = true; candidate.mirror = true; records[id] = candidate; continue; }
                        }
                    }
                    catch (const std::exception& e) { if (missing.insert(id + " cmp " + e.what()).second) Event("cannot compare " + id + " with this PC's copy: " + e.what()); continue; }
                    auto current = records.find(id); if (current != records.end() && current->second.signature == candidate.signature) continue;
                    if (compareOnly) { waiting.Put(id, from, candidate, false); continue; }   // it differs: fetched when there is room
                    std::unique_ptr<Download> d(new Download); d->peer = from; d->record = candidate;
                    auto o = offers.find(id);
                    if (o != offers.end() && o->second.peer == d->peer && o->second.signature == d->record.signature) { d->converted = absent(o->second.files); d->offeredConverted = o->second.files; }
                    if (byHash) { startFetch(std::move(d)); continue; }
                    download = std::move(d);
                    try { pump(); }
                    catch (const std::exception& e) { Event("asset install failed: " + (download ? download->record.asset.Id() + ": " : std::string()) + e.what()); download.reset(); }
                }
                // converted files offered for an asset this PC already has
                while (!g_stop && !hold && !download && waiting.empty() && !convertQueue.empty() && underWay() < FetchAssets)
                {
                    std::string id = *convertQueue.begin(); convertQueue.erase(convertQueue.begin());
                    auto o = offers.find(id); auto record = records.find(id);
                    if (o == offers.end() || record == records.end() || record->second.signature != o->second.signature) continue;
                    auto files = absent(o->second.files); if (files.empty()) continue;
                    if (std::any_of(fetching.begin(), fetching.end(), [&](const std::unique_ptr<Download>& d) { return d->convertedOnly && d->record.asset.Id() == id; })) continue;
                    std::unique_ptr<Download> d(new Download); d->peer = o->second.peer; d->record = record->second;
                    d->index = d->Sources(); d->converted = std::move(files); d->convertedOnly = true;
                    if (blobOn && blobPeers.count(d->peer)) { startFetch(std::move(d)); continue; }
                    download = std::move(d);
                    try { pump(); }
                    catch (const std::exception& e) { Note(std::string("converted file install failed: ") + e.what()); download.reset(); }
                }
                if (!g_stop && !shaderWaits.empty()) installShaders();
                // By-hash downloads: stage the ones whose files are all in, for at most half a second per pass
                for (uint64_t since = GetTickCount64(), i = 0; !hold && i < fetching.size() && !g_stop && GetTickCount64() - since < 500;)
                {
                    Download& d = *fetching[i]; bool failed = false, sources = true, converted = true;
                    if (!d.convertedOnly) for (const auto& f : d.record.asset.files)
                    {
                        auto s = blobs::Query(keyOf(f));
                        if (s == blobs::State::None) blobs::Want(keyOf(f), d.peer);   // forgotten by an asset sharing the file
                        if (s == blobs::State::Failed) failed = true; else if (s != blobs::State::Done) sources = false;
                    }
                    for (const auto& f : d.converted) if (blobs::Query(keyOf(f)) == blobs::State::Fetching) converted = false;
                    if (failed)
                    {
                        const std::string id = d.record.asset.Id(); const bool once = !d.convertedOnly && refetched.insert(id + " " + d.record.signature).second;
                        Event("asset transfer failed: " + id + (once ? ", trying again" : "")); forgetFetch(d);
                        if (once) { waiting.Put(id, d.peer, d.record, false); again = true; }
                        fetching.erase(fetching.begin() + i); continue;
                    }
                    if (!sources) { if (converted && !d.previewed && !d.convertedOnly) preview(d); ++i; continue; }
                    if (!d.sourcesAt) d.sourcesAt = GetTickCount64();
                    if (!shaderWaits.empty() && GetTickCount64() - d.sourcesAt < 20000 && shaderWaits.count(materialType(d.record.asset))) { ++i; continue; }
                    // converted files are an extra: a missing one must not cost the asset
                    if (!converted && GetTickCount64() - d.sourcesAt < 8000) { ++i; continue; }
                    auto done = std::move(fetching[i]); fetching.erase(fetching.begin() + i);
                    install(std::move(done)); again = true;   // room for the next pick
                }
                // The streamed GDT holds every asset, so it is written when it is read next or every 2 s, not per asset
                auto commit = [&]() -> bool
                {
                    const uint64_t since = GetTickCount64(); commitAt = since; bool good = false;
                    try { store->Commit(); resolver.Touched(); commitError.clear(); good = true; }
                    catch (const std::exception& e) { if (commitError != e.what()) { commitError = e.what(); Event("asset install failed: " + commitError); } }
                    for (const auto& f : store->Refused()) { records.erase(f.first); if (missing.insert(f.first + " " + f.second).second) Event("asset install failed: " + f.first + ": " + f.second); }
                    // On a map that replaces much of this PC's own a commit takes seconds: a tenth of the time at most
                    commitAt = GetTickCount64(); commitEvery = std::max<uint64_t>(2000, std::min<uint64_t>((commitAt - since) * 10, 60000));
                    return good;
                };
                if (store->Dirty() && (GetTickCount64() - commitAt >= commitEvery || (fetching.empty() && waiting.empty() && !download && commitError.empty()))) commit();
                if (!g_stop && download && download->index >= download->Sources() && GetTickCount64() - download->progressed > 8000)
                {
                    // converted files are an extra: a missing one must not cost the asset
                    Note("converted files for " + download->record.asset.Id() + " did not arrive; Radiant converts the rest here");
                    try { finish(); } catch (const std::exception& e) { Event("asset install failed: " + (download ? download->record.asset.Id() + ": " : std::string()) + e.what()); download.reset(); }
                }
                if (!g_stop && download && GetTickCount64() - download->progressed > 30000)
                { Event("asset transfer timed out: " + download->record.asset.Id()); download.reset(); }
                if (!g_stop && download && GetTickCount64() - download->asked > 3000) ask(true);
                if (GetTickCount64() - progressAt >= 500)
                {
                    // live line for the pane and the `assets` command
                    progressAt = GetTickCount64(); std::string line;
                    if (download)
                    {
                        uint64_t total = download->Total(), done = download->transferred;
                        double secs = std::max(0.001, double(GetTickCount64() - download->started) / 1000.0);
                        char pct[16]; snprintf(pct, sizeof pct, "%.0f%%", total ? 100.0 * double(done) / double(total) : 100.0);
                        line = "receiving " + download->record.asset.Id() + ": " + Size(done) + " of " + Size(total) + " (" + pct + ", " + Size(uint64_t(double(done) / secs)) + "/s)";
                        if (!waiting.empty()) line += ", " + std::to_string(waiting.size()) + " queued";
                    }
                    else if (!fetching.empty())
                    {
                        auto p = blobs::Status();
                        line = "receiving " + (fetching.size() == 1 ? fetching.front()->record.asset.Id() : std::to_string(fetching.size()) + " assets");
                        char pct[16]; snprintf(pct, sizeof pct, "%.0f%%", p.total ? 100.0 * double(p.done) / double(p.total) : 100.0);
                        if (p.total) line += ": " + Size(p.done) + " of " + Size(p.total) + " (" + pct + ", " + Size(p.rate) + "/s" + (p.direct ? ", direct link)" : ")");
                        if (!waiting.empty()) line += ", " + std::to_string(waiting.size()) + " queued";
                    }
                    else if (!sending.empty() && GetTickCount64() - sendingAt < 3000) line = sending;
                    if (!g_host && (download || !fetching.empty() || !waiting.empty() || refresh || refreshing.Running())) g_arriving = GetTickCount64();
                    std::lock_guard<std::mutex> lock(g_mutex); g_progress = line;
                }
                // what the saved maps use: the transitive dependency closure of their names, kept only when the user agrees at session end
                if (summaryWanted && summaryWanted > g_summaryDone)
                {
                    std::set<std::string> keep, missing;
                    for (const auto& saved : savedTexts)
                    {
                        std::set<std::string> ids; std::deque<std::string> todo;
                        for (const auto& record : records) if (saved.tokens.count(record.second.asset.block.name)) todo.push_back(record.first);
                        while (!todo.empty())
                        {
                            auto id = todo.front(); todo.pop_front(); if (!ids.insert(id).second) continue;
                            auto i = records.find(id);
                            if (i == records.end()) { if (!resolver.Exists(id)) missing.insert(id); continue; }
                            for (const auto& d : i->second.asset.dependencies) todo.push_back(d);
                        }
                        for (const auto& id : ids)
                        {
                            if (store->Has(id) && !previewOnly.count(id)) { keep.insert(id); continue; }
                            auto i = records.find(id);
                            if (i != records.end() && !i->second.local && !resolver.Exists(id)) missing.insert(id);   // still on its way
                        }
                    }
                    EndSummary summary; summary.backup = store->Backup().u8string();
                    for (const auto& id : keep) { summary.ids.push_back(id); std::string gdt = store->HiddenIn(id); if (!gdt.empty()) summary.replaces.push_back(id + "  (" + gdt + ")"); }
                    summary.missing.assign(missing.begin(), missing.end());
                    std::lock_guard<std::mutex> lock(g_mutex); g_summary = std::move(summary); g_summaryDone = summaryWanted;
                }
                if (g_stop) break;
                bool connected = net::IsConnected();
                if (connected && !wasConnected) { shaderPeers.clear(); shadersSent.clear(); manifestSent.clear(); convertedSent.clear(); seenCaps.clear(); }   // a new link: tell it everything
                const bool viewer = net::ViewOnly();
                if (wasViewer && !viewer) manifestSent.clear();           // the host dropped what was offered meanwhile
                wasViewer = viewer;
                wasConnected = connected; if (!connected) helloSent = false;
                if (connected && g_dropped && GetTickCount64() - resyncAsked >= 30000)
                {
                    g_dropped = false; resyncAsked = GetTickCount64(); Note("asset messages were dropped (queue full); asking for the manifests again");
                    net::Writer w; w.str(map); w.u8(uint8_t(capBits | 2)); Send(0, net::MSG_ASSET_CAPS, w);
                }
                if (connected && GetTickCount64() - announced > 10000)
                {
                    announced = GetTickCount64();
                    // only new or changed revisions go out, everything again every 15 minutes
                    if (GetTickCount64() - convertedSentReset >= 900000) { shadersSent.clear(); manifestSent.clear(); convertedSent.clear(); convertedSentReset = GetTickCount64(); }
                    { net::Writer w; w.str(map); w.u8(capBits); Send(0, net::MSG_ASSET_CAPS, w); }
                    for (const auto& record : records) if (g_host || (record.second.local && !record.second.mirror)) announce(record.second, 0, false);
                }
                // Refresh once the queue is empty, 4 s after the last asset was staged while files are still on their way,
                // and every 25 s during a long batch so models show up before the last texture
                if (refresh && !refreshSince) refreshSince = GetTickCount64();
                const bool idle = !download && fetching.empty() && waiting.empty();
                if (refresh && !hold && !refreshing.Running() && pace.Ready(GetTickCount64(), g_stalled, idle) && ((!download && fetching.empty() && waiting.empty() && GetTickCount64() >= refreshAt) || GetTickCount64() >= refreshAt + 2500 || GetTickCount64() - refreshSince >= 25000))
                {
                    const uint64_t cost = pace.Cost(GetTickCount64(), g_stalled); if (cost > 2000) Note("a database refresh holds the editor for about " + std::to_string(cost / 1000) + " s, the next one waits " + std::to_string(std::min<uint64_t>(cost * 12, 180000) / 1000) + " s");
                    commit(); refresh = false; refreshSince = 0; pace.Started(GetTickCount64(), g_stalled, g_opened);
                    try { if (!refreshing.Start(root)) Event("no gdtdb.exe; " + std::to_string(store->Count()) + " temporary assets"); }
                    catch (const std::exception& e) { Event(e.what()); }
                }
                if (refreshing.Running())
                {
                    int r = refreshing.Poll();
                    if (r != 0) { resolver.Touched(); pace.Done(GetTickCount64()); }
                    if (r == 1) Event("asset database updated; " + std::to_string(store->Count()) + " temporary assets");
                    else if (r == -1)
                    {
                        Event(refreshing.problem.empty() ? "gdtdb /update failed" : "asset database updated; " + std::to_string(store->Count()) + " temporary assets");
                        if (!refreshing.problem.empty() && refreshing.problem != problemNoted) { problemNoted = refreshing.problem; Note("gdtdb reports: " + problemNoted); }
                    }
                }
            }
            { std::lock_guard<std::mutex> lock(g_mutex); g_progress.clear(); }
            const uint64_t ended = GetTickCount64(); hashes.Save();
            if (refreshing.Running() && refreshing.Wait(30000) == 0) Event("gdtdb /update still running at session end; waiting no longer");
            std::set<std::string> keep; { std::lock_guard<std::mutex> lock(g_mutex); keep.swap(g_keep); }
            if (!keep.empty())
            {
                std::set<std::string> kept;   // a saved material keeps its shader
                for (const auto& id : keep) { auto i = records.find(id); if (i == records.end()) continue; auto f = shaderFiles.find(materialType(i->second.asset)); if (f != shaderFiles.end()) kept.insert(f->second.begin(), f->second.end()); }
                try { store->Save(keep); store->KeepShaders(kept); refresh = true; Event("saved " + std::to_string(keep.size()) + " streamed asset(s) to " + SavedGdt); }
                catch (const std::exception& e) { Event(std::string("could not save the streamed assets (") + e.what() + "); nothing was changed, they stay in __streamed_assets until the next session start removes them"); throw; }
            }
            const uint64_t waited = GetTickCount64(); const size_t count = store->Count(); bool cleanup = count != 0; std::string finished = store->Finish(); const uint64_t restored = GetTickCount64();
            if (!finished.empty()) Event(finished);
            if (refresh || cleanup) RefreshDatabase(root);
            if (GetTickCount64() - ended > 3000) Note("ending took " + std::to_string((GetTickCount64() - ended) / 1000) + " s for " + std::to_string(count) + " asset(s): " + std::to_string((waited - ended) / 1000) + " s for a running database refresh, " + std::to_string((restored - waited) / 1000) + " s to put everything back, the rest for the last refresh");
            Event("asset session ended; unsaved streamed assets removed");
            g_settled = true;
            while (g_closing) Sleep(50);   // the process ends: freeing gigabytes here would only slow Radiant's own exit down
        }
        catch (const std::exception& e) { Event(std::string("asset streaming stopped: ") + e.what() + "; backups: " + backup.u8string()); }
        catch (...) { Event("asset streaming stopped after an unexpected error; recovery files retained"); }
        g_settled = true; g_running = false;
    }
    void CleanUpRun(const fs::path& root, const fs::path& backup)
    {
        try
        {
            Store store(root, backup);   // recovers, throws while another editor has a session
            if (store.Recovered().empty()) return;
            Event(store.Recovered());
            store.Finish();
            Refresh refresh; if (!refresh.Start(root)) return;
            while (!g_stop && refresh.Running() && refresh.Poll() == 0) Sleep(50);   // a session that starts meanwhile does not wait, gdtdb goes on alone
            if (!g_stop) Event("asset database updated after an interrupted session");
        }
        catch (const std::exception& e) { Note(std::string("nothing cleaned up: ") + e.what()); }
    }
    std::wstring Wide(const std::string& text)
    {
        std::wstring w(text.size() + 1, L'\0'); int n = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &w[0], int(w.size()));
        w.resize(n > 0 ? size_t(n - 1) : 0); return w;
    }
    // "40 images, 35 materials, 23 models" from ids like "image:name"
    std::string CountByType(const std::vector<std::string>& ids)
    {
        std::map<std::string, size_t> n; for (const auto& id : ids) n[id.substr(0, id.find(':'))]++;
        std::string out;
        for (const auto& t : n)
        {
            const bool one = t.second == 1;
            std::string name = t.first == "xmodel" ? "model" : t.first == "light" ? "light cookie" : t.first;
            if (t.first == "ssi") name = one ? "sky" : "skies"; else if (t.first != "fog" && !one) name += "s";
            out += (out.empty() ? "" : ", ") + std::to_string(t.second) + " " + name;
        }
        return out;
    }
    // Every list in full, for the dialog's link. Empty when it cannot be written
    fs::path WriteEndList(const EndSummary& s, const std::string& reason, const std::string& saveTo)
    {
        try
        {
            fs::path file = fs::path(s.backup).parent_path().parent_path() / L"session_end_assets.txt";
            std::string t = "Team Create session over (" + reason + ")\r\n\r\nStreamed assets the saved map uses (" + std::to_string(s.ids.size()) + "), saved to " + saveTo + " on Yes:\r\n";
            for (const auto& x : s.ids) t += "  " + x + "\r\n";
            if (!s.replaces.empty())
            {
                t += "\r\nSame name as an asset you already have (" + std::to_string(s.replaces.size()) + "): saving takes yours out of its GDT, a copy is in " + s.backup + "\r\n";
                for (const auto& x : s.replaces) t += "  " + x + "\r\n";
            }
            if (!s.missing.empty())
            {
                t += "\r\nUsed by the map but never arrived, cannot be saved (" + std::to_string(s.missing.size()) + "):\r\n";
                for (const auto& x : s.missing) t += "  " + x + "\r\n";
            }
            fs::create_directories(file.parent_path()); Write(file, t); return file;
        }
        catch (...) { return {}; }
    }
    HRESULT CALLBACK EndDialogProc(HWND, UINT note, WPARAM, LPARAM lParam, LONG_PTR data)
    {
        if (note == TDN_HYPERLINK_CLICKED && data) ShellExecuteW(nullptr, L"open", reinterpret_cast<const wchar_t*>(data), nullptr, nullptr, SW_SHOWNORMAL);
        (void)lParam; return S_OK;
    }
    // IDYES keep, IDNO discard. A task dialog under this DLL's Common Controls 6 context (see pane.cpp ShowNotice), a message box without it
    int AskKeep(const EndSummary& s, const std::string& reason, const std::string& saveTo)
    {
        fs::path list = WriteEndList(s, reason, saveTo); std::wstring listPath = list.wstring();
        std::string why = reason; if (!why.empty()) why[0] = char(tolower(static_cast<unsigned char>(why[0])));
        std::string body = "The session is over (" + why + ").\n\nThe map you saved uses " + std::to_string(s.ids.size()) + " streamed asset(s): " + CountByType(s.ids) + ".";
        if (!s.replaces.empty()) body += "\n\n" + std::to_string(s.replaces.size()) + " have the same name as an asset you already have. Saving replaces yours (a backup is kept).";
        if (!s.missing.empty()) body += "\n\n" + std::to_string(s.missing.size()) + " never arrived and cannot be saved.";
        std::wstring content = Wide(body) + (listPath.empty() ? L"" : L"\n\n<a href=\"list\">Show every asset</a>");
        std::wstring instruction = L"Keep the " + std::to_wstring(s.ids.size()) + L" streamed asset(s) your map uses?";
        std::wstring keep = L"Save them\nInto " + Wide(saveTo) + L", with their own GDT";
        std::wstring drop = L"Discard them\nThe saved map then refers to assets this PC does not have";
        HWND owner = mt::MainWindow(); int answer = 0; HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(&AskKeep), &self);
        ACTCTXW ctx = { sizeof ctx }; ctx.dwFlags = ACTCTX_FLAG_HMODULE_VALID | ACTCTX_FLAG_RESOURCE_NAME_VALID; ctx.hModule = self; ctx.lpResourceName = MAKEINTRESOURCEW(2);
        HANDLE act = self ? CreateActCtxW(&ctx) : INVALID_HANDLE_VALUE; ULONG_PTR cookie = 0;
        const bool activated = act != INVALID_HANDLE_VALUE && ActivateActCtx(act, &cookie);   // an exe with its own manifest needs none
        {
            TASKDIALOG_BUTTON buttons[] = { { IDYES, keep.c_str() }, { IDNO, drop.c_str() } };
            TASKDIALOGCONFIG td = { sizeof td };
            td.hwndParent = owner; td.dwFlags = TDF_USE_COMMAND_LINKS | TDF_ENABLE_HYPERLINKS | TDF_POSITION_RELATIVE_TO_WINDOW;
            td.pszWindowTitle = L"Team Create"; td.pszMainIcon = s.replaces.empty() ? TD_INFORMATION_ICON : TD_WARNING_ICON;
            td.pszMainInstruction = instruction.c_str(); td.pszContent = content.c_str();
            td.pButtons = buttons; td.cButtons = 2; td.nDefaultButton = IDYES;
            td.pfCallback = EndDialogProc; td.lpCallbackData = reinterpret_cast<LONG_PTR>(listPath.empty() ? nullptr : listPath.c_str());
            if (FAILED(TaskDialogIndirect(&td, &answer, nullptr, nullptr))) answer = 0;
            if (activated) DeactivateActCtx(0, cookie);
        }
        if (act != INVALID_HANDLE_VALUE) ReleaseActCtx(act);
        if (answer == IDYES || answer == IDNO) return answer;
        std::string text = body + "\n\nYes: save them into " + saveTo + ".\nNo: discard them; the saved map then refers to assets this PC does not have.";
        if (!listPath.empty()) text += "\n\nEvery asset: " + list.u8string();
        return MessageBoxW(owner, Wide(text).c_str(), (L"Team Create: " + instruction).c_str(), MB_YESNO | (s.replaces.empty() ? MB_ICONQUESTION : MB_ICONWARNING) | MB_SETFOREGROUND);
    }
}
namespace
{
    void DropEarly(int next) { std::lock_guard<std::mutex> lock(g_mutex); g_startNext = next; g_early.clear(); g_earlyBytes = 0; }
    fs::path NewBackupFolder(const wchar_t* local)
    {
        SYSTEMTIME t; GetLocalTime(&t); wchar_t stamp[96];
        swprintf_s(stamp, L"%04u%02u%02u-%02u%02u%02u-%u-%llu", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, GetCurrentProcessId(), GetTickCount64());
        return fs::path(local) / L"RadiantPlugins/TeamCreate/asset_backups" / stamp;
    }
}
namespace assets
{
    void CleanUp()
    {
        if (g_running || g_worker.thread.joinable() || !rp::host->RadiantRoot) return;
        fs::path root(rp::host->RadiantRoot(rp::self)); std::error_code ec;
        if (root.empty() || !fs::exists(root / L"__streamed_assets/recovery.txt", ec)) return;
        wchar_t local[32768] = {}; DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
        if (!n || n >= 32768) return;
        g_stop = false;
        try { g_worker.thread = std::thread([root, backup = NewBackupFolder(local)]() noexcept { try { CleanUpRun(root, backup); } catch (...) {} }); }
        catch (...) {}
    }
    void TrimStore()
    {
        wchar_t local[32768] = {}; DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
        if (n && n < 32768) try { TrimCache(fs::path(local) / L"RadiantPlugins/TeamCreate/asset_cache", CacheMax); } catch (...) {}
    }
    void Start(bool host)
    {
        if (g_running && g_stop) { DropEarly(host ? 1 : 0); return; }   // Tick starts it
        Stop(); if (!rp::host->RadiantRoot) return;
        fs::path root(rp::host->RadiantRoot(rp::self)); if (root.empty()) return;
        wchar_t local[32768] = {}; DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, 32768);
        if (!n || n >= 32768) { Event("asset streaming unavailable: LOCALAPPDATA missing"); return; }
        fs::path backup = NewBackupFolder(local);
        fs::path cache = fs::path(local) / L"RadiantPlugins/TeamCreate/asset_cache";
        wchar_t override[32768] = {}; DWORD m = GetEnvironmentVariableW(L"RTC_ASSET_CACHE", override, 32768);
        if (m < 32768 && (m || GetLastError() != ERROR_ENVVAR_NOT_FOUND)) cache = m ? fs::path(override) : fs::path();   // set empty: no cache
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            g_messages.clear(); g_saves.clear(); g_queueBytes = g_earlyBytes; g_messages.swap(g_early); g_earlyBytes = 0; g_startNext = -1;
            g_map.clear(); g_text.clear(); g_hold = false; g_keep.clear(); g_summaryWanted = g_summaryDone = g_endAsked = 0;
            g_host = host; g_arriving = 0; g_stop = g_leaving = g_settled = false; g_running = true; g_lastSnapshot = 0; g_streamed = 0;
        }
        try
        {
            g_worker.thread = std::thread([root, backup, cache]() noexcept
            {
                try { Run(root, backup, cache); }
                catch (...) { g_running = false; OutputDebugStringA("TeamCreate asset worker failed while reporting an error; recovery files retained\n"); }
            });
        }
        catch (...) { g_running = false; Event("could not start asset worker"); }
    }
    void SetClosing(bool on) { g_closing = on; }
    void Stop()
    {
        if (g_closing && g_settled && g_running && g_worker.thread.joinable()) { g_worker.thread.detach(); return; }   // it sleeps until the process ends
        g_stop = g_leaving = true; g_wake.notify_all(); if (g_worker.thread.joinable()) g_worker.thread.join(); g_running = false;
        std::lock_guard<std::mutex> lock(g_mutex); g_progress.clear();
    }
    void FinishNow()
    {
        if (!g_running || !g_stop) return;
        // Not joined: freeing a big session's memory takes long and the process ends anyway
        g_leaving = true; g_wake.notify_all();
        if (g_waitNotice && !g_settled) g_waitNotice(true);
        while (g_running && !g_settled) Sleep(20);
        if (g_waitNotice) g_waitNotice(false);
    }
    void EndSession(const char* why, bool leaving)
    {
        if (g_running && g_stop && leaving) FinishNow();
        if (!g_running || g_stop || g_ending) return;
        g_ending = true;
        uint64_t want;
        { std::lock_guard<std::mutex> lock(g_mutex); want = ++g_summaryWanted; }
        g_wake.notify_all();
        // the worker answers within one pass (100 ms) unless it is writing a big file
        bool answered = false; uint64_t start = GetTickCount64();
        while (g_running && GetTickCount64() - start < 15000) { { std::lock_guard<std::mutex> lock(g_mutex); answered = g_summaryDone >= want; } if (answered) break; Sleep(20); }
        EndSummary s; { std::lock_guard<std::mutex> lock(g_mutex); s = g_summary; }
        if (!answered) Note("no answer from the asset worker within 15 s; streamed assets are not saved");
        else if (s.ids.empty()) Note(std::string("session over (") + why + "): no saved map uses a streamed asset");
        else
        {
            std::string root = rp::host->RadiantRoot ? fs::path(rp::host->RadiantRoot(rp::self)).u8string() : std::string();
            std::string reason = why; while (!reason.empty() && reason.back() == '.') reason.pop_back();
            int r = g_endAnswer >= 0 ? (g_endAnswer ? IDYES : IDNO) : AskKeep(s, reason, root + "\\" + SavedFolder + "\\");
            if (r == IDYES) { std::lock_guard<std::mutex> lock(g_mutex); g_keep.insert(s.ids.begin(), s.ids.end()); }
            Note(std::string("session over (") + why + "): " + std::to_string(s.ids.size()) + " streamed asset(s) used by the saved map " + (r == IDYES ? "kept" : "discarded by the user"));
        }
        // the worker saves, cleans up and updates the asset database by itself, seconds during which the editor must not stand still
        g_stop = true; g_wake.notify_all();
        g_ending = false; g_endAsked = 0;
        if (leaving) FinishNow();
    }
    void Tick()
    {
        if (g_startNext >= 0 && !g_running)
        {
            const bool host = g_startNext == 1;
            if (presence::IsActive()) Start(host);
            if (!g_running) DropEarly(-1);
        }
        static uint64_t ticked = 0;
        const uint64_t tick = GetTickCount64(), gap = ticked ? tick - ticked : 0; ticked = tick;
        static bool held = false;   // the map was opening, that stall is no refresh's
        if (gap > 500) (held ? g_opened : g_stalled) += gap;
        { std::lock_guard<std::mutex> lock(g_mutex); held = g_hold; }
        if (!g_running || g_stop || g_ending) return;
        if (!presence::IsActive() && !presence::OnTempMap())
        {
            // a worker busy with a big file answers late: come back then instead of waiting here
            bool answered;
            {
                std::lock_guard<std::mutex> lock(g_mutex);
                if (!g_endAsked) { g_endAsked = ++g_summaryWanted; g_endSince = GetTickCount64(); }
                answered = g_summaryDone >= g_endAsked;
            }
            g_wake.notify_all();
            if (answered || GetTickCount64() - g_endSince > 15000) EndSession(presence::EndReason().empty() ? "stopped" : presence::EndReason().c_str());
            return;
        }
        g_endAsked = 0;
        // on its way to the host's map: its files are asked for already, by the worker while Radiant loads
        const std::string opening = presence::OpeningHostMap();
        if (!opening.empty() || mapsync::Blocked())
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (!opening.empty() && (!g_hold || g_map != opening)) { g_map = opening; g_text.clear(); g_hold = true; g_wake.notify_all(); }
            else if (opening.empty() && g_hold) { g_map.clear(); g_hold = false; }
            g_lastSnapshot = 0;
            return;
        }
        if (GetTickCount64() - g_lastSnapshot < 2000) return;
        g_lastSnapshot = GetTickCount64(); std::string text = mapsync::AssetText(), map = mapsync::RootKey();
        { std::lock_guard<std::mutex> lock(g_mutex); g_text = std::move(text); g_map = std::move(map); g_hold = false; }
    }
    void OnMessage(const net::Message& message)
    {
        if (message.payload.size() > 2 * 1024 * 1024) return;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_startNext >= 0)
        {
            if (g_earlyBytes + message.payload.size() > InboxBytes || g_early.size() >= InboxMessages) { g_dropped = true; return; }
            g_earlyBytes += message.payload.size(); g_early.push_back(message); return;
        }
        if (!g_running || g_stop) return;
        if (g_queueBytes + message.payload.size() > InboxBytes || g_messages.size() >= InboxMessages) { g_dropped = true; return; }
        g_queueBytes += message.payload.size(); g_messages.push_back(message); g_wake.notify_all();
    }
    void OnSaved(const std::wstring& path)
    {
        if (!g_running || g_stop || path.empty()) return;
        try
        {
            Saved save{path, Read(fs::path(path), 64 * 1024 * 1024)};
            { std::lock_guard<std::mutex> lock(g_mutex); if (g_saves.size() < 32) g_saves.push_back(std::move(save)); }
            g_wake.notify_all();
        }
        catch (const std::exception& e) { Event(std::string("could not capture saved map's assets: ") + e.what()); }
    }
    std::string Status() { std::lock_guard<std::mutex> lock(g_mutex); return g_progress.empty() ? g_status : g_progress; }
    void SetSendConverted(bool on) { g_sendConverted = on; }
    void SetBackupRetention(unsigned days, unsigned keep) { g_backupDays = days; g_backupKeep = keep; }
    void SetEndAnswer(int answer) { g_endAnswer = answer; }
    void SetWaitNotice(void (*show)(bool)) { g_waitNotice = show; }
    void SetEditNotice(void (*show)(const std::string&, bool)) { g_editNotice = show; }
    bool Finishing() { return g_running && g_stop; }
    bool HasStreamed() { return g_running && !g_stop && g_streamed > 0; }
    std::string MissingNote()
    {
        const uint64_t last = g_arriving;
        return g_running && !g_stop && last && GetTickCount64() - last < 6000 ? "Parts of the map can look missing until all assets are here." : "";
    }
    std::string HudLine()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_progress.empty()) return g_progress;
        return g_running && GetTickCount64() - g_statusTick < 10000 ? g_status : std::string();
    }
}
