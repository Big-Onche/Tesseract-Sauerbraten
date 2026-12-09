#ifndef SAUERRACT_RENDERER_HMM_H
#define SAUERRACT_RENDERER_HMM_H

#include "../engine/engine.h"
#include "profiler.h"

#include <cstdint>
#include <vector>

extern int hmm, hmmshadowmaps;
extern float hmmdistance, hmmfadedistance, hmmglobalscale;

namespace renderer
{
    namespace hmm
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

        enum instancepass
        {
            INSTANCE_POSITION,
            INSTANCE_DEPTH,
            INSTANCE_SHADOW,
            INSTANCE_HEIGHT,
            INSTANCE_MATERIAL,
            INSTANCE_VIEW,
            INSTANCE_GBUFFER
        };

        struct shadowstate
        {
            vec camera = vec(0, 0, 0);
            uint64_t revision = 0;
            float distance = 0, fade = 0;
            bool displaced = false;

            bool operator==(const shadowstate &other) const
            {
                return displaced == other.displaced && revision == other.revision && camera == other.camera &&
                       distance == other.distance && fade == other.fade;
            }
        };

        shadowstate captureshadowstate();
        int shadowchanges(const vtxarray *va, const shadowstate &previous, const shadowstate &current);

        struct shadowgeometry
        {
            GLuint vbuf, ebuf;
            uint offset, maxvert;
            int tris, blendtris;
            const elementset *elements;
        };

        shadowgeometry getshadowgeometry(const vtxarray &va);

        enum profilestage
        {
            PROFILE_GBUFFER, PROFILE_SHADOW, PROFILE_EARLY_SHADOW, PROFILE_LIGHTS, PROFILE_INSTANCES, PROFILE_BOUNDARY,
            NUM_PROFILE_STAGES
        };

        struct profilesample
        {
            uint64_t maintris = 0, depthtris = 0, shadowtris = 0, shadowdraws = 0;
            uint64_t maininstances = 0, depthinstances = 0, shadowinstances = 0;
            uint64_t maininstancetris = 0, depthinstancetris = 0, shadowinstancetris = 0;
            uint64_t mainculled = 0, depthculled = 0, shadowculled = 0, flatinstances = 0;
            uint64_t mainboundarytris = 0, depthboundarytris = 0, shadowboundarytris = 0;
            int cachehits = 0, cachemisses = 0, localfaces = 0, cascades = 0;
        };

        extern profilesample *profile;

        struct profiletimer
        {
            int index;

            explicit profiletimer(profilestage stage, bool enabled = true);
            ~profiletimer();
            bool share(profiling::Pass pass, const char *legacyname = NULL);
            void finish();
        };

        void beginprofile();
        void endprofile();
        int boundaryindices(const vtxarray *va, int element);
        void drawshadowindices(vtxarray *va);

        struct options
        {
            float maxerror, displacementscale;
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
        void refresh();
        void commitgeneration(bool rebuild);
        void cancelgeneration();
        bool reloadheightmap(const Texture *texture);
        bool conforming();
        void beginbuild();
        void endbuild();
        void prepareframe();
        void update(vtxarray *va, const vec &position);
        bool active(const vtxarray *va);
        struct stainvertex
        {
            vec base, offset;
        };
        using stainvisitor = void (*)(const stainvertex *, void *);
        using basegeometryvisitor = void (*)(int element, const stainvertex *, void *);
        uint64_t stainrevision();
        void visitstaintriangles(const vec &bbmin, const vec &bbmax, bool transparent, stainvisitor visit, void *data);
        bool visitbasegeometry(const vtxarray &va, basegeometryvisitor visit, void *data);
        int drawinstances(const vtxarray *va, int first, int count, instancepass pass = INSTANCE_POSITION);
        const uint *authoredindices(const vtxarray &va, int element, int offset, uint &length);
        bool exportgeometry(const vtxarray &va, vector<::vertex> &vertices, vector<uint> &indices, vector<uint> &lengths);
        void remove(vtxarray *va);
        void cleanupgpu();
        void renderdebug();
        float displacementmargin();
        const mesh &lastmesh();
        const statistics &laststatistics();
        void printstatistics(const statistics &stats);
    }
}

#endif
