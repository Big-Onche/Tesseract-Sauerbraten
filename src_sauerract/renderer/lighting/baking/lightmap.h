#ifndef SAUERRACT_BAKING_LIGHTMAP_H
#define SAUERRACT_BAKING_LIGHTMAP_H

#include "../../../engine/engine.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace renderer
{
    namespace lighting
    {
        namespace baking
        {
            struct LightmapRect
            {
                int x, y, w, h;
            };

            struct LightmapTriangle
            {
                const vtxarray *array;
                uint index[3]; // Absolute indices in the existing authored VA vertex storage.
                uint element, first; // Authored element and index offset within that element.
                ushort texture, layertexture;
                uint firstchart, charts;
            };

            struct LightmapChart
            {
                uint triangle, page;
                LightmapRect tile, atlas; // Source grid tile and padded atlas rectangle.
                size_t firsttexel, texels;
            };

            struct LightmapTexel
            {
                ushort x, y; // Relative to the padded rectangle.
                vec2 weights; // Barycentrics for vertices 1 and 2.
            };

            struct LightmapReceiver
            {
                vec position, positionerror, geometric, shading;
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
                size_t degenerate = 0;
                std::vector<LightmapTriangle> triangles;
                std::vector<LightmapChart> charts;
                std::vector<LightmapTexel> texels;
                std::vector<LightmapPage> pages;
            };

            // Chart and texel indices are valid only for the current layout revision.
            const LightmapLayout &lightmaplayout();
            LightmapReceiver lightmapreceiver(const LightmapTriangle &triangle, uint id, const vec2 &weights);
            vec2 lightmapatlasuv(const LightmapLayout &layout, const LightmapChart &chart, const vec2 &grid);
            // Generated HMM vertices use basepos. The source triangle is identified by its authored element/index range.
            int lightmapchartat(const LightmapLayout &layout, uint triangle, const vec &basepos, vec2 &uv);
            // Per-chart scratch map. Entries point to a valid texel within the chart, or are -1 when empty.
            void lightmapdilation(const LightmapLayout &layout, const LightmapChart &chart, std::vector<int> &sources);
            const LightmapPage *allocatelightmappage(uint page);

            void invalidatelightmaps();
            void unloadlightmaps();
            void updatelightmaps();
            void renderlightmapdebug();
            void drawlightmapdebug(int width, int height);

            bool skybakewatching();
            bool skybakerunning();
            bool skybakeenvironment(uint geometry, uint64_t materials, uint sky, uint atmosphere, float rotation, const vec &sun);
            void skybakewaiting(const char *reason);
            void skybakebatch(Shader &trace);
            bool skybakeoutput();
            bool skybakeworlddebug();
        }
    }
}

#endif
