#include <algorithm>
#include <cstring>
#include "syncrepair.h"

using namespace mapmodel;

namespace
{
    const Entity* WorldOf(const Model& m) { for (const auto& e : m.entities) if (e.classname == "worldspawn") return &e; return nullptr; }
    Entity*       WorldOf(Model& m)       { for (auto& e : m.entities) if (e.classname == "worldspawn") return &e; return nullptr; }

    std::string Apply(const syncrepair::TextFn& f, const std::string& s) { return f ? f(s) : s; }

    uint64_t Mix(uint64_t h) { h ^= h >> 32; h *= 0xd6e8feb86659fd93ull; h ^= h >> 32; h *= 0xd6e8feb86659fd93ull; return h ^ (h >> 32); }

    // Part of the protocol: every build must produce the same value
    uint64_t Hash(const std::string& s, uint64_t seed)
    {
        uint64_t h = seed ^ (uint64_t(s.size()) * 0x9e3779b97f4a7c15ull);
        size_t i = 0;
        for (; i + 8 <= s.size(); i += 8) { uint64_t v; memcpy(&v, s.data() + i, 8); h = (h ^ v) * 0x9fb21c651e98df25ull; h ^= h >> 32; }
        uint64_t tail = 0;
        if (i < s.size()) memcpy(&tail, s.data() + i, s.size() - i);
        h = Mix((h ^ tail) * 0x9fb21c651e98df25ull);
        return h ? h : 1;                              // 0 means "no such object"
    }

    size_t Bucket(const std::string& key) { return size_t(Hash(key, 7) % syncrepair::kBuckets); }

    void PutU64(net::Writer& w, uint64_t v) { w.u32(uint32_t(v)); w.u32(uint32_t(v >> 32)); }
    uint64_t GetU64(net::Reader& r) { uint64_t lo = r.u32(); return lo | (uint64_t(r.u32()) << 32); }
}

namespace syncrepair
{
    bool Merge(Model& m, uint16_t type, const std::vector<uint8_t>& payload, std::set<std::string>& touched, MergeContext& cx)
    {
        net::Reader r(payload);
        auto isRemoteWorld = [&](const std::string& g) { return cx.worldGuids && cx.worldGuids->count(g) != 0; };
        switch (type)
        {
        case net::MSG_ENTITY_UPSERT:
        {
            std::string scope = r.str(); std::string guid = r.str(); uint32_t order = r.u32(); std::string header = Apply(cx.localize, r.blob());
            if (!r.ok || guid.empty()) return false;
            if (ClassnameOfHeader(header) == "worldspawn")
            {
                if (cx.worldGuids) cx.worldGuids->insert(guid);
                Entity* w = WorldOf(m);
                if (!w) return false;
                std::string h = ReplaceGuid(header, w->guid);
                if (h == w->header) return false;
                w->header = h;
                touched.insert(w->guid);
                cx.worldKeysChanged = true;
                return true;                           // never a second worldspawn
            }
            Entity* e = m.FindEntity(guid);
            if (e) { e->header = header; e->classname = ClassnameOfHeader(header); }
            else
            {
                Entity ne; ne.guid = guid; ne.header = header; ne.classname = ClassnameOfHeader(header);
                size_t at = order < m.entities.size() ? order : m.entities.size();
                m.entities.insert(m.entities.begin() + at, ne);
            }
            touched.insert(guid);
            return true;
        }
        case net::MSG_BRUSH_UPSERT:
        {
            std::string scope = r.str(); std::string entGuid = r.str(); std::string guid = r.str(); std::string text = r.blob();
            if (!r.ok || guid.empty()) return false;
            Entity* w = WorldOf(m);
            if (w && (entGuid == w->guid || isRemoteWorld(entGuid))) entGuid = w->guid;
            Entity* owner = nullptr;
            Brush* b = m.FindBrush(guid, &owner);
            if (b && owner && owner->guid == entGuid) { b->text = text; touched.insert(guid); return true; }
            Entity* e = m.FindEntity(entGuid);
            if (!e) return false;                      // the repair round brings the entity and then its brushes
            if (b) m.RemoveBrush(guid);
            e->brushes.push_back(Brush{ guid, text });
            touched.insert(guid);
            return true;
        }
        case net::MSG_DELETE:
        {
            std::string scope = r.str(); uint8_t kind = r.u8(); std::string guid = r.str();
            if (!r.ok) return false;
            Entity* w = WorldOf(m);
            if (kind == 0 && ((w && w->guid == guid) || isRemoteWorld(guid))) return false;
            if (kind == 0) m.RemoveEntity(guid); else m.RemoveBrush(guid);
            touched.insert(guid);
            return true;
        }
        default: return false;
        }
    }

    // ---- hashes ----
    uint64_t EntityHash(const Entity& e, const TextFn& wire)
    {
        return Hash(Apply(wire, e.classname == "worldspawn" ? ReplaceGuid(e.header, "world") : e.header), 1);
    }
    uint64_t BrushHash(const Entity& owner, const Brush& b)
    {
        return Hash(b.text, Hash(owner.classname == "worldspawn" ? std::string("world") : owner.guid, 2));
    }

    Index BuildIndex(const Model& m, const TextFn& wire, bool withWorld)
    {
        Index ix;
        size_t n = m.entities.size(); for (const auto& e : m.entities) n += e.brushes.size();
        ix.reserve(n);
        for (const auto& e : m.entities)
        {
            const bool world = e.classname == "worldspawn";
            if (world ? withWorld : !e.guid.empty()) ix.emplace(world ? std::string("w") : "e" + e.guid, Object{ &e, nullptr, EntityHash(e, wire) });
            for (const auto& b : e.brushes) if (!b.guid.empty()) ix.emplace("b" + b.guid, Object{ &e, &b, BrushHash(e, b) });
        }
        return ix;
    }

    Digest MakeDigest(const Index& ix)
    {
        Digest d; d.objects = uint32_t(ix.size());
        for (const auto& kv : ix) d.sum[Bucket(kv.first)] += Mix(Hash(kv.first, 3) ^ kv.second.hash);
        return d;
    }

    uint64_t Fold(const Digest& d)
    {
        uint64_t h = d.objects;
        for (uint64_t v : d.sum) h = Mix(h ^ v) + 1;
        return h;
    }

    // ---- check and repair ----
    std::vector<uint8_t> WriteDigest(const std::string& scope, const Digest& d)
    {
        net::Writer w; w.str(scope); w.u32(d.objects); w.u16(uint16_t(kBuckets));
        for (uint64_t v : d.sum) PutU64(w, v);
        return w.buf;
    }
    bool ReadDigest(const std::vector<uint8_t>& payload, std::string& scope, Digest& d)
    {
        net::Reader r(payload); scope = r.str(); d.objects = r.u32();
        if (r.u16() != kBuckets) return false;
        for (auto& v : d.sum) v = GetU64(r);
        return r.ok;
    }

    static std::vector<uint8_t> QueryOf(const std::string& scope, const Index& mine, const std::array<uint8_t, kBuckets / 8>& mask)
    {
        net::Writer w; w.str(scope);
        for (uint8_t b : mask) w.u8(b);
        std::vector<std::pair<const std::string*, uint64_t>> rows;
        for (const auto& kv : mine) { size_t b = Bucket(kv.first); if (mask[b / 8] & (1 << (b % 8))) rows.push_back({ &kv.first, kv.second.hash }); }
        w.u32(uint32_t(rows.size()));
        for (const auto& row : rows) { w.str(*row.first); PutU64(w, row.second); }
        return w.buf;
    }
    std::vector<uint8_t> WriteQuery(const std::string& scope, const Index& mine, const Digest& host)
    {
        const Digest d = MakeDigest(mine);
        std::array<uint8_t, kBuckets / 8> mask{};
        bool any = false;
        for (size_t i = 0; i < kBuckets; ++i) if (d.sum[i] != host.sum[i]) { mask[i / 8] |= uint8_t(1 << (i % 8)); any = true; }
        return any ? QueryOf(scope, mine, mask) : std::vector<uint8_t>();
    }
    std::vector<uint8_t> WriteFullQuery(const std::string& scope, const Index& mine)
    {
        std::array<uint8_t, kBuckets / 8> mask; mask.fill(0xff);
        return QueryOf(scope, mine, mask);
    }

    std::vector<uint8_t> WritePrefabList(const std::string& scope, const std::vector<PrefabRow>& rows)
    {
        net::Writer w; w.str(scope); w.u32(uint32_t(rows.size()));
        for (const auto& r : rows) { w.str(r.key); w.u32(r.objects); PutU64(w, r.hash); w.u8(r.flags); }
        return w.buf;
    }
    bool ReadPrefabList(const std::vector<uint8_t>& payload, std::string& scope, std::vector<PrefabRow>& rows)
    {
        net::Reader r(payload); scope = r.str(); const uint32_t n = r.u32();
        rows.clear();
        for (uint32_t i = 0; i < n && r.ok; ++i)
        {
            PrefabRow p; p.key = r.str(); p.objects = r.u32(); p.hash = GetU64(r); p.flags = r.u8();
            // the key becomes a file name here
            if (r.ok && p.key.rfind("_prefabs/", 0) == 0 && p.key.find("..") == std::string::npos && p.key.find(':') == std::string::npos) rows.push_back(std::move(p));
        }
        return r.ok;
    }

    std::vector<uint8_t> AnswerQuery(const std::vector<uint8_t>& query, const std::string& scope, const Model& m, const TextFn& wire)
    {
        net::Reader r(query); r.str();
        std::array<uint8_t, kBuckets / 8> mask{};
        for (auto& b : mask) b = r.u8();
        uint32_t n = r.u32();
        std::unordered_map<std::string, uint64_t> theirs;
        for (uint32_t i = 0; i < n && r.ok; ++i) { std::string k = r.str(); uint64_t h = GetU64(r); if (r.ok) theirs.emplace(std::move(k), h); }
        if (!r.ok) return {};
        const Index ix = BuildIndex(m, wire);
        net::Writer items; uint32_t count = 0;
        auto differs = [&](const std::string& key, uint64_t& hash)
        {
            size_t b = Bucket(key);
            if (!(mask[b / 8] & (1 << (b % 8)))) return false;
            auto mine = ix.find(key); auto it = theirs.find(key);
            if (mine == ix.end()) return false;
            hash = mine->second.hash;
            return it == theirs.end() || it->second != hash;
        };
        auto put = [&](uint16_t type, const std::string& key, uint64_t hash, const std::vector<uint8_t>& op)
        { items.u16(type); items.str(key); PutU64(items, hash); items.blob(std::string(op.begin(), op.end())); ++count; };
        // model order: an entity comes before its brushes
        for (size_t i = 0; i < m.entities.size(); ++i)
        {
            const Entity& e = m.entities[i]; uint64_t h = 0;
            if (e.classname != "worldspawn" && differs("e" + e.guid, h))
            { net::Writer w; w.str(scope); w.str(e.guid); w.u32(uint32_t(i)); w.blob(Apply(wire, e.header)); put(net::MSG_ENTITY_UPSERT, "e" + e.guid, h, w.buf); }
            for (const auto& b : e.brushes)
                if (differs("b" + b.guid, h))
                { net::Writer w; w.str(scope); w.str(e.guid); w.str(b.guid); w.blob(b.text); put(net::MSG_BRUSH_UPSERT, "b" + b.guid, h, w.buf); }
        }
        for (const auto& kv : theirs) if (!ix.count(kv.first)) put(0, kv.first, 0, {});
        if (!count) return {};
        const Entity* world = WorldOf(m);
        net::Writer w; w.str(scope); w.str(world ? world->guid : std::string()); w.u32(count);
        w.buf.insert(w.buf.end(), items.buf.begin(), items.buf.end());
        return w.buf;
    }

    bool ReadRepair(const std::vector<uint8_t>& payload, std::string& scope, std::string& worldGuid, std::vector<RepairItem>& items)
    {
        net::Reader r(payload); scope = r.str(); worldGuid = r.str(); uint32_t n = r.u32();
        items.clear();
        for (uint32_t i = 0; i < n && r.ok; ++i)
        {
            RepairItem it; it.type = r.u16(); it.key = r.str(); it.hash = GetU64(r); std::string op = r.blob();
            it.payload.assign(op.begin(), op.end());
            if (r.ok && (it.type == 0 || it.type == net::MSG_ENTITY_UPSERT || it.type == net::MSG_BRUSH_UPSERT) && it.key.size() > 1) items.push_back(std::move(it));
        }
        return r.ok;
    }

    bool TryLimit::Allow(const std::string& key, uint64_t hash)
    {
        auto& t = tries[key];
        if (t.first != hash) t = { hash, 0 };
        return ++t.second <= 3;
    }

    // ---- join ----
    void SentLog::Reset(const Index& ix)
    {
        Clear();
        for (const auto& kv : ix) last.emplace(kv.first, kv.second.hash);
    }
    void SentLog::Local(const std::string& key, uint64_t hash, uint64_t now)
    {
        auto it = last.find(key);
        const uint64_t before = it == last.end() ? 0 : it->second;
        if (before == hash) return;
        Remote(key, hash);
        touched[key] = now;
        recent[key].push_back({ now, before });
        if (now - pruned < 60000) return;
        pruned = now;
        for (auto r = recent.begin(); r != recent.end();)
        {
            auto& v = r->second;
            v.erase(std::remove_if(v.begin(), v.end(), [&](const auto& x) { return now - x.first > 120000; }), v.end());
            if (v.empty()) r = recent.erase(r); else ++r;
        }
        for (auto t = touched.begin(); t != touched.end();) if (now - t->second > 120000) t = touched.erase(t); else ++t;
    }
    bool SentLog::TouchedSince(const std::string& key, uint64_t tick) const
    {
        auto it = touched.find(key);
        return it != touched.end() && it->second >= tick;
    }
    Earlier SentLog::Unconfirmed(uint64_t since) const
    {
        Earlier out;
        for (const auto& kv : recent) for (const auto& x : kv.second) if (x.first >= since) out[kv.first].insert(x.second);
        return out;
    }

    JoinResult Join(const Model& base, const Model& local, const Model& host, const Earlier& earlier, const TextFn& wire)
    {
        JoinResult out;
        const Index B = BuildIndex(base, wire, true), L = BuildIndex(local, wire, true), H = BuildIndex(host, wire, true);
        auto hashOf = [](const Index& ix, const std::string& k) { auto it = ix.find(k); return it == ix.end() ? uint64_t(0) : it->second.hash; };
        std::set<std::string> keep, lost;              // keep: this PC's version wins (0 = its deletion)
        auto decide = [&](const std::string& k)
        {
            const uint64_t l = hashOf(L, k), b = hashOf(B, k), h = hashOf(H, k);
            if (l == h) return;
            auto e = earlier.find(k);
            if ((l != b && h == b) || (e != earlier.end() && e->second.count(h))) keep.insert(k);
            else if (l != b) lost.insert(k);
        };
        for (const auto& kv : L) decide(kv.first);
        for (const auto& kv : H) if (!L.count(kv.first)) decide(kv.first);

        const Entity* lw = WorldOf(local); const Entity* hw = WorldOf(host);
        const std::string worldGuid = lw ? lw->guid : hw ? hw->guid : std::string();
        Model& m = out.merged; m.fileHeader = host.fileHeader;
        std::unordered_map<std::string, size_t> at;    // entity guid -> index in m
        std::set<std::string> placed;                  // brush keys done
        for (const auto& he : host.entities)
        {
            Entity e; e.guid = he.guid; e.header = he.header; e.classname = he.classname;
            const bool world = he.classname == "worldspawn";
            const std::string ek = world ? std::string("w") : "e" + he.guid;
            if (world && !worldGuid.empty()) { e.guid = worldGuid; e.header = ReplaceGuid(e.header, worldGuid); }
            if (keep.count(ek)) { auto it = L.find(ek); if (it != L.end()) { e.header = it->second.entity->header; e.classname = it->second.entity->classname; } }
            for (const auto& hb : he.brushes)
            {
                const std::string bk = "b" + hb.guid;
                if (!keep.count(bk)) { e.brushes.push_back(hb); continue; }
                auto it = L.find(bk);
                if (it == L.end()) continue;           // deleted here
                const Entity* lo = it->second.entity;
                if (world ? lo->classname == "worldspawn" : lo->guid == he.guid) { e.brushes.push_back(*it->second.brush); placed.insert(bk); }
            }
            at[e.guid] = m.entities.size();
            m.entities.push_back(std::move(e));
        }
        for (const auto& le : local.entities)
        {
            const std::string ek = "e" + le.guid;
            if (le.classname == "worldspawn" || at.count(le.guid) || !keep.count(ek)) continue;
            at[le.guid] = m.entities.size();
            m.entities.push_back(Entity{ le.guid, le.header, {}, le.classname });
        }
        for (const auto& le : local.entities)
            for (const auto& lb : le.brushes)
            {
                const std::string bk = "b" + lb.guid;
                if (!keep.count(bk) || !placed.insert(bk).second) continue;
                auto it = at.find(le.classname == "worldspawn" ? worldGuid : le.guid);
                if (it != at.end()) m.entities[it->second].brushes.push_back(lb);
                else { keep.erase(bk); lost.insert(bk); }     // its entity is gone on the host
            }
        // entities deleted here go, unless a brush of theirs changed on the host meanwhile
        for (size_t i = m.entities.size(); i-- > 0;)
        {
            const std::string ek = "e" + m.entities[i].guid;
            if (m.entities[i].classname == "worldspawn" || !keep.count(ek) || L.count(ek)) continue;
            if (m.entities[i].brushes.empty()) m.entities.erase(m.entities.begin() + i);
            else { keep.erase(ek); lost.insert(ek); }
        }
        out.send.assign(keep.begin(), keep.end());
        // entities before their brushes
        std::stable_sort(out.send.begin(), out.send.end(), [](const std::string& a, const std::string& b) { return (a[0] == 'b') < (b[0] == 'b'); });
        out.lost.assign(lost.begin(), lost.end());
        return out;
    }
}
