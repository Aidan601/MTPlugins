#pragma once
#include <filesystem>
#include <string>
#include <vector>

// Keeps this PC's own build of a map apart from the host's build of the same name.
// Under usermaps\<map>: zone (what BO3 runs), zone_mine (the own build, set aside), zone_host (the host's, waiting). Only whole folders are renamed.
namespace buildkeep
{
    namespace fs = std::filesystem;

    bool IsMine(const fs::path& mapDir, const std::string& map);      // zone holds a build that is not the host's
    bool Waiting(const fs::path& mapDir);                             // the own build is set aside
    fs::path FetchDir(const fs::path& mapDir, const std::string& map);   // where the host's files go: never into an own build
    void Mark(const fs::path& dir, const std::string& map);           // these files are the host's, until the map is linked here
    void MarkNext(const fs::path& dir, const std::string& map, const fs::path& ff);   // before ff is renamed to the map's fast file
    // Empty = done, else why not. Nothing is lost on a failure
    std::string UseHosts(const fs::path& mapDir, const std::string& map);
    std::string PutBack(const fs::path& mapDir, const std::string& map);
    std::vector<std::string> Pending(const fs::path& usermaps);       // maps whose own build is set aside
    void DropOthers(const fs::path& usermaps, const std::string& map);   // one waiting host build is kept, for this map
}
