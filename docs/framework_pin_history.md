# Framework pin history (historical)

The `psxrecomp` framework used to be pinned via this hand-maintained
`psxrecomp-v4.pin` file. That mechanism has been **replaced by a real git
submodule**. That submodule was first named `psxrecomp-v4`; since the move to
the shared title app (2026-12) it is `psxrecomp` (see `.gitmodules`). Bump it
the normal way, to a commit on psxrecomp's default history, and refresh
`framework_pins.txt`:

    git -C psxrecomp fetch && git -C psxrecomp checkout <new-sha>
    git add psxrecomp framework_pins.txt && git commit -m "Pin psxrecomp <new-sha>"

At migration time the pointer moved to master `d2006e0`, which supersedes the
final pin below: the analog-stick / D-pad decouple fix that `8ce59f2` was pinned
off-master for landed on master as `dde268d` (an ancestor of `d2006e0`), so the
off-master pin is no longer needed.

The notes below are kept only as a historical changelog of which framework
build each ApeEscapeRecomp release was cut against.

---

# 2026-07-13 (v0.0.5): analog-stick / D-pad decouple — phantom camera fix.
# In analog pad mode the left analog stick was ALSO firing the digital D-pad
# bits: the default input map folds leftx±/lefty± onto up/down/left/right so the
# stick doubles as a D-pad for digital-only games. Ape Escape is locked to
# analog and uses the D-pad L/R to rotate the camera, so stick movement — and
# stick centre-drift past the deadzone — spun the camera with no input. The
# framework now suppresses the left/right analog-stick axes as button sources
# whenever the pad presents as analog, so the stick drives ONLY the analog axes
# and the D-pad bits come solely from the physical D-pad (as on real hardware).
# Class fix: every analog-mode title inherits it. Reported by VGEsoterica;
# verified live on an Xbox Series X pad (camera holds still, stick moves cleanly,
# physical D-pad still rotates).
#
# PINNED OFF-MASTER (minimal, matches exactly what was validated): this is
# v0.0.4's framework commit (e5a958f) plus ONLY the decouple fix. Framework
# master has since advanced to other commits (audio-reserve hardening, GTE
# threshold, overlay dispatch) that were NOT in this validated build, so we do
# NOT chase master for this release. The fix still wants landing on master for
# the other titles — tracked as a follow-up.
#
# CODEGEN note: BIOS regenerated from the PINNED emitter (e5a958f — 4439 dispatch
# entries) so the runtime links a matching BIOS, NOT the newer master emitter's
# 4406-entry output. Game C unchanged (runtime-only fix; the packager builds the
# validated generated/ as-is). Everything from v0.0.4 (disc-image boot guard)
# carries forward.
#
# RELEASE GATE (learned from v0.0.3): the packaged zip was extracted to a
# directory OUTSIDE any git checkout and launched clean (launcher up, no crash),
# and the controls fix was confirmed live on a physical Xbox Series X pad.
# branch=fix/analog-stick-dpad-decouple
# sha=8ce59f2
