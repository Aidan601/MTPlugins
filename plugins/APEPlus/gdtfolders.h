// Which folders hold GDTs, and APE's rescan walk limited to them.
#pragma once
#include <string>

namespace ba::gdtfolders
{
    void Setup();                                       // main thread, before the folder watcher starts
    // watcher thread, paths relative to the game folder
    bool LedToGdt(const wchar_t* rel, size_t n);        // a folder that went away: did APE know a GDT in or under it
    bool HoldsGdt(const std::wstring& rel);             // a folder that appeared: is a GDT in or under it now
    void NoteGdt(const wchar_t* rel, size_t n);         // a .gdt event: its folder must be walked
    void NeedFullWalk();                                // events were lost
    // main thread, around APE's refresh
    void BeginRefresh(bool full);
    std::string EndRefresh(void* cache);                // what the walk did, for the log ("" when APE did not walk)
    std::string Status();
    std::string Check();                                // compares APE's GDT list with a walk of its own
}
