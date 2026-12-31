#pragma once
#include <cstdint>
#include <string>

// Size and removal of the received-file cache (assets.cpp FromCache, ToCache) for the Team Create window. Main thread, the folder is read on a worker.
namespace saveddownloads
{
    std::wstring Folder();     // empty = no cache
    int64_t Bytes();           // -1 until counted
    void Count();
    void Clear();              // then counts what is left
    bool Busy();
    void Stop();               // OnUnload
}
