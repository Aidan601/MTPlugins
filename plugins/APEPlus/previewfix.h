#pragma once
// Preview fixes for xanims: useBones 0 (viewmodel) anims without the double bind offset, the AssetViewer Preview
// Options attach that honours the child tag, tolerates swapped tags and plays the anim on the attached model.
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ba::previewfix
{
// Reads [xanimpreview] from APEPlus.ini and detours the converter, the local pose, the attach and the placement. OnLoad.
void Install();
// Puts APE's child tag check back. Plugin OnUnload.
void Shutdown();
// Bracket APE's preview frame function: an attached model's anim is hidden from the frame label loop in between.
void BeforeFrame(void* widget);
bool InFrame();                               // between BeforeFrame and AfterFrame
void AfterFrame();
// Places a preview entry at xform12 (origin, three axis rows) every frame, null stops it. APE main thread.
void SetFree(void* entry, const float* xform12);
void ClearFree();
// Moves an entry that has no parent, and with it what is attached to it, by xform12 about the scene's origin every frame.
// null puts it back. Main thread.
void SetMoved(void* entry, const float* xform12);
// Every attached model is loaded and has its tags resolved. Main thread.
bool Placed();
// A tag of the entry's model in world space: its bind transform on the model's current placement (origin, three axis rows).
bool TagWorld(void* entry, const char* tag, float* out12);
// The same tag as the entry's anim poses it this frame (bind where the anim has no track), with the anim's root motion.
bool AnimTagWorld(void* entry, const char* tag, float* out12);
// The same tag where APE drew it last: the ModelInst's posed bones on its placement. False for a root bone or an entry without an anim.
bool DrawnTagWorld(void* entry, const char* tag, float* out12);
// The same without what SetMoved adds.
bool DrawnTagUnmoved(void* entry, const char* tag, float* out12);
// A tag the entry's model lacks, placed from the nearest parent bone the model has in the Model File's skeleton of the entry's anim.
bool AnimTagWorldFromSource(void* entry, const char* tag, float* out12);
// The asset name of an anim APE converted this session, empty for an unknown one.
std::string NameOfAnim(void* anim);
// Called once a frame when APE has posed, placed and drawn the preview models. Main thread.
void SetPosedCallback(void (*fn)());
// Test harness: the entry model's bone names, roots marked, * where `anim` has a part of that name.
std::string BoneList(void* entry, void* animOrNull);
// Test harness: the first bones of the entry model with their parent field.
std::string BoneParents(void* entry);
// While anim `top` plays, the bones it does not move take anim `base` (a pt_ torso anim over a pb_ body anim). Main thread.
bool SetLayer(const std::string& top, const std::string& base);
void ClearLayers();
// While set, a model attached to an animated entry does not play its anim (a world gun under a player anim). Main thread.
void SetAttachStill(bool still);
// Makes an attached entry the weapon's attachment slot 1 to 5: its root bone sits at offset6 (origin, then pitch yaw roll in degrees) from
// the parent tag, or from the first of gunTags the gun has when the attach named none, and follows the anim's part of its name
// as that part differs from its place in anim `idle`. Main thread.
void SetSlot(void* entry, int slot, const float* offset6, const std::vector<std::string>& gunTags, const std::string& idle);
// The bones of an entry's model that are not drawn (a weapon's Hide Tags).
void SetHiddenTags(void* entry, const std::vector<std::string>& tags);
void ClearSlots();
// Keeps an entry's model in its bind pose whatever anim it plays, null stops it. Hide Tags and attachments still work. Main thread.
void SetBindPose(void* entry);
// The sphere around every enabled entry's model, in world space (LOD 0 at rest). False while the preview model loads. Main thread.
bool SceneSphere(void* entries, float* center3, float& radius);
// Gives the preview model that sphere: APE frames, orbits and culls by it.
void SetSphere(void* entry, const float* center3, float radius);
// Hides the bones of an entry's model that its anim keeps far from their bind place (a spare magazine behind the player).
// Call before SetHiddenTags, ClearSlots ends it. Main thread.
void HideParked(void* entry);
// Hides the loose pieces of entry 0's model and turns off the attached models that touch neither it nor one that does.
// Once all are placed.
void HideParkedModels(void* entries);
// Test harness: what both have hidden.
std::string ParkedList();
// ADS as the game's viewmodel tree blends it: per bone, the playing anim at weight 1 (its root bones left out, as the converter
// drops them) and the ADS Up and Down anims at their weights and times (0 to 1). Tracks, when given, replace an ADS anim's
// own (the export's bones local to their nearest exported ancestor, as the linker builds them). Main thread.
struct AdsKey { float q[4]; float v[3]; };
using AdsTracks = std::unordered_map<std::string, std::vector<AdsKey>>;   // lower-case bone name -> keys
bool SetAds(const std::string& up, float upWeight, float upTime, const AdsTracks* upTracks,
            const std::string& down, float downWeight, float downTime, const AdsTracks* downTracks);
void ClearAds();
// Off: ADS nodes join the playing anim as 1P ADS does. On: a crossfade, the playing anim keeps 1 - the node weights. Main thread.
void SetAdsLerp(bool on);
// The entry whose anim switches can fade, null = none. StartFade holds the pose it was drawn in last, SetFade is the weight of the
// pose its anim gives over that one, 1 ends the fade. Main thread.
void SetFadeEntry(void* entry);
void StartFade();
void SetFade(float weight);
// The tag_origin track of an anim that moves it, the SetFadeEntry body is posed relative to it. Empty = none. Main thread.
void SetTravel(const std::string& anim, std::vector<AdsKey> tagOrigin);
// Test harness: what the fades did.
std::string FadeStatus();
// The other hand of a dual wield pair: its anim poses the bones the playing anim leaves out, at its own time (0 to 1), and
// its gun entry follows it (or the playing anim, when that one moves both hands). Main thread.
bool SetSide(const std::string& anim);
void SetSideGun(void* entry);
void SetSideTime(float time);
float SideLength();
// The anim, its time and frame count while it is on its own clock, else null.
void* SideAnim(float& time, int& frames);
void ClearSide();
// The left hand grip IK of BO3's player models on the entry's pose: the weapon's Left-Hand Grip Adjustment, null = off.
// offset and center are along the weapon tag (forward, left, up), rotation is pitch, yaw, roll. Main thread, each frame.
struct Grip { float offset[3], rotation[3], center[3]; };
void SetGrip(void* entry, const Grip* grip);
std::string GripStatus();
// The entry model's bones with their parent's name (lower case, "" above the root). Main thread.
bool Hierarchy(void* entry, std::vector<std::pair<std::string, std::string>>& out);
// Handles "xanimpreview [status|on|off|frame <n>]", false when the command is not ours.
bool Command(const std::string& command, std::string& reply);
}
