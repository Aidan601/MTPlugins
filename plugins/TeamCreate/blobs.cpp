// MAP: store files and serving (Piece), worker (commands, inbox, fetches, schedule, timeouts), client link (ask, dial, reader), public API.
// Threads: one worker per session, a dialer, a link reader and a link sender on a client. Stop joins them all.
#include "compat.h"
#include "blobs.h"
#include "assetfiles.h"
#include "direct.h"
#include "net.h"
#include "xpress.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace
{
    namespace fs = std::filesystem;
    constexpr uint32_t kPiece = 256 * 1024;
    // In flight: bytes, and a count for the many small files of a map. The session grows with its speed, up to a second's worth
    constexpr size_t kPiecesSession = 64, kPiecesLink = 160;
    constexpr uint64_t kBytesSession = 1536 * 1024, kBytesLink = 2ull * 1024 * 1024, kBytesMax = 8ull * 1024 * 1024;
    uint32_t PieceSize(uint32_t size, uint32_t offset) { return std::min(kPiece, size - offset); }
    // Nothing arrived this long: ask again, and give a silent link up for the session. Both stretch to four piece times on a slow link.
    constexpr uint64_t kResendMs = 6000, kLinkStallMs = 8000, kPatienceMs = 20000;
    constexpr uint64_t kFirstStallMs = 120000;   // before the first piece: the host may still be sending the list of its assets
    constexpr uint64_t kStallMs = 30000, kFetchStallMs = 300000;   // nothing at all arrived this long, or nothing for one file: it fails
    constexpr uint64_t kFirstResendMs = 15000;                  // before the first piece shows how fast the link is
    constexpr uint64_t kLinkAskMs = 15000, kLinkRetryMs = 300000, kOfferMs = 20000;
    constexpr uint64_t kLinkWorth = 4ull * 1024 * 1024;         // bytes still to fetch that are worth a direct link
    constexpr size_t kInboxBytes = 64ull * 1024 * 1024;
    constexpr uint64_t kUploadMs = 30000;                       // the host asked for nothing this long: its files no longer call for a link
    constexpr uint8_t kPacked = 1, kByLink = 2;                 // request flags: the piece may be compressed, a client may answer over its link

    struct Item { uint16_t type = 0; uint32_t from = 0; std::vector<uint8_t> payload; bool link = false; };
    struct Command { int kind = 0; blobs::Key key; uint32_t peer = 0; blobs::Rank rank = blobs::Normal; };   // 0 want, 1 forget, 2 clear, 3 postpone
    struct Fetch
    {
        blobs::Key key; uint32_t peer = 0; blobs::Rank rank = blobs::Normal;
        HANDLE file = INVALID_HANDLE_VALUE; fs::path part;
        uint32_t next = 0, pieces = 0, got = 0;
        std::map<uint32_t, bool> pending;                       // offset -> asked on the link
        uint64_t progressed = 0; blobs::Detail detail;
    };
    struct Result { blobs::State state = blobs::State::None; blobs::Detail detail; };

    std::mutex g_m;
    std::condition_variable g_cv;
    // ---- under g_m ----
    fs::path g_store;
    std::map<std::string, fs::path> g_provided;
    std::map<std::string, Result> g_results;
    std::deque<Command> g_commands;
    std::deque<Item> g_inbox; size_t g_inboxBytes = 0;
    blobs::Progress g_progress;
    direct::Offer g_offer;
    bool g_haveOffer = false, g_dialing = false, g_linkDead = false, g_dialFailed = false;
    uint64_t g_linkAsked = 0;
    direct::Sock g_link = direct::kNoSock;
    std::deque<std::vector<uint8_t>> g_uploads;                 // client: requests of the host to answer over the link
    // ----
    bool g_host = false;
    std::atomic<void (*)()> g_notify{ nullptr };
    std::atomic<bool> g_stop{ true }, g_running{ false }, g_dialCancel{ false };
    std::thread g_thread, g_dialer, g_reader, g_sender;
    std::mutex g_linkSend;                                      // one frame at a time on the link, taken before g_m. The socket is closed under it
    // Radiant exits without OnUnload: a joinable thread at static destruction would terminate the process.
    struct ExitThreadGuard
    {
        ~ExitThreadGuard()
        {
            if (g_dialer.joinable()) g_dialer.detach();
            if (g_reader.joinable()) g_reader.detach();
            if (g_sender.joinable()) g_sender.detach();
            if (g_thread.joinable()) g_thread.detach();
        }
    } g_exitThreadGuard;

    bool ReadAt(HANDLE h, uint64_t off, void* dst, DWORD n)
    {
        LARGE_INTEGER li; li.QuadPart = LONGLONG(off); DWORD got = 0;
        return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && (n == 0 || (ReadFile(h, dst, n, &got, nullptr) && got == n));
    }
    bool WriteAt(HANDLE h, uint64_t off, const void* src, DWORD n)
    {
        LARGE_INTEGER li; li.QuadPart = LONGLONG(off); DWORD wrote = 0;
        return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) && (n == 0 || (WriteFile(h, src, n, &wrote, nullptr) && wrote == n));
    }
    // The hash assetfiles::Hash gives the same bytes, read in blocks
    bool HashFile(const fs::path& path, uint64_t size, std::string& hex)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        std::vector<unsigned char> block(1024 * 1024); uint64_t v = 14695981039346656037ull, left = size; bool ok = true;
        while (ok && left)
        {
            DWORD want = DWORD(std::min<uint64_t>(block.size(), left)), got = 0;
            ok = ReadFile(h, block.data(), want, &got, nullptr) && got == want;
            for (DWORD i = 0; i < got; ++i) { v ^= block[i]; v *= 1099511628211ull; }
            left -= got;
        }
        LARGE_INTEGER real{}; ok = ok && GetFileSizeEx(h, &real) && uint64_t(real.QuadPart) == size;
        CloseHandle(h);
        char text[17]; snprintf(text, sizeof text, "%016llx", (unsigned long long)v); hex = text;
        return ok;
    }

    // One piece of a file this PC has, as a MSG_BLOB_DATA payload. False for a malformed request.
    bool Piece(const std::vector<uint8_t>& request, std::vector<uint8_t>& out, xpress::Codec& codec)
    {
        net::Reader r(request);
        blobs::Key k; k.hash = r.str(); k.size = r.u32();
        const uint32_t offset = r.u32(); const uint8_t flags = r.u8();
        const std::string name = blobs::Name(k);
        if (!r.ok || name.empty() || offset > k.size) return false;
        fs::path path;
        {
            std::lock_guard<std::mutex> lock(g_m);
            auto it = g_provided.find(name);
            if (it != g_provided.end()) path = it->second; else if (!g_store.empty()) path = g_store / name;
        }
        std::string bytes(std::min(kPiece, k.size - offset), '\0');
        bool ok = !path.empty();
        if (ok)
        {
            HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER size{};
            ok = h != INVALID_HANDLE_VALUE && GetFileSizeEx(h, &size) && uint64_t(size.QuadPart) == k.size && ReadAt(h, offset, bytes.empty() ? nullptr : &bytes[0], DWORD(bytes.size()));
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        net::Writer w; w.str(k.hash); w.u32(k.size); w.u32(offset);
        std::string z;
        if (!ok) { w.u8(1); w.blob(std::string()); }
        else if ((flags & kPacked) && codec.Compress(bytes, z) && z.size() + z.size() / 32 < bytes.size()) { w.u8(2); w.u32(uint32_t(bytes.size())); w.blob(z); }
        else { w.u8(0); w.blob(bytes); }
        out = std::move(w.buf);
        return true;
    }
    bool ServeLink(uint16_t type, const std::vector<uint8_t>& payload, uint16_t& replyType, std::vector<uint8_t>& reply)
    {
        if (type != net::MSG_BLOB_GET || !g_running) return false;
        thread_local xpress::Codec codec;
        if (!Piece(payload, reply, codec)) return false;
        replyType = net::MSG_BLOB_DATA;
        return true;
    }
    // A piece the host asked for, sent by a client over its link
    bool TakeLink(uint16_t type, const std::vector<uint8_t>& payload, uint16_t& replyType, std::vector<uint8_t>&)
    {
        replyType = 0;
        std::unique_lock<std::mutex> lock(g_m);
        g_cv.wait(lock, [] { return g_stop || g_inboxBytes < kInboxBytes; });
        if (g_stop || !g_running) return false;
        g_inboxBytes += payload.size();
        g_inbox.push_back(Item{ type, 0, payload, true });
        g_cv.notify_all();
        return true;
    }
    void SendOffer(uint32_t peer, const direct::Offer& o)
    {
        net::Writer w; w.str(o.ip); w.u16(o.port); w.blob(o.token); w.u8(o.mode);
        net::SendTo(peer, net::MSG_DIRECT_OFFER, w.buf);
    }
    void SendSession(uint32_t peer, uint16_t type, const std::vector<uint8_t>& payload)
    {
        if (g_host) { if (peer) net::SendTo(peer, type, payload); }
        else net::Send(type, payload);
    }

    // ---- client: direct link ----
    void ReaderMain(direct::Sock s)
    {
        try
        {
            uint16_t type = 0; std::vector<uint8_t> payload;
            while (direct::ReadFrame(s, type, payload, kPiece + 4096))
            {
                if (type != net::MSG_BLOB_DATA) continue;
                std::unique_lock<std::mutex> lock(g_m);
                g_cv.wait(lock, [] { return g_stop || g_inboxBytes < kInboxBytes; });
                if (g_stop) break;
                g_inboxBytes += payload.size();
                g_inbox.push_back(Item{ type, net::kHostPeerId, std::move(payload), true });
                payload.clear();
                g_cv.notify_all();
            }
        }
        catch (...) {}
        std::lock_guard<std::mutex> lock(g_m);
        g_linkDead = true; g_cv.notify_all();
    }
    // false: no link, or it ended meanwhile
    bool SendLink(uint16_t type, const std::vector<uint8_t>& payload)
    {
        std::lock_guard<std::mutex> one(g_linkSend);
        direct::Sock s;
        { std::lock_guard<std::mutex> lock(g_m); if (g_linkDead) return false; s = g_link; }
        if (s == direct::kNoSock) return false;
        if (direct::SendFrame(s, type, payload)) return true;
        std::lock_guard<std::mutex> lock(g_m); g_linkDead = true; g_cv.notify_all();
        return false;
    }
    // On a thread of its own: a slow upload must not hold up the files coming in
    void SenderMain()
    {
        try
        {
            xpress::Codec codec; std::vector<uint8_t> out;
            for (;;)
            {
                std::vector<uint8_t> request;
                {
                    std::unique_lock<std::mutex> lock(g_m);
                    g_cv.wait(lock, [] { return g_stop || !g_uploads.empty(); });
                    if (g_stop) return;
                    request = std::move(g_uploads.front()); g_uploads.pop_front();
                }
                if (Piece(request, out, codec) && !SendLink(net::MSG_BLOB_DATA, out)) SendSession(net::kHostPeerId, net::MSG_BLOB_DATA, out);
            }
        }
        catch (...) {}
    }
    void DialMain(direct::Offer o)
    {
        direct::Sock s = direct::kNoSock;
        std::string why;
        const ULONGLONG t0 = GetTickCount64();
        try
        {
            s = direct::Dial(o, 3000, g_dialCancel, [](const std::string& ip, uint16_t port) { net::Writer w; w.str(ip); w.u16(port); net::Send(net::MSG_DIRECT_PUNCH, w.buf); }, why);
        }
        catch (...) { s = direct::kNoSock; }
        const unsigned long long ms = (unsigned long long)(GetTickCount64() - t0);
        std::lock_guard<std::mutex> lock(g_m);
        g_dialing = false;
        if (s == direct::kNoSock) { g_dialFailed = true; if (!g_dialCancel) LOG("files: no direct link to the host (%s, %llu ms), the session link carries the files", why.c_str(), ms); return; }
        if (g_dialCancel) { direct::Close(s); return; }
        g_link = s; g_linkDead = false;
        g_reader = std::thread(ReaderMain, s);
        LOG("files: direct link to the host up (%s, %llu ms)", o.mode ? "hole punched" : "open port", ms);
        g_cv.notify_all();
    }

    // ---- worker ----
    struct Worker
    {
        std::map<std::string, Fetch> fetches;
        std::deque<std::string> order;
        xpress::Codec codec;
        uint64_t lastData = 0, lastResend = 0, nextLinkAsk = 0, done = 0, total = 0, rateBase = 0, rateTick = 0, rate = 0;
        uint64_t pieceMs = 0;   // smoothed time between two pieces
        bool linkOff = false, linkUp = false, byLink = rp::ConfigGetBool("direct", "enabled", true);
        uint64_t uploading = 0, uploadTick = 0;                 // client: bytes of the files the host asked for lately

        void Publish(const std::string& name, blobs::State st, const blobs::Detail& d)
        {
            {
                std::lock_guard<std::mutex> lock(g_m);
                auto it = g_results.find(name);
                if (it != g_results.end()) { it->second.state = st; it->second.detail = d; }
            }
            if (auto fn = g_notify.load()) fn();   // outside the lock: the listener takes its own
        }
        void Drop(const std::string& name)   // closes and removes the unfinished file
        {
            auto it = fetches.find(name); if (it == fetches.end()) return;
            if (it->second.file != INVALID_HANDLE_VALUE) CloseHandle(it->second.file);
            std::error_code ec; fs::remove(it->second.part, ec);
            fetches.erase(it);
            order.erase(std::remove(order.begin(), order.end(), name), order.end());
        }
        void Fail(const std::string& name, const char* why)
        {
            LOG("files: %s failed: %s", name.c_str(), why);
            Publish(name, blobs::State::Failed, blobs::Detail{});
            Drop(name);
        }
        void Queue(const std::string& name, blobs::Rank rank)
        {
            fetches[name].rank = rank;
            order.insert(std::find_if(order.begin(), order.end(), [&](const std::string& n) { return fetches[n].rank > rank; }), name);
        }
        void Postpone(const std::string& name)
        {
            if (!fetches.count(name)) return;
            order.erase(std::remove(order.begin(), order.end(), name), order.end());
            Queue(name, blobs::Later);
        }
        void Begin(const blobs::Key& k, uint32_t peer, blobs::Rank rank, const fs::path& store)
        {
            const std::string name = blobs::Name(k);
            if (name.empty() || fetches.count(name)) return;
            std::error_code ec; const fs::path final = store / name;
            blobs::Detail d;
            if (fs::is_regular_file(final, ec) && fs::file_size(final, ec) == k.size) { d.stored = true; Publish(name, blobs::State::Done, d); return; }
            Fetch f; f.key = k; f.peer = peer; f.part = store / (name + ".part");
            f.pieces = (k.size + kPiece - 1) / kPiece;
            total += k.size;
            fetches.emplace(name, std::move(f));
            Queue(name, rank);
            if (k.size == 0 && Open(name)) Complete(name);
        }
        // Made when its first piece is asked for: hundreds of files can wait, and each takes its full size on the disk
        bool Open(const std::string& name)
        {
            Fetch& f = fetches[name]; if (f.file != INVALID_HANDLE_VALUE) return true;
            std::error_code ec; fs::create_directories(f.part.parent_path(), ec);
            f.file = CreateFileW(f.part.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
            LARGE_INTEGER size; size.QuadPart = f.key.size;
            if (f.file != INVALID_HANDLE_VALUE && SetFilePointerEx(f.file, size, nullptr, FILE_BEGIN) && SetEndOfFile(f.file)) return true;
            Fail(name, "no room or no access in the store folder");
            return false;
        }
        void Complete(const std::string& name)
        {
            Fetch& f = fetches[name];
            CloseHandle(f.file); f.file = INVALID_HANDLE_VALUE;
            std::string hex;
            if (!HashFile(f.part, f.key.size, hex) || hex != f.key.hash) { Fail(name, "the bytes do not match their hash"); return; }
            const fs::path final = f.part.parent_path() / name;
            if (!MoveFileExW(f.part.c_str(), final.c_str(), MOVEFILE_REPLACE_EXISTING)) { Fail(name, "the finished file could not be stored"); return; }
            Publish(name, blobs::State::Done, f.detail);
            Drop(name);
        }
        void Ask(Fetch& f, uint32_t offset, bool link)
        {
            net::Writer w; w.str(f.key.hash); w.u32(f.key.size); w.u32(offset); w.u8(g_host && byLink ? kPacked | kByLink : kPacked);
            if (f.pending.empty()) f.progressed = GetTickCount64();
            if (link)
            {
                if (SendLink(net::MSG_BLOB_GET, w.buf)) { f.pending[offset] = true; return; }
            }
            SendSession(f.peer, net::MSG_BLOB_GET, w.buf);
            f.pending[offset] = false;
        }
        void OnData(const Item& it)
        {
            net::Reader r(it.payload);
            blobs::Key k; k.hash = r.str(); k.size = r.u32();
            const uint32_t offset = r.u32(); const uint8_t status = r.u8();
            const uint32_t raw = status == 2 ? r.u32() : 0;
            std::string bytes = r.blob();
            const std::string name = blobs::Name(k);
            auto found = fetches.find(name);
            if (!r.ok || name.empty() || found == fetches.end()) return;
            Fetch& f = found->second;
            if (!it.link && (g_host ? it.from != f.peer : it.from != net::kHostPeerId)) return;
            // a piece asked twice still shows the link is alive
            const uint64_t now = GetTickCount64(); const uint64_t gap = lastData ? now - lastData : 0; lastData = now;
            auto p = f.pending.find(offset); if (p == f.pending.end()) return;
            if (status == 1) { Fail(name, "the sender does not have the file any more"); return; }
            const uint32_t want = std::min(kPiece, k.size - offset);
            if (status == 2)
            {
                std::string plain;
                if (raw != want || !codec.Decompress(bytes, raw, plain)) { Fail(name, "a compressed piece could not be read"); return; }
                bytes.swap(plain); ++f.detail.packed;
            }
            else if (status != 0) return;
            if (bytes.size() != want) { Fail(name, "a piece has the wrong size"); return; }
            if (!WriteAt(f.file, offset, bytes.data(), want)) { Fail(name, "the store folder could not be written"); return; }
            if (it.link) ++f.detail.direct;
            if (gap && gap < kPatienceMs) pieceMs = pieceMs ? (pieceMs * 3 + gap) / 4 : gap;
            f.pending.erase(p); ++f.got; f.progressed = now; done += want;
            if (f.got == f.pieces) Complete(name);
        }
        void CloseLink()   // the reader has ended or the link is given up
        {
            direct::Sock s;
            { std::lock_guard<std::mutex> lock(g_m); s = g_link; g_linkDead = true; }
            direct::Shut(s);
            if (g_reader.joinable()) g_reader.join();
            {
                std::lock_guard<std::mutex> one(g_linkSend); std::lock_guard<std::mutex> lock(g_m);
                direct::Close(s); g_link = direct::kNoSock; g_linkDead = false;
            }
            linkUp = false;
            for (auto& f : fetches) for (auto& p : f.second.pending) if (p.second) Ask(f.second, p.first, false);
        }
        // A direct link to the host while enough is left to fetch: ask for an offer, dial it beside the running transfer
        void Link(uint64_t left)
        {
            const uint64_t now = GetTickCount64();
            direct::Offer o; bool dial = false;
            {
                std::lock_guard<std::mutex> lock(g_m);
                linkUp = g_link != direct::kNoSock && !g_linkDead;
                if (g_dialFailed) { g_dialFailed = false; nextLinkAsk = now + kLinkRetryMs; }
                if (linkUp || g_dialing || linkOff || left < kLinkWorth) return;
                if (g_link != direct::kNoSock) return;   // a dead link is closed first
                if (g_haveOffer) { g_haveOffer = false; o = g_offer; dial = true; g_dialing = true; }
            }
            if (!dial)
            {
                if (now < nextLinkAsk) return;
                if (!rp::ConfigGetBool("direct", "enabled", true)) { linkOff = true; return; }
                nextLinkAsk = now + kLinkAskMs;
                { std::lock_guard<std::mutex> lock(g_m); g_linkAsked = now; }
                net::Send(net::MSG_BLOB_LINK, {});
                return;
            }
            // a session that already runs on the LAN or on the offered address gains nothing
            const std::string host = net::HostAddress();
            if (direct::IsRoutable(o.ip) && (direct::IsLan(host) || host == o.ip)) { linkOff = true; std::lock_guard<std::mutex> lock(g_m); g_dialing = false; return; }
            if (g_dialer.joinable()) g_dialer.join();
            g_dialCancel = false;
            g_dialer = std::thread(DialMain, o);
        }
        void Run(fs::path store)
        {
            while (!g_stop)
            {
                std::deque<Item> inbox; std::deque<Command> commands; bool dead;
                {
                    std::unique_lock<std::mutex> lock(g_m);
                    g_cv.wait_for(lock, std::chrono::milliseconds(50), [] { return g_stop || !g_inbox.empty() || !g_commands.empty(); });
                    inbox.swap(g_inbox); commands.swap(g_commands); g_inboxBytes = 0;
                    dead = g_linkDead && g_link != direct::kNoSock;
                    g_cv.notify_all();
                }
                if (g_stop) break;
                if (dead) { LOG("files: the direct link closed, the session link carries on"); CloseLink(); }
                for (const auto& c : commands)
                {
                    if (c.kind == 0) Begin(c.key, c.peer, c.rank, store);
                    else if (c.kind == 1) Drop(blobs::Name(c.key));
                    else if (c.kind == 3) Postpone(blobs::Name(c.key));
                    else while (!fetches.empty()) Drop(fetches.begin()->first);
                }
                for (const auto& it : inbox)
                {
                    if (it.type == net::MSG_BLOB_DATA) OnData(it);
                    else if (it.type == net::MSG_BLOB_GET)
                    {
                        if (!g_host && it.from != net::kHostPeerId) continue;
                        if (!g_host)
                        {
                            net::Reader r(it.payload); r.str(); const uint32_t size = r.u32(), offset = r.u32(); const bool overLink = r.ok && (r.u8() & kByLink);
                            if (overLink && offset == 0) uploading += size;
                            if (overLink) uploadTick = GetTickCount64();
                            if (overLink && linkUp) { std::lock_guard<std::mutex> lock(g_m); g_uploads.push_back(it.payload); g_cv.notify_all(); continue; }
                        }
                        std::vector<uint8_t> out;
                        if (Piece(it.payload, out, codec)) SendSession(it.from, net::MSG_BLOB_DATA, out);
                    }
                    else if (it.type == net::MSG_BLOB_LINK && g_host && rp::ConfigGetBool("direct", "enabled", true))
                    {
                        direct::AddServe(net::MSG_BLOB_GET, ServeLink);
                        direct::AddServe(net::MSG_BLOB_DATA, TakeLink);
                        direct::HostEnsure(SendOffer);
                        direct::HostAsk(it.from);
                    }
                }
                const uint64_t now = GetTickCount64();
                size_t inflight = 0, onLink = 0; uint64_t left = 0, bytes = 0;
                for (const auto& f : fetches)
                {
                    inflight += f.second.pending.size();
                    for (const auto& p : f.second.pending) { onLink += p.second ? 1 : 0; bytes += PieceSize(f.second.key.size, p.first); }
                    left += uint64_t(f.second.pieces - f.second.got) * kPiece;
                }
                if (uploading && now > uploadTick + kUploadMs) uploading = 0;
                if (!g_host) Link(left + uploading);
                const uint64_t patience = std::min(kPatienceMs, pieceMs * 4), resendMs = pieceMs ? std::max(kResendMs, patience) : kFirstResendMs, linkStallMs = std::max(kLinkStallMs, patience);
                if (onLink && now - lastData > linkStallMs && now - lastResend > linkStallMs)
                {
                    LOG("files: the direct link went silent, the session link carries on");
                    lastResend = now; CloseLink();
                    nextLinkAsk = now + kLinkRetryMs;
                }
                else if (inflight && now - lastData >= resendMs && now - lastResend >= resendMs)
                {
                    lastResend = now;
                    LOG("files: nothing arrived for %llu ms, asking again for %zu piece(s) of %zu file(s)", (unsigned long long)(now - lastData), inflight, fetches.size());
                    for (auto& f : fetches) { auto pending = f.second.pending; for (const auto& p : pending) Ask(f.second, p.first, p.second && linkUp); }
                }
                const size_t pieces = linkUp ? kPiecesLink : kPiecesSession;
                // about two seconds of data on the link: a file wanted Now waits behind what is asked for already
                const uint64_t window = std::min(kBytesMax, linkUp ? std::max(kBytesLink, rate * 2) : std::max(kBytesSession, rate));
                auto room = [&] { return inflight < pieces && bytes < window; };
                const bool idle = inflight == 0;
                const std::deque<std::string> turn = room() ? order : std::deque<std::string>();   // a failed Open changes order
                for (const auto& name : turn)
                {
                    if (!room()) break;
                    Fetch& f = fetches[name];
                    if (f.next >= f.key.size || !Open(name)) continue;
                    while (room() && f.next < f.key.size) { bytes += PieceSize(f.key.size, f.next); Ask(f, f.next, linkUp); f.next += kPiece; ++inflight; }
                }
                if (idle && inflight) lastData = now;   // the resend clock starts with the first request
                std::vector<std::string> stalled;
                for (const auto& f : fetches)   // progressed can be a moment later than now: added, never subtracted
                    if (!f.second.pending.empty() && (now > std::max(f.second.progressed, lastData) + (pieceMs ? kStallMs : kFirstStallMs) || now > f.second.progressed + kFetchStallMs)) stalled.push_back(f.first);
                for (const auto& name : stalled) Fail(name, "nothing arrived for too long");
                if (fetches.empty()) { done = total = rateBase = 0; rate = 0; rateTick = now; }
                else if (now - rateTick >= 1000) { rate = (done - rateBase) * 1000 / (now - rateTick); rateBase = done; rateTick = now; }
                std::lock_guard<std::mutex> lock(g_m);
                g_progress.done = done; g_progress.total = total; g_progress.rate = rate; g_progress.files = fetches.size(); g_progress.direct = linkUp;
            }
            while (!fetches.empty()) Drop(fetches.begin()->first);
        }
    };
}

namespace blobs
{
    std::string Name(const Key& k)
    {
        if (k.hash.size() != 16) return {};
        for (char c : k.hash) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return {};
        return k.hash + "-" + std::to_string(k.size);
    }
    bool Start(const fs::path& store, bool host)
    {
        Stop();
        if (store.empty()) return false;
        std::error_code ec; fs::create_directories(store, ec);
        if (!fs::is_directory(store, ec)) return false;
        // unfinished files of an earlier session
        for (const auto& e : fs::directory_iterator(store, ec)) if (e.path().extension() == L".part") { std::error_code rm; fs::remove(e.path(), rm); }
        {
            std::lock_guard<std::mutex> lock(g_m);
            g_store = store; g_provided.clear(); g_results.clear(); g_commands.clear(); g_inbox.clear(); g_uploads.clear(); g_inboxBytes = 0;
            g_progress = Progress{}; g_haveOffer = g_dialing = g_linkDead = g_dialFailed = false; g_linkAsked = 0; g_link = direct::kNoSock;
        }
        g_host = host; g_stop = false; g_dialCancel = false;
        try
        {
            if (!host) g_sender = std::thread(SenderMain);
            g_thread = std::thread([store]() noexcept { try { Worker w; w.Run(store); } catch (...) {} });
        }
        catch (...)
        {
            { std::lock_guard<std::mutex> lock(g_m); g_stop = true; g_cv.notify_all(); }
            if (g_sender.joinable()) g_sender.join();
            return false;
        }
        g_running = true;
        return true;
    }
    void Stop()
    {
        g_running = false; g_stop = true; g_dialCancel = true;
        { std::lock_guard<std::mutex> lock(g_m); g_cv.notify_all(); }
        if (g_dialer.joinable()) g_dialer.join();
        direct::Sock s;
        { std::lock_guard<std::mutex> lock(g_m); s = g_link; }
        direct::Shut(s);
        if (g_reader.joinable()) g_reader.join();
        if (g_sender.joinable()) g_sender.join();
        if (g_thread.joinable()) g_thread.join();
        { std::lock_guard<std::mutex> lock(g_m); s = g_link; }   // none when the worker closed it on its way out
        direct::Close(s);
        if (g_host) direct::HostStop(false);
        std::lock_guard<std::mutex> lock(g_m);
        g_link = direct::kNoSock; g_provided.clear(); g_results.clear(); g_commands.clear(); g_inbox.clear(); g_inboxBytes = 0; g_progress = Progress{};
    }
    bool Running() { return g_running; }
    void Provide(const Key& k, const fs::path& file)
    {
        const std::string name = Name(k); if (name.empty()) return;
        std::lock_guard<std::mutex> lock(g_m);
        if (g_provided.size() < 1000000) g_provided[name] = file;
    }
    void Want(const Key& k, uint32_t peer, Rank rank)
    {
        const std::string name = Name(k); if (name.empty() || !g_running) return;
        std::lock_guard<std::mutex> lock(g_m);
        if (!g_results.emplace(name, Result{ State::Fetching, Detail{} }).second) return;
        g_commands.push_back(Command{ 0, k, peer, rank }); g_cv.notify_all();
    }
    void Postpone(const Key& k)
    {
        const std::string name = Name(k);
        std::lock_guard<std::mutex> lock(g_m);
        auto it = g_results.find(name);
        if (it != g_results.end() && it->second.state == State::Fetching) { g_commands.push_back(Command{ 3, k, 0 }); g_cv.notify_all(); }
    }
    State Query(const Key& k, Detail* detail)
    {
        const std::string name = Name(k);
        std::lock_guard<std::mutex> lock(g_m);
        auto it = g_results.find(name);
        if (it == g_results.end()) return State::None;
        if (detail) *detail = it->second.detail;
        return it->second.state;
    }
    void Forget(const Key& k)
    {
        const std::string name = Name(k); if (name.empty()) return;
        std::lock_guard<std::mutex> lock(g_m);
        if (g_results.erase(name)) { g_commands.push_back(Command{ 1, k, 0 }); g_cv.notify_all(); }
    }
    void Clear()
    {
        std::lock_guard<std::mutex> lock(g_m);
        g_results.clear(); g_commands.clear(); g_commands.push_back(Command{ 2, Key{}, 0 }); g_cv.notify_all();
    }
    void SetNotify(void (*fn)()) { g_notify = fn; }
    Progress Status() { std::lock_guard<std::mutex> lock(g_m); return g_progress; }
    void OnMessage(const net::Message& m)
    {
        if (!g_running || g_stop) return;
        if (m.type == net::MSG_DIRECT_OFFER)
        {
            if (g_host || m.from != net::kHostPeerId) return;
            net::Reader r(m.payload);
            direct::Offer o; o.ip = r.str(); o.port = r.u16(); o.token = r.blob();
            if (!r.ok || !o.port || o.token.empty()) return;
            const uint8_t mode = r.u8(); o.mode = r.ok && mode == 1 ? 1 : 0;
            std::lock_guard<std::mutex> lock(g_m);
            // only the offer this side asked for: a punched endpoint serves one dial
            if (!g_linkAsked || GetTickCount64() - g_linkAsked > kOfferMs) return;
            g_linkAsked = 0; g_offer = o; g_haveOffer = true; g_cv.notify_all();
            return;
        }
        if (m.type != net::MSG_BLOB_GET && m.type != net::MSG_BLOB_DATA && m.type != net::MSG_BLOB_LINK) return;
        if (m.payload.size() > kPiece + 4096) return;
        std::lock_guard<std::mutex> lock(g_m);
        if (g_inboxBytes + m.payload.size() > kInboxBytes) return;   // asked again after kResendMs
        g_inboxBytes += m.payload.size();
        g_inbox.push_back(Item{ m.type, m.from, m.payload, false });
        g_cv.notify_all();
    }
}
