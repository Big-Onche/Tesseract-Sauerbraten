#ifndef SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H
#define SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H

#include "raytracing.h"

namespace renderer
{
    namespace raytracing
    {
        // std430 layouts in glsl/raytracing/traversal.cfg.
        struct Triangle
        {
            vec a;
            uint surface;
            vec b;
            uint surfacedata;
            vec c;
            uint padding;
        };

        struct Node
        {
            vec minimum;
            uint firstorescape;
            vec maximum;
            uint count;
        };

        struct Scene
        {
            vector<Triangle> triangles;
            vector<Node> nodes;
        };

        void extractworld(Scene &scene, SurfaceData surfacedata);
        void buildbvh(Scene &scene);
        const GLuint *scenebuffers();
    }
}

#endif
