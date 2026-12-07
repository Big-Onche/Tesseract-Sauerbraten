# Unified GPU light storage (L02)

The Physical backend registers map lights, attached spotlights, animated and moving sources, the active sun or moon, runtime lights such as weapon flashes and explosions, and the sky environment. It reads map lights independently of the camera's Legacy light culling. The runtime list comes from the existing dynamic light manager, so its existing spawn-distance and lifetime rules still apply. The L01 placeholder continues to render the scene while L02 prepares the light data for future passes.

## GPU layout

The static and dynamic lists use two readonly `std430` arrays. Both store the same 96-byte record aligned to 16 bytes.

| Byte offset | GPU member | Contents |
| ---: | --- | --- |
| 0 | `vec4 positionRange` | World position and influence radius |
| 16 | `vec4 directionOuter` | Spot axis or direction toward the sun, plus the outer spot cosine |
| 32 | `vec4 colorIntensity` | Linear RGB channel weights and relative intensity |
| 48 | `vec4 shapeInner` | Emitter dimensions, solar angular radius in radians, and inner spot cosine |
| 64 | `vec4 orientation` | Local-to-world emitter quaternion |
| 80 | `uvec4 metadata` | Stable ID, light type, flags, and sky environment revision |

Sphere and disk use the radius in `shapeInner.x`. Rectangle uses full width and height in `xy`. Capsule uses radius and axial length in `xy`. An area emitter can also retain an attached spot cone. Legacy provides a single spot angle, so both cone cosines have the same value. The direction, dimensions, and influence radius remain independent.

The entity's base color and the engine's animation multiplier are stored separately. Runtime lights use their existing faded RGB weights. Sun intensity uses the existing directional scale and eclipse visibility. These values are relative renderer data for L03 calibration. A Legacy secondary lobe has its own record and an ID derived from its parent.

Sky records reference the engine's current sky cubemap through `LightStorage::environment`. The sky record also carries authored skybox tint and overbright settings, ambient tint in `directionOuter.xyz`, and sky yaw and spin in `shapeInner.zw`. An environment revision changes with the source faces, capture texture, or tracked atmosphere settings. The existing captured cubemap uses RGB5 or RGB565. Runtime edits refresh the descriptor immediately, while cubemap pixels still follow the engine's capture lifecycle. HDR sky radiance and capture refresh policy remain for the environment lighting milestone.

## Synchronization and profiling

Physical mode collects the map on its first scene frame. Light edits target the affected records, and add, delete, or static/dynamic membership changes rebuild the CPU list and compare the resulting slots. Animated map lights and runtime lights reuse staging storage each frame. IDs survive edits, light movement, array compaction, and backend switches within the map. GPU slot indices may change. In particular, transient lights follow the lifetime order of the existing dynamic list, so an insertion or deletion can shift later slots.

Changed slots are batched into contiguous subrange uploads. Both buffers retain capacity while active, grow geometrically up to the device's maximum SSBO block size, and are released on map unload, shader or context cleanup, or a switch to Legacy. An empty list exposes a zero logical count with a valid one-record allocation. Legacy does not allocate or upload Physical light buffers.

Enable `renderprofiler 1` or run `rtprofiler` for collection and upload-submission CPU timings and the GPU timestamp interval around changed-buffer submission. The GPU interval measures commands around the upload and depends on driver staging. `lightingstats` reports registered records, capacity, allocated bytes, changed records, submitted bytes, and last-frame CPU timings. It also reports cumulative static and dynamic upload totals for the current activation.

## L03 integration

The `physicallightstorage` GLSL block provides bounds-checked indexed access over static and dynamic records. A consuming pass supplies `physicalLightCounts` and binds the two buffers returned by `lightstorage()` to bindings 0 and 1 for that pass, restoring previous bindings afterward. L02 has no shader consumer of the buffers. The buffers contain no visibility results and share no bindings with other renderer passes during L02 uploads.

For an in-engine check, enable `lighting 1` and run `lightingstats` before and after moving the camera. In a steady scene the cumulative static total should stay flat. Move a single static point light without a secondary lobe in edit mode and check for a 96-byte static upload. Then test creation, removal, firing a weapon, editing sunlight and sky, and switching to `lighting 0`. Keep `glerr 1` and `rtreflections 1` enabled during the runtime check.
