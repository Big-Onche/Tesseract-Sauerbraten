# L15 Physical lighting temporal accumulation

The Physical opaque pass captures separate linear RGB signals for direct and sky radiance. Direct includes diffuse and source specular from the sun, point, spot, area and dynamic emitters. Sky includes HDR environment diffuse and its ray-traced visibility. The same fullscreen reconstruction updates each enabled history using its own frame count. Final composition adds current reflections and emissive lighting and applies fog and HDR scaling after reconstruction. The L14 blue-noise and hash sequences advance for each temporally enabled signal. The per-frame sample and ray budgets stay at their configured values.

History validity resets on map and backend changes, G-buffer rebuilds, render-size and incompatible layout changes, camera cuts and teleports, and lighting settings or resource changes that invalidate the affected signal. The camera-cut hooks cover the active or followed player's teleports, respawns and follow changes, camera mode changes, and editor and spectator position jumps. A displacement greater than 64 Cube units in one frame also resets both histories. Debug views that replace production shading interrupt accumulation.

## Candela reference

| Source under `candela/Source/Core/` | Adaptation |
|---|---|
| `Shaders/Temporal.glsl`, diffuse branch of `main`, `WorldPosFromDepth`, and `PrevWorldPosFromDepth` | Reconstruct the receiver and compare it with the previous depth at the projected position. Retain the three motion-dependent world-distance thresholds after conversion to Cube units. Read the closest history count, sample the previous radiance bilinearly, and use the diffuse blend `mix(current, history, 1 - 1 / frames)`. |
| `Shaders/MotionVectors.glsl`, `WorldPosFromDepth`, `Reprojection`, and the surface branch of `main` | Project the current receiver with the previous view-projection matrix. The resulting UV is equivalent to Candela's current UV plus motion vector. Compute it inside reconstruction using the shared world-position and projection functions from the reflection backend. |
| `Shaders/Include/Utility.glsl`, `IsInScreenspaceBiased` | Require an in-bounds projection. Use the viewport boundary and clamp the bilinear footprint to valid native-resolution texels, which keeps the outer pixels eligible. |
| `Pipeline.cpp`, `GBuffers`, `MotionVectors`, `TemporalBuffersIndirect`, and the motion and temporal draws | Keep frame parity and publish the new history after the sampling draw. Reuse the current G-buffer and store only previous linear receiver depth. Direct and sky have separate radiance pairs and validity bits. |

Candela caps the previous count at 128 before adding one. L15 caps the resulting frame count at the configured limit, so 32 and 64 frames are the actual blend denominators. Before the cap, reprojections that land on the same texel produce an arithmetic mean. At the cap, the history becomes an exponential moving average with weight `1 / limit` for the current frame. The count is stored exactly in the alpha channel of each RGBA32F history. RGB uses the range of the raw FP32 buffers.

Cube uses pixel-space reconstruction and negative linear eye depth. L15 retains the projection jitter in the previous matrix to address the previous G-buffer at its original sample location. It rejects positions behind the previous camera, out-of-range clip depth, empty receivers, and incompatible previous depth. The depth test also caps Candela's tolerance to the larger of one Cube unit or 2% of projected eye depth. Compatible bilinear taps are renormalized so an empty or rejected neighbor cannot darken the result. Depth and screen coverage provide the validity checks. The visible skybox is shaded separately from sky lighting on opaque surfaces.

The port uses Candela's linear RGB blend on both signals. It omits the optional diffuse clipping, luminance moments, diffuse alpha weighting, and specular and volumetric reconstruction branches. Source specular uses the direct signal's blend. Existing reflection reconstruction retains its own history and algorithm.

Production capture uses the fused shader's RGB direct accumulator. The separate diffuse and source-specular accumulators are used by the raw debug views. With resolved MSAA, production capture keeps the fused shader's pixel-frequency sample loop and writes two single-sample targets. Samples with matching receivers contribute to the averaged raw radiance. Mixed depth, normals or materials resolve through the current per-sample shading and skip reconstruction. For eligible pixels, the resolved compositor uses sample zero's material, depth and fog input. Preserved MSAA retains per-sample raw targets and uses one history per pixel where the sample receivers agree.

## Console controls

| Persistent variable | Default | Range |
|---|---:|---|
| `lightingtemporal` | 1 | 0 or 1 |
| `skylightingtemporal` | 1 | 0 or 1 |
| `lightingtemporalframes` | 32 | 1–255 |
| `skylightingtemporalframes` | 64 | 1–255 |

Use `lighting 1` for Physical lighting. Each enable command is independent.

| Signal | Enable | Disable |
|---|---|---|
| Direct | `lightingtemporal 1` | `lightingtemporal 0` |
| Sky | `skylightingtemporal 1` | `skylightingtemporal 0` |

A disabled signal uses its raw lighting in the next frame and skips its history reads and writes. With both off and diagnostics disabled, the opaque pass uses the fused raw path. Existing `lightingdebug 1`, `2`, and `3` show the raw direct, sky, and combined lighting signals for diagnostics. Set `lightingdebug 0` for the normal composed view.

## Manual validation

### Stationary convergence

Use a map with a visible penumbra from an extended emitter and an HDR sky with static occluders. Use `lighting 1`, `lightingsky 1`, `lightingskyvisibility 1`, `lightingsamples 1`, `lightingskysamples 1`, `lightinganimatesamples 0`, `lightingsamplingframe -1`, and `lightingdebug 0`. Set `gscale 100`, `tqaa 0`, `smaa 0`, `fxaa 0`, and `eyeadaptation 0` to isolate the lighting result. Start at `msaa 0` and apply the graphics change if prompted. Turn any source-specific diagnostics off and let the Physical shaders and RT scene finish preparing.

Hold one view and toggle the signal off and on to reset it. Capture consecutive rendered frames with both caps at their defaults, then repeat with direct enabled alone and sky enabled alone. Count from the first frame that runs the temporal pass. The sky's first history can start after the sky resource becomes available.

| Valid frames at a stationary pixel | Expected appearance |
|---:|---|
| 1 | Raw one-sample lighting. The next frame can reuse it. |
| 8 | Less grain in the penumbra and sky-lit shadows. Rare bright samples may still stand out. |
| 32 | Direct reaches its default cap. Sky continues to average new frames. |
| 64 | Sky reaches its default cap. Both signals retain some variance with fixed-length exponential blending. |

### Slow and fast camera movement

Warm both histories. Strafe with a fixed heading, then rotate in place slowly. Previously visible walls and floors should retain much of their stability. Repeat with a quick strafe and a snap turn. Newly visible pixels should use current lighting and converge as the view settles. Teleport, switch the followed player, resize the window, change maps, and toggle `lighting 0` and `lighting 1`. Each should restart the lighting histories. Repeat with MSAA enabled and with TQAA enabled to check sample edges and projection jitter separately.

### Moving players and changing lights

Keep the camera stationary while a player crosses a lit wall and its shadow. Move or fire a dynamic light through the same view. Expect some trailing shading or shadows as old lighting decays. Change an authored light's color or transform, adjust the sun, then change the sky intensity or reload its source with `lightingskyreload`. Discrete edits should reset the affected history. With both enabled, also toggle each temporal control individually and check that the other keeps accumulating.

### High-sample raw reference

At the same settled view, capture at least 64 frames with both histories enabled and both sample settings at 1. Then use `lightingtemporal 0`, `skylightingtemporal 0`, `lightingsamples 64`, and `lightingskysamples 64`. Keep the camera, exposure, emitter and sky settings fixed. Compare average linear HDR RGB over a matte lit region and a penumbra or sky-occluded region. For rare bright samples, repeat the raw capture with several `lightingseed` values and compare their average. The estimates should agree within sampling error on static surfaces. A persistent shift in average brightness or color warrants investigation. Restore the original AA, exposure, and sampling settings after comparing.

## GPU cost and limitations

Use `renderprofiler 1` and `rtprofiler` for **Physical lighting trace + shading**, **Physical lighting temporal reconstruction**, and **Physical lighting composition**. The first entry includes ray queries, BRDF evaluation, and writes to the two raw radiance targets. With both histories off, **Physical opaque lighting** measures tracing, shading, and composition in the fused draw. Compare timings at the same view, render size, MSAA mode and lighting sample counts. Set `lightingsamplingframe 0` for this timing comparison to hold ray directions constant across toggles. Restore `lightingsamplingframe -1` for convergence.

Each enabled radiance history uses two RGBA32F textures for 32 bytes per pixel. The shared R32F depth pair adds 8 bytes per pixel. Production capture stores the six linear RGB channels in RGBA32F and RG32F targets. They add 24 bytes per pixel for single-sample and resolved MSAA, or 24 bytes per sample for preserved MSAA. These estimates exclude driver padding and existing render targets.

| Active histories | No MSAA or resolved MSAA at 1080p | No MSAA or resolved MSAA at 4K | Preserved 4× MSAA at 1080p |
|---|---:|---:|---:|
| Direct and sky | 190 MiB | 759 MiB | 332 MiB |
| One signal | 127 MiB | 506 MiB | 269 MiB |

Fast disocclusions, thin or steep geometry, moving receivers and shadow casters, rapidly changing lights, spinning environments, and view-dependent source highlights can reduce reuse or leave trails. Mixed MSAA samples stay noisy. On memory-constrained GPUs, the extra targets and bandwidth can make the temporal path more expensive than the raw pass, especially with MSAA. The code targets the existing Physical OpenGL 4.3 path and falls back to raw lighting if temporal resources cannot be allocated. Compilation, runtime behavior, Kepler compatibility, visual convergence, and GPU costs remain unverified.
