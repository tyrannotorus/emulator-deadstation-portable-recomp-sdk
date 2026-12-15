# Deadstation Portable recomp SDK

The runtime and port layer for Deadstation Portable's recomp modules. A recomp module is one PSP game's code translated ahead of
time to C and compiled for the TrimUI Brick and the Anbernic H700 handhelds (one executable), run by Deadstation Portable in
place of its emulator. Each module is its own repository, with this one as a submodule (`sdk/`).

The translator and the runtime's base are [Nakagawa Recomp](https://github.com/Jstar269/nakagawa-recomp). GPL-3.0-or-later.

---

## AI Slop Section

### What every module follows

1. **A module, not a replacement.** Deadstation Portable stays running and hosts the module as a child process. MENU, the menu,
   Options and the Recomp Store are Deadstation Portable's; the module is the game.
2. **No game data in git.** No disc images, nothing extracted or decrypted from them, no translated code: `tools/prepare-game.sh`
   writes all of that to a work folder outside every repository.
3. **The disc is checked.** The manifest names the disc by its UMD ID; the game image the module builds from it on its first run
   must match the manifest's SHA-256.
4. **Whatever a module lets the player choose is a setting declared in its manifest,** shown in Options.
5. **Native.** Nothing simulated at run time that costs speed: the GE drawn on the handheld's GPU, sound mixed for the speaker.

### The two handhelds

- **Which:** NextUI's `$PLATFORM`, `tg5040` (the Brick) or `h700`; any other ends the module at the start. A module that plays on
  both says so in its manifest, `platform = tg5040, h700` (none: the Brick only), and the store offers it on each.
- **Vulkan:** no library linked. The Brick's `libvulkan.so.1` is opened at the start; on an H700 (no loader) the driver Deadstation
  Portable names in `DEADSTATION_PORTABLE_VULKAN_DRIVER` (its malisx2, 1.4.1 or newer), spoken to directly. Nakagawa's GE
  renderer calls its functions through pointers of the same names (`runtime/brick/vk_fns.h`).
- **Screen:** frames in pages of fb0. The Brick's from page 16, at 1024x768; an H700's after NextUI's two pages (where Deadstation
  Portable draws its menu over the game), at the screen's own size, spaced to the driver's alignment (three pages on an RG SP,
  four elsewhere). The game's picture as large as the screen holds it: with Vert+ (below) it fills the screen and is drawn
  straight into the pages; a frame of another shape (the PSP's 480x272) is copied onto them, letterboxed. A portrait screen (the
  RG28XX) ends the run with that error.
  The panel as near the PSP's 59.94 Hz as it goes: the Brick's DSI 788 lines a frame, an H700's dots a line within 1%.
- **Pad:** the device's own codes (the Brick's `TRIMUI Player1`, an H700's `ANBERNIC-keys`), L3 and R3 by either name (the Brick's
  FN1 and FN2); an H700's left stick, where it has one, is the PSP's nub.

### Layout

- `nakagawa-recomp/`: the translator (`tools/analyze.py`, `tools/codegen.py`), the disc and decrypt tools (`src/core`) and the
  runtime (`src/rt`), a submodule at a pin (`nakagawa.pin`). `patches/nakagawa/`: this SDK's changes to it, one patch per file,
  applied by `tools/prepare-nakagawa.sh`.
- `cmake/nakagawa.cmake`: the runtime as a static library with this SDK's backends, and a game linked against it.
- `runtime/`: the SDK's own runtime parts: HLE handlers Nakagawa hasn't got (`hle_sdk.c`), the GE worker, the game image builder,
  and the handheld's backend (`brick/`: Vulkan presenter, panel, ALSA sound, pad, the link to Deadstation Portable).
- `tools/`: `prepare-game.sh` (a disc to translated C), `translate-game.sh` (the translation again; `--if-stale`: only when the
  translator changed, which a module's build runs), `build-module.sh` and `pack-module.sh` (a module built, and packed for the
  Recomp Store, from its folder), `patch-gen.py` (a module's changes to its translated game, from its `patches.toml`), `vfpu_operands.py` (VFPU operands as constant register references, quads in
  main RAM as one 16-byte access), `native_calls.py` (the translator's last step: direct calls to leaf functions without a
  return-boundary record, static tail transfers as native tail calls, loop yields counted down in a local), `promote_registers.py`
  (guest registers, VFPU registers included, into C locals), `chdcd2iso.c` (a CD-type CHD of a
  PSP disc back to its ISO), `chdsha1.c`, `psp_iso.py`, `toolchain/tg5040.cmake`.

### A module's folder

`module.cfg` (the manifest), `store.json` (the Recomp Store's page, and `repo`, where its releases are), `CMakeLists.txt`
(`cmake/nakagawa.cmake`'s game, with the module's sources), `src/` (its hooks, below), and `patches.toml`, optional: the
module's changes to its translated game, each replacing a translated instruction named by its exact text (`declarations`, the
module's functions they call; `[[patch]]`, each with `name`, `old` and `new`). From the module's folder:

    sdk/tools/prepare-game.sh DISC.chd WORK      # the game's code to C (WORK outside every repository)
    TG5040_ROOT=... sdk/tools/build-module.sh WORK
    TG5040_ROOT=... sdk/tools/pack-module.sh     # build-brick/package: the release archive and its catalog.cfg

### A module's hooks (all optional, weak)

- `deadstation_module_setting(key, value)`: a setting from the manifest, at the start and when it changes.
- `sdk_module_frame()`: once a frame on the game's thread.
- `sdk_sprite_draw(SdkSpriteDraw *)`: each 2D draw, to move, extend or drop it (HUD and menu layout).
- `sdk_vplus_rows()`: rows the module can show above and below the PSP's 272 on a 4:3 screen (44: 480x360). The SDK shows as
  many of them as fill the screen (all 44 on the Brick and an RG40XXH, 24 on an RG SP's 720x480); the module's own layout reads
  the rows shown from `sr_vplus_rows()`.
