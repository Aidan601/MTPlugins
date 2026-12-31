#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <mutex>
#include <thread>
#include <atomic>
#include <map>
#include <set>
#include <deque>
#include <condition_variable>
#include <algorithm>
#include "net.h"
#include "xpress.h"
#include "compat.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace
{
    struct Conn
    {
        SOCKET               s = INVALID_SOCKET;
        uint32_t             peerId = 0;
        std::string          name;
        uint32_t             color = 0;           // host: the camera colour this client announced (0 = automatic)
        std::string          map;                 // host: the root map this client has open (HELLO, then MAP_INFO)
        std::string          ip;                  // host: the client's IPv4 as accepted (Play Test's LAN peer list)
        std::string          version;             // host: the client's Team Create version, empty from an older one
        std::string          nonce;               // host: the challenge this client has to answer, empty = none sent
        std::atomic<uint64_t> deadline{ 0 };      // host: the connection is closed at this tick unless it has joined
        std::atomic<bool>    refused{ false };    // host: told why, waiting for the client to close
        std::atomic<bool>    held{ false };       // host: at the door until the user answers, whoever clears it acts on it
        std::atomic<bool>    viewOnly{ false };   // host: its edits are dropped
        std::atomic<bool>    admitted{ false };
        std::atomic<bool>    joined{ false };     // only a joined connection sends to or receives from the session
        std::vector<uint8_t> inbuf;
        size_t               unpacked = 0;        // bytes at the read position that came out of a MSG_PACKED
        std::atomic<bool>    packs{ false };      // the other side reads MSG_PACKED
        std::thread          thread;
        std::atomic<bool>    alive{ true };
        // outgoing frames are queued and written by a sender thread, so a slow reader never blocks the caller
        std::mutex                       qmutex;
        std::condition_variable          qcv;
        // Priority tiers: 0 session traffic (cameras, edits, chat, asset manifests and requests), 1 asset chunks,
        // 2 diagnostics. A lower tier is always drained first.
        std::deque<std::vector<uint8_t>> queue[3];
        size_t                           queuedBytes[3] = { 0, 0, 0 };
    };
    int Tier(uint16_t type)
    {
        // Asset definitions and converted-file lists are bulk too (a material definition is about 16 KB)
        if (type == net::MSG_ASSET_CHUNK || type == net::MSG_ASSET_CHUNK_Z || type == net::MSG_ASSET_MANIFEST || type == net::MSG_ASSET_CONVERTED || type == net::MSG_ASSET_SHADERS) return 1;
        if (type == net::MSG_BLOB_DATA || type == net::MSG_LEVEL_TEXT) return 1;
        if (type == net::MSG_ZONE_CHUNK || type == net::MSG_ZONE_MANIFEST || type == net::MSG_ZONE_MANIFEST2) return 1;   // Join Host download
        if (type == net::MSG_LOG_LINES || type == net::MSG_FILE || type == net::MSG_FILE_PART) return 2;
        return 0;
    }
    constexpr size_t kQueueSoftLimit = 1 << 20;     // above this, camera frames are dropped
    constexpr size_t kQueueHardLimit = 256 << 20;   // above this, the connection is dead

    std::mutex                          g_mutex;
    net::Handler                        g_handler;
    std::atomic<bool>                   g_running{ false };
    bool                                g_isHost = false;
    std::atomic<bool>                   g_connected{ false };
    uint32_t                            g_localId = 0;
    uint32_t                            g_nextPeerId = 2;
    std::string                         g_name, g_mapName, g_status = "off";
    std::string                         g_hostAddr;              // client: the host's IPv4 as connected
    SOCKET                              g_listen = INVALID_SOCKET;
    std::thread                         g_acceptThread;
    std::map<uint32_t, std::shared_ptr<Conn>> g_conns;      // host: clients (joined or still at the door), client: {1: host}
    std::string                         g_password, g_version;
    std::string                         g_authSalt, g_authKey;   // host: of the running session, no key = no password
    struct Tries { int wrong = 0; uint64_t since = 0; };
    std::map<std::string, Tries>        g_tries;                 // host: wrong passwords per address
    struct Guest
    {
        std::set<std::string> letIn, told, watch, edit;          // names, several mappers can share one address
        bool mustAsk = false; uint64_t refusedUntil = 0;
        // another name does not lift it
        bool ViewOnly(const std::string& name) const { return watch.count(name) || (!watch.empty() && !edit.count(name)); }
        void SetViewOnly(const std::string& name, bool on) { (on ? watch : edit).insert(name); (on ? edit : watch).erase(name); }
    };
    std::map<std::string, Guest>        g_guests;                // host: what the user decided, per address, for this session
    std::atomic<bool>                   g_askFirst{ false };
    std::set<uint32_t>                  g_viewers;               // client: mappers set to view only
    std::atomic<bool>                   g_viewOnly{ false }, g_held{ false };   // client: this PC
    std::string                         g_helloMap;              // client: the map named in the hello
    bool                                g_wsa = false;
    std::atomic<bool>                   g_connecting{ false };   // a ConnectAsync dial is in flight
    std::atomic<uint32_t>               g_gen{ 0 };              // bumped by Stop/ConnectAsync, a late dial is discarded
    std::atomic<uint32_t>               g_color{ 0 };            // our camera colour (ARGB, 0 = automatic)

    // The host does not call OnUnload when Radiant exits, so g_acceptThread is still joinable at static destruction
    // and ~thread calls std::terminate (0xC0000409). Windows has already ended the thread: detach the handle.
    // Declared after g_acceptThread so it is destroyed first.
    struct ExitThreadGuard { ~ExitThreadGuard() { if (g_acceptThread.joinable()) g_acceptThread.detach(); } } g_exitThreadGuard;

    void SetStatus(const std::string& s) { std::lock_guard<std::mutex> lock(g_mutex); g_status = s; LOG("net: %s", s.c_str()); }

    bool SendAll(SOCKET s, const uint8_t* data, size_t len)
    {
        while (len)
        {
            int n = send(s, reinterpret_cast<const char*>(data), int(len), 0);
            if (n <= 0) return false;
            data += n; len -= n;
        }
        return true;
    }

    std::vector<uint8_t> Frame(uint16_t type, uint32_t from, const std::vector<uint8_t>& payload)
    {
        std::vector<uint8_t> f;
        f.reserve(10 + payload.size());
        uint32_t len = uint32_t(payload.size());
        for (int i = 0; i < 4; ++i) f.push_back(uint8_t(len >> (8 * i)));
        f.push_back(uint8_t(type)); f.push_back(uint8_t(type >> 8));
        for (int i = 0; i < 4; ++i) f.push_back(uint8_t(from >> (8 * i)));
        f.insert(f.end(), payload.begin(), payload.end());
        return f;
    }

    constexpr size_t kPackBatch = 256 * 1024, kPackMin = 1024;      // raw bytes per packed frame, smallest worth packing
    constexpr size_t kMaxFrame = 64 * 1024 * 1024;

    // Everything but the frames that carry compressed or raw file pieces already
    bool Packable(const std::vector<uint8_t>& f)
    {
        const uint16_t t = uint16_t(f[4] | (f[5] << 8));
        return t != net::MSG_ASSET_CHUNK && t != net::MSG_ASSET_CHUNK_Z && t != net::MSG_ZONE_CHUNK && t != net::MSG_BLOB_DATA;
    }

    void RemoveConn(uint32_t peerId);   // below

    void SenderLoop(std::shared_ptr<Conn> c)
    {
        xpress::Codec codec;
        for (;;)
        {
            std::vector<uint8_t> f; bool packable = false;
            {
                std::unique_lock<std::mutex> lk(c->qmutex);
                auto any = [&] { return !c->queue[0].empty() || !c->queue[1].empty() || !c->queue[2].empty(); };
                c->qcv.wait(lk, [&] { return any() || !c->alive || !g_running; });
                if (!any()) break;
                int t = !c->queue[0].empty() ? 0 : !c->queue[1].empty() ? 1 : 2;
                f = std::move(c->queue[t].front()); c->queue[t].pop_front(); c->queuedBytes[t] -= f.size();
                packable = c->packs && Packable(f);
                // the frames waiting behind it share its window: definitions repeat each other almost word for word
                while (packable && !c->queue[t].empty() && Packable(c->queue[t].front()) && f.size() + c->queue[t].front().size() <= kPackBatch)
                {
                    const std::vector<uint8_t>& next = c->queue[t].front();
                    f.insert(f.end(), next.begin(), next.end()); c->queuedBytes[t] -= next.size(); c->queue[t].pop_front();
                }
            }
            if (packable && f.size() >= kPackMin && f.size() <= kMaxFrame)
            {
                std::string z;
                if (codec.Compress(std::string(f.begin(), f.end()), z) && z.size() + z.size() / 16 < f.size())
                {
                    net::Writer w; w.u32(uint32_t(f.size())); w.blob(z);
                    f = Frame(net::MSG_PACKED, 0, w.buf);
                }
            }
            if (!SendAll(c->s, f.data(), f.size())) { c->alive = false; break; }
            if (c->refused && c->joined)
            {
                bool more; { std::lock_guard<std::mutex> lk(c->qmutex); more = !c->queue[0].empty(); }
                if (!more) { Sleep(100); RemoveConn(c->peerId); break; }     // a removed mapper has been told
            }
        }
    }

    void StartSender(const std::shared_ptr<Conn>& c)
    {
        std::thread(SenderLoop, c).detach();
    }

    void SendFrameTo(const std::shared_ptr<Conn>& c, const std::vector<uint8_t>& frame)
    {
        if (!c->alive) return;
        std::lock_guard<std::mutex> lk(c->qmutex);
        uint16_t type = frame.size() >= 6 ? uint16_t(frame[4] | (frame[5] << 8)) : 0;
        if ((type == net::MSG_CAMERA || type == net::MSG_WALKER) && c->queuedBytes[0] > kQueueSoftLimit) return;   // stale by the time it goes out
        size_t total = c->queuedBytes[0] + c->queuedBytes[1] + c->queuedBytes[2];
        if (total > kQueueHardLimit) { LOG("net: peer %u is not reading (%zu bytes queued); dropping it", c->peerId, total); c->alive = false; c->qcv.notify_all(); return; }
        int t = Tier(type);
        c->queue[t].push_back(frame); c->queuedBytes[t] += frame.size();
        c->qcv.notify_all();
    }

    void BroadcastFrame(const std::vector<uint8_t>& frame, uint32_t except)
    {
        std::vector<std::shared_ptr<Conn>> targets;
        { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) if (kv.first != except && kv.second->joined && !kv.second->refused) targets.push_back(kv.second); }
        for (auto& c : targets) SendFrameTo(c, frame);
    }

    // ---- joining (host) ----
    constexpr size_t   kAuthBytes = 16, kProofBytes = 32;
    constexpr uint32_t kKeyRounds = 100000;         // part of the protocol
    constexpr uint64_t kJoinMs = 15000;             // from the accept to the welcome
    constexpr size_t   kMaxAtDoor = 16;             // connections that have not joined
    constexpr size_t   kMaxHeld = 8, kMaxHeldPerIp = 3;   // of them, waiting for the user
    constexpr uint64_t kAnswerMs = 180000;          // the user has this long to answer
    constexpr uint64_t kRefusedMs = 30000, kRemovedMs = 5000;   // turned away without asking again
    constexpr uint32_t kMaxDoorFrame = 1 << 20;     // largest frame before joining
    constexpr int      kMaxTries = 8;               // wrong passwords per address and minute

    std::string RandomBytes(size_t n)
    {
        std::string s(n, '\0');
        if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&s[0]), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return {};
        return s;
    }
    std::string PasswordKey(const std::string& password, const std::string& salt)
    {
        std::string key(kProofBytes, '\0');
        if (BCryptDeriveKeyPBKDF2(BCRYPT_HMAC_SHA256_ALG_HANDLE, PUCHAR(password.data()), ULONG(password.size()), PUCHAR(salt.data()), ULONG(salt.size()),
                                  kKeyRounds, reinterpret_cast<PUCHAR>(&key[0]), ULONG(key.size()), 0) != 0) return {};
        return key;
    }
    std::string Proof(const std::string& key, const std::string& nonce)
    {
        std::string mac(kProofBytes, '\0');
        if (key.empty() || BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, PUCHAR(key.data()), ULONG(key.size()), PUCHAR(nonce.data()), ULONG(nonce.size()),
                                      reinterpret_cast<PUCHAR>(&mac[0]), ULONG(mac.size())) != 0) return {};
        return mac;
    }
    bool SameBytes(const std::string& a, const std::string& b)
    {
        if (a.empty() || a.size() != b.size()) return false;
        unsigned char d = 0;
        for (size_t i = 0; i < a.size(); ++i) d |= static_cast<unsigned char>(a[i] ^ b[i]);
        return d == 0;
    }

    void Refuse(const std::shared_ptr<Conn>& c, net::Refusal why)
    {
        LOG("net: peer %u '%s' refused: %s", c->peerId, c->name.c_str(), why == net::kWrongPassword ? "wrong password" : why == net::kOtherVersion ? "another protocol version" : why == net::kTooManyTries ? "too many wrong passwords" :
            why == net::kRemoved ? "removed by the user" : why == net::kNotLetIn ? "not let in" : why == net::kNoAnswer ? "nobody answered" : "it cannot answer a password");
        if (c->version.empty())
        {
            // an older client knows neither the challenge nor the refusal: a chat line says why, then the goodbye stops it
            net::Writer t; t.str(why == net::kRemoved ? "The host removed you from the session." : why == net::kNotLetIn || why == net::kNoAnswer ? "The host did not let you in." :
                                 why == net::kOtherVersion ? "Your Team Create version does not match the host's. Update MTPlugins and join again."
                                                           : "This session has a password, which your Team Create version cannot enter. Update MTPlugins and join again.");
            SendFrameTo(c, Frame(net::MSG_CHAT, net::kHostPeerId, t.buf));
            SendFrameTo(c, Frame(net::MSG_BYE, net::kHostPeerId, {}));
        }
        else
        {
            std::string mine; { std::lock_guard<std::mutex> lock(g_mutex); mine = g_version; }
            net::Writer w; w.u8(why); w.u16(net::kProtocolVersion); w.str(mine);
            SendFrameTo(c, Frame(net::MSG_REJECT, net::kHostPeerId, w.buf));
        }
        c->refused = true; c->deadline = GetTickCount64() + 5000;      // the client closes, the deadline is for one that does not
    }

    void Dispatch(const net::Message& m)
    {
        net::Handler h;
        { std::lock_guard<std::mutex> lock(g_mutex); h = g_handler; }
        if (h) h(m);
    }

    void RemoveConn(uint32_t peerId)
    {
        std::shared_ptr<Conn> c;
        { std::lock_guard<std::mutex> lock(g_mutex); auto it = g_conns.find(peerId); if (it != g_conns.end()) { c = it->second; g_conns.erase(it); } }
        if (!c) return;
        c->alive = false; c->qcv.notify_all();
        if (c->s != INVALID_SOCKET) { shutdown(c->s, SD_BOTH); closesocket(c->s); c->s = INVALID_SOCKET; }
        if (g_isHost && !c->joined) LOG("net: peer %u closed without joining", peerId);
        else if (g_isHost)
        {
            net::Writer w; w.u32(peerId);
            BroadcastFrame(Frame(net::MSG_PEER_LEFT, net::kHostPeerId, w.buf), 0);
            net::Message m; m.type = net::MSG_PEER_LEFT; m.from = net::kHostPeerId; m.payload = w.buf;
            Dispatch(m);
            SetStatus("host: peer " + std::to_string(peerId) + " (" + c->name + ") left");
        }
        else
        {
            g_connected = false; g_held = false;
            SetStatus("client: disconnected from host");
        }
    }

    std::vector<uint8_t> RoleOf(uint32_t peerId, bool viewOnly) { net::Writer w; w.u32(peerId); w.u8(viewOnly ? 1 : 0); return Frame(net::MSG_ROLE, net::kHostPeerId, w.buf); }

    // Welcomes a client into the session
    void Admit(const std::shared_ptr<Conn>& c)
    {
        if (c->admitted.exchange(true)) return;
        std::string myMap, mine; { std::lock_guard<std::mutex> lock(g_mutex); myMap = g_mapName; mine = g_version; g_tries.erase(c->ip); }
        net::Writer w; w.u32(c->peerId); w.str(g_name); w.str(myMap); w.u32(g_color); w.str(mine);
        SendFrameTo(c, Frame(net::MSG_WELCOME, net::kHostPeerId, w.buf));
        c->packs = !c->version.empty();
        c->joined = true;                 // after the welcome is queued: it stays the first frame
        DWORD forever = 0; setsockopt(c->s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&forever), sizeof forever);
        // tell the newcomer about everyone here, and everyone about the newcomer
        struct Other { uint32_t id; std::string name; uint32_t color; std::string map, version; bool viewOnly; };
        std::vector<Other> others;
        { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) if (kv.first != c->peerId && kv.second->joined && !kv.second->refused) others.push_back({ kv.first, kv.second->name, kv.second->color, kv.second->map, kv.second->version, kv.second->viewOnly }); }
        if (c->viewOnly) SendFrameTo(c, RoleOf(c->peerId, true));      // before the map: it decides what happens to edits made earlier
        for (auto& o : others) { net::Writer w2; w2.u32(o.id); w2.str(o.name); w2.u32(o.color); w2.str(o.map); w2.str(o.version); SendFrameTo(c, Frame(net::MSG_PEER_JOINED, net::kHostPeerId, w2.buf)); }
        { net::Writer w3; w3.u32(net::kHostPeerId); w3.str(g_name); w3.u32(g_color); w3.str(myMap); w3.str(mine); SendFrameTo(c, Frame(net::MSG_PEER_JOINED, net::kHostPeerId, w3.buf)); }
        net::Writer w4; w4.u32(c->peerId); w4.str(c->name); w4.u32(c->color); w4.str(c->map); w4.str(c->version);
        BroadcastFrame(Frame(net::MSG_PEER_JOINED, net::kHostPeerId, w4.buf), c->peerId);
        if (c->viewOnly) BroadcastFrame(RoleOf(c->peerId, true), c->peerId);
        for (auto& o : others) if (o.viewOnly) SendFrameTo(c, RoleOf(o.id, true));
        net::Message joined; joined.type = net::MSG_PEER_JOINED; joined.from = net::kHostPeerId; joined.payload = w4.buf;
        Dispatch(joined);
        SetStatus("host: " + std::to_string(others.size() + 1) + " peer(s) connected");
    }

    // The client proved the password: in, or held until the user answers
    void AtDoor(const std::shared_ptr<Conn>& c)
    {
        bool ask = g_askFirst, refused = false, removed = false, tell = true; size_t held = 0, sameIp = 0;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto g = g_guests.find(c->ip);
            if (g != g_guests.end())
            {
                removed = g->second.mustAsk; refused = GetTickCount64() < g->second.refusedUntil;
                ask = (ask || removed) && !g->second.letIn.count(c->name);
                c->viewOnly = g->second.ViewOnly(c->name);
            }
            for (const auto& kv : g_conns) if (kv.second->held) { ++held; if (kv.second->ip == c->ip) ++sameIp; }
            if (ask && !refused && held < kMaxHeld && sameIp < kMaxHeldPerIp) tell = g_guests[c->ip].told.insert(c->name).second;
        }
        if (refused) { Refuse(c, removed ? net::kRemoved : net::kNotLetIn); return; }
        if (!ask) { Admit(c); return; }
        if (held >= kMaxHeld || sameIp >= kMaxHeldPerIp) { Refuse(c, net::kNotLetIn); return; }
        c->deadline = GetTickCount64() + kAnswerMs;
        c->held = true;
        LOG("net: peer %u '%s' waits for the user to let it in", c->peerId, c->name.c_str());
        // an older client dials again every few seconds, one line is enough
        if (!c->version.empty()) SendFrameTo(c, Frame(net::MSG_HOLD, net::kHostPeerId, {}));
        else if (tell) { net::Writer t; t.str("The host is being asked to let you in."); SendFrameTo(c, Frame(net::MSG_CHAT, net::kHostPeerId, t.buf)); }
    }

    // Until there is something to read or the user has answered. A receive timeout would leave the socket unusable
    bool WaitAtDoor(const std::shared_ptr<Conn>& c)
    {
        while (c->held)
        {
            if (!g_running || !c->alive) return false;
            fd_set r; FD_ZERO(&r); FD_SET(c->s, &r); timeval tv{ 0, 200 * 1000 };
            const int n = select(0, &r, nullptr, nullptr, &tv);
            if (n) return n > 0;
            if (GetTickCount64() > c->deadline && c->held.exchange(false)) Refuse(c, net::kNoAnswer);
        }
        return true;
    }

    // Names come from other PCs: no control characters, 48 bytes at most
    std::string CleanName(const std::string& in)
    {
        std::string s; for (char ch : in) if (static_cast<unsigned char>(ch) >= 32 && ch != 127) s += ch;
        if (s.size() > 48) { size_t n = 48; while (n && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n; s.resize(n); }
        return s;
    }

    // Client: answers the host's challenge, or ends the join when there is nothing to answer with
    void AnswerAuth(const std::shared_ptr<Conn>& c, const net::Message& m)
    {
        net::Reader r(m.payload);
        std::string salt = r.blob(), nonce = r.blob(), password;
        { std::lock_guard<std::mutex> lock(g_mutex); password = g_password; }
        if (!r.ok || salt.size() != kAuthBytes || nonce.size() != kAuthBytes) { LOG("net: malformed password challenge"); c->alive = false; return; }
        if (password.empty())
        {
            net::Message no; no.type = net::MSG_REJECT; no.from = net::kHostPeerId;
            net::Writer w; w.u8(net::kPasswordNeeded); w.u16(net::kProtocolVersion); w.str(""); no.payload = w.buf;
            Dispatch(no);
            return;
        }
        SetStatus("client: the host asks for the password");
        net::Writer w; w.blob(Proof(PasswordKey(password, salt), nonce));
        SendFrameTo(c, Frame(net::MSG_AUTH_REPLY, 0, w.buf));
    }

    // Reads frames from one socket until it closes. Host: per client. Client: the host link.
    void ReadLoop(std::shared_ptr<Conn> c)
    {
        std::vector<uint8_t> chunk(128 * 1024); xpress::Codec codec;
        while (g_running && c->alive)
        {
            if (c->held && !WaitAtDoor(c)) break;
            int n = recv(c->s, reinterpret_cast<char*>(chunk.data()), int(chunk.size()), 0);
            if (n <= 0) break;
            if (g_isHost && !c->joined && GetTickCount64() > c->deadline) break;
            c->inbuf.insert(c->inbuf.end(), chunk.data(), chunk.data() + n);
            size_t at = 0;                 // read position, the consumed part goes once per receive
            for (;;)
            {
                if (c->inbuf.size() - at < 10) break;
                const uint8_t* in = c->inbuf.data() + at;
                uint32_t len = 0; for (int i = 0; i < 4; ++i) len |= uint32_t(in[i]) << (8 * i);
                if (len > kMaxFrame) { LOG("net: absurd frame length %u, dropping connection", len); c->alive = false; break; }
                if (g_isHost && !c->joined && len > kMaxDoorFrame) { LOG("net: peer %u sent %u bytes before joining, dropping connection", c->peerId, len); c->alive = false; break; }
                if (c->inbuf.size() - at < 10 + size_t(len)) break;
                net::Message m;
                m.type = in[4] | (in[5] << 8);
                m.from = 0; for (int i = 0; i < 4; ++i) m.from |= uint32_t(in[6 + i]) << (8 * i);
                m.payload.assign(in + 10, in + 10 + len);
                if (m.type == net::MSG_PACKED && c->joined)
                {
                    // the frames inside take its place in the buffer and are read by the next rounds
                    net::Reader r(m.payload); const uint32_t raw = r.u32(); std::string plain;
                    if (c->unpacked || raw > kMaxFrame || !codec.Decompress(r.blob(), raw, plain)) { LOG("net: a packed frame cannot be read, dropping connection"); c->alive = false; break; }
                    c->inbuf.erase(c->inbuf.begin(), c->inbuf.begin() + at + 10 + len); at = 0;
                    c->inbuf.insert(c->inbuf.begin(), plain.begin(), plain.end()); c->unpacked = plain.size();
                    continue;
                }
                at += 10 + size_t(len);
                if (c->unpacked) c->unpacked -= std::min(c->unpacked, 10 + size_t(len));

                if (g_isHost)
                {
                    m.from = c->peerId;                       // never trust the client's from field
                    if (c->refused || (c->held && !c->joined)) continue;
                    if (m.type == net::MSG_HELLO && !c->joined && c->nonce.empty())
                    {
                        net::Reader r(m.payload);
                        uint16_t proto = r.u16(); std::string name = CleanName(r.str()); std::string map = r.str();
                        uint32_t color = r.u32(); if (!r.ok) color = 0;     // older peer without a colour
                        std::string version = r.str(); if (!r.ok) version.clear();
                        c->name = name.empty() ? "peer" + std::to_string(c->peerId) : name;
                        c->color = color;
                        c->map = map;
                        LOG("net: hello from peer %u '%s' proto=%u version=%s map='%s' color=%08X", c->peerId, c->name.c_str(), proto, version.empty() ? "older" : version.c_str(), map.c_str(), color);
                        c->version = version;
                        std::string salt; bool blocked = false;
                        {
                            std::lock_guard<std::mutex> lock(g_mutex);
                            if (!g_authKey.empty()) salt = g_authSalt;
                            auto it = g_tries.find(c->ip);
                            if (it != g_tries.end() && GetTickCount64() - it->second.since > 60000) g_tries.erase(it);
                            else if (it != g_tries.end()) blocked = it->second.wrong >= kMaxTries;
                        }
                        if (proto != net::kProtocolVersion) Refuse(c, net::kOtherVersion);
                        else if (salt.empty()) AtDoor(c);
                        else if (version.empty()) Refuse(c, net::kPasswordNeeded);
                        else if (blocked) Refuse(c, net::kTooManyTries);
                        else
                        {
                            c->nonce = RandomBytes(kAuthBytes);
                            net::Writer w; w.blob(salt); w.blob(c->nonce);
                            SendFrameTo(c, Frame(net::MSG_AUTH, net::kHostPeerId, w.buf));
                        }
                        continue;
                    }
                    if (m.type == net::MSG_AUTH_REPLY && !c->joined && !c->nonce.empty())
                    {
                        net::Reader r(m.payload);
                        std::string got = r.blob(), key; { std::lock_guard<std::mutex> lock(g_mutex); key = g_authKey; }
                        if (r.ok && SameBytes(Proof(key, c->nonce), got)) { AtDoor(c); continue; }
                        { std::lock_guard<std::mutex> lock(g_mutex); Tries& t = g_tries[c->ip]; if (!t.wrong++) t.since = GetTickCount64(); }
                        Refuse(c, net::kWrongPassword);
                        continue;
                    }
                    if (!c->joined || m.type <= net::MSG_REJECT) continue;     // nothing before joining, the handshake types are the host's
                    if (m.type == net::MSG_HOLD || m.type == net::MSG_ROLE) continue;
                    if (c->viewOnly && net::NeedsEdit(m.type)) continue;
                    if (c->viewOnly && m.type == net::MSG_SELECTION) m.payload.assign(2, 0);    // a selection carries live drags
                    if (m.type == net::MSG_PEER_COLOR) { net::Reader r(m.payload); uint32_t color = r.u32(); if (r.ok) c->color = color; }   // for later joiners
                    if (m.type == net::MSG_MAP_INFO) { net::Reader r(m.payload); std::string map = r.str(); if (r.ok) c->map = map; }
                    // Asset offers and pulls, zone sync requests (zonesync.cpp), direct link endpoints, file transfers (blobs.cpp) and sync checks end at the host
                    if ((m.type < net::MSG_ASSET_MANIFEST || m.type > net::MSG_ASSET_SHADERS) && (m.type < net::MSG_ZONE_REQUEST || m.type > net::MSG_ZONE_ANNOUNCE) &&
                        (m.type < net::MSG_DIRECT_OFFER || m.type > net::MSG_SYNC_PREFABS) && m.type != net::MSG_LEVEL_REQUEST && m.type != net::MSG_LEVEL_TEXT)
                        BroadcastFrame(Frame(m.type, m.from, m.payload), c->peerId);
                }
                else if (m.type == net::MSG_AUTH) { AnswerAuth(c, m); continue; }
                else if (m.type == net::MSG_HOLD) { if (!g_connected) { g_held = true; SetStatus("client: waiting for the host to let this PC in"); } continue; }
                else if (m.type == net::MSG_ROLE)
                {
                    net::Reader r(m.payload); const uint32_t id = r.u32(); const bool on = (r.u8() & 1) != 0;
                    if (!r.ok || m.from != net::kHostPeerId) continue;
                    { std::lock_guard<std::mutex> lock(g_mutex); if (on) g_viewers.insert(id); else g_viewers.erase(id); }
                    if (id == g_localId) g_viewOnly = on;
                }
                else if (m.type == net::MSG_BYE)
                {
                    LOG("net: the host ended the session");
                }
                else if (m.type == net::MSG_WELCOME)
                {
                    net::Reader r(m.payload);
                    g_localId = r.u32(); std::string hostName = r.str(); std::string map = r.str();
                    c->name = hostName;
                    r.u32(); const std::string version = r.str(); c->packs = r.ok && !version.empty();
                    g_held = false; g_connected = true;
                    // the map may have changed while the host was being asked
                    { std::string now, then; { std::lock_guard<std::mutex> lock(g_mutex); now = g_mapName; then = g_helloMap; } if (now != then) { net::Writer w; w.str(now); SendFrameTo(c, Frame(net::MSG_MAP_INFO, 0, w.buf)); } }
                    SetStatus("client: connected as peer " + std::to_string(g_localId) + " to '" + hostName + "' (map '" + map + "')");
                }
                Dispatch(m);
            }
            if (at) c->inbuf.erase(c->inbuf.begin(), c->inbuf.begin() + at);
        }
        RemoveConn(c->peerId);
    }

    void AcceptLoop()
    {
        while (g_running)
        {
            sockaddr_in addr{}; int alen = sizeof addr;
            SOCKET s = accept(g_listen, reinterpret_cast<sockaddr*>(&addr), &alen);
            if (s == INVALID_SOCKET) break;
            BOOL nd = TRUE; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof nd);
            auto c = std::make_shared<Conn>();
            c->s = s;
            char ip[64] = {}; inet_ntop(AF_INET, &addr.sin_addr, ip, sizeof ip);
            c->ip = ip;
            c->deadline = GetTickCount64() + kJoinMs;
            DWORD wait = 5000; setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&wait), sizeof wait);
            size_t atDoor = 0;
            { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) if (!kv.second->joined) ++atDoor; }
            if (atDoor >= kMaxAtDoor) { closesocket(s); LOG("net: connection from %s closed, too many are waiting to join", ip); continue; }
            { std::lock_guard<std::mutex> lock(g_mutex); c->peerId = g_nextPeerId++; g_conns[c->peerId] = c; }
            LOG("net: accepted %s as peer %u", ip, c->peerId);
            StartSender(c);
            c->thread = std::thread(ReadLoop, c);
            c->thread.detach();
        }
    }

    bool EnsureWsa()
    {
        if (g_wsa) return true;
        WSADATA wd;
        if (WSAStartup(MAKEWORD(2, 2), &wd) != 0) { LOG("net: WSAStartup failed"); return false; }
        g_wsa = true;
        return true;
    }
}

namespace net
{
    bool StartHost(uint16_t port, const std::string& name, const std::string& mapName, const std::string& bindAddr)
    {
        if (g_running) Stop();
        if (!EnsureWsa()) return false;
        g_isHost = true; g_name = name; g_localId = kHostPeerId; g_nextPeerId = 2;
        std::string password, salt, key;
        { std::lock_guard<std::mutex> lock(g_mutex); password = g_password; }
        if (!password.empty())
        {
            salt = RandomBytes(kAuthBytes); key = PasswordKey(password, salt);
            if (salt.empty() || key.empty()) { SetStatus("host: the password could not be set up"); return false; }
        }
        { std::lock_guard<std::mutex> lock(g_mutex); g_mapName = mapName; g_authSalt = salt; g_authKey = key; g_tries.clear(); g_guests.clear(); }
        g_listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        BOOL yes = TRUE; setsockopt(g_listen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof yes);
        sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_port = htons(port);
        if (inet_pton(AF_INET, bindAddr.c_str(), &addr.sin_addr) != 1) addr.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g_listen, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(g_listen, 8) != 0)
        {
            SetStatus("host: bind/listen on port " + std::to_string(port) + " failed (err " + std::to_string(WSAGetLastError()) + ")");
            closesocket(g_listen); g_listen = INVALID_SOCKET; return false;
        }
        g_running = true; g_connected = true;
        g_acceptThread = std::thread(AcceptLoop);
        SetStatus("host: listening on " + bindAddr + ":" + std::to_string(port));
        return true;
    }

    // Blocking part of a client connect (resolve + connect), INVALID_SOCKET after logging
    static SOCKET DialHost(const std::string& host, uint16_t port)
    {
        addrinfo hints{}; hints.ai_family = AF_INET; hints.ai_socktype = SOCK_STREAM;
        addrinfo* res = nullptr;
        if (getaddrinfo(host.c_str(), std::to_string(port).c_str(), &hints, &res) != 0 || !res)
        { SetStatus("client: cannot resolve '" + host + "'"); return INVALID_SOCKET; }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        int rc = connect(s, res->ai_addr, int(res->ai_addrlen));
        freeaddrinfo(res);
        if (rc != 0) { SetStatus("client: connect to " + host + ":" + std::to_string(port) + " failed (err " + std::to_string(WSAGetLastError()) + ")"); closesocket(s); return INVALID_SOCKET; }
        return s;
    }

    // Adopt a connected socket as the host link and start the handshake.
    static void AdoptHostSocket(SOCKET s, const std::string& host, uint16_t port, const std::string& name, const std::string& mapName)
    {
        BOOL nd = TRUE; setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof nd);
        g_isHost = false; g_name = name; g_localId = 0;
        {
            sockaddr_in peer{}; int len = sizeof peer; char ip[64] = {};
            std::string addr = getpeername(s, reinterpret_cast<sockaddr*>(&peer), &len) == 0 && inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip) ? ip : host;
            std::lock_guard<std::mutex> lock(g_mutex); g_hostAddr = addr;
        }
        // the map may have loaded during the dial: a name given at dial time wins, an empty one keeps the current key
        std::string myMap, version;
        { std::lock_guard<std::mutex> lock(g_mutex); version = g_version; if (!mapName.empty()) g_mapName = mapName; myMap = g_helloMap = g_mapName; g_viewers.clear(); }
        g_viewOnly = false; g_held = false;
        auto c = std::make_shared<Conn>(); c->s = s; c->peerId = kHostPeerId; c->joined = true;
        { std::lock_guard<std::mutex> lock(g_mutex); g_conns.clear(); g_conns[kHostPeerId] = c; }
        g_running = true;
        StartSender(c);
        Writer w; w.u16(kProtocolVersion); w.str(name); w.str(myMap); w.u32(g_color); w.str(version);
        SendFrameTo(c, Frame(MSG_HELLO, 0, w.buf));
        c->thread = std::thread(ReadLoop, c);
        c->thread.detach();
        SetStatus("client: connected to " + host + ":" + std::to_string(port) + ", waiting for welcome");
    }

    bool Connect(const std::string& host, uint16_t port, const std::string& name, const std::string& mapName)
    {
        if (g_running) Stop();
        if (!EnsureWsa()) return false;
        g_isHost = false;
        SOCKET s = DialHost(host, port);
        if (s == INVALID_SOCKET) return false;
        AdoptHostSocket(s, host, port, name, mapName);
        return true;
    }

    void ConnectAsync(const std::string& host, uint16_t port, const std::string& name, const std::string& mapName)
    {
        if (g_running) Stop();
        if (!EnsureWsa()) return;
        if (g_connecting.exchange(true)) return;          // one dial at a time
        g_isHost = false;
        uint32_t gen = ++g_gen;
        SetStatus("client: connecting to " + host + ":" + std::to_string(port) + " ...");
        std::thread([host, port, name, mapName, gen]
        {
            SOCKET s = DialHost(host, port);
            bool stale = false;
            { std::lock_guard<std::mutex> lock(g_mutex); stale = gen != g_gen || g_running; }
            if (s != INVALID_SOCKET && stale) { closesocket(s); LOG("net: late connect to %s:%u discarded", host.c_str(), port); }
            else if (s != INVALID_SOCKET) AdoptHostSocket(s, host, port, name, mapName);
            g_connecting = false;
        }).detach();
    }

    bool IsConnecting() { return g_connecting; }

    void Stop()
    {
        ++g_gen;
        if (!g_running) return;
        if (g_isHost)
        {
            // tell the clients the session is over so they stop, give the senders a moment to flush
            std::vector<uint8_t> bye = Frame(MSG_BYE, kHostPeerId, {});
            BroadcastFrame(bye, 0);
            { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) if (kv.second->held) SendFrameTo(kv.second, bye); }
            for (int i = 0; i < 50; ++i)
            {
                bool pending = false;
                { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) { std::lock_guard<std::mutex> lk(kv.second->qmutex); if (!kv.second->queue[0].empty() && kv.second->alive) pending = true; } }
                if (!pending) break;
                Sleep(10);
            }
        }
        g_running = false; g_connected = false;
        if (g_listen != INVALID_SOCKET) { closesocket(g_listen); g_listen = INVALID_SOCKET; }
        if (g_acceptThread.joinable()) g_acceptThread.join();
        std::vector<uint32_t> ids;
        { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) ids.push_back(kv.first); }
        for (uint32_t id : ids)
        {
            std::shared_ptr<Conn> c;
            { std::lock_guard<std::mutex> lock(g_mutex); auto it = g_conns.find(id); if (it != g_conns.end()) { c = it->second; g_conns.erase(it); } }
            if (c) { c->alive = false; c->qcv.notify_all(); }
            if (c && c->s != INVALID_SOCKET) { shutdown(c->s, SD_BOTH); closesocket(c->s); c->s = INVALID_SOCKET; }
        }
        SetStatus("off");
    }

    void Send(uint16_t type, const std::vector<uint8_t>& payload)
    {
        if (!g_running || (!g_isHost && g_viewOnly && NeedsEdit(type))) return;
        BroadcastFrame(Frame(type, g_localId, payload), 0);
    }

    size_t QueuedBytes(uint32_t peerId, int tier)
    {
        std::vector<std::shared_ptr<Conn>> conns;
        { std::lock_guard<std::mutex> lock(g_mutex); for (auto& kv : g_conns) if (!peerId || kv.first == peerId || !g_isHost) conns.push_back(kv.second); }
        size_t most = 0;
        for (auto& c : conns) { std::lock_guard<std::mutex> lk(c->qmutex); size_t n = 0; for (int t = tier; t < 3; ++t) n += c->queuedBytes[t]; most = std::max(most, n); }
        return most;
    }

    void SendTo(uint32_t peerId, uint16_t type, const std::vector<uint8_t>& payload)
    {
        if (!g_running) return;
        std::shared_ptr<Conn> c;
        { std::lock_guard<std::mutex> lock(g_mutex); auto it = g_conns.find(peerId); if (it != g_conns.end() && it->second->joined && !it->second->refused) c = it->second; }
        if (c) SendFrameTo(c, Frame(type, g_localId, payload));
    }

    void SetLocalColor(uint32_t argb)
    {
        if (g_color.exchange(argb) == argb) return;
        // client: the HELLO is already queued, this goes out after it
        if (g_running) { Writer w; w.u32(argb); Send(MSG_PEER_COLOR, w.buf); }
    }
    uint32_t LocalColor() { return g_color; }

    void SetLocalMap(const std::string& key)
    {
        { std::lock_guard<std::mutex> lock(g_mutex); if (g_mapName == key) return; g_mapName = key; }
        if (g_running && g_connected) { Writer w; w.str(key); Send(MSG_MAP_INFO, w.buf); LOG("net: announced map '%s'", key.c_str()); }
    }
    std::string LocalMap() { std::lock_guard<std::mutex> lock(g_mutex); return g_mapName; }

    void SetPassword(const std::string& password) { std::lock_guard<std::mutex> lock(g_mutex); g_password = password; }
    void SetVersion(const std::string& version) { std::lock_guard<std::mutex> lock(g_mutex); g_version = version; }
    bool HasPassword() { std::lock_guard<std::mutex> lock(g_mutex); return g_running && g_isHost && !g_authKey.empty(); }

    // ---- host controls ----
    bool NeedsEdit(uint16_t type)
    {
        return (type >= MSG_ENTITY_UPSERT && type <= MSG_FULL_SYNC) || type == MSG_SAVE || type == MSG_LIGHT_BUILD || type == MSG_ASSET_MANIFEST || type == MSG_ASSET_SHADERS;
    }
    void SetAskFirst(bool on) { g_askFirst = on; }
    std::vector<Waiting> WaitingToJoin()
    {
        std::vector<Waiting> out; std::set<std::string> seen;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_running || !g_isHost) return out;
        for (const auto& kv : g_conns)
        {
            if (!kv.second->held || !kv.second->alive) continue;
            Waiting w; w.key = kv.second->ip + "|" + kv.second->name; w.name = kv.second->name;
            auto g = g_guests.find(kv.second->ip); w.removed = g != g_guests.end() && g->second.mustAsk;
            if (seen.insert(w.key).second) out.push_back(w);
        }
        return out;
    }
    void Answer(const std::string& key, Door answer)
    {
        const size_t bar = key.find('|'); if (bar == std::string::npos || !g_running || !g_isHost) return;
        const std::string ip = key.substr(0, bar), name = key.substr(bar + 1);
        std::vector<std::shared_ptr<Conn>> waiting;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            Guest& g = g_guests[ip];
            if (answer == Door::Refuse) { g.letIn.erase(name); g.refusedUntil = GetTickCount64() + kRefusedMs; }
            else { g.letIn.insert(name); g.refusedUntil = 0; g.SetViewOnly(name, answer == Door::LetInToWatch); }
            g.told.erase(name);
            for (auto& kv : g_conns) if (kv.second->ip == ip && kv.second->name == name && kv.second->held.exchange(false)) waiting.push_back(kv.second);
        }
        for (auto& c : waiting)
        {
            if (answer == Door::Refuse) { Refuse(c, kNotLetIn); continue; }
            c->viewOnly = answer == Door::LetInToWatch;
            Admit(c);
        }
    }
    void Remove(uint32_t peerId)
    {
        std::shared_ptr<Conn> c;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_conns.find(peerId);
            if (!g_isHost || it == g_conns.end() || !it->second->joined || it->second->refused) return;
            c = it->second;
            Guest& g = g_guests[c->ip]; g.mustAsk = true; g.letIn.clear(); g.refusedUntil = GetTickCount64() + kRemovedMs;
        }
        // nothing that is still queued goes out before the goodbye
        { std::lock_guard<std::mutex> lk(c->qmutex); for (int t = 0; t < 3; ++t) { c->queue[t].clear(); c->queuedBytes[t] = 0; } }
        Refuse(c, kRemoved);
        c->deadline = GetTickCount64() + 2000;
    }
    void HostTick()
    {
        std::vector<uint32_t> late;
        { std::lock_guard<std::mutex> lock(g_mutex); if (!g_running || !g_isHost) return; for (const auto& kv : g_conns) if (kv.second->joined && kv.second->refused && GetTickCount64() > kv.second->deadline) late.push_back(kv.first); }
        for (uint32_t id : late) RemoveConn(id);
    }
    void SetViewOnly(uint32_t peerId, bool on)
    {
        std::shared_ptr<Conn> c;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto it = g_conns.find(peerId);
            if (!g_isHost || it == g_conns.end() || !it->second->joined || it->second->viewOnly == on) return;
            c = it->second; c->viewOnly = on; g_guests[c->ip].SetViewOnly(c->name, on);
        }
        LOG("net: peer %u '%s' %s", peerId, c->name.c_str(), on ? "can only watch now" : "can edit again");
        if (c->version.empty()) { Writer t; t.str(on ? "The host set you to view only. Your edits are not shared." : "You can edit again."); SendFrameTo(c, Frame(MSG_CHAT, kHostPeerId, t.buf)); }
        BroadcastFrame(RoleOf(peerId, on), 0);
        if (!on) return;
        // nobody keeps seeing the objects it held
        Message m; m.type = MSG_SELECTION; m.from = peerId; m.payload.assign(2, 0);
        BroadcastFrame(Frame(m.type, m.from, m.payload), peerId);
        Dispatch(m);
    }
    bool IsViewOnly(uint32_t peerId)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_isHost) return g_viewers.count(peerId) != 0;
        auto it = g_conns.find(peerId); return it != g_conns.end() && it->second->viewOnly;
    }
    bool OldPeer(uint32_t peerId) { std::lock_guard<std::mutex> lock(g_mutex); auto it = g_conns.find(peerId); return g_isHost && it != g_conns.end() && it->second->version.empty(); }
    bool ViewOnly() { return !g_isHost && g_viewOnly; }
    bool Held() { return !g_isHost && g_held; }

    void SetHandler(Handler h) { std::lock_guard<std::mutex> lock(g_mutex); g_handler = std::move(h); }
    bool IsRunning()   { return g_running; }
    bool IsHost()      { return g_isHost; }
    std::string HostAddress() { std::lock_guard<std::mutex> lock(g_mutex); return g_isHost ? std::string() : g_hostAddr; }
    bool IsConnected() { return g_connected; }
    std::string PeerAddresses()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_running) return std::string();
        if (!g_isHost) return g_connected ? g_hostAddr : std::string();
        std::string out;
        for (const auto& kv : g_conns)
            if (kv.second && kv.second->alive && kv.second->joined && !kv.second->ip.empty() && out.find(kv.second->ip) == std::string::npos)
                out += (out.empty() ? "" : ",") + kv.second->ip;
        return out;
    }
    uint32_t LocalPeerId() { return g_localId; }
    std::string Status() { std::lock_guard<std::mutex> lock(g_mutex); return g_status; }
}
