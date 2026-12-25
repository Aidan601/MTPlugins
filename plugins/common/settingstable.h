#pragma once
// A plugin's settings as one table for the host's Settings panel, and how a change takes effect.
#include "modtools_plugin.hpp"
#include <cstring>
#include <string>
#include <vector>

namespace settingstable
{
    struct Entry
    {
        int type; const char* section; const char* key; const char* def; const char* label; const char* tip; const char* group;
        uint32_t flags; double minimum, maximum; const char* choices;
        const char* live;    // a plugin command (%v = the value, %o = on/off), kRead = the ini is read at every use, null = after a restart
    };
    constexpr const char* kRead = "@read";
    constexpr const char* kOnVerifyOff = "1=On|verify=On, compare with the stock result|0=Off";

    template <size_t N> void Register(const Entry (&entries)[N])
    {
        if (!rp::HasSettings()) return;
        std::vector<ModToolsSetting> list;
        for (const Entry& e : entries)
            list.push_back(rp::Setting(e.type, e.section, e.key, e.def, e.label, e.tip, e.group, e.flags, e.minimum, e.maximum, e.choices));
        rp::host->RegisterSettings(rp::self, list.data(), list.size());
    }

    // The body of OnSettingChanged: 1 = in effect, 0 = needs a restart.
    template <size_t N> int Changed(const Entry (&entries)[N], const char* section, const char* key, const char* value, const char* (*command)(const char*))
    {
        for (const Entry& e : entries)
        {
            if (_stricmp(e.section, section) != 0 || _stricmp(e.key, key) != 0) continue;
            if (!e.live) return 0;
            if (e.live == kRead) return 1;
            std::string line = e.live;
            size_t at = line.find('%');
            if (at != std::string::npos) line.replace(at, 2, line[at + 1] == 'o' ? (std::strcmp(value, "0") != 0 ? "on" : "off") : value);
            const char* reply = command(line.c_str());
            const std::string said = reply ? reply : "unknown command";
            rp::Log("settings: %s.%s = %s -> %s", section, key, value, said.substr(0, said.find('\n')).c_str());
            for (const char* w : { "usage", "unknown", "could not", "not installed" }) if (said.find(w) != std::string::npos) return 0;
            return 1;
        }
        return 0;
    }
}
