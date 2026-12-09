# L26 Russian Roulette and Adaptive Sampling

L26 adds Russian roulette to the existing diffuse GI integrator and an optional variance-based sampler for stationary progressive GI. Turn both off for the fixed-sample L25 transport reference. Compilation, runtime behavior, Kepler compatibility, image quality, and GPU timings require manual validation.

## Russian roulette

The local GLSL-PathTracer reference is [`PathTrace(Ray r)`](../GLSL-PathTracer/src/shaders/common/pathtrace.glsl#L285). Its roulette block runs after next-event estimation and the BSDF throughput update. [`RenderOptions::RenderOptions()`](../GLSL-PathTracer/src/core/Renderer.h) enables roulette by default with `RRDepth = 2`. [`Renderer::ReloadShaders()`](../GLSL-PathTracer/src/core/Renderer.cpp) passes those options as `OPT_RR` and `OPT_RR_DEPTH`.

At indirect depth `d`, the current hit contributes emission and applicable direct light, sky, and emitter samples before roulette can decide whether to trace the next segment. The existing diffuse BSDF update computes continuation throughput `T = T_in × f × cos(θ) / pdf_bsdf`. For an eligible continuation, use:

```text
q = min(max(T.r, T.g, T.b) + 0.001, 0.95)
u uniform on [0, 1)
if u >= q, end the path
otherwise continue with T / q
E[T_after] = q × (T / q) = T
```

Both defaults make the third loop iteration eligible. GLSL-PathTracer starts at depth 0 with the camera ray, while Sauerract starts at depth 1 with the first indirect ray from the G-buffer receiver. The comparison uses `>=` for the engine's half-open random interval. Roulette draws from a reserved per-depth dimension in the existing hashed sample sequence. The largest RGB channel protects saturated throughput, and bright continuations use the reference's 95% cap. Existing directional BSDF and light PDFs and MIS weights still apply. The selected continuation's conditional compensation acts on the throughput alone. A path reaching its depth limit ends before the roulette decision. A roulette stop exits the loop before another ClosestHit, material reconstruction, or lighting query.

## Progressive sampling and history

Each trace pixel keeps its linear HDR mean and actual accepted count in the existing RGBA32F history. A batch scratch texture and two ping-pong history attachments hold luminance M2, the positive-luminance sample count, peak luminance, and the convergence flag. The adaptive helpers work on radiance and counts, so the estimator can also be used with a future bake entry point.

For each accepted sample `x` with luminance `Y = dot(x, (0.2126, 0.7152, 0.0722))`, update the batch's mean and centered sum of squares. Merge the batch and history with the parallel Welford formula:

```text
n' = n + 1
mean' = mean + (x - mean) / n'
M2' = M2 + (Y - luminance(mean)) × (Y - luminance(mean'))

N = n_old + n_batch
mean_combined = mean_old + (mean_batch - mean_old) × n_batch / N
delta = luminance(mean_batch - mean_old)
M2_combined = M2_old + M2_batch + delta² × n_old × n_batch / N

variance = max(M2_combined, 0) / (N - 1)   for N > 1
SE = sqrt(variance / N)
tolerance = max(absolute_threshold, relative_threshold × luminance(mean_combined))
```

A pixel can converge when it has reached the minimum sample count, has at least `min(32, minimum_samples)` positive-luminance observations, and its mean luminance exceeds the absolute threshold. It must also have finite M2 and satisfy `max(2 × SE, peak_luminance / N) <= tolerance`. The peak term limits the influence of a single observed bright path. Near-black pixels and pixels that have only seen zero samples retain full sampling until the sample cap.

Converged pixels bypass the trace on 31 of every 32 updates. A hashed per-pixel phase distributes their periodic probes across updates. A probe can reopen the pixel when the updated statistics fail the criterion. Each update has a fresh range of sequence indices, including when a pixel skips updates or rejects an invalid sample. A skipped pixel keeps its mean and count. A configured target limits each adaptive pixel by actual accepted count and stops probes at that cap. At 0, the target uses the history's exact-count ceiling of 2²⁴.

Adaptive sampling uses the existing stationary progressive history invalidation for camera, geometry, material, lighting, sky, resolution, and integrator changes. Changing either sampling feature or an active feature's parameters resets history. Exposure, tone mapping, and `ptgiintensity` are display controls and preserve linear HDR history. Existing temporal reconstruction, analytical validation, and isolated technique profiling use their own paths.

Adaptive stopping uses the observed signal to decide how often to sample it. At a finite budget this can bias the pixel mean, especially for rare, high-energy paths that the first batch misses. Periodic probes can discover those paths, but the variance, estimated error, and observed peak are still estimates from finite data. Use fixed sampling for reference images and quantitative energy comparisons. The adaptive defaults and 32-update probe cadence are provisional.

## Console controls

| Persistent variable | Default | Range | Purpose |
|---|---:|---:|---|
| `girussianroulette` | 1 | 0–1 | Enable roulette |
| `girussianroulettestart` | 3 | 1–16 | First completed indirect depth eligible for roulette |
| `giadaptive` | 0 | 0–1 | Enable adaptive stationary progressive sampling |
| `giadaptiveminsamples` | 64 | 2–16,777,216 | First actual sample count eligible for convergence |
| `giadaptivethreshold` | 0.02 | 0–1 | Relative error tolerance |
| `giadaptiveabsthreshold` | 0.0001 | 0–16 | Absolute tolerance in linear HDR luminance |
| `ptgidebug` | 0 | 0–30 | GI display mode |

| Existing control | Default | Range |
|---|---:|---:|
| `ptgi` | 0 | 0–1 |
| `ptgibounces` | 4 | 1–16 |
| `ptgisamples` | 1 | 1–64 |
| `ptgiresolution` | 0.25 | 0.25–1 |
| `ptgiaccumulate` | 1 | 0–1 |
| `ptgitemporal` | 0 | 0–1 |
| `ptgitemporalframes` | 128 | 1–128 |
| `ptgiintensity` | 1 | 0–16 |
| `gienvimportance`, `giemissiveimportance` | 1 | 0–1 |
| `ptgistatic`, `ptgistats` | 0 | 0–1 |
| `ptgitargetspp` | 0 | 0–16,777,216 |
| `ptgiestimator` | 0 | 0–2 |
| `ptgiprofile` | 0 | 0–5 |
| `ptgivalidate` | 0 | 0–4 |
| `ptgidebugbounce` | 1 | 0–16 |
| `ptgidebugsource` | 0 | 0–5 |

## Manual comparisons

Start with a stationary view that includes a bright bounce surface and a shaded diffuse receiver. Keep the same view, lights, materials, resolution, sample batch size, and exposure across runs. Allow shader and BVH preparation to finish, then reset each run.

```text
lighting 1; lightingsky 1; ptgi 1
eyeadaptation 0; exposure 1; tonemap 2; bloom 0; tqaa 0
ptgitemporal 0; ptgiaccumulate 1; ptgiprofile 0; ptgivalidate 0; ptgiestimator 0
ptgiresolution 1; ptgisamples 1; ptgiintensity 1; ptgidebug 0
renderprofiler 1; renderprofilerhistory 120
```

### Roulette at equal sample counts

Run each line separately and wait for the nominal count to reach the target before capturing. Use `ptgidebug 11` or `ptgipixel <x> <y>` to verify actual counts in the compared regions. Increase the target if the two captures still show visibly different noise.

```text
ptgibounces 4; ptgitargetspp 1024; giadaptive 0; girussianroulette 0; gireset
ptgibounces 4; ptgitargetspp 1024; giadaptive 0; girussianroulette 1; girussianroulettestart 3; gireset
```

Repeat the pair with `ptgibounces 8` and `ptgibounces 16`. Compare roulette OFF and ON at each depth. Use `ptgidebug 1` for GI with the receiving material and `ptgidebug 3` for the demodulated HDR history. With fixed exposure, compare mean brightness and color in diffuse regions, including a saturated bounce and a region lit mainly by multiple reflections. Check that the fixed-sample 4-, 8-, and 16-bounce images show the expected propagation before comparing roulette. Use `ptgidebug 5` to locate higher-bounce contribution and capture the accumulated image in mode 1 or 3 for the energy comparison.

### Adaptive sampling at equal GPU time

Keep the same depth and roulette state for both runs. Use an open target so periodic probes continue. Run each line separately:

```text
ptgibounces 8; ptgitargetspp 0; girussianroulette 1; giadaptive 0; ptgistats 0; gireset
ptgibounces 8; ptgitargetspp 0; girussianroulette 1; giadaptive 1; giadaptiveminsamples 64; giadaptivethreshold 0.02; giadaptiveabsthreshold 0.0001; ptgistats 0; gireset
```

Choose a common budget such as 1,000 ms of GPU time. Use `ptgireport` and capture each image when resolved **trace + accumulation** time first reaches that budget. Record the actual totals and resolved update counts, since GPU timing arrives asynchronously. Compare noise and brightness with each other and with a longer fixed-sample reference. For roulette throughput at equal GPU time, repeat this procedure with `giadaptive 0` and switch `girussianroulette` between 0 and 1. Keep the depth fixed within each pair.

### Premature convergence and history

- With adaptive sampling active, use `ptgidebug 30` to find green pixels and `ptgidebug 11` or `ptgipixel <x> <y>` to inspect counts. Check that difficult pixels keep sampling while stable ones advance on their scheduled probes. Inspect dark corners and receivers lit through narrow openings or by small emitters.
- Compare those locations against a longer fixed-sample image at the same camera and exposure. A persistent dark or bright patch that turns green early and disagrees with that reference is a premature-convergence candidate. Try `giadaptiveminsamples 256; giadaptivethreshold 0.01; gireset` and repeat. Keep the target open to observe a periodic probe reopening a pixel after a high-energy sample.
- With open-ended progressive accumulation, change `exposure 2`, `tonemap 3`, or `ptgiintensity 0.5` and inspect the same pixel. Counts should carry through. Restore `exposure 1; tonemap 2; ptgiintensity 1` for comparisons. Move the camera or change a traced light or material and check the reset reason and restarted counts.

## Debug commands

Path displays describe the current trace update. A pixel skipped by adaptive sampling has no current path display. For path inspection across the whole receiver, use `giadaptive 0`. Set `ptgidebugbounce <0–16>` and `ptgidebugsource <0–5>` where applicable. Source indices are local analytic, sky NEE, sky escape, sun, emissive NEE, and emissive hit in that order.

| Command | Display |
|---|---|
| `ptgidebug 0` | Normal composite |
| `ptgidebug 1` | GI only with native receiving material |
| `ptgidebug 2` | Raw single-update demodulated GI |
| `ptgidebug 3` | Accumulated demodulated GI |
| `ptgidebug 4` | First-hit contribution |
| `ptgidebug 5` | Higher-hit contributions |
| `ptgidebug 6` | Actual indirect surfaces hit, divided by the bounce limit |
| `ptgidebug 7` | Last RGB path throughput |
| `ptgidebug 8` | Environment contribution |
| `ptgidebug 9` | Emission contribution |
| `ptgidebug 10` | Invalid samples in magenta |
| `ptgidebug 11` | Actual accepted count, displayed as log₂(1 + count) / 16 |
| `ptgidebug 12` | Selected bounce contribution |
| `ptgidebug 13` | Selected bounce direct lighting |
| `ptgidebug 14` | Selected technique PDF, BSDF PDF, and delta indicator |
| `ptgidebug 15` | Selected technique MIS weight, selection PDF, and conditional PDF |
| `ptgidebug 16` | Peak per-update luminance of total, environment, and emission |
| `ptgidebug 17` | Environment proposal density |
| `ptgidebug 18` | Environment sample direction |
| `ptgidebug 19` | Environment sample PDF |
| `ptgidebug 20` | Emissive surface classification |
| `ptgidebug 21` | Emissive selection density at the hit |
| `ptgidebug 22` | Emissive sample position scaled by world size |
| `ptgidebug 23` | Emissive selection probability |
| `ptgidebug 24` | Selected emitter or environment visibility |
| `ptgidebug 25` | Selected source contribution |
| `ptgidebug 26` | Termination reason. Red roulette, blue depth limit, green miss, yellow surface or rejected continuation, magenta invalid. Colors average over the update. |
| `ptgidebug 27` | Last evaluated survival probability, white if roulette was never evaluated |
| `ptgidebug 28` | Progressive luminance variance, logarithmic |
| `ptgidebug 29` | Progressive standard error, logarithmic |
| `ptgidebug 30` | Green converged, red unconverged, black no accepted history or adaptive statistics unavailable |

Use one sample per update to inspect individual path terminations. Modes 28–30 use `giadaptive 1; ptgiaccumulate 1; ptgitemporal 0`. `ptgipixel <x> <y>` reads exact mean RGB and count, followed by adaptive M2, positive-sample count, peak luminance, and the convergence flag when available. Coordinates refer to the trace grid with the origin at the lower left.

## Profiling and memory

- **GI path tracing** includes adaptive gating and batch statistics when adaptive is active. **GI progressive accumulation** is the fixed merge pass. **GI adaptive accumulation** is the adaptive merge and convergence pass. The two accumulation entries are mutually exclusive. Their difference at a matched workload estimates added merge cost. The trace entry already includes the in-shader gate, so avoid adding separate estimates for it to the measured trace time.
- **GI post-target preview trace** is the fixed-sample preview after the target, outside the accumulated budget. Distribution builds, upsampling, and native composition have their own profiler entries. Use `rtprofiler` for per-pass timing and `ptgireport` for cumulative progressive timings.
- `ptgistats 1; ptgireport` reports generated paths, ClosestHit and AnyHit calls, mean and maximum path length, termination counts, active and converged trace pixels, and mean accepted samples per eligible pixel. An active pixel submitted sampling in the current update, so a converged pixel can also be active when it probes. Take counter snapshots separately from timing comparisons. `ptgireport` with counters enabled and `ptgipixel` perform explicit diagnostic readbacks.
- Adaptive sampling adds three RGBA32F textures, **48 bytes per trace pixel**, or about **94.9 MiB** at a 1920 × 1080 trace and **5.9 MiB** at 480 × 270. Optional counters use 16 additional bytes in the existing distribution buffer. Debug views use the existing RGBA32F diagnostic target.
- The adaptive path still draws full-screen trace and accumulation passes, even with mostly converged pixels. Pixel-level skips reduce traversal calls, while divergence and memory traffic can limit GPU time savings. The default thresholds, optional counter cost, visual agreement, and performance on Kepler need measurement.
