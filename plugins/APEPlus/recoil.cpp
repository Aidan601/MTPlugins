// Recoil and idle motion of the first person view, see recoil.h.
#include "recoil.h"
#include <algorithm>
#include <cmath>
#include <cstdio>

namespace ba::recoil
{
namespace
{
    Weapon g_w[2]{};
    bool g_have = false, g_pair = false;

    struct Hand { bool queued = false, first = false; double lastShot = -1e9; } g_hand[2];
    double g_now = 0;                    // ms of play time
    double g_restrict = 0;               // ms the reduced kick lasts
    double g_reduction = 0, g_lastKick = -1e9;
    double g_kickVel[3] = {}, g_kick[3] = {};
    double g_gunVel[2] = {}, g_gun[2] = {};
    double g_sway[2] = {}, g_swayOfs[2] = {};   // pitch and yaw lag, left and up offset
    double g_idleClock = 0, g_idleLerp = 1;
    double g_viewAngles[3] = {}, g_gunAngles[3] = {};

    bool g_trace = false;
    std::string g_traceText;

    unsigned g_rand = 1;
    double Random() { g_rand = g_rand * 214013u + 2531011u; return double((g_rand >> 16) & 0x7FFF) / 32768.0; }
    double Between(double lo, double hi) { return lo + (hi - lo) * Random(); }
    double Lerp(const double (&v)[2], double t) { return v[0] + (v[1] - v[0]) * t; }

    bool Firing(int hand) { return g_now - g_hand[hand].lastShot < g_w[hand].fireTime * 1000; }

    // what a shot kicks with from the hip: a pair adds up while both hands fire
    Weapon::Kick HipKick(const Weapon::Kick (Weapon::*k)[2])
    {
        const Weapon::Kick& r = (g_w[0].*k)[0];
        if (!g_pair || !Firing(1)) return r;
        const Weapon::Kick& l = (g_w[1].*k)[0];
        if (!Firing(0)) return l;
        return {r.pitchMin + l.pitchMin, r.pitchMax + l.pitchMax, r.yawMin + l.yawMin, r.yawMax + l.yawMax};
    }

    void Kick(int hand, double aim)
    {
        const Weapon& w = g_w[0];
        const bool aimed = aim >= 1;
        const double scale = g_restrict > 0 ? w.reducedPercent[aimed] * 0.01 : 1;
        Weapon::Kick k = aimed ? w.view[1] : HipKick(&Weapon::view);
        double least = w.minMagnitude[aimed];
        double reduction = 0;
        if (aimed && w.reductionRate > 0)
        {
            reduction = g_hand[hand].first ? g_reduction - (g_now - g_lastKick) * 0.001 * w.returnRate : g_reduction + w.reductionRate;
            reduction = std::max(0.0, std::min(reduction, w.reductionLimit));
            for (double* v : {&k.pitchMin, &k.pitchMax, &k.yawMin, &k.yawMax}) *v *= 1 - reduction;
        }
        if (aimed) least *= 1 - w.reductionRate;
        g_reduction = reduction;
        g_lastKick = g_now;
        double pitch = Between(k.pitchMin, k.pitchMax), yaw = Between(k.yawMin, k.yawMax);
        const double length = std::hypot(pitch, yaw);
        if ((aimed || !g_pair) && least > length && length > 0) { pitch *= least / length; yaw *= least / length; }
        g_kickVel[0] = -std::fabs(pitch) * scale;
        g_kickVel[1] = yaw * scale;
        g_kickVel[2] = -0.5 * g_kickVel[1];

        const Weapon::Kick g = aim > 0 ? w.gun[1] : HipKick(&Weapon::gun);
        const double gp = Between(g.pitchMin, g.pitchMax) * scale, gy = Between(g.yawMin, g.yawMax) * scale;
        g_gunVel[0] += gp;
        g_gunVel[1] += gy;
        if (g_trace)
        {
            char b[160];
            snprintf(b, sizeof b, "shot %.3f kick %.4f %.4f %.4f gun %.4f %.4f scale %.3f reduction %.3f\n", g_now, g_kickVel[0], g_kickVel[1], g_kickVel[2], gp, gy, scale, reduction);
            g_traceText += b;
        }
    }

    // from the hip the game reads the ADS field too, a pair the hip field
    double CenterSpeed(double aim)
    {
        if (aim > 0.5) return g_w[0].centerSpeed[1] * g_w[0].centerScale;
        if (!g_pair) return g_w[0].centerSpeed[1];
        if (!Firing(1)) return g_w[0].centerSpeed[0];
        return g_w[1].centerSpeed[0] + (Firing(0) ? g_w[0].centerSpeed[0] : 0);
    }

    void ViewKick(double ms, double aim)
    {
        const double center = CenterSpeed(aim);
        for (; ms > 0; ms -= 5)
        {
            const double dt = std::min(ms, 5.0) * 0.001;
            for (int i = 0; i < 3; ++i)
            {
                double &v = g_kickVel[i], &a = g_kick[i];
                if (v == 0 && a == 0) continue;
                if (a != 0) v += (a > 0 ? -center : center) * dt;
                double step = v * dt;
                if (a * step < 0) step *= 0.06;
                if ((a + step) * a < 0) { a = v = 0; continue; }
                a += step;
                if (a == 0) v = 0;
                else if (std::fabs(a) > 10) { a = a > 0 ? 10 : -10; v = 0; }
            }
        }
    }

    // one axis of the gun's spring for up to 5 ms, true at rest
    bool Spring(double dt, double& a, double& v, double cap, double accel, double speedMax, double speedDecay, double staticDecay)
    {
        if (std::fabs(a) < 0.25 && std::fabs(v) < 1) { a = v = 0; return true; }
        a += v * dt;
        if (a > cap) { a = cap; v = std::min(v, 0.0); }
        if (a < -cap) { a = -cap; v = std::max(v, 0.0); }
        if (a != 0) v += (a > 0 ? -accel : accel) * dt;
        v -= v * speedDecay * dt;
        const double still = staticDecay * dt;
        v = v > 0 ? std::max(0.0, v - still) : std::min(0.0, v + still);
        v = std::max(-speedMax, std::min(v, speedMax));
        return false;
    }

    void GunKick(double ms, double aim)
    {
        const Weapon& w = g_w[0];
        const double t = w.aims ? aim : 0;
        for (; ms > 0; ms -= 5)
        {
            const double dt = std::min(ms, 5.0) * 0.001;
            const bool p = Spring(dt, g_gun[0], g_gunVel[0], w.maxPitch, Lerp(w.accel, t), Lerp(w.speedMax, t), Lerp(w.speedDecay, t), Lerp(w.staticDecay, t));
            const bool y = Spring(dt, g_gun[1], g_gunVel[1], w.maxYaw, Lerp(w.accel, t), Lerp(w.speedMax, t), Lerp(w.speedDecay, t), Lerp(w.staticDecay, t));
            if (p && y) break;
        }
    }

    double Track(double target, double now, double rate, double dt)
    {
        const double err = target - now, step = rate * err * dt;
        return std::fabs(err) <= 0.001 || std::fabs(step) > std::fabs(err) ? target : now + step;
    }

    // the gun lags behind a turning view, which the kick turns
    void Sway(const double* turned, double ms, double aim)
    {
        const Weapon& w = g_w[0];
        const bool ads = w.aims && aim > 0;
        const Weapon::Sway& s = w.sway[ads];
        double lerp = s.lerp;
        if (ads && w.transitionLerp != 0 && (aim < 1 || std::fabs(g_sway[1]) > s.maxAngle)) lerp = w.transitionLerp;
        const double dt = ms * 0.001, perTick = 1 / (60 * dt);
        const double pitch = std::max(-s.maxAngle, std::min(turned[0] * perTick, s.maxAngle));
        const double yaw = std::max(-s.maxAngle, std::min(turned[1] * perTick, s.maxAngle));
        g_swayOfs[0] = Track(yaw * s.horiz, g_swayOfs[0], lerp, dt);
        g_swayOfs[1] = Track(pitch * s.vert, g_swayOfs[1], lerp, dt);
        g_sway[0] = Track(pitch * s.pitch, g_sway[0], lerp, dt);
        g_sway[1] = Track(yaw * s.yaw, g_sway[1], lerp, dt);
    }

    void Axis(const double* angles, float* m)
    {
        const double r = 3.14159265358979 / 180;
        const double sp = std::sin(angles[0] * r), cp = std::cos(angles[0] * r), sy = std::sin(angles[1] * r), cy = std::cos(angles[1] * r);
        const double sr = std::sin(angles[2] * r), cr = std::cos(angles[2] * r);
        const double v[9] = {cp * cy, cp * sy, -sp, sr * sp * cy - cr * sy, sr * sp * sy + cr * cy, sr * cp, cr * sp * cy + sr * sy, cr * sp * sy - sr * cy, cr * cp};
        for (int i = 0; i < 9; ++i) m[i] = float(v[i]);
    }
}

void Set(const Weapon& right, const Weapon* left)
{
    g_w[0] = right;
    g_pair = left != nullptr;
    if (left) g_w[1] = *left;
    g_have = true;
}

void Shot(int hand, bool first)
{
    g_hand[hand].queued = true;
    g_hand[hand].first = first;
}

void Step(double ms, double aim)
{
    if (!g_have || ms <= 0) return;
    ms = std::min(ms, 250.0);
    g_now += ms;
    g_restrict = std::max(0.0, g_restrict - ms);
    const Weapon& w = g_w[0];
    for (int h = 0; h < 2; ++h) if (g_hand[h].queued) g_hand[h].lastShot = g_now;
    for (int h = 0; h < 2; ++h)
    {
        if (!g_hand[h].queued) continue;
        const bool aimed = aim >= 1;
        if (g_hand[h].first) g_restrict = g_w[h].fireTime * g_w[h].reducedBullets[aimed] * 1000;   // Fire Delay is over by now
        g_hand[h].queued = false;
        Kick(h, aim);
    }

    const double before[3] = {g_kick[0], g_kick[1], g_kick[2]};
    ViewKick(ms, aim);
    const double turned[2] = {g_kick[0] - before[0], g_kick[1] - before[1]};
    Sway(turned, ms, aim);
    GunKick(ms, aim);

    if (w.fireTransition <= 0) g_idleLerp = 1;
    else if (Firing(0) || (g_pair && Firing(1))) g_idleLerp = 0;
    else g_idleLerp = std::min(1.0, g_idleLerp + ms * 0.001 / w.fireTransition);
    const double t = w.aims ? aim : 0;
    // a weapon that sways the view advances the clock twice while it aims, as the game does
    g_idleClock += ms * Lerp(w.idleSpeed, t) * g_idleLerp * (w.swayView && aim > 0 ? 2 : 1);
    const double amount = Lerp(w.idleAmount, t) * 0.01;
    const double onGun = amount * (w.swayView ? 1 - aim : 1), onView = w.swayView ? amount * aim : 0;
    const double roll = std::sin(g_idleClock * 0.0005), yaw = std::sin(g_idleClock * 0.0007), pitch = std::sin(g_idleClock * 0.001);

    g_viewAngles[0] = g_kick[0] + onView * pitch;
    g_viewAngles[1] = g_kick[1] + onView * yaw;
    g_viewAngles[2] = g_kick[2];
    g_gunAngles[0] = g_gun[0] - g_sway[0] + onGun * pitch;
    g_gunAngles[1] = g_gun[1] - g_sway[1] + onGun * yaw;
    g_gunAngles[2] = onGun * roll;
    if (g_trace && g_traceText.size() < 400000)
    {
        char b[240];
        snprintf(b, sizeof b, "step %.3f aim %.3f view %.4f %.4f %.4f spring %.4f %.4f sway %.4f %.4f ofs %.4f %.4f gun %.4f %.4f %.4f idle %.3f\n", g_now, aim, g_kick[0], g_kick[1], g_kick[2],
                 g_gun[0], g_gun[1], g_sway[0], g_sway[1], g_swayOfs[0], g_swayOfs[1], g_gunAngles[0], g_gunAngles[1], g_gunAngles[2], g_idleClock);
        g_traceText += b;
    }
}

void Reset()
{
    for (Hand& h : g_hand) h = Hand{};
    g_restrict = g_reduction = 0;
    g_lastKick = -1e9;
    for (double* v : {g_kickVel, g_kick, g_viewAngles, g_gunAngles}) v[0] = v[1] = v[2] = 0;
    for (double* v : {g_gunVel, g_gun, g_sway, g_swayOfs}) v[0] = v[1] = 0;
    g_idleLerp = 1;
}

void View(float* axis9) { Axis(g_viewAngles, axis9); }

void Arms(float* xform12)
{
    float gun[9], view[9];
    Axis(g_gunAngles, gun);
    Axis(g_viewAngles, view);
    const float ofs[3] = {0, float(-g_swayOfs[0]), float(g_swayOfs[1])};
    for (int c = 0; c < 3; ++c)
    {
        xform12[c] = ofs[1] * view[3 + c] + ofs[2] * view[6 + c];
        for (int r = 0; r < 3; ++r) xform12[3 + r * 3 + c] = gun[r * 3] * view[c] + gun[r * 3 + 1] * view[3 + c] + gun[r * 3 + 2] * view[6 + c];
    }
}

std::string Status()
{
    if (!g_have) return "no weapon";
    char b[900];
    const Weapon& w = g_w[0];
    snprintf(b, sizeof b,
             "view %.4f %.4f %.4f, gun %.4f %.4f %.4f, %s\n"
             "ADS view kick pitch %g..%g yaw %g..%g least %g center %g x%g, gun kick pitch %g..%g yaw %g..%g accel %g speed %g decay %g static %g\n"
             "hip view kick pitch %g..%g yaw %g..%g least %g center %g, gun kick pitch %g..%g yaw %g..%g accel %g speed %g decay %g static %g\n"
             "reduced shots %g/%g at %g/%g %%, recoil reduction %g limit %g, gun max %g %g, idle %g/%g speed %g/%g transition %g, sway view %d, ADS sway max %g lerp %g/%g pitch %g yaw %g horiz %g vert %g",
             g_viewAngles[0], g_viewAngles[1], g_viewAngles[2], g_gunAngles[0], g_gunAngles[1], g_gunAngles[2], g_pair ? "pair" : "one gun",
             w.view[1].pitchMin, w.view[1].pitchMax, w.view[1].yawMin, w.view[1].yawMax, w.minMagnitude[1], w.centerSpeed[1], w.centerScale,
             w.gun[1].pitchMin, w.gun[1].pitchMax, w.gun[1].yawMin, w.gun[1].yawMax, w.accel[1], w.speedMax[1], w.speedDecay[1], w.staticDecay[1],
             w.view[0].pitchMin, w.view[0].pitchMax, w.view[0].yawMin, w.view[0].yawMax, w.minMagnitude[0], w.centerSpeed[0],
             w.gun[0].pitchMin, w.gun[0].pitchMax, w.gun[0].yawMin, w.gun[0].yawMax, w.accel[0], w.speedMax[0], w.speedDecay[0], w.staticDecay[0],
             w.reducedBullets[0], w.reducedBullets[1], w.reducedPercent[0], w.reducedPercent[1], w.reductionRate, w.reductionLimit, w.maxPitch, w.maxYaw,
             w.idleAmount[0], w.idleAmount[1], w.idleSpeed[0], w.idleSpeed[1], w.fireTransition, w.swayView ? 1 : 0,
             w.sway[1].maxAngle, w.sway[1].lerp, w.transitionLerp, w.sway[1].pitch, w.sway[1].yaw, w.sway[1].horiz, w.sway[1].vert);
    return b;
}

void Trace(bool on) { g_trace = on; if (on) g_traceText.clear(); }
std::string TraceText() { return g_traceText; }
void Seed(unsigned seed) { g_rand = seed; }
}
