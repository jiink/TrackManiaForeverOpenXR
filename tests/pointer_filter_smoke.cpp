// Measures the laser pointer's smoothing: how much hand tremor is left while
// holding still, and how far the dot trails a moving hand.
#include "pointer_filter.h"

#include <cstdio>

namespace {
int g_failures = 0;
void Expect(bool condition, const char* what) {
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", what);
    if (!condition) ++g_failures;
}

// Tremor of 0.25 degrees at two metres is about 0.0055 screen widths.
float Tremor(float time) {
    return 0.004f * std::sin(6.2831853f * 9.0f * time) + 0.0015f * std::sin(6.2831853f * 11.7f * time + 1.0f);
}

// The simple smoothing used before, for comparison.
float Previous(float position, float target) {
    const float moved = std::abs(target - position);
    return position + (target - position) * std::clamp(0.2f + moved * 40.0f, 0.2f, 1.0f);
}
} // namespace

int main() {
    for (const float rate : {72.0f, 90.0f, 120.0f}) {
        const float step = 1.0f / rate;
        tmoxr::PointerFilter filter;
        filter.Reset(0.5f, 0.5f);
        float previous = 0.5f, shake = 0.0f, previousShake = 0.0f, input = 0.0f;
        for (float time = 0.0f; time < 6.0f; time += step) {
            const float hand = 0.5f + Tremor(time);
            filter.Update(hand, 0.5f, step);
            previous = Previous(previous, hand);
            if (time < 1.0f) continue;
            input = std::max(input, std::abs(hand - 0.5f));
            shake = std::max(shake, std::abs(filter.X() - 0.5f));
            previousShake = std::max(previousShake, std::abs(previous - 0.5f));
        }
        std::printf("%.0f Hz: tremor kept: %.0f%% (before: %.0f%%)\n", rate, 100 * shake / input,
                    100 * previousShake / input);
        Expect(shake < 0.25f * input, "holding still removes most of the tremor");

        // Cross 60% of the screen in 0.4 s, then stop: how long until the dot arrives?
        filter.Reset(0.2f, 0.5f);
        float settled = 0.0f, trail = 0.0f;
        for (float time = 0.0f; time < 2.0f; time += step) {
            const float t = std::min(time / 0.4f, 1.0f);
            const float hand = 0.2f + 0.6f * t * t * (3.0f - 2.0f * t);
            filter.Update(hand, 0.5f, step);
            trail = std::max(trail, std::abs(hand - filter.X()));
            if (std::abs(0.8f - filter.X()) > 0.01f) settled = time;
        }
        std::printf("%.0f Hz: sweep trails by at most %.3f, within 0.01 of the target %.0f ms after the hand stops\n",
                    rate, trail, 1000 * (settled - 0.4f));
        Expect(trail < 0.12f && settled < 0.55f, "a fast sweep keeps up");
    }
    std::printf("%d failures\n", g_failures);
    return g_failures;
}
