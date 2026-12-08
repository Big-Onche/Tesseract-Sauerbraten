# L15 Physical lighting temporal accumulation

The Physical opaque pass captures independent, demodulated HDR diffuse lighting for sampled direct emitters and the sky. The same fullscreen reconstruction updates each enabled history using its own frame count. Final composition reads the current native-resolution G-buffer, restores the diffuse material response, and adds current delta-light shading, source specular, reflections and emissive lighting before fog and HDR output. The L14 blue-noise and hash sequences advance for each temporally enabled signal. Per-source sample limits stay at their configured values.

## Texture sharpness

The original capture passed the result of `physicalDiffuseBRDF` to both histories. That function already multiplies by `diffuseAlbedo` and both Fresnel transmission factors. Direct capture also included the GGX source highlight. Reprojection sampled and blended those shaded texels, so fractional motion could average neighboring albedo texels and reintroduce older view-dependent highlights. Composition consumed the reconstructed result directly and could no longer restore current texture detail.

`physicalDiffuseKernel` evaluates one RGB lighting signal per source group. It selects the Lambert kernel for the existing zero-F0 Legacy branch and includes `1 - SchlickWeight(NdotL)` for the Fresnel branch. A one-bit kernel tag keeps histories of these two estimators from mixing. The signal carries the normal-dependent cosine, sampling PDF and visibility weights. `physicalModulateDiffuse` applies the current diffuse albedo, metallic energy partition and remaining Fresnel factors. The factorization preserves the existing BRDF without dividing by albedo or multiplying it twice. Source specular retains current-frame roughness, Fresnel and normals and uses the same visibility result as direct diffuse. Delta-light shading uses the existing BRDF in the current-frame path.

Shading normals still steer light sampling and the cosine response. Their effect on diffuse illumination can soften under the existing reprojection footprint, especially at grazing angles. Current material color, view Fresnel and source specular are evaluated at native resolution. The demodulated diffuse terms are the inputs for any later filtering or upsampling.

History validity resets on map and backend changes, G-buffer rebuilds, render-size and incompatible layout changes, camera cuts and teleports, and lighting settings or resource changes that invalidate the affected signal. The camera-cut hooks cover the active or followed player's teleports, respawns and follow changes, camera mode changes, and editor and spectator position jumps. A displacement greater than 64 Cube units in one frame also resets both histories. Debug views that replace production shading interrupt accumulation.

## Candela reference

| Source under `candela/Source/Core/` | Adaptation |
|---|---|
| `Shaders/Temporal.glsl`, diffuse branch of `main`, `WorldPosFromDepth`, and `PrevWorldPosFromDepth` | Reconstruct the receiver and compare it with the previous depth at the projected position. Retain the three motion-dependent world-distance thresholds after conversion to Cube units. Read the closest history count, sample the previous radiance bilinearly, and use the diffuse blend `mix(current, history, 1 - 1 / frames)`. |
| `Shaders/DiffuseTrace.glsl`, `main`, and `Shaders/ColorPass.glsl`, diffuse indirect branch of `main` | Candela traces from the receiver normal, stores lighting separately, and applies receiver albedo and diffuse Fresnel in the color pass. Albedo sampled in `DiffuseTrace.glsl` at a ray hit belongs to the bounce surface. Cube uses the same separation for its direct and sky estimators while retaining its two-sided diffuse Fresnel formula. |
| `Shaders/MotionVectors.glsl`, `WorldPosFromDepth`, `Reprojection`, and the surface branch of `main` | Project the current receiver with the previous view-projection matrix. The resulting UV is equivalent to Candela's current UV plus motion vector. Compute it inside reconstruction using the shared world-position and projection functions from the reflection backend. |
| `Shaders/Include/Utility.glsl`, `IsInScreenspaceBiased` | Require an in-bounds projection. Use the viewport boundary and clamp the bilinear footprint to valid native-resolution texels, which keeps the outer pixels eligible. |
| `Pipeline.cpp`, `GBuffers`, `MotionVectors`, `TemporalBuffersIndirect`, and the motion and temporal draws | Keep frame parity and publish the new history after the sampling draw. Reuse the current G-buffer and store only previous linear receiver depth. Direct and sky have separate radiance pairs and validity bits. |

Candela caps the previous count at 128 before adding one. L15 caps the resulting frame count at the configured limit, so 32 and 64 frames are the actual blend denominators. Before the cap, reprojections that land on the same texel produce an arithmetic mean. At the cap, the history becomes an exponential moving average with weight `1 / limit` for the current frame. The magnitude of history alpha stores the exact count and its sign identifies the angular estimator. RGB uses the range of the raw FP32 buffers.

Cube uses pixel-space reconstruction and negative linear eye depth. L15 retains the projection jitter in the previous matrix to address the previous G-buffer at its original sample location. It rejects positions behind the previous camera, out-of-range clip depth, empty receivers, and incompatible previous depth. The depth test also caps Candela's tolerance to the larger of one Cube unit or 2% of projected eye depth. Compatible bilinear taps are renormalized so an empty or rejected neighbor cannot darken the result. Depth and screen coverage provide the validity checks. The visible skybox is shaded separately from sky lighting on opaque surfaces.

The port uses Candela's linear RGB blend on both diffuse signals. It omits the optional diffuse clipping, luminance moments, diffuse alpha weighting, and specular and volumetric reconstruction branches. Existing reflection reconstruction retains its own history and algorithm.

Production capture writes one diffuse RGB value for direct lighting, one for sky, and current-frame direct shading. The selected angular kernel avoids computing and storing two diffuse responses per sample. With resolved MSAA, capture keeps the fused shader's pixel-frequency sample loop and writes single-sample targets. Samples with matching receivers contribute to the averaged lighting. Mixed depth, normals or materials resolve through current per-sample shading and skip reconstruction. For eligible pixels, the resolved compositor uses sample zero's material, depth and fog input. Preserved MSAA retains per-sample raw targets and uses one history per pixel where the sample receivers and kernels agree.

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

### Stationary and moving texture sharpness

Choose a wall with sharp colored texture detail, a near-black texel region and a separate normal-mapped surface. Use `lighting 1`, `lightingdebug 0`, `gscale 100`, `tqaa 0`, `smaa 0`, `fxaa 0`, `eyeadaptation 0`, `lightingsamples 1`, `lightingskysamples 1`, and `lightingsamplingframe 0`. Keep the camera and exposure fixed for the initial comparison. Use `lightingtemporal 0` and `skylightingtemporal 0` for the raw baseline. Then compare direct only (`lightingtemporal 1`, `skylightingtemporal 0`), sky only (`lightingtemporal 0`, `skylightingtemporal 1`), and both enabled. Repeat each case while strafing parallel to the wall and rotating across it at the same speed. Compare corresponding views during motion and immediately after stopping. Fine color edges should remain tied to the current texture without a sharpening delay. Check that near-black diffuse texels stay dark and glossy highlights track the current view.

Use `lightingsamplingframe -1` for the convergence check and compare averaged lighting against the high-sample raw reference below. Check a material with zero Legacy specular and another with a visible roughness or specular pattern to exercise both diffuse terms.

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

Use `renderprofiler 1` and `rtprofiler` for **Physical lighting trace + shading**, **Physical lighting temporal reconstruction**, and **Physical lighting composition**. The first entry includes ray queries, BRDF evaluation, and writes to the capture targets. With both histories off, **Physical opaque lighting** measures tracing, shading, and composition in the fused draw. Compare timings at the same view, render size, MSAA mode and lighting sample counts. Set `lightingsamplingframe 0` for this timing comparison to hold ray directions constant across toggles. Restore `lightingsamplingframe -1` for convergence.

Each enabled diffuse history uses two RGBA32F textures for 32 bytes per pixel. A shared pair of R32F receiver-depth textures adds 8 bytes per pixel. The two demodulated RGB values, current direct RGB and kernel tag use two RGBA32F targets and one RG32F target. Capture adds 40 bytes per pixel for single-sample and resolved MSAA, or 40 bytes per sample for preserved MSAA. These estimates exclude driver padding and existing render targets. Unfiltered source highlights may remain noisy.

| Active histories | No MSAA or resolved MSAA at 1080p | No MSAA or resolved MSAA at 4K | Preserved 4× MSAA at 1080p |
|---|---:|---:|---:|
| Direct and sky | 221 MiB | 886 MiB | 459 MiB |
| One signal | 158 MiB | 633 MiB | 396 MiB |

Fast disocclusions, thin or steep geometry, moving receivers and shadow casters, rapidly changing lights, spinning environments, and view-dependent source highlights can reduce reuse or leave trails. Mixed MSAA samples stay noisy. On memory-constrained GPUs, the extra targets and bandwidth can make the temporal path more expensive than the raw pass, especially with MSAA. The code targets the existing Physical OpenGL 4.3 path and falls back to raw lighting if temporal resources cannot be allocated. Compilation, runtime behavior, Kepler compatibility, visual convergence, and GPU costs remain unverified.
