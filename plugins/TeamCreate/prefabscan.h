#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "syncrepair.h"

// What a map or prefab file holds, as one hash, read by a worker thread and kept until the file changes. No Radiant calls.
namespace prefabscan
{
    struct Info
    {
        uint32_t                 objects = 0;
        uint64_t                 hash = 0;
        bool                     nameless = false;   // objects without a GUID, cannot be compared
        std::vector<std::string> refs;               // prefab keys it places
    };
    enum class State { Ready, Pending, Missing };

    Info  Of(const mapmodel::Model& m);              // any thread
    std::vector<std::string> RefsOf(const mapmodel::Model& m);
    State Look(const std::wstring& path, Info& out); // main thread: Pending = being read, ask again
    void  Stop();                                    // main thread: ends the worker, forgets everything
}
