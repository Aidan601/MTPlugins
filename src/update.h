#pragma once
#include <string>

// New-release check: in the launcher at every start (and in Radiant and APE when no app checked in the last day) a worker asks GitHub for the latest Aidan601/MTPlugins release and, when newer than MTPLUGINS_VERSION, asks to run its Setup exe
// (SHA-256 checked when listed, [update] check=0 switches it off). Every app asks about its installed plugins with a newer version in the public list (browse.h).
// Main thread only, except the workers inside update.cpp.
namespace update
{
    bool Enabled();                  // [update] check (default 1): the MTPlugins release question
    void SetEnabled(bool on);
    bool PluginsEnabled();           // [update] plugins (default: the value of check): the plugin update question
    void SetPluginsEnabled(bool on);
    bool ExperimentalBuild();        // this host is an experimental build (its version has a fourth part)
    bool Experimental();             // [update] experimental (default 0): offer experimental builds too
    void SetExperimental(bool on);   // switching on looks for one right away
    void GoBackToStable();           // asks, then installs the latest release over an experimental build
    void StartupCheck();             // once, from the first tick: every app loads the plugin list and asks about its plugins,
                                     // the launcher, or an editor when no app checked in the last day, also checks the release (installed copies or [update] url=)
    void CheckNow();                 // Check for updates (menu, command channel): release and plugins, asks even when switched off
                                     // and answers "up to date" when nothing is new
    std::string ExperimentalNote();  // Plugins window: what a downloaded experimental build waits for, or empty
    void GoBackOneBuild();           // asks, then the loader puts the experimental build before this one back at the next start
    void Tick();                     // main thread: ask, then run the downloaded installer or install the plugin updates
    std::string Status();            // one line for the command channel
    std::string PluginStatus();      // command channel: the plugin updates, one per line
    void InstallPluginUpdates();     // command channel: install every pending plugin update (skipped ones too), no question
}
