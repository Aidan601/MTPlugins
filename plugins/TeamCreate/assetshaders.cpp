#include "assetshaders.h"
#include <windows.h>
#include <deque>
#include <sstream>
namespace assetfiles
{
    namespace
    {
        const char* const kTechsets[2] = {"share/raw/techsetdefs_stable", "share/raw/techsetdefs_stable_toolsgfx"};
        const char* const kSources[2] = {"share/raw/shaders_stable", "share/raw/shaders_stable_toolsgfx"};
        const std::string kExt = ".techsetdef";
        bool In(const std::string& path, const char* folder) { return path.rfind(std::string(folder) + "/", 0) == 0; }
        std::string FileName(const std::string& path) { return path.substr(path.rfind('/') + 1); }
        std::string TechsetFile(std::string name)
        {
            name = Lower(name);
            if (name.size() < kExt.size() || name.compare(name.size() - kExt.size(), kExt.size(), kExt) != 0) name += kExt;
            return FileName(name);
        }
        // The quoted names after #include, and after source = in a techset. Comments are skipped, line by line
        void Names(const std::string& text, std::vector<std::string>& includes, std::vector<std::string>& sources)
        {
            std::istringstream in(text); std::string line;
            while (std::getline(in, line))
            {
                line = line.substr(0, line.find("//")); size_t at = line.find_first_not_of(" \t"); if (at == std::string::npos) continue;
                auto quoted = [&](size_t from) -> std::string
                {
                    const size_t a = line.find_first_of("\"<", from); if (a == std::string::npos) return {};
                    const size_t b = line.find_first_of("\">", a + 1); return b == std::string::npos ? std::string() : line.substr(a + 1, b - a - 1);
                };
                if (line[at] == '#')
                {
                    at = line.find_first_not_of(" \t", at + 1); if (at == std::string::npos || line.compare(at, 7, "include") != 0) continue;
                    std::string n = quoted(at + 7); if (!n.empty()) includes.push_back(n); continue;
                }
                for (at = line.find("source"); at != std::string::npos; at = line.find("source", at + 6))
                {
                    const size_t eq = line.find_first_not_of(" \t", at + 6); if (eq == std::string::npos || line[eq] != '=') continue;
                    std::string n = quoted(eq); if (!n.empty()) sources.push_back(n);
                }
            }
            for (auto* list : {&includes, &sources}) for (auto& n : *list) std::replace(n.begin(), n.end(), '\\', '/');
        }
    }
    bool ShaderPath(const std::string& path)
    {
        if (!SafeRelative(path)) return false;
        const std::string p = Lower(path), ext = fs::u8path(p).extension().u8string();
        if (In(p, kTechsets[0]) || In(p, kTechsets[1])) return ext == kExt;
        return (In(p, kSources[0]) || In(p, kSources[1])) && (ext == ".hlsl" || ext == ".hlsli" || ext == ".h");
    }
    void Shaders::Index()
    {
        if (indexed_ && GetTickCount64() - indexed_ < 60000) return;
        indexed_ = GetTickCount64();
        for (int t = 0; t < 2; ++t)
        {
            techsets_[t].clear(); std::error_code ec; const fs::path dir = Under(root_, kTechsets[t]);
            for (auto i = fs::recursive_directory_iterator(dir, ec); !ec && i != fs::recursive_directory_iterator(); i.increment(ec))
            {
                std::string rel = i->path().lexically_relative(dir).generic_u8string(), name = Lower(FileName(rel));
                if (name.size() > kExt.size() && name.compare(name.size() - kExt.size(), kExt.size(), kExt) == 0) techsets_[t].emplace(name, std::string(kTechsets[t]) + "/" + rel);
            }
        }
    }
    std::vector<File> Shaders::Files(const std::string& type)
    {
        Known& known = types_[Lower(type)];
        if (known.at && GetTickCount64() - known.at < 60000) return known.files;
        known.at = GetTickCount64(); known.files.clear(); Index();
        std::set<std::string> seen; std::deque<std::string> todo;
        for (int t = 1; t >= 0; --t) { auto i = techsets_[t].find(TechsetFile(type)); if (i != techsets_[t].end()) todo.push_back(i->second); }
        while (!todo.empty() && known.files.size() < MaxCount)
        {
            const std::string path = todo.front(); todo.pop_front(); if (!ShaderPath(path) || !seen.insert(Lower(path)).second) continue;
            std::string bytes; std::error_code ec; const fs::path p = Under(root_, path);
            if (!fs::is_regular_file(p, ec)) continue;   // stock sources are not shipped, only their compiled form
            try { bytes = Read(p, MaxSize); } catch (...) { continue; }
            known.files.push_back({path, Hash(bytes), uint32_t(bytes.size())});
            const std::string p1 = Lower(path); const int t = In(p1, kTechsets[1]) || In(p1, kSources[1]) ? 1 : 0;
            std::vector<std::string> includes, sources; Names(bytes, includes, sources);
            if (In(p1, kTechsets[t]))
            {
                for (const auto& n : includes) { auto i = techsets_[t].find(TechsetFile(n)); if (i != techsets_[t].end()) todo.push_back(i->second); }
                for (const auto& n : sources) todo.push_back(std::string(kSources[t]) + "/" + n);
            }
            else for (const auto& n : includes)
            {
                todo.push_back(LexicalJoin(path.substr(0, path.rfind('/') + 1), n)); todo.push_back(LexicalJoin(std::string(kSources[t]) + "/", n));
            }
        }
        return known.files;
    }
    std::vector<File> Shaders::Missing(const std::vector<File>& files, std::vector<std::string>* other)
    {
        Index(); std::vector<File> out;
        for (const auto& f : files)
        {
            const std::string p = Lower(f.path); std::string here = f.path; std::error_code ec;
            for (int t = 0; t < 2; ++t) if (In(p, kTechsets[t])) { auto i = techsets_[t].find(FileName(p)); if (i != techsets_[t].end()) here = i->second; }
            const fs::path at = Under(root_, here);
            if (!fs::exists(at, ec)) { out.push_back(f); continue; }
            if (other) { try { if (Hash(Read(at, 16 * MaxSize)) != f.hash) other->push_back(here); } catch (...) {} }
        }
        return out;
    }
}
