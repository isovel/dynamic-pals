# Pal Cam Capture Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Show only the edited pal, framed right of the Inspector, through a scene capture; fix the world camera's sideways step.

**Architecture:** The shift fix lands on `pal-core`. The `pal-cam-capture` branch adds a pure orbit function (host-tested) and a `PalCapture` member of `UIManager` that owns a game `WBP_PalMonsterInframeRender`, points its capture component at the live pal, and places it each tick.

**Tech Stack:** C++23, RE-UE4SS reflection calls through `Utils::CallFunction`, Catch2 v3 host tests.

**Spec:** `Docs/superpowers/specs/2026-11-21-pal-cam-capture-design.md`

## Global Constraints

- Repo: `/home/isovel/projects/ue5/dynamic-pals`. Shift fix on `pal-core`; everything else on `pal-cam-capture`, branched after the shift fix.
- Mod build: `cmake --build build_xwin --target DynamicPals DynamicPals_Offline`. The trailing powershell packaging failure is expected on WSL.
- Host tests: `cmake --build build-host && ctest --test-dir build-host --no-tests=error`.
- Ask before every `install.sh`; Palworld MUST be closed.
- State lives on `UIManager` or its `State`; no new namespace-scope objects.
- No new pak assets.

## Review Focus

1. A pal that walks or animates while the menu is open: the capture follows it each tick.
2. A target change or world unload with the menu open: the widget goes and its `Finalize` runs; no capture keeps a dead pal.
3. A resolution or UI scale change mid-session: the next open sizes the render target to the new viewport.
4. Focus toggled off: the world view returns and the capture widget is removed.
5. A tiny or huge pal: the orbit distance stays within 350–3500, as today's arm length.

---

### Task 1: Shift fix on `pal-core`

**Files:**
- Modify: `src/UI/Views/UIManager.cpp:247-251` (`EnablePalCamera`, step D)

- [ ] **Step 1:** Set `WalkCameraOffset` to `SideVec` as well as `SocketOffset`.
- [ ] **Step 2:** Build. Expected: both DLLs link.
- [ ] **Step 3:** Ask, install, in-game check: with Focus on, the pal's centre sits in the middle of the clear space right of the corner column.
- [ ] **Step 4:** Commit `src/UI/Views/UIManager.cpp`: "Hold the pal cam's sideways step against the spring arm's walk offset".

### Task 2: Orbit view math

**Files:**
- Modify: `include/SettingsStore.hpp`, `src/SettingsStore.cpp`
- Test: `tests/SettingsTest.cpp`

**Interfaces:**
- Produces: `struct OrbitPose { double X, Y, Z, Pitch, Yaw, Roll; };` and `OrbitPose OrbitView(double CentreX, double CentreY, double CentreZ, double Distance, double YawDegrees, double Side);` in namespace `DynPals`. The camera sits `Distance` from the centre along the direction opposite `YawDegrees` (yaw 0 looks along +X from −X), steps `Side` along its own right vector (+Y at yaw 0), and keeps the yaw; pitch and roll are 0.

- [ ] **Step 0:** `git switch -c pal-cam-capture` from `pal-core` after Task 1.
- [ ] **Step 1: Write the failing test** `an orbit view looks at the pal from its yaw`:

```cpp
const auto A = DynPals::OrbitView(0, 0, 50, 100, 0, 0);
CHECK(A.X == Catch::Approx(-100)); CHECK(A.Y == Catch::Approx(0).margin(1e-9)); CHECK(A.Z == 50); CHECK(A.Yaw == 0);
const auto B = DynPals::OrbitView(10, 20, 0, 100, 90, 0);
CHECK(B.X == Catch::Approx(10).margin(1e-9)); CHECK(B.Y == Catch::Approx(-80)); CHECK(B.Yaw == 90);
const auto C = DynPals::OrbitView(0, 0, 0, 100, 0, -30);
CHECK(C.X == Catch::Approx(-100)); CHECK(C.Y == Catch::Approx(-30));
const auto D = DynPals::OrbitView(0, 0, 0, 100, 90, -30);
CHECK(D.X == Catch::Approx(30)); CHECK(D.Y == Catch::Approx(-100));
```

- [ ] **Step 2:** Run host tests. Expected: compile failure on `OrbitView`.
- [ ] **Step 3:** Implement `OrbitView` in `src/SettingsStore.cpp`.
- [ ] **Step 4:** Run host tests. Expected: all pass, one case more.
- [ ] **Step 5:** Commit the three files: "Place an orbit view around a pal".

### Task 3: Capture the live pal

**Files:**
- Modify: `include/UI/Views/UIManager.hpp`, `src/UI/Views/UIManager.cpp`

**Interfaces:**
- Consumes: `OrbitView`, `CentredSideOffset`, `InspectorRightEdge`, `GetCameraBoom` bounds code in `EnablePalCamera` step B.
- Produces: `UIManager` private members `void StartCapture(); void StopCapture(); void PlaceCapture();` and `RC::Unreal::UObject* CaptureWidget = nullptr;` (held through `FWeakObjectPtr` in `State` if the file already does so for widgets).

- [ ] **Step 1: `StartCapture`.** Return if `CaptureWidget` is live or `TargetPal` is null. Find class `/Game/Pal/Blueprint/UI/SceneCaptureWidget/WBP_PalMonsterInframeRender.WBP_PalMonsterInframeRender_C` (load it with `StaticLoadClass` if `StaticFindObject` misses). Create it with `WidgetBlueprintLibrary.Create`, owner `CurrentPlayerController`. Call `Initialize_FreeSize(X, Y)` with `GetViewportSize`. Call `AddToViewport(-10)`. Read `CaptureCamera`, then its `SceneCaptureComponent2D`. On that component call `ClearShowOnlyComponents`, `ShowOnlyActorComponents(TargetPal, false)`, and write `PrimitiveRenderMode = 2`. Copy the player camera's `FieldOfView` into `FOVAngle`. Log one line per failed lookup with `DP_LOG`.
- [ ] **Step 2: `PlaceCapture`.** From `GetActorBounds(true)`: distance as in step B (`clamp(maxExtent * 2.8, 350, 3500)`), side `CentredSideOffset(InspectorRightEdge(...), Distance, Fov)`, pose `OrbitView(Origin, Distance, Settings.CameraRotation, Side)`. Apply with `K2_SetWorldLocationAndRotation` on the capture component, `bSweep` false, `bTeleport` true. Call from `Tick()` while `CaptureWidget` is live.
- [ ] **Step 3: `StopCapture`.** Call `Finalize`, then `RemoveFromParent`, then null `CaptureWidget`. Call it from `OnClosed`, `CloseForUnload`, and wherever `UpdateTarget` changes `TargetPal`.
- [ ] **Step 4: Rewire Focus.** `EnablePalCamera` calls `StartCapture` and returns; it no longer switches the view target or edits the spring arm. `DisablePalCamera` calls `StopCapture`. `UpdatePalCameraRotation` needs no change: `PlaceCapture` reads the yaw each tick.
- [ ] **Step 5:** Build and run host tests. Expected: links; all pass.
- [ ] **Step 6:** Ask, install, in-game check, with a screenshot from the user:
  - Only the pal shows; the world behind is dark.
  - The pal is centred in the clear space; drag turns it; the lock holds it.
  - PalUI's window and corner column draw above the capture.
  - Closing the menu, toggling Focus off, and changing target each remove it.
  If the background is transparent, set `Image_Captured`'s brush resource to `RenderTarget` directly and recheck. If the capture set's lights or cubes show, hide them with `SetHiddenInGame(true)` on those components.
- [ ] **Step 7:** Commit the two files: "Show the pal cam through a capture of the pal alone".
