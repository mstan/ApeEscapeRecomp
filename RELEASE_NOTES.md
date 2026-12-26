# Ape Escape release notes

## v0.6.0 - Analog Run Fix

- **Analog Run Fix** (Mods, on by default): Spike keeps running at full stick in every direction. The original game only runs at a complete 100% tilt, which many controllers miss on diagonals. Off gives the original behaviour. (#49)
- **Unlocked Frames** and **Geometry Interpolation** (Mods, optional): smoother motion on fast screens. The game's own speed is unchanged.
- Settings and native memory cards are kept. Save states are specific to their game build.

## v0.5.11 ? shared cross-platform packaging

Windows and Linux public/playtest packages use the shared release command. The title keeps its AppImage identity and writable data folder, and the old duplicate packagers are removed. Both channels retain experimental netplay disabled, Input Recording on by default with saved Off honored, and the optional diagnostic display off. Native memory cards and player settings are preserved.

## v0.5.10 - startup and shared framework fixes

- Remove an obsolete PGXP package reference that could prevent fresh-default startup. Picture controls remain in the shared settings.
- Include the shared CPU load-delay, interrupt and current-build snapshot fixes.
- Preserve default Fit to screen, independent recording choices and native memory cards. Older save states remain specific to their original build. CD Speed and Fast Loading packages remain excluded.

The framework source also carries qualified host-profile agreement and coordinated network-state fixes in [psxrecomp #996](https://github.com/RetroPortingToolKit/psxrecomp/pull/996). Experimental netplay remains disabled in this public Windows package. Its separate development qualification does not establish the original online-lobby case or native Linux/cross-build netplay. Full-campaign and native-card-write coverage are not claimed.

## v0.5.9

- Extend optional **Mods > Geometry Interpolation > 60 FPS geometry interpolation** to Vulkan. Gameplay keeps its native timing and uses native presentation for unsupported scenes.
- Choose OpenGL or Vulkan in **Settings > Display > Renderer**. Fresh profiles use OpenGL and Fit to screen. Existing renderer and aspect choices are preserved.
- Include recent psxrecomp and recomp-ui fixes. CD Speed and Fast Loading remain excluded from the package.

Thanks to tyscorp's OpenPete for inspiring the engine's display scheduling and Vulkan pipeline-cache work. [OpenPete](https://github.com/tyscorp/openpete) · [psxrecomp #979](https://github.com/RetroPortingToolKit/psxrecomp/pull/979)

## v0.5.7 - geometry interpolation and terrain continuity

- Add optional **Geometry Interpolation > 60 FPS geometry interpolation** in Mods. OpenGL samples explicit camera, model and terrain geometry while gameplay retains its native cadence. The feature defaults off.
- Retire the previous blending, reprojection and draw-replay implementations. Unsupported scenes and unavailable geometry pairs use native presentation; display-rate output is not included.
- Keep mailboxes visible within the resident terrain range and preserve separate lifetimes for reused mailbox models.
- Capture the original terrain and flat-textured subdivision edges so adjoining surfaces move together. Preserve the native camera projection separately from its authored orientation.
- Retain dithering controls, direct quicksave/hotkeys, default Fit to screen and existing saved choices. CD Speed and Fast Loading packages remain excluded.

Opening-level movement, camera turns, real jumps and current-build save/load were checked at 3x internal resolution, including matched Native/60 FPS guest-state fingerprints and retained-resource checks. Full-game coverage is not claimed. Fresh profiles retain the 4x Internal Resolution default. Native memory cards are preserved; save states remain build-specific.


## v0.5.6 - dithering control

- Add Dithering to **Mods > Image Filtering**: Game default, Off, Native (PS1) and Fine. These choices control the existing OpenGL renderer; other backends retain the preference for the next OpenGL session.
- Preserve the game's dithering default and explicit saved mod choices. Legacy `on`, `scaled`, `off` and `fine` preferences migrate when no newer feature selection exists.
- Include the shared engine's latest quicksave and hotkey corrections, while retaining the restored Settings controls, default Fit to screen and the excluded loading mods.

Enable Image Filtering to choose a dithering mode. Game default keeps the title's setting. The public release uses the shared audited source-build, original-disc overlay cache and selective runtime PGO pipeline. Save states remain specific to their build; native memory cards are preserved.

## v0.5.5 - video controls restored

- Restore Software/OpenGL/Vulkan selection, render/present threading and VSync including VRR in Settings. Vulkan is compiled into the Windows release again; OpenGL remains the default.
- Complete Mods with dynamic-resolution controls and exact supersampling, Raw CRT output, independent PGXP geometry/perspective switches, and OpenGL FXAA, bloom and custom `.pfx` shaders.
- Migrate legacy video preferences only when no explicit mod choice exists. Fresh widescreen profiles use Fit to screen; saved player choices remain authoritative.
- Keep failed frame interpolation/presentation controls, graphics presets/reset, hardware redetect and audio sample-rate controls removed. CD Speed and Fast Loading packages remain excluded.

The shared public release pipeline builds the renderer and audited original-disc overlay cache from source, with selective runtime PGO. Existing memory cards remain supported; save states are specific to their build.

## v0.5.4 — shared optimization release

Fresh settings enable Internal Resolution at 4x. The Mods selector offers 1x through 32x; saved choices are preserved, and GPU texture and memory limits still apply. Disabling the mod selects native resolution.

This build includes the combined qualified engine optimizations and uses the shared release pipeline with selective runtime PGO. CD Speed and Fast Loading packages are excluded. Existing memory cards remain supported.

Automated gameplay validation for this release batch is limited to Ape Escape and Tomba 2. The other titles use build and package checks followed by owner visual approval; no per-title performance gain is claimed.

# v0.5.3: audited native execution

Select audited native SDK waits by default in enhanced builds. Preserve the existing gameplay-only cycle-scale gate, source-built renderer, controller requirements and current mod defaults. Refresh generated code and original-disc overlay cache for framework ABI 35. Current opening-level movement and current-build save/load pass; final package timings are not extrapolated from the earlier prototype. A separate options-menu load watchdog remains under baseline classification.

# v0.5.2

v0.5.1's crowded-scene fix sped up all game code, which also made menus and
cutscenes that pace themselves by their own workload flip frames too early.
v0.5.2 applies the guest-cycle scale only during in-level play, using the
game's own screen-phase byte; everything else runs on the original timing.

Real-time A/B on the same build and route:

- Title / startup menu: frame timing identical to the unscaled game
  (v0.5.1 differed).
- Stage-select Professor briefing: 63 single-VBlank frame flips, against 64
  unscaled and 417 in v0.5.1.
- Dexter's Island while moving: no slowdown frames, as in v0.5.1 (16 unscaled).

Level intro flyovers and warp-ins also run unscaled. Not yet verified: the
stage-clear results screen and in-level boss cutscenes.

---

# v0.5.1

This release fixes the remaining crowded-scene slowdown with the shared guest
cycle scaling added to PSXRecomp. Ape Escape now charges recompiled CPU work at
half the previous guest-cycle rate while VBlank, timers, CD, SPU, and DMA stay
on the original PlayStation clock.

- Crabby Beach improved from 29.06 FPS with 18 delayed frames in 8.05 seconds
  to 30.06 FPS with every measured game frame taking exactly two VBlanks.
- Fourteen idle and movement samples across Dexter's Island, Primordial Ooze,
  Crabby Beach, Molten Lava, Sushi Temple, Frosty Retreat, and Thick Jungle held
  29.92-30.16 FPS and 59.60-60.08 guest VBlanks per second without delayed or
  one-VBlank gameplay frames.
- Current-format save-state save/load, four world-selector area transitions,
  populated memory-card reads, and active audio passed without softlocks,
  memory-card aborts, audio underruns, or audio overflow drops.
- Scale 2 is the smallest supported adjustment that fixes the measured misses;
  settled gameplay remains capped at the original 30 FPS cadence.
- Windows and Linux are now built from the same published source and framework
  commit. The v0.5.0 Windows-only external renderer executable is no longer a
  release input.

These measurements cover saved checkpoints and selected transitions rather
than a complete playthrough. The separate Fast Loading transition-noise and
Crumbling Castle investigation remains open.

---

# v0.5.0

Renderer HLE is enabled in the Windows build to reduce slowdown in busy areas.
It replaces an expensive rendering routine with native work while preserving
its caller-visible results. The implementation is selected when building;
there is no player setting to enable it.

- Retains v0.4.0's interpolation, internal-resolution presets, PGXP, filtering,
  and widescreen fixes.
- Prevents false spin-freeze diagnostics while the game is still submitting
  new drawing commands.
- The HLE prototype held approximately 30 FPS at sampled checkpoints in
  Crabby Beach, Primordial Ooze, Molten Lava, Sushi Temple, Frosty Retreat,
  Dexter's Island, and Thick Jungle. Dexter improved from approximately
  27-28 FPS to 30 FPS in the measured cases. These were short checkpoint
  samples, not complete level playthroughs.
- The updated renderer passed 256 ABI boundary comparisons. Production
  cold-boot smoke checks confirmed HLE activation with optional interpolation
  and widescreen selected. Those checks do not establish full gameplay
  compatibility for every enhancement combination.

Please playtest the affected levels and report the exact location, selected
mods, and hardware for any remaining slowdown, rendering errors, or crashes.
Full-game completion and the absence of every possible slowdown are not
claimed. Cold-boot checks also recorded startup pacing/audio stalls whose
cause has not been isolated; this release does not resolve every source of
slowdown. Memory-card saves remain the way to transfer progress across older
builds whose save-state format is rejected.

The release contains one Windows x64 HLE package and its SHA-256 checksum.
Game-specific HLE build inputs remain outside this source repository; the
validated executable identity is recorded in packaging/release/runtime.json.

---

# v0.4.0

Game-code interpolation replaces Frame Smoothing while retaining saved rate selections. Adds internal-resolution presets, PGXP geometry/perspective correction and filtering options. Fixes the GPU foreground classification behind flickering black wall polygons. The memory-card menu uses its native layout in widescreen. Late beach-ball appearance remains under investigation.

Enable the frame-rate and widescreen enhancements in Mods. Native game timing remains unchanged. These are playable preview builds; full-game completion is not recertified.

---

# Ape Escape Recompiled - v0.3.1

- Fixes the gameplay slowdown in Primordial Ooze reported in #18. The
  original-disc AOT scanner now recognizes functions with instructions before
  stack setup and delayed return-address saves, so these level functions ship
  as native code.
- Rebuilds and audits the original-disc overlay caches for Windows and Linux.
  This fixes the confirmed coverage gap; complete static coverage and a full
  playthrough are not claimed.
- Refreshes bundled Linux cache files when upgrading, so existing installations
  receive the corrected level code while retaining saves and settings.

---

# Ape Escape Recompiled - v0.3.0

- Ships precompiled code for 47 original-disc archive overlays and two minigame
  executables, with a verified source inventory and cache audit on both platforms.

---

# Ape Escape Recompiled - v0.2.1

- Replaces the removed Frame Rate package with default-off **Ape Escape Frame
  Smoothing**. Its display / 120 / 144 / 165 presents-per-second modes perform
  temporal blending while guest simulation, timers, VBlank, and audio remain
  stock. It is explicitly not motion-vector frame generation.
- Reworks the framework presenter so temporal blends, OpenGL driver waits, and
  `SDL_GL_SwapWindow` stay on the renderer's original thread and context. The
  previous shared-context presentation thread and its swap mutex are no longer
  used; no application mutex spans pacing, GL work, or swap.
- Adds cadence, context-ownership, default-off resolver, and package-layout
  coverage for the replacement.

---

# Ape Escape Recompiled - v0.2.0

This minor release adds Quick Gadget Select as a bundled gameplay mod, formally
ships save states and rewind, and refreshes the runtime/UI pins to the latest
release-tested PSXRecomp stack.

## New features

- **Quick Gadget Select**, contributed by mthsk, is now bundled on the Mods
  page. Press the equipped face button again to open the native-icon gadget row;
  right-stick use or another face-button press commits the selection.
- **Save states and rewind** are now part of the formal release surface. By
  default, F7 opens the save-state menu and F8 rewinds.

## Runtime and packaging

- Updates psxrecomp to include the latest CD, SIO/memory-card, dispatch, and
  save-state boundary fixes, plus the display-size plugin API needed by Quick
  Gadget Select.
- Updates recomp-ui to the latest launcher fixes, including small-display
  window fitting and current mod-page behavior.
- The Windows package now ships Ape's four title-specific mod packages beside
  the current framework-owned PSX mod catalog.

---

# Ape Escape Recompiled — v0.1.1

This patch improves the temporal frame-blending mod and trims the
launcher package to PlayStation-only assets.

## Frame blending

- Replaces the full-frame linear crossfade with a motion-adaptive clarity
  blend. Large pixel changes switch cleanly instead of showing two translucent
  poses, substantially reducing trails around moving characters and scenery.
- Follows the display refresh by default while retaining fixed 60, 120, 144,
  and 165 presentation-rate choices for testing.
- Keeps guest simulation, physics, timers, animation, and audio at their stock
  cadence. This remains temporal blending rather than motion-vector frame
  generation.

## Packaging

- Updates recomp-ui's asset staging so the Ape Escape package contains common
  launcher chrome and PlayStation art only, without controller or cartridge
  assets belonging to other consoles.

---

# Ape Escape Recompiled — v0.1.0

This release makes Ape Escape substantially smoother to control and present,
and moves its optional enhancements into the launcher's Mods catalog.

## Controls and presentation

- **Better joystick response.** Both sticks now use a radial response tuned
  around Ape Escape's own internal deadzone. Movement speed scales linearly
  from the edge of the host deadzone to full travel, cardinal and diagonal
  inputs reach the same speed, and gadget aiming preserves its direction
  without diagonal notching.
- **Frame interpolation.** The default-off Interpolated Frame Rate mod offers
  60, 120, 144, 165, and uncapped presentation while leaving game logic,
  physics, timers, and audio at the original cadence.
- **Better widescreen culling.** World models and terrain cells stay active
  across the wider frustum, substantially reducing side-of-screen pop-in.
  Grouped front-layer HUD correction also keeps more UI at the intended
  proportions.

## Mods and runtime

- Widescreen, interpolation, and Skip FMVs are now built-in, default-off
  packages on the launcher's **Mods** page.
- Widescreen offers 16:9, 21:9, and Adaptive modes; Adaptive follows the live
  window aspect from 4:3 through 21:9.
- OpenBIOS is included and selected by default. You can still choose your own
  legally obtained retail BIOS.
- The launcher and runtime include the latest mod-owned settings and renderer
  UI fixes.

## Before playing

Supply your own legally obtained Ape Escape (USA, SCUS-94423) disc image. It is
not included. This remains an in-development preview, so keep your saves backed
up and report any game-specific regressions.

---

# Ape Escape Recompiled — v0.0.6-alpha

Ape Escape boots from the real PlayStation BIOS and **plays** as a native
Windows program with no emulator behind it, on the
[PSXRecomp](https://github.com/mstan/psxrecomp) framework — the same pipeline
behind TombaRecomp and MegaManX6Recomp.

## ✨ New in v0.0.6 — brand-new launcher + widescreen fixes

- **A completely redesigned launcher.** Ape Escape now uses the shared
  [recomp-ui](https://github.com/mstan/recomp-ui) launcher — a PlayStation-themed
  front-end that replaces the old one:
  - **Real disc verification** — reads your disc's serial, region, and ISO header
    and shows a clear verified / warn / wrong-disc verdict.
  - **Memory cards** — per-slot enable, Browse an existing card or create a fresh
    blank one, with a live block-usage grid reading your actual saves.
  - **Deep display options** — aspect ratio (4:3 / 16:9 / 21:9), renderer,
    supersampling, antialiasing (Off / 2× / 4× / 8×), screen model, frame
    interpolation, and more.
  - **Controllers** — analog / digital / hybrid pad modes and full keyboard
    rebinding (all 24 inputs, including the analog-stick directions).
- **Widescreen validation continues.** UI proportion, character projection,
  and scene-culling behavior are being image-validated as the renderer evolves.

## 🕹️ New in v0.0.5 — controls fix (phantom camera rotation)

- **The camera no longer spins on its own, and the analog stick no longer
  rotates it.** On a controller, pushing the left stick to move — or even a
  slight stick centre-drift at rest — was also being read as D-pad left/right,
  which Ape Escape uses to rotate the camera. So the camera drifted constantly
  and swung whenever you moved. The left stick and the D-pad are now
  independent, exactly like a real DualShock: the **left stick moves** (analog
  only) and the **D-pad rotates the camera**. If your camera was rotating with
  no input, this release is the fix. Settings and saves carry over. Thanks to
  VGEsoterica for the report.

## 🛠️ New in v0.0.4 — critical boot fix

- **The v0.0.2 and v0.0.3 zips could not boot on user machines — fixed.**
  Those builds relied on a reference copy of the game's boot executable that
  only exists in a development checkout (it is game data, so it is never
  shipped in the zip). Without it the runtime's text-integrity guard never
  armed and the boot died silently just after the BIOS handed control to the
  game. The runtime now extracts that reference directly from **your disc
  image** — the same bytes the BIOS boots — so it works on every install.
  If you downloaded v0.0.2 or v0.0.3 and it closed itself moments after
  launch, this release is the fix; settings and saves carry over.

## 🆕 New in v0.0.3

- **L3 / R3 (stick clicks) now work.** Ape Escape uses the stick-click buttons
  for core moves, and they previously could not be produced by any input
  device. They are now first-class across the whole input stack:
  - **Controller:** clicking the left/right stick sends L3/R3 out of the box
    (`l3 = leftstick`, `r3 = rightstick` in `input.ini`, remappable).
  - **Keyboard:** bound to **T** / **Y** by default (continuing the
    Q/W/E/R shoulder row), rebindable on the launcher's Controls page.
  - Existing installs pick the new defaults up automatically unless you had
    explicitly set `l3`/`r3` in your own `input.ini`/`keybinds.ini`.

## 🆕 New in v0.0.2

- **Memory-card save / load now works.** The card screen completes reliably:
  progress saves and loads back on standard PS1 `.mcd` images. This closes the
  one gap called out in v0.0.1 (issue #4) — a framework-level fix to how a
  cooperative thread-switch is deferred across interrupt delivery, so the card
  read/write is only resumed at a boundary where its CPU state is coherent.
  Validated against MegaManX6 and Tomba (1) with no regression.

## ✅ What works

- **Boots and plays.** PS1 BIOS → disc detect → intro → title → gameplay, with
  **no known crashes**.
- **Dual-analog controller.** Ape Escape is built around the DualShock's two
  sticks (the right stick swings the net). Any plugged pad is auto-bound and
  presented to the game as a DualShock, including L3/R3 stick clicks; a
  keyboard folds onto the analog stick.
- **Memory-card save / load.** Standard PS1 `.mcd` images, emulator-compatible.
- **FMV + audio.** MDEC video and XA/SPU audio play; FMVs can be auto-skipped.
- **OpenGL renderer by default**, with a Software renderer selectable in the
  launcher. Optional supersampling + anti-aliasing.
- **Instant-boot (HLE).** Skips the BIOS boot animation and drops you into the
  game; the real recompiled BIOS stays linked for everything else.

## ✨ Widescreen (16:9 / 21:9)

Off by default — the game ships authentic 4:3. Turn it on in the launcher
(**Widescreen**). It renders a genuinely wider field of view:

- The 3D world fills the wider frame through Ape's stable
  projection-and-stretch path.
- The title's curved sky mesh fills the wide frame without affecting attract
  demo geometry.
- Ferris-wheel cabins remain visible throughout the amusement-park shot.
- 21:9 is also available (a fully-3D title has no authored-parallax ceiling).

Known rough edge on the widescreen path (4:3 is unaffected): very-wide views can
still expose the game's original distance pop-in. See `ISSUES.md`.

## Notes

- This package includes **no game assets, no disc data, and no BIOS** — you
  supply your own legally obtained Ape Escape (USA) disc image and `SCPH1001.BIN`
  on first launch. The executable contains a statically recompiled
  (machine-translated) build of the game's code, the same distribution model as
  N64: Recompiled.
- Disc formats: `.cue`+`.bin` (pick the `.cue`) or `.bin`. Do **not** convert to
  a 2048-byte "cooked" `.iso` — it discards the XA sectors used for FMV/audio.
- This is a very early preview; a full playthrough has not been verified.

PolyForm Noncommercial 1.0.0. Ape Escape is copyright Sony Computer
Entertainment / SIE.
