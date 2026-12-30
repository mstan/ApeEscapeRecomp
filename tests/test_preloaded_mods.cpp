#include "mod_packages.h"
#include "mod_media.h"

#include <filesystem>
#include <algorithm>
#include <iostream>
#include <string>

namespace fs = std::filesystem;

// These bundled packages contain no donor media. Fail explicitly if a fixture
// unexpectedly starts depending on it, rather than opening external game data.
namespace PSXRecompV4 {
bool load_mod_media(const fs::path&, const std::string&, uint64_t,
                    const std::string&,
                    std::shared_ptr<const std::vector<uint8_t>>&,
                    std::string* error) {
    if (error) *error = "donor media is outside this catalog test";
    return false;
}
}

namespace {

constexpr const char* kGameId = "SCUS-94423";
constexpr const char* kDiscSha256 =
    "1ae17e78ebb8c782c7c1785b0a0bd7b0ee28235b8a0c83c8df887129899a852a";

int fail(const std::string& message) {
    std::cerr << "FAIL: " << message << "\n";
    return 1;
}

void no_op_plugin() {}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) return fail("expected preloaded and development mods roots");

    const fs::path source(argv[1]);
    {
        PSXRecompV4::ModPackage capture;
        std::string error;
        if (!PSXRecompV4::ModPackageManager::read_manifest(
                source / "packages/ape.enhancement.geometry-interpolation/1.0.0/manifest.toml",
                capture, &error)) return fail("capture manifest: " + error);
        if (capture.features.size() != 1 || !capture.features.front().default_enabled ||
            capture.features.front().channel != PSXRecompV4::ModChannel::Stable ||
            capture.features.front().hidden)
            return fail("geometry interpolation must be visible, stable and enabled by default");
        const auto rate = std::find_if(capture.options.begin(), capture.options.end(),
            [](const auto& o) {return o.id == "frame_rate";});
        if (rate == capture.options.end() || rate->feature_id != "geometry-interpolation" ||
            rate->type != PSXRecompV4::ModOptionType::Choice || rate->default_value != "60" ||
            rate->choices.size() != 3 || rate->choices[0].value != "display" ||
            rate->choices[1].value != "half" || rate->choices[2].value != "60")
            return fail("geometry interpolation needs frame_rate display/half/60 (default 60)");
        if (fs::exists(fs::path(argv[2]) / "packages/ape.development.scene-capture"))
            return fail("development capture package must not remain in the catalog");
    }
    const fs::path root =
        fs::temp_directory_path() / "apeescape-preloaded-mods-test";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::copy(source, root, fs::copy_options::recursive);
    if (fs::exists(source / "packages/ape.enhancement.frame-smoothing"))
        return fail("frame smoothing must stay outside the active catalog");
    if (fs::exists(fs::path(argv[2]) / "packages/ape.enhancement.frame-smoothing"))
        return fail("retired frame smoothing must not remain in development");

    size_t manifest_count = 0;
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(root / "packages")) {
        if (!entry.is_regular_file() ||
            entry.path().filename() != "manifest.toml") {
            continue;
        }
        ++manifest_count;
        PSXRecompV4::ModPackage package;
        std::string error;
        if (!PSXRecompV4::ModPackageManager::read_manifest(
                entry.path(), package, &error)) {
            return fail("manifest parse failed: " + error);
        }
    }
    if (manifest_count != 7) return fail("expected seven package manifests");

    PSXRecompV4::mod_clear_plugins_for_tests();
    for (const char* id : {
             "ape.widescreen.16-9",
             "ape.widescreen.21-9",
             "ape.widescreen.adaptive",
             "ape.fmv.skip",
             "ape.gadgets.quick-select",
             "ape.fix.analog-run",
             "ape.fix.prop-visibility",
             "ape.presentation.capture", "ape.presentation.unlocked-defaults",
             "ape.diagnostics",
             "ape.diagnostics.osd"}) {
        if (!PSXRecompV4::mod_register_activation_plugin(id, no_op_plugin))
            return fail(std::string("could not register test plugin ") + id);
    }

    PSXRecompV4::ModPackageManager manager(root);
    std::string error;
    if (!manager.scan(&error)) return fail("catalog scan failed: " + error);
    if (!manager.load_state(&error)) return fail("default state failed: " + error);
    if (manager.packages().size() != 7)
        return fail("expected seven package families");

    const auto default_plan = manager.resolve(kGameId, "", kDiscSha256);
    if (!default_plan.ok || !default_plan.writes.empty() ||
        default_plan.plugins.size() != 7 ||
        default_plan.plugins[0].id != "ape.diagnostics" ||
        default_plan.plugins[1].id != "ape.presentation.capture" ||
        default_plan.plugins[2].id != "ape.presentation.unlocked-defaults" ||
        default_plan.plugins[3].id != "ape.fmv.skip" ||
        default_plan.plugins[4].id != "ape.widescreen.adaptive" ||
        default_plan.plugins[5].id != "ape.fix.analog-run" ||
        default_plan.plugins[6].id != "ape.fix.prop-visibility") {
        return fail("unexpected default catalog with geometry interpolation enabled");
    }
    if (!manager.set_feature_enabled("ape.diagnostics", "recording", false, &error))
        return fail(error);
    if (!manager.set_feature_enabled("ape.enhancement.geometry-interpolation",
            "geometry-interpolation", true, &error)) return fail(error);
    const auto geometry_plan = manager.resolve(kGameId, "", kDiscSha256);
    if (!geometry_plan.ok || geometry_plan.plugins.size() != 6 ||
        std::none_of(geometry_plan.plugins.begin(),geometry_plan.plugins.end(),
            [](const auto& plugin) {return plugin.id == "ape.presentation.capture";}) ||
        std::none_of(geometry_plan.plugins.begin(),geometry_plan.plugins.end(),
            [](const auto& plugin) {return plugin.id == "ape.presentation.unlocked-defaults";}))
        return fail("enabled geometry interpolation did not select the presenter and the Unlocked Frames defaults (plugins: " + std::to_string(geometry_plan.plugins.size()) + (geometry_plan.errors.empty() ? std::string() : ", " + geometry_plan.errors.front()) + ")");
    if (!manager.set_feature_enabled("ape.enhancement.geometry-interpolation",
            "geometry-interpolation", false, &error)) return fail(error);
    if (!manager.save_state(&error) || !manager.load_state(&error)) return fail(error);
    if (manager.feature_enabled("ape.enhancement.geometry-interpolation", "geometry-interpolation"))
        return fail("saved Off must override the geometry interpolation default");
    if (!manager.set_feature_enabled(
            "ape.enhancement.skip-fmvs", "skip-fmvs", false, &error)) {
        return fail(error);
    }

    if (!manager.set_feature_enabled(
            "ape.enhancement.widescreen", "widescreen", true, &error)) {
        return fail(error);
    }
    for (const auto& [choice, plugin] :
         {std::pair{"16:9", "ape.widescreen.16-9"},
          std::pair{"21:9", "ape.widescreen.21-9"},
          std::pair{"adaptive", "ape.widescreen.adaptive"}}) {
        if (!manager.set_feature_option(
                "ape.enhancement.widescreen", "widescreen",
                "aspect", choice, &error)) {
            return fail(error);
        }
        const auto plan = manager.resolve(kGameId, "", kDiscSha256);
        if (!plan.ok || plan.plugins.size() != 3 ||
            plan.plugins.front().id != plugin ||
            plan.plugins.back().id != "ape.fix.prop-visibility") {
            return fail(std::string("wrong widescreen plugin for ") + choice);
        }
    }

    if (!manager.set_feature_enabled(
            "ape.enhancement.widescreen", "widescreen", false, &error))
        return fail(error);
    if (manager.set_feature_enabled("ape.enhancement.frame-smoothing",
            "temporal-blending", true, &error))
        return fail("retired interpolation unexpectedly resolved");
    if (!manager.set_feature_enabled("ape.enhancement.quick-gadget-select",
            "quick-gadget-select", true, &error)) return fail(error);

    /*
     * Quick Gadget Select is one vblank plugin plus one main_exe instruction
     * patch. That patch has to be a declarative write rather than a
     * psx_mod_write_code_word() from an activation callback: activation runs
     * before the guest boots, so the game's own EXE load would overwrite it.
     * Asserting the write is planned is what tells the two apart -- a
     * plugin-count assertion passes either way while the patch does nothing.
     */
    const auto quick_select_plan = manager.resolve(kGameId, "", kDiscSha256);
    if (!quick_select_plan.ok || quick_select_plan.plugins.size() != 3 ||
        quick_select_plan.plugins.front().id != "ape.gadgets.quick-select" ||
        quick_select_plan.plugins.back().id != "ape.fix.prop-visibility") {
        return fail("wrong Quick Gadget Select plugin plan");
    }
    if (quick_select_plan.writes.size() != 1)
        return fail("Quick Gadget Select did not plan its guest-code patch");
    {
        const auto& write = quick_select_plan.writes.front();
        const std::vector<uint8_t> expected{0xD2, 0xC2, 0x43, 0x80};
        const std::vector<uint8_t> replacement{0x7C, 0x8F, 0x01, 0x08};
        if (write.target != PSXRecompV4::ModPatchTarget::MainExe ||
            write.location != 0x80063B6Cull || write.expected != expected ||
            write.replacement != replacement) {
            return fail("wrong Quick Gadget Select guest-code patch");
        }
    }

    if (!manager.set_feature_enabled(
            "ape.enhancement.quick-gadget-select", "quick-gadget-select",
            false, &error)) {
        return fail(error);
    }
    if (!manager.set_feature_enabled("ape.fix.analog-run", "analog-run",
            false, &error)) return fail(error);
    const auto disabled_plan = manager.resolve(kGameId, "", kDiscSha256);
    if (!disabled_plan.ok || !disabled_plan.writes.empty() ||
        disabled_plan.plugins.size() != 1 ||
        disabled_plan.plugins.front().id != "ape.fix.prop-visibility")
        return fail("prop correction must remain enabled independently of enhancements");

    fs::remove_all(root, ec);
    std::cout << "Ape Escape preloaded mods: 7 packages, default recording, Analog Run Fix and prop visibility, "
                 "3 widescreen choices, geometry interpolation on by default, saved Off respected, "
                 "Skip FMVs migrated from Settings, "
                 "Quick Gadget Select default-off with a declarative "
                 "slingshot-block patch, stock guest code untouched by default\n";
    return 0;
}
