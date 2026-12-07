// Unlocked Frames defaults for the launcher's "Geometry Interpolation" feature.
//
// When the feature is ON, the smoothness switches that passed the full-game check
// (the "ON3" set of workspace/tools/Play-Smooth.ps1) default ON, and the feature's
// "frame_rate" option picks the Vulkan present rate:
//   display -> PSX_X_VK_UNLOCKED_THREAD=1, PSX_X_VK_UNLOCKED_THREAD_DIV=1 (display refresh)
//   half    -> PSX_X_VK_UNLOCKED_THREAD=1, PSX_X_VK_UNLOCKED_THREAD_DIV=2 (half the refresh)
//   60      -> no PSX_X_VK_UNLOCKED_THREAD (60 FPS presentation)
// A switch that is already set in the environment (to anything, "0" included) keeps
// its value: dev runs and tests override the mod. Feature OFF = nothing set.
//
// Pure (no runtime calls): the caller passes its getenv. Unit test:
// tests/test_unlocked_defaults.cpp (ape_unlocked_defaults_test).
#pragma once
#include <cstring>

namespace ape_unlocked {

enum class Rate { Display, Half, Sixty };

// Option value -> rate. Empty/unknown values fall back to the manifest default.
inline Rate parse_rate(const char* v) {
    if (v && !std::strcmp(v, "half")) return Rate::Half;
    if (v && !std::strcmp(v, "display")) return Rate::Display;
    return Rate::Sixty;
}
inline const char* rate_name(Rate r) {
    return r == Rate::Half ? "half" : r == Rate::Sixty ? "60" : "display";
}

// static_init = read once while the exe starts (before any mod plan exists): the
// caller must also push the value through the switch's live key.
struct Switch { const char* key; bool static_init; };
inline constexpr Switch kSwitches[] = {
    {"PSX_X_VK_FENCE_PACE", false},        {"PSX_X_VK_TEXMIX_BATCH", false},
    {"PSX_X_INTERP_FAST", true},           {"PSX_X_AUDIO_FAST_RESUME", false},
    {"PSX_X_VK_UNLOCKED", false},          {"PSX_X_INTERP_LINES", true},
    {"PSX_X_VK_ONEPASS_BLEND", false},     {"PSX_X_VK_UNLOCKED_HOLD", false},
    {"PSX_X_VK_UNLOCKED_FENCE", false},    {"PSX_X_VK_CB_REUSE", false},
    {"PSX_X_VK_PRESENT_THREAD", false},    {"PSX_X_INTERP_PHASES", true},
    {"PSX_X_INTERP_WATER_BIND", true},     {"PSX_X_INTERP_REPROJECT", true},
    {"PSX_X_INTERP_BILLBOARD", true},      {"PSX_X_INTERP_OVERLAY_PRIMS", true},
    {"PSX_X_INTERP_POLYLINES", true},      {"PSX_X_INTERP_DRAWN_KEY", true},
    {"PSX_X_INTERP_OWN_POSE", true},       {"PSX_X_INTERP_BONE_POSE", true},
    {"PSX_X_INTERP_GADGET_FX", true},      {"PSX_X_INTERP_SWING_TRAIL", true},
    {"PSX_X_INTERP_INSTANCE_KEY", true},   {"PSX_X_INTERP_PUNCH_RIBBON", true},
    {"PSX_X_INTERP_INTRO", true},          {"PSX_X_INTERP_MENUS", true},
    {"PSX_X_INTERP_TITLE", true},          {"PSX_X_INTERP_EMPTY_SKIP", true},
    {"PSX_X_INTERP_SCENE_CUT", true},      {"PSX_X_INTERP_CATCH", true},
    {"PSX_X_INTERP_SCREEN_LERP", true},    {"PSX_X_INTERP_CAMERA_ORTHO", true},
    {"PSX_X_INTERP_ZOOM", true},           {"PSX_X_INTERP_SHOT_HOLD", true},
    {"PSX_X_INTERP_SPRITE_GUARD", true},   {"PSX_X_INTERP_INSTANCE_TRACK", true},
};
inline constexpr int kSwitchCount = int(sizeof(kSwitches) / sizeof(kSwitches[0]));
static_assert(kSwitchCount == 36, "the Play-Smooth ON3 set has 36 switches");

struct Entry {
    const char* key;
    const char* value;    // what the mod wants
    bool from_env;        // already set in the environment: left alone
    bool static_init;
};
struct Plan {
    bool enabled = false;
    Rate rate = Rate::Sixty;
    Entry entries[kSwitchCount + 2];
    int count = 0, from_mod = 0, from_env = 0;
};

template <class GetEnv>
Plan make_plan(bool enabled, Rate rate, GetEnv get) {
    Plan p;
    p.enabled = enabled;
    p.rate = rate;
    if (!enabled) return p;
    auto add = [&](const char* key, const char* value, bool static_init) {
        const char* e = get(key);
        const bool env = e && *e;
        p.entries[p.count++] = {key, value, env, static_init};
        ++(env ? p.from_env : p.from_mod);
    };
    for (const Switch& s : kSwitches) add(s.key, "1", s.static_init);
    if (rate != Rate::Sixty) {
        add("PSX_X_VK_UNLOCKED_THREAD", "1", false);
        add("PSX_X_VK_UNLOCKED_THREAD_DIV", rate == Rate::Half ? "2" : "1", false);
    }
    return p;
}

} // namespace ape_unlocked
