# L18 Candela spatial denoising

L18 reconstructs independent direct and sky diffuse signals at native resolution. Raw sampling feeds temporal reprojection and L17 moments. The short-history variance pass then prepares separate spatial inputs. Each à-trous pass reads its signal and variance from the previous pass. Opaque HDR composition applies the current pixel's material to the reconstructed diffuse signal and adds the current direct specular and the existing reflection contribution. Direct delta lights use the existing current-frame evaluation, including their visibility.

## Candela reference

Paths are relative to the cloned `candela/Source/Core` directory. Candela includes its license in `candela/LICENSE`.

| File and function | Behavior carried into L18 |
|---|---|
| `Shaders/Temporal.glsl`, diffuse branch of `main` | Linear RGB history, luminance moments `(L, L²)`, and effective frames drive the variance pass. Sauerract keeps the existing L16 reprojection and L17 moment updates. |
| `Shaders/Include/Utility.glsl`, `Luminance` | Luminance is the RGB dot product with `(0.2125, 0.7154, 0.0721)`. The diffuse signal stays in linear HDR through filtering and composition. |
| `Shaders/SpatialVariance.glsl`, `main` and `LinearizeDepth`, and `Shaders/Include/SpatialUtility.glsl`, `DEPTH_EXPONENT` and `NORMAL_EXPONENT` | Through frame 8, the center has weight 1 and the interior 5×5 neighbors use `exp(-384 × abs(depth difference)) × max(N·Ntap, 0)^24 × exp(-abs(luma difference) / 30)`. The normalized weights apply to RGB and both moments. The declared wavelet coefficient is unused in Candela's variance pass. Short-history variance is multiplied by 5. Longer histories supply temporal moments and their RGB passes through the seed stage. Both branches scale variance by `8 / max(frames, 1)`. |
| `Shaders/SpatialFilter.glsl`, `GaussianVariance`, `hash2`, `LinearizeDepth` and the diffuse section of `main` | The separable variance Gaussian uses center `0.60283` and neighbors `0.198585` on each axis. The à-trous loop uses the center at weight 1 and a radius-one kernel. The source declares coefficients `[1, 2/3, 1/6]`. The active taps use `[1, 2/3]` per axis, giving `2/3` on axes and `4/9` on diagonals. The offset is `(x,y) × step + trunc(hash × sqrt(step))`, with Candela's signed hash and a shared per-pixel jitter for the eight neighbors. |
| `Shaders/SpatialFilter.glsl`, diffuse weights and normalization | The depth gate uses `clamp(derivative × 6.5, 0.00175, 0.0175)`. Accepted taps use `max(N·Ntap, 0)^16` and `exp(-abs(luma difference) / (phiL + 1e-7))`. The default strictness of 0.2 gives `phiL = 5 × sqrt(max(0, GaussianVariance + 1e-8))`. RGB is divided by the sum of weights. The propagated variance is `sum(variance × weight²) / sum(weight)²`. |
| `Pipeline.cpp`, the SVGF and Atrous passes, `SetCommonUniforms`, and `IndirectTemporal` / `PreviousIndirectTemporal` | Defaults are five passes at steps 1, 2, 4, 8 and 16. The reference table also contains 32, available as Sauerract's optional sixth pass. Temporal reads the previous temporal target. The variance and spatial targets only feed current-frame composition in L18. |
| `Shaders/ColorPass.glsl`, indirect diffuse composition | Candela uses linear diffuse RGB and applies albedo in composition. Sauerract uses its existing diffuse modulation and lighting scale. |

### Adaptations

- Guides use Sauerract's current eye depth and G-buffer normals at the same native-resolution pixel. The shader projects eye depth into Candela's window-depth convention. It uses both axes of the absolute screen-space derivative to correct Candela's duplicated X derivative and adds an eye-depth separation cap of `max(0.25, 2% of center depth)` in both spatial stages. This cap limits mixing between distant surfaces where Candela's depth compresses. No previous-camera transform or absolute world position participates in either spatial gate.
- The depth and normal guides follow the existing L17 receiver layout. The filter rejects invalid receiver samples and mismatched diffuse kernels. Mixed MSAA receivers keep their existing raw shading path. The current G-buffer normal includes normal-map detail. Candela's separate low-frequency normal guide has no equivalent required by this port.
- RGB is linear FP32 and alpha keeps Sauerract's signed frame count and kernel marker. Candela's diffuse alpha carries AO, which this pipeline does not reconstruct. Specular, AO, volumetrics and upscaling are outside this pass.
- The Gaussian clamps edge fetches to the image. Offset jitter uses elapsed engine time and explicit consecutive hash seeds to avoid relying on the evaluation order of Candela's side-effecting expression. The native-resolution pixel spacing gives a smaller screen-space footprint than Candela's half-resolution pass at equal iteration counts.
- L17 floors negative moment roundoff to zero and limits only statistical luminance for FP32 safety. RGB stays in its original HDR range. Spatial-only reconstruction uses the current sample and a history length of one. Active spatial streams advance the sampling sequence unless a frame is pinned explicitly.

## Console controls

| Variable | Default | Values |
|---|---:|---|
| `lightingspatial` | 1 | Persistent. `0` direct spatial off, `1` on. |
| `skylightingspatial` | 1 | Persistent. `0` sky spatial off, `1` on. |
| `lightingspatialiterations` | 5 | Persistent. 1–6 direct passes. |
| `skylightingspatialiterations` | 5 | Persistent. 1–6 sky passes. |
| `lightingspatialdebug` | 0 | `0` composition, `1` pre-spatial RGB, `2` post-spatial RGB, `3` input variance, `4` filtered variance. |
| `lightingspatialsignal` | 0 | `0` direct, `1` sky. |

There are no new console commands beyond these variables. `lightingvariance` keeps its L17 mask for statistics requested independently of L18. An active spatial filter requests its own variance even when that mask is 0. Switching a spatial filter off skips its seed output and all its à-trous draws. A statistics pass can still run for the other stream or L17 diagnostics.

| View | Direct | Sky |
|---|---|---|
| Pre-spatial RGB | `lightingspatialsignal 0; lightingspatialdebug 1` | `lightingspatialsignal 1; lightingspatialdebug 1` |
| Post-spatial RGB | `lightingspatialsignal 0; lightingspatialdebug 2` | `lightingspatialsignal 1; lightingspatialdebug 2` |
| Input variance | `lightingspatialsignal 0; lightingspatialdebug 3` | `lightingspatialsignal 1; lightingspatialdebug 3` |
| Filtered variance | `lightingspatialsignal 0; lightingspatialdebug 4` | `lightingspatialsignal 1; lightingspatialdebug 4` |

The debug shader loads when requested. Pre-spatial RGB is the input to the whole spatial stage, before the short-history RGB seed. Input variance is measured after the L17 variance estimator and before the first à-trous pass. Both variance views use the same logarithmic color scale. Post-spatial RGB falls back to the input when filtering is bypassed. Filtered variance and missing receivers display black when unavailable. Enter `lightingspatialdebug 0` to return to composition.

## Manual validation

Start with this setup and wait for Physical lighting and TinyBVH to become active. Use an extended sun or area emitter, a matte surface with fine albedo and normal detail, and an HDR sky with a small opening to the scene.

```text
lighting 1
lightingdebug 0
lightingtemporaldebug 0
lightingvariancedebug 0
lightingspatialdebug 0
lightingsamplingdebug 0
lightingskydebug 0
lightingtemporalvalidation 1
lightingsky 1
lightingskyvisibility 1
lightingskymask 3
lightingsamplingframe -1
lightinganimatesamples 1
lightingsamples 1
lightingskysamples 1
lightingspatialiterations 5
skylightingspatialiterations 5
```

| Comparison | Commands |
|---|---|
| Raw | `lightingtemporal 0; skylightingtemporal 0; lightingspatial 0; skylightingspatial 0` |
| Temporal only | `lightingtemporal 1; skylightingtemporal 1; lightingspatial 0; skylightingspatial 0` |
| Spatial only | `lightingtemporal 0; skylightingtemporal 0; lightingspatial 1; skylightingspatial 1` |
| Combined | `lightingtemporal 1; skylightingtemporal 1; lightingspatial 1; skylightingspatial 1` |
| Direct spatial on / off | `lightingspatial 1` / `lightingspatial 0` |
| Sky spatial on / off | `skylightingspatial 1` / `skylightingspatial 0` |

1. **Stationary.** Compare all four modes from the same camera. For temporal modes, inspect the first few frames and again after at least 64 rendered frames at the default history caps. Compare modes 1 and 2 for residual noise and modes 3 and 4 for variance reduction. Check that the stable penumbra retains its width and profile.
2. **Moving and disoccluded.** Repeat the same strafe and turn along a wall edge, then stop. Compare the newly revealed surface and look for shimmer, streaks and edge leaks. Repeat at a distant part of the map and with MSAA enabled. Look for raw noise localized to mixed MSAA pixels and for wider changes on otherwise homogeneous surfaces.
3. **Geometry and direct lighting.** Place a thin post near a matte receiver, use a second raised occluder to create a wider penumbra, and put a thin divider between a bright and dark surface. Check contact hardness, shadow growth with distance, and both sides of the divider. Move a dynamic area light or occluder, then repeat with a delta point or spot light. Check textured and glossy areas with the debug views off to verify detail in both the final material and specular response.
4. **Sky through openings.** Turn direct lights off in the test scene and observe a dim room lit by the HDR sky through a narrow opening. Compare the sky-only settings and the sky debug views while stationary and while uncovering the opening. Check nearby sealed surfaces for leaks and inspect whether visible high-energy contributions persist. Use `skylightingspatialiterations 1`, `3`, `5` and `6` over the same path. Repeat with `lightingspatialiterations 1`, `3`, `5` and `6` in the direct scene while holding sky iterations fixed.
5. **Material and energy.** Use `eyeadaptation 0` and hold the camera, exposure, light intensities and display settings fixed. For reference, choose Raw above and set `lightingsamples 64; lightingskysamples 64`. Average multiple raw frames for sparse sky visibility. Compare with the low-sample modes using the same fixed pixel regions in linear HDR if capture is available, and inspect the same albedo and normal-map details in the composited view. Measure interiors, penumbrae, and sky near the opening separately. Evaluate mean energy as well as noise. A tonemapped screenshot is suitable for visual comparison but cannot establish equality of linear radiance.

## GPU profiling and VRAM

Use `lightingspatialdebug 0; lightingvariancedebug 0; lightingtemporaldebug 0; renderprofiler 1; renderprofilerhistory 120`. Wait 120 recorded frames after each setting change, then run `rtprofiler`. Compare the `Direct lighting spatial (step 1)` through `(step 16)` and `Sky lighting spatial (step 1)` through `(step 16)` rows independently. Step 32 appears at six iterations. The seed draw is part of `Physical lighting variance estimation`. Related rows include `Physical lighting trace + shading`, `Physical lighting temporal reconstruction` and `Physical lighting composition`. For a variance-disabled baseline with the spatial switches off, set `lightingvariance 0`. Restore `lightingvariance 3` to compare with the L17 default.

The additional spatial targets cost 40 bytes per native-resolution pixel per active signal. Each signal has two RGBA32F radiance targets and two R32F variance targets. The same targets serve as seed and filter storage. This estimate excludes driver overhead and the existing capture, temporal, and L17 variance targets. If L17 statistics were disabled, enabling spatial additionally activates up to 20 bytes per pixel per newly tracked signal for the existing moment ping-pong and variance channel.

| Render resolution | One active signal | Both active |
|---|---:|---:|
| 1920 × 1080 | ~79 MiB | ~158 MiB |
| 2560 × 1440 | ~141 MiB | ~281 MiB |
| 3840 × 2160 | ~316 MiB | ~633 MiB |

## Limitations and validation status

Candela's luminance-dependent weights are locally normalized. Constant radiance survives the filter, while heterogeneous regions and isolated bright samples can shift regional mean energy. Short-history reconstruction can soften penumbrae, and the extra eye-depth cap can reduce filtering on grazing surfaces. Sparse sky samples with no local hits can remain dark until a valid contribution arrives. The allocation cost can be significant at high resolutions. The path uses the existing OpenGL 4.3 physical renderer and L17 limits on draw buffers and texture units, with raster passes and no added TinyBVH work. Driver behavior, Kepler compatibility, actual VRAM, image quality and timings require runtime validation.

Implementation was reviewed in source only. Compilation, shader linking, launch, runtime tests and benchmarking are pending manual validation.
