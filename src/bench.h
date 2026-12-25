#pragma once
#include <string>

// Benchmark: one text file on the Desktop with the PC's hardware, fixed machine tests and this editor's timings.
// Nothing is sent, the file holds no user, computer or path names.
namespace bench
{
    std::string Hardware();            // "key = value" lines, cached, any thread
    void Run(bool ask);                // main thread. ask = question box first and a result box (menu)
    std::string Status();              // command channel

    // for a problem report: Head and EditorLines on the main thread, Compose on the worker (runs the machine tests, about 2 s)
    std::string Head(const char* source);          // source: "benchmark" or "report"
    std::string EditorLines();
    std::string Compose(const std::string& head, const std::string& editor);

    void Tick();                       // main thread, every host tick: drives the 3D view pass
    void NoteMapLoading();             // main thread, a map load starts
    void NoteMapLoaded(const std::wstring& path);
    // main thread, every draw of a view. view: 0 YZ side, 1 XZ front, 2 XY top, 3 camera
    void NoteDraw(int view, long long qpcBegin, long long qpcEnd, float scale);
    void NoteSwapChain(void* dxgiSwapChain);   // drawing thread, any Present: remembers the adapter Radiant draws on
}
