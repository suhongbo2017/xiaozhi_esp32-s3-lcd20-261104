#ifndef WAKE_THRESHOLD_H
#define WAKE_THRESHOLD_H

/*
 * ESP-independent wake-word threshold policy.
 *
 * MultiNet's advertised default is 0.20 (Kconfig CUSTOM_WAKE_WORD_THRESHOLD),
 * so it must not inherit WakeNet's 0.40 floor. WakeNet keeps its original
 * [0.40, 0.99] range; unknown engines keep the legacy [0.40, 0.99] behaviour.
 *
 * The firmware compiles these helpers into every build, so the static_asserts
 * below are enforced by the compiler rather than by documentation.
 */

enum class WakeWordEngineKind {
    kNone = 0,
    kWakeNet = 1,
    kMultiNet = 2,
};

struct WakeThresholdRange {
    float min;
    float max;
};

constexpr WakeThresholdRange WakeThresholdRangeFor(WakeWordEngineKind engine) {
    switch (engine) {
        case WakeWordEngineKind::kMultiNet:
            return {0.05f, 0.99f};
        case WakeWordEngineKind::kWakeNet:
        case WakeWordEngineKind::kNone:
        default:
            return {0.40f, 0.99f};
    }
}

constexpr const char* WakeWordEngineName(WakeWordEngineKind engine) {
    switch (engine) {
        case WakeWordEngineKind::kMultiNet:
            return "MultiNet";
        case WakeWordEngineKind::kWakeNet:
            return "WakeNet";
        default:
            return "none";
    }
}

constexpr float ClampWakeThreshold(float value, float min, float max) {
    return value < min ? min : (value > max ? max : value);
}

static_assert(ClampWakeThreshold(0.20f, 0.05f, 0.99f) == 0.20f,
              "MultiNet must keep the 0.20 default instead of raising it to 0.40");
static_assert(ClampWakeThreshold(0.20f, 0.40f, 0.99f) == 0.40f,
              "WakeNet must keep its original 0.40 floor");

#endif
