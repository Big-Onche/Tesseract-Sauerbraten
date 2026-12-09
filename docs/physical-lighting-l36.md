# L36 GPU multibounce GI lightmaps

## Transport and ownership

The baker uses the L34 chart and texel layout. `lightmapreceiver` reconstructs world position, its numerical error bound, geometric normal, and interpolated shading normal from the valid texel's barycentrics. The trace adapter offsets the origin with `physicalOffsetOrigin` and seeds `GISequence` with the texel identity and persistent attempt index. Each estimate begins at a unit Lambertian receiver. The shading hemisphere defines the cosine proposal and the geometric hemisphere clips it.

- `GISampleReceiver` calls `GICosineDirection`, `GICosinePdf`, and `GIIntegrate`. `GIQuery` and `GIHitMaterial` use the existing TinyBVH traversal and `ReconstructSurface`. The default `rtbvhlayout 1` selects CWBVH.
- `GIDirect` and `GISampleAnalytic` evaluate sunlight and the camera-independent static light table, including point, spot, sphere, disk and rectangle emitters. `GISampleSky`, `GIEnvironmentDirection`, `GIEnvironmentPdf`, `GISampleEmitter`, `GIEmitterHitPdf`, and `GIPowerHeuristic` retain the shared environment and emissive proposals and their MIS weights. `GIDiffuseWeight` and `GIRouletteProbability` retain the shared diffuse throughput and compensated roulette. Roulette can begin after evaluating the third secondary vertex.
- `GI_INDIRECT` excludes an initial sky miss. Analytic light sampling begins on the first secondary surface. Reflected sky and analytic illumination therefore enter GI from that surface onward. PTGI owns incident emission from true emissive geometry, so the bake likewise includes first-segment emissive hits and the paired receiver emissive proposal. Analytic-emitter proxy geometry follows the existing suppression rule. A surface's own visible glow remains a material term in runtime shading.
- The stored signal is linear diffuse irradiance divided by π. Cosine sampling cancels the Lambertian cosine and PDF at the unit receiver. The receiver's albedo, metallic response, and view-dependent Fresnel remain available to runtime composition. Every secondary interaction uses the shared linear material response, including diffuse color and Fresnel transmission. The baked scalar RGB signal has no directional data for reconstructing the legacy receiver's incident-angle Fresnel kernel. The matched reference uses a Lambertian receiver.

The receiving surface is depth zero. With `gibakebounces 1`, the trace can hit one secondary surface and sample its sky and analytic lights. It can also receive true emission along the first segment. At depth two, a continuation can reach another secondary surface and evaluate its reflectance and next-event lighting. Sky next-event estimation runs at the final allowed secondary vertex. Secondary material-emitter connections consume the next segment, following the reference integrator's path-length convention. Runtime atlas lookup cost is independent of this depth.

The trace mask is `RT_WORLD | RT_STATIC_MODEL`. Authored octree geometry and static mapmodels participate as occluders, reflectors and material emitters. Moving and animated models, players, temporary lights, weapon effects and particles are outside that mask or the static light table. HMM draws use the existing base-geometry chart associations. The traced scene uses base triangles. Atlas receivers follow L34's authored octree charts.

## Batch processing and storage

The existing L35 implementation in `skybake.cpp` uses one lifecycle implementation with one cursor, target, history and atlas per signal. It shares the L35 chart placement records, `lightmapdilation`, receiver reconstruction, `preparetracefbo`, batch SSBO and barrier-based atlas publishing. Sky export uses the existing L35 path.

Each running signal processes at most one batch per frame. The batch gathers the selected receivers' history into shared scratch, traces in the L35 fragment pass, then merges moments and evaluates completion in a dedicated compute program. A separate publish pass refreshes the dirty atlas ranges and chart-owned padding at most once per second while baking. A job that stops publishes its remaining changes before displaying completion or saving the sky atlas. The gather keeps the fragment SSBO count low enough for an eight-block configuration with material handles and proposals. Padding entries only copy an owner texel. Linear texture filtering in the display is clamped to each chart and alpha-normalized at partial coverage.

Each signal stores a 64-byte std430 record per valid texel. It contains FP32 mean RGB, FP32 sample count, Welford luminance M2, positive-sample count, peak luminance, an adaptive state flag and uint counters. Counts through 16,777,216 are exactly representable. `GIObserveSample`, `GIAdaptiveObserve`, `GIAdaptiveMerge`, `GIAdaptiveVariance` and `GIAdaptiveConverged` are shared with PTGI. The RGBA32F diagnostic atlas stores sample count, luminance variance, adaptive state and coverage. Standard error is derived as √(variance / sample count). The separately allocated RGBA16F display atlas stores RGB and an initialized mask. Only the half-float atlas conversion saturates at 65,504. Full-precision accumulation remains available to diagnostics, and subsequent samples use scene transport and the unfiltered moments.

Valid zero estimates count as samples. A non-finite estimate is excluded and retried with a fresh sequence index. After 64 consecutive rejected estimates on one receiver, that receiver is skipped. The bake pauses if only exhausted receivers remain. Missing trace writes or an incomplete GPU tally also pause with a diagnostic. Both signals validate full sweep coverage before marking completion. Each signal copies its 24-byte completion record into a 24-byte readback buffer. The buffer is mapped only after its fence signals. `gibakestatus` and `gibaketexel` perform explicit diagnostic readbacks on demand. The normal frame path does not wait on a readback. Paused and completed jobs skip integration and atlas update dispatches.

Adaptive sampling uses a minimum count, a positive-sample guard, a two-standard-error estimate and a peak-sample leverage check. Dark or sparsely lit texels continue toward their hard cap. While a bake is active, converged receivers get staggered single-sample probes at the configured sweep interval. A probe that breaks convergence makes the receiver eligible for its full batch budget again. An adaptive bake finishes when each receiver either meets the criterion or reaches the cap. Starting a completed adaptive bake forces a new probe for receivers below the current cap. Sample-dependent stopping can bias the result, especially on rare paths through small openings. Use fixed sampling for energy comparisons.

Layout and static scene generation, static material and emissive signatures, static light records, sky source and atmosphere, effective sky intensity, rotation, PBR material scales and maximum depth participate in invalidation. In-flight draws and updates stay ordered against retirement of their old GPU buffers and textures. Target, batch size, adaptive settings and compensated proposal or roulette changes retain compatible history. The camera, exposure, tone map, screen size and runtime PTGI intensity are outside the bake key.

## Console controls

| Variable | Default | Range | Purpose |
|---|---:|---|---|
| `gibakesamples` | 1024 | 1–16,777,216 | Fixed target and adaptive hard cap per receiver |
| `gibakebounces` | 8 | 1–32 | Maximum secondary-surface depth |
| `gibakebatchsize` | 1024 | 1–16,384 | Maximum valid texels per GI dispatch |
| `gibakesamplesperpass` | 1 | 1–16 | New samples per eligible texel per sweep |
| `gibakerussianroulette` | 1 | 0–1 | Compensated continuation from depth three |
| `gibakeenvironmentimportance` | 1 | 0–1 | Shared HDR and atmospheric proposals |
| `gibakeemissiveimportance` | 1 | 0–1 | Shared emissive geometry proposal and MIS |
| `gibakeadaptive` | 0 | 0–1 | Adaptive stopping and periodic probes |
| `gibakeadaptiveminsamples` | 64 | 1–16,777,216 | Minimum samples before a convergence check |
| `gibakeadaptiveabsolute` | 0.0001 | 0–16 | Absolute luminance tolerance in E/π |
| `gibakeadaptivethreshold` | 0.02 | 0–1 | Relative luminance tolerance |
| `gibakeadaptiveresample` | 16 | 0–1024 | Sweeps between probes, with 0 disabling periodic probes |
| `gibakestats` | 0 | 0–1 | Instrument actual query and path counts for subsequent samples |
| `gibakedebug` | 0 | 0–11 | Requested world or atlas view |
| `lightmapbakehud` | 1 | 0–1 | Live Sky Lighting and GI status in the top-right HUD |
| `lightmapbakepreview` | 0 | 0–1 | Use the live baked atlases in place of real-time lighting during an active bake |

Use `/bakelightmaps` on a named map to start or continue both Sky Lighting and indirect GI with their configured targets. The command enables Physical lighting and lightmaps when needed. The top-right HUD shows each bake's state, the GPU-confirmed sample or convergence percentage from the last completed sweep, current queued work, and Sky atlas saving or failure. Use `/lightmapbakehud 0` to hide the status.

Enter `/lightmapbakepreview 1; bakelightmaps` to view Sky Lighting and GI as they bake. The view keeps world textures, material response, ray-traced sunlight and map lights. The physical lighting pass uses the baked GI signal in place of real-time PTGI and selects baked sky wherever published samples are available. Pending areas retain live direct and Sky Lighting. Atlas values update once per second and continue to follow the camera at the normal frame rate. `/lightmapbakepreview 0` restores the standard lighting view. Use `/gibakedebug 3` to keep inspecting the combined baked result after the jobs finish.

The GI bake settings persist except the debug mode. Use `/bakegi` to start or continue, `/pausegibake` to suspend future batches, `/resumegibake` to continue, `/cancelgibake` to cancel scheduling while retaining completed samples, and `/cleargibake` to free the GI history and atlas. `/gibakestatus` reports valid, initialized, pending and converged-or-capped texels, actual samples, averages, throughput and GPU payload. With `gibakestats 1` it counts generated directions, actual ClosestHit and AnyHit calls, surface hits per generated direction and roulette terminations for the instrumented subset. Enable it before a fresh diagnostic bake for complete path totals. Query counters include rays from rejected numerical samples. Use `/gibaketexel PAGE X Y` to read unfiltered linear RGB, sample count, variance, error and the corresponding world position and normals. Page and pixel indices are zero-based, with the atlas origin at lower left.

| Command | View |
|---|---|
| `/gibakedebug 0` | Disable GI views |
| `/gibakedebug 1` | Indirect E/π on world geometry, bilinear within chart bounds |
| `/gibakedebug 2` | Sky-only E/π on world geometry |
| `/gibakedebug 3` | Combined sky and indirect E/π on world geometry |
| `/gibakedebug 4` | Selected HDR indirect atlas page, with display tone curve |
| `/gibakedebug 5` | Samples per texel relative to target |
| `/gibakedebug 6` | Adaptive or target convergence |
| `/gibakedebug 7` | Luminance variance |
| `/gibakedebug 8` | Bake progress, from unstarted blue through pending amber to completed green |
| `/gibakedebug 9` | Selected atlas page with unfiltered texel values and display tone curve |
| `/gibakedebug 10` | Nearest-texel indirect E/π on world geometry for A/B comparison |
| `/gibakedebug 11` | Estimated per-texel standard error |

Use `/lightmapdebugpage 0` and change the index to inspect individual pages. Use `/skybakedebug 2` to inspect the independent Sky Lighting atlas, and `/skybakedebug 0` to hide it. World Sky Lighting modes apply the configured physical sky intensity to the L35 unit-intensity atlas. `/skybakedebug 1` selects the same textured Sky Lighting view as `/gibakedebug 2`. World modes depth-match chart projections against the G-buffer before composition. They share the scene's exposure and tone mapping. An uninitialized chart contributes no baked GI and leaves live Sky Lighting in place. Debug shaders load lazily. Spatial denoising and final deferred composition are outside this milestone.

## Manual validation

### Depth and sample counts

1. Load a named map. Enter `/lighting 1; fullbright 0; hmm 0; rtbvhlayout 1; spinsky 0; ptgi 0; gibakeadaptive 0; gibakesamples 64; gibakebounces 8; gibakedebug 1; bakegi`.
2. At completion, enter `/gibakestatus` and capture the same patch with the same camera and exposure. Enter `/gibakesamples 256; bakegi`, then repeat at `1024` and `4096`. Check that the prior sample counts are retained when each continuation starts. Capture the patch, `gibaketexel` values and `gibakedebug 7` at each checkpoint.
3. Keep the target and renderer settings fixed. Start depth comparisons with `/gibakebounces 1; bakegi`. Repeat with `/gibakebounces 2; bakegi`, `/gibakebounces 4; bakegi`, `/gibakebounces 8; bakegi` and `/gibakebounces 16; bakegi`. Check that each depth change resets sample counts. Use a high target for the final comparisons and inspect the same indoor and exterior receivers for reflected gradients and color bleeding.
4. For adaptive comparisons, select `/cleargibake; gibakeadaptive 1; gibakeadaptiveminsamples 64; gibakeadaptivethreshold 0.02; gibakeadaptiveresample 16; bakegi`. Compare `gibakedebug 5`, `6`, `8` and `11` on an open face, a dark interior and a patch reached through a small opening. Compare the resulting values with fixed sampling. Dark receivers may need the full cap.

### Real-time PTGI comparison

Use a flat, uniform patch with a non-specular diffuse receiver, matching geometric and shading normals, and a single-sample G-buffer. If you set `pbrspecularscale 0` to establish a Lambertian receiver, set it for both runs before baking because it also affects secondary materials. Use the same physical scene, exposure, and depth for both runs.

```text
/gibakeadaptive 0; gibakebounces 8; gibakesamples 1024; gibakerussianroulette 1; bakegi
/ptgi 1; ptgistatic 1; ptgibounces 8; ptgiestimator 0; girussianroulette 1; girussianroulettestart 3
/gibakeenvironmentimportance 1; gibakeemissiveimportance 1; gienvimportance 1; giemissiveimportance 1
/ptgiresolution 1; ptgitemporal 0; gicheckerboard 0; ptgiprofile 0; ptgivalidate 0; gispatial 0; giadaptive 0
/ptgiaccumulate 1; ptgitargetspp 1024; ptgisamples 4; ptgidebug 3; gibakedebug 0; gireset
```

Keep the camera stationary until `ptgireport` reports the reference target. Toggle `/gibakedebug 10` and `/gibakedebug 0` to compare nearest baked texels against accumulated PTGI in the same HDR view. Use `/ptgipixel X Y` with trace-grid coordinates and compare the accumulated linear RGB against `/gibaketexel PAGE X Y` for nearby positions on the patch. Match sample counts and repeat at several patch locations. Independent sequences, receiver offsets, and spatial quantization produce differences. Use the numeric readings to separate lighting differences from auto-exposure. Runtime PTGI supports depths through 16, so use those depths for this comparison.

### Source isolation and map checks

- **Justice.** Load `/coop justice` and inspect the flat concrete by the EXIT doorway and an exposed exterior patch. Bake sky with `/bakesky`, then switch between `gibakedebug 2`, `1` and `3`. In an unsaved edit, isolate a static fixture. Compare samples with the fixture enabled and disabled, then change its color or intensity. Keep the fixture and bounce surface behind the camera during part of the bake. A patch with line of sight to the fixture alone should show its direct contribution in runtime lighting, while reflected fixture light remains visible in the GI view.
- **Flagstone.** Load `/coop flagstone` and compare courtyard paving, a sunlit wall and a shaded patch inside a covered passage. For a sky-only run disable sun and local light types using `/lightingsun 0; lightingpoint 0; lightingspot 0; lightingarea 0; lightingsky 1; lightingskyintensity 1; lightingskyconstant 1`. Rebuild sky and GI for that source. An unobstructed Lambertian hemisphere should approach 1 in the L35 E/π signal. In GI, sky should appear via reflectors, including in the covered passage. Restore the authored sky settings before testing sunlight.
- **Reflected sun.** Use an unsaved scene with a sunlit diffuse wall and an adjacent shielded receiver. Turn off sky and local lights with `/lightingsky 0; lightingpoint 0; lightingspot 0; lightingarea 0; lightingsun 1`, and ensure the map has enabled, nonzero sunlight. Color the wall and compare GI with `lightingsun 1` and `0`. Check that the color shift follows the reflector and that a sunlit receiver with no nearby illuminated geometry lacks the direct solar term in GI.
- **Local and material emitters.** Isolate a static point light in an unsaved test room, light a colored wall and obscure the light itself from the receiving patch. Repeat with spot, sphere, disk and rectangle fixtures. For emissive geometry, use an authored glow material with no analytic-light proxy and disable sky, sun and local lights. The adjacent patch should receive emission, and a shielded patch should receive it through secondary reflection when its path depth permits. If an authored proxy is present, exercise its analytic light separately and compare against PTGI. Restore the map afterward.
- **Energy, leaks and seams.** Compare against fixed-sample PTGI at 8 and 16 bounces, and repeat with roulette disabled in both systems. Look for systematic linear RGB loss beyond sampling noise. Place a bright source on one side of an opaque wall and inspect the completely enclosed side, then repeat with a small opening. Use `gibakedebug 9` and `lightmapdebug 6` to distinguish a misplaced or leaky receiver from display seams. Pan across a continuous surface that crosses a chart or tile boundary. Compare nearest and bilinear GI views, then try `lightmappadding 4` and a fresh bake. Masks and chart edges should contain dilation from the same chart.
- **Camera independence and lifecycle.** In fixed mode, capture `gibakestatus` and several `gibaketexel` values after a 64-sample bake. Clear, turn away before starting, then fly away and back through the same map while running to the same target. Repeat with a different batch size and samples per pass. Compare linear values within floating-point merge rounding. Check `pausegibake` and `cancelgibake` while a sweep is in flight, then check that the profiler stops reporting GI tracing and that `resumegibake` continues from existing counts. Change a static fixture, material tint, sky setting or atlas density and verify invalidation. Change the camera, screen dimensions and exposure and verify history retention.

## Profiling and GPU memory

Use `/renderprofiler 1; renderprofilerhistory 120` and `/rtprofiler` while baking. The global profiler reports AVG, P95 and P99 for the **GI bake receiver reconstruction (CPU)**, **GI bake multibounce integration**, **GI bake accumulation** (history gather, merging, convergence and coverage tally), **GI bake atlas update**, **GI bake chart padding**, **GI bake atmosphere distribution**, **GI bake emitter candidates (CPU)**, **GI bake emitter distribution**, and **GI bake GPU workload (sum)**. The sum uses the GPU stage timings, including proposal setup when it runs. Leave `gibakestats 0` for baseline timings and enable it separately for work counters.

For allocated pages of side length N with V valid texels, GI history and textures add `64 × V + 24 × N²` bytes per page. For a 512² page with 131,072 valid texels that is 14 MiB. The shared placement buffer costs `16 × (V + P)` bytes for P padding records, or 2.5 MiB in that example with 32,768 padding records. Shared scratch adds `144 × B` bytes for the last submitted batch of B texels, or 144 KiB at B = 1024, plus a 2 MiB raster renderbuffer. The live completion and readback records add 48 bytes per running signal. The reused proposal builder can add 8,464 bytes plus `8 × C + 16 × L` for C emissive candidates and L padded leaves, plus 32 KiB of atmosphere scratch when allocated. The figures exclude driver overhead and existing scene, material and static light storage. Active Sky Lighting and GI share placement, scratch and proposal storage. Extending the common history record to 64 bytes increases Sky Lighting's private history by 16 bytes per valid texel compared with L35.

## Source changes and validation status

- Bake lifecycle, sample accumulation and atlas publishing are in `renderer/lighting/baking/skybake.cpp`, `lightmap.cpp`, `lightmap.h`, `lightmapinternal.h`, and `config/glsl/lighting/baking/skybake.cfg`.
- World and atlas views are in `renderer/lighting/baking/lightmapdebug.cpp` and `config/glsl/lighting/baking/lightmapdebug.cfg`.
- Static transport binding and sky setup are in `renderer/lighting/gi/gi.cpp`, `gi.h`, `renderer/lighting/lighting.cpp`, `lighting.h`, `sky.cpp`, and `config/glsl/lighting/lights.cfg`. `config/glsl/lighting/gi/path.cfg` reserves separate RNG dimensions for roulette when bake depth reaches 32. `renderer/raytracing/materials.cpp` and `internal.h` supply the static material signature. `renderer/profiler.cpp`, `profiler.h` and the Makefile track profiling and dependencies.

The bake is in memory. Conventional material binding retains the shared single-batch texture limit. Larger material sets require the existing bindless extensions. If proposal buffers exceed the hardware limits, cosine continuation and material hits provide the fallback coverage. Animated sky rotation changes the transport key, so hold the sky stationary for a converging bake. Static mapmodels take part in transport and occlusion, with receiving charts limited to those available in L34.

Compilation, shader linking, runtime lighting, profiler timings, and Kepler behavior remain unverified. The commands above are for manual validation.

The baker reloads its bundled shader definitions at first use and excludes those aliases from saved settings. Older configurations can contain L35 shader aliases with incompatible storage bindings. The loader replaces those aliases in memory, and the updated shader source generates its own binary cache keys.
