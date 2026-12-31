#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>

// Finds edits of objects that were never selected here (a tool, another plugin): what Radiant leaves behind on an edited object is
// compared from pass to pass. No Radiant calls, tools/synctest.cpp runs it.
class EditWatch
{
public:
    struct Mark                                     // of one live object
    {
        const void* object = nullptr;               // replaced by delete + import and by undo
        int         undo = 0, redo = 0;             // Radiant's undo tags
        float       box[6] = {};                    // bounds of a brush
        bool operator==(const Mark& o) const { return object == o.object && undo == o.undo && redo == o.redo && !memcmp(box, o.box, sizeof box); }
    };

    void Clear() { marks.clear(); pass = 0; }
    void Begin() { ++pass; }
    // True when the object changed and is the same on two passes (at once with `now`). Stays true until Accept
    bool Changed(const std::string& guid, const Mark& m, bool now)
    {
        auto in = marks.try_emplace(guid);
        State& s = in.first->second; s.pass = pass;
        if (in.second) { s.known = m; return false; }
        if (s.known == m) { s.waiting = false; return false; }
        const bool settled = now || (s.waiting && s.next == m);
        s.next = m; s.waiting = true;
        return settled;
    }
    // The object as it is now is the shared state
    void Accept(const std::string& guid, const Mark& m) { State& s = marks[guid]; s.known = m; s.waiting = false; s.pass = pass; }
    // Forget what this pass did not see
    void End() { for (auto it = marks.begin(); it != marks.end();) if (it->second.pass != pass) it = marks.erase(it); else ++it; }
    size_t Size() const { return marks.size(); }

private:
    struct State { Mark known, next; bool waiting = false; uint64_t pass = 0; };
    std::unordered_map<std::string, State> marks;
    uint64_t pass = 0;
};
