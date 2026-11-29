#ifndef SAUERRACT_GEOMETRYPROFILE_H
#define SAUERRACT_GEOMETRYPROFILE_H

extern int geometryprofiling;

namespace geometryprofile
{
    enum stage
    {
        REBUILD, MAP_SETUP, LIGHT_SHADERS, PROGRESS, CLEAR, ENVMAPS, ENTITIES, TJOINT_EDGES, TJOINT_MATCH, OCTREE, COLLECT, BATCH, WORLD_UPLOAD,
        BVH, MATERIALS, POSTLOAD,
        ADM_REGISTER, ADM_RESOURCES, ADM_WORKERS, ADM_WAIT, ADM_EDGES, ADM_CLASSIFY, ADM_BOUNDARY, ADM_CLIP, ADM_PROJECT, ADM_CACHE,
        ADM_UPLOAD, ADM_QUEUE, STAGES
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
