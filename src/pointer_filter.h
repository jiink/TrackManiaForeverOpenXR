#pragma once

#include <algorithm>
#include <cmath>

namespace tmoxr {
// One Euro filter (Casiez et al., 2012) for the laser pointer: a low-pass
// filter whose cutoff rises with speed. Slow aiming is smoothed strongly, which
// removes hand tremor (about 8-12 Hz); fast sweeps pass with little lag.
// Positions are 0..1 screen coordinates.
class PointerFilter {
public:
    void Reset(float x, float y) {
        x_ = x;
        y_ = y;
        speedX_ = speedY_ = 0.0f;
    }

    // seconds: time since the last Update or Reset.
    void Update(float x, float y, float seconds) {
        seconds = std::clamp(seconds, 0.001f, 0.1f);
        const float speedFollow = Follow(kSpeedCutoff, seconds);
        speedX_ += ((x - x_) / seconds - speedX_) * speedFollow;
        speedY_ += ((y - y_) / seconds - speedY_) * speedFollow;
        const float follow = Follow(kMinimumCutoff + kSpeedGain * std::hypot(speedX_, speedY_), seconds);
        x_ += (x - x_) * follow;
        y_ += (y - y_) * follow;
    }

    float X() const { return x_; }
    float Y() const { return y_; }

private:
    // Lower: steadier when aiming slowly, but slower to settle (Hz).
    static constexpr float kMinimumCutoff = 0.5f;
    // Higher: less lag in fast movement, but more shake gets through.
    static constexpr float kSpeedGain = 3.0f;
    static constexpr float kSpeedCutoff = 1.0f;

    static float Follow(float cutoff, float seconds) {
        const float rate = 6.2831853f * cutoff * seconds;
        return rate / (rate + 1.0f);
    }

    float x_ = 0.0f, y_ = 0.0f;
    float speedX_ = 0.0f, speedY_ = 0.0f;
};
} // namespace tmoxr
