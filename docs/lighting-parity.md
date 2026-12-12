# Raster and ray-traced lighting parity

## Direct illumination

The RT camera-lighting estimator uses the raster light's authored intensity, secondary tint, closest-emitter attenuation, influence fade and spotlight cone ramp. The shared light buffer carries the raster settings alongside the physical transport inputs. A radius that exists solely to soften shadows does not enter the raster falloff. Dynamic lights use the same normalized falloff and color units as their raster counterparts.

The camera estimator integrates the raster diffuse and specular response over the existing RT sample directions. Its finite-emitter target is a normalized average in the sampler's native domain. For a uniform disk or rectangle this means unit weight for each area draw. For spheres and the sun it means unit weight for each solid-angle draw. The camera estimator omits the transport area and inverse-square factors. Capsules average over valid front-facing emitter draws, before receiver-facing rejection. Blocked draws still count in the denominator of traced lights. Sunlight uses a cosine normalization of `1 - cap/2` and the raster eclipse intensity. Finite emitters can still differ from the raster closest-point response near the emitter, at grazing angles, in specular highlights and at spotlight edges. RT retains its geometric horizon and emitter-facing rules.

## Raster shadow approximation

Local PCSS projects the sampled emitter-to-receiver segment onto an estimated blocker plane. The receiver-plane depth correction helps on sloped surfaces. The raster paths sample a sphere's visible solid angle, disks and rectangles in their authored planes, and capsules on their cylinder and endcaps. Spotlights with an authored aperture can use their existing shadow tile. The inexpensive soft-shadow mode uses those shapes with its existing receiver-distance heuristic.

Sun PCSS uses the RT angular radius and samples a uniform solid-angle cap. The default `csmpcsssoftness` is now 1. Saved settings still apply their configured multiplier. Existing quality budgets, radius caps, distance fades, cascade blending and the eclipse mask remain in use.

A center-rendered shadow map only stores the first layer visible from the center. It cannot represent blockers hidden from that view or exactly reconstruct multiple blocker layers, large near-field emitters, or rays outside a spotlight tile or cascade. Low sample counts and small atlas footprints also limit agreement. The runtime light shapes include points, spheres, disks, rectangles, capsules and directional caps. Polygonal mesh emission is handled by the bake path.

## Composition and bake isolation

The opaque renderer selects either raster lighting or RT lighting. RT direct records carry visibility-weighted incident light for native material evaluation, or diffuse lighting that receives material modulation during composition. Current direct shading already includes its material response. Ambient, emissive, baked atlas and probe contributions, and the fallback through radiance hints and sky tint retain their existing composition. Cubemap, SSR, and hybrid SSR/RT reflection inputs keep their existing reflection composition and scale.

Both backends use the same baked diffuse conversion. Raster composes locally batched lights after the baked base. RT combines its direct signal before the baked conversion, so the existing HDR encoding and blend order can still produce different final pixel values over baked surfaces. Raster AO, colored atlas shadows and particle transmission also have backend-specific coverage.

The baker shares the light buffer layout, physical emitter sampler, attenuation and transport BSDF. It continues to consume the transport inputs and formulas. The camera estimator's raster parameters have no role in bake transport, so the change requires no rebake and leaves existing bake files intact.
