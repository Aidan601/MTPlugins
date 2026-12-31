#pragma once
// Shared between BuildPlusWorker and the two compiler processes of "Nav mesh beside the compile".
#include <windows.h>

namespace navshare
{
    constexpr wchar_t kNameVar[] = L"BB_NAV_SHARE";      // name of the mapping, set for both compilers
    constexpr wchar_t kHelperVar[] = L"BB_NAV_HELPER";   // set for the helper only
    constexpr LONG kVersion = 1;
    constexpr size_t kDataOffset = 65536, kMapSize = size_t(512) << 20;   // reserved, committed as the helper fills it
    constexpr int kSplits = 8;
    constexpr wchar_t kSuffix[] = L"__bbnav";            // the helper's output name is the real one plus this

    enum NoHelper : LONG { kSmallMap = -1, kLowMemory = -2, kStartFailed = -3 };

    // the collision split of one BuildCollision call: per triangle its old index and its new partition
    struct Split
    {
        volatile LONG ready;
        LONG count;
        LONG counter;                  // partition counter after the pass
        LONG reserved;
        unsigned long long at;         // int[count] old index, int[count] partition, from the start of the mapping
        unsigned char hash[32];        // of the pass's input
    };

    struct Share
    {
        LONG version;
        volatile LONG loaded;          // the compile has read the map, loadHash is valid
        volatile LONG hashed;          // the helper has its nav mesh input, inputHash and logOffset are valid
        volatile LONG helperPid;       // 0 = not decided yet, negative = one of the reasons below
        volatile LONG taken;           // the compile uses the helper's files
        LONG verify;                   // the compile builds its own nav mesh too and compares
        volatile unsigned long long planeCount;   // address of the compile's plane count, 0 until the hooks are in
        unsigned char loadHash[32];
        unsigned char inputHash[32];
        long long logOffset;           // helper log size when its nav mesh generation proper starts
        wchar_t log[1024];             // the helper's stdout
        Split splits[kSplits];
    };
    static_assert(sizeof(Share) <= kDataOffset, "the data area starts after the header");

    // set with Share::loaded, named after the mapping
    inline HANDLE LoadedEvent(const wchar_t* name)
    {
        wchar_t n[128];
        swprintf_s(n, L"%s-loaded", name);
        return CreateEventW(nullptr, TRUE, FALSE, n);
    }
}
