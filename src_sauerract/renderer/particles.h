#ifndef SAUERRACT_GPU_PARTICLES_H
#define SAUERRACT_GPU_PARTICLES_H

#include <stdint.h>

struct vec;
struct vec2;
struct vec4;
struct matrix3;

namespace renderer
{
    namespace particles
    {
        enum { END_BATCHES = 96 };
        enum { MAX_SUN_SHADOWS = 8, MAX_LOCAL_SHADOWS = 16 };

        struct Light
        {
            vec4 position, color, secondary, attenuation, spot, shadow, atlas, shape, axisX, axisY;
        };
        void preparelighting();
        void collectlighting(bool forward, bool local);
        void addlight(const Light &light, const vec4 &bounds);
        void addsunshadow(int split, const matrix3 &basis, const vec &center, const vec &bounds);
        void addlocalshadow(const vec &origin, float radius, const vec &direction, int spot, const vec2 &atlas);
        void initshadowglobals();
        void bindshadowmap();
        bool hasshadowmap();
        void drawshadowdebug();
        void bindlightingresources(int &cascades, int &hints, int &filter, bool &rectangle, int *atlasstate);
        void restorelightingresources(const int *atlasstate);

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
