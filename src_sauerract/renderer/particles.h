#ifndef SAUERRACT_GPU_PARTICLES_H
#define SAUERRACT_GPU_PARTICLES_H

#include <stdint.h>

struct vec;

namespace renderer
{
    namespace particles
    {
        enum { END_BATCHES = 96 };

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
            uint32_t generation, bounces;
            float resttime;
            uint32_t contactrevision;
        };

        bool emitlegacy(int type, const vec &origin, const vec &direction, int fade, int color, float size, int gravity, int age, int icon);
        void update(float seconds);
        void pollstats();
        void render(int first, int end);
        void drawcollisiondebug();
        void beginmapdefinitions();
        void endmapdefinitions();
        void resetmapdefinitions();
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
