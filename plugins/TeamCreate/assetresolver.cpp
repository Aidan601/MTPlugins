#include <windows.h>
#include "assetresolver.h"
#include <algorithm>
#include <functional>
#include <sstream>
#include <stdexcept>

namespace assetfiles
{
    std::set<std::string> ModelMaterials(const std::string& bytes)
    {
            std::set<std::string> out; std::string data = ModelText(bytes);
            if (bytes.compare(0, 5, "*LZ4*") == 0)
            {
                // XMODEL_BIN MATERIAL record: four-byte aligned u16 0xA700, u16 index, then three strings (material name, shading model, texture).
                // Each string is NUL-terminated and padded with NULs to the next four-byte boundary (length 3 mod 4: one NUL, any other length: two to four).
                for (size_t p = 0; p + 8 < data.size(); p += 4)
                {
                    if (uint8_t(data[p]) != 0 || uint8_t(data[p + 1]) != 0xa7 || uint8_t(data[p + 3]) > 3) continue;
                    size_t end = data.find('\0', p + 4); if (end == std::string::npos || end - p - 4 > 127) continue;
                    std::string name = Lower(data.substr(p + 4, end - p - 4));
                    if (!SafeRelative(name)) continue;
                    size_t shaderBegin = (end + 1 + 3) & ~size_t(3); if (shaderBegin >= data.size()) continue;
                    size_t shader = data.find('\0', shaderBegin); if (shader == std::string::npos || shader == shaderBegin || shader - shaderBegin > 64) continue;
                    bool printable = true; for (size_t j = shaderBegin; j < shader; ++j) if (uint8_t(data[j]) < 32 || uint8_t(data[j]) > 126) printable = false;
                    if (printable) out.insert("material:" + name);
                }
            }
            else
            {
                std::istringstream lines(data); std::string line;
                while (std::getline(lines, line))
                {
                    std::istringstream fields(line); std::string kind; fields >> kind;
                    if (kind != "MATERIAL") continue;
                    size_t begin = line.find('"'), end = begin == std::string::npos ? begin : line.find('"', begin + 1);
                    if (end != std::string::npos) { auto name = Lower(line.substr(begin + 1, end - begin - 1)); if (SafeRelative(name)) out.insert("material:" + name); }
                }
            }
            return out;
    }
    namespace
    {
        std::string Normalize(std::string s)
        {
            s = Lower(s);
            for (size_t p; (p = s.find("//")) != std::string::npos;) s.erase(p, 1);
            return s;
        }
        bool SourcePath(const std::string& path)
        {
            if (!SafeRelative(path)) return false;
            std::string ext = Lower(fs::u8path(path).extension().u8string());
            // Source data only. Neither executables nor engine configuration can be shared.
            static const std::set<std::string> extensions = {".xmodel_bin", ".xmodel_export", ".xanim_bin", ".xanim_export", ".tga", ".tif", ".tiff", ".dds", ".png", ".jpg", ".jpeg", ".exr", ".hdr", ".wav", ".flac", ".fbx", ".obj", ".smd", ".xmodel_json"};
            return extensions.count(ext) != 0;
        }
    }
    struct Resolver::Impl
    {
        fs::path root;
        HMODULE library = nullptr; void* db = nullptr;
        int (*open)(const char*, void**, int, const char*) = nullptr;
        int (*close)(void*) = nullptr;
        int (*prepare)(void*, const char*, int, void**, const char**) = nullptr;
        int (*bind)(void*, int, const char*, int, void(*)(void*)) = nullptr;
        int (*step)(void*) = nullptr;
        const unsigned char* (*column)(void*, int) = nullptr;
        int (*finalize)(void*) = nullptr;
        struct CachedGdt { int64_t time = 0; uint64_t size = 0; std::vector<Block> blocks; std::string error; };
        std::map<std::string, CachedGdt> gdts;
        struct CachedFile { int64_t time; uint64_t size; File file; std::set<std::string> materials; };
        std::map<std::string, CachedFile> files;
        // An asset as last worked out, with everything it was worked out from
        struct Known
        {
            bool found = false; Asset asset; uint64_t serial = 0, at = 0, epoch = 0; std::string version;
            std::map<std::string, std::string> lookups;                         // id -> GDT ("" = not defined)
            std::map<std::string, std::pair<int64_t, uint64_t>> stamps;         // file -> write time, size
        };
        std::map<std::string, Known> known; uint64_t serials = 0, epoch = 0; Known* recording = nullptr;
        std::map<std::string, std::string> lookups; std::string lookupsOf;      // id -> GDT, of one version of gdt.db
        std::string version; uint64_t versionAt = 0;
        struct Stat { int64_t time = 0; uint64_t size = 0, at = 0; bool there = false; };
        std::map<std::string, Stat> stats;                                      // looked at within the last second
        HashCache* hashes = nullptr; std::string base;                          // base: the root as Normalize gives it, with a slash
        // SQLite's own counter of commits by other connections
        const std::string& Version()
        {
            if (!version.empty() && GetTickCount64() - versionAt < 250) return version;
            versionAt = GetTickCount64(); void* stmt = nullptr; std::string v;
            if (prepare(db, "PRAGMA data_version", -1, &stmt, nullptr) == 0 && step(stmt) == 100) { const unsigned char* c = column(stmt, 0); if (c) v = reinterpret_cast<const char*>(c); }
            if (stmt) finalize(stmt);
            version = v.empty() ? "t" + std::to_string(GetTickCount64() / 5000) : v;
            if (lookupsOf != version) { lookups.clear(); lookupsOf = version; }
            return version;
        }
        const Stat& StatOf(const std::string& path)
        {
            Stat& s = stats[path]; if (s.at && GetTickCount64() - s.at < 1000) return s;
            WIN32_FILE_ATTRIBUTE_DATA a; s = Stat(); s.at = GetTickCount64();
            if (GetFileAttributesExW(Under(root, path).c_str(), GetFileExInfoStandard, &a) && !(a.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                s.there = true; s.size = uint64_t(a.nFileSizeHigh) << 32 | a.nFileSizeLow;
                s.time = int64_t(uint64_t(a.ftLastWriteTime.dwHighDateTime) << 32 | a.ftLastWriteTime.dwLowDateTime);
            }
            return s;
        }
        void Uses(const std::string& path, const Stat& s) { if (recording) recording->stamps[path] = {s.time, s.size}; }
        bool StillGood(Known& k)
        {
            // a file named by the definition and not on this PC may turn up later
            const bool whole = k.found && k.asset.missingFiles.empty();
            if (GetTickCount64() - k.at > (whole ? 600000ull : 30000ull) || (!whole && k.epoch != epoch)) return false;
            if (k.version != Version())
            {
                for (const auto& l : k.lookups) { auto colon = l.first.find(':'); if (Gdt(l.first.substr(colon + 1), l.first.substr(0, colon)) != l.second) return false; }
                k.version = Version();
            }
            for (const auto& s : k.stamps) { const Stat& now = StatOf(s.first); if (!now.there || now.time != s.second.first || now.size != s.second.second) return false; }
            return true;
        }
        Impl(const fs::path& r, HashCache* h) : root(r), hashes(h), base(Normalize(r.u8string()) + "/")
        {
            library = LoadLibraryW((root / L"bin/sqlite64r.dll").c_str());
            if (!library) throw std::runtime_error("cannot load BO3 sqlite64r.dll");
#define SQL_FN(member, name) member = reinterpret_cast<decltype(member)>(GetProcAddress(library, name)); if (!member) throw std::runtime_error("missing sqlite export")
            try
            {
                SQL_FN(open, "sqlite3_open_v2"); SQL_FN(close, "sqlite3_close"); SQL_FN(prepare, "sqlite3_prepare_v2");
                SQL_FN(bind, "sqlite3_bind_text"); SQL_FN(step, "sqlite3_step"); SQL_FN(column, "sqlite3_column_text"); SQL_FN(finalize, "sqlite3_finalize");
                if (open((root / L"gdtdb/gdt.db").u8string().c_str(), &db, 1 | 0x10000, nullptr) != 0) throw std::runtime_error("cannot open gdt.db read-only");
            }
            catch (...) { if (db && close) close(db); FreeLibrary(library); throw; }
#undef SQL_FN
        }
        ~Impl() { if (db) close(db); if (library) FreeLibrary(library); }
        std::string Gdt(const std::string& name, const std::string& type)
        {
            std::string id = type + ":" + name;
            Version();
            auto known = lookups.find(id);
            if (known != lookups.end()) { if (recording) recording->lookups[id] = known->second; return known->second; }
            const char* sql = "SELECT t.name FROM _entity e JOIN _gdf g ON e.FK_gdf=g.PK_id JOIN _gdt t ON e.FK_gdt=t.PK_id WHERE e.name=?1 AND g.name=?2";
            void* stmt = nullptr;
            if (prepare(db, sql, -1, &stmt, nullptr) != 0) throw std::runtime_error("gdt.db query failed");
            bind(stmt, 1, name.c_str(), -1, nullptr); bind(stmt, 2, type.c_str(), -1, nullptr);
            std::string result;
            while (step(stmt) == 100)
            {
                const unsigned char* c = column(stmt, 0); if (!c) continue;
                std::string p = Normalize(reinterpret_cast<const char*>(c));
                if (p.rfind(base, 0) == 0) p.erase(0, base.size());
                if (SafeRelative(p) && p.rfind("__streamed_assets/", 0) != 0) { result = p; break; }
            }
            finalize(stmt); lookups[id] = result; if (recording) recording->lookups[id] = result; return result;
        }
        const std::vector<Block>& Blocks(const std::string& path)
        {
            const Stat s = StatOf(path); Uses(path, s); if (!s.there) throw std::runtime_error("cannot read " + path);
            auto it = gdts.find(path);
            if (it == gdts.end() || it->second.time != s.time || it->second.size != s.size)
            {
                CachedGdt g; g.time = s.time; g.size = s.size;
                try { g.blocks = Parse(Read(Under(root, path), 64 * 1024 * 1024)); }
                catch (const std::exception& e) { g.error = std::string(e.what()) + " in " + path; }   // names the file to repair
                it = gdts.insert_or_assign(path, std::move(g)).first;
            }
            if (!it->second.error.empty()) throw std::runtime_error(it->second.error);
            return it->second.blocks;
        }
        bool Definition(const std::string& id, Block& b, std::string& gdt, std::set<std::string>& parents)
        {
            size_t colon = id.find(':'); if (colon == std::string::npos || parents.size() >= 32 || !parents.insert(id).second) return false;
            std::string type = id.substr(0, colon), name = id.substr(colon + 1); gdt = Gdt(name, type); if (gdt.empty()) return false;
            for (const auto& candidate : Blocks(gdt)) if (candidate.name == name && (candidate.type == type || candidate.type.empty()))
            {
                b = candidate;
                if (!b.parent.empty())
                {
                    Block parent; std::string unused;
                    if (!Definition(type + ":" + b.parent, parent, unused, parents)) throw std::runtime_error("missing/cyclic derived asset parent: " + id);
                    auto own = b.values; b.values = parent.values;
                    for (const auto& kv : own) b.values[kv.first] = kv.second;
                    b.parent.clear();
                }
                b.type = type; return true;
            }
            return false;
        }
        // Root-relative path of a file-valued property, empty when the value is not a file or the file is not
        // on this PC (then `missing` names it: the definition is streamed without it, mirroring this PC's state).
        std::string FilePath(const std::string& value, const std::string& type, std::string& missing)
        {
            // most values are numbers and names: only one that ends in a source extension can name a file
            static const std::set<std::string> any = {".xmodel_bin", ".xmodel_export", ".xanim_bin", ".xanim_export", ".tga", ".tif", ".tiff", ".dds", ".png", ".jpg", ".jpeg", ".exr", ".hdr", ".wav", ".flac", ".fbx", ".obj", ".smd", ".xmodel_json"};
            const size_t dot = value.rfind('.'); if (dot == std::string::npos || !any.count(Lower(value.substr(dot)))) return {};
            std::string path = Normalize(value);
            if (path.rfind(base, 0) == 0) path.erase(0, base.size());
            // Exporters often retain a developer's drive prefix, resolve only the asset-root suffix locally.
            if (path.find(':') != std::string::npos)
                for (const char* dir : {"model_export/", "texture_assets/", "source_data/", "xanim_export/", "art_assets/"})
                { auto p = path.find(std::string("/") + dir); if (p != std::string::npos) { path.erase(0, p + 1); break; } }
            // A relative reference may climb out of its base ("..\\_custom\\x\\door.xmodel_bin" next to model_export): resolve it against each base
            // the converter would use, root first so a root-relative image path wins over texture_assets.
            std::vector<std::string> bases = {""};
            for (const auto& b : ReferenceBases(type)) if (!b.empty()) bases.push_back(b);
            for (const char* b : {"texture_assets/", "source_data/"}) if (std::find(bases.begin(), bases.end(), b) == bases.end()) bases.push_back(b);
            bool fileLike = false;
            for (const auto& b : bases)
            {
                std::string p = LexicalJoin(b, path); if (p.empty() || !SourcePath(p)) continue;
                fileLike = true; if (fs::is_regular_file(Under(root, p))) return p;
            }
            if (!fileLike)
            {
                // Not resolvable under any base: only report it when it names a source file at all.
                std::string ext = Lower(fs::u8path(path).extension().u8string());
                static const std::set<std::string> sourceExt = {".xmodel_bin", ".xmodel_export", ".xanim_bin", ".xanim_export", ".tga", ".tif", ".tiff", ".dds", ".png", ".jpg", ".jpeg", ".exr", ".hdr", ".wav", ".flac", ".fbx", ".obj", ".smd", ".xmodel_json"};
                if (!sourceExt.count(ext)) return {};
            }
            missing = value; return {};
        }
    };
    Resolver::Resolver(const fs::path& root, HashCache* hashes) : impl_(new Impl(root, hashes)) {}
    std::string Resolver::Version() { return impl_->Version(); }
    void Resolver::Touched() { impl_->stats.clear(); impl_->versionAt = 0; ++impl_->epoch; }
    Resolver::~Resolver() = default;
    bool Resolver::Exists(const std::string& id)
    {
        Block b; std::string gdt; std::set<std::string> parents;
        return impl_->Definition(id, b, gdt, parents);
    }
    bool Resolver::Named(const std::string& id)
    {
        const size_t colon = id.find(':');
        return colon != std::string::npos && !impl_->Gdt(id.substr(colon + 1), id.substr(0, colon)).empty();
    }
    const Asset* Resolver::Look(const std::string& id, uint64_t* serial)
    {
        auto it = impl_->known.find(id);
        if (it == impl_->known.end() || !impl_->StillGood(it->second))
        {
            Impl::Known k; k.version = impl_->Version(); k.at = GetTickCount64(); k.serial = ++impl_->serials; k.epoch = impl_->epoch;
            struct Recording { Impl& i; ~Recording() { i.recording = nullptr; } } recording{*impl_}; impl_->recording = &k;
            k.found = Work(id, k.asset);     // throws for a definition that cannot be read, nothing is kept then
            it = impl_->known.insert_or_assign(id, std::move(k)).first;
        }
        if (serial) *serial = it->second.serial;
        return it->second.found ? &it->second.asset : nullptr;
    }
    bool Resolver::Find(const std::string& id, Asset& result)
    {
        const Asset* a = Look(id); if (!a) return false;
        result = *a; return true;
    }
    bool Resolver::Work(const std::string& id, Asset& result)
    {
        Asset a; std::set<std::string> parents;
        if (!impl_->Definition(id, a.block, a.gdt, parents)) return false;
        std::set<std::string> dependencies, paths, materials, undefined;
        std::map<std::string, std::string> overrides;   // xmodel skinOverride: "from to" pairs
        auto add = [&](const std::string& type, const std::string& value)
        {
            for (const auto& token : Tokens(value)) if (!impl_->Gdt(token, type).empty()) dependencies.insert(type + ":" + token);
        };
        auto words = [](std::string values)
        {
            for (const char* esc : {"\\r", "\\n"}) for (size_t p; (p = values.find(esc)) != std::string::npos;) values.replace(p, 2, " ");
            std::vector<std::string> out; std::istringstream in(Lower(values)); std::string w;
            while (in >> w) out.push_back(w);
            return out;
        };
        for (const auto& kv : a.block.values)
        {
            std::string key = Lower(kv.first), lost, path = impl_->FilePath(kv.second, a.block.type, lost);
            if (!path.empty()) { a.paths[kv.first] = path; paths.insert(path); }
            if (!lost.empty()) a.missingFiles.push_back(lost);
            if (a.block.type == "material" && key.find("map") != std::string::npos) add("image", kv.second);
            if (a.block.type == "image" && key.rfind("compositeimage", 0) == 0) add("image", kv.second);
            if (a.block.type == "ssi" && key == "skyboxmodel") add("xmodel", kv.second);
            if (a.block.type == "ssi" && key == "suncookielightdefname") add("light", kv.second);
            if (a.block.type == "xmodel")
            {
                // The model's materials: the GDT "materials" list and the names inside the export, with "skinOverride" ("from to" pairs) applied,
                // so an overridden material is not a dependency (a stock skybox override would otherwise pull a 201 MB image).
                if (key == "skinoverride") { auto w = words(kv.second); for (size_t i = 0; i + 1 < w.size(); i += 2) overrides[w[i]] = w[i + 1]; }
                else if (key == "materials" || key.find("material") != std::string::npos) { for (const auto& w : words(kv.second)) materials.insert(w); }
                if (key == "hitboxmodel" || (key.rfind("submodel", 0) == 0 && key.find("name") != std::string::npos)) add("xmodel", kv.second);
            }
        }
        for (const auto& path : paths)
        {
            const Impl::Stat s = impl_->StatOf(path); if (!s.there) throw std::runtime_error("cannot read " + path);
            impl_->Uses(path, s);
            auto cached = impl_->files.find(path);
            if (cached == impl_->files.end() || cached->second.time != s.time || cached->second.size != s.size)
            {
                const fs::path p = Under(impl_->root, path); std::string value;   // the hash, then the model's materials, comma separated
                Impl::CachedFile c{s.time, s.size, {path, {}, uint32_t(s.size)}, {}};
                if (impl_->hashes && impl_->hashes->Get('s', p, s.size, s.time, value) && value.size() >= 16)
                {
                    c.file.hash = value.substr(0, 16);
                    for (size_t at = 16; at < value.size();) { size_t end = std::min(value.find(',', at + 1), value.size()); c.materials.insert(value.substr(at + 1, end - at - 1)); at = end; }
                }
                else
                {
                    std::string bytes = Read(p); c.file.hash = Hash(bytes); c.file.size = uint32_t(bytes.size());
                    if (path.find(".xmodel_bin") != std::string::npos || path.find(".xmodel_export") != std::string::npos)
                        c.materials = ModelMaterials(bytes);
                    value = c.file.hash; bool plain = bytes.size() == s.size;
                    for (const auto& m : c.materials) { plain = plain && m.find(',') == std::string::npos; value += "," + m; }
                    if (impl_->hashes && plain) impl_->hashes->Put('s', p, s.size, s.time, value);
                }
                impl_->files[path] = std::move(c);
            }
            const auto& c = impl_->files.at(path); a.files.push_back(c.file);
            for (const auto& m : c.materials) materials.insert(m.substr(m.find(':') + 1));
        }
        for (const auto& m : materials)
        {
            auto o = overrides.find(m); const std::string& effective = o == overrides.end() ? m : o->second;
            if (!SafeRelative(effective)) continue;
            if (!impl_->Gdt(effective, "material").empty()) dependencies.insert("material:" + effective); else undefined.insert("material:" + effective);
        }
        dependencies.erase(id); a.dependencies.assign(dependencies.begin(), dependencies.end());
        a.undefined.assign(undefined.begin(), undefined.end()); result = std::move(a); return true;
    }
    std::set<std::string> Resolver::References(const std::string& mapText)
    {
        std::set<std::string> out;
        for (const auto& t : Tokens(mapText))
            for (const char* type : {"xmodel", "material"})
                if (!impl_->Gdt(t, type).empty()) out.insert(std::string(type) + ":" + t);
        for (const auto& id : LightingReferences(mapText))
        {
            const size_t colon = id.find(':');
            if (!impl_->Gdt(id.substr(colon + 1), id.substr(0, colon)).empty()) out.insert(id);
        }
        return out;
    }
    std::vector<std::string> Resolver::Bytes(const Asset& asset)
    {
        std::vector<std::string> result;
        for (const auto& f : asset.files)
        {
            auto bytes = Read(Under(impl_->root, f.path));
            if (Hash(bytes) != f.hash) throw std::runtime_error("source changed during asset transfer; retrying");
            result.push_back(std::move(bytes));
        }
        return result;
    }
}
