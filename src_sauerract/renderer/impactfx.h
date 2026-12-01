#ifndef SAUERRACT_IMPACTFX_H
#define SAUERRACT_IMPACTFX_H

struct vec;
struct partrenderer;

namespace renderer
{
    namespace impactfx
    {
        enum class Weapon { Shotgun, Chaingun, Pistol, Rifle };
        enum class ParticleRenderer { Sparks, Fragments, Smoke, TintedSmoke };

        void emitBulletImpact(Weapon weapon, const vec &from, const vec &end, bool legacySmoke);

        partrenderer &getParticleRenderer(ParticleRenderer kind);
        void clear();
        void update();
    }
}

#endif
