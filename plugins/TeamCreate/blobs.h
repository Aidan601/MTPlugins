// File transfer by content: a file is asked for by hash and size and lands in the store folder as <hash>-<size>.
// Pieces travel on a direct link to the host when one can be made, else on the session.
#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
namespace net { struct Message; }

namespace blobs
{
    struct Key { std::string hash; uint32_t size = 0; };
    enum class State { None, Fetching, Done, Failed };
    struct Detail { unsigned packed = 0, direct = 0; bool stored = false; };   // pieces that came compressed, over the direct link, file was here already
    struct Progress { uint64_t done = 0, total = 0, rate = 0; size_t files = 0; bool direct = false; };

    bool Start(const std::filesystem::path& store, bool host);    // session start, false = no store folder
    void Stop();                                                  // session end, joins the threads
    bool Running();
    std::string Name(const Key& k);                               // file name in the store, empty for an invalid key
    void Provide(const Key& k, const std::filesystem::path& file);   // requests for the key are answered from that file
    // Fetch into the store from that peer, a file already there is Done. first = ahead of the files asked for before
    void Want(const Key& k, uint32_t peer, bool first = false);
    State Query(const Key& k, Detail* detail = nullptr);
    void Forget(const Key& k);                                    // drops a finished or failed fetch, a running one is cancelled
    void Clear();                                                 // every fetch
    Progress Status();
    void OnMessage(const net::Message& m);                        // network thread: MSG_BLOB_*, MSG_DIRECT_OFFER
}
