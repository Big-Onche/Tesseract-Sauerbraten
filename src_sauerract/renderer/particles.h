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

        enum Material : uint32_t
        {
            MATERIAL_SMOKE,
            MATERIAL_SPARK,
            NUM_MATERIALS
        };

        struct EmissionRequest
        {
            float origin[3], radius;
            float velocity[3], velocityrandomness;
            float color[4];
            float minlifetime, maxlifetime; // Seconds.
            float minsize, maxsize;
            float rotation, rotationrandomness; // Radians.
            uint32_t material, flags;
            uint32_t seed, count;
        };

        bool emit(const EmissionRequest &request);
        void update(float seconds);
        void render();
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
