# L37.13 — Baked directional lighting for models

A completed, compatible probe volume selects baked indirect lighting for the main Physical lighting view. World geometry uses the existing baked lightmap pass. Opaque and alpha-tested models sample the probe volume using their G-buffer normals and world positions. First-person weapons and the first-person body use the player's eye position lowered by two Cube units as a stable sampling position. The new MSAA probe signal is evaluated at each covered model sample.

In this mode, the renderer skips PTGI, its accumulation and reconstruction passes, real-time sky visibility and sky reconstruction, and legacy radiance-hint updates. Direct lighting, including dynamic lights and shadows, and hybrid SSR/RT reflections continue through the existing paths. Missing probe support leaves the model on existing direct, ambient and emissive lighting. The same baked-only policy applies to holes in world-lightmap coverage. Disable `giprobes` to restore the previous runtime selection.

## Bake and inspect

1. Load a map in Physical lighting mode. Enter `lighting 1; lightmaps 1; lightingsky 1; giprobes 1; giprobesdebug 0`.
2. Run `bakesky` and `bakegi`. Use `skybakestatus` and `gibakestatus` to check completion. `bakeprobes` can also be queued while those bakes finish.
3. Enter `giprobebakemode 0; giprobesspacing 64; giprobesamples 256; bakeprobes`. Use `probebakestatus` to check progress and, when complete, count valid probes, primary rays, additional queries, atlas hits and fallback paths.
4. Enter `giprobesdebug 2` for logical positions, actual positions, relocation lines and invalid probes. Enter `giprobesdebug 5` to inspect model coverage. Return to `giprobesdebug 0` for normal lighting.
5. Use `saveprobes` to write the map's probe cache and `loadprobes` to restore it with matching source lightmaps. The current lightmap bake implementation needs those sources available in memory before a probe cache can be loaded. `clearprobes` clears the in-memory volume.

| Control | Range | Default |
| --- | --- | --- |
| `giprobes` | 0–1 | 1 |
| `giprobesspacing` | 8–256 Cube units | 64 |
| `giprobesamples` | 16–4096 samples per probe | 256 |
| `giprobebatchsize` | 1–4096 probes per rendered batch | 128 |
| `giprobebakemode` | 0 lightmap-assisted, 1 independent path-traced reference | 0 |
| `giprobesvisibility` | 0–1 | 1 |
| `giprobesintensity` | 0–16 overall model probe gain | 1 |
| `giprobesdebug` | 0–9 | 0 |

Model probes follow `skybakeintensity` for the sky term and `gibakeintensity` for the GI term. `giprobesintensity` multiplies both terms and applies to the model irradiance views and probe spheres. These controls take effect immediately without rebaking. The coverage and weight views are independent of intensity.

`bakeprobes` starts a fresh job, `pauseprobebake` and `resumeprobebake` control that job, and `cancelprobebake` discards its work. A sweep visits every allocated probe and submits up to four directions per probe per visit. Spacing and mode changes clear the current volume, and sample-count changes apply when the next job allocates. Changes to static geometry, material or lightmap sources invalidate incompatible work. The probe volume is published only after both source lightmaps have completed and the final probe batch has finished.

| Debug mode | Display |
| --- | --- |
| 1 | Original lattice centers |
| 2 | Actual centers, relocations and rejected bake results |
| 3 | Model sky irradiance |
| 4 | Model indirect GI irradiance |
| 5 | Model probe coverage |
| 6 | Combined model sky and GI irradiance |
| 7 | Model interpolation weight after facing and visibility |
| 8 | Directionally shaded sky irradiance spheres |
| 9 | Directionally shaded GI irradiance spheres |

## Placement, transport and evaluation

Placement seeds the sparse lattice from authored chart receivers, player starts and static mapmodels. It walks outward from world receivers along their authored geometric normal and checks octree occupancy and clearance through `lookupcube` and `raycube`. A blocked cell center may move toward a free receiver seed inside the same cell. The bake rejects locations with a high fraction of back-face world hits or near hits. Only allocated cells occupy the runtime open-addressing grid. The current job caps placement at 65,536 probes.

The bake reuses the static TinyBVH scene, including the default CWBVH traversal, through `GIQuery`, and uses `GIEnvironment`, `GIHitMaterial`, `GIDirect`, `GIIntegrate` and `physicalModulateDiffuse`. Each direction is traced to the closest hit using the static world and static-model masks. The lightmap lookup keys authored triangles by material ID and three sorted positions quantized to one eighth of a Cube unit. It checks the full key on hash collisions, reorders the hit barycentric weights to match, finds a chart containing the interpolated atlas UV, and returns the UV and page. HMM-generated geometry is excluded from that lookup. The assisted bake uses the published filtered Sky Lighting and GI pages where available, with raw pages when filtering is disabled or fails.

A miss contributes to the environmental sky coefficients. A lightmapped hit contributes emitted radiance when the material owns emission, sampled static direct light, and the sum of baked sky and GI multiplied by the hit material's diffuse response. The environment uses the shared solar disk exclusion. Missing lightmaps, uncharted or invalid texels, and static models use `GIIntegrate` during baking. The assisted estimate uses one local analytic light draw plus the sun per first hit and reuses diffuse irradiance already integrated at the hit. It inherits the atlas resolution, filtering and diffuse transport approximations. It does not reconstruct view-dependent specular transport from the atlases.

For each RGB signal, the orthonormal SH L2 projection is `C_lm = (4π / N) Σ L(ω_i) Y_lm(ω_i)`, with sphere sampling PDF `1/(4π)`. Each probe accumulates signed coefficients in FP32. Finalized coefficients are stored as signed FP16. Runtime blends the coefficients using normalized valid weights and evaluates `E(n)/π = Σ C_lm × Y_lm(n) × k_l`, where `k_l` is 1, 2/3 or 1/4 for bands zero, one and two. It clamps reconstructed negative irradiance per signal and applies the receiving diffuse response once. The existing screen-space AO does not further attenuate probe irradiance.

Eight neighboring cells provide candidate probes. Weights combine trilinear support, receiver facing and the actual probe position. Six signed-axis bins store first and second distance moments from the bake rays. At lookup time, the directional moments reduce support for receivers beyond the estimated visibility range. A zero result with valid weights is valid dark lighting. These moments are approximate, especially at thin walls or doorways near a cell boundary.

## Storage and profiling

A finalized GPU probe record is 160 bytes, with a 16-byte position and validity vector, 112 bytes of packed coefficients and diagnostics, and 32 bytes of packed visibility moments and hit counters. The sparse hash uses 16 bytes per bucket at a maximum 50% load. For 10,000 probes the volume and grid use about 2.03 MiB. Bake-time FP32 scratch adds 400 bytes per probe. Assisted baking also stages 16 bytes per atlas pixel across the two RGBA16F signals, plus 48-byte triangle-table buckets and 48-byte chart entries. Atlas staging is capped at 512 MiB and released when the bake completes. The exact MSAA model signal uses a separate RGBA16F target with eight bytes per sample.

The map-relative cache uses the lightmap tools' map naming and stream conventions. It adds a 40-byte versioned header and 172 bytes per probe, or about 1.64 MiB for 10,000 probes. Cache compatibility checks map CRC, the selected lightmap texels, static materials and lights, and relevant bake settings. Cache I/O and the detailed status command perform explicit readbacks. Routine rendering samples GPU-resident buffers.

Use `renderprofiler 1` and `rtprofiler` for AVG, P95 and P99. Look for **Baked probe placement (CPU)**, **Baked probe lightmap staging**, **Baked probe tracing and SH accumulation**, **Baked probe lookup**, and the existing Physical lighting and HDR composition entries. BVH traversal, hit shading, fallback transport and SH accumulation run inside the same bake pass. The status command exposes the atlas hit and fallback counts instead of timing those branches separately.

## Manual validation

- On both Justice and Flagstone, run the bake sequence above. Walk an animated player through an indoor/outdoor transition and between floors, and inspect nearby pickups and mapmodels. Check a third-person weapon and a first-person weapon while turning and moving. A moving weapon should retain the room's lighting and respond to its changing normal.
- At a doorway or thin wall, compare `giprobesvisibility 0` and `giprobesvisibility 1` with `giprobesdebug 5` and `giprobesdebug 7`. Check the shadowed side of the wall, then move through the opening. Use mode 2 to inspect which probes were placed or relocated.
- At a fixed viewpoint and exposure, rebake at `giprobesspacing 32`, `64` and `128`, using 256 samples per probe each time. At spacing 64, rebake separately at `giprobesamples 64`, `256` and `512`. Compare lookup stability, coverage and memory from `probebakestatus`.
- Compare `giprobebakemode 0; bakeprobes` against `giprobebakemode 1; bakeprobes`, holding spacing, samples and exposure fixed. Use model debug modes 3, 4 and 6. The reference mode can take longer and shares the same placement and runtime interpolation.
- Finish all bakes and set `ptgi 1; giprobes 1; giprobesdebug 0; giworlddebug 0`. Use a fresh profiling capture to check that GI path tracing, GI temporal, SVGF, GI checkerboard reconstruction, GI upsampling and sky trace/reconstruction entries have no new work. Verify direct shadows and reflections in the same scene. Toggle `giprobes 0` for the previous renderer path. If `lightmapbakepreview 1` is set, that preview continues to own world indirect lighting when probes are disabled.
- Compare MSAA off and on at a model/world silhouette. Check the first-person weapon with hybrid reflections both enabled and disabled.

Progressive work publishes a completed volume only. World and model receivers lacking bake coverage use the non-ray-traced fallback, translucent models remain on their existing transparent shading path, and the assisted bake needs enough texture and shader storage capacity for the current map. Shader compilation, runtime behavior and performance still need manual verification.
