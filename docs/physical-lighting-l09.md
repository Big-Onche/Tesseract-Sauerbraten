# L09 Physical extended light emitters

The F3 light editor exposes sphere radius, disk radius, rectangle width and height, and orientation. The light attributes panel controls RGB and influence radius. The intensity field uses the existing relative light intensity, and **Two-sided emission** applies to standalone disks and rectangles. The emitter wireframe shows the oriented surface and emission direction inside the separately drawn influence volume.

`lighting 1` selects Physical Lighting. `lightingarea` defaults to 1 and controls standalone planar emitters in the Physical opaque pass. L07 spherical point lights and L08 disk spot apertures retain their existing `lightingpoint` and `lightingspot` controls. `lightingsamples` defaults to 1 and supports up to 64 samples. A zero-radius sphere uses the deterministic point path. A standalone disk or rectangle with zero emitting area contributes zero. Positive dimensions use a numerical floor of one microunit.

## Emission and visibility

The existing L03 relative intensity scale defines the reference directional intensity `I = relative intensity × 0.5 × π × 64²`. A standalone sphere, disk or rectangle uses total exterior power `Φ = 4πI`, with linear RGB applied per channel. A sphere uses area `4πr²` and radiance `I/(πr²)`. A disk uses area `πr²`, and a rectangle uses area `width × height`. A Lambertian plane uses radiance `Φ/(π A s)`, where `s` is the number of emitting sides. Changing dimensions preserves power, and enabling both planar sides divides that power equally between them. The sphere retains the L07 interior convention, which samples the far surface over the full sphere for interior receivers.

The sphere sampler draws directions uniformly over the visible solid-angle cap outside the sphere and intersects the actual surface. The shared planar sampler draws disks with `r√u` and azimuth `2πv`, and rectangles with independent uniform offsets over their two dimensions. The planar solid-angle PDF is `d²/(A |cos θₑ|)`. Back-facing one-sided samples, degenerate distances, and unusable PDFs contribute zero. Dividing radiance by the PDF accounts for foreshortening and inverse-square falloff once. The existing center-based influence fade applies independently of source dimensions.

Spot apertures share the planar sampler. Their L08 cone-weighted radiance keeps the original peak directional intensity and angular profile. Sun, punctual lights, spot apertures and generalized area lights share the opaque light loop, the CWBVH AnyHit call site, and the diffuse and specular BRDF. Each ray ends at the sampled emitter position and uses the existing offset and static/dynamic masks. The mean includes every requested sample, including invalid or occluded ones. The opaque material decoder still reads the existing G-buffer, which carries roughness and specular strength and has no metallic channel.

## Storage and editing

The std430 light record stays at 96 bytes. Planar records reuse the existing dimension, quaternion and cone lanes for emitter dimensions, orientation, normal, enclosing radius and inverse area. Disk and rectangle candidates reuse the 64×64 screen tiles, followed by influence, sidedness, horizon and conservative contribution bounds in the shader. Finite sphere candidates reuse the L07 culling and sampling. Area emitters have no dedicated render pass, visibility kernel or GPU buffer.

Map saves write the existing version-1 `.lit` sidecar when extended settings are present or the map already has a sidecar. Older sidecars default to one-sided planar emission. The OGZ entity layout is unchanged. Coop map transfers embed optional light settings after the standard map data. Live coop edits relay the emitter parameters through the existing edit channel. Shape, sidedness and intensity edits mark the affected GPU records dirty and participate in undo and redo. In Physical mode, the Legacy atlas can still support translucent and other existing consumers. Opaque Physical area shadows use AnyHit.

## Diagnostics

| `lightingareadebug` | View |
|---:|---|
| 0 | Normal shading |
| 1 | Influence volume |
| 2 | Projected source geometry and planar orientation |
| 3 | Relevant emitters per pixel |
| 4 | Raw visibility |
| 5 | Diffuse contribution |
| 6 | Specular contribution |
| 7 | Early rejection |
| 8 | Shadow ray length |
| 9 | Traversal work and counters |
| 10 | Emitted radiance after influence fade |
| 11 | Sample PDF |

`lightingsamplingdebug 1` shows sampled surface positions for the selected GPU light slot. `lightingstats` reports registered spheres, disks and rectangles. In area debug mode 9, `lightingvisibilityreport` gives evaluated and rejected candidates, issued rays, visible and occluded samples, and samples discarded for geometry or negligible contribution. The diagnostic shaders are built on demand.

## Cold compilation

Matched 960×540 captures on a GeForce RTX 2070 with NVIDIA 621.47 used eight overlapping radius-eight spheres, four samples and an indoor fixture with 1,672 static triangles. Reflections, sunlight, particles, ambient occlusion and volumetrics were off. Engine binary use was disabled, the processes requested driver disk-cache disablement, and both shader links recorded nonzero driver waits.

| Measured interval | Before L09 | With L09 |
|---|---:|---:|
| Untraced direct build | 0.900 s | 1.104 s |
| Visibility worker build | 1.818 s | 1.978 s |
| Physical Lighting initialization | 3.009 s | 3.367 s |
| First bind and completed draw | 0.728 s | 0.814 s |
| Fused opaque GPU AVG / P95 / P99 | 6.92 / 7.09 / 7.25 ms | 6.72 / 6.98 / 7.07 ms |

Initialization plus first draw took 4.181 seconds with L09. The normal visibility fragment grew from 105,277 to 108,738 bytes. Each cold run submitted one direct program and one visibility program. Editing source shape, dimensions, orientation, sidedness or sample count uses runtime data.

## GPU benchmarks

`renderprofiler 1` and `rtprofiler` report AVG, P95 and P99 for the fused opaque draw. The area timer includes G-buffer reads and shared shading. When punctual lights, spots or sunlight contribute in the same draw, the profiler labels their shared timing accordingly.

The [41 captures at 1920×1080](physical-lighting-l09-bench.csv) cover one and eight lights, spherical radius 2 or 24, small and large disks and rectangles, a 96×2 elongated rectangle, punctual equivalents and internal blockers. The floor used a specular material. The roughness scale varied from 0.3 to 3.5. The tests used the same RTX 2070 and a 32-frame profiler history, with other major lighting workloads disabled. Each capture used zero local atlas texels.

| Emitter | Lights | Samples | AVG (ms) | P95 (ms) | P99 (ms) |
|---|---:|---:|---:|---:|---:|
| Point | 1 | 1 | 1.11 | 1.12 | 1.12 |
| Sphere, radius 24 | 1 | 1 | 1.17 | 1.19 | 1.19 |
| Disk, radius 24 | 1 | 1 | 1.20 | 1.21 | 1.22 |
| Rectangle, 48×24 | 1 | 1 | 1.20 | 1.21 | 1.22 |
| Rectangle, 96×2 | 1 | 1 | 1.21 | 1.22 | 1.44 |
| Sphere, radius 24, indoor | 8 | 64 | 338.44 | 342.23 | 342.51 |
| Disk, radius 24, indoor | 8 | 64 | 191.32 | 194.75 | 196.37 |
| Rectangle, 96×2, indoor | 8 | 64 | 207.22 | 209.76 | 211.48 |

Higher sample counts increase traversal work substantially on the overlapping indoor fixtures.

## Verification

The Windows client built with MinGW. The build fixes a mistyped shader cache type and links the bundled Windows zlib import library. Local editor tests restored a rectangle through undo and redo and round-tripped dimensions, orientation, sidedness and intensity through normal map saves and coop map transfers. A loopback host and peer transferred a rectangle, then synchronized live edits to a two-sided disk and its intensity.

Fixed-frame captures tested sphere, disk and rectangle shadows. Switching from 64×4 to 4×64 rotated the elongated highlight on a glossy floor. A reversed one-sided rectangle produced no direct floor light. Enabling two-sided emission restored the floor contribution. Shape, orientation, sidedness, sample count and enable-state edits kept the BVH revision at 3. Geometry edits advanced it. An opt-in diagnostic frame counted 213,427 evaluated candidates, 166,695 early rejections, 212,009 rays, 195,545 visible samples, 16,464 occluded samples and 1,418 discarded samples.

A separate numerical check recovered the analytic axial diffuse irradiance of a uniformly emitting disk from microunit to large radii. For a 96×2 rectangle, the mean from 65,536 draws stayed near 0.00188 across sample batches of 1, 4, 16 and 64. The batch standard deviation fell from 0.00119 to 0.00015.

In the disk visibility regression, inserting a blocker beyond the emitter changed the selected floor region by 0.032 mean 8-bit channel values. Putting the blocker between the disk and the receiver changed that region by 16.86. With the camera aimed down and an occluder above it, average floor values dropped from 46.16 to 19.33. Disabling the disk left zero local atlas texels in Physical mode. Toggling `lightingarea` in Legacy changed the matched frame by less than 0.001 mean 8-bit channel values. The test also rendered Physical sunlight with a finite spotlight and activated Bindless Hybrid FullRT reflections. The runtime captures reported no OpenGL errors.

## Source changes

| Files | Change |
|---|---|
| `renderer/lighting/area.cpp`, `lighting.h`, `lights.cpp`, `lighting.cpp`, `point.cpp` | Emitter packing, runtime controls, tile bounds and shared visibility selection |
| `config/glsl/lighting/area.cfg`, `sampling.cfg`, `spot.cfg`, `point.cfg`, `common.cfg`, `lights.cfg`, `visibility.cfg` | Unified sampling, finite endpoints, area dispatch and diagnostics |
| `renderer/lighting/direct.cpp`, `shadows.cpp`, `renderer/profiler.*`, `engine/renderlights.cpp` | Fused profiler scopes, lazy diagnostic counters and atlas decisions |
| `engine/world.cpp`, `worldio.cpp`, `lightfile.h`, `game/client.cpp`, `entities.cpp`, `game.h`, `shared/ents.h`, `iengine.h`, `igame.h`, `config/ui/lightshape.cfg` | Editor, map persistence, undo and coop synchronization |
| `Makefile`, Visual Studio, Code::Blocks and Xcode projects, `engine/shader.cpp` | Build integration and Windows build fixes |
