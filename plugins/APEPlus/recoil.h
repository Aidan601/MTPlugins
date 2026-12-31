#pragma once
// The game's own motion of the first person view and gun: view kick, gun kick, sway behind the kick and idle wobble.
#include <string>

namespace ba::recoil
{
// One hand's weapon fields, attachments applied. Index 0 = hip, 1 = ADS.
struct Weapon
{
    struct Kick { double pitchMin, pitchMax, yawMin, yawMax; };
    struct Sway { double maxAngle, lerp, pitch, yaw, horiz, vert; };
    Kick view[2], gun[2];
    double minMagnitude[2];
    double accel[2], speedMax[2], speedDecay[2], staticDecay[2];   // the gun kick's spring
    double reducedBullets[2], reducedPercent[2];
    double centerSpeed[2];                                         // the fields, the ADS one without its attachments' scale
    double centerScale;                                            // that scale
    double reductionRate, reductionLimit, returnRate;
    double maxPitch, maxYaw;
    double idleAmount[2], idleSpeed[2];
    double fireTransition;                                         // seconds
    double fireTime;                                               // seconds
    Sway sway[2];
    double transitionLerp;
    bool aims, swayView;
};
// The right hand's weapon and, for a pair, the left hand's. Keeps the motion. Main thread, like all of these.
void Set(const Weapon& right, const Weapon* left);
// A shot of a hand (0 right, 1 left), first = the trigger was just pressed. It kicks at the next Step.
void Shot(int hand, bool first);
// Moves everything on by `ms` of play time, aim = the ADS fraction.
void Step(double ms, double aim);
void Reset();
// The player's view (three axis rows), and the arms on it (origin, three axis rows), both about the eye.
void View(float* axis9);
void Arms(float* xform12);
// Test harness: the state, the trace since the last Trace(true), and a fixed random sequence.
std::string Status();
void Trace(bool on);
std::string TraceText();
void Seed(unsigned seed);
}
