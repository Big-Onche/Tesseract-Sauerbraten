#ifndef TESSELATE_RENDERER_SKYLIGHT_H
#define TESSELATE_RENDERER_SKYLIGHT_H

struct ivec;
struct vec;

namespace renderer
{
    namespace skylight
    {
        void setup();
        void cleanup();
        void invalidate();
        void invalidate(const ivec &bbmin, const ivec &bbmax);
        void invalidatecubetints();
        void binddeferred(bool directional);
        void bindvolumetric(int unit);
        void bindreflection();
        vec ambientcolor();
    }
}

#endif
