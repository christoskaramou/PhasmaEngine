# C++ scripts and live reload

Desktop hosts can load an opt-in `PhasmaGame.dll` / `libPhasmaGame.so` module.
PhasmaRuntime remains static. Game modules include only [ProjectNative.h](Api/ProjectNative.h);
they do not link engine libraries, include engine headers, or use Lua/sol2.

## Build

C++ scripting is always built. The default module is the
[Orbit](Sample/Orbit.cpp), [PlayerController](Sample/PlayerController.cpp) and [CoinGrid](Sample/CoinGrid.cpp)
samples. Build independently:

```sh
cmake --build build-review-native --config Release --target PhasmaProjectNative
```

For an external project, also set `-DPE_PROJECT_NATIVE_DIR=/path/to/native`.
The directory's `.cpp` files are discovered automatically, including new files on rebuild.
It may optionally supply `project_native.cmake` for additional sources/include directories:

```cmake
set(PE_PROJECT_NATIVE_SOURCES "${CMAKE_CURRENT_LIST_DIR}/Game.cpp")
set(PE_PROJECT_NATIVE_INCLUDE_DIRS "${CMAKE_CURRENT_LIST_DIR}")
```

The game target has no engine PCH, feature flags, or engine link dependencies.
Android builds the same sources as a static library linked
into the player. The player validates the linked module at startup and uses the same
script lifecycle; it does not poll, copy, or reload game libraries. Rebuild the APK to change code.
For Gradle, optionally pass
`-PPE_PROJECT_NATIVE_DIR=/absolute/path/to/native` (also accepted in `local.properties`).

## Script contract

Each source file includes `ScriptModule.h`, defines a script class, and ends with
`PHASMA_NODE_SCRIPT(ClassName)`. The build supplies the module entry point; project
sources must not define another `PhasmaGetScriptModule`. Registration stays inside
the game module. Static initializers must not touch the engine or start threads.
Descriptor names are unique across global and node scripts. Use `phasma::Script<T>`
to generate exception-containing create/update/destroy callbacks for a C++ class.
The class constructor receives `(const phasma::ScriptApi &, phasma::Node)`, and
implements `Update(double)`. Its destructor must not throw.

Global scripts use Always / Editor / Play modes. Node scripts attach by bare source filename
(`Orbit.cpp`) or legacy `cpp:Orbit` identifiers, using the node's Player / Editor / Both mode.
Scenes store only the filename, so they stay machine-independent; older scenes holding absolute
paths (Windows or POSIX) still match by filename on every host.
Every attachment gets its own module-owned C++ object. Play-only instances are destroyed
before Stop restores the scene snapshot; they are recreated on the next Play.
Paused play does not update or create instances.

The API supports logging, finding nodes, creating cubes, validated node handles,
local position reads/writes, held-key input, prefab instantiation, node (subtree) deletion,
rotation/scale writes, and animation playback. `phasma::World::KeyDown("W")` uses
the same UI-capture-aware input helper as Lua `input.is_key_down`; unknown/null key names
return false. `phasma::World` provides C++ convenience methods. `SetRotation`/`SetScale`
keep zero-scale axes finite. Only the node matrix is stored, so a reflection is always decomposed as
a negative X scale, whichever axis was mirrored. For a Y- or Z-mirrored node the decomposed rotation
carries a 180-degree turn, so `SetRotation` can change its orientation while keeping the reflection:
setting rotation (0, 0, 0) on `diag(1, -3, 4)` yields `diag(-1, 3, 4)`. A later all-positive
`SetScale` removes the reflection.
All calls are synchronous and on the main thread.
A handle is opaque and must be validated; handles of deleted nodes (whole subtrees) become
invalid and are pruned. Never retain engine pointers or schedule work that can outlive the module.
Native code remains trusted process code, not a sandbox.

ABI 6 adds runtime UI, mirroring Lua `runtime_ui`: `ShowScreen(screen, visible, overlay)`
(`show` + `set_screen_overlay`), `SetQuad(screen, id, UiQuad)` (`set_quad`; `UiQuad` carries the
same options and defaults, so a default `UiQuad` draws what an empty options table draws),
`RemoveWidget` (`remove`), `SurfaceSize` (`get_surface_size`) and `WidgetState` (`get_state`;
`Clicked` wraps it). `clicked` holds for the frame of the click and works on quads, unlike Lua
`consume_click`, which only sees Button widgets. Screens are created on first use
and start hidden; Play Stop clears them. Quad coordinates are surface pixels. A quad anchored to an
invalid node handle, or with an empty screen or id, is rejected; out-of-range style/alignment values
fall back to the defaults. The calls return false without logging when no runtime UI is active, so
they are safe every frame; `SetQuad` reloads an image only when its path changes.

ABI 7 adds `LeftMouseDown()`, the same UI-capture-aware helper as Lua `input.is_left_mouse_down`:
false while runtime/editor UI captures the mouse. It is a held state, not a click edge; track the
previous frame for press/release. It also adds `SetSpeed(node, speed)` (playback rate on the node
and every animated descendant; false when none animates) and `GetClipDuration(node, clip, seconds)` (clip length in seconds from the
first node in the subtree that has the clip). Scale an attack clip to a cooldown with
`SetSpeed(node, seconds / interval)`. `SetVisible(node, visible)` mirrors `node:set_visible` (this node only), `BonePosition(node, bone, out)`
mirrors `animation.get_bone_position` (model space, last posed frame), and `FindChild(root, name)` returns
the root or its first depth-first descendant with that exact name, as a Lua `get_children` walk finds it.

ABI 8 adds `CreateSphere(name, radius)` (as `primitives.sphere`) and `SetColor(node, baseColor,
emissive)`, which mirrors `material.set` for `base_color` and `emissive` on the node's first mesh:
it creates the per-mesh material instance, so other users of the shared material keep theirs. It
returns false for a node without a mesh or material, or a non-finite color.

ABI 9 adds `PlaySound(clip)`, `PlayMusic(clip)` and `StopMusic()`, the same calls as Lua `audio.play`,
`audio.play_music` and `audio.stop_music` (a bare clip name resolves against the project's `Assets/Audio/`;
false in builds without audio). Looping per-node sources stay in the scene file (a node's `audio` block with
`autoplay` starts on Play). `LaunchOption(name, buffer)` reads `PE_SCRIPT_<name>` exactly like Lua
`script.launch_option`, so scripts need no `getenv`.

ABI 10 adds `Burst(ParticleBurst)`, Lua `particles.emit_burst`: the preset (hero_take, hero_give, enemy_take,
enemy_give) first, then each field whose `BurstField` bit is set in `set`. `SetRenderType(node, type)` is
`material.set_render_type` on the node's first mesh (`alpha_blend` makes the base color's alpha count), for
translucent rings and decals.

ABI 11 adds `ReadFile(path, string)` / `WriteFile(path, string)`, Lua `fs.read` / `fs.write`: paths resolve
against the project's Assets/ and may not leave it, game-pack assets are read-only, writes create folders.
It also adds `CreateTorus(name, major, minor, segments...)`, as `primitives.torus`.

ABI 12 adds `AddFullscreenPass(name, FullscreenPass)` / `RemoveFullscreenPass(name)`, a generic fullscreen
post pass equivalent to a Lua `render_graph.add_pass` that samples `depthStencil` and `normal` and blends
onto `viewport`. `FullscreenPass::shader` is an asset path providing `mainVS` / `mainPS` (depth at binding 0,
normal at binding 1); the pass resolves its render targets every frame (resize-safe) and is created lazily
once they exist. Passes are torn down (with a device-idle wait, like the Lua `render_graph.remove_pass` +
`rhi.wait_device_idle()` stop sequence) on Play Stop and on native module unload, so a script can never
leak one past its own lifetime. Re-adding a name with another shader rebuilds the pass; a Lua reload
keeps it (Lua's `render_graph.has_pass(name)` sees it). A scene's pipeline script adds the same kind of pass with
Lua's `render_graph.add_fullscreen_pass` (the code is shared: `Render/FullscreenPasses.cpp`), and its passes also draw
while editing; prefer that for passes a scene always has.

ABI 13 adds `SetVolume(AudioBus, value)` / `GetVolume(AudioBus, value)` over the four buses Lua's
`audio.set_master_volume` / `set_music_volume` / `set_sfx_volume` / `set_ambient_volume` drive, so a C++
settings screen can apply and show the live volumes; values clamp to [0, 1].

ABI 14 adds `SetStyleBackground(UiStyle, image)`, Lua's `runtime_ui.set_style_background`: the theme plate
every quad of that style draws on (`""` restores the default). A C++ HUD sets its own theme with it rather
than relying on a Lua script having set it earlier in the session.

ABI 15 lets a C++ script drive a scene's authored UI (the `__scene_ui` widgets a `.pescene` carries) the way
Lua does: `SetNodeUi(node, NodeUi)` is `node:set_ui{...}` (a field applies only when its `NodeUiField` bit is
set), `SetEnabled` / `IsEnabled` are `node:set_enabled` / `is_enabled` (a disabled node hides its UI subtree),
`GetUiRect` is `node:get_ui_rect` and `GetScale` is `node:get_scale`. Authored buttons need nothing new: poll
`Clicked("__scene_ui", "<widget id>")`, the id the scene gives the node. `SetQuad` on an authored widget id is
overwritten every frame by the scene's own widget sync, so change authored nodes with `SetNodeUi` instead.

ABI 16 covers a settings screen and a quit button: `GetSetting` / `SetSetting` are `settings.get` / `set` on
the bool and number keys (a bool as 0 or 1), `SetPresentMode` is `rhi.change_present_mode` and reports the
mode in effect, `SetWindowMode` is `engine.set_window_mode` (refused in the editor), `GetTextScale` /
`SetTextScale` are the runtime UI text scale, `FrameSeconds` is the unscaled frame time (`Update`'s dt follows
`time_scale`), `LoadScene("name.pescene")` is `scene.load` (applied after the frame's C++ updates) and `Quit`
is a quit button: it leaves play mode, else quits. ABI 17 adds `MouseWheel(x, y)`, the frame's wheel steps
(`input.get_mouse_wheel`). ABI 18 adds `MousePosition(x, y)` (`input.get_mouse_position`: window pixels, 0, 0
while the runtime UI holds the mouse) and `WindowSize(w, h)` (`engine.get_window_size`); scale the pointer by
surface / window size for runtime UI pixels. ABI 19 adds animation layers and light intensity:
`PlayLayer(node, clip, mask, loop, speed)` (`animation.play_layer`, the mask's bone names separated by `,`),
`SetLayerSpeed`, `StopLayer`, `LayerState(node, active, seconds, duration)`, `ClipMarker(node, clip, name,
seconds)` and `SetLightIntensity(node, value)` (every light the node or a descendant owns). ABI 20 adds
`Vibrate(ms)`, `input.vibrate`'s haptic pulse (Android; false on the desktop, which has no vibrator). ABI 21
adds textured sprites: `CreateQuad(name, width, height)` (`primitives.quad`), `SetTexture(node, slot, path)`
(`material.set_texture`), `SetDoubleSided(node, on)` and `SetAlphaCutoff(node, value)`. ABI 22 gives
`PlayLayer` an optional anchor bone (`animation.play_layer`'s anchor): the masked bones follow that bone of the
base pose, so an attack layer's upper body rides a running pelvis instead of the attack clip's own hips. ABI 23
adds `Touch(index, id, x, y)`: the fingers on the screen (at most two), each with its id and window-pixel position,
for on-screen sticks; a finger landing on the runtime UI is the UI's, and the desktop has none.

ABI 24 adds `PlayBlend(node, clip, loop, fadeSeconds)` and
`PlayLayerBlend(node, clip, mask, loop, speed, anchor, fadeSeconds)`: bone-local translation/scale lerp
and quaternion slerp from the outgoing pose, including interrupted fades. Zero seconds keeps the hard cut.
Both calls use the existing node-and-descendant rules; a layer's unmasked bones keep the live base pose.
`PlaySoundEx(clip, volume, pitch)` scales the SFX bus by volume [0, 1] and uses miniaudio resampling
for pitch [0.25, 4]. Non-finite/negative volume or fade and non-positive pitch are rejected.
`ParticleBurst` keeps its v10 prefix and appends `size` and `stretch`; set `BurstStretch` (bit 13)
to request a camera-facing velocity stretch. The full length is speed times stretch (seconds),
clamped between the diameter and eight diameters. The host checks module ABI >= 24 and `size`
before reading stretch; older modules never have their shorter struct's tail read.
Particles sample scene depth to reject hidden fragments and fade across the last 10 cm in front
of surfaces. Depth coordinates follow render scale and targets are rebound after resize.

ABI 25 adds `ProfileBegin(name)` / `ProfileEnd()` and the RAII `phasma::ProfileScope(world, name)`: named
phases of the game's update in the engine profiler (PhasmaProfiler, the advisor), nested under `Script System`.
Names are interned on first use; an end without a begin is ignored, and scopes left open close after the update.

ABI 26 adds `SetTransform(node, position, eulerDegrees)`: the transform `SetPosition` then `SetRotation` leave,
bit for bit, with one node lookup and one transform update, for code that moves a crowd every frame.

ABI 28 adds scene pipeline scripts: `ScriptKind::Pipeline` (register with `PHASMA_PIPELINE_SCRIPT(Type)`), run only
when a scene's `pipeline_script` names it as `cpp:Type`. The engine constructs it at scene load in the editor and the
player, in edit and play mode, and again after one of its own values changes in Scene Settings > Pipeline; `Update`
is never called. `ExposeNumber(name, default, shownWhen)` / `ExposeBool(...)` show a value in the Pipeline panel and
return its current value (the scene setting of that name, the scene's saved value, or the default); `ExposeBase()`
shows the engine default pipeline's values. Fullscreen passes it adds belong to the pipeline and survive Play Stop.
The Lua equivalent is a `.lua` pipeline script (`exposed {}`, `exposed_when {}`, `pipeline.base()`).

ABI 29 adds `RegisterTool(name, description, schemaJson, handler, user)` / `UnregisterTool(name)`, Lua's
`mcp.register_tool` / `unregister_tool`: tools an agent calls through the Player's MCP server, such as the game
driver (`Phasma/GameDriver`). A tool belongs to the instance whose constructor, `Update`, destructor or tool call
registers it, and replaces any tool of that name; `UnregisterTool` removes only that instance's. The host removes an
instance's tools when it is destroyed or disabled and every C++ tool before a module unloads, so no tool outlives its
code; a Lua reload keeps them. The handler runs once per call on the main thread with the arguments as JSON text and
points `*result` at the result JSON, which stays valid until the module next runs (return 0 for a failed call).
Hardware faults in it are contained like `Update`'s. Both calls return false outside an instance's code and in builds
without the player MCP server (Android). [GameKit.h](Api/GameKit.h) implements the game driver's protocol on top:
`phasma::gamekit::Controller(api, Game{...})` registers `game_describe` / `game_observe` / `game_act` / `game_reset`
for its lifetime from `observe`, `act` and an optional `reset` (see the [game driver](../GameDriver/README.md) and
[CoinGrid](Sample/CoinGrid.cpp)).

ABI 32 adds `PlayAmbient(clip, volume = 1.0f)` and `StopAmbient()`, matching `PlayMusic` / `StopMusic` for a
dedicated single looping ambient bed scaled by the Ambient bus volume (`m_ambientVolume * volume`); non-finite or
negative volume and null/empty clip names return false (matching Lua `audio.play_ambient` / `audio.stop_ambient`).

ABI 33 adds `Gamepad(GamepadState)` and `Rumble(lowFreq, highFreq, ms)` over the active SDL2 `SDL_GameController`
(matching Lua `input.get_gamepad` / `input.rumble`): `GamepadState` exposes `connected`, 14 `GamepadButton` bits,
radial-deadzoned sticks (`lx/ly`, `rx/ry` in `[-1, 1]`, `0.15` deadzone), and triggers (`lt/rt` in `[0, 1]`),
returning false only for a null output pointer; `Rumble` clamps intensities to `[0, 1]` and duration to `[1, 5000]` ms
(rejecting negative/non-finite intensities or `ms <= 0`). `Vibrate` on desktop also rumbles the active controller.

ABI 35 adds `SetLightPath(node, points, reaches, strengths, count)`: the area lights the node or a descendant owns
become one soft line of light through 2 to 8 world points (a flame, a bolt), each with its own reach and share of the
intensity. It keeps the light's colour, shines to all sides and has a soft screen-space shadow. Fewer than 2 points make it
flat again. Runtime only; the ray-traced passes take it for a tiny flat light in its middle.

The ABI is append-only: new `ScriptApi` function pointers go at the end with a
`ScriptAbiVersion` bump, and the `ScriptDesc` / `ScriptModule` / `UiQuad` / `UiSurface` layouts are
frozen. A module runs on any same-or-newer host; hosts accept modules from `ScriptAbiMinVersion` (5)
up to the current version. Modules built against ABI 4 or older need one rebuild.

Descriptors carry only the source filename: `ProjectNative.cmake` defines `PHASMA_SOURCE_NAME`
per source, so binaries (including APKs) contain no build-machine paths. Builds outside
`ProjectNative.cmake` fall back to `__FILE__`; pass `PHASMA_SOURCE_NAME` rather than `__FILE__`
when calling `phasma::RegisterScript` by hand.

## Editor authoring

Use node Properties → Add Component → C++ Script → New C++ Script or Browse C++ Source.
New scripts are saved into the configured native source directory (the sample directory
when `PE_PROJECT_NATIVE_DIR` is empty). Browsing an external source imports a copy there;
existing files are never overwritten by import. Existing compiled scripts appear by filename.
Edit Script finds the source by filename under the `sources` folder recorded in
`NativeScripts.json` and opens it with C++ highlighting. Save & Build saves in place and
runs only the game-module target in the background (quitting the editor never waits for it);
compiler output appears in the editor, followed by the live-reload result for the artifact that
build produced: reloaded with the script count, already running (no-op build), rejected with the
loader's reason (previous code stays active), or not observed within 15 s. The verdict is matched
by artifact identity (build output size and write time), so a delayed earlier build is never
credited to a later one. `engine.native_scripts_status()` returns `{reloads, attempts, active,
live_reload, scripts, error, artifact, attempted}` to Lua and MCP agents; `attempts` counts every
artifact tried, so a repeated rejection with an identical error is still visible, and `live_reload`
is true only while this host polls and hot-swaps the module (false for exported and in-place
loads, statically linked Android modules, and after the fallback below).
The generated executable-adjacent `NativeScripts.json` records the local CMake build and
source directory. This is a development-machine configuration, not a distributable asset.
Files must have unique basenames and contain one registered node script each.
The template uses the chosen filename as its class name. Legacy `cpp:` references still work.

## Desktop reload

The editor and Players run from a build folder (`NativeScripts.json` beside the executable)
live-reload. Exported games, which Export ships without that file, load the installed module in
place once at startup: no polling, no shadow copy, and nothing is written next to the
executable, so read-only install folders work. A missing or rejected module is reported once.
Lua reloads (script saves, `reload_scripts()`) never unload the module or reset C++ script state.

Live-reloading hosts poll the executable-adjacent module every 500 ms and require its
timestamp/size to remain unchanged across two observations. They load a copy named
`PhasmaGame_live_<pid>_<seq>` so the build output remains writable on Windows. When
`PhasmaGame.pdb` exists, each copy gets its own short `PG~<pid>.<seq>.pdb` and the copy's CodeView
path is patched to it, so a debugger attached to the editor no longer locks the build PDB
(LNK1201); if the name cannot fit the module's CodeView path, a warning is logged and the original
PDB stays referenced. Shadow files are tagged with the owning process id: an editor and a Player
sharing a build folder keep each other's files, and only fully validated shadow names (this format, or
the older clock-tagged `PhasmaGame_live_<clock>_<seq>` format) are ever deleted; any other file, even
one sharing the prefix such as `PhasmaGame_live_notes.txt`, is left alone. Directory entries are
compared in the platform's native encoding, so files whose names the ANSI code page cannot represent
are safe too. Files of a process that is gone are swept on
the next load. If the initial load's shadow copy is refused for permissions (access denied, read-only), the
module is loaded in place and live reload is disabled for that session, with the reason logged.
Other copy failures (disk full, sharing violations, over-long paths) stay ordinary failures, because
loading in place would lock the build output on Windows; they are retried for the same artifact with
backoff (0.5 s doubling to 30 s), so a lock such as an antivirus scan of the new DLL clears without
another build. A file that changes between the poll that observed it and the copy is not loaded under
the old record; the next poll picks up the new artifact. A
running module is never replaced through the fallback. The loader checks the entry point, ABI, descriptor kinds/modes, callbacks, and
duplicate names before replacing anything. `PhasmaExport` ships `PhasmaGame.dll` /
`libPhasmaGame.so` beside the exported player.

A failed build or rejected module leaves the active code and objects running. A changed
artifact is retried. After validation succeeds, between frame dispatches the host destroys
all old instances, unloads their DLL, switches descriptors, and recreates eligible instances.
Private C++ state resets; the scene stays in place. Constructor failures after acceptance
disable that instance; this is not transactional rollback of gameplay side effects.

Instances that fail create/update are disabled but still destroyed. On Windows (MSVC builds) a
hardware fault in a script callback, such as an access violation or stack overflow, is contained:
the instance is disabled, the fault code logged, and its state leaked rather than destroyed.
Other platforms still crash. Game modules must use `/EHsc` (the CMake default) for this. No STL objects,
exceptions, allocations requiring cross-module deletion, or mutable callback registries
cross the boundary; the ABI 29 tool handlers the host keeps are dropped before their instance or module goes away. Cleanup receives only the instance: cached handles can already be
invalid after node deletion or scene replacement, so destructors must tolerate that.

The sample registers node scripts only (`Orbit.cpp`, `PlayerController.cpp`, `CoinGrid.cpp`); attach them from
Add Component → C++ Script. It registers no global script and never auto-spawns into a project.
`CoinGrid` is a 9x9 coin walk the game driver plays (`node:set_script("cpp:CoinGrid", "player")`, then
`PhasmaGameDriver --policy local`): each move is scored by the distance it leaves to the coin.

The same sample module registers `PlayerController`. Attach it to a node with
`node:set_script("cpp:PlayerController", "player")`, enter Play, and use WASD.
W/S move along local -Z/+Z; A/D along -X/+X, at 4 local units per second. Diagonal
movement is normalized and Y is preserved. Edit the sample's `speed` and rebuild
`PhasmaProjectNative` to change speed during desktop Play. Input is keyboard-only
(Android requires a hardware keyboard); touch/gamepad input is not yet exposed.
This is direct transform movement without gravity, collision response, or automatic facing.

## Verification

```sh
cmake -S tools/tests/native-scripts -B build-native-script-check -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-native-script-check
ctest --test-dir build-native-script-check --output-on-failure
```

The standalone test uses the production loader and actual DLLs. It covers replacement,
ABI/descriptor/load rejection, append-only ABI compatibility, writing over the build output while
loaded, repeated reload, exception and (on MSVC) hardware-fault containment, PDB path patching,
the live-reload policy, script path/filename helpers, handle pruning, TRS math, background build
tasks, and object/copy cleanup. It also exercises statically linked module
validation, execution, cleanup, and reinitialization. It does not require the renderer.
It checks that non-editor hosts load in place once without copying or polling.
It also loads the real sample module against mock input/scene callbacks to check controller
movement, diagonal speed, opposing keys, invalid time steps, stale nodes, and old-API rejection.

The optional Windows editor smoke uses a disposable editor process and restores the game DLL:

```sh
python tools/tests/native-scripts/editor_smoke.py --binary-dir build-review-native/Release --probe-dir build-native-script-check
```

Enable `mcp` in that build's project `Assets/Agent/agent_config.json` first and leave port 8765 free.
The smoke verifies real editor Play/Stop/re-Play, scene retention, live replacement, C++ state surviving
a Lua reload, ABI rejection and recovery through `engine.native_scripts_status()`, the scene API
(prefab, rotation, scale, destroy, animation) and UI API (screen, quads, fallback and rejection,
widget state, removal, clearing on Stop) against real engine state, and that a faulting
script (`probe7`) leaves the editor and MCP session running.
It uses unsaved test nodes and quits without saving the scene.

The game driver smoke plays `CoinGrid` in a disposable Player copy (MCP on port 8881, display 1, hidden):

```sh
python tools/tests/native-scripts/driver_smoke.py --binary-dir build-native-driver/Release --driver build-game-driver/Release/PhasmaGameDriver.exe
```

It checks the tools appear only once the script is attached, a 40-step `--policy local` run, a Lua reload that drops a
Lua tool but keeps the C++ session, and a module reload during a run: that run ends with `stale_state`, the Player stays
up, the tools come back with a new session and a fresh run reaches its cap; deleting the node removes the tools, and a
normal quit with them registered exits 0. Driver traces stay in the temporary runtime. It prints the log's warning and
error lines.
