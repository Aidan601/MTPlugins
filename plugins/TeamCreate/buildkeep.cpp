#include "buildkeep.h"
#include <fstream>

namespace
{
    namespace fs = std::filesystem;
    constexpr char kMark[] = "teamcreate_host.txt";

    // Size and write time of the map's fast file: another one means the map was linked here
    std::string StampOf(const fs::path& ff)
    {
        std::error_code ec;
        const auto size = fs::file_size(ff, ec); if (ec) return {};
        const auto time = fs::last_write_time(ff, ec); if (ec) return {};
        return std::to_string(size) + " " + std::to_string(time.time_since_epoch().count());
    }
    std::string Stamp(const fs::path& dir, const std::string& map) { return StampOf(dir / fs::u8path(map + ".ff")); }
    bool Marked(const fs::path& dir, const std::string& map)
    {
        const std::string now = Stamp(dir, map); std::ifstream f(dir / kMark); std::string line;
        while (!now.empty() && std::getline(f, line)) if (line == now) return true;
        return false;
    }
    std::string Move(const fs::path& from, const fs::path& to)
    {
        std::error_code ec; fs::rename(from, to, ec);
        return ec ? "cannot rename " + from.filename().u8string() + " to " + to.filename().u8string() + " (error " + std::to_string(ec.value()) + ")" : std::string();
    }
    bool There(const fs::path& p) { std::error_code ec; return fs::exists(p, ec); }
}

namespace buildkeep
{
    bool IsMine(const fs::path& d, const std::string& map) { return !Stamp(d / "zone", map).empty() && !Marked(d / "zone", map); }
    bool Waiting(const fs::path& d) { return There(d / "zone_mine"); }
    fs::path FetchDir(const fs::path& d, const std::string& map) { return IsMine(d, map) ? d / "zone_host" : d / "zone"; }
    void Mark(const fs::path& dir, const std::string& map) { const std::string s = Stamp(dir, map); if (!s.empty()) std::ofstream(dir / kMark, std::ios::trunc) << s << "\n"; }

    void MarkNext(const fs::path& dir, const std::string& map, const fs::path& ff)
    {
        const std::string next = StampOf(ff), now = Marked(dir, map) ? Stamp(dir, map) + "\n" : std::string();
        if (!next.empty()) std::ofstream(dir / kMark, std::ios::trunc) << now << next << "\n";
    }

    std::string UseHosts(const fs::path& d, const std::string& map)
    {
        if (!IsMine(d, map)) return {};
        if (!Marked(d / "zone_host", map)) return "the host's build is not complete";
        if (Waiting(d)) return "an older build of yours is still in zone_mine: move that folder away first";
        std::string why = Move(d / "zone", d / "zone_mine"); if (!why.empty()) return why;
        why = Move(d / "zone_host", d / "zone");
        if (!why.empty()) Move(d / "zone_mine", d / "zone");
        return why;
    }
    std::string PutBack(const fs::path& d, const std::string& map)
    {
        if (!Waiting(d)) return {};
        if (There(d / "zone"))
        {
            if (IsMine(d, map)) return "zone holds a newer build of yours, the older one stays in zone_mine";
            if (There(d / "zone_host")) return "zone_host is in the way";
            const std::string why = Move(d / "zone", d / "zone_host"); if (!why.empty()) return why;
        }
        const std::string why = Move(d / "zone_mine", d / "zone");
        if (!why.empty() && !There(d / "zone")) Move(d / "zone_host", d / "zone");
        return why;
    }
    std::vector<std::string> Pending(const fs::path& usermaps)
    {
        std::vector<std::string> out; std::error_code ec;
        for (fs::directory_iterator it(usermaps, ec), end; !ec && it != end; it.increment(ec)) if (Waiting(it->path())) out.push_back(it->path().filename().u8string());
        return out;
    }
    void DropOthers(const fs::path& usermaps, const std::string& map)
    {
        std::error_code ec; const fs::path keep = usermaps / fs::u8path(map);
        for (fs::directory_iterator it(usermaps, ec), end; !ec && it != end; it.increment(ec))
        {
            std::error_code e2; const fs::path other = it->path() / "zone_host";
            // Only what a finished fetch marked: a folder of that name from anyone else stays
            if (!fs::equivalent(it->path(), keep, e2) && Marked(other, it->path().filename().u8string())) fs::remove_all(other, e2);
        }
    }
}
