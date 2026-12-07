// ape_unlocked_defaults_test: Geometry Interpolation feature + frame_rate option +
// environment -> the switch set the mod applies (src/mods/ape_unlocked_defaults.h).
// Registered in psxrecomp-v4/runtime/runtime.cmake (the title CMakeLists is part of
// the execution identity).
#include "mods/ape_unlocked_defaults.h"

#include <cstdio>
#include <cstring>
#include <map>
#include <string>

using namespace ape_unlocked;

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

struct Env {
    std::map<std::string, std::string> v;
    const char* operator()(const char* k) const {
        auto it = v.find(k);
        return it == v.end() ? nullptr : it->second.c_str();
    }
};

static const Entry* find(const Plan& p, const char* key) {
    for (int i = 0; i < p.count; ++i)
        if (!std::strcmp(p.entries[i].key, key)) return &p.entries[i];
    return nullptr;
}
// The value the switch ends up with: the env's when set there, else the mod's.
static std::string effective(const Plan& p, const Env& env, const char* key) {
    if (const char* e = env(key)) if (*e) return e;
    const Entry* x = find(p, key);
    return x ? x->value : "";
}

int main() {
    // option value parsing (unknown/empty -> manifest default "display")
    CHECK(parse_rate("display") == Rate::Display);
    CHECK(parse_rate("half") == Rate::Half);
    CHECK(parse_rate("60") == Rate::Sixty);
    CHECK(parse_rate("") == Rate::Display);
    CHECK(parse_rate(nullptr) == Rate::Display);
    CHECK(parse_rate("bogus") == Rate::Display);
    CHECK(!std::strcmp(rate_name(Rate::Half), "half"));

    const Env none;
    // feature OFF: nothing at all
    {
        const Plan p = make_plan(false, Rate::Display, none);
        CHECK(!p.enabled && p.count == 0 && p.from_mod == 0 && p.from_env == 0);
    }
    // display: 36 switches + UNLOCKED_THREAD=1 DIV=1, all from the mod
    {
        const Plan p = make_plan(true, Rate::Display, none);
        CHECK(p.count == 38 && p.from_mod == 38 && p.from_env == 0);
        for (const Switch& s : kSwitches) {
            const Entry* e = find(p, s.key);
            CHECK(e && !std::strcmp(e->value, "1") && !e->from_env);
        }
        CHECK(effective(p, none, "PSX_X_VK_UNLOCKED_THREAD") == "1");
        CHECK(effective(p, none, "PSX_X_VK_UNLOCKED_THREAD_DIV") == "1");
        CHECK(effective(p, none, "PSX_X_INTERP_TITLE") == "1");
        CHECK(!find(p, "PSX_X_STATE_ALLOW_PROFILE_MISMATCH"));
    }
    // half: DIV=2
    {
        const Plan p = make_plan(true, Rate::Half, none);
        CHECK(p.count == 38 && p.from_mod == 38);
        CHECK(effective(p, none, "PSX_X_VK_UNLOCKED_THREAD") == "1");
        CHECK(effective(p, none, "PSX_X_VK_UNLOCKED_THREAD_DIV") == "2");
    }
    // 60: the switches but no UNLOCKED_THREAD
    {
        const Plan p = make_plan(true, Rate::Sixty, none);
        CHECK(p.count == 36 && p.from_mod == 36);
        CHECK(!find(p, "PSX_X_VK_UNLOCKED_THREAD") && !find(p, "PSX_X_VK_UNLOCKED_THREAD_DIV"));
        CHECK(effective(p, none, "PSX_X_VK_PRESENT_THREAD") == "1");
    }
    // explicit env wins (=0 and =1), counted as env
    {
        Env env;
        env.v["PSX_X_INTERP_TITLE"] = "0";
        env.v["PSX_X_VK_UNLOCKED_THREAD"] = "0";
        env.v["PSX_X_VK_CB_REUSE"] = "1";
        const Plan p = make_plan(true, Rate::Display, env);
        CHECK(p.count == 38 && p.from_env == 3 && p.from_mod == 35);
        CHECK(find(p, "PSX_X_INTERP_TITLE")->from_env);
        CHECK(effective(p, env, "PSX_X_INTERP_TITLE") == "0");
        CHECK(effective(p, env, "PSX_X_VK_UNLOCKED_THREAD") == "0");
        CHECK(effective(p, env, "PSX_X_VK_CB_REUSE") == "1");
        CHECK(!find(p, "PSX_X_INTERP_ZOOM")->from_env);
    }
    // 60 + env UNLOCKED_THREAD=1 DIV=3: the dev env still turns the thread on
    {
        Env env;
        env.v["PSX_X_VK_UNLOCKED_THREAD"] = "1";
        env.v["PSX_X_VK_UNLOCKED_THREAD_DIV"] = "3";
        const Plan p = make_plan(true, Rate::Sixty, env);
        CHECK(p.from_env == 0 && p.from_mod == 36);   // the mod does not touch the thread at 60
        CHECK(effective(p, env, "PSX_X_VK_UNLOCKED_THREAD_DIV") == "3");
    }
    // feature OFF ignores env too (nothing applied, nothing counted)
    {
        Env env;
        env.v["PSX_X_INTERP_TITLE"] = "1";
        const Plan p = make_plan(false, Rate::Half, env);
        CHECK(p.count == 0 && p.from_env == 0);
    }
    // static-init flags: the INTERP switches need a live push, the VK ones are read lazily
    CHECK(find(make_plan(true, Rate::Display, none), "PSX_X_INTERP_LINES")->static_init);
    CHECK(!find(make_plan(true, Rate::Display, none), "PSX_X_VK_PRESENT_THREAD")->static_init);

    if (failures) { std::fprintf(stderr, "ape_unlocked_defaults_test: %d failure(s)\n", failures); return 1; }
    std::printf("ape_unlocked_defaults_test: all checks passed\n");
    return 0;
}
