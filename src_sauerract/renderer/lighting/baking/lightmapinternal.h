#ifndef SAUERRACT_BAKING_LIGHTMAP_INTERNAL_H
#define SAUERRACT_BAKING_LIGHTMAP_INTERNAL_H

#include "lightmap.h"
#include "../../profiler.h"

namespace renderer::lighting::baking
{
    struct LightmapProfile
    {
        profiling::Pass pass;
        uint frame;
        Uint64 start;

        explicit LightmapProfile(profiling::Pass pass);
        ~LightmapProfile();
    };

    struct LightmapPoint
    {
        double x, y;
    };

    struct LightmapPolygon
    {
        LightmapPoint points[8];
        int count;
    };

    extern int lightmapdebug, lightmapdebugpage;
    LightmapPolygon lightmapprojection(const LightmapTriangle &triangle, float density);
    LightmapPolygon cliplightmap(LightmapPolygon polygon, const LightmapRect &bounds);
    double lightmaparea(const LightmapPolygon &polygon);
    vec2 lightmapweights(const LightmapPolygon &triangle, const LightmapPoint &point);
    LightmapPoint lightmapgridpoint(const LightmapPolygon &triangle, const vec2 &weights);
    vec2 lightmapbaseweights(const LightmapTriangle &triangle, const vec &basepos);
    void projectlightmaps(LightmapLayout &layout);
    void packlightmaps(LightmapLayout &layout);
    void rasterlightmaps(LightmapLayout &layout);
    void cleanuplightmappages(LightmapLayout &layout);
    void cleanuplightmapdebug();
    size_t lightmapdebugbytes();
    GLuint createlightmaptexture(int size, GLenum format, GLenum type, const void *pixels, bool linear);

    extern int skybakedebug, skybakesamples, skybakeadaptive;
    extern int gibakedebug, gibakesamples, gibakeadaptive;
    void resetlightmapbakes(bool unload);
    GLuint bakedtexture(BakeSignal signal, uint page);
    GLuint bakestatstexture(BakeSignal signal, uint page);
    GLuint &lightmapbaketexture(BakeSignal signal, uint page);
}

#endif
