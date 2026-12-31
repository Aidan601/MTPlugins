#pragma once
// Light ahead: while the launcher compiles a map, a held BuildPlusLight.exe starts the Light step's Radiant and lets it load the map.
// The real Light step claims it over a pipe.
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace ahead
{
constexpr wchar_t kGateVariable[] = L"BUILDPLUS_LIGHT_GATE";   // event name: BuildPlusLightRT.dll waits on it before the first bake step
constexpr DWORD kStaleExit = 0x20B1A5E0;                       // Radiant's exit code when a file it loaded changed before the claim
constexpr uint32_t kFrameEnd = 0xFFFFFFFF;                     // frame length that announces the exit code
constexpr DWORD kClaimWindowMs = 8000;                         // how long an unclaimed holder outlives the compile

// what the launcher plugin publishes for the bridge, mapping Local\RadiantBuildPlusLight_<launcher pid>
// quality: 0 draft, 1 low, 2 medium, 3 high. aheadPid: the held run the bridge started last.
struct LauncherState { volatile LONG lightChecked; volatile LONG quality; volatile LONG aheadPid; };
inline std::wstring StateName(DWORD launcher) { return L"Local\\RadiantBuildPlusLight_" + std::to_wstring(launcher); }

inline std::wstring FullLower(const std::wstring& p)
{
    std::vector<wchar_t> full(32768);
    const DWORD n = GetFullPathNameW(p.c_str(), DWORD(full.size()), full.data(), nullptr);
    std::wstring out = n && n < full.size() ? std::wstring(full.data(), n) : p;
    CharLowerBuffW(&out[0], DWORD(out.size()));
    return out;
}
inline std::wstring Hash(const std::wstring& s)
{
    uint64_t h = 14695981039346656037ull;
    for (wchar_t c : s) { h ^= uint16_t(c); h *= 1099511628211ull; }
    wchar_t buf[24];
    swprintf_s(buf, L"%016llx", h);
    return buf;
}
inline std::wstring Name(DWORD launcher, const std::wstring& map) { return L"BuildPlusLightAhead_" + std::to_wstring(launcher) + L"_" + Hash(FullLower(map)); }
inline std::wstring PipeName(DWORD launcher, const std::wstring& map) { return L"\\\\.\\pipe\\" + Name(launcher, map); }

// The request both sides must agree on: every argument (the map as a full path) and the ray count.
inline std::wstring Request(const std::vector<std::wstring>& args, const std::wstring& lowRays)
{
    std::wstring r = lowRays;
    for (size_t i = 0; i < args.size(); ++i) r += L"\n" + (i + 1 == args.size() ? FullLower(args[i]) : args[i]);
    return r;
}
}
