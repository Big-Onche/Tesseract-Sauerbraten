# L28 PTGI spatial denoising

L28 applies the direct and Sky Lighting SVGF and à-trous passes to linear HDR path-traced diffuse GI. Spatial output is display-only. The progressive reference, path integrator, adaptive sampling, and native GI material response retain their existing signal paths.

## Passes and ownership

1. The trace writes unmodulated indirect lighting and accepted sample count to the existing raw RGBA32F target. When SVGF needs guides, an optional attachment stores eye depth, luminance, squared luminance and a signed one-frame count. The moments describe the current trace update's mean radiance, as in the direct and Sky Lighting reconstruction. The frame count's sign identifies the receiver's diffuse kernel class.
2. The existing PTGI temporal pass reads the previous radiance and receiver from its own ping-pong history. The only reprojection change is that `GIReproject` also returns its accepted texel so the moments use the same match. The existing radiance blend, rejection, sample cap and camera/scene invalidation are preserved. The optional SVGF attachment accumulates the two moments using a separate effective frame count, the existing dynamic-transport confidence factor and the `ptgitemporalframes` limit. A disocclusion starts from the current valid update. An invalid update adds no frame. If temporal and progressive accumulation are both off, the raw attachment provides the guide and single-frame statistics.
3. The shared variance shader uses `lightingLuminance`, `statisticalLuminance`, `sampleMoments`, and `momentVariance`. It uses the same weighted 5 × 5 short-history estimate and optional color seed as direct and sky. Longer histories use the stored moments. The shared `spatialGuidePixel`, `guideNormal`, `guideDepth`, and `spatialDepthCompatible` provide geometry weights. GI reads eye depth and kernel class from its own guide and reuses the native G-buffer normal at the existing GI representative texel. GI taps can include border texels inside the actual texture dimensions.
4. The shared `physicallightspatialshader` runs `gaussianVariance`, the existing jittered à-trous wavelet kernel, geometry and luminance weighting, radiance normalization by the sum of weights, and variance propagation by squared weights. Its texture targets use the same `SpatialBuffers::setup` allocator as direct and sky. GI owns one R32F variance seed and two alternating output targets. The variance pass writes the optional color seed directly into the first spatial target. Five draws use steps 1, 2, 4, 8 and 16. The sixth uses step 32. Geometry-only filtering skips the variance pass, variance targets and luminance weighting.
5. The selected signal goes through the existing GI upsampler when the trace grid is smaller than the view. Native material composition then applies the receiving diffuse response and `ptgiintensity` once. Materials encountered along the traced paths remain part of the transport. The spatial result is never used as a history input. There is no new radiance clamp, gain or attenuation.

## Controls

| Persistent variable | Range | Default | Effect |
| --- | --- | --- | --- |
| `gispatial` | 0–1 | 1 | Filters temporal gameplay GI, or single-update GI when both accumulation modes are off. |
| `gispatialiterations` | 1–6 | 5 | Number of à-trous draws in normal output. |
| `givariance` | 0–1 | 1 | Enables the variance-guided color seed, luminance weighting and variance propagation. |
| `ptgidebug` | 0–41 | 0 | Existing selector with new values 31–41. |
| `ptgitemporal` | 0–1 | 0 | Enables the existing reprojected GI history, taking precedence over stationary accumulation. |
| `ptgitemporalframes` | 1–128 | 128 | Existing temporal cap, also used to cap SVGF effective frames. |
| `ptgiaccumulate` | 0–1 | 1 | Existing stationary progressive accumulation when temporal mode is off. |
| `ptgiresolution` | 0.25–1.0 | 0.25 | Existing scale, rounded up separately on each axis. |

Spatial controls preserve the underlying radiance history. Re-enabling statistics after releasing their targets starts a fresh SVGF history. Stationary progressive and static-reference modes bypass spatial denoising. The existing `ptgitemporal` default means a fresh configuration with only `ptgi 1` still uses the progressive path.

## Manual validation

Run each line separately and capture at the same camera pose and exposure. Use a disposable session or record your current settings. Start at half resolution, one sample per update and four bounces.

```text
lighting 1; fullbright 0; ptgi 1; ptgiprofile 0; ptgivalidate 0; ptgistatic 0
ptgiresolution 0.5; ptgisamples 1; ptgibounces 4; ptgiintensity 1; giadaptive 0
eyeadaptation 0; exposure 1; tonemap 2; bloom 0
ptgitemporal 1; ptgitemporalframes 128; gispatial 1; givariance 1; gispatialiterations 5; gireset
```

### Raw, temporal and spatial

```text
ptgidebug 2
ptgidebug 3
ptgidebug 41
```

These are equivalent demodulated views of the raw update, temporal radiance and final spatial radiance. Use `ptgidebug 1; gispatial 0` and `ptgidebug 1; gispatial 1` for the same comparison with native receiver shading. Use `ptgidebug 0` for the full gameplay composite. To isolate single-update filtering, run `ptgitemporal 0; ptgiaccumulate 0; gispatial 1; ptgidebug 41`, then compare with `gispatial 0`. Restore `ptgitemporal 1` for motion tests.

```text
ptgidebug 1; gispatial 1; givariance 1
gispatialiterations 1
gispatialiterations 3
gispatialiterations 5
gispatialiterations 6
givariance 0
givariance 1
```

Compare the same framing at each setting, including the shape of the indirect contact lighting. Check `ptgireport` before and after the spatial switches. The last reset counter should stay fixed.

### Debug views

| Command | Display |
| --- | --- |
| `ptgidebug 0` | Normal HDR composition. |
| `ptgidebug 1` | GI alone with native receiver response. |
| `ptgidebug 2` | Demodulated raw trace. |
| `ptgidebug 3` | Demodulated temporal or progressive radiance. |
| `ptgidebug 11` | Existing accepted path sample count. |
| `ptgidebug 31` | Logarithmic SVGF variance before à-trous filtering. This explicitly requests the variance pass. |
| `ptgidebug 32` | Logarithmic first luminance moment. |
| `ptgidebug 33` | Logarithmic second luminance moment. |
| `ptgidebug 34` | Effective SVGF history in frames, logarithmic from zero to 128. |
| `ptgidebug 35`, `ptgidebug 36`, `ptgidebug 37` | Demodulated results through steps 1, 2 and 4, respectively. |
| `ptgidebug 38`, `ptgidebug 39`, `ptgidebug 40` | Demodulated results through steps 8, 16 and 32, respectively. |
| `ptgidebug 41` | Demodulated final spatial result at `gispatialiterations`. |

Use `gispatial 1` for modes 35–41. Each individual step view draws through the displayed iteration, independent of the normal iteration setting. On the trace grid, `ptgipixel <x> <y>` reports raw, accumulated and available spatial linear RGB for the same texel. It also reports available SVGF depth, moments and signed frame count. Modes 4–30 retain their previous meanings in [L26 PTGI diagnostics](l26-path-traced-gi.md#debug-commands).

### Stationary and moving camera

- **Justice.** Run `map justice`. Frame a sunlit floor or wall next to a shaded wall or ceiling. Hold the camera still and compare modes 2, 3, 41 and 1. Include one diffuse region that receives colored bounce, a textured surface and a sharp silhouette between the bright and dark sides.
- **Flagstone.** Run `map flagstone`. Frame a cave opening with lit rock, adjacent shaded rock and a dark recess. Walk sideways past a rock edge into the cave and retrace the same route with spatial enabled and disabled. Look for fewer speckles and less flickering while preserving the recess and the indirect falloff from the opening.
- **Disocclusion.** Repeat the edge crossing with `ptgidebug 34`. The newly exposed strip should start near one frame and fill in. Nearby regions that remain compatible should retain history. Check mode 1 for lit fringes on the dark side of foreground edges and trails after stopping.
- **Resolution.** Repeat at `ptgiresolution 1`, `ptgiresolution 0.5`, `ptgiresolution 0.25`, and `ptgiresolution 0.63`. For an odd-grid check, use a window whose render view is 1921 × 1081 at half scale and confirm 961 × 541 in `ptgireport`. Inspect the outer rows and columns as well as silhouettes. Capture at matching resolutions when comparing filter strength.

### Converged progressive reference

Choose a stationary scene with stable lighting and materials. Keep the camera, trace resolution, bounce depth, intensity, exposure and transport settings fixed in both runs. First capture `ptgitemporal 1; gispatial 1; givariance 1; gispatialiterations 5; ptgidebug 1` after the temporal history settles. Then run the following and wait for the nominal count to reach the target in `ptgireport`.

```text
ptgitemporal 0; ptgiaccumulate 1; giadaptive 0; gispatial 0
ptgitargetspp 2048; ptgidebug 1; gireset
```

If needed, raise `ptgitargetspp 4096` and let accumulation continue. Check actual sample counts with mode 11. Compare identical diffuse patches at several neighboring `ptgipixel` coordinates using the reference's accumulated RGB and the gameplay run's spatial RGB. A consistent reduction in patch averages indicates possible energy loss. Check bright legitimate bounce patches, gradients and hue on indirect-lit walls. Inspect the same textured surfaces in modes 0 and 1 for lost detail or softened contact lighting. Inspect opposite sides of thin walls and depth edges for stray color or illumination. To distinguish upsampling artifacts from the denoiser, repeat an affected region at `ptgiresolution 1`.

## Profiler and VRAM

Use `renderprofiler 1; renderprofilerhistory 120; ptgidebug 0`, then `rtprofiler` after several frames. Compare the same camera and settings with `gispatial 0` and `gispatial 1`.

- **GI path tracing**, **GI temporal reconstruction**, **GI SVGF variance**, **GI a-trous step 1/2/4/8/16/32**, **GI geometry-guided upsampling**, and **GI native material composition** time their own draws. Full-resolution GI skips the upsample draw.
- **GI spatial filtering (sum)** sums the measured à-trous draws. **GI reconstruction (sum)** sums temporal, variance, à-trous and upsampling time. Both are calculated from the existing timestamps. Use either the aggregate or its components when totaling costs. The final HDR add is part of the existing deferred composition.
- With temporal and guided spatial enabled, added texture storage is 92 bytes per trace texel. This includes raw and two temporal SVGF textures at 16 bytes each, the 4-byte variance seed and two spatial targets at 20 bytes each. Added storage is 80 bytes per texel with geometry-only temporal filtering, 60 for guided single-update filtering, and 48 for geometry-only single-update filtering.

| Scale at a 1920 × 1080 view | Trace dimensions | Added temporal and guided spatial storage |
| --- | --- | ---: |
| Full | 1920 × 1080 | 181.9 MiB |
| Half | 960 × 540 | 45.5 MiB |
| Quarter | 480 × 270 | 11.4 MiB |

`ptgireport` includes the allocated GI texture payload. Its total also includes existing GI allocations. Driver overhead is separate. The moment debug views use the existing optional RGBA32F diagnostic target at 16 bytes per trace texel when active.

## Changed files and verification status

- `src_sauerract/renderer/lighting/gi/gi.cpp` manages PTGI reconstruction, resources, debug routing and reporting.
- `sauerract/config/glsl/lighting/gi/render.cfg`, `temporal.cfg`, and `debug.cfg` supply the current moments, reprojected statistics and on-demand moment visualizations.
- `sauerract/config/glsl/lighting/variance.cfg` and `spatial.cfg` apply the shared filters to the PTGI guide layout. `src_sauerract/renderer/lighting/temporal.cpp` and `lighting.h` expose the existing shared ping-pong allocator and guide parameters.
- `src_sauerract/renderer/profiler.cpp` and `profiler.h` add the pass labels and timestamp aggregates.

Source integration is complete. Compilation, shader linking on Kepler, image quality, energy preservation, performance and actual allocation costs need manual validation. The shared guide distinguishes depth, normals and diffuse kernel class. Coplanar receivers with similar normals and the same kernel can still share samples. The native material textures remain resolved at composition. Narrow details with sparse reduced-resolution coverage remain subject to the existing upsampler.
