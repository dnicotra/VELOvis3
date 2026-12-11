#pragma once
#include "raylib.h"

// Automatic orbit: turns the whole view about a world axis through a pivot.
//
// The orbit is a rigid rotation layered on top of the free-fly camera rather
// than a replacement for it: the fly camera still says where you look from,
// and the orbit carries that pose round the pivot. So mouse, touch and keys
// keep working while it turns (all still relative to the screen), any axis
// works — including the beam axis, which rolls the view — and changing the
// axis or pivot mid-orbit never makes the view jump.

enum OrbitAxis    { ORBIT_AXIS_VERTICAL = 0, ORBIT_AXIS_BEAM, ORBIT_AXIS_HORIZONTAL, ORBIT_AXIS_COUNT };
enum OrbitPivot   { ORBIT_PIVOT_EVENT_CENTRE = 0, ORBIT_PIVOT_ORIGIN, ORBIT_PIVOT_COUNT };
enum OrbitPattern { ORBIT_PATTERN_CONTINUOUS = 0, ORBIT_PATTERN_SWING, ORBIT_PATTERN_COUNT };

struct OrbitSettings {
    bool  enabled    = false;
    int   axis       = ORBIT_AXIS_VERTICAL;      // OrbitAxis
    int   pivot      = ORBIT_PIVOT_EVENT_CENTRE; // OrbitPivot
    int   pattern    = ORBIT_PATTERN_CONTINUOUS; // OrbitPattern
    float speed      = 20.0f;   // deg/s; the peak speed when swinging
    float swingAngle = 45.0f;   // deg either side of the starting view (swing only)
    bool  reverse    = false;   // turn the other way
    bool  smooth     = true;    // ease in and out instead of starting/stopping dead
    bool  aimAtPivot = true;    // turn to face the pivot when the orbit starts
};

class CameraOrbit {
public:
    // Advances the orbit by dt seconds, easing towards full speed while enabled
    // and towards rest when not (instantly unless settings.smooth).
    void Update(const OrbitSettings& s, Vector3 pivot, float dt);

    // Advances by an exact phase step at full speed, for recording seamless
    // loops: one cycle is 2*pi of phase. Nothing else moves the orbit here
    // (a reset-view blend waits), so whole cycles always close exactly.
    void Step(const OrbitSettings& s, Vector3 pivot, float phaseStep);

    // Starts a new cycle at the current view, so a swing is centred on it.
    void Restart() { phase_ = 0.0f; }
    // Stops dead, without easing out.
    void Halt()    { rate_ = 0.0f; }
    bool Moving() const { return rate_ > 0.0f; }

    // Undoes the accumulated rotation: blended over a moment, or at once.
    void ResetView(bool animate);
    bool Resetting() const { return resetLeft_ > 0.0f; }

    // Seconds for one full turn (or one full swing there and back) at full speed.
    static float CycleSeconds(const OrbitSettings& s);

    // Maps the fly camera's pose into the world.
    Vector3 Point(Vector3 p) const;
    Vector3 Direction(Vector3 d) const;
    Vector3 InverseDirection(Vector3 d) const;

private:
    void Advance(const OrbitSettings& s, Vector3 pivot, float phaseStep);
    void BlendTowardsIdentity(Vector3 pivot, float dt);

    Quaternion rot_   = {0.0f, 0.0f, 0.0f, 1.0f};  // world = rot_ * fly + trans_
    Vector3    trans_ = {0.0f, 0.0f, 0.0f};
    float phase_     = 0.0f;   // rad: turn angle (continuous) or swing phase
    float rate_      = 0.0f;   // fraction of full speed, eased in [0, 1]
    float resetLeft_ = 0.0f;   // s of reset-view blend remaining
};
