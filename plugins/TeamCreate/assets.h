#pragma once
#include <string>
namespace net { struct Message; }
namespace assets
{
    void CleanUp();                   // plugin load: what a session that never ended left behind goes away, on the worker thread
    void TrimStore();                 // plugin load: the received-file cache back under its limits
    void Start(bool host);
    void Stop();
    // Main thread, session over: ask once whether to keep streamed assets (saved to teamcreate_assets), then the worker finishes on its own.
    void EndSession(const char* why, bool leaving = false);   // leaving (the process ends): waits for the files
    void FinishNow();                 // main thread, the process ends: waits for the files of a session that is still finishing
    void SetClosing(bool on);       // true: an ended worker waits for the process to end instead of freeing its memory
    void SetEditNotice(void (*show)(const std::string& names, bool host));   // worker thread: streamed assets were changed on this PC
    void SetWaitNotice(void (*show)(bool));   // called around FinishNow's wait
    bool Finishing();                 // a session that ended is still cleaning up on the worker thread
    void SetEndAnswer(int answer);    // tests: -1 ask (default), 0 discard, 1 keep without a box
    bool HasStreamed();               // temporary streamed assets are held (close offers a save first)
    void Tick();
    void OnMessage(const net::Message& message);
    void OnSaved(const std::wstring& path);
    std::string Status();
    std::string HudLine();            // camera view: live transfer line, else the last event for 10 s, else empty
    std::string MissingNote();      // a joiner whose copy of the host's assets is not complete yet, else empty
    void SetBackupRetention(unsigned days, unsigned keep);   // [backup] asset_days / asset_keep
    void SetSendConverted(bool on);   // [assets] send_converted
}
