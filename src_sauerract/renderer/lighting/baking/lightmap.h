#ifndef SAUERRACT_BAKING_LIGHTMAP_H
#define SAUERRACT_BAKING_LIGHTMAP_H

#include "../../../engine/engine.h"

#include <cstddef>
#include <cstdint>
#include <tuple>
#include <vector>

namespace renderer
{
    namespace lighting
    {
        struct OpaqueInputs;
        namespace baking
        {
            struct LightmapRect
            {
                int x, y, w, h;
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

            struct LightmapTriangle
            {
                const vtxarray *array;
                uint index[3]; // Absolute indices in the existing authored VA vertex storage.
                uint element, first; // Authored element and index offset within that element.
                ushort texture, layertexture;
                uint firstchart, charts, surface;
                uint firstsurfacechart = 0, surfacecharts = 0; // Stored on the surface's representative triangle.
                uint coveredtexels = 0, receivertexels = 0; // Intersections and selected receivers, including tile overlap.
            };

            struct LightmapChart
            {
                uint surface, page, firsttriangle, triangles;
                LightmapRect tile, samples, atlas; // Draw region, source grid with overlap, and padded atlas rectangle.
                size_t firsttexel, texels;
            };

            struct LightmapTexel
            {
                ushort x, y; // Relative to the padded rectangle.
                vec2 weights; // Barycentrics for vertices 1 and 2.
                uint triangle, seed;
                uint firststratum = 0;
                uchar strata = 0; // Full texels can sample their triangle directly.
            };

            struct LightmapStratum
            {
                vec2 weights;
                uint triangle;
                float area;
            };

            struct LightmapReceiver
            {
                vec position, positionerror, geometric, shading, sampling;
                vec2 materialuv;
                float tangenthandedness;
                vec tangent;
                uint triangle;
                ushort texture, layertexture;
                uchar dimension;
            };

            struct LightmapPage
            {
                size_t valid = 0, padding = 0;
                GLuint sky = 0, indirect = 0;
            };

            struct LightmapLayout
            {
                uint64_t revision = 0;
                int size = 0, padding = 0;
                float density = 0;
                size_t degenerate = 0, recoveredprojections = 0, conservative = 0;
                std::vector<LightmapTriangle> triangles;
                std::vector<LightmapPolygon> projections;
                std::vector<LightmapChart> charts;
                std::vector<uint> trianglecharts, charttriangles;
                std::vector<LightmapTexel> texels;
                std::vector<LightmapStratum> strata;
                std::vector<LightmapPage> pages;
            };

            // Chart and texel indices are valid only for the current layout revision.
            const LightmapLayout &lightmaplayout();
            float lightmapplane(const vec (&positions)[3], ushort texture, ushort layertexture);
            void clearlightmapplanes();
            LightmapReceiver lightmapreceiver(const LightmapTriangle &triangle, uint id, const vec2 &weights);
            vec2 lightmapatlasuv(const LightmapLayout &layout, const LightmapChart &chart, const LightmapPoint &grid);
            // Generated HMM vertices use basepos. The source triangle is identified by its authored element/index range.
            int lightmapchartat(const LightmapLayout &layout, uint triangle, const vec &basepos, vec2 &uv);
            // Per-chart scratch map. Entries point to a valid texel within the chart, or are -1 when empty.
            void lightmapdilation(const LightmapLayout &layout, const LightmapChart &chart, std::vector<int> &sources);
            const LightmapPage *allocatelightmappage(uint page);

            void invalidatelightmaps();
            void marklightmapsdirty(bool skychanged = true);
            void unloadlightmaps();
            void updatelightmaps();
            void queuemaplightingload();
            bool lightmapsidecarpath(string &filename, const char *extension);
            uint64_t lightmapcachekey();
            uint lightmapsidecarcrc();
            void lightmapmapwritten(const char *name, uint crc);
            void renderlightmapdebug();
            void drawlightmapdebug(int width, int height);
            struct BakedLightSignal
            {
                GLuint atlas = 0, probes = 0;
                int mode = 0;
            };

            bool bakedlightmapsupported();
            BakedLightSignal preparebakedsignal(const OpaqueInputs &inputs, int samples);
            int lightmapbakesignalmode();
            void preloadbakedsignalshader(bool multisampled);
            extern int lightmapsignaldebug;
            extern int lightmapvisibilitydebug;
            extern int lightmapvisibilitystats;
            bool lightmapvisibilityactive();
            bool lightmapautomaticdisplay();
            bool lightmapworldprobefallback();
            GLuint renderlightmapbakesignal(const OpaqueInputs &inputs, bool multisampled, int display);
            int drawlightmapbakehud(int width, int height, float scale);

            enum BakeSignal : int { SKY_BAKE, INDIRECT_BAKE };
            struct BakeEnvironment
            {
                uint geometry = 0, lights = 0, sky = 0, atmosphere = 0;
                uint64_t materials = 0;
                int bounces = 0;
                float rotation = 0, roughness = 0, specular = 0, intensity = 0;
                vec sun = vec(0);

                auto key() const
                {
                    return std::tie(geometry, lights, sky, atmosphere, materials, bounces,
                                    rotation, roughness, specular, intensity, sun.x, sun.y, sun.z);
                }
            };

            extern int gibakebounces, gibakerussianroulette, gibakestats;
            extern int lightmapraydiagnostics;
            extern int gibakeenvironmentimportance, gibakeemissiveimportance;
            bool lightmapbakewatching(BakeSignal signal);
            bool lightmapbakerunning(BakeSignal signal);
            bool lightmapbakeautomatic(BakeSignal signal);
            bool lightmapbakepreviewactive();
            uint64_t lightmapprobesource();
            uint64_t lightmapdisplayprobesource();
            bool lightmapprobeinputsready();
            void lightmapbakewaiting(BakeSignal signal, const char *reason, bool failed = false);
            float lightmapbakerotation();
            void lightmapbakebatch(BakeSignal signal, Shader &trace, bool sparse);
            void renderlightmapbakes(bool lightsready);
        }
    }
}

#endif
