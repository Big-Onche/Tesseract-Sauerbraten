#ifndef SAUERRACT_RENDERER_ADAPTIVEMESH_H
#define SAUERRACT_RENDERER_ADAPTIVEMESH_H

#include "engine.h"

#include <vector>

extern int adaptivemesh;
extern float adaptivemeshdistance, adaptivemeshfadedistance;

namespace renderer
{
    namespace adaptivemesh
    {
        enum stopreason
        {
            STOP_ERROR,
            STOP_TRIANGLE_BUDGET,
            STOP_EXACT,
            STOP_INVALID_INPUT
        };

        enum debugstate
        {
            DEBUG_INELIGIBLE = 0,
            DEBUG_APPLIED,
            DEBUG_PARTIAL,
            DEBUG_FAILED
        };

        struct options
        {
            float maxerror, filter, displacementscale;
            int maxtriangles;

            options();
        };

        struct vertex
        {
            vec position, normal;
            vec2 texcoord;
            float height, error;

            vertex() : height(0), error(0) {}
        };

        struct mesh
        {
            int width, height;
            bool seamlessx, seamlessy;
            float minheight, maxheight, mindisplacement, maxdisplacement, maxerror, averageerror;
            std::vector<vertex> vertices;
            std::vector<uint> indices;
            std::vector<float> triangleerrors;

            mesh();
            void clear();
            size_t memoryusage() const;
            bool valid() const;
        };

        struct statistics
        {
            int width, height, generationmillis, vertices, triangles;
            size_t memorybytes;
            float maxerror, averageerror, minheight, maxheight, mindisplacement, maxdisplacement;
            bool seamlessx, seamlessy;
            stopreason stoppedby;

            statistics();
        };

        bool generate(const float *heights, int width, int height, const options &settings, mesh &output, statistics *stats = NULL);
        bool generate(const ImageData &image, const options &settings, mesh &output, statistics *stats = NULL);
        void invalidate();
        bool conforming();
        void setmapname(const char *map);
        void defermapbake(bool defer);
        void beginmapbake(const char *map = NULL);
        void endmapbake(const char *map = NULL);
        void beginworld();
        void registersurface(VSlot &vslot, VSlot *layer, int layermask, const vector<::vertex> &vertices, const vector<uint> &indices);
        void prepareworld();
        bool triangulate(VSlot &vslot, VSlot *layer, int layermask, vector<::vertex> &vertices, vector<uint> &indices, int maxindices,
                         int &debugstate);
        void endworld(vector<::vertex> &vertices, vtxarray *va);
        void cacheelement(vtxarray *va, int index, const vector<uint> &adaptiveindices, const vector<uint> &originalindices);
        void finishworld(vtxarray *va, int indexcapacity);
        void update(vtxarray *va, const vec &position);
        void remove(vtxarray *va);
        void renderdebug();
        float displacementmargin();
        const mesh &lastmesh();
        const statistics &laststatistics();
        void printstatistics(const statistics &stats);
    }
}

#endif
