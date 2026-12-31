#pragma once
#include "assetfiles.h"
#include <memory>
namespace assetfiles
{
    // "material:<name>" ids referenced by an .xmodel_bin (LZ4) or .xmodel_export
    std::set<std::string> ModelMaterials(const std::string& modelBytes);
    class Resolver
    {
        struct Impl;
        std::unique_ptr<Impl> impl_;
        bool Work(const std::string& id, Asset& result);
    public:
        explicit Resolver(const fs::path& root, HashCache* hashes = nullptr);
        ~Resolver();
        bool Named(const std::string& id);   // gdt.db knows the name, no file is read
        bool Find(const std::string& id, Asset& result);
        // The same without a copy, null when undefined. Kept until a GDT, a source file or gdt.db changes, then `serial` is another one.
        // The pointer is good until the next call.
        const Asset* Look(const std::string& id, uint64_t* serial = nullptr);
        void Touched();                   // files or gdt.db were just changed by this process: look again now
        std::string Version();             // changes with gdt.db
        bool Exists(const std::string& id); // installed definition, even without export sources
        std::set<std::string> References(const std::string& mapText);
        std::vector<std::string> Bytes(const Asset& asset);
    };
}
