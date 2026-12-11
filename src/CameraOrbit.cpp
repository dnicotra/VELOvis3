#include "CameraOrbit.hpp"

#include "raymath.h"
#include <cmath>

namespace {

constexpr float kTwoPi   = 6.28318530718f;
constexpr float kDegrees = 0.01745329252f;  // radians per degree

constexpr float kEaseRate     = 2.5f;   // 1/s: speed eases in or out over about a second
constexpr float kResetRate    = 8.0f;   // 1/s: how quickly "reset view" unwinds the rotation
constexpr float kResetSeconds = 0.75f;  // length of that blend

Vector3 AxisVector(int axis)
{
    switch (axis) {
        case ORBIT_AXIS_BEAM:       return {0.0f, 0.0f, 1.0f};
        case ORBIT_AXIS_HORIZONTAL: return {1.0f, 0.0f, 0.0f};
        default:                    return {0.0f, 1.0f, 0.0f};
    }
}

// Swing half-angle in radians, kept off zero so the phase rate stays finite.
float SwingAmplitude(const OrbitSettings& s)
{
    return fmaxf(s.swingAngle, 1.0f) * kDegrees;
}

// Phase advance per second at full speed. A continuous orbit's phase is its
// angle; a swing's angle is amplitude * sin(phase), whose peak angular speed
// is amplitude * phase rate, so this keeps `speed` as the peak speed.
float PhaseSpeed(const OrbitSettings& s)
{
    const float speed = fmaxf(s.speed, 0.0f) * kDegrees;
    return s.pattern == ORBIT_PATTERN_SWING ? speed / SwingAmplitude(s) : speed;
}

} // namespace

float CameraOrbit::CycleSeconds(const OrbitSettings& s)
{
    const float w = PhaseSpeed(s);
    return w > 0.0f ? kTwoPi / w : 0.0f;
}

void CameraOrbit::Update(const OrbitSettings& s, Vector3 pivot, float dt)
{
    const float target = s.enabled ? 1.0f : 0.0f;
    if (s.smooth) {
        // Framerate-independent exponential ease, like the fly camera's.
        rate_ += (target - rate_) * (1.0f - expf(-kEaseRate * dt));
        if (fabsf(target - rate_) < 0.01f) rate_ = target;
    } else {
        rate_ = target;
    }

    if (rate_ > 0.0f)
        Advance(s, pivot, PhaseSpeed(s) * rate_ * dt);
    BlendTowardsIdentity(pivot, dt);
}

void CameraOrbit::Step(const OrbitSettings& s, Vector3 pivot, float phaseStep)
{
    rate_ = 1.0f;
    Advance(s, pivot, phaseStep);
}

void CameraOrbit::Advance(const OrbitSettings& s, Vector3 pivot, float phaseStep)
{
    if (phaseStep == 0.0f) return;

    float delta = phaseStep;
    if (s.pattern == ORBIT_PATTERN_SWING)
        delta = SwingAmplitude(s) * (sinf(phase_ + phaseStep) - sinf(phase_));
    phase_ = fmodf(phase_ + phaseStep, kTwoPi);
    if (s.reverse) delta = -delta;

    // Turn the current view about the axis through the pivot:
    // world' = r * (rot * fly + trans - pivot) + pivot.
    const Quaternion r = QuaternionFromAxisAngle(AxisVector(s.axis), delta);
    rot_   = QuaternionNormalize(QuaternionMultiply(r, rot_));
    trans_ = Vector3Add(Vector3RotateByQuaternion(Vector3Subtract(trans_, pivot), r), pivot);
}

void CameraOrbit::ResetView(bool animate)
{
    if (animate) {
        resetLeft_ = kResetSeconds;
    } else {
        rot_       = QuaternionIdentity();
        trans_     = Vector3Zero();
        resetLeft_ = 0.0f;
    }
}

void CameraOrbit::BlendTowardsIdentity(Vector3 pivot, float dt)
{
    if (resetLeft_ <= 0.0f) return;

    // Unwind the rotation about the pivot, so the view swings back round the
    // event instead of cutting across it; any translation not explained by
    // that rotation (left over from a pivot change) just fades out.
    const float   a        = 1.0f - expf(-kResetRate * dt);
    const Vector3 residual = Vector3Subtract(trans_,
                                 Vector3Subtract(pivot, Vector3RotateByQuaternion(pivot, rot_)));
    rot_   = QuaternionSlerp(rot_, QuaternionIdentity(), a);
    trans_ = Vector3Add(Vector3Subtract(pivot, Vector3RotateByQuaternion(pivot, rot_)),
                        Vector3Scale(residual, 1.0f - a));

    resetLeft_ -= dt;
    // Snap the last sliver away unless the orbit is still turning, in which
    // case the small remainder is indistinguishable from its own motion.
    if (resetLeft_ <= 0.0f && !Moving())
        ResetView(false);
}

Vector3 CameraOrbit::Point(Vector3 p) const
{
    return Vector3Add(Vector3RotateByQuaternion(p, rot_), trans_);
}

Vector3 CameraOrbit::Direction(Vector3 d) const
{
    return Vector3RotateByQuaternion(d, rot_);
}

Vector3 CameraOrbit::InverseDirection(Vector3 d) const
{
    return Vector3RotateByQuaternion(d, QuaternionInvert(rot_));
}
