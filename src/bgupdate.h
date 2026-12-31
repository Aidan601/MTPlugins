#pragma once
#include <string>

// Updates without a question or Setup, for experimental builds: only the files that differ are downloaded and checked, the loader
// swaps the whole set in at the next start with nothing else open (loader/updateset.h). A build that fails to start twice is taken back.
namespace bgupdate
{
    enum class Result { Ready, Blocked, Failed };    // Blocked: this install cannot be updated this way, Setup can

    void Begin();                    // init thread, first: reads what the loader did at this start
    void Settled();                  // this program started properly with the build in place
    void Leaving();                  // the process ends normally, so an unsettled start is not a failed one

    bool Possible();                 // our loader is new enough, the host is in a folder named plugins and may write there
    Result Stage(const std::string& version, const std::string& listUrl, const std::string& listSha, bool local, std::string& err);   // worker thread
    void DropPending();              // forget the downloaded build
    std::string Pending();           // the version waiting for a start with nothing else open, or empty
    std::string Bad();               // the build that was taken back, never offered again
    std::string Reverted();          // set when the loader took a build back at this start because it did not start properly
    std::string Previous();          // the build that GoBack returns to, or empty
    void GoBack();                   // at the next start with nothing else open
    bool GoingBack();
}
