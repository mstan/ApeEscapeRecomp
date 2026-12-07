cmake_minimum_required(VERSION 3.20)
project(ApeEscapeRecomp C CXX)
include(CTest)

set(CMAKE_C_STANDARD 99)
set(CMAKE_CXX_STANDARD 17)

set(PSXRECOMP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/psxrecomp-v4" CACHE PATH
    "Path to psxrecomp")

# Use the engine's measured ordered batching tier for fresh enhanced builds.
# Keep the original tier for fresh reference builds and honor an explicit
# -DPSX_GL_BATCH_IMPL=LLE override. Use separate build directories per tier.
if(PSX_EXECUTION_PROFILE STREQUAL "REFERENCE")
    set(_ape_gl_batch_default "LLE")
else()
    set(_ape_gl_batch_default "HLE")
endif()
set(PSX_GL_BATCH_IMPL "${_ape_gl_batch_default}" CACHE STRING
    "OpenGL textured batching: LLE or HLE")
unset(_ape_gl_batch_default)

include("${PSXRECOMP_ROOT}/runtime/runtime.cmake")

# Current psxrecomp emits the large game translation unit as numbered shards
# (see psxrecomp-v4/SPLITGEN_MIGRATION.md). Keep the monolithic fallback for
# older/generated source drops.
file(GLOB GAME_GENERATED_FULL CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/SCUS_944.23_full_[0-9]*.c")
list(FILTER GAME_GENERATED_FULL INCLUDE REGEX "SCUS_944[.]23_full_[0-9]+[.]c$")
list(SORT GAME_GENERATED_FULL)
if(NOT GAME_GENERATED_FULL)
    set(GAME_GENERATED_FULL
        "${CMAKE_CURRENT_SOURCE_DIR}/generated/SCUS_944.23_full.c")
endif()
set(GAME_GENERATED_DISPATCH
    "${CMAKE_CURRENT_SOURCE_DIR}/generated/SCUS_944.23_dispatch.c")

file(GLOB APE_MOD_PLUGIN_SOURCES CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/*.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/*.cpp")
list(REMOVE_ITEM APE_MOD_PLUGIN_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/ape_netplay_profile.c")

# Ape Escape's trusted mod catalog. Saved choices override fresh defaults.
#
# The FRAMEWORK stages this: PRELOADED_MODS_DIR below hands it to
# psxrecomp_add_runtime_target(), which wipes <exe-dir>/mods/bundled and copies
# both its own mods/builtin/packages and these packages into it, plus
# mods/preloaded/README.md -> mods/README.md. This repo must NOT copy the tree
# itself. It used to, with a hand-written POST_BUILD copy_directory into
# <exe-dir>/mods, and because that named the destination as a STRING, framework
# commit 4cc04be3's rename of the staged catalog from mods/packages to
# mods/bundled broke it without breaking anything a configure, compile or link
# step can see: the four ape.* packages went on landing in mods/packages, which
# neither the launcher nor Add-ModCatalog reads, and the release packager threw
# "Mod catalog is missing package(s) the sources define". Bead beads-eio.3.101.
set(APE_PRELOADED_MODS "${CMAKE_CURRENT_SOURCE_DIR}/mods/preloaded")

option(APE_NATIVE_IDLE_WAIT "Select the audited native frame wait" ON)
set(APE_NATIVE_IDLE_WAIT_SITES "")
if(APE_NATIVE_IDLE_WAIT)
    if(NOT COMMAND psxrecomp_native_idle_wait)
        message(FATAL_ERROR "APE_NATIVE_IDLE_WAIT needs a framework with native wait-policy support")
    endif()
    # SCUS-94423: v_wait, target counter 0x800A9BB0. One stack timeout
    # decrement and two interrupt edges per pass; no other counter exits/MMIO.
    set(APE_NATIVE_IDLE_WAIT_SITES 0x8002E6C0 0x8002E708)
endif()

psxrecomp_add_runtime_target(psx-runtime
    PGXP
    NATIVE_IDLE_WAIT_SITES ${APE_NATIVE_IDLE_WAIT_SITES}
    GAME_GENERATED_FULL_C "${GAME_GENERATED_FULL}"
    GAME_GENERATED_DISPATCH_C "${GAME_GENERATED_DISPATCH}"
    EXTRAS_SOURCES ${APE_MOD_PLUGIN_SOURCES}
    DEBUG_PORT 4480
    WINDOW_TITLE "ApeEscapeRecomp"
    # No DEFAULT_BIOS_PATH: an absolute build-machine path must never be baked
    # into a release exe (runtime.cmake refuses it and warns). Omitting it takes
    # the framework default "bios/SCPH1001.BIN", which the runtime resolves
    # relative to the exe — and which now also accepts the region-qualified
    # "US-PSX-SCPH1001.BIN" spelling (recompiler/include/bios_rom_alias.h).
    DEFAULT_GAME_CONFIG_PATH "game.toml"
    EXCLUDE_BUILTIN_MODS psx.enhancement.cd-speed psx.enhancement.fast-loading
    AUDIT_MOD_DIRS "${CMAKE_CURRENT_SOURCE_DIR}/mods/development"
    PRELOADED_MODS_DIR "${CMAKE_CURRENT_SOURCE_DIR}/mods/preloaded"
    LAUNCHER_BOXART "${CMAKE_SOURCE_DIR}/recomp/launcher/boxart.tga"
    # Per-game executable name so each title's process is distinct (killing/
    # launching one title by name never hits another's running instance).
    EXE_NAME "ApeEscapeRecomp"
    PRELOADED_MODS_DIR "${APE_PRELOADED_MODS}"
)

# Independent visible Mods controls; the shared recorder honors saved choices.
include("${PSXRECOMP_ROOT}/runtime/playtest_diagnostics.cmake")
psxrecomp_add_playtest_diagnostics(psx-runtime GAME_ID SCUS-94423 MOD_ID ape.diagnostics)

file(SHA256 "${CMAKE_CURRENT_SOURCE_DIR}/netplay/portable-openbios-x64-v1.json"
    APE_NETPLAY_QUALIFICATION_SHA256)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ape-netplay")
file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/ape-netplay/ape_netplay_profile_contract.h"
    CONTENT "#define APE_NETPLAY_QUALIFICATION_SHA256 \"@APE_NETPLAY_QUALIFICATION_SHA256@\"\n" @ONLY)
target_include_directories(psx-runtime PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/ape-netplay")
psxrecomp_add_implementation(psx-runtime
    NAME ape-host-profile CONTRACT portable-openbios-x64-v1
    HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/ape_netplay_profile.c"
    LLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/ape_netplay_profile.c"
    CONTRACT_FILES "${CMAKE_CURRENT_SOURCE_DIR}/netplay/portable-openbios-x64-v1.json")

# Explicit trial, independent of the approved presentation implementation.
# REFERENCE and an unqualified/default build keep the complete PGXP body.
option(APE_GEOMETRY_CONTROL_FRAMES "Use certified geometry-only terrain control frames" OFF)
set(_ape_control 0)
get_target_property(_ape_profile psx-runtime PSX_EXECUTION_PROFILE)
if(APE_GEOMETRY_CONTROL_FRAMES AND _ape_profile STREQUAL "ENHANCED")
    if(NOT PSX_PGXP_DEMAND_REGIONS)
        message(FATAL_ERROR "APE_GEOMETRY_CONTROL_FRAMES needs current PSX_PGXP_DEMAND_REGIONS sources")
    endif()
    set(_ape_control 1)
endif()
target_compile_definitions(psx-runtime PRIVATE APE_GEOMETRY_CONTROL_FRAMES=${_ape_control})
if(TARGET psx-runtime-pgxp)
    target_compile_definitions(psx-runtime-pgxp PRIVATE APE_GEOMETRY_CONTROL_FRAMES=${_ape_control})
endif()
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ape-control-selected.c"
    "const unsigned ape_geometry_control_selected=${_ape_control}u;\n")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ape-control-reference.c"
    "const unsigned ape_geometry_control_selected=0u;\n")
psxrecomp_add_implementation(psx-runtime
    NAME ape-geometry-control CONTRACT geometry-control-frame-${_ape_control}-v1
    HLE_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/ape-control-selected.c"
    LLE_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/ape-control-reference.c"
    CONTRACT_FILES "${CMAKE_CURRENT_SOURCE_DIR}/game.toml"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/mods/ape_presentation_capture.cpp"
        "${PSXRECOMP_ROOT}/runtime/include/mod_plugins.h"
        "${PSXRECOMP_ROOT}/runtime/src/mod_runtime.cpp"
        "${PSXRECOMP_ROOT}/runtime/src/bios_hle.c"
        "${PSXRECOMP_ROOT}/runtime/include/bios_hle.h"
        "${PSXRECOMP_ROOT}/runtime/src/func_override.c"
        "${CMAKE_CURRENT_LIST_FILE}")

if(BUILD_TESTING)
    add_executable(ape_netplay_profile_test tests/test_netplay_profile.c
        src/mods/ape_netplay_profile.c
        "${PSXRECOMP_ROOT}/runtime/src/mod_netplay.c"
        "${PSXRECOMP_ROOT}/runtime/src/netplay_host_profile.c"
        "${PSXRECOMP_ROOT}/runtime/src/psx_sha256.c")
    target_include_directories(ape_netplay_profile_test PRIVATE
        "${PSXRECOMP_ROOT}/runtime/include" "${CMAKE_CURRENT_BINARY_DIR}/ape-netplay")
    if(MSVC)
        target_compile_options(ape_netplay_profile_test PRIVATE /UNDEBUG)
    else()
        target_compile_options(ape_netplay_profile_test PRIVATE -UNDEBUG)
    endif()
    # psx_sha256.h wraps recomp-mod-core (recomp_mod/sha256.h) since psxrecomp a343b085.
    target_link_libraries(ape_netplay_profile_test PRIVATE recomp-mod-core::core)
    add_test(NAME ape_netplay_profile_test COMMAND ape_netplay_profile_test)
    add_executable(ape_prop_visibility_test tests/test_prop_visibility.c
        src/mods/ape_prop_visibility_plugin.c)
    target_include_directories(ape_prop_visibility_test PRIVATE "${PSXRECOMP_ROOT}/runtime/include")
    if(MSVC)
        target_compile_options(ape_prop_visibility_test PRIVATE /UNDEBUG)
    else()
        target_compile_options(ape_prop_visibility_test PRIVATE -UNDEBUG)
    endif()
    add_test(NAME ape_prop_visibility_test COMMAND ape_prop_visibility_test)
    add_executable(ape_presentation_capture_test
        tests/test_presentation_capture.cpp src/mods/ape_presentation_capture.cpp
        "${PSXRECOMP_ROOT}/runtime/src/presentation_scene.c"
        "${PSXRECOMP_ROOT}/runtime/src/presentation_draw.c")
    target_include_directories(ape_presentation_capture_test PRIVATE "${PSXRECOMP_ROOT}/runtime/include")
    target_compile_definitions(ape_presentation_capture_test PRIVATE APE_GEOMETRY_CONTROL_FRAMES=1)
    if(MSVC)
        target_compile_options(ape_presentation_capture_test PRIVATE /UNDEBUG)
    else()
        target_compile_options(ape_presentation_capture_test PRIVATE -UNDEBUG)
        target_link_libraries(ape_presentation_capture_test PRIVATE m)
    endif()
    add_test(NAME ape_presentation_capture_test COMMAND ape_presentation_capture_test)
    add_executable(ape_stick_response_test
        tests/test_stick_response.c
        "${PSXRECOMP_ROOT}/runtime/src/psx_stick.c"
    )
    target_include_directories(ape_stick_response_test PRIVATE
        "${PSXRECOMP_ROOT}/runtime/include"
    )
    if(NOT MSVC)
        target_link_libraries(ape_stick_response_test PRIVATE m)
    endif()
    add_test(
        NAME ape_stick_response_test
        COMMAND "$<TARGET_FILE:ape_stick_response_test>"
    )

    add_executable(ape_preloaded_mods_test
        tests/test_preloaded_mods.cpp
        "${PSXRECOMP_ROOT}/runtime/src/mod_packages.cpp"
        "${PSXRECOMP_ROOT}/runtime/src/crc32.c"
        "${PSXRECOMP_ROOT}/runtime/src/psx_sha256.c"
    )
    target_include_directories(ape_preloaded_mods_test PRIVATE
        "${PSXRECOMP_ROOT}/runtime/include"
        "${PSXRECOMP_ROOT}/recompiler/lib/toml11"
    )
    target_link_libraries(ape_preloaded_mods_test PRIVATE recomp-mod-core::core)
    add_test(
        NAME ape_preloaded_mods_test
        COMMAND "$<TARGET_FILE:ape_preloaded_mods_test>"
                "${CMAKE_CURRENT_SOURCE_DIR}/mods/preloaded"
                "${CMAKE_CURRENT_SOURCE_DIR}/mods/development"
    )

    # Release overlay staging: the shard cache and the overlay toolchain.
    #
    # Two things must reach a release for this title's overlays to run native on
    # a player's machine -- cache/<id>/<compiler>/<arch-abi>/<tag>/*.dll, and
    # overlay_toolchain/python/python.exe, which is the exact file the runtime
    # gates autocompile on (main.cpp tk_present). Omitting either fails NOTHING
    # at runtime: the loader falls back to the dirty-RAM interpreter and reports
    # itself healthy. That is how this title shipped its entire release history
    # with neither while game.toml promised an AOT cache.
    #
    # The test has two halves. The CONTRACT half always runs and needs no build
    # products: it asserts tools/package_release.ps1 delegates to the framework's
    # shared staging module and keeps no private copy of anything the module owns
    # (a locally formatted cache tag, an unpinned toolchain download, a warning
    # where a throw belongs, an AllowNoCache escape hatch). Every drift defect
    # this campaign found is a contract violation, so this is the half that
    # catches them cheaply. The ARTIFACT half validates a real staged tree or
    # release zip when one is present -- set PSX_RELEASE_STAGE or PSX_RELEASE_ZIP,
    # or let it discover release-stage/ and *-windows-x64.zip -- and is skipped
    # (loudly, in the log) otherwise, because producing a package needs the
    # game's disc image and a full Release build and so cannot run in a bare
    # checkout.
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME ape_vwait_contract_test
        COMMAND "${Python3_EXECUTABLE}"
                "${PSXRECOMP_ROOT}/runtime/tests/native_wait_caller.py"
                --framework "${PSXRECOMP_ROOT}" --cc "${CMAKE_C_COMPILER}"
                --generated "${CMAKE_CURRENT_SOURCE_DIR}/generated"
                --contract "${CMAKE_CURRENT_SOURCE_DIR}/tests/vwait_contract.json")
    set_tests_properties(ape_vwait_contract_test PROPERTIES SKIP_RETURN_CODE 77 RUN_SERIAL TRUE)
    add_test(
        NAME ape_release_overlay_staging_test
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_release_overlay_staging.py"
                "${CMAKE_CURRENT_SOURCE_DIR}"
                "${PSXRECOMP_ROOT}"
    )
endif()
