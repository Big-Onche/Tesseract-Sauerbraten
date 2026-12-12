#ifndef SAUERRACT_BAKING_LIGHTMAP_INTERNAL_H
#define SAUERRACT_BAKING_LIGHTMAP_INTERNAL_H

#include "lightmap.h"
#include "../../profiler.h"

#include <array>

namespace renderer::lighting::baking
{
    struct LightmapMappedTriangle
    {
        std::array<float, 9> positions;
        std::array<LightmapPoint, 3> projection;
        uint firstchart, charts;
    };

    // The stored mapping owns no references to live octree geometry or GPU resources.
    struct LightmapMapping
    {
        LightmapLayout atlas;
        std::vector<LightmapMappedTriangle> triangles;
    };

    LightmapLayout buildlightmaplayout(int size, int padding, float density);
    void adoptlightmaplayout(LightmapLayout &&layout);
    void applylightmapbakeconfiguration();
    void loadqueuedmaplighting();
    bool fullbakeactive();
    void fullbakelayout(int &size, int &padding, float &density);
    bool lightmapdisplaydirty();
    void refreshpairedprobeoutput();
    LightmapMapping capturelightmapmapping(const LightmapLayout &layout);
    bool matcheslightmapmapping(const LightmapLayout &layout, const LightmapMapping &mapping);
    const LightmapMapping &retainedlightmapmapping();
    void retainlightmapmapping(LightmapMapping &&mapping, bool remap = true);
    void clearretainedlightmapmapping();
    const LightmapLayout &displaylightmaplayout();
    bool hasremappedlightmapreceivers();
    void cleanuplightmapgeometry();

    struct LightmapProfile
    {
        profiling::Pass pass;
        uint frame;
        Uint64 start;

        explicit LightmapProfile(profiling::Pass pass, bool enabled = true);
        ~LightmapProfile();
    };

    extern int lightmapdebug, lightmapdebugpage;
    extern int gibakeondemand, lightmapvisibilityatlas, lightmapvisibilitysignal;
    void beginlightmapvisibility();
    void resetlightmapvisibility(bool unload);
    bool bindlightmapvisibility(uint page, bool collect);
    void setlightmapvisibilityparams(uint page, bool collect);
    struct LightmapFilterGuide
    {
        vec4 position, geometric, shading;
        uint links[8];
    };
    void buildlightmapfilterguides(const LightmapLayout &layout, std::vector<LightmapFilterGuide> &guides);
    LightmapPolygon cliplightmap(LightmapPolygon polygon, const LightmapRect &bounds);
    LightmapPolygon cliplightmap(LightmapPolygon polygon, const LightmapPoint &lo, const LightmapPoint &hi);
    double lightmaparea(const LightmapPolygon &polygon);
    vec2 lightmapweights(const LightmapPolygon &triangle, const LightmapPoint &point, bool clampweights = true);
    LightmapPoint lightmapgridpoint(const LightmapPolygon &triangle, const vec2 &weights);
    vec2 lightmapbaseweights(const LightmapTriangle &triangle, const vec &basepos);
    vec unpackworlddirection(const bvec4 &packed);
    bool lightmapinvalidorigin(const LightmapTriangle &triangle, const LightmapReceiver &receiver);
    void projectlightmaps(LightmapLayout &layout);
    void packlightmaps(LightmapLayout &layout);
    void rasterlightmaps(LightmapLayout &layout);
    LightmapStratum lightmapstratum(const LightmapLayout &layout, const LightmapChart &chart, const LightmapTexel &texel, double phase);
    void cleanuplightmappages(LightmapLayout &layout);
    void cleanuplightmapdebug();
    void invalidatelightmapraydebug();
    bool lightmapraydebugvalues(BakeSignal signal, uint page, int mode, std::vector<vec4> &values);
    size_t lightmapdebugbytes();
    GLuint createlightmaptexture(int size, GLenum format, GLenum type, const void *pixels, bool linear);

    extern int skybakedebug, skybakesamples, skybakeadaptive;
    extern int gibakedebug, gibakesamples, gibakeadaptive;
    extern float skygiintensity, giintensity;
    void resetlightmapbakes(bool unload);
    bool hassavedlightmaps();
    bool loadsavedlightmaps();
    void pairedbakeoutput();
    GLuint bakedtexture(BakeSignal signal, uint page);
    GLuint probebakedtexture(BakeSignal signal, uint page);
    bool lightmaplivepreview();
    float lightmapskydisplayintensity(bool preview = false);
    GLuint displaybakedtexture(BakeSignal signal, uint page, bool raw = false);
    GLuint previewbakedtexture(BakeSignal signal, uint page, bool raw = false);
    GLuint bakestatstexture(BakeSignal signal, uint page);
    GLuint &lightmapbaketexture(BakeSignal signal, uint page);
}

#endif
