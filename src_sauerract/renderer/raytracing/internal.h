#ifndef SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H
#define SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H

#include "raytracing.h"

#include <atomic>
#include <vector>

namespace renderer
{
    namespace raytracing
    {
        enum Layout { BINARY, CWBVH, LAYOUT_COUNT };
        enum { RT_WORKLOADS = 5, RT_RAYS_PER_WORKLOAD = 8192 };

        struct Triangle
        {
            vec a;
            uint surface;
            vec b;
            uint surfacedata;
            vec c;
            uint primitive;
        };

        struct ShadingVertex
        {
            vec2 uv;
            uint normal;
        };

        struct Shading
        {
            ShadingVertex vertices[3];
            uint alternate;
        };

        struct SourceBatch
        {
            uint first, count, surface, surfacedata, alternate;
        };

        struct SourceMesh
        {
            std::vector<vertex> vertices;
            std::vector<uint> indices;
            std::vector<SourceBatch> batches;
            uint base = 0;
            bool flat = false, flippednormals = false;
        };

        struct Ray
        {
            vec origin;
            float minimum;
            vec direction;
            float maximum;
        };

        struct Hit
        {
            float distance, u, v;
            uint primitive;
        };

        struct LayoutData
        {
            std::vector<uint> words;
            uint nodes = 0;
            double conversionms = 0;
        };

        struct Scene
        {
            std::atomic<bool> cancelled{false}, done{false};
            std::vector<SourceMesh> source;
            std::vector<Triangle> triangles;
            std::vector<Shading> shading;
            std::vector<Ray> rays;
            std::vector<Hit> reference;
            LayoutData layouts[LAYOUT_COUNT];
            uint generation = 0;
            int layout = BINARY;
            bool comparison = false, validate = false;
            double buildms = 0;
        };

        struct Storage
        {
            GLuint buffers[BUFFER_COUNT] = {};
            size_t bytes = 0;
        };

        void snapshotworld(Scene &scene, SurfaceData surfacedata);
        void extractworld(Scene &scene);
        void buildbvh(Scene &scene);
        void bind(const Storage &storage);
        bool upload(const Scene &scene, int layout, Storage &target, double *elapsed = NULL);
        void release(Storage &storage);

        void startbenchmark(bool validate);
        void benchmarkready(Scene &scene);
        void pollbenchmark();
        void cancelbenchmark();
        bool requestbenchmark(std::vector<Ray> &rays, bool validate);
        bool benchmarkbusy();
    }
}

#endif
