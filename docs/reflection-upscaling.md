# M16 reflection upscaling

`rtreflectionupscale` defaults to `1`. Set it to `0` for direct nearest-texel presentation. Use `rtreflectionresolution` from `0.25` to `1.0` to choose the reflection grid. Checkerboard reconstruction and temporal accumulation retain their own switches. The last reconstruction stage supplies composition directly.

## Candela reference and adaptations

- The specular branch of `SpatialUpscale()` retains the 3×3 footprint, its center sample at weight 1, normalization, and the active depth, low-frequency normal, high-frequency normal, and roughness exponents of 256, 16, 16, and 24. The per-tap kernel weight is 1. The filter keeps linear HDR radiance in RGBA16F.
- `LinearizeDepth()` keeps Candela's device-depth formula. Its algebraic equivalent handles Sauerract's negative eye depth, including transparents and packed opaque depth. The filtering inputs use the same material roughness decoder and scale as the tracer.
- Pixel-center mapping replaces the fixed division and multiplication by two. The actual texture and viewport sizes give both the nearest reflection texel and its representative G-buffer texel. At image borders the kernel skips out-of-bounds taps and normalizes the valid ones. Opaque pixels that do not receive reflections are skipped, as are sky taps. Sauerract traces from sample zero under MSAA, so opaque upscaling reads the same sample.
- The opaque G-buffer has one shading-normal channel. It supplies both Candela normal inputs. Water, waterfalls, and glass use their face direction for the low-frequency guide and their animated or mapped shading normal for the high-frequency guide. The receiver packet encodes the six face directions alongside its original material code, keeping the existing depth and shading-normal precision and texture format.
- Transparent filtering specializes the same kernel in the material shader. It uses captured receiver metadata for the source taps and actual fragment depth and material inputs for the destination. The existing surface-tag, slope-adjusted depth, and shading-normal checks and the captured face direction reject incompatible taps, including an incompatible center. A matching center keeps Candela's initial weight of 1. An unmatched footprint contributes zero valid reflection. The material uses the result's alpha as a validity mask.
- Candela's `Pipeline.cpp` feeds the selected, reconstructed specular radiance into lighting before the post-processing in `Composite.glsl`. Sauerract follows that ordering through its existing deferred and transparent material shaders, with the existing Fresnel, material response, HDR scale, and environment fallback. `Composite.glsl` performs exposure and tone mapping, which remain in Sauerract's existing HDR pipeline. The specular branch uses no functions from Candela's `SpatialUtility.glsl` or `Utility.glsl` includes.
- Sauerract uses a compute pass for opaque reflections and material variants for transparents. Candela's unrelated diffuse, volumetric, and unused stochastic calculations were omitted. The repository has checkerboard reconstruction and temporal accumulation, with no standalone spatial denoiser stage to wire into M16.

## Resources and profiling

The opaque upscaler allocates one viewport-sized RGBA16F texture at eight bytes per pixel. Water and glass write directly through their material shaders and add no presentation buffers. Mode 36 uses a separate viewport-sized RGBA16F diagnostic texture while requested.

Native-size reconstruction uses the original texture directly. The renderer releases any obsolete opaque upscale target, skips the dispatch, and selects transparent material shaders without the kernel. A reduced-resolution nearest presentation likewise avoids a fullscreen copy. Changing presentation settings does not touch acceleration structures.

The global GPU profiler and `rtprofiler` show tracing, reconstruction and final texture dimensions, upscaling status, and upscale VRAM. Transparent in-material upscaling evaluates at the viewport resolution while sampling the reported reflection texture size. The opaque upscale pass and reflection total use the existing AVG, P95 and P99 statistics. The total includes transparent capture and tracing. Deferred composition shares lighting draws, and transparent composition and filtering share material draws. Neither has a separately measurable GPU interval.

## Opaque debug views

| `rtreflectiondebug` | View |
|---|---|
| 31 | Reconstructed radiance before upscaling |
| 32 | Final radiance, using the active presentation mode |
| 33 | Mean depth weight of accepted neighbor taps |
| 34 | Mean product of the two normal weights |
| 35 | Mean roughness weight of accepted neighbor taps |
| 36 | Reflection contribution after the existing Fresnel and HDR scale, before scene fog and post-processing |

Modes 33–35 require active reduced-resolution upscaling. The debug programs compile on demand. Set the mode to `0` for normal rendering.
