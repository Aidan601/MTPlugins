#pragma once
// A plugin's settings list on disk (<Name>.<app>.settings beside its DLL), so it shows where the plugin does not run.
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>
#include "../sdk/modtools_plugin.h"

namespace settingsfile
{
    constexpr const char* kHeader = "MTPlugins settings 1";
    constexpr size_t kMaxBytes = 4u << 20, kMaxRows = 4096, kFields = 12;

    struct Row { int type = 0; uint32_t flags = 0; double minimum = 0, maximum = 0; std::string section, key, def, label, tooltip, group, choices; };

    inline const wchar_t* AppKey(int appId)
    {
        return appId == MODTOOLS_APP_RADIANT ? L"radiant" : appId == MODTOOLS_APP_APE ? L"ape" : appId == MODTOOLS_APP_LAUNCHER ? L"launcher" : nullptr;
    }

    inline void AppendField(std::string& out, const char* s)
    {
        for (; s && *s; ++s)
        {
            if (*s == '\\') out += "\\\\"; else if (*s == '\t') out += "\\t"; else if (*s == '\n') out += "\\n"; else if (*s == '\r') out += "\\r";
            else out += *s;
        }
    }

    // One tab-separated line per setting. The caller checked the stride (ModToolsSetting::size).
    inline std::string Serialize(const ModToolsSetting* list, size_t count)
    {
        std::string out = std::string(kHeader) + "\n";
        const char* at = reinterpret_cast<const char*>(list);
        for (size_t i = 0; i < count; ++i)
        {
            const ModToolsSetting* s = reinterpret_cast<const ModToolsSetting*>(at);
            at += s->size;
            char num[96];
            _snprintf_s(num, _TRUNCATE, "%d\t%u\t%.17g\t%.17g", s->type, s->flags, s->minimum, s->maximum);
            out += num;
            for (const char* f : { s->section, s->key, s->def, s->label, s->tooltip, s->group, s->choices }) { out += '\t'; AppendField(out, f); }
            out += "\t.\n";      // the last field marks a whole line
        }
        return out;
    }

    // False = not a list this build reads. Broken lines are left out.
    inline bool Parse(const std::string& text, std::vector<Row>& rows)
    {
        size_t at = text.find('\n');
        if (at == std::string::npos || text.substr(0, at) != kHeader) return false;
        while (++at < text.size() && rows.size() < kMaxRows)
        {
            size_t end = text.find('\n', at);
            if (end == std::string::npos) break;
            std::vector<std::string> f(1);
            for (size_t i = at; i < end; ++i)
            {
                char c = text[i];
                if (c == '\t') { f.emplace_back(); continue; }
                if (c == '\\' && i + 1 < end) { c = text[++i]; c = c == 't' ? '\t' : c == 'n' ? '\n' : c == 'r' ? '\r' : c; }
                f.back() += c;
            }
            at = end;
            if (f.size() != kFields || f[kFields - 1] != ".") continue;
            Row r;
            r.type = atoi(f[0].c_str()); r.flags = uint32_t(strtoul(f[1].c_str(), nullptr, 10));
            r.minimum = strtod(f[2].c_str(), nullptr); r.maximum = strtod(f[3].c_str(), nullptr);
            r.section = f[4]; r.key = f[5]; r.def = f[6]; r.label = f[7]; r.tooltip = f[8]; r.group = f[9]; r.choices = f[10];
            rows.push_back(std::move(r));
        }
        return true;
    }

    inline bool Read(const std::wstring& path, std::string& out)
    {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size{};
        DWORD got = 0;
        bool ok = GetFileSizeEx(h, &size) && size.QuadPart > 0 && size.QuadPart <= LONGLONG(kMaxBytes);
        if (ok) { out.resize(size_t(size.QuadPart)); ok = ReadFile(h, &out[0], DWORD(out.size()), &got, nullptr) && got == out.size(); }
        CloseHandle(h);
        return ok;
    }

    // Replaces the file in one step, another program may be reading it. An equal file is left alone.
    inline bool Write(const std::wstring& path, const std::string& text)
    {
        std::string old;
        if (Read(path, old) && old == text) return true;
        std::wstring tmp = path + L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
        HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD put = 0;
        bool ok = WriteFile(h, text.data(), DWORD(text.size()), &put, nullptr) && put == text.size();
        CloseHandle(h);
        if (ok && MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
        DeleteFileW(tmp.c_str());
        return false;
    }
}
