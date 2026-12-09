#ifndef SAUERRACT_RENDER_PROFILER_H
#define SAUERRACT_RENDER_PROFILER_H

#include <stdint.h>

struct timer;

namespace renderer
{
    namespace profiling
    {
        enum Pass
        {
            GBUFFER, SHADOWS, LIGHTING, PHYSICAL_LIGHTING, LIGHT_COLLECTION_CPU, LIGHT_UPLOAD_CPU, LIGHT_UPLOAD,
            SKY, RADIANCE_HINTS, AMBIENT_OCCLUSION, CLOUDS, VOLUMETRICS,
            WATER, GPU_PARTICLES, DECALS, TRANSPARENCY, GRASS, LENS_FLARES, POST_PROCESSING,
            RT_UPLOAD, RT_UPLOAD_CPU, RT_TRAVERSAL, RT_PARTICLES,
            RT_REFLECTION_TRACE_SHADE, RT_REFLECTION_TRACE, RT_REFLECTION_SHADE, RT_REFLECTION_RECONSTRUCT,
            RT_REFLECTION_TOTAL, RT_REFLECTION_TOTAL_CHECKERBOARD, RT_REFLECTION_TEMPORAL,
            RT_REFLECTION_TOTAL_TEMPORAL, RT_REFLECTION_TOTAL_CHECKERBOARD_TEMPORAL,
            RT_REFLECTION_GEOMETRY, RT_REFLECTION_GEOMETRY_STATIC, RT_REFLECTION_GEOMETRY_DYNAMIC,
            RT_REFLECTION_SSR, RT_REFLECTION_FALLBACK, RT_REFLECTION_HYBRID_TRACE,
            RT_STATIC_UPDATE_CPU, RT_BLAS_UPDATE_CPU, RT_TLAS_UPDATE_CPU,
            RT_STATIC_NODES, RT_INSTANCE_NODES, RT_AABB_TESTS, RT_TRIANGLE_TESTS, RT_BLAS_ENTRIES,
            RT_SSR_RAYS, RT_SSR_HITS, RT_SSR_SUCCESS, RT_SSR_TAPS, RT_FALLBACK_RAYS, RT_FALLBACK_MASK_VRAM, RT_FALLBACK_RAY_VRAM,
            RT_REFLECTION_ALL, RT_REFLECTION_WATER, RT_REFLECTION_GLASS, RT_REFLECTION_RECEIVERS, RT_REFLECTION_UPSCALE,
            RT_REFLECTION_RECEIVER_VRAM,
            RT_WATER_SSR_SUCCESS, RT_GLASS_SSR_SUCCESS, RT_WATER_FALLBACK_RAYS, RT_GLASS_FALLBACK_RAYS,
            PHYSICAL_VISIBILITY_ANY, PHYSICAL_VISIBILITY_CLOSEST, LEGACY_CSM, LEGACY_POINT_SHADOWS, LEGACY_LOCAL_SHADOWS, LEGACY_SPOT_SHADOWS,
            PHYSICAL_SIGNAL_GENERATION, PHYSICAL_SIGNAL_DEBUG, PHYSICAL_LIGHTING_DIAGNOSTIC,
            SKY_DISTRIBUTION_CPU, SKY_RESOURCES_CPU, LEGACY_SKY_AO_CPU,
            PHYSICAL_TEMPORAL_TRACE, PHYSICAL_TEMPORAL, PHYSICAL_VARIANCE, PHYSICAL_TEMPORAL_COMPOSITE,
            PHYSICAL_DIRECT_SPATIAL_1, PHYSICAL_DIRECT_SPATIAL_2, PHYSICAL_DIRECT_SPATIAL_4, PHYSICAL_DIRECT_SPATIAL_8,
            PHYSICAL_DIRECT_SPATIAL_16, PHYSICAL_DIRECT_SPATIAL_32,
            PHYSICAL_SKY_SPATIAL_1, PHYSICAL_SKY_SPATIAL_2, PHYSICAL_SKY_SPATIAL_4, PHYSICAL_SKY_SPATIAL_8,
            PHYSICAL_SKY_SPATIAL_16, PHYSICAL_SKY_SPATIAL_32,
            PHYSICAL_DIRECT_REDUCED_TRACE, PHYSICAL_SKY_REDUCED_TRACE, PHYSICAL_NATIVE_CURRENT,
            PHYSICAL_DIRECT_TEMPORAL, PHYSICAL_SKY_TEMPORAL, PHYSICAL_DIRECT_VARIANCE, PHYSICAL_SKY_VARIANCE,
            PHYSICAL_DIFFUSE_PROBE, PHYSICAL_SPECULAR_PROBE, PHYSICAL_SKY_PROBE, PHYSICAL_DIRECT_GUIDE_PROBE, PHYSICAL_SKY_GUIDE_PROBE,
            PHYSICAL_REDUCED_SHARED, PHYSICAL_REDUCED_DIFFUSE_PROBE, PHYSICAL_REDUCED_SPECULAR_PROBE, PHYSICAL_NATIVE_MATERIAL,
            PHYSICAL_UPSCALE_COMPOSITE,
            PHYSICAL_DIRECT_CHECKERBOARD_TRACE, PHYSICAL_SKY_CHECKERBOARD_TRACE,
            PHYSICAL_DIRECT_CHECKERBOARD_RECONSTRUCT, PHYSICAL_SKY_CHECKERBOARD_RECONSTRUCT,
            PHYSICAL_NATIVE_SPECULAR, PHYSICAL_NATIVE_SPECULAR_SKY,
            PHYSICAL_DIRECT_CHECKERBOARD_SHARED, PHYSICAL_NATIVE_MATERIAL_SKY, PHYSICAL_CHECKERBOARD_FALLBACK_PROBE,
            GI_TRACE, GI_ACCUMULATE, GI_ADAPTIVE_ACCUMULATE, GI_UPSAMPLE, GI_COMPOSE, GI_TEMPORAL,
            GI_PREVIEW_TRACE,
            GI_ENVIRONMENT_DISTRIBUTION, GI_EMITTER_CANDIDATES_CPU, GI_EMITTER_DISTRIBUTION,
            GI_PROFILE_FULL, GI_PROFILE_ENV_UNSHADOWED, GI_PROFILE_EMITTER_UNSHADOWED, GI_PROFILE_ENV_OFF, GI_PROFILE_EMITTER_OFF,
            GI_VARIANCE, GI_SPATIAL_1, GI_SPATIAL_2, GI_SPATIAL_4, GI_SPATIAL_8, GI_SPATIAL_16, GI_SPATIAL_32,
            GI_SPATIAL_TOTAL, GI_RECONSTRUCTION_TOTAL,
            GI_PACKED_TRACE, GI_CHECKERBOARD_RECONSTRUCT, GI_TOTAL,
            GI_WORLD_TRACE, GI_WORLD_HUD, GI_WORLD_ENVIRONMENT, GI_WORLD_EMITTER_CANDIDATES, GI_WORLD_EMITTER,
            LIGHTMAP_SURFACES, LIGHTMAP_UV, LIGHTMAP_PACK, LIGHTMAP_RASTER, LIGHTMAP_RESOURCES_CPU, LIGHTMAP_RESOURCES_GPU,
            LIGHTMAP_DEBUG_CPU, LIGHTMAP_DEBUG_GPU,
            SKYBAKE_RECEIVERS, SKYBAKE_TRACE, SKYBAKE_ACCUMULATE, SKYBAKE_ADAPTIVE, SKYBAKE_ATLAS, SKYBAKE_PADDING, SKYBAKE_ENVIRONMENT,
            SKYBAKE_TOTAL,
            FRAME, PASS_COUNT
        };

        extern int renderprofiler;
        extern unsigned int recordingframe;
        extern bool sessionactive;

        bool timestampsupported();
        bool queryready(unsigned int query);
        uint64_t queryresult(unsigned int query);

        void beginframe(bool scene);
        void endframe();
        void cleanup();
        void draw(int width, int height, float scale);
        void reflectionsettings(unsigned long long settings, int viewwidth, int viewheight, int width, int height);

        // Existing query owners can tag a pass at submission and publish its result once ready.
        unsigned int track(Pass pass);
        void record(unsigned int frame, Pass pass, double ms);

        int begin(Pass pass);
        void end(int scope);

        struct LegacyResult
        {
            float *value;
            unsigned int generation;
            void publish(float ms) const;
        };

        LegacyResult legacyresult(const char *name);

        struct Scope
        {
            const int scope;
            explicit Scope(Pass pass, bool enabled = true) : scope(recordingframe && enabled ? begin(pass) : -1) {}
            ~Scope()
            {
                if(scope >= 0) end(scope);
            }
            Scope(const Scope &) = delete;
            Scope &operator=(const Scope &) = delete;
        };

        struct Timer
        {
            timer *legacy;
            int scope;

            Timer(const char *name, Pass pass, bool enabled = true, bool shared = false);
            ~Timer();
            void end();
            Timer(const Timer &) = delete;
            Timer &operator=(const Timer &) = delete;
        };
    }
}

#endif
