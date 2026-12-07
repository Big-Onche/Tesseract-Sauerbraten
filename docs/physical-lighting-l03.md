# Physical materials and direct light (L03)

`lighting 1` shades the main opaque view with the L02 static and dynamic light buffers. The pass reads the existing G-buffer, adds direct light, map ambient and emissive color, composites the existing SSR/RT result, and applies view fog before HDR post-processing. It supports the existing single-sample, resolved MSAA and preserved MSAA layouts. Normal maps and HMM feed the same G-buffer normals as before.

## Material conversion

`gcolor.a` already contains three Legacy gloss buckets and a compressed specular strength. The shared decoder recovers the Blinn–Phong exponent (5, 22 or 39) and specular scalar. Perceptual roughness is `clamp(sqrt(2 / (exponent + 2)) * pbrroughnessscale, 0.045, 1)`. The neutral dielectric F0 is `clamp(0.08 * specular * pbrspecularscale, 0, 0.25)`. Decoded strengths at or below 0.01 retain the existing diffuse-only behavior. Legacy maps decode as dielectrics with metallic set to zero. Callers with an explicit metallic value can supply it through `PhysicalMaterial`.

The existing packed or unpacked normal weight separates diffuse albedo from emissive RGB. The direct BRDF clamps albedo to the reflectance range and uses the existing linear renderer values without another color-space conversion. The reflection compositor continues to use the Legacy F0 and its existing texture inputs.

## BRDF and incident light

The diffuse term is Lambertian, with `albedo / π` scaled by `1 − metallic` and Schlick transmission at both the incoming and outgoing surface angles. The specular term is Cook–Torrance with GGX, height-correlated Smith visibility, and Schlick Fresnel at the half vector. The effective F0 blends dielectric F0 with albedo as metallic increases. The integrand multiplies the sum by incident radiance, visibility, and the surface cosine. The current opaque pass supplies visibility 1. The roughness floor, guarded vector normalization and visibility denominator keep the evaluation finite at grazing angles. The final HDR write limits extreme values to the finite range of the packed float target's narrowest channel.

| Source | Convention |
| --- | --- |
| Sun or moon | Engine-relative irradiance on a plane perpendicular to the source direction. The uploader scales the authored directional multiplier and eclipse visibility by π to accommodate the Lambertian normalization. Falloff is independent of distance. |
| Point and spot | Engine-relative radiant intensity in irradiance × world-unit². The uploader multiplies the Legacy intensity by `π × 64² / 2` so unoccluded Lambertian light at 64 world units is half strength before Fresnel, corresponding to half the editor's default 128-unit range. The reference distance is fixed across all authored ranges. |
| Sphere, disk, rectangle and capsule | The records carry radiance multipliers plus source dimensions and orientation. The sampled-incident interface accepts geometric or integration weights from a future source sampler. |
| Sky | Directional linear HDR radiance enters the sampled-incident interface with the light tint and radiance multiplier applied once. The existing captured sky formats and opaque ambient compatibility term remain separate from this interface. |

Point and spot attenuation is `1 / max(distance², 16²)`, with a smooth cutoff between 80% and 100% of the influence radius. The authored spot angle is the outer half-angle and the inner half-angle is 80% of it. The profile uses smoothstep between their cosines. Secondary Legacy tints blend into the parent emitter with the authored radial color ramp. Existing per-light Legacy falloff overrides apply in the Legacy backend. These scales are engine-relative and have no photometric calibration.

## Integration and limits

`bsdf.cfg` operates on material values and unit directions and can be evaluated at a ray hit. `direct.cfg` supplies analytic punctual incident light and accepts weighted incident light from a future finite-emitter or sky sampler. The current opaque pass integrates sun, point and spot sources. Finite-emitter and sky records supply no direct opaque contribution until their integration is added. The existing ambient term and reflection composite still contribute.

L04 can reuse the incident-light interface and light geometry for source sampling and shadow rays. It will need a sampling PDF and ray endpoints. L05 will supply visibility. The opaque pass scans both SSBO lists for each shaded sample, so GPU cost can grow with light count and preservation of MSAA samples. The pass compiles on demand and uses the existing profiler. There are no additional G-buffer attachments or rendering passes.

## In-engine verification

1. Compare a baseline build and this build with `lighting 0` on the same saved view. Match resolution, exposure, MSAA and reflection settings. Check the image and collect AVG, P95 and P99 with `renderprofiler 1` and `rtprofiler`.
2. With `lighting 1`, isolate a point light with a 128-unit range. Compare linear HDR samples from equally oriented receivers at 32 and 64 units. Expect a 4:1 direct-light ratio. Vary only the light range while the receivers stay inside the cutoff transition. Check the fade to zero and move through the emitter core to check for unstable pixels.
3. Check an isolated spotlight at constant distance across the inner and outer cone angles. Compare sun-only lighting on parallel surfaces at different positions. Check live edits, animation, color ramps and runtime lights with `lightingstats`.
4. Compare the three gloss buckets and a zero-specular Legacy material at normal and grazing angles. Check decals, emissive materials, normal maps and HMM. For a shader-level metallic check, evaluate identical material inputs at metallic 0 and 1 and confirm the diffuse lobe disappears and albedo tints specular at metallic 1.
5. Test `lighting 1` with `glerr 1` across single-sample, resolved MSAA and preserved MSAA. Check shader reload, map switching, sky edges, and SSR/RT reflections on opaque surfaces and water/glass. Profile **Physical opaque lighting** AVG, P95 and P99 on both low- and high-light-count views.

The application was not run for this change. Runtime shader validation, visual comparisons and GPU timings are pending.
