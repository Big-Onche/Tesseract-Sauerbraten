# Physical lighting backend (L01)

Set `lighting 1` in the console to use the Physical backend for the main opaque view. Set `lighting 0` to return to Legacy, the default. Sauerract saves the setting with the other persistent console variables and applies changes on the next scene frame. If the GPU or current shader layout is unsupported, the engine reports the problem and renders with Legacy. A shader reset or a new selection retries initialization.

The Physical pass reads the current G-buffer and writes to the renderer's HDR target after sky rendering and before opaque stains. It displays the stored material color and emissive contribution at a fixed scale, applies the existing view fog, and composites the existing opaque screen-space and ray-traced reflection output. It uses the same viewport, depth encoding, and camera globals as Legacy. It handles single-sample, resolved MSAA, and preserved MSAA targets.

The backend borrows the current textures every frame. It owns no framebuffer, texture, or acceleration structure. Its shader variants compile on demand and the shader manager releases them during a shader or context reset. Map hooks gate the scene pass through map changes. Switching invalidates temporal AA and exposure history so that the previous backend's output is discarded. Enable `renderprofiler 1` for the separate **Legacy direct / deferred lighting** and **Physical opaque lighting** AVG, P95, and P99 GPU rows. The `rtprofiler` command also prints sampled rows.

## Shared passes and Legacy dependencies

- Transparent geometry, including water and glass, still uses Legacy deferred lighting. Its local-light batches, shadow atlas, and radiance hints remain available. Minimap and environment captures use the existing Legacy lighting path. The model preview keeps its own shading.
- Volumetrics, GPU particles, and direct reflection-hit shading still consume Legacy light or shadow data. The renderer produces the shared atlas once through its existing schedule. The Physical opaque pass does not sample the atlas or run Legacy sun, point, or spot light passes.
- The opaque reflection compositor reuses the reflection texture and shared material and compositing functions. Reflection tracing, SSR, and the water and glass receivers retain their existing paths. The L01 placeholder does not apply the Legacy first-person avatar stencil exclusion to the opaque reflection composite.
- The sky, AO generation, decals, particles, reflections, water, volumetrics, and post-processing retain their shared scheduling. The L01 opaque placeholder does not apply AO, radiance hints, or direct light to its material color.

## L02 integration

The backend entry points and borrowed inputs are in `src_sauerract/renderer/lighting/lighting.h`. Future light gathering and scene resources can attach to the view and map lifecycle there. The renderer's existing deferred parameters stay in Legacy. Future ray visibility should use the existing ray-tracing scene and its CWBVH structures, with authored geometry as the lighting source and HMM-generated geometry excluded. L01 submits no visibility queries and adds no ray-tracing resources.
