#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>
#include "mapmodel.h"
#include "net.h"

// Keeps the copies of one map equal: merging a peer's op, comparing with the host by hash, fetching what differs, and joining
// with unshared edits. No Radiant calls, tools/synctest.cpp runs this file as is.
namespace syncrepair
{
    using TextFn = std::function<std::string(const std::string&)>;

    // ---- merge ----
    struct MergeContext
    {
        std::set<std::string>* worldGuids = nullptr;   // GUIDs peers use for their worldspawn
        TextFn                 localize;               // wire text -> this PC's text
        bool                   worldKeysChanged = false;
    };
    // Applies one remote op to a model, false when nothing changed. `touched` gets the GUIDs to rebuild
    bool Merge(mapmodel::Model& m, uint16_t type, const std::vector<uint8_t>& payload, std::set<std::string>& touched, MergeContext& cx);

    // ---- hashes ----
    // Keys: "e<guid>" an entity's key/values, "b<guid>" a brush with its owner, "w" worldspawn's key/values (three-way merge only)
    struct Object { const mapmodel::Entity* entity = nullptr; const mapmodel::Brush* brush = nullptr; uint64_t hash = 0; };
    using Index = std::unordered_map<std::string, Object>;
    uint64_t EntityHash(const mapmodel::Entity& e, const TextFn& wire);
    uint64_t BrushHash(const mapmodel::Entity& owner, const mapmodel::Brush& b);
    Index    BuildIndex(const mapmodel::Model& m, const TextFn& wire, bool withWorld = false);

    constexpr size_t kBuckets = 256;
    struct Digest { uint32_t objects = 0; std::array<uint64_t, kBuckets> sum{}; };
    Digest MakeDigest(const Index& ix);
    uint64_t Fold(const Digest& d);                    // the whole digest as one number

    // ---- check and repair (payloads of MSG_SYNC_DIGEST, MSG_SYNC_QUERY, MSG_SYNC_REPAIR) ----
    std::vector<uint8_t> WriteDigest(const std::string& scope, const Digest& d);
    bool                 ReadDigest(const std::vector<uint8_t>& payload, std::string& scope, Digest& d);
    // Client: what it holds in the differing buckets, empty = equal
    std::vector<uint8_t> WriteQuery(const std::string& scope, const Index& mine, const Digest& host);
    // Host: the objects that differ, empty = none
    std::vector<uint8_t> AnswerQuery(const std::vector<uint8_t>& query, const std::string& scope, const mapmodel::Model& m, const TextFn& wire);
    struct RepairItem
    {
        uint16_t             type = 0;                 // MSG_ENTITY_UPSERT, MSG_BRUSH_UPSERT, or 0 = the host lacks this object
        std::string          key;
        uint64_t             hash = 0;                 // the host's
        std::vector<uint8_t> payload;                  // of the op
    };
    bool ReadRepair(const std::vector<uint8_t>& payload, std::string& scope, std::string& worldGuid, std::vector<RepairItem>& items);

    // Client: everything it holds, for a host whose digest it only knows folded
    std::vector<uint8_t> WriteFullQuery(const std::string& scope, const Index& mine);

    // The prefab files of the host's map (payload of MSG_SYNC_PREFABS)
    struct PrefabRow { std::string key; uint32_t objects = 0; uint64_t hash = 0; uint8_t flags = 0; };
    constexpr uint8_t kPrefabMissing = 1, kPrefabNameless = 2;   // the host lacks the file, or it holds objects without a GUID
    std::vector<uint8_t> WritePrefabList(const std::string& scope, const std::vector<PrefabRow>& rows);
    bool                 ReadPrefabList(const std::vector<uint8_t>& payload, std::string& scope, std::vector<PrefabRow>& rows);

    // The same object repaired over and over means the two PCs write it differently: give up after a few rounds
    struct TryLimit
    {
        bool Allow(const std::string& key, uint64_t hash);
        void Forget(const std::string& key) { tries.erase(key); }
        void Clear() { tries.clear(); }
        std::unordered_map<std::string, std::pair<uint64_t, int>> tries;
    };

    // ---- join ----
    // Hashes an object had before edits that may not have reached the host
    using Earlier = std::unordered_map<std::string, std::set<uint64_t>>;
    // This PC's edits of the shared map: what is newer than an open query, and what a lost connection may have swallowed
    class SentLog
    {
    public:
        void     Reset(const Index& ix);                                        // the host's state at a join, before what this PC keeps is sent
        void     Clear() { last.clear(); recent.clear(); touched.clear(); }
        void     Local(const std::string& key, uint64_t hash, uint64_t now);    // sent, hash 0 = deleted
        void     Remote(const std::string& key, uint64_t hash) { if (hash) last[key] = hash; else last.erase(key); }
        bool     TouchedSince(const std::string& key, uint64_t tick) const;
        Earlier  Unconfirmed(uint64_t since) const;
    private:
        std::unordered_map<std::string, uint64_t> last, touched;
        std::unordered_map<std::string, std::vector<std::pair<uint64_t, uint64_t>>> recent;   // key -> { tick, hash before }
        uint64_t pruned = 0;
    };
    struct JoinResult
    {
        mapmodel::Model          merged;
        std::vector<std::string> send;                 // kept from this PC, the host needs them (absent from `merged` = deleted)
        std::vector<std::string> lost;                 // changed on both sides, the host's copy was taken
    };
    // `base` = what both sides last shared (or the file on disk), `local` = this PC now, `host` = the host's full map.
    JoinResult Join(const mapmodel::Model& base, const mapmodel::Model& local, const mapmodel::Model& host, const Earlier& earlier, const TextFn& wire);
}
