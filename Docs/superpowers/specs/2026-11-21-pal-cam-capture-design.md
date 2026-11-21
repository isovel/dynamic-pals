# Pal cam: capture only the pal

## Intent

The Inspector's pal cam MUST show only the pal being edited, framed in the clear space right of the Inspector. Today the world camera shows everything, and the sideways step that should frame the pal does not take effect.

## Goals

- Show the live pal: swapped mesh, size, morphs and current pose.
- Frame it in the clear space right of the Inspector and corner column.
- Keep drag-to-turn and the rotation lock.
- Fix the sideways step for the world camera path.

## Non-goals

- Studio lighting, a backdrop scene, zoom or pitch.
- A PalUI row for live textures; the experiment builds its own widget.

## Anti-goals

- Anything that shows the stock pal in place of the swapped one.
- A new asset in `DynamicPals.pak`.

## Approaches

1. **Scene capture of the live pal (picked).** A capture component draws only the target pal into a render target. The image appears in the clear space. It shows exactly what is edited, in the world's lighting, at one extra pal draw a frame.
2. **The game's pal viewer stage.** `BP_PalMonsterCaptureSet` loads a pal by ID, so it shows the stock pal. Size and morph edits would need copying across.
3. **World camera with a post-process mask.** It needs a new material in the pak.

## Design

- **Shift fix, on `pal-core`.** `EnablePalCamera` writes the side step into `WalkCameraOffset` as well as `SocketOffset`. The shooter spring arm eases `SocketOffset` toward `WalkCameraOffset` each frame, which undid the step.
- **Branch.** `pal-cam-capture`, off `pal-core`, in `dynamic-pals`.
- **Display.** Create a `WBP_PalMonsterInframeRender`, call `Initialize_FreeSize` at the viewport's pixel size and add it to the viewport full-screen, below PalUI. This yields its render target, its alpha material and `Image_Captured`.
- **Capture.** Use the widget's `CaptureCamera`'s `SceneCaptureComponent2D`. Call `ClearShowOnlyComponents`, then `ShowOnlyActorComponents(TargetPal)`, and set `PrimitiveRenderMode` to the show-only list (2). Place the component each tick on an orbit around the pal: the current yaw, at the arm length from the pal's bounds, aimed at the bounds' centre, stepped sideways by `CentredSideOffset` so the pal sits in the clear space. Its `FOVAngle` matches the player camera's.
- **World view (my call, replacing a separate dark layer).** The player's camera stays as it is; no view target switch. The full-screen image hides the world: where the capture drew nothing it MUST be opaque dark. If the widget's material makes the background transparent, draw the render target straight into `Image_Captured` and let its alpha handling decide. The capture set's own mesh stays empty.
- **Teardown.** Closing the menu, unloading the world or a target change removes the widget and calls its `Finalize`.

## Left to the builder

- Capture every frame, or on the widget's own timer.
- The layer's darkness, and whether it fades.
- Whether the capture set's lights and cubes need hiding, since a show-only list can still pick up their light.
