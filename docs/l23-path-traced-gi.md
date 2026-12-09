# L23 independent diffuse path tracing

L23 adds diffuse GI to the Physical deferred renderer. The G-buffer supplies the first visible surface. Each path advances through the existing TinyBVH world and instance trees with material-aware ClosestHit and AnyHit queries. The path loop accepts an initial origin, direction, weight, random sequence, and depth so it can also be called from a future non-camera entry point.

The GI state lives in separate render targets and uses the existing scene, material tables, blue noise, physical lights, and HDR sky. It uses no Candela probes, probe interpolation, feedback volumes, screen-space rays, screen color, or synthetic ambient. The GI consumer does not add HMM geometry to the BVH. The receiving ray uses the base-surface offset when the G-buffer carries it. Existing direct light, sky light, specular, and reflection draws still supply their original signals.

## Transport

For an indirect hit j with throughput T and emitted radiance Le, the contribution is T × (Le + Ldirect + Lsky). The direct and sky terms multiply the incident radiance by the diffuse BRDF, projected cosine, visibility, and reciprocal sampling density. Each continuation multiplies T by f × cosθ / pBSDF. Cosine sampling has pBSDF = cosθ / π. Lambertian f = ρ / π therefore gives T ← T × ρ. The shared dielectric diffuse layer also includes the incoming and outgoing Schlick transmission factors, and diffuse reflectance includes (1 − metallic). Traversed distance contributes only through geometric visibility and light sampling. Material RGB is converted from the renderer's authored color space into linear reflectance or emissive color.

The receiver starts with the angular Fresnel kernel and omits the corresponding albedo, metallic, and direction-independent Fresnel terms. The geometry-guided upsample works on that demodulated signal. The native composition pass uses the receiving material to apply those terms once, then the deferred HDR shader adds the result alongside existing linear sky light and fogs it. Exposure, tone mapping, display gamma encoding, and the final HDR target clamp occur outside the path accumulation. PTGI intensity is applied in the native composition pass.

The sun is sampled once per diffuse hit. One slot from the full remaining light table is also sampled uniformly. An invalid, disabled, sky, or secondary-tint slot returns a zero estimate. A selected local light gets a multiplier equal to the number of eligible selection slots, including the null slots. Delta emitters use discrete selection probability alone. For finite analytic emitters the shared light sampler supplies the solid-angle PDF. The physical scene treats these analytic emitters as light records, with no ray-intersectable analytic emitter primitive. Their NEE weights are one because a BSDF ray cannot generate that analytic-light event.

Sky NEE reuses the active cubemap importance distribution or the renderer's hemisphere sampler. When a BSDF continuation and sky NEE can both produce a sky direction, the power heuristic weights the selected technique by pSelected² / (pSelected² + pOther²). Final-depth sky uses only NEE and gets weight one. An escape immediately after the G-buffer receiver is excluded because the existing direct sky pass already evaluates it. Escapes after an indirect reflection and sky NEE at indirect hits are included. The shared sky sampler uses the existing solar-disk exclusion for cubemaps. Configure the authored disk direction and radius for HDRs with a baked-in sun and separate Physical sunlight. Mesh emission is gathered at ClosestHit. It has weight one because there is no NEE proposal for emissive meshes, and the engine has no mesh-to-analytic-light emission identity.

One indirect bounce means one additional surface vertex can reflect direct light or sky toward the receiver. The final permitted surface still contributes NEE and emission. The initial ray may also reach a mesh emitter. The loop terminates on escape, zero diffuse throughput, a direction below the geometric horizon, or the configured maximum depth. There is no Russian roulette or short path-distance cutoff.

## Upstream adaptations

Source paths here refer to the local GLSL-PathTracer clone.

| Upstream source | Adaptation |
|---|---|
| `src/shaders/common/pathtrace.glsl`, `PathTrace()` | Iterative ClosestHit loop, path-throughput updates, escape and emission accounting, and depth termination. The G-buffer replaces the primary camera ray. Direct lighting is evaluated at the last allowed reflecting vertex. |
| `src/shaders/common/pathtrace.glsl`, `DirectLight()` | World-space next-event estimation, independent visibility rays, and MIS for competing environment proposals. Sauerract's sun has its own sample and local analytic lights share a compensated uniform selection. |
| `src/shaders/common/lambert.glsl`, `LambertEval()` and `LambertSample()` | Cosine-weighted diffuse evaluation and cancellation of the Lambertian sampling PDF. Sauerract supplies its existing dielectric diffuse and metallic response. |
| `src/shaders/common/sampling.glsl`, `CosineSampleHemisphere()`, `Onb()`, `PowerHeuristic()`, and `SampleOneLight()` | Cosine hemisphere sampling uses the shared basis builder. The power heuristic is expressed as a PDF ratio. Emitter sampling uses Sauerract's light shapes and their PDFs. |
| `src/shaders/common/envmap.glsl`, `SampleEnvMap()` and `EvalEnvMap()` | Environment radiance sampling and reverse PDF lookup. Sauerract uses its cubemap alias table or hemisphere distribution in place of the upstream equirectangular distribution. |
| `src/shaders/common/globals.glsl`, `InitRNG()`, `pcg4d()`, and `rand()` | Reviewed for sample initialization and advancement. Per-update, per-pixel, per-sample, and per-event dimensions use Sauerract's existing hashed sequences and blue-noise ranks. |
| `src/shaders/tile.glsl`, `main()`, `src/shaders/tonemap.glsl`, `main()`, and `src/core/Renderer.cpp`, `Renderer::Render()` and `Renderer::Update()` | Progressive HDR accumulation and sample normalization. This port uses a per-pixel FP32 weighted mean and an exact FP32 integer count in two alternating history targets. |

The upstream MIT notice is retained in `sauerract/config/glsl/lighting/gi/LICENSE`.

## Console controls

| Variable | Default | Range | Purpose |
|---|---:|---|---|
| `ptgi` | 0 | 0–1 | Enable GI in Physical lighting |
| `ptgibounces` | 4 | 1–16 | Maximum indirect reflection depth |
| `ptgisamples` | 1 | 1–64 | Samples per eligible pixel per update |
| `ptgiresolution` | 0.25 | 0.25–1.0 | Trace width and height scale, each rounded up |
| `ptgiaccumulate` | 1 | 0–1 | Accumulate stationary linear HDR samples |
| `ptgitemporal` | 0 | 0–1 | Reproject bounded GI history during camera motion |
| `ptgitemporalframes` | 128 | 1–128 | Maximum effective temporal history in frames |
| `ptgiintensity` | 1.0 | 0–16 | Final GI intensity |
| `ptgidebug` | 0 | 0–11 | Diagnostic display |
| `ptgistats` | 0 | 0–1 | Optional tracing and sample-count counters for `ptgireport` |

`gireset` invalidates history. `ptgireport` prints current availability, trace dimensions, nominal samples, and texture allocation. With `ptgistats 1` it also reads the last completed update's eligible receivers, generated paths, ClosestHit and AnyHit calls, mean and maximum path length, and mean accepted samples per eligible pixel. The readback is triggered only by the explicit console command.

| Debug value | Display |
|---:|---|
| 0 | Deferred HDR composite |
| 1 | GI-only with native receiving material and GI intensity |
| 2 | Raw single-update demodulated GI |
| 3 | Current history in demodulated form, progressive or temporal |
| 4 | First-vertex contribution, single update |
| 5 | Higher-vertex contribution, single update |
| 6 | Hit count divided by depth limit, single update |
| 7 | Last path throughput, single update |
| 8 | Environment contribution, single update |
| 9 | Emissive contribution, single update |
| 10 | Invalid radiance sample rate in magenta |
| 11 | Per-pixel accepted sample count shown as log₂(1 + count) / 16 |

## Enable GI and lock exposure

Enter these commands in the game console. Use `msaa 0` and apply the shader setup change if MSAA was enabled and you want the single-sample reference comparison.

```text
lighting 1
lightingsky 1
eyeadaptation 0
exposure 1
tonemap 2
bloom 0
tqaa 0
ptgiresolution 1
ptgisamples 1
ptgibounces 4
ptgiaccumulate 1
ptgiintensity 1
ptgidebug 0
ptgi 1
gireset
```

The console reports when the trace shader is waiting for compilation and when PTGI starts submitting draws. Debug and stats toggles share that trace program. Keep the camera stationary until shader creation and BVH publication are complete, then run `ptgireport`. A trace size matching the rendering viewport confirms native resolution. Use `ptgiresolution 0.5` or `ptgiresolution 0.25` for the half- and quarter-dimension comparisons.

## Compare indirect depths

At each step, close the console and wait for the same accepted sample count. Keep the camera, lights, material, and exposure fixed.

```text
ptgibounces 1; gireset
ptgibounces 2; gireset
ptgibounces 4; gireset
ptgibounces 8; gireset
ptgibounces 16; gireset
```

Check `ptgidebug 4` and `ptgidebug 5` for first and higher vertices. The higher-vertex signal should be zero at depth 1. Use `ptgidebug 0` or `ptgidebug 1` for converged comparisons.

## Compare GI off and on

```text
ptgidebug 0; ptgi 0
ptgi 1; gireset
```

Capture the off view before enabling GI. Hold the same camera and wait for the enabled view to converge. Use `ptgiintensity 0` followed by `ptgiintensity 1` to check the same composite with an already accumulated signal. These intensity changes preserve history.

## Observe convergence and invalidation

Use `ptgitemporal 0; ptgiaccumulate 1; ptgidebug 3; gireset` and hold a static view. Compare the image after tens, hundreds, and then thousands of accepted samples. Use `ptgidebug 2` to observe the ongoing stochastic raw updates and `ptgidebug 11` to check count growth. Use `ptgistats 1` and `ptgireport` for numeric counts. Changing camera position, camera orientation, projection, resolution, materials, geometry, dynamic lights, sky, depth, or samples per update should restart convergence. Change only `exposure` or `tonemap` and confirm the count keeps growing. Use `ptgidebug 10` to inspect non-finite output samples. Exclude active animations, scrolling traced textures, and pulsing lights or materials when measuring static convergence.

## Reproject GI during camera motion

Run `ptgitemporal 1; ptgitemporalframes 128; gireset`. Temporal mode takes precedence over stationary accumulation. Turn it off with `ptgitemporal 0` to return to the setting selected by `ptgiaccumulate`.

The temporal pass projects the current G-buffer receiver into the previous view and searches nearby previous trace cells. It reuses the nearest compatible receiver after comparing depth, world-space plane distance, shading normal, and diffuse lobe. Newly visible surfaces start fresh. Static geometry, material contents, and static lighting changes invalidate history. Changes to dynamic geometry, dynamic lights, sky rotation, or material animation reduce the previous sample weight by 12.5% for that update. Continuously changing transport converges toward roughly eight effective frames. The frame limit bounds the weight of an exponential blend. At 128 frames, a complete new update contributes 1/128 of the result. The sample-count debug view shows the corresponding effective sample count, up to 128 × `ptgisamples`.

Move the camera past a wall edge with `ptgidebug 11`. Previously visible receivers should retain history and the newly exposed area should start near one update's worth of samples. Use `ptgitemporalframes 1` to compare against current-frame GI. With `ptgistats 1`, `ptgireport` reports the last reset reason and how many eligible pixels reused history.

## Validate Justice

Run `map justice`. Find a location with a sunlit wall or bright floor next to a shaded wall or ceiling. Frame both surfaces and capture GI off, one bounce, and four bounces using the commands above. Check that the lit wall or floor feeds visible energy into neighboring surfaces. At equal accepted sample counts, compare `ptgidebug 5` at depths 1 and 4.

## Validate Flagstone

Run `map flagstone`. Pick an opening with illuminated rock visible farther inside and a shaded receiving wall or floor in the same frame. Compare GI off and on, then compare depths 1, 4, and 8. Move deeper into the cave and repeat the static capture where there is still a connected path to an opening. The contribution should follow geometry and visibility across the cave.

## Validate color bleeding and enclosed rooms

Build or use a test room with a matte saturated wall, a neutral receiver, and a light aimed at the colored wall. Keep the light out of direct reach of the receiver. Compare depth 1 and depth 4 in `ptgidebug 1`. Change the wall's tint at fixed exposure and verify the corresponding shift in the neutral receiver. For an enclosed room, compare a completely sealed, nonemissive room against the same room with an opening to a bright exterior. Inspect `ptgidebug 8` inside and `ptgidebug 9` near an emissive mesh. Use the same light and camera when changing the opening.

## GPU profiler and VRAM

With `renderprofiler 1`, the expected dedicated passes are **GI path tracing**, **GI progressive accumulation**, **GI geometry-guided upsampling**, and **GI native material composition**. Native trace resolution skips the upsample pass. Temporal mode shows **GI temporal reconstruction** in place of progressive accumulation. Disabling both history modes skips the history pass. The HDR add is part of the existing deferred composition. No extra GI timer overlaps that draw.

Every GI texture is RGBA32F at 16 bytes per texel. At default accumulation and debug settings there are three trace-size targets, a native composition target, and a native upsample target only when tracing reduced resolution. These byte totals cover GI texture storage and exclude driver overhead and existing shared scene resources.

| Scale at 1920 × 1080 | Trace dimensions | Additional bytes | MiB |
|---|---:|---:|---:|
| 0.25 | 480 × 270 | 72,576,000 | 69.21 |
| 0.5 | 960 × 540 | 91,238,400 | 87.01 |
| 1.0 | 1920 × 1080 | 132,710,400 | 126.56 |

Disabling both history modes removes two trace-size targets. Temporal mode adds two trace-size RGBA32F receiver textures, or 32 bytes per trace pixel. Path diagnostics 4–10 and count view 11 can allocate one trace-size target. Debug modes 2–11 skip the native material composition target. Stats-capable GPUs reserve a 56-byte buffer. The trace writes counters only with `ptgistats 1`. The reported byte total includes currently allocated GI targets and that buffer.

## Known limitations and verification status

- L23 uses a reduced-size fullscreen fragment draw for GPU tracing on the existing OpenGL shader pipeline. It avoids a native-size ray pass at reduced scale. Full-scene multi-material paths use the existing NVIDIA bindless material table. The texture-unit path can traverse a scene that fits one material batch. Kepler driver support and actual shader resource usage require validation on target hardware.
- The MSAA trace and native GI material pass use sample zero. Deferred composition rejects other samples with mismatched depth or normals. Use single-sample rendering for the reference. Reduced resolution may miss thin surfaces, and fixed-camera convergence tests should disable TAA jitter for stable G-buffer receivers.
- Indirect hits use the reconstructed shading and geometric normals and the diffuse/emissive channels in the shared reflection material table. That table currently represents Legacy materials and does not provide secondary normal-map shading for this integrator. Emissive meshes can converge slowly without their own sampling proposal. Scene-authored analytic and emissive mesh sources are independent when both are present.
- The existing sky disk parameters supply the disk exclusion for authored HDR skies. An HDR with a baked solar disk requires the corresponding authored disk settings when separate sunlight is enabled.
- Animated changes anywhere in the traced materials or scene can restart global history. Stationary reference accumulation resets on camera movement. Counts are represented exactly up to 2²⁴ accepted samples and further updates stop entering history when the next batch would exceed that limit.
- Builds, runtime behavior, map visuals, driver behavior, and measured GPU timings require user validation. A reported fragment-shader parse error was traced to an extra CubeScript bracket at the shared ray-origin alias and corrected in source. Use `resetshaders` followed by `gireset` if an existing game session had already loaded the old shader definitions.

## Files

Added C++ files under `src_sauerract/renderer/lighting/gi/` are `gi.cpp` and `gi.h`. Added shader files under `sauerract/config/glsl/lighting/gi/` are `render.cfg`, `receiver.cfg`, `path.cfg`, `hitshading.cfg`, `accumulate.cfg`, `compose.cfg`, `debug.cfg`, `temporal.cfg`, `traceoutput.cfg`, and `LICENSE`. This guide is `docs/l23-path-traced-gi.md`.

Modified integrations are `src_sauerract/renderer/lighting/{direct.cpp,lighting.cpp,lighting.h,lights.cpp,shadows.cpp,sky.cpp}`, `src_sauerract/renderer/{profiler.cpp,profiler.h}`, `src_sauerract/renderer/raytracing/{internal.h,materials.cpp,raytracing.cpp,raytracing.h}`, and `sauerract/config/glsl/lighting/{common,lights,sky,visibility}.cfg`.

Build wiring is in `src_sauerract/Makefile`, `src_sauerract/vcpp/{sauerract.cbp,sauerract.vcxproj,sauerract.vcxproj.filters}`, and `src_sauerract/xcode/sauerract.xcodeproj/project.pbxproj`.
