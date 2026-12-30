# Built-in Ape Escape mods

These packages are copied beside the runtime at build time and appear on the
launcher's Mods page. They contain metadata and guarded patches only; trusted
native callbacks are compiled into ApeEscapeRecomp itself.

Fresh profiles enable Skip FMVs, Fit to screen, Analog Run Fix, Geometry
Interpolation and the hidden prop visibility correction. Quick Gadget Select
starts off. Geometry Interpolation defaults to 60 FPS on OpenGL and Vulkan.
Vulkan also supports full or half display refresh. Unsupported scenes retain
native presentation. Saved choices override the defaults.

The target hash is the SHA-256 of the
SCUS-94423 MODE2/2352 data-track BIN used by the mod loader for disc identity.
