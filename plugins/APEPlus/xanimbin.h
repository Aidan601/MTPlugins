#pragma once
// Reads a source xanim export (.xanim_bin): bone names and per-frame model-space transforms.
#include <string>
#include <vector>

namespace ba::xanimbin
{
struct Pose { float o[3] = {0, 0, 0}; float axis[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}}; bool set = false; };   // origin, X Y Z axes
struct Note { int frame = 0; std::string name; };
struct Export
{
    std::vector<std::string> bones;              // lower case
    std::vector<std::vector<Pose>> frames;       // frames[frame][bone]
    std::vector<Note> notes;                     // as the file has them, frame numbers count from its first frame
};
bool Load(const std::string& path, Export& out, std::string& err);
// The skeleton of a source model (.XMODEL_BIN), bind poses in model space.
struct Bone { std::string name; int parent = -1; Pose bind; };   // name in lower case
// The cosmetic bones a source model declares, 0 without the record. They are the last ones of its `total` bones.
size_t CosmeticBones(const std::string& path, size_t& total);
// The box around the vertices of a source model.
bool ModelBox(const std::string& path, float mins[3], float maxs[3], std::string& err);
bool LoadSkeleton(const std::string& path, std::vector<Bone>& out, std::string& err);
}
