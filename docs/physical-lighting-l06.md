# L06 Ray-traced sunlight

Set `lighting 1` to use Physical lighting for opaque surfaces. `lightingsun` defaults to 1 and controls the Physical sun. `lightingsunangularradius` defaults to 0.266 degrees and accepts values from 0 to 90 degrees. `lightingsamples` controls the number of solar disk samples and defaults to 1. A radius of zero uses the center direction and one deterministic ray regardless of the sample count.

The directional record follows the existing map sun or moon direction, RGB tint and intensity. The uploader uses the same engine-linear RGB weights as L03 and multiplies the map intensity by π to obtain perpendicular irradiance. Map edits update this record through ordinary light storage synchronization. The shared scene registers as a consumer when Physical lighting is active, independently of the sun settings. The Physical opaque path uses its own solar visibility. Eclipse visibility and masked solar disks remain in the Legacy consumers.

For a disk with half-angle θ, the sampler draws uniformly in solid angle Ω = 2π(1 − cos θ). Its PDF is 1/Ω and its incident radiance is the perpendicular irradiance divided by Ω(1 + cos θ)/2. Dividing by the PDF and multiplying by the sampled cosine preserves perpendicular irradiance across radii. The BRDF and AnyHit ray use the same sampled direction. Occluded and rejected samples contribute zero and stay in the sample average. Wider emitters can change the shape of specular highlights and grazing-angle illumination.

## Receivers and occluders

The opaque pass evaluates the L03 diffuse and GGX terms in linear HDR, using the G-buffer shading normal and decoded roughness. The shared BRDF supports metallic inputs. The existing raster G-buffer encodes Legacy dielectric materials and supplies zero metallic weight. Material authoring needs a distinct metallic input before authored metals can reach this path.

Sunlight uses the world and instance masks of the shared TinyBVH traversal. In its default CWBVH layout it covers authored world triangles, static map models and supported dynamic models, characters, ragdolls and bouncers. Dynamic coverage follows the existing instance capture rules, pose support and triangle limits. Off-screen occluders participate when present in the shared scene. Solar rays use a practically unbounded interval, independent of the camera far plane and the CSM distance.

The material-aware AnyHit path filters invisible faces and tests cutout coverage. Opaque hits exit traversal without reconstructing a material or surface. The shared geometry-only fallback treats stored triangles as solid when cutout coverage resources are unavailable. Partial transmission remains outside this milestone.

The ray origin uses the derivative geometric normal and the shared coordinate-scaled offset. Its error bound includes quantization of the stored depth and cancellation in the inverse homogeneous transform. HMM receivers reuse the G-buffer’s authored-position offset when supported. The shadow origin and geometric normal then follow the authored surface, while shading follows the displaced receiver. The origin bias accounts for rounding of the half-float offset. HMM-generated triangles remain excluded from the BVH. Mixed derivatives at geometry discontinuities, far receivers at grazing angles and hardware without the HMM offset attachment can still produce contact errors. Invalid receivers and negligible samples are rejected before traversal. Opaque direct solar light is withheld while the shared scene or a usable visibility shader is unavailable.

## Legacy cascades

`lighting 0` keeps the Legacy CSM path. In Physical views, the opaque shader does not sample the Legacy shadow atlas. CSM generation remains available to volumetrics, lit GPU particles, radiance hints, transparent geometry including water and glass, and ray-traced reflection hit shading. Atlas debug and separate Legacy views such as minimaps also retain access. If the persistent consumers are disabled, the renderer checks for visible transparent receivers after the opaque pass and skips CSM generation when none are present. The atlas itself is shared with local lights.

## Diagnostics and profiling

The sun debug variants compile on demand. Set `lightingsundebug 0` for normal rendering.

| Mode | Output |
|---|---|
| 1 | Binary visibility along the center direction |
| 2 | Raw stochastic visibility, averaged over the configured samples |
| 3 | Diffuse solar contribution |
| 4 | GGX solar contribution |
| 5 | Direction of the selected shadow ray encoded as RGB |
| 6 | Traversal complexity, with node visits in red and triangle tests in green |
| 7 | Rejected sample fraction in orange |
| 8 | Magenta where an unoffset ray is occluded and the offset ray is clear |
| 9 | Raw stochastic visibility with query counters |

`lightingsamplingindex` selects the sample for modes 5 and 8. `lightingsamplingframe` can freeze the sample sequence. Modes 6 and 9 enable counters. Run `lightingvisibilityreport` for executed, rejected, visible and occluded queries from the most recent instrumented draw. Ordinary rendering uses no counter buffer or atomic instrumentation.

Enable `renderprofiler 1` and run `rtprofiler` for AVG, P95 and P99 GPU times. **Physical Sun + opaque direct** is the fused opaque draw, including solar sampling, visibility, BRDF evaluation and the rest of the opaque lighting work. **Legacy CSM** measures cascade generation. The profiler cannot isolate solar sampling or visibility in the normal draw. `lightingsun 0` provides a fused opaque baseline without solar queries.

## 1920×1080 GPU benchmark

Measurements use an RTX 2070, NVIDIA 621.47, CWBVH, one full-resolution opaque sample per pixel, VSync off and a 30-frame profiling window. Each scene uses the same fixed camera and renderer settings for every measured configuration. Reflections, volumetrics and GPU particle lighting were disabled for the timed runs. Values below are AVG / P95 / P99 in milliseconds.

| Backend and configuration | Open floor | Floor under a solid roof | Abbey |
|---|---:|---:|---:|
| Legacy direct | 0.09 / 0.10 / 0.10 | 0.13 / 0.49 / 0.50 | 0.23 / 0.23 / 0.23 |
| Legacy CSM | 0.04 / 0.05 / 0.09 | 0.04 / 0.04 / 0.04 | 0.42 / 0.63 / 2.50 |
| Physical hard, 1 ray | 1.41 / 1.40 / 1.81 | 1.43 / 1.74 / 1.75 | 4.54 / 4.83 / 4.83 |
| Physical 0.266°, 1 sample | 1.41 / 1.42 / 1.42 | 1.33 / 1.65 / 1.82 | 4.75 / 5.20 / 5.40 |
| Physical 0.266°, 4 samples | 2.05 / 2.06 / 2.07 | 2.32 / 2.59 / 2.72 | 12.89 / 13.18 / 13.19 |
| Physical 0.266°, 16 samples | 6.40 / 6.79 / 6.79 | 7.01 / 7.04 / 7.05 | 44.21 / 45.37 / 45.41 |
| Physical 0.266°, 64 samples | 22.98 / 23.97 / 24.32 | 25.83 / 26.18 / 26.19 | 166.58 / 170.13 / 170.53 |

Both floor tests used a static edit-mode camera at (512, 512, 526.05), yaw 0°, pitch 0°. The open floor reported 993,730 visible rays and zero occlusion. Adding the roof occluded 993,728 of 993,730 rays and exercised occluders outside the camera view. CSM generation was skipped during the Physical floor tests.

The Abbey camera was at (1676, 1044, 1014.02), yaw 84°, pitch 0°. At one disk sample Abbey reported 1,080,544 queries, 676,086 rejected samples, 904,728 visible rays and 175,816 occluded rays. The hard sun executed about 1.08 million queries both at sample count 1 and at 64. Disabling the Physical sun produced zero queries. Editing the sun’s direction and scale left the full, partial, BLAS and TLAS update counts unchanged.

The normal visibility shader’s cold compile took about 34 seconds for the opaque-only scene and 75 seconds for Abbey’s eight-slot coverage variant on this driver. Compilation time is excluded from the steady-state figures.

Separate smoke tests exercised packed linear depth, hybrid SSR/RT reflections on Abbey and the HMM receiver variant on Haste. Haste submitted 2.48 million G-buffer triangles with HMM enabled, while the shared static BVH contained 92,638 authored triangles. The runs captured no OpenGL errors. The open-floor Legacy control measured 0.08–0.09 ms average with the L05 client and 0.10 ms with L06. This control covers one scene and does not establish performance parity across maps.
