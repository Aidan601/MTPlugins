// Player anim script reader, see playeranim.h.
#include "playeranim.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>

namespace ba::playeranim
{
namespace
{
    namespace fs = std::filesystem;

    struct Entry { std::string conds; std::string anim; };
    struct Script
    {
        std::map<std::string, std::vector<Entry>> blocks;                           // event or state name -> entries in order
        std::map<std::string, std::string> dirBlends;                               // dir_blend name -> its 0 degree anim
        std::map<std::string, std::string> blendRefs;                               // speed_blend / turn_blend name -> first blend it names
        std::map<std::string, std::map<std::string, std::vector<std::string>>> defines;   // key -> name -> expression tokens
        std::map<std::string, int> blendTimes;                                      // anim -> its blendtime in ms, lower case
        std::set<std::string> timeScaled;                                           // anims with weaponTimeScale, lower case
        unsigned long long stamp = 0;
        ULONGLONG checked = 0;
    };
    std::map<std::string, Script> g_scripts;   // folder|gametype -> parsed scripts
    std::string g_stock;

    std::string Lower(std::string s) { for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c))); return s; }
    std::string Trim(const std::string& s)
    {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return {};
        return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
    }
    std::vector<std::string> Tokens(const std::string& s)
    {
        std::vector<std::string> out;
        const char* const space = " \t\r\n\v\f";
        for (size_t a = s.find_first_not_of(space); a != std::string::npos;)
        {
            const size_t b = s.find_first_of(space, a);
            out.push_back(s.substr(a, b == std::string::npos ? b : b - a));
            a = b == std::string::npos ? b : s.find_first_not_of(space, b);
        }
        return out;
    }

    unsigned long long Stamp(const std::string& dir)
    {
        unsigned long long sum = 0;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
        {
            if (Lower(it->path().extension().string()) != ".script") continue;
            const auto t = fs::last_write_time(it->path(), ec);
            if (!ec) sum += static_cast<unsigned long long>(t.time_since_epoch().count()) + 1;
        }
        return sum;
    }

    struct Frame { std::string header; bool hasChild = false; std::vector<std::string> lines; };

    void CloseFrame(Script& s, std::vector<Frame>& stack)
    {
        Frame f = std::move(stack.back());
        stack.pop_back();
        const std::vector<std::string> head = Tokens(f.header);
        if (head.size() >= 2 && Lower(head[0]) == "dir_blend")
        {
            std::string first, zero;
            for (const std::string& l : f.lines)
            {
                const std::vector<std::string> t = Tokens(l);   // weight anim angle anim angle
                for (size_t i = 1; i + 1 < t.size(); i += 2)
                {
                    if (first.empty()) first = t[i];
                    if (zero.empty() && atof(t[i + 1].c_str()) == 0.0 && t[i + 1].find_first_not_of("-+0.") == std::string::npos) zero = t[i];
                }
            }
            s.dirBlends.emplace(Lower(head[1]), zero.empty() ? first : zero);
            return;
        }
        if (f.hasChild || stack.size() < 2) return;
        Entry e;
        e.conds = f.header;
        for (const std::string& l : f.lines)
        {
            const std::vector<std::string> t = Tokens(l);
            if (t.size() < 2) continue;
            const std::string slot = Lower(t[0]);
            if (slot != "both" && slot != "torso" && slot != "legs") continue;
            bool female = false;
            for (size_t i = 2; i < t.size(); ++i)
            {
                const std::string flag = Lower(t[i]);
                female |= flag == "female";
                if (flag == "weapontimescale") s.timeScaled.insert(Lower(t[1]));
                if (flag == "blendtime" && i + 1 < t.size()) s.blendTimes[Lower(t[1])] = atoi(t[i + 1].c_str());
            }
            if (!female && e.anim.empty()) e.anim = t[1];
        }
        s.blocks[Lower(stack.back().header)].push_back(e);
    }

    void ParseFile(Script& s, const fs::path& path, const std::string& gametype)
    {
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in) return;
        std::string all(size_t(in.tellg()), '\0');
        in.seekg(0);
        in.read(all.data(), std::streamsize(all.size()));
        const bool blends = Lower(path.filename().string()).find("blends") != std::string::npos;
        std::vector<Frame> stack(1);
        bool active = true;
        for (size_t at = 0, end; at < all.size(); at = end + 1)
        {
            end = std::min(all.find('\n', at), all.size());
            const std::string raw = all.substr(at, end - at);
            const size_t c = raw.find("//");
            std::string line = Trim(c == std::string::npos ? raw : raw.substr(0, c));
            if (line.empty()) continue;
            if (line[0] == '#')
            {
                const std::string l = Lower(line);
                if (l.rfind("#end_gametype", 0) == 0) active = true;
                else if (l.rfind("#gametype", 0) == 0) { std::vector<std::string> t = Tokens(l); active = std::find(t.begin(), t.end(), gametype) != t.end(); }
                continue;
            }
            if (!active && !blends) continue;   // blends are read for every game type, the states that name them are filtered
            std::string text;
            auto flush = [&]()
            {
                const std::string t = Trim(text);
                text.clear();
                if (t.empty()) return;
                const std::vector<std::string> tok = Tokens(t);
                const std::string k = Lower(tok[0]);
                if (stack.size() == 1 && k == "set" && tok.size() >= 5 && tok[3] == "=")
                {
                    s.defines[Lower(tok[1])][Lower(tok[2])] = std::vector<std::string>(tok.begin() + 4, tok.end());
                    return;
                }
                if (stack.size() == 1 && (k == "speed_blend" || k == "turn_blend") && tok.size() >= 3)
                {
                    s.blendRefs.emplace(Lower(tok[1]), Lower(tok[2]));
                    return;
                }
                stack.back().lines.push_back(t);
            };
            for (char ch : line)
            {
                if (ch != '{' && ch != '}') { text += ch; continue; }
                flush();
                if (ch == '{')
                {
                    Frame f;
                    Frame& parent = stack.back();
                    if (!parent.lines.empty()) { f.header = parent.lines.back(); parent.lines.pop_back(); }
                    parent.hasChild = true;
                    stack.push_back(std::move(f));
                }
                else if (stack.size() > 1) CloseFrame(s, stack);
            }
            flush();
        }
    }

    Script& Load(const std::string& dir, const std::string& gametype)
    {
        Script& s = g_scripts[Lower(dir) + "|" + gametype];
        const ULONGLONG now = GetTickCount64();
        if (s.checked && now - s.checked < 1000) return s;
        s.checked = now;
        const unsigned long long stamp = Stamp(dir);
        if (stamp == s.stamp) return s;
        Script fresh;
        fresh.stamp = stamp;
        fresh.checked = now;
        std::vector<fs::path> files;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec))
            if (Lower(it->path().extension().string()) == ".script") files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const fs::path& p : files) ParseFile(fresh, p, gametype);
        s = std::move(fresh);
        return s;
    }

    const std::vector<std::string>* Define(const Script& s, const std::string& key, const std::string& name)
    {
        const auto k = s.defines.find(key);
        if (k == s.defines.end()) return nullptr;
        const auto n = k->second.find(name);
        return n == k->second.end() ? nullptr : &n->second;
    }

    // "a AND b NOT c" means a or b, and not c. "all" matches anything, an empty value included
    bool Match(const Script& s, const std::string& key, const std::vector<std::string>& expr, size_t from, const std::string& value, int depth = 0)
    {
        bool inc = false, exc = false, negate = false;
        for (size_t i = from; i < expr.size(); ++i)
        {
            std::string t = Lower(expr[i]);
            if (key == "playeranimtype" && t == "m203") t = "club";   // the runtime's types table names slot 5 club
            if (t == "and") continue;
            if (t == "not") { negate = true; continue; }
            const std::vector<std::string>* def = depth < 4 ? Define(s, key, t) : nullptr;
            const bool m = t == "all" || (def ? Match(s, key, *def, 0, value, depth + 1) : t == value);
            (negate ? exc : inc) |= m;
        }
        return inc && !exc;
    }

    bool Holds(const Script& s, const std::string& conds, const std::string& block, const Query& q)
    {
        const bool sprint = block == "sprint", moving = sprint || block == "slide_move";
        std::stringstream in(conds);
        for (std::string part; std::getline(in, part, ',');)
        {
            const std::vector<std::string> t = Tokens(part);
            if (t.empty()) continue;
            const std::string key = Lower(t[0]);
            if (key == "default" && t.size() == 1) continue;
            std::string value;
            if (key == "playeranimtype") value = q.type == "m203" ? "club" : q.type;
            else if (key == "weapon") value = q.weapon;
            else if (key == "weaponclass") value = q.weaponClass;
            else if (key == "weapontype") value = q.weaponType;
            else if (key == "stance") value = "stand";
            else if (key == "weapon_position") value = q.ads ? "ads" : "hip";
            else if (key == "movestatus") value = sprint ? "sprint" : "stationary";
            else if (key == "direction") value = moving ? "forward" : "none";
            else if (key == "perk") value = "";
            else return false;   // swimming, wallrun, mounted, damage, low ready and the rest never hold in the preview
            if (!Match(s, key, t, 1, value)) return false;
        }
        return true;
    }

    std::string Unblend(const Script& s, std::string name)
    {
        const Script* stock = g_stock.empty() ? nullptr : &Load(g_stock, "zm");
        for (int i = 0; i < 6; ++i)
        {
            const std::string l = Lower(name);
            bool hit = false;
            for (const Script* sc : {&s, stock})
            {
                if (!sc) continue;
                if (auto r = sc->blendRefs.find(l); r != sc->blendRefs.end()) { name = r->second; hit = true; break; }
                if (auto d = sc->dirBlends.find(l); d != sc->dirBlends.end()) return d->second;
            }
            if (!hit) break;
        }
        return name;
    }
}

std::vector<std::string> Dirs(const std::string& root, const std::string& configured, const std::string& shipped)
{
    std::vector<std::string> out;
    auto add = [&](const std::string& d)
    {
        std::error_code ec;
        if (d.empty() || !fs::is_directory(d, ec)) return;
        for (const std::string& o : out) if (Lower(o) == Lower(d)) return;
        out.push_back(d);
    };
    try
    {
        if (!configured.empty())
        {
            if (configured.find_first_of(":\\/") != std::string::npos) add(configured);
            else { add(root + "\\usermaps\\" + configured + "\\gamedata\\playeranim"); add(root + "\\mods\\" + configured + "\\gamedata\\playeranim"); }
        }
        for (const char* group : {"usermaps", "mods"})
        {
            std::error_code ec;
            for (fs::directory_iterator it(root + "\\" + group, ec), end; !ec && it != end; it.increment(ec))
                add((it->path() / "gamedata" / "playeranim").string());
        }
        g_stock = root + "\\share\\raw\\gamedata\\playeranim";
        add(g_stock);
        add(shipped);
        std::error_code ec;
        if (!fs::is_directory(g_stock, ec) && !shipped.empty()) g_stock = shipped;   // blends missing from an override come from here
    }
    catch (...) {}
    return out;
}

std::string Resolve(const std::string& dir, const std::string& block, const Query& q)
{
    try
    {
        const Script& s = Load(dir, Lower(q.gametype));
        const auto b = s.blocks.find(Lower(block));
        if (b == s.blocks.end()) return {};
        for (const Entry& e : b->second)
            if (Holds(s, e.conds, Lower(block), q)) return e.anim.empty() ? std::string() : Unblend(s, e.anim);
    }
    catch (...) {}
    return {};
}

bool Warm(const std::vector<std::string>& dirs)
{
    try
    {
        for (const std::string& d : dirs)
            for (const char* game : {"zm", "mp", "cp"})
                if (!g_scripts.count(Lower(d) + "|" + game)) { Load(d, game); return false; }
    }
    catch (...) {}
    return true;
}

int BlendTime(const std::string& dir, const std::string& gametype, const std::string& anim)
{
    try { const Script& s = Load(dir, Lower(gametype)); const auto it = s.blendTimes.find(Lower(anim)); return it == s.blendTimes.end() ? -1 : it->second; }
    catch (...) { return -1; }
}

bool TimeScaled(const std::string& dir, const std::string& gametype, const std::string& anim)
{
    try { return Load(dir, Lower(gametype)).timeScaled.count(Lower(anim)) != 0; }
    catch (...) { return false; }
}
}
