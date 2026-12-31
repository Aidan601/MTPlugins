#pragma once
// A small .efx player for APE's preview (APE has no fx runtime): sprites, lines, tails, beams, trails, lights and runners,
// drawn over the preview at Present (lights by fxlights).
#include <string>
#include <vector>

namespace ba::fxplayer
{
struct Xform { float o[3]; float a[9]; };   // row vectors: world = p * a + o
const int kAnchors = 64;                      // anchor slots: 0 and 1 the weapon preview's flash and brass, 8 on the notetrack fx

// material -> its colorMap's source image (relative to the BO3 root), its materialType and its atlas grid, false when unknown
using Resolver = bool (*)(const std::string& material, std::string& image, std::string& materialType, int& cols, int& rows);
void SetResolver(Resolver r);
// beam def -> one field of the beam asset (gdt.db), false when there is no such beam
using BeamField = bool (*)(const std::string& beam, const char* key, std::string& value);
void SetBeamResolver(BeamField r);
// Hooks IDXGISwapChain::Present. OnLoad, after the APE address checks.
bool Install();
// Unhooks nothing (the host removes detours), releases the GPU objects. Plugin OnUnload.
void Shutdown();
// Plays <root>\share\raw\<path> (an .efx) on anchor `anchor`; its looping elements spawn for loopFor seconds. APE main thread.
void Play(const std::string& path, int anchor, double loopFor = 0.25, int owner = 0);
void StopAll();
// Stops the owner's instances of an effect (empty path = all of them) on an anchor (-1 = any) with their particles.
void Stop(const std::string& path, int anchor, int owner);
// The effects' sounds: elemSpawnSound at a spawn (mode 0), elemFollowSound and efLoopedSound while particles live (1 start, 2 stop).
using SoundFn = void (*)(const std::string& alias, int mode);
void SetSoundSink(SoundFn fn);
// Paused: the loops stop and nothing starts, the particles keep their place. Resumed: the live loops start again.
void PauseSounds(bool paused);
// Starts the live loops again after their voices were stopped from outside.
void RestartSounds();
// The anchor's transform for this frame (tag_flash of the gun). APE main thread.
void SetAnchor(int anchor, const Xform& x);
// The return addresses of APE's two depth clears after the scene (skeleton overlay, frame number), null = not known. OnLoad.
void SetOverlayClears(const void* skeleton, const void* frameNumber);
// The preview camera of this frame (camera origin, three axes, tan of the half height and width) and its window.
void SetCamera(const float origin[3], const float forward[3], const float right[3], const float up[3], float tanY, float tanX, void* hwnd);
// Advances the particles and builds the sprite list for the next Present. APE main thread, once per preview frame.
void Update();
bool Active();
// The model elements alive this frame (shell ejects): xmodel and world transform. Drawn by the caller. Main thread.
struct ModelPart { std::string model; Xform x; };
const std::vector<ModelPart>& Models();
// The light elements alive this frame, added to the preview's scene by fxlights. Main thread.
struct Light
{
    float origin[3], dir[3], color[3];           // color: linear, times the intensity
    float radius, falloff, cutOn, nearEdge, farEdge, cosHalfFov, roundness, ortho, bulb, super[4];
    bool spot, exposed;                          // exposed: the intensity follows the scene exposure
};
const std::vector<Light>& Lights();
// Decodes an effect's images (its runners' too) on worker threads, so its first Play does not wait for them. APE main thread.
void Preload(const std::string& path);
// Every xmodel an effect (and its runners) can spawn.
std::vector<std::string> ModelNames(const std::string& path);
// Test harness: particle time runs at this rate (1 = real time).
void SetTimeScale(double s);
// Test harness: every anchor circles at this radius, one turn a second (0 = off).
void SetOrbit(float radius);
std::string Dump();
std::string DepthReport();
void ProbeDepth(int anchor);
std::string Status();
}
