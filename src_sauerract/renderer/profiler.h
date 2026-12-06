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
            GBUFFER, SHADOWS, LIGHTING, SKY, RADIANCE_HINTS, AMBIENT_OCCLUSION, CLOUDS, VOLUMETRICS,
            WATER, GPU_PARTICLES, DECALS, TRANSPARENCY, GRASS, LENS_FLARES, POST_PROCESSING,
            RT_UPLOAD, RT_TRAVERSAL, RT_PARTICLES, RT_REFLECTIONS, RT_REFLECTIONS_UNLIT,
            RT_REFLECTIONS_HYBRID, RT_REFLECTIONS_HYBRID_UNLIT, RT_REFLECTIONS_FULL_RT, RT_REFLECTIONS_FULL_RT_UNLIT,
            RT_REFLECTIONS_HYBRID_BLUE, RT_REFLECTIONS_HYBRID_BLUE_UNLIT, RT_REFLECTIONS_FULL_RT_BLUE, RT_REFLECTIONS_FULL_RT_BLUE_UNLIT,
            RT_REFLECTIONS_HYBRID_ROUGH, RT_REFLECTIONS_HYBRID_ROUGH_UNLIT, RT_REFLECTIONS_FULL_RT_ROUGH, RT_REFLECTIONS_FULL_RT_ROUGH_UNLIT,
            RT_REFLECTIONS_HYBRID_ROUGH_BLUE, RT_REFLECTIONS_HYBRID_ROUGH_BLUE_UNLIT,
            RT_REFLECTIONS_FULL_RT_ROUGH_BLUE, RT_REFLECTIONS_FULL_RT_ROUGH_BLUE_UNLIT,
            RT_REFLECTION_TRACE_CHECKERBOARD, RT_REFLECTION_RECONSTRUCT, RT_REFLECTION_TOTAL, RT_REFLECTION_TOTAL_CHECKERBOARD,
            RT_REFLECTION_TEMPORAL, RT_REFLECTION_TOTAL_TEMPORAL, RT_REFLECTION_TOTAL_CHECKERBOARD_TEMPORAL,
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
