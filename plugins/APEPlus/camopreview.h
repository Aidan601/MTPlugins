#pragma once
// Weapon camos in APE's preview: draws a weaponcamo's materials over the base materials they name, as the game does.
#include <string>
#include <vector>

namespace ba::camopreview
{
// A base material of a camo part. Empty image names mean the image is not there.
struct Base { std::string material, mask, normalMap, glossMap; };

// One camo material with its settings from the weaponcamo row and its own GDT fields.
struct Part
{
    std::string material;
    bool forward = false;              // drawn by APE's own lit technique, false: blended into the gbuffer by ours
    std::string colorMap, specMap, glossMap, normalMap, aoMap, detailMap;
    float glossMin = 0, glossMax = 17, normalHeight = 1;
    float transX = 0, transY = 0, scaleX = 1, scaleY = 1, rotation = 0;
    float normalAmount = 0, glossBlend = 0;
    float detailHeight = 0, detailScaleX = 1, detailScaleY = 1;
    bool useNormal = false, useGloss = false;
    std::vector<Base> bases;
};

// The parts drawn from the next frame on, an empty list draws none. Detours APE's renderer on the first use. APE main thread.
bool SetParts(std::vector<Part> parts);
// Drops the detours' work and every GPU object. Plugin OnUnload.
void Shutdown();
// What the last frame drew and what is missing.
std::string Report();
}
