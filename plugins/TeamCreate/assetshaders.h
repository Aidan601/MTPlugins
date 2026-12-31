#pragma once
#include "assetfiles.h"
namespace assetfiles
{
    // A techset or HLSL file in the mod tools' shared shader folders (root-relative)
    bool ShaderPath(const std::string& path);
    // The files a material type is made of: its techsetdef, the ones it includes, its HLSL sources and their includes, in both trees.
    class Shaders
    {
        struct Known { std::vector<File> files; uint64_t at = 0; };
        fs::path root_; uint64_t indexed_ = 0;
        std::map<std::string, std::string> techsets_[2];   // file name -> path, per tree
        std::map<std::string, Known> types_;
        void Index();
    public:
        static constexpr size_t MaxCount = 256; static constexpr uint32_t MaxSize = 1024 * 1024;
        explicit Shaders(const fs::path& root) : root_(root) {}
        std::vector<File> Files(const std::string& type);   // the techsetdef first, empty for a type this PC does not have
        // The ones not on this PC. A techsetdef counts as here in any category folder. `other` gets those here with other bytes
        std::vector<File> Missing(const std::vector<File>& files, std::vector<std::string>* other = nullptr);
        void Touched() { indexed_ = 0; types_.clear(); }
    };
}
