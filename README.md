# Resurgence Client Expansion

An optional client binary module for Garry's Mod, `gmcl_rcx_win64.dll`, loaded with
`require("rcx")`. It gives client Lua what Lua can't do on its own. Its first component is VR
(`rcx.vr`): an OpenVR session, head and hand poses, and the game's picture handed to the headset.
The second is a body IK solver (`rcx.ik`), pure math with no engine access. The third is
render-thread and GPU timing (`rcx.gpu`, since 0.61), measurement only. Since 0.62 it carries the
safety layer for components that rely on engine internals (`rcx.engine`), ahead of the first one,
merged meshes (`mesh_combine`, being built).
The designs are `docs/client-expansion-design.md` and `docs/vr-design.md` in the Resurgence
gamemode; this addon is the module and a standalone testbed, and runs in any gamemode.

Windows x64 only (the 64-bit game branch). The game never needs it: Lua checks `rcx` and
`rcx.Features()` and copes with it missing.

## What loading does

Create the `rcx` table and run the engine features' build check (below, Engine features): it reads
`engine.dll`, `datacache.dll` and `studiorender.dll` from the files the game loaded them from, and
`rcx_policy.json` and `rcx_state/` next to the module, and changes nothing. Loading installs no hooks and loads no third-party DLL. The
Direct3D 9 hooks go in only when Lua calls `rcx.vr.Start()` or `rcx.gpu.Start()`, and `openvr_api.dll`
is loaded only by `rcx.vr.Start()`
(`rcx.vr.IsHeadsetPresent()` also loads `openvr_api.dll`, to ask the runtime).

## Lua API

| Function | Does |
|---|---|
| `rcx.Version()` | The version string, with the build time |
| `rcx.Features()` | Feature names to true, for what this build has and isn't switched off: `vr`, `ik` |
| `rcx.Disabled()` | Feature names to the reason each is off (missing dependency, failed start, convar `rcx_<feature>` 0) |
| `rcx.HideMenuBlockedHint()` | Since 0.81 (seen working in game on 0.84, 2026-12-03): removes the menu state's `OnPauseMenuBlockedTooManyTimes` / `TellAboutShiftEsc` hook, GMod's "hold Shift and press Escape" notice for a gamemode that refuses the pause menu. `true`, or `false` and a reason (no `lua_shared.dll` interface, `GetLuaInterface(CLIENT)` isn't the calling state, no menu state, no `hook` library, the hook still there afterwards). Takes no arguments on purpose: nothing from client Lua reaches the menu state |
| `rcx.vr.IsHeadsetPresent()` | true, or false and a reason |
| `rcx.vr.Start()`, `rcx.vr.Stop()`, `rcx.vr.IsRunning()` | The session. `Start` returns true, or false and a reason |
| `rcx.vr.GetDisplay()` | `width`, `height` (recommended per eye), `maxWidth`, `maxHeight` (the largest eye texture the headset's driver takes before the compositor downsamples it, from `Prop_Hmd_MaxDistortedTextureWidth_Int32` / `Height`; absent when the driver doesn't set them, since 0.53), `maxTextureWidth`, `maxTextureHeight` (the device's texture limit, `D3DCAPS9`, once the game's device has presented through the hooks; since 0.65), `refreshRate`, and `left` / `right`: `tanLeft`, `tanRight`, `tanUp`, `tanDown` (the frustum's extent on each side as a tangent, all positive for a normal eye), `pos` (meters) and `ang`, the eye relative to the head in Source axes |
| `rcx.vr.BeginTarget(width, height)`, `rcx.vr.EndTarget()` | Bracket the `GetRenderTargetEx` call that creates the eye texture. The first render target texture of exactly that size created between the two is captured. A target that already exists isn't created again, so use a new name; a texture captured earlier in the process stays captured. When nothing was captured, `EndTarget`'s reason says why (since 0.65): no render target made at all, Direct3D refusing one (its size, format and `HRESULT`), or one of another size, with the device's texture limit. Since 0.71 a render target of exactly that size bound as target 0 between the two is captured too (one that already existed, or one made where the creation hook didn't see it; `GetStats().capturedVia` says `creation` or `binding`), so bind it once inside the bracket. On a failure `EndTarget` gives nil, the reason and a kind: `refused` or `other_size` (a smaller size may work), `not_seen` (the game's device is hooked, nothing of that size was made or bound), `no_device` (the game's device never presented through a hooked vtable), `not_started`; after `not_seen` or `no_device` the capture stays armed for the session. The reason ends with what the hooks saw (`GetStats().hooks`) |
| `rcx.vr.SetTextureBounds(eye, uMin, vMin, uMax, vMax)` | The part of the eye texture the compositor shows for `"left"` or `"right"` (0 to 1, v down). Defaults: the left and right halves |
| `rcx.vr.WaitFrame()` | Blocks until the compositor wants the next frame, reads the poses, returns a frame id (or nil and a reason) |
| `rcx.vr.GetPoses()` | The poses `WaitFrame` read: `frame`, and `head`, `left`, `right`, each `valid`, `pos` (meters), `ang`, `vel` (meters per second), `angvel` (degrees per second), in Source axes relative to the standing play space |
| `rcx.vr.Submit(frameId)` | Queues the eye texture for the compositor with the head pose of that frame. The submit itself happens at the game's next Present that follows a draw into the eye texture |
| `rcx.vr.GetStats()` | Counters for probes and bug reports: `appKey` and `appIdentity` (what claiming the app key did, since 0.54), `backend`, device found, eye captured, frames submitted and skipped, errors and the last one, the flush or GPU wait at Present, whether Present ran on another thread, `detached`; since 0.71 `hooks` (the hooked device vtables and the module their functions live in, since 0.72 the swap chain vtables too, whether and through which vtable the game's device presented and how often, and how often through its swap chain, the texture limit read, render targets bound while a capture was armed, whether `d3d9.dll` is Windows' own or a proxy's path, and the known overlays and graphics layers loaded: Vulkan, ReShade, DXGI, the Steam, Discord and NVIDIA overlays, RivaTuner, OBS game capture, Special K), `capturedVia`, `lastCaptureFailure` (the last failure kind), `textureLimitWidth` and `textureLimitHeight`; since 0.73 `headsetAdapter` (`IVRSystem::GetD3D9AdapterIndex`), `gameAdapter` (the game's device's, once found), `adapterCount`, `gpuMismatchLikely` and `adapters` (each adapter's name, and the advice to run the game on the headset's graphics card when they differ or the device isn't found on a system with two), which `hooks` and an `EndTarget` failure include; since 0.82 the advice to run the game on the headset's graphics card names the running exe (`gmod_win64.exe` on the default branch since 2026-12-03, not `bin\win64\gmod.exe`); since 0.80 the native path does the post-present handoff itself after its submit (explicit timing, as on DXVK) and its Direct3D 11 context is multithread protected; since 0.79 the native path's Present waits up to one headset frame for its copy and submits it at once (`SetSubmitWait(ms)`; 0 for the old frame-late pipeline), with `waitTimeouts` and `submitWaitLimitMs`, and the frame pacing: `headsetHz`, `presentsPerSecond`, `submitsPerSecond`, `waitsPerSecond`, `lateSubmits`, `waitPosesMs`, `compositorFramesPerSecond`, `reprojectedPerSecond`, `droppedPerSecond`, `throttledFrames`, `predictedFrames` (also a `pacing:` line in the session log each second); since 0.78 `backend` can be `d3d12 through d3d9on12` (a game device on D3D9On12, submitted as Direct3D 12 resources, no Direct3D 11) and `WaitFrame` fails with the reason when the watchdog stops VR (the hand-off to SteamVR over 100 ms for 10 frames, no frame reaching the headset in 600 waits, or `WaitGetPoses` over 1.5 s three times); since 0.76 `framesNotReady` (native path: a copy overwritten while all three were still on the GPU; `averageWaitMs` and `maxWaitMs` are then how long a copy took the GPU); since 0.75 `staleFrames` (frames two or more compositor waits late, dropped), `alreadySubmitted` (compositor AlreadySubmitted errors), `nestedPresents` and `compositorAdapter` (the Direct3D 11 device's and the game device's GPUs by name; the native path refuses when they differ); since 0.74 `detours` (one line per detoured d3d9.dll body: its address, first bytes before patching and what was done), and `hooks` also says how the game's device was found (its Present, or the scan of `shaderapidx9.dll`'s data), the scan's result and every loaded graphics module's full path. The detours and the scan are behind the `vr_detours` and `vr_device_scan` switches (`rcx.engine.GetBuilds`, `rcx.engine.Disable`, the policy file and the crash latch, as for an engine feature, with no build clearance since neither depends on a game build) |
| `rcx.vr.RegisterAction(name, kind, binding, label, set, overrides)` | Declares an input action: `name` 1 to 32 characters of `a-z0-9_`, starting with a letter and not with `rcx_`; `kind` `"boolean"`, `"vector1"` or `"vector2"`; `binding` (optional) a suggested default, `left_` or `right_` and one of `stick` (vector2), `stick_click`, `a`, `b` (boolean), `trigger`, `grip` (boolean or vector1), and since 0.55 on `a` or `b` for a boolean optionally a press type, `_single`, `_double`, `_long` or `_held` (SteamVR's own button inputs, so one button carries several actions; on a controller where that slot isn't a button, `_single` falls back to the plain click and the others get no default); since 0.57 `both_` and a button slot (`both_stick_click`, a boolean, no press type) is a chord, the slot on both hands at once, written to the set's `chords` in each controller's default bindings; `label` (optional, since 0.54) the name SteamVR's binding screen shows, at most 48 bytes, printable, no quotes or backslashes; `set` (optional, since 0.54) `"main"` (the default), `"pointer"`, `"pipboy"` or `"weapon"`; `overrides` (optional, since 0.69) a table of controller type to that controller's own default in place of `binding`, in its own input names. Only `frame_controller` takes one; its inputs are `stick`, `stick_click`, `trigger`, `grip` and `bumper` on both hands, `a`, `b`, `x`, `y` and `menu` on the right, `view` and `dpad_up`, `dpad_right`, `dpad_down`, `dpad_left` on the left (never `system`, SteamVR's). A value is `""` (no default there), `<hand>_<input>` with an optional press type on a button (`"left_view_long"`), or `<hand>_<input>+<hand>_<input>`, a chord of two buttons' clicks for a boolean action (`"left_dpad_up+left_dpad_left"`); an action without one follows `binding` there, and on the Frame the left `a` and `b` slots are empty, so an action on them needs one. Example: `rcx.vr.RegisterAction("hotkey_1", "boolean", nil, "Hotkey 1", "main", {frame_controller = "left_dpad_up+left_dpad_left"})`. At most 48. Registering a name again with the same values does nothing; with different ones it moves or relabels it |
| `rcx.vr.SetActionSets(...)` | Writes the action manifest and default bindings (Index, Touch, Vive, Windows Mixed Reality, since 0.66 the Steam Frame controllers (`frame_controller`), and since 0.60 the eye gaze alone for the Steam Frame and Steam Link headsets) into `rcx_vr_input/` next to the DLL when they changed, hands OpenVR that path, and makes the named sets the active ones (since 0.54 any of `main`, `pointer`, `pipboy`, `weapon`; none means `main`). The first named has the highest priority: where two active sets bind one input, its action wins and the other's reads inactive. Switching sets is cheap (no rewrite), so call it whenever the game's state changes. Needs a running session; call it again after registering more actions |
| `rcx.vr.GetActions()` | The values `WaitFrame` read: name to a boolean, a number 0 to 1, or `{x, y}` -1 to 1 |
| `rcx.vr.Haptic(hand, seconds, frequency, amplitude)` | A pulse on `"left"` or `"right"`: 0 to 5 s, 0 to 320 Hz, amplitude 0 to 1 |
| `rcx.vr.GetHandSkeleton(hand)` | Finger curl from the controller's skeleton, 0 straight to 1 curled: `thumb`, `index`, `middle`, `ring`, `pinky`; since 0.57 `splay`, the four gaps between fingers (thumb-index first), 0 together to 1 spread; nil and a reason when the controller reports none |
| `rcx.vr.GetTipOffset(hand)` | SteamVR's pointing pose for `"left"` or `"right"` (since 0.59): the controller render model's `tip` component (`IVRRenderModels::GetComponentStateForDevicePath`, its `mTrackingToComponentLocal`; what `/user/hand/*/pose/tip` is bound to), relative to the controller pose `GetPoses` gives. Two values: a Vector in meters (forward, left, up, the same axes as the pose) and an Angle (the tip's forward is where it points), for `LocalToWorld(tipPos, tipAng, handPos, handAng)` (scale the Vector first if the pose is scaled). nil and a reason with no session, no controller in that hand, or a model without a tip. Read when the controller changes, not every frame: the module caches it per hand and reads it again when the role's device or an event says the controller changed (activated, updated, deactivated, its role, `Prop_RenderModelName_String` or `Prop_ControllerType_String`); a model whose tip can't be read yet is asked again at most once a second. A tip more than 0.5 m from the controller, or not finite, counts as none. Valve Index (`{indexcontroller}valve_controller_knu_1_0_right`): (-0.02, 0.006, -0.015) m, (40, 5, 0) degrees; the left mirrors it |
| `rcx.vr.GetControllerType(hand)` | The controller in that hand (since 0.59): two strings, its type (`Prop_ControllerType_String`: `knuckles`, `oculus_touch`, `frame_controller`, `vive_controller`, `holographic_controller`, ...; a controller type with no default bindings here is emulated by SteamVR as one that has them and reports that type, as the Steam Frame's did as `oculus_touch` before 0.66) and its render model name (`Prop_RenderModelName_String`), either empty when the driver doesn't say; nil and a reason with no session or no controller. Cached with the tip |
| `rcx.vr.GetEyeGaze()` | The headset's eye gaze (since 0.60), from the module's `eye_gaze` action (type `eyetracking`, in the module's `/actions/rcx` set) bound to `/user/head/eyetracking` in the default bindings for the headsets, `frame_hmd` (Steam Frame), `rift` (Quest and Quest Pro over Steam Link) and `remote_hmd` (other Steam Link headsets), read each `WaitFrame` with `GetEyeTrackingDataForNextFrame` in the standing space. Four values: the gaze direction relative to the head (a unit Vector, forward, left, up), the gaze origin and its fixation point in the tracking space (Vectors in meters, the axes `GetPoses` uses) and whether the eyes are tracked now (false through a blink). nil and a reason when the action isn't active (no eye tracker, or Steam Link not sharing: SteamVR Settings, Steam Link, Share eye tracking data to other apps on this PC), the data isn't valid or there's no head pose |
| `rcx.vr.GetPlayArea()` | `width` and `depth` in meters, from the chaperone |
| `rcx.vr.Fade(seconds, r, g, b, a)` | The compositor's fade to a color (0 to 10 s, each 0 to 1); alpha 0 fades back in |
| `rcx.ik.SolveArm(sx, sy, sz, tx, ty, tz, px, py, pz, upper, lower)` | Two-bone arm solve (since 0.53): shoulder, target and a pole point the elbow bends toward, then the upper arm and forearm lengths, any units. Returns seven values, `elbowX, elbowY, elbowZ, handX, handY, handZ, reached`: the hand is the target, or the point nearest it the arm reaches (`reached` false). Numbers must be finite and within 1e6, lengths above 0 and at most 1e4; anything else gives nil and a reason. No table is made either way |
| `rcx.ik.SolveArms(...)` | Both arms in one call: the left arm's eleven arguments, then the right's; fourteen results, the left's seven then the right's |
| `rcx.vr.GetActionOrigins(name)` | How many inputs the binding SteamVR loaded puts on a registered action, 0 when none (since 0.55), and since 0.68 a second result: a list with one table per input, `{hand, name, shortName, controllerType, devicePath, inputPath, mode, slot, sourceType}`. `hand` is `left`, `right` or empty; `name` is SteamVR's localized name with the hand, controller type and input source (`GetOriginLocalizedName`, all sections), `shortName` the input source alone ("A Button"); `controllerType` the device's `Prop_ControllerType_String`; the paths, mode, slot and source type come from `GetActionBindingInfo`, paired with the input by hand (else by order when the counts agree) and empty when it gives none. Read once per action and kept (since 0.70 only a read with at least one input: an empty one is asked again at the next call) until SteamVR reloads the bindings (`VREvent_ActionBindingReloaded`, `VREvent_Input_BindingLoadSuccessful`, then a `bindings_changed` event) or a controller changes, so a rebind in SteamVR shows at the next call. nil and a reason before `SetActionSets` or for an unknown name. A binding saved before an action existed leaves it on none |
| `rcx.vr.ShowActionOrigins(name)` | Since 0.68: highlights the action's inputs in SteamVR's overlay (`IVRInput::ShowActionOrigins`); true, or nil and a reason |
| `rcx.vr.ShowKeyboard(text, maxCharacters, multiLine, minimal, description)` | Opens SteamVR's system keyboard for the game (since 0.55): `text` the box's current text (at most 4096 bytes), `maxCharacters` 0 to 1024 (0: 1024), `multiLine` a boolean, `minimal` (default true) each key sent as it is typed, `description` a short string. Modal; never password mode. True, or false and a reason |
| `rcx.vr.HideKeyboard()`, `rcx.vr.IsKeyboardOpen()` | Closes it (a `keyboard_closed` event follows); whether it is open |
| `rcx.vr.SetKeyboardPose(x, y, z, yaw, pitch)` | Places the keyboard in SteamVR's standing space: meters (Y up, -Z forward), then yaw about Y and pitch about the keyboard's sideways axis in degrees (since 0.55; not seen in a headset) |
| `rcx.vr.PollEvents()` | The events since the last call, oldest first, each `{type, value}` and for the keyboard `text`: `quit`, `dashboard_open`, `dashboard_close`, `ipd_changed` (value: meters), `play_area_changed`, `controllers_changed`, `input_focus_changed`, `headset_disconnected`; since 0.68 `bindings_changed` (SteamVR loaded new bindings for the game: read `GetActionOrigins` again); since 0.55 `keyboard_char` (text: what was typed, `"\b"` backspace, `"\n"` enter, an escape sequence such as `"\x1b[D"` for an arrow), `keyboard_done` (text: SteamVR's copy of the text, empty in minimal mode, where it keeps none) and `keyboard_closed` (after done, or canceled). At most 64 are kept |

## GPU timing

`rcx.gpu` (since 0.61) times each frame where the game presents it, through the same Direct3D 9
hooks as VR (no engine internals), so harness tests can tell whether the render thread or the GPU
is the limit (`docs/rcx-engine-hooks-design.md` in the gamemode, candidate 12). A frame runs from
one Present's return to the next Present's call, on the thread that presents: the render thread
with `mat_queue_mode 2`. Times are milliseconds. Its convar is `rcx_gpu`.

| Call | Does |
|---|---|
| `rcx.gpu.Start()` | Installs the Direct3D 9 hooks if they aren't in yet and starts timing; clears the window. True, or false and a reason (the convar, no Direct3D 9) |
| `rcx.gpu.Stop()` | Stops timing; the queries are released at the next Present, on the device's thread |
| `rcx.gpu.IsRunning()` | Whether it is timing |
| `rcx.gpu.GetLast()` | The last frame: `frame` (its number), `presentInterval`, `presentBlock`, `renderWall`, `renderBusy`, and the last GPU frame read, `gpuFrame`, `gpuSpan`, `gpuInterval` (a few frames behind `frame`) |
| `rcx.gpu.BeginWindow()` | Clears the window's samples |
| `rcx.gpu.GetWindow()` | Since `BeginWindow` (or `Start`): `seconds`, `frames`, `gpuFrames`, `gpuDropped` (sets reused before the GPU reached them), `disjoint`, `truncated` (past 20,000 samples a metric), and per metric a `{count, mean, p50, p95, max}` table |
| `rcx.gpu.GetStatus()` | `running`, `deviceFound`, `queriesReady`, `queryError` when the device has no timestamp queries, `presentOnMainThread`, `busyCalibrated`, `cyclesPerMs`, `frames`, `gpuFrames`, `gpuDropped`, `disjoint`, `resets`, `threadChanges` |

The metrics:

- `presentInterval`: from one Present call to the next, the rate frames go out.
- `presentBlock`: time inside the real Present; long when the GPU or the swap chain holds the frame back.
- `renderWall`: from a Present's return to the next Present's call: the presenting thread's work plus its waits for the main thread's queue.
- `renderBusy`: the presenting thread's own CPU time over `renderWall` (`QueryThreadCycleTime`, converted with the TSC rate measured against the performance counter over the first 250 ms), so `renderWall - renderBusy` is about what it waited.
- `gpuSpan`: GPU timestamps at the frame's first and last command (`D3DQUERYTYPE_TIMESTAMP`, inside a `TIMESTAMPDISJOINT` pair), read without a flush, usually 2-3 frames late. It counts any time the GPU sat idle between them, so it is the GPU's frame only when the GPU is the limit.
- `gpuInterval`: from one frame's first GPU timestamp to the next one's.

Reading them: the GPU is the limit when `presentBlock` is long and `gpuSpan` is close to
`gpuInterval`; the render thread is when `renderBusy` is close to `presentInterval`; the main
thread is when `renderWall` is much longer than `renderBusy` (the render thread waits for work).
A thread change (the device presented from another thread) or a device reset starts the counts
again. Eight query sets are in flight at most; a GPU further behind than that drops a frame's
timing (`gpuDropped`).

**Depth pass timing** (since 0.86, for RealCSM's sun shadows, gamemode `docs/realcsm-design.md`,
Native (rcx)): with `rcx.gpu` running, each shadow depth pass of a frame is timed on its own. The
frame is cut at every `SetRenderTarget(0, ...)` and at Present; a segment that ends with a depth
texture bound (the depth surface is a texture's level, which the scene's own depth buffer never is)
was a projected texture's depth pass. Passes are numbered in draw order, the order the shadow
manager hands out its depth textures, so each lamp gives a few numbers (the clear, the draw, the
end), and a lamp skipping updates shows as fewer frames on its numbers. Only the render thread and
the GPU are here; the main thread's part is VProf's `CClientShadowMgr::ComputeShadowDepthTextures`.

| Call | Does |
|---|---|
| `rcx.gpu.SetDepthPasses(on)` | Turns depth pass timing on or off (a boolean; false and a reason otherwise). Off by default |
| `rcx.gpu.GetDepthPasses()` | Since `BeginWindow`: `enabled`, `seconds`, `frames`, `framesRead`, `dropped`, `disjoint`, `overflow` (a frame with more than 16 passes), `classifyFailed`, `truncated`, the per-frame `count`, `gpuTotal`, `wallTotal` and `busyTotal` summaries, and `passes`, per number `{width, height, gpu, wall, busy}` (each a summary, `count` the frames that had it) |

`rcx.ik` honors its convar `rcx_ik` through `rcx.Features()` only: a pure solver has nothing to protect,
and reading the convar on every call would cost more than the solve.

Every function checks its arguments and returns false or nil and a reason on failure; none raises
a Lua error. Nothing takes or returns a file path, pointer or handle.

## Input

Lua declares actions and suggests a binding for each; the module writes `actions.json` and
`bindings_knuckles.json`, `bindings_oculus_touch.json`, `bindings_frame_controller.json` (since 0.66; since 0.69 the Frame's left `a` and `b` slots are empty and its defaults come from the `frame_controller` overrides, so its pad holds only what an override puts there), `bindings_vive_controller.json`, `bindings_holographic_controller.json` into the fixed
folder `rcx_vr_input/` next to the DLL (names are checked to `a-z0-9_` and bindings come from a fixed
list, so nothing Lua sends becomes a path). The module adds its own set beside Lua's, `/actions/rcx`, always active at the lowest priority: a
skeleton per hand (`skeleton_left`, `skeleton_right`, read for `GetHandSkeleton`) and one vibration
output (`haptic`). Every action and set has a display name in the manifest's `localization` (`en_US`):
Lua's label, else its name. `WaitFrame` updates the action state after the poses.

**The game's own identity for bindings (since 0.54).** SteamVR keeps bindings per application, and a
game launched by Steam is `steam.app.4000` to it, the same app as every other Garry's Mod VR addon
(VRMod), so their saved bindings could load instead of these (`VR-1`). The first `Start` in a process
writes `rcx_vr_input/resurgence.vrmanifest` (app key `gmod.resurgence.rcx`, its action manifest, the
game's exe path from the process itself), registers it with `IVRApplications::AddApplicationManifest`
as temporary (SteamVR forgets it when it quits, nothing is installed) and claims the key for the
process with `IdentifyApplication(0, key)`, before any action manifest is set. If either call fails,
the session goes on as `steam.app.4000` and `GetStats().appIdentity` says why. Not yet run against
SteamVR (no headset tonight): whether SteamVR lets a process Steam launched take another key is the
thing to check.

**The VR session log (since 0.78):** each VR start overwrites `rcx_state\vr_last.log` next to the DLL (`garrysmod\lua\bin\rcx_state\vr_last.log`; the console says where at the start): the module version, every `[rcx]` line, the submit path and GPU, the hooks and detour reports at the start, 5 s in and at the stop, a stats line once a second, and why VR didn't start or stopped. Each line is timed and flushed at once, so a freeze or crash still leaves it; it stops at 2 MB. It's the file to ask a tester for (`core::OpenSessionLog`, `core::LogToFile`).

**Checked without SteamVR:** every build runs `builds/win64/tests/rcx_input_files_test.exe`, which
registers Resurgence's actions and writes the files, and `tools/check_input_files.py`, which parses
them and checks display names, that bindings name only declared actions, that no input is bound twice
in one set, and the application manifest.

**Caveat: `GetActionOrigins` doesn't see every bound input.** On the Steam Frame (0.69/0.70,
2026-11-23, Bizz's default bindings loaded per `vrserver.txt`) SteamVR gave no origins, again on
every ask, for every action bound to a press type (`single`, `long`, `double` on a button source)
and for `use`, the left trigger's `click` beside `trigger_left`'s `pull`. Plain clicks and the
thumbstick's position and click were reported. So a zero from `GetActionOrigins` doesn't mean
unbound: the game's warning leaves press types out and counts an action bound when another action
on the same default input reads bound (`Input.UnboundActions`, VR-36), and button prompts can't
rely on it for those actions either. Whether `GetActionBindingInfo` lists them is untested (the
module reads it only when there are origins), and the offline file checks can't see any of this.

## Session lifetime

The module pins itself once VR starts, and the session outlives the Lua state that started it. When a
client Lua state closes (a disconnect or a server change), the compositor fades to its grid and
rendering is suspended; the next `WaitFrame`, from the next Lua state, resumes rendering and fades the
grid out. `Stop` ends the session. SteamVR quitting (`VREvent_Quit`) stops the session inside
`WaitFrame`, which then returns nil and `SteamVR is quitting`, and `PollEvents` reports `quit`.

## How the picture reaches the headset

1. `rcx.vr.Start()` makes a throwaway Direct3D 9 device from the game's own `d3d9.dll`, takes its
   vtable and patches `Present`, `PresentEx`, `CreateTexture`, `SetRenderTarget`, `Reset` and
   `ResetEx`. The game's device shows up as `this` on its next `Present`. The hooks stay for the
   process's life (the module pins itself) and do nothing while no session runs.
2. `BeginTarget` / `EndTarget` capture the eye texture from the `CreateTexture` hook.
3. `Submit(frameId)` only queues the frame and its head pose. At the game's next `Present` that
   follows a draw into the eye texture (on the render thread with the queued renderer), the bridge
   copies the eye texture into one of two textures of its own and submits that, with the pose.
   The compositor takes one submit per `WaitGetPoses`; a frame that would be a second one is
   skipped (`framesSkipped`).
4. The submit path is chosen at the first submit:
   - **DXVK** (`backend` = `dxvk vulkan interop`). The game's device answers DXVK's
     `ID3D9VkInteropDevice`. The copy's Vulkan image is submitted on DXVK's own queue: transition to
     a transfer layout, `FlushRenderingCommands`, lock DXVK's submission queue, `Submit`,
     `PostPresentHandoff`, `SubmitExplicitTimingData`, unlock, transition back. The session uses
     `Explicit_ApplicationPerformsPostPresentHandoff`, so `WaitGetPoses` on the Lua thread never
     touches DXVK's queue (without it the game crashed inside `WaitGetPoses` within seconds).
     DXVK 3.0.2 can't share a Direct3D 9 texture with Direct3D 11 in either direction, so this is
     the only path there.
   - **Native Direct3D 9** (`backend` = `d3d11 shared texture`). The copy is a texture shared with
     a Direct3D 11 device on the headset's adapter, submitted as a Direct3D 11 texture after an
     event query shows the copy finished. Not run yet: the development machine runs on DXVK.

Lua never waits on the render thread, except `Stop`, which waits for a `Present` in progress.

## Testbed

`lua/autorun/client/rcx_testbed.lua` runs the VR frame loop in sandbox (or any gamemode) on any map:

```
rcx_status
rcx_vr_test_start pattern
rcx_vr_test_mode scene
rcx_vr_test_stop
```

`rcx_status` prints the version, features and stats. The testbed's stop (its command and its `ShutDown` hook) ends only a session the testbed started, so it never ends another addon's session that should outlive the Lua state. `pattern` shows a fixed test card per eye (no
tracking); `scene` renders the world from the headset. `rcx_vr_test_scale` sets world units per
real meter (52.49), `rcx_vr_test_verbose` prints frame timings every 5 seconds. Set
`fps_max_nofocus 0` in the console if the game window won't keep focus (an unfocused game is capped at about 20 FPS; `engine_no_focus_sleep` doesn't exist in Garry's Mod). In single player the
GMod menu pauses the game and with it the frame loop; a listen server with 2 slots doesn't pause.

## Building

Requirements: Visual Studio 2022 or later with the C++ workload (it bundles CMake 3.20+), and two
dependencies in `module/third_party/` (gitignored):

```bash
git clone --depth 1 -b development https://github.com/Facepunch/gmod-module-base.git module/third_party/gmod-module-base
```

```bash
git clone --depth 1 -b v2.15.6 https://github.com/ValveSoftware/openvr.git module/third_party/openvr
```

The development branch of gmod-module-base is required: its master branch has the 32-bit
`lua_State` layout and a 64-bit module built against it crashes on `require`. An OpenVR SDK
elsewhere works too: `-DRCX_OPENVR_DIR=<folder>`, or a junction at `module/third_party/openvr`.

Then run `module/build_module.bat -Install` (`module/README.md` has the steps: the build, the
tests, the lock check, the rollback copy in `lua/bin/rcx_previous/` and `-Rollback`). It builds
`module/builds/win64/gmcl_rcx_win64.dll` and copies `openvr_api.dll` beside it. `-Install` also
copies both into `garrysmod/lua/bin`, which it refuses while a running game has the module loaded
(GMod keeps a loaded module until the process exits, and the module pins itself once VR starts).
`-Clean` rebuilds from scratch. Every build also builds and runs `builds/win64/rcx_ik_test.exe`, the IK
solver's unit tests (`tests/ik_solver_test.cpp`, no game needed), and the input files check above
(Python 3 on the path); a failing check fails the build.

The module links the static C runtime and imports only `kernel32` and `user32`; `d3d9`, `d3d11`,
`dxgi` and `openvr_api` are loaded by hand.

## Installing

`module/build_module.bat -Install`, or copy `gmcl_rcx_win64.dll` and `openvr_api.dll` (from a
build or a [release](https://github.com/resurgence-dev/resurgence-client-expansion/releases)) into
`garrysmod/lua/bin`. VR needs SteamVR.

## Releases

Releases are made by hand with `scripts/release.ps1`, which runs every step and stops at the first
one that fails:

```powershell
./scripts/release.ps1
```

`-DryRun` does the checks and the build and shows the plan, and changes nothing in git or on
GitHub. `-Clean` builds from an empty CMake tree. `-SkipGpuTests` passes the same switch to the
build, which then skips the tests whose result depends on how busy the GPU is
(`rcx_shared_sync_test` waits at most 50 ms per frame, `rcx_d3d9on12_test` waits on a fence), for a
release built while VRChat, SteamVR or a game uses the GPU; the plan says they were skipped. It works from any folder, under PowerShell 7 and
Windows PowerShell 5. It needs the GitHub CLI, set up once: `winget install GitHub.cli`, then
`gh auth login` in a new terminal. `gh` keeps the sign-in itself; the script never sees a token.

1. **Checks** a branch is checked out and not behind `origin`, `gh` is installed and signed in, and
   no workflow in `.github/workflows` starts on a tag push (The release workflow, below).
2. **Shows** `kVersion`, the newest `vX.YY` tag, the branch and the uncommitted files, then **asks**
   for the version and a commit message. Enter takes the version `module.cpp` already has when it is
   newer than the newest tag, the usual case since `kVersion` is bumped as the module changes. A
   version that isn't newer than the newest tag, is older than `kVersion` or whose tag exists is
   refused.
3. **Writes** the version into `kVersion` in `module/src/module.cpp` when it differs. That is the
   only place the addon holds it.
4. **Builds** with `module/tools/build_module.ps1`, without `-Install`, so `garrysmod/lua/bin` is
   never touched and a running game doesn't matter. The build's own tests run as always, except the
   two GPU tests under `-SkipGpuTests`, each skip printed in yellow.
5. **Checks the built DLL** reports the version (the first `rcx X.YY (` in the file), the check the
   launcher's `publish-manifest.ps1` makes on a release.
6. **Shows the plan**: the files to commit, the branch, the tag, and both DLLs with size and
   SHA-256, then asks one y/n. On `n` or `-DryRun`, `module.cpp` is put back as it was.
7. **Commits** everything in the working tree (`git add -A`), **pushes** the branch, creates the
   annotated tag `vX.YY` with the message `rcx X.YY` and pushes it.
8. **Creates the release** with `gh release create`: both DLLs from `module/builds/win64`, titled
   "RCX Alpha X.YY", a pre-release while the version is below 1.0, with the install steps from
   `.github/release-install.md` and GitHub's generated notes. It then reads the release back and
   compares each file's size and SHA-256 with the build.
9. **Offers** to run the launcher's `scripts/publish-manifest.ps1 -RcxTag vX.YY` (`-LauncherRepo`
   names the launcher's folder, default `C:\Users\bizzc\source\repos\resurgence-launcher`). Players
   get the build only once the manifest is published.

If a step after the y/n fails, the script says which steps were done; finish the rest by hand.

### The release workflow

`.github/workflows/release.yml` builds and publishes a release on GitHub. It is not the release
path: it starts only by hand (`workflow_dispatch`), never on a tag push, because a second build
uploaded over the script's files would change the hashes the launcher's manifest holds. The script
refuses to release while any workflow there starts on a tag push. A manual run is for a tag that
has no release yet (a cloud build instead of a local one): on GitHub, Actions, release, Run
workflow, and pick the `vX.YY` tag as the ref. A run on a branch fails the tag check, and a run on
a tag whose release exists fails without touching its files. GitHub offers the Run workflow button
only once the workflow file is on the default branch, `master`.

The repository is public, so the workflow keeps the token's rights small:

- Only a manual run by someone with write access starts it, never a push, a pull request or
  another workflow, so a fork can't reach the write token.
- The token is read-only (`contents: read`) except in the `release` job, which gets
  `contents: write` and runs none of the repository's code: it only downloads the build job's files
  and calls `gh`.
- No secret but `GITHUB_TOKEN` is used, and every action is pinned to a commit (the version is in
  a comment beside it).

The `build` job runs on `windows-latest` and:

- **Checks the tag against `kVersion`.** Tag `vX.YY` needs `kVersion = "rcx X.YY (` in
  `module/src/module.cpp`; any other tag shape or a mismatch fails the run before the build.
- **Fetches the two dependencies at pinned commits,** so a moving upstream can't change a release:
  the OpenVR SDK at `0924064` (tag v2.15.6, only `headers/` and `bin/win64/`, since the samples'
  paths are too long for Windows) and gmod-module-base at `e0156e5` (the development branch, see
  Building). The commits are in the workflow's `env`; update them there with the clone commands
  above.
- **Builds and checks** with `module/tools/build_module.ps1 -Clean`, no `-Install`, so nothing
  touches a GMod folder: Release, x64, MSVC through Visual Studio's CMake, then the IK tests, the
  input-file test and `tools/check_input_files.py`. Any failure stops the release.
- **Hands on** both DLLs and `.github/release-install.md` as a workflow artifact (kept 7 days).

The `release` job, on `ubuntu-latest`, then:

- **Publishes** `gmcl_rcx_win64.dll` and `openvr_api.dll` as the release for the tag, titled
  "RCX Alpha X.YY", a pre-release while the version is below 1.0, with the install steps from
  `.github/release-install.md` followed by GitHub's generated notes. If the release already exists
  (made by the script, or by hand as v0.60 was), the job fails and leaves it as it is.

## Engine features

A component that relies on engine internals (a class layout, the model format the engine loads)
is an engine feature: a wrong guess is a crash, not an error, so it stays off unless this exact game
build was tested (`docs/rcx-engine-hooks-design.md` in the gamemode, The safety layer). The first is
`mesh_combine` (merged meshes), registered since 0.62; the second `shadow_cull` (Shadow culling), since
0.87; the third `shadow_props` (Static props out of the sun's lighting), since 0.88, the fourth `light_style`
(A light style on this client), also since 0.88, and the fifth `shadow_holes` (Models out of a lamp's hole), since 0.90. The weighted sun features of 0.91 to 1.04 (`sun_weight`, `model_sun`, `static_relight`, `sun_weight_timers`) were moved to the `sun-experiments` branch in 1.05. At every load the module:

1. **Fingerprints the game DLLs the feature names**, from the files the game loaded them from (never a
   path from Lua): the PE `TimeDateStamp`, `SizeOfImage` and a SHA-256 of `.text`. The feature is
   cleared only when every one matches a clearance row compiled into `src/engine/engine_guard.cpp`
   (`kClearances`) on the DLL's name, `SizeOfImage` and `.text` hash (since 0.85; the stamp is kept
   in the build key and the reason, for information: a rebuild can change it with the same code); otherwise `rcx.Disabled()` says `unknown game build (...)` with the build key.
   After a game update, fingerprint the new DLLs, test the feature on the harness, add the rows and
   ship a new build.
2. **Reads the launcher's policy file**, `lua/bin/rcx_policy.json` (Lua can't write there):
   `"disabled"` (feature names, or `all`) and `"revoked"` (build keys) turn features off. A revoked key matches by each DLL's name and
   code hash, never its stamp (since 0.85): `name@stamp-hash` parts as `rcx.engine.GetBuilds` gives
   them, or `name@hash` with at least 16 hex digits, so a stamp-only rebuild stays revoked.
3. **Checks the crash latch**: a feature arms `rcx_state/armed_<feature>` before it first touches the
   engine, and the module's clean close removes it. A file left by a crash keeps the feature off
   until `rcx.engine.ClearLatch(feature)` (the player's options), from the next load, or
   `rcx.engine.Unlatch(feature)` (since 0.93), at once.

On top, the player's `rcx_<feature>` convar turns it off as for every component, and any Lua may
turn one off for the rest of its Lua state (never on). The check runs again at each load, since a
pinned DLL outlives the Lua state.

| Call | Returns |
|---|---|
| `rcx.engine.GetBuilds()` | `{[feature] = {key, cleared, latched, disabled, dlls = {{name, timeDateStamp, sizeOfImage, textHash, error}}}}` |
| `rcx.engine.Disable(feature, reason)` | true; off for this Lua state. False and a reason for a name that isn't an engine feature |
| `rcx.engine.ClearLatch(feature)` | true when the latch file is gone (on from the next load); false while the feature is in use |
| `rcx.engine.Unlatch(feature)` | since 0.93: removes the latch file as ClearLatch does, then runs the feature's guard again for this Lua state (its build clearance, the policy file read afresh, `Disable`, the `rcx_<feature>` convar), so the next call that installs it can. True when it is usable now (`GetBuilds()[feature].latched` false, no `Disabled()` entry); false and the reason when the latch can't be removed (in use, not an engine feature) or something else keeps it off. Only the latch's own reason is lifted. The VR features read theirs at the next VR start |

`module/tests/engine_guard_test.cpp` (`rcx_engine_guard_test.exe`, run by every build where the game
is installed) maps the game's DLLs without running them and checks the refusals, the clearance, the
policy file, revocation, the latch and (since 0.93) Unlatch: on at once, Lua's `Disable` and the policy file still
holding, refused while in use. Since 0.83 it passes on any game build: it gives itself a
clearance for the fingerprints it read (`AddTestClearance`, compiled only into the test with
`RCX_ENGINE_GUARD_TEST`), and checks that a near miss or a partial match stays off. Whether the
compiled clearances cover the installed game is its `status:` line, which `build_module.ps1` prints in
yellow ("this game build isn't cleared: engine features stay off") and doesn't fail on, so a game
update no longer blocks installs (PERF-20); `tests/client/rcx_engine_guard.lua` in the gamemode checks the
build check and the convar in the game.

## Shadow culling

`rcx.shadow` (since 0.87) leaves static props out of orthographic shadow depth passes, the cascades of
RealCSM's sun shadows (gamemode `docs/realcsm-design.md`, Native (rcx)). An engine feature,
`shadow_cull`, on `client.dll` and `engine.dll`; its convar is `rcx_shadow_cull`. Nothing is patched
or culled until `SetCull` is called with a config.

The first `SetCull` with a config checks every address it will use against the layout compiled in for
the cleared builds (`kLayout` in `src/engine/shadow_cull.cpp`: each vtable slot points where it should and
holds the function whose VProf name it loads, `CShadowDepthView::Draw` hands the engine its `CViewSetup` at
`this + 0x10`, `CStaticProp`'s renderable slots 1 and 20 are the origin and bounds getters), pins the module,
arms the crash latch and swaps two vtable slots: `CShadowDepthView::Draw` (client) notes the depth view being
drawn (its orthographic box, texel size, origin and axes), and `IStaticPropMgrClient::DrawStaticProps` (engine,
`StaticPropMgrClient004` slot 13) drops, in that view's depth pass, every static prop that is:

- **small**: its bounding box's diagonal under `minTexels` of the view's texels, a shadow the cascade can't resolve;
- **small for its distance**: its diagonal under `minScreen` times its distance from the box's center across the sun.
  The box follows the player, so that is about the angle the prop fills on screen (Unreal's
  `MinScreenRadiusForCSMDepth` idea): distant small props lose their far-cascade shadow;
- **in the hole**: its bounding sphere about its origin, seen along the sun, wholly inside the circle of
  `holeFraction` of the box's half-extent less `marginTexels` texels. Point that at the cascade's mask's black
  center (`rsrg_csm/mask_ring`'s is about 0.072 of the half-extent): the prop's shadow falls only there, where the
  cascade lights nothing, so no pixel changes.

Perspective depth passes (flashlights) and every other static prop draw pass through. A failed check turns the
feature off with the reason in `rcx.Disabled()`; nothing is patched.
The crash latch is dropped again once the hooks have culled in 600 depth views, so a session killed later (the
harness kills its clients) doesn't keep the feature off at the next load.

| Call | Returns |
|---|---|
| `rcx.shadow.SetCull(config)` | true, or false and a reason (the feature off, a check failed). `config = {minTexels = 0-16, minScreen = 0-0.5, holeFraction = 0-0.5, marginTexels = 0-64}`; a field left out keeps its last value (defaults 0, 0, 0, 4: nothing culled). `SetCull(false)` stops culling; the hooks stay in and pass everything through |
| `rcx.shadow.GetCull()` | `installed`, `active`, the config, `failure` when the checks refused, and since `ResetCull`: `depthViews` (orthographic), `perspectiveViews`, `calls`, `foreignProps` (draws of a renderable that isn't a static prop, passed through), and `extents`, per half-extent seen (one per cascade): `{halfExtent, views, props, culledSmall, culledFar, culledHole}` |
| `rcx.shadow.ResetCull()` | true; clears the counts, `GetPropsUnlit`'s included |

### Static props out of the sun's lighting

`rcx.shadow.SetPropsUnlit` (since 0.88) leaves static props out of every orthographic lamp's lighting, so RealCSM's
lamps light the world and characters but not static props, which carry the sun in their baked lighting instead
(gamemode `docs/realcsm-design.md`, Native (rcx)). The props still draw into the lamps' depth passes, so they keep
casting onto the world and characters. By default only props whose vertex lighting was read from the map's `.vhv`
files are left out: on drystate d6 that is 1,311 of 6,907 props, and the rest (mostly Workshop models VRAD couldn't
load) are lit at run time and need the lamps' sun. A second engine feature, `shadow_props`, on `client.dll` and
`engine.dll` (since 0.89; 0.88 also needed `datacache.dll`), with its own convar (`rcx_shadow_props`), clearance rows
and crash latch; nothing is patched until `SetPropsUnlit(true)`.

A flashlight's receivers are rebuilt each time it is projected: `CClientShadowMgr::AddShadowToReceiver` hands the
engine each static prop the lamp reaches through `IStaticPropMgrClient::AddShadowToStaticProp` (engine,
`StaticPropMgrClient004` slot 7), which adds the shadow to the prop's model instance; studiorender then draws a
flashlight pass on the prop for each shadow it holds. The hook drops the call when the engine shadow is a flashlight
(its flags at `+ 0x88` hold `SHADOW_FLASHLIGHT`, 2, and its flashlight handle at `+ 0xec` is set) whose
`FlashlightState_t` is orthographic (`+ 0x84`), read from `CShadowMgr`'s arrays the way its `GetFlashlightState`
(`VEngineShadowMgr002` slot 21) reads them. With baked only, it also asks the prop for its model instance (vtable
`+ 0x108`, as the engine does), finds the instance in `CModelRender` (`VEngineModel016`, at `this + 0x18`, `0x148`
each) and leaves the prop out only when the instance's flags (`+ 0x12e`) hold `MODEL_INSTANCE_HAS_DISKCOMPILED_COLOR`
(2). `CModelRender::ValidateStaticPropColorData` (engine `0x110540`) sets it only when it read the prop's `.vhv`
header and it matched the model; a missing or mismatched file sets the bad flag (4) instead. A prop without an
instance counts as not baked, so it keeps the light. (0.88 read the color data's flag 2 instead, which the load's
callback sets whether or not the file was read, so it left out nearly every prop.) Perspective lamps (the player's
light) and other shadows pass through.
The first `SetPropsUnlit(true)` checks the slot, `GetFlashlightState`'s code (which pins the array offsets and
strides), `CreateShadowEx`'s flag store and test, the client's test of the orthographic flag, the engine code that
pins the instance's offsets and sets and tests its flag, and `CModelRender`'s vtable (`kPropsLayout` in
`src/engine/shadow_cull.cpp`). It is for every orthographic lamp, not one lamp: Lua's `ProjectedTexture` doesn't
give the engine's shadow handle. A change applies at each lamp's next projection (RealCSM projects its lamps every
frame). The latch drops after 200,000 receivers went through the hook.

| Call | Returns |
|---|---|
| `rcx.shadow.SetPropsUnlit(on, bakedOnly)` | true, or false and a reason (the feature off, a check failed). `bakedOnly` defaults to true; `false` leaves every static prop out. `SetPropsUnlit(false)` lets props back in; the hook stays and passes everything through |
| `rcx.shadow.GetPropsUnlit()` | `installed`, `active`, `bakedOnly`, `failure` when the checks refused, and since `ResetCull`: `calls` (receivers seen while on), `leftOut`, `unbaked` (props of an orthographic lamp kept for want of baked lighting), `noInstance` (of those, props with no model instance; `noColor` in 0.88), `perspective` (receivers of perspective lamps, passed) and `notFlashlight` |

### Models out of a lamp's hole

`rcx.shadow.SetLampHoles` (since 0.90) leaves models out of a RealCSM cascade lamp's lighting pass where they lie
wholly inside its hole: the square where the nearer lamp lights in full, which the lamp's own mask paints black
(gamemode `docs/realcsm-design.md`, Native (rcx)). Such a model gets nothing from the lamp's pass but its cost. It
still draws into every depth pass, so it keeps casting, and the world's surfaces are untouched. A fifth engine
feature, `shadow_holes`, on `client.dll` and `engine.dll`, with its own convar (`rcx_shadow_holes`), clearance rows
and crash latch; nothing is patched until `SetLampHoles` is given holes.

The client leaf system hands each renderable a projected texture reaches to `CClientShadowMgr::AddShadowToReceiver`
(client, slot 25 of its vtable, reached through the global the leaf system's `AddShadowToRenderable` calls it by),
once per lamp each time the lamp is projected and again whenever the renderable moves into new leaves. That one
call covers brush models, static props and studio models (the receiver type 0, 1 or 2), so the hook goes there and
drops the call when:

- the client shadow (`m_Shadows`, `this + 0x38`, `0xb0` each) is a flashlight (`+ 8`, bit 1), and its engine
  shadow (`+ 4`) has a flashlight state that is orthographic, read the way `shadow_props` reads it;
- the state's half-extent (from its left, top, right and bottom at `+ 0x74` to `+ 0x80`, which must be centered)
  is within half a unit of a hole's `extent`; that is how a lamp is named, since Lua's `ProjectedTexture` doesn't
  give the engine's handle and RealCSM's lamps all differ in size;
- the renderable's bounding sphere (its `GetRenderOrigin`, slot 1, and the larger corner of `GetRenderBounds`,
  slot 20), measured along the lamp's left and up axes from the lamp's origin (`+ 0`, and the axes from its
  orientation quaternion at `+ 0xc`), lies wholly inside the hole's square.

The lamp's center and axes come from the engine's own copy of its state, so the hole moves with the lamp exactly,
with no frame of lag. `CClientLeafSystem::ProjectFlashlight` (client, `ClientLeafSystem002` slot 22) is wrapped only
to count: what each lamp's last projection left out and kept, which is what it leaves out now. In this game build
`AddShadowToReceiver` makes no flashlight renderable-list call (Source 2013's `AddFlashlightRenderable`), so
leaving a receiver out changes nothing but the lighting pass. The first `SetLampHoles` checks both slots, the
receiver code that pins `m_Shadows`, its count, the engine handle and the flashlight flag, the leaf system's call
with its type numbering, the client code that reads `FlashlightState_t`'s orientation and orthographic fields,
`C_BaseEntity`'s `GetRenderOrigin` and `GetRenderBounds` slots, and the engine checks `shadow_props` makes
(`kLayout` in `src/engine/lamp_holes.cpp`). The hook is thread safe (the holes behind a reader lock, atomic
counts). The latch drops after 200,000 receivers went through it.

A change applies at each lamp's next projection: set the holes, then `Update()` the lamps (RealCSM projects a lamp
when it moves a step, its size changes or its mask is painted again). A lamp's hole half-extent, from its mask
(`paintMask` in the gamemode's `cl_csm.lua`): `width = round(maskSize * maskInner / 2) * 2` pixels,
`rings = ceil(maskInnerEdge * width)`, hole = `(width / 2 - rings - 1) * 2 * size / maskSize` (a pixel less for
the linear filter). The nearest lamp has no hole.

On drystate d6 at the first player start (run `20261208_113250_03b5`), nothing on screen changed. The fill lamp's last projection left out 410 of 7,401 receivers and the far lamp's 3 of 3,185. No frame saving showed above the noise, since the holes are small and most of what the lamps light is world (gamemode `docs/realcsm-design.md`, Models out of a lamp's hole).

| Call | Returns |
|---|---|
| `rcx.shadow.SetLampHoles({{extent = e, hole = h, holeV = v}, ...})` | true, or false and a reason (the feature off, a check failed, a bad entry). Up to 8 holes: `extent` the lamp's half-extent, `hole` the hole's half-extent across, `holeV` up and down (default `hole`). nil, false or `{}` clears them; models left out come back at each lamp's next projection |
| `rcx.shadow.GetLampHoles(reset)` | `installed`, `active`, `failure` when the checks refused, `holes` as set, and since the last reset (`reset` true clears after reading): `calls` (receivers seen while on), `notFlashlight`, `perspective`, `notCentered`, `unmatched` (orthographic lamps with no hole, the nearest one among them), `badBounds`, and `lamps`, one row per lamp half-extent seen: `extent`, `lastSkipped` and `lastKept` (its last projection), `projections`, `skipped` (`skippedStudio`, `skippedProps`, `skippedBrushes`), `kept`, `moved` (left out outside a projection, as models move) |

## A light style on this client

`rcx.light` (since 0.88) sets a light style's value on this client only, for RealCSM's sun (gamemode
`docs/realcsm-design.md`, Native (rcx)). The server leaves the map's named sun on for everyone; a player who turns
on the real-time sun shadows has `rcx` switch the sun's style off on their own client, and back on when they stop.
It replaces the server module `rsx` (gamemode `docs/rsx-design.md`). An engine feature, `light_style`, on
`engine.dll`, with its own convar (`rcx_light_style`), clearance row and crash latch; nothing is touched until
`SetStyle`.

It writes the client's own `lightstyles` string table (`VEngineClientStringTable001`, `FindTable`) through the
table's own `SetStringUserData`. The engine reads that table each frame (the client state finds it with no change
callback) and rebuilds the lightmaps of a style whose value changed, so writing the entry is the whole switch. No
code is patched. To hold the value, a change callback (`+ 0x38`, its object at `+ 0x40`) goes on the table through
its own `SetStringChangedCallback` (slot 13). The table runs it after it stored new data for an entry, both for the
server's updates (`ParseUpdate` through `SetStringUserData`) and in `AddString`. When the server updates a held
entry, the callback notes the server's value, writes the held value straight back and counts it (`substituted`).
When nothing is held any more, the table gets its old callback back (none). The client and server tables of a listen
server are separate objects; `SetStyle` refuses if they are ever the same. The first `SetStyle` checks the
container's and the table's vtables and slots and both callback sites (`kLayout` in `src/engine/light_style.cpp`),
arms the latch, and disarms it after 30 s. (0.88 expected the table to have an engine callback to wrap and refused
without one; 0.89 is the first that works.)

The table is made again for each level and connection, which drops what was held (`resets`, `lastReset`): Lua sets
the style again after each load.

| Call | Returns |
|---|---|
| `rcx.light.SetStyle(index, value)` | true, or false and a reason (the feature off, a check failed, not in a game, no such entry). `index` 0-127, `value` 1-63 letters `a`-`z` (`a` dark, `m` normal, `z` double). Held until `ClearStyle` or a new table |
| `rcx.light.ClearStyle(index)` | true. Stops holding the style and writes back the server's latest value (`m` when it had none) |
| `rcx.light.GetStyles()` | `held` (`{[index] = {value, server}}`), `current` (`{[index] = value}`, the table's entries, while in a game), `substituted` (server updates replaced by a held value), `resets`, `lastReset`, `lastSwitchMs` (the last write; the lightmaps are rebuilt at the next frame, so the hitch is in the frame times), `failure` |


## Merged meshes

`rcx.mesh` (since 0.63) builds `mesh_combine`'s merged models: one real model per character outfit, from the part
models' bytes, written by a worker thread into the fixed folder `garrysmod/models/rcx_merged/<name>` (`.mdl`, `.vvd`,
`.dx90.vtx`, each through a temporary name, the `.mdl` last). The gamemode's `cl_mergedparts.lua` decides what merges
and draws the result (gamemode `docs/mesh-combine-design.md`). Needs `mesh_combine` on (Engine features); the first
`Build` of a session arms its crash latch and prunes the folder to 512 MB.

| Call | Returns |
|---|---|
| `rcx.mesh.Build(job)` | a build id, or false and a reason. `job = {name = 32 hex digits, body = body .mdl bytes, parts = {{mdl, vvd, vtx = bytes, skin, material, materials = {...}, bodygroups = {[name] = n}, positioned, bone, attachment, pos = {x, y, z}, ang = {p, y, r}, scale}, ...}, bake = {[bone] = ancestor}}` |
| `rcx.mesh.Poll()` | finished builds: `{{id, ok, ms, path, bones, baked, rebinds, meshes, vertices}` or `{id, ok = false, ms, error}}` |
| `rcx.mesh.Cancel(id)` | true when a queued or running build was dropped |
| `rcx.mesh.Exists(name)` | whether the three files are already in the folder (an earlier session's) |
| `rcx.mesh.Stats()` | `{queued, building, done, failed, canceled}` |

The builder (`src/mesh/mesh_merge.cpp`) is a port of the Python prototype in `module/tools/mesh_prototype/`
(`merge.py`, with `bake_plan.py` and `merge_cases.py`), kept byte-identical to it: `merge_cases.py --bake --fixtures
builds/win64/tests/mesh_fixtures` writes real cases' inputs and outputs, and `rcx_mesh_merge_test.exe` (run by every
build where the fixtures exist) compares, then checks refusals of hostile input. One merged bone per name and bind
pose: a part keeps its own bind, a baked bone becomes its live ancestor with the bind that reproduces it, and same-named
bones are all driven by bonemerge; no skinned vertex moves. A positioned part's vertices move onto its one bone.

## Memory

`rcx.sys` (since 0.67) reads memory for Lua's budgets, such as the merged-mesh gate (no new merged model while
the machine is short of RAM or VRAM). No feature switch: it only reads.

| Function | What |
|---|---|
| `rcx.sys.GetMemory()` | A table in MB: `workingSetMB`, `peakWorkingSetMB`, `privateMB` (the game process, `K32GetProcessMemoryInfo`), `pageFaults` (the count) and `pageFaultsPerSec` (since the last call, soft and hard faults both), `totalPhysicalMB`, `availablePhysicalMB`, `memoryLoad` (percent), `commitMB`, `commitLimitMB` (`GlobalMemoryStatusEx`), and `vramValid`: true with `adapter`, `vramDedicatedMB`, `vramBudgetMB`, `vramUsageMB`, `sharedBudgetMB`, `sharedUsageMB` (`IDXGIAdapter3::QueryVideoMemoryInfo`, WDDM's budget and this process's usage, the game's Direct3D 9 allocations included, on the adapter with the most dedicated memory), else `vramReason`. nil and a reason when the process numbers can't be read |

`dxgi.dll` is loaded from System32 at the first call. `rcx_sys_memory_test.exe`, run by every build, checks the
numbers are sane on the build machine and prints them.

## Version

`kVersion` in `module/src/module.cpp`. Bump it on every build that changes behavior, and name the
change after the number.

## Layout

| Path | What |
|---|---|
| `module/src/module.cpp` | `gmod13_open` / `gmod13_close`, the `rcx` table, `Version`, `Features`, `Disabled`, the convar check |
| `module/src/core/` | Logging, the feature registry, the module folder and pinning; `lua_util.h`, the Lua boundary (`RCX_FUNCTION`, argument checks) |
| `module/src/vr/openvr_loader.*` | Loads `openvr_api.dll` from the module's own folder |
| `module/src/vr/vr_session.*` | The OpenVR session, display, frame wait, poses, events, play area, fade, and keeping the session between Lua states |
| `module/src/vr/d3d9_bridge.*` | The Direct3D 9 vtable hooks, the eye texture capture, the copies and the submit at Present (DXVK and native paths), and the Present observer other components (`rcx.gpu`) use |
| `module/src/vr/dxvk_interop.h` | DXVK's Direct3D 9 interop interfaces and the few Vulkan types they use (no Vulkan SDK needed) |
| `module/src/vr/vr_input.*` | Actions, the manifest and default bindings, haptics, the finger curl |
| `module/src/vr/vr_lua.*` | The `rcx.vr` table and the OpenVR to Source conversions |
| `module/src/ik/ik_solver.*` | The body IK solver: plain C++, no GMod or OpenVR, so it builds into the unit tests too |
| `module/src/ik/ik_lua.*` | The `rcx.ik` table: argument checks and results on the stack |
| `module/src/gpu/gpu_timing.*` | `rcx.gpu`'s timing: the Present observer, the timestamp query ring, the samples and summaries |
| `module/src/gpu/depth_passes.*` | `rcx.gpu`'s depth pass timing: the frame cut at `SetRenderTarget(0)`, depth texture passes told apart, per-pass timestamps and thread times |
| `module/src/gpu/gpu_lua.*` | The `rcx.gpu` table |
| `module/src/engine/engine_guard.*` | The engine features' safety layer: DLL fingerprints, the compiled clearances, the policy file, the crash latch |
| `module/src/engine/engine_lua.*` | The `rcx.engine` table and the engine feature list (`RegisterFeatures`) |
| `module/src/engine/shadow_cull.*` | `shadow_cull` and the `rcx.shadow` table: the layout checks, the two slot hooks, the cull |
| `module/src/engine/lamp_holes.*` | `shadow_holes`: `rcx.shadow.SetLampHoles` and `GetLampHoles`, the layout checks, the receiver and projection hooks |
| `module/src/mesh/mesh_merge.*` | The merged-mesh builder: parse, bone union and bake, positioned parts, strips, the studio header |
| `module/src/mesh/mesh_worker.*` | The build queue, its worker thread and the file writes into `models/rcx_merged/` |
| `module/src/mesh/mesh_lua.*` | The `rcx.mesh` table |
| `module/tests/mesh_merge_test.cpp`, `module/tools/mesh_prototype/` | The golden test against the Python prototype, and the prototype |
| `module/tests/engine_guard_test.cpp` | The safety layer's checks against the game's DLLs outside the game (`rcx_engine_guard_test.exe`) |
| `module/tests/ik_solver_test.cpp` | The solver's unit tests and a timing loop (`rcx_ik_test.exe`) |
| `module/tests/input_files_test.cpp`, `module/tools/check_input_files.py` | The VR input files written without SteamVR, and their check |
| `module/build_module.bat`, `module/tools/build_module.ps1`, `module/README.md` | The build, the install with its lock check and rollback copy, and how to run them |
| `scripts/release.ps1` | The release script (Releases) |
| `lua/autorun/client/rcx_testbed.lua` | The testbed |

## Acknowledgment

The VR component is written from scratch, but owes its approach to **VRMod** by Catse, and its
fork by Abyss-c0re and Metastruct (zlib-style license): rendering to a headset from
`render.RenderView` in a `RenderScene` hook, sharing the game's Direct3D 9 texture with a
Direct3D 11 device for the compositor, and the frustum and texture bounds approach. None of its
code is copied here. `module/src/vr/dxvk_interop.h` declares DXVK's interop interfaces (zlib
license) as published in DXVK's `src/d3d9/d3d9_interfaces.h`.
