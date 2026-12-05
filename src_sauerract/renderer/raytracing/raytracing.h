#ifndef SAUERRACT_RENDERER_RAYTRACING_H
#define SAUERRACT_RENDERER_RAYTRACING_H

namespace renderer
{
    namespace raytracing
    {
        enum
        {
            NODE_BINDING = 8, TRIANGLE_BINDING, BINDING_COUNT,
            BUFFER_COUNT = 2
        };

        enum Consumer
        {
            PARTICLE_COLLISIONS = 1 << 0
        };

        using SurfaceData = unsigned int (*)(unsigned int surface);

        bool supported();
        void require(Consumer consumer, bool enabled);
        void setsurfacedata(SurfaceData read);
        void worldchanged();
        void worldready();
        void mapchanged();
        void update();
        void cleanup();

        // Call prepare before binding or dispatching a world query.
        bool prepare();
        bool ready();
        unsigned int generation();
        unsigned long long bytes();
        // The caller supplies the compute program and manages bindings and synchronization.
        void bindscene();
        void dispatchindirect(unsigned int offset = 0);
    }
}

#endif
