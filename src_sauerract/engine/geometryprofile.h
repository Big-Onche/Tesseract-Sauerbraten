#ifndef SAUERRACT_GEOMETRYPROFILE_H
#define SAUERRACT_GEOMETRYPROFILE_H

extern int geometryprofiling;

namespace geometryprofile
{
    enum stage
    {
        REBUILD, MAP_SETUP, LIGHT_SHADERS, PROGRESS, CLEAR, ENVMAPS, ENTITIES, TJOINT_EDGES, TJOINT_MATCH, OCTREE, COLLECT, BATCH, WORLD_UPLOAD,
        RAY_TRACING, MATERIALS, POSTLOAD,
        HMM_REGISTER, HMM_RESOURCES, HMM_WORKERS, HMM_WAIT, HMM_EDGES, HMM_CLASSIFY, HMM_BOUNDARY, HMM_CLIP, HMM_PROJECT, HMM_CACHE,
        HMM_UPLOAD, HMM_QUEUE, STAGES
    };

    struct sample
    {
        Uint64 ticks = 0, calls = 0, items = 0;
    };

    struct measurements
    {
        sample stages[STAGES];
    };

    extern thread_local measurements *collecting;
    void record(stage step, Uint64 ticks, Uint64 items);
    void report(const measurements &data, const char *prefix);

    struct capture
    {
        measurements *previous;

        explicit capture(measurements *data) : previous(collecting)
        {
            collecting = data;
        }

        ~capture()
        {
            collecting = previous;
        }
    };

    struct timer
    {
        stage step;
        Uint64 start, items;

        timer(stage step, Uint64 items = 0, bool enabled = true)
            : step(step), start(collecting && enabled ? SDL_GetPerformanceCounter() : 0), items(items) {}
        ~timer()
        {
            if(start) record(step, SDL_GetPerformanceCounter() - start, items);
        }
    };
}

#endif
