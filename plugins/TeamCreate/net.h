#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <functional>

// Team Create transport: TCP, star topology. One Radiant hosts (listens), the others connect by IP, the host relays every client message to the other clients.
// Wire frame:  u32 payloadLength | u16 type | u32 fromPeer | payload (the host fills in fromPeer, clients send 0, peer 1 is always the host).
namespace net
{
    enum MsgType : uint16_t
    {
        // The trailing u32 color (ARGB, 0 = automatic) on HELLO, WELCOME and PEER_JOINED reads as 0 when missing.
        // `version` is the sender's Team Create version, empty from a peer that does not send it.
        // `map` is the scope key of the sender's root map ("zm/zm_escape.map", see mapsync, empty = none loaded).
        MSG_HELLO        = 1,   // client -> host: u16 protocol, str name, str map, u32 color, str version
        MSG_WELCOME      = 2,   // host -> client: u32 yourPeerId, str hostName, str map, u32 hostColor, str version
        MSG_PEER_JOINED  = 3,   // host -> all:    u32 peerId, str name, u32 color, str map, str version
        MSG_PEER_LEFT    = 4,   // host -> all:    u32 peerId
        MSG_BYE          = 5,   // host -> all:    (empty) the host ended the session, clients stop instead of reconnecting
        MSG_AUTH         = 6,   // host -> client: blob salt, blob nonce (the session has a password), sent in place of the welcome
        MSG_AUTH_REPLY   = 7,   // client -> host: blob proof (HMAC-SHA256 of the nonce, keyed with PBKDF2 of password and salt)
        MSG_REJECT       = 8,   // host -> client: u8 Refusal, u16 the host's protocol, str the host's version
        MSG_PACKED       = 9,   // either way: u32 raw size, blob XPRESS-Huffman of whole frames in a row. Only to a peer that sent its version
        MSG_CAMERA       = 10,  // any -> all:     f32 origin[3], f32 angles[3]
        MSG_SELECTION    = 11,  // any -> all:     u16 count, str guid...
        MSG_CHAT         = 12,  // any -> all:     str text
        MSG_PEER_COLOR   = 13,  // any -> all:     u32 color (0 = automatic)
        MSG_MAP_INFO     = 14,  // any -> all:     str map (the sender's root map changed)
        MSG_MAP_REQUEST  = 15,  // client -> host: str map (client has no copy: the host answers with MSG_FULL_SYNC)
        // Prefab mirror (prefabs.cpp)
        MSG_INVENTORY_REQUEST = 16,  // client -> host: str map
        MSG_INVENTORY         = 17,  // host -> client: str map, u16 count, { str key, u32 size, str hashHex, u8 missing }... (every prefab the map uses, nested included)
        MSG_FILE_REQUEST      = 18,  // client -> host: u16 count, str key... (answered with MSG_FULL_SYNC per prefab file)
        // Object sync, see mapsync.cpp. `scope` is the file, relative to map_source, '/' separators, lower case.
        MSG_ENTITY_UPSERT = 20,  // str scope, str entityGuid, u32 order, blob headerText
        MSG_BRUSH_UPSERT  = 21,  // str scope, str entityGuid, str brushGuid, blob brushText
        MSG_DELETE        = 22,  // str scope, u8 kind (0 entity, 1 brush), str guid
        MSG_LIGHT_BUILD   = 27,  // any -> all: str map, str builderName, u8 rebuildSun, u8 rebuildProbes (lightsync.cpp)
        MSG_SCOPE         = 26,  // any -> all: u8 depth, str prefabKey x depth (where the sender edits: the prefab chain from the root map, empty = the map)
        MSG_SAVE          = 25,  // any -> all: str map, str saverName (savesync.cpp)
        MSG_FULL_SYNC     = 23,  // str scope, blob mapText (host -> joining client, root map + the prefab being edited)
        // Diagnostics sharing, see diag.cpp
        MSG_LOG_LINES     = 30,  // blob text: whole lines of the sender's RadiantPlugins.log
        MSG_FILE          = 31,  // str kind (dump|prevlog), str name, u32 mtimeLo, u32 mtimeHi, blob data
        MSG_FILE_PART     = 32,  // str kind, str name, u32 mtimeLo, u32 mtimeHi, u32 total, u32 offset, blob data (256 KB), a dump in parts
        // MSG_LOG_LINES trailer: u64 sourceToken, u64 fileOffset of the blob's first byte
        MSG_ASSET_MANIFEST = 40,  // str map, asset metadata: client offer / host authoritative revision
        MSG_ASSET_REQUEST  = 41,  // str map, str id, str revision, u16 file, u32 offset
        MSG_ASSET_CHUNK    = 42,  // request fields followed by blob bytes (256 KB maximum)
        MSG_ASSET_CHUNK_Z  = 43,  // request fields, u32 raw size, blob XPRESS-Huffman compressed bytes
        MSG_ASSET_REQUEST_Z = 44, // as MSG_ASSET_REQUEST from a peer that accepts MSG_ASSET_CHUNK_Z replies
        MSG_ASSET_CAPS     = 45,  // str map, u8 caps (bit 0: sends and accepts compressed chunks)
        MSG_ASSET_CONVERTED = 46, // str map, str id, str revision, u16 n, n x (str ToolsGfx path, str hash, u32 size): Radiant's converted files for the asset
                                  // requested as MSG_ASSET_REQUEST(_Z) with file 0x8000|k and a trailing str path, chunks echo that file index
        MSG_ASSET_SHADERS  = 47,  // str map, str material type, u16 n, n x (str path, str hash, u32 size): the shader files the type is made of, sent to peers with caps bit 3
        // Zone sync (zonesync.cpp): a client fetches the host's built usermap for Play Test's Join Host, not relayed
        MSG_ZONE_REQUEST   = 50,  // client -> host: str map
        MSG_ZONE_MANIFEST  = 51,  // host -> client: str map, u8 ok, str error, u16 n, n x { str rel, u64 size, u64 writeTime } (u64 = two u32, low first)
        MSG_ZONE_GET       = 52,  // client -> host: str map, str rel, u64 writeTime, u64 offset, u32 length (1 MB at most)
        MSG_ZONE_CHUNK     = 53,  // host -> client: str map, str rel, u8 status (0 ok), u64 offset, blob data
        MSG_ZONE_REQUEST2  = 54,  // client -> host: str map (50/51: whole files, no hashes)
        MSG_ZONE_MANIFEST2 = 55,  // host -> client: str map, u8 ok, str error, u32 blockSize, u16 n, n x { str rel, u64 size, u64 writeTime, blob 16-byte SHA-256 prefix per block }
        MSG_ZONE_ANNOUNCE  = 56,  // host -> clients: str map (a new build is complete)
        MSG_PLAY_STATE     = 57,  // host -> clients: str map, u8 playing (the host's Play Test game is up)
        // Appended fields: MSG_ZONE_GET u8 flags (bit 0: status 2 = XPRESS-Huffman blob accepted), MSG_ZONE_REQUEST2 u8 caps (bit 0: dials a direct link),
        // MSG_ZONE_MANIFEST2 u8 busy (the host is linking: ask again). MSG_ZONE_CHUNK status: 0 raw, 1 the file changed, 2 compressed.
        // Direct link (direct.cpp): bulk blocks straight between two PCs, beside the session. Not relayed.
        MSG_DIRECT_OFFER   = 58,  // host -> client: str ip, u16 port, blob token, u8 mode (0 = a port the router opened, 1 = the listener's public endpoint for hole punching)
        MSG_DIRECT_HELLO   = 59,  // first frame on a direct link: blob token, answered with u8 1. Then MSG_ZONE_GET and MSG_ZONE_CHUNK as on the session
        MSG_DIRECT_PUNCH   = 60,  // client -> host: str ip, u16 port (the public endpoint the client dials from, the host dials it too)
        // File transfer by content (blobs.cpp): a file is asked for by hash and size, on the session or a direct link. Not relayed.
        MSG_BLOB_GET       = 61,  // str hash, u32 size, u32 offset, u8 flags (bit 0: status 2 accepted). One 256 KB piece
        MSG_BLOB_DATA      = 62,  // str hash, u32 size, u32 offset, u8 status (0 raw, 1 not here, 2 XPRESS-Huffman: u32 rawSize first), blob
        MSG_BLOB_LINK      = 63,  // client -> host: (empty) the client dials a direct link, answered with MSG_DIRECT_OFFER
        // Sync check (syncrepair.cpp): the host's root map as hashes, a client asks for what differs. Not relayed.
        MSG_SYNC_DIGEST    = 64,  // host -> clients: str scope, u32 objects, u16 buckets, u64 sum per bucket
        MSG_SYNC_QUERY     = 65,  // client -> host: str scope, 32-byte bucket mask, u32 n, n x { str key, u64 hash } (what the client has in those buckets)
        MSG_SYNC_REPAIR    = 66,  // host -> client: str scope, str worldGuid, u32 n, n x { u16 type (20, 21, 0 = the host lacks it), str key, u64 hash, blob op payload }
        MSG_SYNC_PREFABS   = 67,  // host -> clients: str root scope, u32 n, n x { str prefab key, u32 objects, u64 hash, u8 flags }
        // Host controls. A client's own 68 or 69 is dropped by the host.
        MSG_HOLD           = 68,  // host -> client: (empty) in place of the welcome, the host is being asked to let this client in
        MSG_ROLE           = 69,  // host -> all: u32 peerId, u8 flags (1 = view only)
        MSG_MAP_STAGE      = 70,  // any -> all: u8 stage (0 = on the host's map, 1 = on the way to it, 2 = stays on another one)
        // Join Host: what the host's running level was built from (zonesync.cpp). Not relayed.
        MSG_LEVEL_REQUEST  = 71,  // client -> host: str map
        MSG_LEVEL_TEXT     = 72,  // host -> client: str map, u32 raw size (0 = not known), blob XPRESS-Huffman of the .map text
        MSG_WALKER         = 73,  // any -> all: str root map, str prefab chain, u8 walking, str state (Walk Mode's own text, walker.cpp)
    };

    constexpr uint16_t kProtocolVersion = 2;   // 2: scope field on the sync messages
    constexpr uint32_t kHostPeerId = 1;

    // 4 is raised by the client itself
    enum Refusal : uint8_t { kWrongPassword = 1, kOtherVersion = 2, kTooManyTries = 3, kPasswordNeeded = 4, kRemoved = 5, kNotLetIn = 6, kNoAnswer = 7 };

    struct Message
    {
        uint16_t             type = 0;
        uint32_t             from = 0;
        std::vector<uint8_t> payload;
    };

    // Helpers for building and reading payloads
    struct Writer
    {
        std::vector<uint8_t> buf;
        void u8(uint8_t v)          { buf.push_back(v); }
        void u16(uint16_t v)        { buf.push_back(uint8_t(v)); buf.push_back(uint8_t(v >> 8)); }
        void u32(uint32_t v)        { for (int i = 0; i < 4; ++i) buf.push_back(uint8_t(v >> (8 * i))); }
        void f32(float v)           { uint32_t u; memcpy(&u, &v, 4); u32(u); }
        void str(const std::string& s) { u16(uint16_t(s.size())); buf.insert(buf.end(), s.begin(), s.end()); }
        void blob(const std::string& s) { u32(uint32_t(s.size())); buf.insert(buf.end(), s.begin(), s.end()); }   // no 64 KB limit
    };
    struct Reader
    {
        const std::vector<uint8_t>& buf; size_t pos = 0; bool ok = true;
        explicit Reader(const std::vector<uint8_t>& b) : buf(b) {}
        bool     need(size_t n)     { if (pos + n > buf.size()) { ok = false; return false; } return true; }
        uint8_t  u8()               { if (!need(1)) return 0; return buf[pos++]; }
        uint16_t u16()              { if (!need(2)) return 0; uint16_t v = buf[pos] | (buf[pos + 1] << 8); pos += 2; return v; }
        uint32_t u32()              { if (!need(4)) return 0; uint32_t v = 0; for (int i = 0; i < 4; ++i) v |= uint32_t(buf[pos + i]) << (8 * i); pos += 4; return v; }
        float    f32()              { uint32_t u = u32(); float f; memcpy(&f, &u, 4); return f; }
        std::string str()           { uint16_t n = u16(); if (!need(n)) return {}; std::string s(buf.begin() + pos, buf.begin() + pos + n); pos += n; return s; }
        std::string blob()          { uint32_t n = u32(); if (!need(n)) return {}; std::string s(buf.begin() + pos, buf.begin() + pos + n); pos += n; return s; }
    };

    using Handler = std::function<void(const Message&)>;   // called on the network thread

    // Both before StartHost or Connect. Host: joiners have to know the password, empty = none. Client: what it answers with.
    void SetPassword(const std::string& password);
    void SetVersion(const std::string& version);
    bool HasPassword();        // the running session was started with a password

    // ---- host controls ---- (any thread, remembered per address until the session ends)
    struct Waiting { std::string key, name; bool removed = false; };     // key names the joiner in Answer (holds its address, never show it), removed = came back after Remove
    enum class Door { LetIn, LetInToWatch, Refuse };
    void SetAskFirst(bool on);                          // joiners wait until Answer
    std::vector<Waiting> WaitingToJoin();
    void Answer(const std::string& key, Door answer);
    void Remove(uint32_t peerId);                       // ends that client's connection, it has to ask before it is back
    void SetViewOnly(uint32_t peerId, bool on);         // the host drops that client's edits
    bool IsViewOnly(uint32_t peerId);                   // host and client
    bool OldPeer(uint32_t peerId);                      // host: a client without a version, it knows no roles
    void HostTick();                                    // now and then: closes removed connections that do not close themselves
    bool NeedsEdit(uint16_t type);                      // message types a view-only client may not send
    bool ViewOnly();                                    // client: the host set this PC to view only
    bool Held();                                        // client: waiting for the host's answer

    bool StartHost(uint16_t port, const std::string& name, const std::string& mapName, const std::string& bindAddr = "0.0.0.0");
    bool Connect(const std::string& host, uint16_t port, const std::string& name, const std::string& mapName);
    // Connects on a worker thread (a dead address blocks ~20 s), dropped if Stop() or another Connect follows
    void ConnectAsync(const std::string& host, uint16_t port, const std::string& name, const std::string& mapName);
    bool IsConnecting();
    void Stop();

    // Send to everyone else (host: all clients, client: the host, which relays)
    void Send(uint16_t type, const std::vector<uint8_t>& payload);
    // Host only: send to one client.
    void SendTo(uint32_t peerId, uint16_t type, const std::vector<uint8_t>& payload);
    // Bytes waiting in the send queues of tier `tier` and above (0 all, 1 asset chunks + diagnostics, 2 diagnostics)
    // for that peer's connection, peerId 0 = the fullest connection. A client has one connection, the host's.
    size_t QueuedBytes(uint32_t peerId, int tier);
    void SetHandler(Handler h);
    // Camera colour this side announces (ARGB, 0 = automatic), any thread
    void SetLocalColor(uint32_t argb);
    uint32_t LocalColor();
    // Root map this side has open (scope key), any thread
    void SetLocalMap(const std::string& key);
    std::string LocalMap();

    bool     IsRunning();
    bool     IsHost();
    bool     IsConnected();    // client: handshake complete, host: listening
    std::string HostAddress(); // client: the host's IPv4 as connected, empty for the host or never connected
    std::string PeerAddresses();   // IPv4s this side plays with, comma separated (host: clients, client: the host)
    uint32_t LocalPeerId();
    std::string Status();      // one line for the UI/log
}
