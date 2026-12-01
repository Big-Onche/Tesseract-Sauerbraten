#ifndef SAUERRACT_GPU_PARTICLES_H
#define SAUERRACT_GPU_PARTICLES_H

#include <stdint.h>

namespace renderer
{
    namespace particles
    {
        struct alignas(16) GPUParticle
        {
            float position[3];
            float age;
            float velocity[3];
            float lifetime;
            float color[4];
            float size;
            float rotation;
            uint32_t material;
            uint32_t flags;
        };

        bool supported();
        bool initialized();
        bool initialize();
        void cleanup();
        void reset();
        void reinitialize();
        void onshadersloaded();
    }
}

#endif
