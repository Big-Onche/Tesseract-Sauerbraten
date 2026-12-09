# L35 GPU Sky Lighting baker

On completion, the baker exports `sauerract/maps/<map>.lmap` through the game’s normal writable path. It follows the existing per-map `.lit` and map configuration naming. For example, Justice writes `sauerract/maps/justice.lmap`. The console reports successful publication. Each page is copied through a fenced pixel-pack buffer and written to a temporary file. The sidecar replaces the previous file after the full export succeeds. Use `saveskybake` to re-export a completed bake or retry a failed write.

The version 1 `SLMP` file begins with the four-byte magic, then the version, square page size, page count, world units per texel, padding, and chart count. The density is float32. Other header fields are uint32. Each chart has a page index, authored triangle index, grid and atlas rectangles in `x, y, w, h` order, and three world-space float32 vertices. Each page stores uncompressed RGBA16F texels in OpenGL row order, starting at the lower-left. RGB is linear demodulated E/π. Alpha is 1 wherever sampled lighting is present, including chart padding, and 0 in unused space. All numbers are little endian. The export represents the scene at bake time, so save authored changes to the corresponding map when distributing its sidecar. Retrying, pausing, and refining use live GPU history. There is no sidecar import or on-disk accumulation.

## Sampling and visibility

L34 supplies authored octree triangles, atlas charts, valid texel barycentrics, and chart-local padding. For each page batch, `lightmapreceiver` reconstructs world position, geometric and interpolated shading normals, and the position error bound. `physicalOffsetOrigin` applies that bound along the geometric normal. Sampling uses `GISequence` with the layout texel ID, chart ID and absolute sample index. Empty space and padding generate zero rays. A page scan covers all valid texels regardless of what the camera sees.

The shader uses `GICosineDirection`, `GICosinePdf`, `GIEnvironmentDirection`, and `GIEnvironmentPdf`. The environment proposal uses the existing HDR cubemap alias table through `physicalSkyDirection` and `physicalSkyPdf`, or the existing atmosphere distribution built by `Importance::buildsky`. For a supported HDR cubemap proposal, its solid-angle density is the alias cell probability divided by the UV cell area and the cubemap solid-angle Jacobian. The atmospheric grid uses equal-solid-angle cells. When an importance distribution is unavailable, the baker uses the cosine proposal.

With shading normal (N), geometric normal (N_g), radiance (L_i) and binary visibility (V), the stored signal is

```text
E/π = ∫ Li(ω) V(ω) max(N·ω, 0) 1[Ng·ω > 0] dω / π
p_cos(ω) = max(N·ω, 0) / π
p_mix(ω) = 0.5 p_cos(ω) + 0.5 p_env(ω)
sample = Li(ω) V(ω) max(N·ω, 0) / (π p_mix(ω))
```

The cosine-only path substitutes `p_cos` for `p_mix`. This is a one-sample mixture estimator with one visibility query at most per sample. Occluded and geometric-hemisphere-rejected draws count toward the mean as zeros. `GITraceReceiverSky` shares `GIQuery` and `GIEnvironment` with the L33 direct-sky branch. `GIQueryImpl` calls TinyBVH `rtQuery` in AnyHit mode with material acceptance and the `RT_WORLD | RT_STATIC_MODEL` mask. `physicalSkyRadiance` supplies linear skybox and atmospheric radiance. Its `physicalSkySolarDisk` test removes the configured disk from the cubemap when a separate physical sun is active. Atmospheric scattering remains in the environment. The bake binds sky intensity at unity and stores irradiance independently of material albedo, exposure and display settings.

Receivers use the L34 authored octree charts and interpolated vertex normals. Supported static mapmodels participate as occluders through the existing static scene. The receiver layout has no UV charts for models or separate volume-material meshes. HMM displacement stays outside the ray-traced scene. Players, moving models, temporary effects and particles are outside the static instance mask. Coverage uses the existing cutout material table at frozen time zero. Layout, static geometry, static occlusion material and sky changes invalidate the bake. A spinning sky changes the environment orientation continuously and requires a fixed orientation for accumulation.

## Controls

Enable Physical lighting with `lighting 1` on a named map. Commands start with `/` when entered in the in-game chat prompt.

| Variable | Range | Default |
| --- | --- | ---: |
| `skybakesamples` | 1–16,777,216 | 256 |
| `skybakebatchsize` | 1–16,384 valid texels per trace batch | 4096 |
| `skybakesamplesperpass` | 1–16 samples per texel per visit | 1 |
| `skybakeadaptive` | 0 fixed, 1 adaptive | 0 |
| `skybakedebug` | 0–8 | 0 |

| Command | Action |
| --- | --- |
| `bakesky` | Start or continue sampling. Enables L34 lightmaps. |
| `pauseskybake` | Pause submission. |
| `resumeskybake` | Resume with compatible GPU history. |
| `cancelskybake` | Cancel further submission and keep accumulated samples. |
| `clearskybake` | Discard live results. The exported sidecar remains available. |
| `skybakestatus` | Read GPU counters explicitly and report initialized and converged texels, sample and AnyHit totals, progress, throughput and GPU payload size. |
| `saveskybake` | Queue an export of the completed atlas. |

The GPU traces a bounded batch each frame. A compute pass merges `GIObserveSample`, `GIAdaptiveObserve`, and `GIAdaptiveMerge` results into persistent FP32 means and luminance moments. Optional `GIAdaptiveConverged` checks use a minimum of 64 samples, at least 32 positive observations, a relative error threshold of 5%, and an absolute threshold of 0.0001. Black texels run to the requested sample target. When adaptive convergence stops a texel early, the CPU still advances the bounded page scan through the nominal target. Set `skybakeadaptive 0` and run `bakesky` to continue previously converged texels. Atlas publication copies means into RGBA16F, stores diagnostic values in RGBA32F, and uses L34 `lightmapdilation` sources for each chart’s border. Raw FP32 accumulation remains in GPU storage.

| Command | Display |
| --- | --- |
| `skybakedebug 0` | Baked preview off. |
| `skybakedebug 1` | World-space baked irradiance on covered geometry. Uses the same HDR encoding as the real-time irradiance diagnostic. |
| `skybakedebug 2` | Selected HDR atlas with a display curve. |
| `skybakedebug 3` | Sample count relative to target. |
| `skybakedebug 4` | Adaptive or target convergence for initialized texels. |
| `skybakedebug 5` | Luminance variance. |
| `skybakedebug 6` | Raw, nearest-sampled E/π RGB clamped to the display range. |
| `skybakedebug 7` | Pending, initialized and complete texels in blue, amber and green. |
| `skybakedebug 8` | L34 chart coverage and padding. |

Use `lightmapdebugpage N` to select an atlas page. Set `lightmapdebug 0` to hide the original L34 diagnostics during a baked comparison. The preview shaders load on demand.

## Manual validation

1. Load `coop justice`, then use `lighting 1; fullbright 0; hmm 0; lightmapdensity 8; lightmapatlassize 512; lightmappadding 2; lightmapdebug 0`. Use `skybakeadaptive 0; skybakesamples 16; bakesky; skybakedebug 1`. Record the console totals with `skybakestatus`. After each completion, enter `skybakesamples 64; bakesky`, then `skybakesamples 256; bakesky`, then `skybakesamples 1024; bakesky`. Inspect the same world location and atlas page at each target. Counts should grow from the previous target. Use `skybakedebug 5` for variance and `skybakedebug 7` for progress across pages.
2. In Justice, inspect exposed concrete, the EXIT doorway and the covered concrete room. On `coop flagstone`, repeat in the courtyard, a covered passage and near a static mapmodel that blocks the sky. Inspect both sides of thin walls and the edges of sloped surfaces. Look for unexplained bright texels in closed spaces, dark surface acne, and light from unrelated charts entering along the borders. Compare `skybakedebug 2` against `skybakedebug 8` on the same page. Repeat with `lightmappadding 4` to inspect chart-edge behavior.
3. Begin a fresh bake while looking away from the courtyard or interior. Fly to another part of the map, move the camera and resize the viewport while sampling. Confirm `skybakestatus` continues upward. Return to the initially hidden region and inspect the converged output. Pause with `pauseskybake`, move the camera and check that the sample count holds. Resume, then cancel and run `bakesky` again to verify completed samples survive cancellation.
4. For a demodulated comparison, set `lightingsky 1; lightingskyintensity 1; lightingskyvisibility 1; lightingskymask 1; lightingskysamples 256`. Compare from a fixed camera on a flat face with `lightingskydebug 0; skybakedebug 1`, then `skybakedebug 0; lightingskydebug 21`. Both display irradiance with the same HDR exposure and without material color. The baked world display converts E/π to E before passing it through the HDR encoding. Receiver normals and offsets can differ on bump-mapped surfaces. Restore `lightingskydebug 0` when done.
5. Move a point light and verify history survives. Change world geometry, layout density, a static cutout, or the sky source and verify incompatible samples are discarded. Change `lightingskyintensity` and the exposure while baking, then confirm accumulation continues. Verify that Justice and Flagstone each write a separate `.lmap` after completion. Use `saveskybake` to verify the retry path and check that the map’s `.ogz` is unaffected by export.

## Profiling and memory

Use `renderprofiler 1` before starting and inspect `rtprofiler`. The entries are **Sky bake receiver reconstruction (CPU)**, **Sky bake ray tracing**, **Sky bake accumulation**, **Sky bake adaptive convergence**, **Sky bake atlas update**, **Sky bake chart padding**, **Sky bake atmosphere distribution**, and **Sky bake GPU workload (sum)**. The sum uses the individual GPU stages. `skybakestatus` reports a wall-clock sampling rate between submitted batches and can wait for GPU counters when explicitly invoked.

GPU payload per allocated page is `48V + 16(V + P) + 24S²` bytes for `V` valid texels, `P` padding texels and page width `S`. That includes FP32 moments and work counters, the pixel-to-receiver records, RGBA16F sky output and RGBA32F diagnostics. At 512 × 512 with 100,000 valid texels and 50,000 padding texels, one page uses about 12.87 MiB. A default 4096-texel batch uses 512 KiB of input and scratch SSBOs, and the trace framebuffer texture uses 256 KiB. An active 512 × 512 export uses a 2 MiB pack buffer. The optional atmosphere proposal uses the existing 8,464-byte storage header and 32 KiB sketch texture. Shared scenery buffers, allocator overhead, diagnostic HUD textures and CPU scratch are additional. Hardware SSBO limits can require a smaller atlas page size.

The baker uses OpenGL 4.3, the existing TinyBVH path, and coverage-only material bindings on supported scenes. Scenes that exceed the conventional cutout sampler capacity require the renderer’s existing bindless support. Shader compilation, visual output, throughput, memory use on actual maps and Kepler driver behavior require manual validation.

## Implementation files

- `renderer/lighting/baking/skybake.cpp` owns commands, progressive page scheduling, GPU resources, status, and the sidecar writer. `config/glsl/lighting/baking/skybake.cfg` defines trace, accumulation and atlas publication programs.
- `renderer/lighting/baking/lightmap.cpp`, `lightmap.h`, `lightmapinternal.h`, `lightmapdebug.cpp`, and `config/glsl/lighting/baking/lightmapdebug.cfg` connect the atlas lifetime and debug views.
- `renderer/lighting/gi/gi.cpp`, `gi.h` and the GI `hitshading.cfg`, `importance.cfg`, `integrator.cfg`, and `path.cfg` share sky transport and binding code.
- `renderer/lighting/lighting.cpp`, `lighting.h`, and `sky.cpp` connect the frame update and the normalized environment. `raytracing.cpp`, `raytracing.h`, `materials.cpp`, and `internal.h` connect the static scene and occlusion changes. `profiler.cpp` and `profiler.h` register the GPU stages.
- Make, Code::Blocks, Visual Studio, and Xcode include the new C++ source.
