#include <windows.h>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include "prefabscan.h"
#include "prefabs.h"

namespace
{
    struct Stamp { uint64_t time = 0, size = 0; bool operator==(const Stamp& o) const { return time == o.time && size == o.size; } };
    struct Entry { Stamp stamp; prefabscan::Info info; bool ok = false; };

    std::mutex                   g_mutex;            // guards everything below except g_worker
    std::condition_variable      g_wake;
    std::map<std::wstring, Entry> g_known;
    std::deque<std::wstring>     g_queue;
    std::set<std::wstring>       g_queued;
    bool                         g_stop = false;
    std::thread*                 g_worker = nullptr; // on the heap: never destroyed at process exit

    bool StampOf(const std::wstring& path, Stamp& s)
    {
        WIN32_FILE_ATTRIBUTE_DATA d;
        if (path.empty() || !GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d) || (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) return false;
        s.time = (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime;
        s.size = (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
        return true;
    }

    void Work()
    {
        for (;;)
        {
            std::wstring path;
            {
                std::unique_lock<std::mutex> lock(g_mutex);
                g_wake.wait(lock, [] { return g_stop || !g_queue.empty(); });
                if (g_stop) return;
                path = g_queue.front(); g_queue.pop_front();
            }
            Entry e;
            try
            {
                std::string text; mapmodel::Model m; bool read = false;
                for (int i = 0; i < 3 && !read; ++i) { if (i) Sleep(200); read = StampOf(path, e.stamp) && prefabs::ReadBytes(path, text); }   // a program may be writing it
                if (read && mapmodel::ParseMap(text, m)) { e.info = prefabscan::Of(m); e.ok = true; }
            }
            catch (...) { e.ok = false; }
            std::lock_guard<std::mutex> lock(g_mutex);
            g_known[path] = std::move(e); g_queued.erase(path);
        }
    }
}

namespace prefabscan
{
    std::vector<std::string> RefsOf(const mapmodel::Model& m)
    {
        std::set<std::string> all;
        for (const auto& e : m.entities) if (e.classname != "worldspawn") for (auto& k : prefabs::Refs(e.header)) all.insert(std::move(k));
        return std::vector<std::string>(all.begin(), all.end());
    }

    Info Of(const mapmodel::Model& m)
    {
        Info i; const syncrepair::Digest d = syncrepair::MakeDigest(syncrepair::BuildIndex(m, prefabs::Delocalize));
        i.objects = d.objects; i.hash = syncrepair::Fold(d); i.refs = RefsOf(m);
        for (const auto& e : m.entities) { i.nameless |= e.guid.empty() && e.classname != "worldspawn"; for (const auto& b : e.brushes) i.nameless |= b.guid.empty(); }
        return i;
    }

    State Look(const std::wstring& path, Info& out)
    {
        Stamp now;
        if (!StampOf(path, now)) return State::Missing;
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_known.find(path);
        if (it != g_known.end() && it->second.stamp == now)
        {
            if (it->second.ok) out = it->second.info; else { out = Info(); out.nameless = true; }   // unreadable: nothing to compare
            return State::Ready;
        }
        if (g_queued.insert(path).second) { g_queue.push_back(path); g_wake.notify_one(); }
        if (!g_worker) { g_stop = false; g_worker = new std::thread(Work); }
        return State::Pending;
    }

    void Stop()
    {
        { std::lock_guard<std::mutex> lock(g_mutex); g_stop = true; g_queue.clear(); g_queued.clear(); }
        g_wake.notify_all();
        if (g_worker) { g_worker->join(); delete g_worker; g_worker = nullptr; }
        std::lock_guard<std::mutex> lock(g_mutex);
        g_known.clear(); g_queued.clear();
    }
}
