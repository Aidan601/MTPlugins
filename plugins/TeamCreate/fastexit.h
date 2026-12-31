#pragma once
// Radiant closes after a session: the memory of a big map is left to Windows instead of being freed block by block.
// Main thread only.
namespace fastexit
{
    void Announce();     // Radiant is closing: no gdt.db reload from here on, the asset worker keeps its memory
    void SkipFrees();    // the session's files are back: Radiant's frees do nothing
    void Cancel();       // Radiant stayed open
}
