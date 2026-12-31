#include <unordered_map>
#include <chrono>
#include <mutex>
#include <windows.h>
#include "assetfiles.h"
#include "assetshaders.h"
#include <algorithm>
#include <thread>
#include <atomic>
#include <cctype>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <regex>
#include <stdexcept>

namespace assetfiles
{
    namespace
    {
        void Require(bool ok, const char* why) { if (!ok) throw std::runtime_error(why); }
        // One GDT line the way gdtdb.exe reads it: quoted strings (a backslash skips
        // the next character, escapes stay in the value) and bare ( ) [ ] are tokens, /* ends the line, anything else is ignored.
        std::vector<std::string> LineTokens(const std::string& line, bool& overflow)
        {
            std::vector<std::string> t; size_t open = std::string::npos;
            for (size_t i = 0; i < line.size(); ++i)
            {
                char c = line[i];
                if (open == std::string::npos)
                {
                    if (c == '"') open = i + 1;
                    else if (c == '(' || c == ')' || c == '[' || c == ']') t.push_back(std::string(1, c));
                    else if (c == '/' && i + 1 < line.size() && line[i + 1] == '*') break;
                }
                else if (c == '\\') ++i;
                else if (c == '"') { t.push_back(line.substr(open, i - open)); open = std::string::npos; }
                if (t.size() > 32) { overflow = true; break; }   // gdtdb's 32-slot line buffer: it stops reading the file there
            }
            return t;
        }
        std::string Quote(const std::string& value)
        {
            for (size_t i = 0; i < value.size(); ++i)
                Require(value[i] != '\0' && (value[i] != '"' || (i > 0 && value[i - 1] == '\\')), "invalid GDT value");   // an escaped quote passes through
            return "\"" + value + "\"";
        }
        // A copy of one of the user's files that a streamed asset is about to replace, read back for verification. Only such files are
        // copied, never the session's own temporary ones. The session folder appears with its first copy.
        void BackupFile(const fs::path& root, const fs::path& backup, const std::string& relative)
        {
            fs::path source = Under(root, relative);
            if (!fs::exists(source)) return;
            std::string bytes = Read(source);
            fs::path dest = Under(backup, Hash(bytes) + "/" + relative);
            if (!fs::exists(dest)) Write(dest, bytes);
            Require(Read(dest) == bytes, "asset backup verification failed");
            fs::path note = backup / "original_root.txt";
            if (!fs::exists(note)) Write(note, fs::absolute(root).lexically_normal().u8string() + "\r\n");
        }
        // Size and write time of every file this session wrote. While they match, the file is not read again before it goes
        std::mutex g_writtenMutex; std::unordered_map<std::wstring, std::pair<uint64_t, fs::file_time_type>> g_written;
        void NoteWritten(const fs::path& p)
        {
            std::error_code ec; const auto size = fs::file_size(p, ec); if (ec) return; const auto time = fs::last_write_time(p, ec); if (ec) return;
            std::lock_guard<std::mutex> lock(g_writtenMutex); g_written[p.lexically_normal().native()] = { size, time };
        }
        bool AsWritten(const fs::path& p)
        {
            std::error_code ec; const auto size = fs::file_size(p, ec); if (ec) return false; const auto time = fs::last_write_time(p, ec); if (ec) return false;
            std::lock_guard<std::mutex> lock(g_writtenMutex); auto i = g_written.find(p.lexically_normal().native());
            return i != g_written.end() && i->second.first == size && i->second.second == time;
        }
        // A file that changed since, or that something else wrote, is compared by its bytes
        std::atomic<size_t> g_rereads{0}; std::atomic<uint64_t> g_rereadBytes{0};
        std::string Reread(const fs::path& p) { const std::string bytes = Read(p); ++g_rereads; g_rereadBytes += bytes.size(); return Hash(bytes); }
        // Removes converted preview files (root-relative, under share/assetconvert) whose bytes still hash as installed,
        // a changed or missing one is left alone. Returns how many went.
        // Thousands of small files after a big map, each read before it goes: several at once, the editor may be waiting to close
        template <class F> void Together(size_t count, F each)
        {
            std::atomic<size_t> next{0};
            auto work = [&]() { for (size_t i; (i = next++) < count;) { try { each(i); } catch (...) {} } };
            std::vector<std::thread> more;
            try { for (size_t n = std::min<size_t>(7, count / 16); more.size() < n;) more.emplace_back(work); } catch (...) {}
            work(); for (auto& t : more) t.join();
        }
        size_t RemoveConverted(const fs::path& root, const std::vector<File>& files)
        {
            std::atomic<size_t> removed{0};
            Together(files.size(), [&](size_t i)
            {
                const File& f = files[i]; if (!SafeRelative(f.path) || Lower(f.path).rfind("share/assetconvert/", 0) != 0) return;
                std::error_code ec; fs::path p = Under(root, f.path);
                if (fs::is_regular_file(fs::symlink_status(p, ec)) && (AsWritten(p) || Reread(p) == f.hash) && fs::remove(p, ec)) ++removed;
            });
            return removed;
        }
        // Puts a local GDT's bytes from before the session back, when the file still is what the session last wrote
        // (nobody else edited it meanwhile). False = not done, the caller merges the hidden entries back one by one.
        bool RestorePristine(const fs::path& root, const fs::path& backup, const std::string& path, const std::string& pristine, const std::string& written)
        {
            try
            {
                fs::path target = Under(root, path), copy = Under(backup, pristine + "/" + path);
                if (!fs::exists(target) || !fs::exists(copy) || Hash(Read(target)) != written) return false;
                std::string bytes = Read(copy); if (Hash(bytes) != pristine) return false;
                Write(target, bytes); return true;
            }
            catch (...) { return false; }
        }
        // "<yyyymmdd>-<hhmmss>-<pid>-<tick>", the name assets::Start gives a session's backup folder: the only names PruneBackups removes.
        bool SessionName(const std::wstring& n)
        {
            if (n.size() < 19 || n[8] != L'-' || n[15] != L'-') return false;
            size_t dashes = 0;
            for (size_t i = 0; i < n.size(); ++i)
            {
                if (n[i] == L'-') { ++dashes; if (i + 1 == n.size() || n[i + 1] == L'-') return false; }
                else if (n[i] < L'0' || n[i] > L'9') return false;
            }
            return dashes == 3;
        }
        // Deletes a folder tree without following links: a link or junction inside is removed itself, its target left alone.
        void RemoveTree(const fs::path& dir, uint64_t& bytes)
        {
            WIN32_FIND_DATAW fd; HANDLE h = FindFirstFileW((dir / L"*").c_str(), &fd);
            if (h != INVALID_HANDLE_VALUE)
            {
                do
                {
                    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
                    fs::path p = dir / fd.cFileName; bool folder = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) { if (folder) RemoveDirectoryW(p.c_str()); else DeleteFileW(p.c_str()); }
                    else if (folder) RemoveTree(p, bytes);
                    else
                    {
                        if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p.c_str(), fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
                        if (DeleteFileW(p.c_str())) bytes += (uint64_t(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }
            RemoveDirectoryW(dir.c_str());
        }
        // An interrupted session nobody recovered yet: its root's recovery.txt still names this backup folder.
        bool Unrecovered(const fs::path& session)
        {
            try
            {
                fs::path note = session / "original_root.txt"; if (!fs::exists(note)) return false;
                std::string root = Read(note, 65536); while (!root.empty() && (root.back() == '\r' || root.back() == '\n')) root.pop_back();
                fs::path record = fs::u8path(root) / "__streamed_assets" / "recovery.txt"; if (!fs::exists(record)) return false;
                return Lower(Read(record, 16 * 1024 * 1024)).find(Lower(session.filename().u8string())) != std::string::npos;
            }
            catch (...) { return true; }   // cannot tell: leave it
        }
        // `dest`: where the file lives now, root-relative ("__streamed_assets/<path>" while streamed,
        // "teamcreate_assets/<path>" once saved)
        std::string Reference(const Asset& a, const std::string& key, const std::string& path, const std::string& dest)
        {
            std::string original = Lower(a.block.values.at(key));
            for (size_t p; (p = original.find("//")) != std::string::npos;) original.erase(p, 1);
            // The converter resolves a relative reference against the property's base directory (model_export for xmodel filenames, the root for
            // images). Keep the original's base: "..\\_custom\\x.xmodel_bin" becomes "..\\__streamed_assets\\_custom\\x.xmodel_bin",
            // an absolute original gets the type's default base.
            auto bases = ReferenceBases(a.block.type); std::string base = bases.empty() ? std::string() : bases.front();
            for (const auto& b : bases) if (LexicalJoin(b, original) == path) { base = b; break; }
            std::string prefix; for (char c : base) if (c == '/') prefix += "../";
            std::string relative = prefix + dest, escaped;
            // BO3 GDT source paths use escaped Windows separators, including in its signature cache.
            for (char c : relative) { if (c == '/') escaped += "\\\\"; else escaped += c; }
            return escaped;
        }
        std::string StreamReference(const Asset& a, const std::string& key, const std::string& path) { return Reference(a, key, path, "__streamed_assets/" + path); }
        // Empty folders under `dir` (never `dir` itself), deepest first, links are not followed.
        void PruneEmptyFolders(const fs::path& dir)
        {
            std::error_code ec; if (!fs::is_directory(dir, ec)) return;
            std::vector<fs::path> folders;
            for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec))
                if (fs::is_directory(it->symlink_status(ec))) folders.push_back(it->path());   // a link or junction is not a plain folder
            std::sort(folders.begin(), folders.end(), [](const fs::path& a, const fs::path& b) { return a.native().size() > b.native().size(); });
            for (const auto& f : folders) if (fs::is_empty(f, ec)) fs::remove(f, ec);   // remove() only takes an empty folder
        }
    }
    // Empty folders a shader file left behind, up to the shared folder itself
    static void PruneShaderFolder(fs::path p)
    {
        std::error_code ec;
        for (p = p.parent_path(); Lower(p.parent_path().filename().u8string()) != "raw" && p.has_relative_path() && fs::is_empty(p, ec) && !ec; p = p.parent_path()) if (!fs::remove(p, ec)) return;
    }
    std::string SavedPath(const std::string& path) { return path.rfind(SavedFolder + "/", 0) == 0 ? path : SavedFolder + "/" + path; }
    std::string Lower(std::string s)
    {
        for (char& c : s) { c = char(tolower(static_cast<unsigned char>(c))); if (c == '\\') c = '/'; }
        return s;
    }
    std::string LexicalJoin(const std::string& base, const std::string& relative)
    {
        if (relative.empty() || relative[0] == '/') return {};
        std::vector<std::string> parts; std::istringstream in(base + relative); std::string part;
        while (std::getline(in, part, '/'))
        {
            if (part.empty() || part == ".") continue;
            if (part == "..") { if (parts.empty()) return {}; parts.pop_back(); continue; }
            parts.push_back(part);
        }
        std::string out; for (const auto& p : parts) out += (out.empty() ? "" : "/") + p;
        return out;
    }
    std::vector<std::string> ReferenceBases(const std::string& type)
    {
        if (type == "xmodel") return {"model_export/", ""};
        if (type == "xanim") return {"xanim_export/", ""};
        return {"", "texture_assets/", "source_data/"};
    }
    std::string Hash(const std::string& bytes)
    {
        uint64_t h = 14695981039346656037ull;
        for (unsigned char c : bytes) { h ^= c; h *= 1099511628211ull; }
        std::ostringstream s; s << std::hex << std::setfill('0') << std::setw(16) << h; return s.str();
    }
    std::string Read(const fs::path& path, size_t limit)
    {
        std::ifstream f(path, std::ios::binary | std::ios::ate);
        Require(bool(f), "cannot read asset file");
        auto size = f.tellg(); Require(size >= 0 && uint64_t(size) <= limit, "asset file exceeds size limit");
        std::string data(size_t(size), '\0'); f.seekg(0);
        if (!data.empty()) f.read(&data[0], std::streamsize(data.size()));
        Require(bool(f), "short asset read"); return data;
    }
    void Write(const fs::path& path, const std::string& bytes, bool durable)
    {
        fs::create_directories(path.parent_path());
        // A short name of its own: a suffix on a long asset name can pass Windows' 260 characters where the asset itself fits
        wchar_t name[40]; swprintf_s(name, L"~rtc%x_%x.tmp", GetCurrentProcessId(), GetCurrentThreadId());
        fs::path temp = path.parent_path() / name;
        DWORD attr = GetFileAttributesW(temp.c_str());
        Require(attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_REPARSE_POINT), "asset temporary file is a reparse point");
        { std::ofstream f(temp, std::ios::binary | std::ios::trunc); Require(bool(f), path.native().size() >= MAX_PATH ? "cannot write asset file, its path is longer than Windows allows" : "cannot write asset file");
          f.write(bytes.data(), std::streamsize(bytes.size())); f.flush(); Require(bool(f), "asset write failed"); }
        // The virus scan of a new file runs in its first open. Taken here, or Radiant's main thread waits for it
        if (!durable)
        {
            HANDLE h = CreateFileW(temp.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        // gdtdb /update, Radiant or APE may have the destination open for a moment: retry for up to 5 s before giving up.
        bool moved = false;
        for (int attempt = 0; attempt < 100 && !moved; ++attempt)
        {
            moved = MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | (durable ? MOVEFILE_WRITE_THROUGH : 0)) != 0;
            DWORD error = moved ? 0 : GetLastError();
            if (!moved && error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED && error != ERROR_LOCK_VIOLATION) break;
            if (!moved) Sleep(50);
        }
        Require(moved, "cannot commit asset file");
        if (!durable) NoteWritten(path);
    }
    bool SafeRelative(const std::string& path)
    {
        if (path.empty() || path.size() > 220 || path[0] == '/' || path.find_first_of("\\:\"<>|?*\r\n\t") != std::string::npos) return false;
        std::istringstream in(path); std::string part;
        while (std::getline(in, part, '/'))
        {
            if (part.empty() || part == "." || part == ".." || part.back() == '.' || part.back() == ' ') return false;
            for (unsigned char c : part) if (c < 32 || c == 127) return false;
            std::string stem = Lower(part.substr(0, part.find('.')));
            if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
                (stem.size() == 4 && (stem.substr(0, 3) == "com" || stem.substr(0, 3) == "lpt") && stem[3] >= '0' && stem[3] <= '9')) return false;
        }
        return path.back() != '/';
    }
    fs::path Under(const fs::path& root, const std::string& relative)
    {
        Require(SafeRelative(relative), "unsafe asset path");
        // Reject junctions at every ancestor as well as the destination. The root's own folders are looked at once a second
        thread_local fs::path knownRoot, known; thread_local uint64_t knownAt = 0;
        const bool fresh = !known.empty() && knownRoot == root && GetTickCount64() - knownAt < 1000;
        fs::path path = fresh ? known : fs::absolute(root).lexically_normal();
        fs::path check;
        if (!fresh) for (const auto& part : path) { check /= part; DWORD a = GetFileAttributesW(check.c_str()); Require(a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT), "asset root crosses a reparse point"); }
        if (!fresh) { knownRoot = root; known = path; knownAt = GetTickCount64(); }
        for (const auto& part : fs::u8path(relative))
        {
            path /= part; DWORD a = GetFileAttributesW(path.c_str());
            Require(a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_REPARSE_POINT), "asset path crosses a reparse point");
        }
        return path;
    }
    // gdtdb.exe's reader, line by line: a line starting with { is skipped, one starting with } commits the open entry, two tokens
    // are a property, four a header ("name" ( "type.gdf" ) or "name" [ "parent" ]) that replaces an uncommitted entry, any other
    // line is dropped. No outer braces exist. What gdt.db holds, this reads; what it drops, gdt.db dropped too.
    std::vector<Block> Parse(const std::string& text)
    {
        static const std::regex assetName("^([a-z_]+:)?(\\[[a-z]+\\])?[a-z0-9_/@$\\-+]+$");
        std::vector<Block> out; Block open; bool named = false;
        out.reserve(size_t(std::count(text.begin(), text.end(), '}')));   // growing would copy every entry
        for (size_t pos = 0; pos < text.size();)
        {
            size_t eol = text.find_first_of("\r\n", pos); if (eol == std::string::npos) eol = text.size();
            size_t next = eol < text.size() && text[eol] == '\r' && eol + 1 < text.size() && text[eol + 1] == '\n' ? eol + 2 : std::min(eol + 1, text.size());
            size_t b = pos, e = eol; pos = next;
            while (b < e && isspace(static_cast<unsigned char>(text[b]))) ++b;
            while (e > b && isspace(static_cast<unsigned char>(text[e - 1]))) --e;
            if (b == e || text[b] == '{') continue;
            if (text[b] == '}')
            {
                if (named) { open.end = b + 1; out.push_back(std::move(open)); }
                open = Block(); named = false; continue;
            }
            bool overflow = false; auto t = LineTokens(text.substr(b, e - b), overflow);
            if (overflow) break;
            if (t.size() == 2) { if (named) open.values[t[0]] = t[1]; continue; }
            const bool plain = t.size() == 4 && t[1] == "(" && t[3] == ")", derived = t.size() == 4 && t[1] == "[" && t[3] == "]";
            if ((!plain && !derived) || !std::regex_match(t[0], assetName)) continue;
            open = Block(); open.begin = b; open.name = t[0]; named = true;
            if (derived) open.parent = Lower(t[2]);
            else { open.type = Lower(t[2]); for (size_t p; (p = open.type.find(".gdf")) != std::string::npos;) open.type.erase(p, 4); }
        }
        return out;
    }
    std::string Emit(const Block& b)
    {
        std::string out = "\t" + Quote(b.name) + (b.parent.empty() ? " ( " + Quote(b.type + ".gdf") + " )" : " [ " + Quote(b.parent) + " ]") + "\r\n\t{\r\n";
        for (const auto& p : b.values) out += "\t\t" + Quote(p.first) + " " + Quote(p.second) + "\r\n";
        return out + "\t}\r\n";
    }
    std::string Merge(const std::string& text, const Block& block, bool remove)
    {
        auto blocks = Parse(text); std::string result = text;
        size_t matches = 0;
        for (const auto& b : blocks) if (b.name == block.name && (b.type == block.type || b.type.empty())) ++matches;
        Require(matches <= 1, "ambiguous or duplicate asset entries in destination GDT; retained unchanged");
        size_t lastEnd = 0; for (const auto& b : blocks) lastEnd = std::max(lastEnd, b.end);
        const bool envelope = text.find('}', lastEnd) != std::string::npos;   // a closing brace after the last entry: insert before it
        for (auto i = blocks.rbegin(); i != blocks.rend(); ++i)
            if (i->name == block.name && (i->type == block.type || i->type.empty())) result.erase(i->begin, i->end - i->begin);
        if (!remove)
        {
            if (envelope) result.insert(result.find_last_of('}'), "\r\n" + Emit(block));
            else result += "\r\n" + Emit(block);   // no outer braces: inside the last entry's braces the header would replace that entry
        }
        return result;
    }
    std::string Append(const std::string& text, const std::vector<Block>& blocks)
    {
        if (blocks.empty()) return text;
        size_t lastEnd = 0; for (const auto& b : Parse(text)) lastEnd = std::max(lastEnd, b.end);
        std::string added; for (const auto& b : blocks) added += "\r\n" + Emit(b);
        if (text.find('}', lastEnd) == std::string::npos) return text + added;   // no outer braces, see Merge
        std::string out = text; out.insert(out.find_last_of('}'), added); return out;
    }
    std::string TakeOut(const std::string& text, const std::vector<Block>& wanted, std::vector<Block>& taken, std::vector<std::string>& why)
    {
        taken.assign(wanted.size(), Block()); why.assign(wanted.size(), std::string());
        const auto blocks = Parse(text); const size_t none = blocks.size();
        std::map<std::string, std::vector<size_t>> named; for (size_t i = 0; i < blocks.size(); ++i) named[blocks[i].name].push_back(i);
        auto parentOf = [&](size_t i)   // gdtdb's rule: the last one above
        {
            auto n = named.find(blocks[i].parent); if (n == named.end()) return none;
            auto at = std::lower_bound(n->second.begin(), n->second.end(), i); return at == n->second.begin() ? none : *--at;
        };
        auto full = [&](size_t i)
        {
            Block b = blocks[i];
            for (size_t p = i; !blocks[p].parent.empty();)
            {
                p = parentOf(p); if (p == none) return blocks[i];
                b.values.insert(blocks[p].values.begin(), blocks[p].values.end()); b.type = blocks[p].type;
            }
            b.parent.clear(); return b;
        };
        std::vector<char> out(blocks.size(), 0);
        for (size_t w = 0; w < wanted.size(); ++w)
        {
            auto n = named.find(wanted[w].name); if (n == named.end()) continue;
            size_t at = none, matches = 0;
            for (size_t i : n->second) if (!out[i] && (blocks[i].type == wanted[w].type || blocks[i].type.empty())) { at = i; ++matches; }
            if (matches > 1) { why[w] = "ambiguous local derived asset entries; retained unchanged"; continue; }
            if (at != none) { out[at] = 1; taken[w] = full(at); }
        }
        std::string result; result.reserve(text.size()); size_t pos = 0;
        for (size_t i = 0; i < blocks.size(); ++i)
        {
            const Block& b = blocks[i]; size_t p = none;
            const bool orphan = !out[i] && !b.parent.empty() && (p = parentOf(i)) != none && out[p];   // its parent leaves: it gets the values itself
            if (!out[i] && !orphan) continue;
            result.append(text, pos, b.begin - pos); pos = b.end;
            if (orphan) result += Emit(full(i));
        }
        return result.append(text, pos, std::string::npos);
    }
    std::string TakeOut(const std::string& text, const Block& block, Block& taken)
    {
        std::vector<Block> one; std::vector<std::string> why;
        std::string out = TakeOut(text, std::vector<Block>{block}, one, why); Require(why[0].empty(), why[0].c_str());
        taken = one[0]; return out;
    }
    // Asset names may start with a digit (ported packs: "0a7141f5_portal_button_blue"), plain numbers are not names.
    static bool Named(const std::string& token)
    {
        for (unsigned char c : token) if (isalpha(c) || c == '_') return true;
        return false;
    }
    std::set<std::string> Tokens(const std::string& text)
    {
        std::set<std::string> out; std::string token;
        for (unsigned char c : text)
        {
            if (isalnum(c) || c == '_' || c == '-' || c == '/' || c == '.' || c == ':') { if (token.size() < 256) token += char(tolower(c)); }
            else { if (!token.empty() && token.size() < 220 && Named(token)) out.insert(token); token.clear(); }
        }
        if (!token.empty() && token.size() < 220 && Named(token)) out.insert(token); return out;
    }
    bool StreamedType(const std::string& type)
    {
        return type == "xmodel" || type == "material" || type == "image" || type == "ssi" || type == "fog" || type == "light";
    }
    std::set<std::string> LightingReferences(const std::string& mapText)
    {
        // Keys without their light state number: ssi1, fsi_2. Read by key, short names like "default" exist in many asset types.
        static const std::map<std::string, const char*> types = {{"ssi", "ssi"}, {"wsi", "ssi"}, {"color", "ssi"}, {"vcolor", "ssi"}, {"bloom", "ssi"}, {"vbloom", "ssi"}, {"fsi", "fog"}, {"def", "light"}};
        std::set<std::string> out; size_t at = 0;
        while (at < mapText.size())
        {
            size_t end = mapText.find('\n', at); if (end == std::string::npos) end = mapText.size();
            size_t q[4]; size_t p = mapText.find_first_not_of(" \t", at); int n = 0;
            if (p < end && mapText[p] == '"')
                for (; n < 4 && (p = mapText.find('"', p)) < end; ++p) q[n++] = p;
            at = end + 1; if (n < 4) continue;
            std::string key = Lower(mapText.substr(q[0] + 1, q[1] - q[0] - 1)), value = Lower(mapText.substr(q[2] + 1, q[3] - q[2] - 1));
            while (!key.empty() && (isdigit(uint8_t(key.back())) || key.back() == '_')) key.pop_back();
            auto t = types.find(key);
            if (t != types.end() && !value.empty() && value.size() < 128 && SafeRelative(value)) out.insert(std::string(t->second) + ":" + value);
        }
        return out;
    }
    std::string ModelText(const std::string& bytes)
    {
        if (bytes.compare(0, 5, "*LZ4*") != 0) return bytes;
        Require(bytes.size() >= 9, "short model container");
        uint32_t size = 0; memcpy(&size, bytes.data() + 5, 4); Require(size <= MaxFile, "model decompression limit");
        std::string out; out.reserve(size); size_t p = 9;
        auto length = [&](size_t n) { if (n == 15) { unsigned char c; do { Require(p < bytes.size(), "short LZ4 length"); c = bytes[p++]; n += c; Require(n <= size, "LZ4 length limit"); } while (c == 255); } return n; };
        while (p < bytes.size())
        {
            unsigned char token = bytes[p++]; size_t literals = length(token >> 4);
            Require(literals <= bytes.size() - p && literals <= size - out.size(), "invalid LZ4 literals");
            out.append(bytes, p, literals); p += literals; if (p == bytes.size()) break;
            Require(p + 2 <= bytes.size(), "short LZ4 offset");
            size_t offset = uint8_t(bytes[p]) | (size_t(uint8_t(bytes[p + 1])) << 8); p += 2;
            size_t count = length(token & 15) + 4;
            Require(offset && offset <= out.size() && count <= size - out.size(), "invalid LZ4 match");
            while (count--) out += out[out.size() - offset];
        }
        Require(out.size() == size, "model decompression size mismatch"); return out;
    }
    Pruned PruneBackups(const fs::path& all, const fs::path& current, unsigned days, unsigned keep)
    {
        Pruned out; if (!days) return out;
        std::vector<std::wstring> names; std::error_code ec;
        for (auto it = fs::directory_iterator(all, ec); !ec && it != fs::directory_iterator(); it.increment(ec))
            if (fs::is_directory(it->symlink_status(ec)) && SessionName(it->path().filename().native())) names.push_back(it->path().filename().native());
        std::sort(names.begin(), names.end());                              // the stamp in the name sorts by time
        SYSTEMTIME now, then; GetLocalTime(&now); FILETIME ft; if (!SystemTimeToFileTime(&now, &ft)) return out;
        ULARGE_INTEGER u; u.LowPart = ft.dwLowDateTime; u.HighPart = ft.dwHighDateTime; u.QuadPart -= uint64_t(days) * 24 * 3600 * 10000000ull;
        ft.dwLowDateTime = u.LowPart; ft.dwHighDateTime = u.HighPart; if (!FileTimeToSystemTime(&ft, &then)) return out;
        wchar_t cutoff[32]; swprintf_s(cutoff, L"%04u%02u%02u-%02u%02u%02u", then.wYear, then.wMonth, then.wDay, then.wHour, then.wMinute, then.wSecond);
        const size_t old = names.size() > keep ? names.size() - keep : 0;   // the newest `keep` stay whatever their age
        for (size_t i = 0; i < names.size(); ++i)
        {
            fs::path dir = all / names[i];
            if (i >= old || names[i].compare(0, 15, cutoff) >= 0 || names[i] == current.filename().native() || Unrecovered(dir)) { ++out.kept; continue; }
            RemoveTree(dir, out.bytes);
            if (fs::exists(dir, ec)) ++out.kept; else ++out.sessions;
        }
        return out;
    }
    void RegisterConverter(const fs::path& root, const fs::path& backup, std::set<std::string> missing)
    {
        const std::string key = "bin/converter_gdt_dirs_0.txt";
        std::string text = Read(Under(root, key), 1024 * 1024), line;
        std::istringstream lines(text);
        while (std::getline(lines, line))
        {
            line.erase(0, line.find_first_not_of(" \t")); size_t end = line.find_last_not_of(" \t\r"); if (end != std::string::npos) line.resize(end + 1);
            missing.erase(Lower(line));
        }
        if (missing.empty()) return;
        BackupFile(root, backup, key);
        if (!text.empty() && text.back() != '\n') text += "\r\n";
        for (const auto& m : missing) text += m + "\r\n";
        Write(Under(root, key), text);
    }
    Store::Store(const fs::path& root, const fs::path& outsideBackup) : root_(fs::absolute(root).lexically_normal()), backup_(fs::absolute(outsideBackup).lexically_normal())
    {
        auto r = Lower(root_.u8string()), b = Lower(backup_.u8string());
        Require(b != r && b.rfind(r + "/", 0) != 0, "asset backups must be outside BO3");
        fs::path lockPath = Under(root_, "__streamed_assets/.session.lock"); fs::create_directories(lockPath.parent_path());
        lock_ = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        Require(lock_ != INVALID_HANDLE_VALUE, "another editor owns the asset stream folder");
        try
        {
            Recover();
            // the temporary folder, and where saved streamed assets live once a session saved some
            std::set<std::string> folders = {"__streamed_assets"}; std::error_code ec;
            if (fs::exists(Under(root_, SavedGdt), ec)) folders.insert(SavedFolder);
            RegisterConverter(root_, backup_, folders);
        }
        catch (...) { CloseHandle(lock_); lock_ = nullptr; throw; }
    }
    Store::~Store() { if (lock_ && lock_ != INVALID_HANDLE_VALUE) CloseHandle(lock_); }
    void Store::Replace(const std::string& path, const std::string& bytes)
    {
        auto dest = Under(root_, path);
        auto owned = owned_.find(path);
        if (fs::exists(dest))
        {
            const std::string now = Read(dest);
            if (owned != owned_.end()) Require(Hash(now) == owned->second, "streamed file was edited outside Team Create; retained");
            if (now == bytes) return;
        }
        Write(dest, bytes, path.rfind("__streamed_assets/", 0) != 0);   // no copy here: the callers back up what belongs to the user (BackupFile), never the session's own files
    }
    void Store::JournalLine(const std::string& line)
    {
        if (!journaled_) { Journal(); return; }
        std::ofstream f(Under(root_, "__streamed_assets/recovery.txt"), std::ios::binary | std::ios::app);
        f << line << "\r\n"; f.flush(); Require(bool(f), "cannot write the asset recovery record");
    }
    void Store::Journal()
    {
        std::string text = "Team Create asset recovery. Backups: " + backup_.u8string() + "\r\n";
        for (const auto& h : hidden_) text += "Temporarily removed " + h.first + " from " + h.second.path + "\r\n";
        for (const auto& o : owned_) text += "Owned " + o.first + " " + o.second + "\r\n";
        // a local GDT only this session's hides touched: its hash before the session (the copy in the backups) and as last written
        for (const auto& l : local_) if (l.second.clean) text += "Pristine " + l.second.pristine + " " + l.second.written + " " + l.first + "\r\n";
        // converted preview files installed for still temporary assets: removed with them by Finish or Recover
        for (const auto& c : converted_) for (const auto& f : c.second) text += "Converted " + c.first + " " + f.hash + " " + f.path + "\r\n";
        Write(Under(root_, "__streamed_assets/recovery.txt"), text); journaled_ = true;
        // The hidden local definitions themselves, GDT syntax under a non-.gdt name so gdtdb ignores them.
        fs::path entries = Under(root_, "__streamed_assets/hidden_entries.txt");
        if (hidden_.empty()) { std::error_code ec; fs::remove(entries, ec); }
        else { std::string e = "{\r\n"; for (const auto& h : hidden_) e += Emit(h.second.block); Write(entries, e + "}\r\n"); }
    }
    void Store::Recover()
    {
        // An interrupted session (crash, killed editor, failed cleanup) leaves recovery.txt: hidden local definitions and the files the
        // session wrote. Undo it here, never refuse to start.
        const std::string gdtKey = "__streamed_assets/streamed_assets.gdt";
        fs::path record = Under(root_, "__streamed_assets/recovery.txt"), entries = Under(root_, "__streamed_assets/hidden_entries.txt"), gdt = Under(root_, gdtKey);
        if (!fs::exists(record) && !fs::exists(gdt)) return;
        fs::path oldBackup; std::vector<std::pair<std::string, std::string>> hidden; std::map<std::string, std::string> owned;
        struct Earlier { std::string pristine, written, path; }; std::vector<Earlier> earlier;
        std::vector<File> converted;
        if (fs::exists(record))
        {
            std::istringstream lines(Read(record, 16 * 1024 * 1024)); std::string line;
            const std::string kBackups = "Team Create asset recovery. Backups: ", kHidden = "Temporarily removed ", kOwned = "Owned ", kPristine = "Pristine ", kConverted = "Converted ";
            while (std::getline(lines, line))
            {
                while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                if (line.rfind(kBackups, 0) == 0) oldBackup = fs::u8path(line.substr(kBackups.size()));
                else if (line.rfind(kHidden, 0) == 0) { auto from = line.find(" from ", kHidden.size()); if (from != std::string::npos) hidden.push_back({line.substr(kHidden.size(), from - kHidden.size()), line.substr(from + 6)}); }
                else if (line.rfind(kOwned, 0) == 0) { auto space = line.rfind(' '); if (space != std::string::npos && space > kOwned.size()) owned[line.substr(kOwned.size(), space - kOwned.size())] = line.substr(space + 1); }
                else if (line.rfind(kPristine, 0) == 0 && line.size() > kPristine.size() + 34 && line[kPristine.size() + 16] == ' ' && line[kPristine.size() + 33] == ' ')
                    earlier.push_back({line.substr(kPristine.size(), 16), line.substr(kPristine.size() + 17, 16), line.substr(kPristine.size() + 34)});
                else if (line.rfind(kConverted, 0) == 0)
                {
                    // "Converted <id> <hash> <path>": the id carries no spaces, the hash is 16 characters
                    auto space = line.find(' ', kConverted.size());
                    if (space != std::string::npos && line.size() > space + 18 && line[space + 17] == ' ')
                        converted.push_back({line.substr(space + 18), line.substr(space + 1, 16), 0});
                }
            }
        }
        size_t restored = 0, removed = 0, backedUp = 0; std::vector<std::string> notes;
        // 1. Streamed definitions go first, so a restored local entry never coexists with its streamed twin.
        if (fs::exists(gdt)) Write(gdt, "{\r\n}\r\n");
        // 2. Hidden local entries. A GDT nobody else edited gets its exact bytes from before that session back, else each
        //    entry is merged back in, from hidden_entries.txt or from the newest external backup of that GDT still holding it.
        std::set<std::string> exact;
        for (const auto& e : earlier) if (!oldBackup.empty() && SafeRelative(e.path) && RestorePristine(root_, oldBackup, e.path, e.pristine, e.written)) exact.insert(e.path);
        std::map<std::string, std::vector<Block>> missing;   // GDT -> entries to put back, each file read and written once
        std::map<std::string, std::set<std::string>> present; std::set<std::string> unreadable;
        std::vector<Block> saved; if (fs::exists(entries)) { try { saved = Parse(Read(entries)); } catch (...) { notes.push_back("hidden_entries.txt unreadable"); } }
        std::map<std::string, std::vector<size_t>> savedAt; for (size_t i = 0; i < saved.size(); ++i) savedAt[saved[i].name].push_back(i);
        for (const auto& h : hidden)
        {
            auto colon = h.first.find(':'); if (colon == std::string::npos || !SafeRelative(h.second)) continue;
            if (exact.count(h.second)) { ++restored; continue; }
            std::string type = h.first.substr(0, colon), name = h.first.substr(colon + 1);
            auto matches = [&](const Block& b) { return b.name == name && (b.type == type || b.type.empty()); };
            Block block; bool found = false;
            auto known = savedAt.find(name);
            if (known != savedAt.end()) for (size_t at : known->second) if (matches(saved[at])) { block = saved[at]; found = true; break; }
            if (!found && !oldBackup.empty() && fs::exists(oldBackup))
            {
                std::error_code ec; fs::file_time_type newest{};
                for (const auto& dir : fs::directory_iterator(oldBackup, ec))
                {
                    fs::path copy = dir.path() / fs::u8path(h.second); if (!fs::exists(copy)) continue;
                    auto stamp = fs::last_write_time(copy, ec); if (found && stamp <= newest) continue;
                    try { for (const auto& b : Parse(Read(copy))) if (matches(b)) { block = b; found = true; newest = stamp; break; } } catch (...) {}
                }
            }
            if (!found) { notes.push_back("no copy of " + h.first + " found for " + h.second); continue; }
            if (!present.count(h.second))
            {
                auto& ids = present[h.second]; const fs::path target = Under(root_, h.second);
                try { if (fs::exists(target)) for (const auto& b : Parse(Read(target))) ids.insert(b.type + ":" + b.name); }
                catch (...) { unreadable.insert(h.second); }
            }
            if (unreadable.count(h.second)) { notes.push_back(h.second + " unreadable, " + h.first + " not restored"); continue; }
            auto& ids = present[h.second]; if (ids.count(type + ":" + name) || ids.count(":" + name)) continue;
            ids.insert(type + ":" + name); missing[h.second].push_back(block);
        }
        for (const auto& m : missing)
        {
            const fs::path target = Under(root_, m.first);
            Replace(m.first, Append(fs::exists(target) ? Read(target) : "{\r\n}\r\n", m.second)); restored += m.second.size();
        }
        // 3. Files the previous session wrote: removed, one edited since is copied to the backups first.
        owned[gdtKey] = "";
        for (const auto& o : owned)
        {
            const bool shader = ShaderPath(o.first);
            if (!shader && (!SafeRelative(o.first) || o.first.rfind("__streamed_assets/", 0) != 0)) continue;
            fs::path p = Under(root_, o.first); if (!fs::exists(p)) continue;
            if (shader) { if (Hash(Read(p)) == o.second) { fs::remove(p); ++removed; PruneShaderFolder(p); } continue; }   // one changed since is theirs now
            if (o.first != gdtKey && Hash(Read(p)) != o.second) { BackupFile(root_, backup_, o.first); ++backedUp; }
            fs::remove(p); ++removed;
        }
        // 4. Converted preview files the previous session installed for assets it never saved: Radiant's own cache,
        //    removed only while the bytes are still the ones installed (Radiant regenerates a missing file).
        size_t previews = RemoveConverted(root_, converted);
        std::error_code ec; fs::remove(record, ec); fs::remove(entries, ec);
        PruneEmptyFolders(Under(root_, "__streamed_assets"));
        recovered_ = "recovered the previous asset session: " + std::to_string(restored) + " local definition(s) restored, " + std::to_string(removed) + " streamed file(s) removed";
        if (backedUp) recovered_ += " (" + std::to_string(backedUp) + " edited since, copied to the backups first)";
        if (previews) recovered_ += ", " + std::to_string(previews) + " converted preview file(s) removed";
        for (const auto& n : notes) recovered_ += "; " + n;
    }
    // ---- HashCache: one line per file: kind size time day value TAB path ----
    static unsigned Today() { FILETIME ft; GetSystemTimeAsFileTime(&ft); return unsigned(((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime) / 864000000000ull); }
    std::string HashCache::Key(char kind, const fs::path& path) { return kind + Lower(path.u8string()); }
    HashCache::HashCache(const fs::path& file) : file_(file)
    {
        std::error_code ec; if (file_.empty() || !fs::is_regular_file(file_, ec)) return;
        try
        {
            std::istringstream lines(Read(file_, 64 * 1024 * 1024)); std::string line; const unsigned today = Today();
            if (!std::getline(lines, line) || line != "Team Create file hashes 1") return;
            while (std::getline(lines, line))
            {
                const size_t tab = line.find('\t'); if (tab == std::string::npos) continue;
                std::istringstream f(line.substr(0, tab)); std::string kind; Entry e;
                if (!(f >> kind >> e.size >> e.time >> e.day >> e.value) || kind.size() != 1 || e.day + 30 < today) continue;
                entries_[kind + line.substr(tab + 1)] = std::move(e);
            }
        }
        catch (...) { entries_.clear(); }
    }
    bool HashCache::Get(char kind, const fs::path& path, uint64_t size, int64_t time, std::string& value)
    {
        auto it = entries_.find(Key(kind, path)); if (it == entries_.end() || it->second.size != size || it->second.time != time) return false;
        const unsigned today = Today(); if (it->second.day != today) { it->second.day = today; dirty_ = true; }
        value = it->second.value; return true;
    }
    void HashCache::Put(char kind, const fs::path& path, uint64_t size, int64_t time, const std::string& value)
    {
        if (value.empty() || value.find_first_of(" \t\r\n") != std::string::npos) return;
        entries_[Key(kind, path)] = Entry{size, time, Today(), value}; dirty_ = true;
    }
    void HashCache::Save()
    {
        if (!dirty_ || file_.empty()) return;
        dirty_ = false;
        try
        {
            constexpr size_t Most = 60000; unsigned oldest = 0;
            if (entries_.size() > Most)
            {
                std::vector<unsigned> days; for (const auto& e : entries_) days.push_back(e.second.day);
                std::nth_element(days.begin(), days.begin() + Most, days.end(), std::greater<unsigned>()); oldest = days[Most];
            }
            std::string text = "Team Create file hashes 1\n"; size_t n = 0;
            for (const auto& e : entries_)
            {
                if (e.second.day < oldest || ++n > Most) continue;
                text += std::string(1, e.first[0]) + " " + std::to_string(e.second.size) + " " + std::to_string(e.second.time) + " " + std::to_string(e.second.day) + " " + e.second.value + "\t" + e.first.substr(1) + "\n";
            }
            Write(file_, text, false);
        }
        catch (...) {}
    }

    // Someone else wrote the streamed GDT (APE's Save All): their values go on in this session, a copy is in the backups
    void Store::AdoptEdits()
    {
        const std::string key = "__streamed_assets/streamed_assets.gdt"; auto o = owned_.find(key); if (o == owned_.end()) return;
        const fs::path p = Under(root_, key); std::error_code ec; if (!fs::exists(p, ec) || AsWritten(p)) return;
        const std::string text = Read(p), hash = Hash(text); NoteWritten(p); if (hash == o->second) return;
        BackupFile(root_, backup_, key);
        struct Change { std::string id; Block block; bool strong; }; std::vector<Change> changes; std::vector<Block> extra; std::set<std::string> there;
        for (const auto& b : Parse(text))
        {
            const std::string id = b.type + ":" + b.name; auto a = staged_.find(id); if (a == staged_.end()) { extra.push_back(b); continue; }
            there.insert(id); bool strong = false, differs = b.values.size() != a->second.block.values.size();
            for (const auto& v : a->second.block.values)
            {
                auto path = a->second.paths.find(v.first); const std::string ours = path == a->second.paths.end() ? v.second : StreamReference(a->second, v.first, path->second);
                auto now = b.values.find(v.first); if (now == b.values.end()) differs = true; else if (now->second != ours) strong = true;
            }
            if (strong || differs) changes.push_back({id, b, strong});
        }
        // Many entries with only other properties listed = the file was written in another style, not edited
        const bool restyled = changes.size() > 50;
        for (auto& c : changes)
        {
            if (restyled && !c.strong) continue;
            Asset& a = staged_[c.id];
            for (auto i = a.paths.begin(); i != a.paths.end();)
            {
                auto now = c.block.values.find(i->first);
                if (now != c.block.values.end() && now->second == StreamReference(a, i->first, i->second)) { now->second = a.block.values[i->first]; ++i; }
                else i = a.paths.erase(i);
            }
            a.block.values = c.block.values; edited_.push_back(c.id);
        }
        extra_ = std::move(extra); if (there.size() != staged_.size()) dirty_ = true;
        o->second = hash; JournalLine("Owned " + key + " " + hash);
    }
    bool Store::AddShader(const std::string& path, const std::string& bytes)
    {
        Require(ShaderPath(path), "not a shader file"); std::error_code ec; const fs::path p = Under(root_, path); if (fs::exists(p, ec)) return false;
        const std::string hash = Hash(bytes); owned_[path] = hash; JournalLine("Owned " + path + " " + hash); Write(p, bytes, false); return true;
    }
    void Store::KeepShaders(const std::set<std::string>& paths)
    {
        bool any = false; for (const auto& p : paths) if (ShaderPath(p) && owned_.erase(p)) any = true;
        if (any) Journal();
    }

    void Store::Publish()
    {
        AdoptEdits();
        std::string text = "{\r\n";
        for (const auto& a : staged_)
        {
            Block b = a.second.block;
            for (const auto& p : a.second.paths) b.values[p.first] = StreamReference(a.second, p.first, p.second);
            text += Emit(b);
        }
        for (const auto& b : extra_) if (!staged_.count(b.type + ":" + b.name)) text += Emit(b);
        text += "}\r\n"; Replace("__streamed_assets/streamed_assets.gdt", text);
        const std::string hash = Hash(text);
        if (owned_["__streamed_assets/streamed_assets.gdt"] != hash) { owned_["__streamed_assets/streamed_assets.gdt"] = hash; JournalLine("Owned __streamed_assets/streamed_assets.gdt " + hash); }
        dirty_ = false;
    }
    // Every pending local definition leaves its GDT. Backups and recovery instructions precede any change to a real GDT.
    void Store::Hide()
    {
        if (pending_.empty()) return;
        std::map<std::string, std::vector<std::string>> byGdt; for (const auto& p : pending_) if (staged_.count(p.first)) byGdt[p.second.path].push_back(p.first);
        struct Change { std::string path, without; std::vector<std::string> ids; bool first = false; Local before; };
        std::vector<Change> changes; bool refused = false;
        auto refuse = [&](const std::string& id, const std::string& why) { hidden_.erase(id); staged_.erase(id); usedStale_ = dirty_ = refused = true; refused_.push_back({id, why}); };
        auto undo = [&](const Change& c, const std::string& why)
        {
            for (const auto& id : c.ids) refuse(id, why);
            if (c.first) local_.erase(c.path); else local_[c.path] = c.before;
        };
        for (const auto& g : byGdt)
        {
            try
            {
                std::vector<Block> wanted, taken; std::vector<std::string> why; for (const auto& id : g.second) wanted.push_back(pending_.at(id).block);
                const std::string text = Read(Under(root_, g.first)); Change c; c.path = g.first; c.without = TakeOut(text, wanted, taken, why);
                for (size_t i = 0; i < taken.size(); ++i) if (!why[i].empty()) refuse(g.second[i], why[i]); else if (!taken[i].name.empty()) c.ids.push_back(g.second[i]);
                if (c.ids.empty()) continue;
                // One copy per GDT per session: its bytes before the first streamed asset replaced an entry in it,
                // which is what Finish and Recover put back when nothing else changed the file meanwhile.
                auto l = local_.find(g.first); c.first = l == local_.end();
                if (c.first) { BackupFile(root_, backup_, g.first); l = local_.emplace(g.first, Local{Hash(text), std::string(), true}).first; }
                else { c.before = l->second; if (Hash(text) != l->second.written) l->second.clean = false; }   // edited by someone else since: its entries are merged back one by one
                l->second.written = Hash(c.without);
                for (size_t i = 0; i < taken.size(); ++i) if (!taken[i].name.empty()) hidden_[g.second[i]] = { g.first, taken[i] };
                changes.push_back(std::move(c));
            }
            catch (const std::exception& e) { for (const auto& id : g.second) if (staged_.count(id)) refuse(id, e.what()); }
        }
        pending_.clear();
        if (changes.empty()) return;
        refused = false;
        try { Journal(); }
        catch (const std::exception& e) { for (const auto& c : changes) undo(c, e.what()); return; }
        for (const auto& c : changes)
        {
            try { Replace(c.path, c.without); } catch (const std::exception& e) { undo(c, e.what()); continue; }
            std::error_code ec; hiddenSeen_[c.path] = fs::last_write_time(Under(root_, c.path), ec);   // HiddenReturned looks again when this moves
        }
        if (refused) Journal();
    }
    // Everything goes at the end of the session, so the drive is the real limit
    constexpr uint64_t SessionMax = 32ull << 30, RoomLeft = 4ull << 30;
    // An empty file is a preview's placeholder. Assets can share a source file: a real one wins over it and is entered for all of them
    void Store::Stage(const Asset& offered, const std::vector<std::string>& bytes, const std::string& localGdt)
    {
        Require(bytes.size() == offered.files.size(), "incomplete asset transfer");
        Asset asset = offered; std::vector<bool> keep(asset.files.size());
        if (usedStale_ || staged_.count(asset.Id()))
        {
            used_.clear(); usedBytes_ = 0;
            for (const auto& a : staged_) if (a.first != asset.Id()) for (const auto& f : a.second.files)
            {
                Use& u = used_[f.path]; if (u.hash.empty() || (!u.size && f.size)) { usedBytes_ += f.size - u.size; u = {f.hash, f.size}; }
            }
        }
        usedStale_ = true;   // until this one is in
        uint64_t total = usedBytes_; for (const auto& f : asset.files) if (!used_.count(f.path)) total += f.size;
        Require(total <= SessionMax, "temporary asset session exceeds 32 GB");
        std::error_code ec; const auto room = fs::space(root_, ec);
        uint64_t adds = 0; for (const auto& f : asset.files) adds += f.size;
        Require(ec || room.available >= adds + RoomLeft, "less than 4 GB free on the Black Ops III drive");
        for (size_t i = 0; i < bytes.size(); ++i)
        {
            Require(bytes[i].size() == asset.files[i].size && Hash(bytes[i]) == asset.files[i].hash, "asset checksum mismatch");
            auto& f = asset.files[i];
            auto shared = used_.find(f.path); if (shared == used_.end() || shared->second.hash == f.hash) continue;
            Require(!f.size || !shared->second.size, "two streamed assets disagree on a shared source file");
            if (!f.size) { f.hash = shared->second.hash; f.size = shared->second.size; keep[i] = true; continue; }
            for (auto& a : staged_) for (auto& g : a.second.files) if (g.path == f.path) { g.hash = f.hash; g.size = f.size; }
            usedBytes_ += f.size; shared->second = {f.hash, f.size};
        }
        if (!localGdt.empty() && !hidden_.count(asset.Id())) pending_[asset.Id()] = { localGdt, asset.block };
        for (size_t i = 0; i < bytes.size(); ++i)
        {
            if (keep[i]) continue;
            std::string path = "__streamed_assets/" + asset.files[i].path;
            if (!owned_.count(path)) BackupFile(root_, backup_, path);    // a stray file this session did not write: kept before it is replaced
            Replace(path, bytes[i]);
            std::string& owner = owned_[path];
            if (owner != asset.files[i].hash) { owner = asset.files[i].hash; JournalLine("Owned " + path + " " + owner); }
        }
        staged_[asset.Id()] = asset; dirty_ = true;
        for (const auto& f : asset.files) if (used_.emplace(f.path, Use{f.hash, f.size}).second) usedBytes_ += f.size;
        usedStale_ = false;
    }
    void Store::Save(const std::set<std::string>& ids)
    {
        Hide();
        // Keep a rollback for this promotion, a failure must not leave half a saved asset.
        std::map<std::string, std::string> edits; bool redefines = false;
        for (const auto& id : ids)
        {
            auto it = staged_.find(id); if (it == staged_.end()) continue; const Asset& a = it->second;
            for (const auto& f : a.files)
            {
                std::string bytes = Read(Under(root_, "__streamed_assets/" + f.path));
                Require(Hash(bytes) == f.hash, "staged source changed before save"); edits[SavedPath(f.path)] = std::move(bytes);
            }
            // every saved definition goes into the one saved GDT, its file references pointed at the saved folder
            auto g = edits.find(SavedGdt);
            std::string text = g != edits.end() ? g->second : fs::exists(Under(root_, SavedGdt)) ? Read(Under(root_, SavedGdt)) : "{\r\n}\r\n";
            Block saved = a.block;
            for (const auto& p : a.paths) saved.values[p.first] = Reference(a, p.first, p.second, SavedPath(p.second));
            for (const auto& b : Parse(text)) if (b.name == saved.name && (b.type == saved.type || b.type.empty()) && (b.values != saved.values || b.parent != saved.parent)) redefines = true;
            edits[SavedGdt] = Merge(text, saved);
        }
        if (edits.empty()) return;
        // The local definitions these saves replace for good, kept next to the saved assets where nothing prunes them
        // (the external backup folder is pruned after [backup] asset_days): a dated header line, then the block as it was.
        {
            std::string replaced;
            for (const auto& id : ids)
            {
                auto h = hidden_.find(id); if (h == hidden_.end() || !staged_.count(id)) continue;
                SYSTEMTIME t; GetLocalTime(&t); char when[32]; sprintf_s(when, "%04u-%02u-%02u %02u:%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute);
                replaced += "// " + std::string(when) + ": your definition of " + id + " from " + h->second.path + ", replaced by the streamed one saved to " + SavedGdt +
                            " (copy also in " + backup_.u8string() + ")\r\n{\r\n" + Emit(h->second.block) + "}\r\n";
            }
            if (!replaced.empty())
            {
                std::error_code ec; fs::path p = Under(root_, ReplacedRecord);
                std::string text = fs::exists(p, ec) ? Read(p) : "// Team Create: local asset definitions that saved streamed assets replaced. Paste a block back into a GDT to use it again.\r\n";
                edits[ReplacedRecord] = text + replaced;
            }
        }
        RegisterConverter(root_, backup_, {SavedFolder});
        std::map<std::string, std::pair<bool, std::string>> rollback;
        for (const auto& e : edits)
        {
            auto p = Under(root_, e.first); bool exists = fs::exists(p);
            rollback[e.first] = {exists, exists ? Read(p) : std::string()};
            // a copy only of what a saved asset replaces: a saved file with other bytes, the saved GDT when an entry in it is redefined
            if (exists && e.first != ReplacedRecord && (e.first == SavedGdt ? redefines : rollback[e.first].second != e.second)) BackupFile(root_, backup_, e.first);
        }
        std::map<std::string, Asset> promoting; usedStale_ = true;
        for (const auto& id : ids)
        {
            auto i = staged_.find(id); if (i != staged_.end()) { promoting.emplace(*i); staged_.erase(i); }
        }
        try
        {
            // Remove temporary definitions FIRST. gdtdb watches these folders and rejects even
            // a transient duplicate (same name/type in streamed_assets.gdt and a destination GDT).
            Publish();
            for (const auto& e : edits) if (fs::u8path(e.first).extension() != ".gdt") Replace(e.first, e.second);
            for (const auto& e : edits) if (fs::u8path(e.first).extension() == ".gdt") Replace(e.first, e.second);
        }
        catch (...)
        {
            for (const auto& r : rollback)
            {
                auto p = Under(root_, r.first);
                if (r.second.first) { if (!fs::exists(p) || Read(p) != r.second.second) Write(p, r.second.second); }
                else fs::remove(p);
            }
            staged_.insert(promoting.begin(), promoting.end()); Publish();
            throw;
        }
        // a saved asset's local twin stays out of its GDT for good, so that GDT can no longer go back to its earlier bytes as a whole
        for (const auto& id : ids)
        {
            converted_.erase(id);   // a saved asset keeps its converted previews (Radiant's cache, the bytes it would write itself)
            auto h = hidden_.find(id); if (h == hidden_.end()) continue;
            auto l = local_.find(h->second.path); if (l != local_.end()) l->second.clean = false;
            hidden_.erase(h);
        }
        // Source files shared with remaining temporary assets stay until those assets are saved/discarded.
        std::set<std::string> needed;
        for (const auto& a : staged_) for (const auto& f : a.second.files) needed.insert("__streamed_assets/" + f.path);
        for (auto i = owned_.begin(); i != owned_.end();)
        {
            if (i->first != "__streamed_assets/streamed_assets.gdt" && !needed.count(i->first) && !ShaderPath(i->first))
            {
                auto p = Under(root_, i->first); Require(!fs::exists(p) || Hash(Read(p)) == i->second, "streamed file changed outside Team Create; retained");
                fs::remove(p); i = owned_.erase(i);
            }
            else ++i;
        }
        Journal();
        PruneEmptyFolders(Under(root_, "__streamed_assets"));
    }
    std::string Store::Finish()
    {
        std::string notes; pending_.clear(); g_rereads = 0; g_rereadBytes = 0; AdoptEdits();
        const auto began = std::chrono::steady_clock::now(); auto since = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
        // As with promotion, remove the streamed definitions before restoring local definitions.
        // Keep the source bytes and recovery record until all restores have succeeded.
        if (owned_.count("__streamed_assets/streamed_assets.gdt"))
        {
            const std::string empty = "{\r\n}\r\n";
            Replace("__streamed_assets/streamed_assets.gdt", empty);
            owned_["__streamed_assets/streamed_assets.gdt"] = Hash(empty); Journal();
        }
        // Nothing saved = nothing changed: a GDT only this session's hides touched gets its exact bytes from before the session back,
        // any other one gets each hidden entry merged back in below.
        while (!local_.empty())
        {
            const std::string path = local_.begin()->first; const Local state = local_.begin()->second; local_.erase(local_.begin());
            if (!state.clean || !RestorePristine(root_, backup_, path, state.pristine, state.written)) continue;
            for (auto it = hidden_.begin(); it != hidden_.end();) { if (it->second.path == path) it = hidden_.erase(it); else ++it; }
        }
        while (!hidden_.empty())   // one GDT after the other
        {
            const std::string path = hidden_.begin()->second.path, text = Read(Under(root_, path)); std::vector<Block> missing;
            std::map<std::string, std::vector<std::string>> there; for (const auto& b : Parse(text)) there[b.name].push_back(b.type);
            for (const auto& h : hidden_) if (h.second.path == path)
            {
                const Block& b = h.second.block; auto t = there.find(b.name); bool duplicate = false;
                if (t != there.end()) for (const auto& type : t->second) if (type == b.type || type.empty()) duplicate = true;
                // The entry is back in the file already (APE's Save All of an asset held open across the hide, or the user pasted it): the file holds
                // what they want, so it is not merged a second time (as Recover does).
                if (duplicate) notes += (notes.empty() ? "" : "; ") + h.first + " was already back in " + path + " (edited during the session), left as it is";
                else missing.push_back(b);
            }
            if (!missing.empty()) Replace(path, Append(text, missing));
            for (auto it = hidden_.begin(); it != hidden_.end();) { if (it->second.path == path) it = hidden_.erase(it); else ++it; }
        }
        Journal();   // once: a recovery skips the entries that are back already
        const double local = since();
        const std::vector<std::pair<std::string, std::string>> files(owned_.begin(), owned_.end());
        std::vector<char> gone(files.size(), 0); std::atomic<bool> changed{false};
        Together(files.size(), [&](size_t i)
        {
            auto p = Under(root_, files[i].first);
            const bool shader = ShaderPath(files[i].first);
            if (fs::exists(p) && !AsWritten(p) && Reread(p) != files[i].second) { if (shader) gone[i] = 1; else changed = true; return; }
            fs::remove(p); gone[i] = 1; if (shader) PruneShaderFolder(p);
        });
        for (size_t i = 0; i < files.size(); ++i) if (gone[i]) owned_.erase(files[i].first);   // the record may name removed files, a recovery skips them
        Require(!changed, "streamed file changed outside Team Create; retained"); Require(owned_.empty(), "a streamed file could not be removed");
        // Converted previews of the assets discarded here: Radiant's cache would otherwise keep them for ever.
        std::vector<File> previews; for (const auto& c : converted_) if (staged_.count(c.first)) previews.insert(previews.end(), c.second.begin(), c.second.end());
        const double sources = since(); size_t removed = RemoveConverted(root_, previews); converted_.clear();
        if (since() > 3)
        {
            char t[200]; snprintf(t, sizeof t, "own files back after %.1f s, %zu temporary files gone after %.1f s, previews after %.1f s, %zu file(s) read again (%llu MB)",
                local, files.size(), sources, since(), g_rereads.load(), (unsigned long long)(g_rereadBytes.load() >> 20));
            notes += (notes.empty() ? "" : "; ") + std::string(t);
        }
        if (removed) notes += (notes.empty() ? "" : "; ") + std::to_string(removed) + " converted preview file(s) of discarded assets removed from Radiant's cache";
        staged_.clear(); extra_.clear(); usedStale_ = true; dirty_ = journaled_ = false; std::error_code ec;
        { std::lock_guard<std::mutex> lock(g_writtenMutex); g_written.clear(); }
        fs::remove(Under(root_, "__streamed_assets/recovery.txt"), ec); fs::remove(Under(root_, "__streamed_assets/hidden_entries.txt"), ec);
        PruneEmptyFolders(Under(root_, "__streamed_assets"));
        return notes;
    }
    void Store::NoteConverted(const std::string& id, const std::vector<File>& files)
    {
        if (files.empty() || !staged_.count(id)) return;   // an identical local asset's previews are the user's own
        auto& list = converted_[id];
        for (const auto& f : files) { bool known = false; for (const auto& k : list) if (k.path == f.path) known = true; if (!known) { list.push_back(f); JournalLine("Converted " + id + " " + f.hash + " " + f.path); } }
    }
    std::vector<std::string> Store::HiddenReturned()
    {
        std::vector<std::string> back; std::set<std::string> paths;
        for (const auto& h : hidden_) paths.insert(h.second.path);
        for (const auto& path : paths)
        {
            std::error_code ec; auto stamp = fs::last_write_time(Under(root_, path), ec); if (ec) continue;
            auto seen = hiddenSeen_.find(path);
            if (seen == hiddenSeen_.end()) { hiddenSeen_[path] = stamp; continue; }   // first look: as this session wrote it
            if (seen->second == stamp) continue;
            seen->second = stamp;
            std::vector<Block> blocks; try { blocks = Parse(Read(Under(root_, path))); } catch (...) { continue; }
            for (const auto& h : hidden_) if (h.second.path == path)
                for (const auto& b : blocks) if (b.name == h.second.block.name && (b.type == h.second.block.type || b.type.empty())) { back.push_back(h.first); break; }
        }
        return back;
    }
}
