#pragma once
#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <vector>

// Disk-only asset operations, also exercised by tools/assettest.cpp.
namespace assetfiles
{
    namespace fs = std::filesystem;
    constexpr size_t MaxFile = 512ull * 1024 * 1024;
    struct Block
    {
        std::string name, type, parent;
        std::map<std::string, std::string> values;
        size_t begin = 0, end = 0;
    };
    struct File { std::string path, hash; uint32_t size = 0; };
    struct Asset
    {
        Block block;
        std::string gdt;
        std::vector<File> files;
        std::vector<std::string> dependencies;
        // Sender-side only (not on the wire): dependency ids this PC cannot define, left out of `dependencies`,
        // and file references whose file is not on this PC (the definition is streamed without them, as it is here).
        std::vector<std::string> undefined, missingFiles;
        // Property -> root-relative file path. Wire definitions retain original property values.
        std::map<std::string, std::string> paths;
        std::string Id() const { return block.type + ":" + block.name; }
    };
    std::string Lower(std::string s);
    std::string Hash(const std::string& bytes);
    std::string Read(const fs::path& path, size_t limit = MaxFile);
    void Write(const fs::path& path, const std::string& bytes, bool durable = true);   // durable = on the disk before it returns
    bool SafeRelative(const std::string& path);
    // Lexical join of a root-relative base ("model_export/" or "") and a relative reference that may use
    // "." and ".." ("../_custom/x/door.xmodel_bin"), empty when the reference escapes the root.
    std::string LexicalJoin(const std::string& base, const std::string& relative);
    // Base directories the converter resolves a file-valued property against, most specific first
    // (xmodel filenames live under model_export, xanims under xanim_export, images at the root).
    std::vector<std::string> ReferenceBases(const std::string& type);
    fs::path Under(const fs::path& root, const std::string& relative);
    std::vector<Block> Parse(const std::string& text);
    std::string Emit(const Block& block);
    std::string Merge(const std::string& text, const Block& block, bool remove = false);
    // `text` without the entry of `block`. Entries derived from it are written out in full, gdtdb drops one whose parent is gone.
    // `taken` gets the removed entry, written out in full too.
    std::string TakeOut(const std::string& text, const Block& block, Block& taken);
    // The same for many entries with one read of the text. taken[i] without a name = not there, why[i] set = refused and left in the text
    std::string TakeOut(const std::string& text, const std::vector<Block>& wanted, std::vector<Block>& taken, std::vector<std::string>& why);
    // Entries the text does not have yet, added at its end
    std::string Append(const std::string& text, const std::vector<Block>& blocks);
    // The asset types a session shares
    bool StreamedType(const std::string& type);
    // "ssi:<name>", "fog:<name>" and "light:<name>" ids named by a map's entity keys, whether they exist or not
    std::set<std::string> LightingReferences(const std::string& mapText);
    std::set<std::string> Tokens(const std::string& text);
    // Decoder for the model export's *LZ4* container, bounded before allocation.
    std::string ModelText(const std::string& bytes);
    // Retention of the external backups: session folders under `all` (asset_backups) older than `days` are removed,
    // except the newest `keep`, `current` and one an unrecovered session still points at. days 0 = never, keep 0 = no floor.
    // Only folders named like a session stamp are ever removed, links inside are not followed.
    struct Pruned { size_t sessions = 0, kept = 0; uint64_t bytes = 0; };
    Pruned PruneBackups(const fs::path& all, const fs::path& current, unsigned days, unsigned keep);
    // Adds each of `folders` (root-relative) to bin/converter_gdt_dirs_0.txt unless listed (backed up first).
    void RegisterConverter(const fs::path& root, const fs::path& backup, std::set<std::string> folders);
    // Saved streamed assets: their own folder and GDT, never the user's folders or GDTs. Files keep their root-relative path under it
    // ("teamcreate_assets/model_export/x.xmodel_bin").
    const std::string SavedFolder = "teamcreate_assets";
    const std::string SavedGdt = "teamcreate_assets/teamcreate_assets.gdt";
    std::string SavedPath(const std::string& path);   // where a streamed file goes when saved (a path already under SavedFolder stays)
    // A local definition a saved streamed asset replaced for good is also written here, GDT syntax under a non-.gdt name, next to the
    // asset that replaced it. Nothing prunes this file.
    const std::string ReplacedRecord = "teamcreate_assets/replaced_assets.txt";

    // Hashes of files by path, write time and size, kept between sessions. Entries unused for 30 days go, 60000 at most.
    class HashCache
    {
        struct Entry { uint64_t size = 0; int64_t time = 0; unsigned day = 0; std::string value; };
        fs::path file_; std::map<std::string, Entry> entries_; bool dirty_ = false;
        static std::string Key(char kind, const fs::path& path);
    public:
        explicit HashCache(const fs::path& file);      // an empty path keeps nothing on disk
        bool Get(char kind, const fs::path& path, uint64_t size, int64_t time, std::string& value);
        void Put(char kind, const fs::path& path, uint64_t size, int64_t time, const std::string& value);
        void Save();                                   // writes when something changed, never throws
    };

    // How often gdt.db may be refreshed. Radiant reloads it some 10 to 40 s after each refresh and stands still for it, seconds on a
    // big map: that may take a twelfth of the time. `stalled` is the main thread's standstill so far, everything in ms.
    struct RefreshPace
    {
        uint64_t last = 0, cost = 0, before = 0;
        // Until the stall of the last refresh can be seen the one before counts, later half of it
        uint64_t Cost(uint64_t now, uint64_t stalled) const { return std::max(stalled - before, now - last < 60000 ? cost : cost / 2); }
        uint64_t Spacing(uint64_t now, uint64_t stalled, bool idle) const { return std::min<uint64_t>(Cost(now, stalled) * 12, idle ? 20000 : 180000); }
        bool Ready(uint64_t now, uint64_t stalled, bool idle) const { return now - last >= Spacing(now, stalled, idle); }
        // opened: the standstill while the map opened, the first guess
        void Started(uint64_t now, uint64_t stalled, uint64_t opened) { cost = last ? Cost(now, stalled) : opened / 20; last = now; before = stalled; }
        void Done(uint64_t now) { last = now; }   // the update itself takes up to 30 s on a big database
    };
    class Store
    {
        fs::path root_, backup_;
        void* lock_ = nullptr;
        std::map<std::string, Asset> staged_;
        struct Hidden { std::string path; Block block; };
        std::map<std::string, Hidden> hidden_;
        std::map<std::string, std::string> owned_; // path -> last bytes hash, never remove unowned files
        // Radiant's converted preview files this session installed for a staged asset (root-relative, under share/assetconvert):
        // removed with the asset when it is discarded, kept when it is saved.
        std::map<std::string, std::vector<File>> converted_;
        std::map<std::string, fs::file_time_type> hiddenSeen_;   // local GDT with hidden entries -> write time last looked at (HiddenReturned)
        // A local GDT with hidden entries: hash of its bytes before the session (the one copy in the backups) and as this
        // session last wrote it, clean while nothing else changed it, which is when those earlier bytes can go back as a whole.
        struct Local { std::string pristine, written; bool clean = true; };
        std::map<std::string, Local> local_;
        std::string recovered_;
        // Files of the staged assets by path, kept across Stage calls. Stale after anything else changed staged_
        struct Use { std::string hash; uint32_t size = 0; };
        std::map<std::string, Use> used_; uint64_t usedBytes_ = 0; bool usedStale_ = true;
        // Local definitions to take out of their GDTs with the next Commit, one rewrite per GDT: id -> GDT and entry
        std::map<std::string, Hidden> pending_;
        std::vector<std::pair<std::string, std::string>> refused_;   // id, why: its local definition stays, so it is not streamed
        std::vector<std::string> edited_; std::vector<Block> extra_;   // changed from outside, entries added from outside
        bool dirty_ = false, journaled_ = false;   // staged_ is ahead of the streamed GDT, recovery.txt exists
        void JournalLine(const std::string& line);   // appended: rewriting the record per asset is slow with thousands of them
        void Replace(const std::string& path, const std::string& bytes);
        void Publish();
        void AdoptEdits();
        void Hide();
        void Journal();
        void Recover();
    public:
        Store(const fs::path& root, const fs::path& outsideBackup);
        ~Store();
        Store(const Store&) = delete;
        Store& operator=(const Store&) = delete;
        const fs::path& Root() const { return root_; }
        const fs::path& Backup() const { return backup_; }
        // What the constructor cleaned up from an interrupted previous session (empty when there was none).
        const std::string& Recovered() const { return recovered_; }
        // incoming files have already been hash-checked. localGdt is the duplicate definition, if any.
        // The definition reaches the streamed GDT with the next Commit, the local one leaves its GDT then.
        void Stage(const Asset& asset, const std::vector<std::string>& bytes, const std::string& localGdt);
        void Commit() { AdoptEdits(); Hide(); if (dirty_) Publish(); }
        // Ids whose streamed definition someone changed since the last call (APE's Save All). The change stays until the session ends
        std::vector<std::string> Edited() { AdoptEdits(); auto out = std::move(edited_); edited_.clear(); return out; }
        // A shader file in the shared folders, only where none is. False = there is one already. Removed with the session unless kept
        bool AddShader(const std::string& path, const std::string& bytes);
        void KeepShaders(const std::set<std::string>& paths);
        std::vector<std::pair<std::string, std::string>> Refused() { auto out = std::move(refused_); refused_.clear(); return out; }
        bool Dirty() const { return dirty_; }
        void Save(const std::set<std::string>& ids);   // into SavedFolder / SavedGdt, the rest stay temporary
        // Returns what is worth telling the user ("" = nothing): converted previews removed, a local entry found back in its GDT.
        std::string Finish();
        // Converted preview files the download wrote for `id` (root-relative, with hashes), ignored for an asset not staged.
        void NoteConverted(const std::string& id, const std::vector<File>& files);
        // Local GDTs with hidden entries, looked at when their write time moved: ids whose entry is back in the file
        // (APE's Save All of an asset held open across the hide), each reported once. gdtdb sees a duplicate until session end.
        std::vector<std::string> HiddenReturned();
        bool Has(const std::string& id) const { return staged_.count(id) != 0; }
        // The local GDT whose definition of `id` the streamed one temporarily replaced ("" = none): saving it replaces that one for good.
        std::string HiddenIn(const std::string& id) const { auto h = hidden_.find(id); if (h != hidden_.end()) return h->second.path; auto p = pending_.find(id); return p == pending_.end() ? std::string() : p->second.path; }
        size_t Count() const { return staged_.size(); }
    };
}
