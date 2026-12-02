#include "../../engine/engine.h"
#include "particles.h"

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        static double physicsclock = 0;
        static int physicsphase = 0, physicshz = 0;

        void detail::resetphysicsclock()
        {
            physicsclock = 0;
            physicsphase = physicshz = 0;
        }

        void detail::updatephysicsclock(int64_t millis, GPUEnvironment &environment)
        {
            if(physicshz != gpuphysicshz || !gpuphysics) physicsphase = 0;
            physicshz = gpuphysicshz;
            double step = 1.0 / physicshz;
            environment.timestep = float(step);
            environment.maxsteps = gpuphysicsmaxsubsteps;
            environment.enabled = gpuphysics;
            environment.time = float(physicsclock);
            if(!gpuphysics) return;
            // Accumulate in Hz-scaled milliseconds so exact game-time step boundaries survive rounding.
            int64_t phase = physicsphase + millis * physicshz;
            environment.steps = min(int(phase / 1000), gpuphysicsmaxsubsteps);
            physicsphase = int(phase % 1000);
            physicsclock += environment.steps * step;
        }

        void detail::setphysicsenvironment(GPUEnvironment &environment)
        {
            environment.gravity[0] = gpuparticlegravityx;
            environment.gravity[1] = gpuparticlegravityy;
            environment.gravity[2] = gpuparticlegravityz;
            vec wind(gpuparticlewindx, gpuparticlewindy, gpuparticlewindz);
            if(wind.squaredlen() > 1e-8f) wind.normalize();
            else wind = vec(0, 0, 0);
            loopi(3) environment.wind[i] = wind[i];
            environment.windstrength = gpuparticlewindstrength;
            environment.windturbulence = gpuparticlewindturbulence;
        }

        bool detail::physicsproperty(GPUEmitter &e, uint32_t &collision, const std::string &key, const Arguments &args)
        {
            if(key == "externalforce") return numbers(args, e.externalforce, 3, -10000, 10000);
            if(key == "collision") return args.size() == 1 && integer(args[0], collision, 0, 1);
            if(key == "collisionmode")
            {
                if(namedvalue(args, e.collisionmode, { "off", "screen", "world", "hybrid" })) return true;
                return args.size() == 1 && integer(args[0], e.collisionmode, COLLISION_OFF, COLLISION_HYBRID);
            }

            static const struct
            {
                const char *name;
                float GPUEmitter::*field;
                float minimum, maximum;
            } scalars[] =
            {
                { "mass", &GPUEmitter::mass, 0.001f, 10000 }, { "drag", &GPUEmitter::drag, 0, 1000 },
                { "angulardrag", &GPUEmitter::angulardrag, 0, 1000 }, { "buoyancy", &GPUEmitter::buoyancy, 0, 10000 },
                { "windinfluence", &GPUEmitter::windinfluence, 0, 100 }, { "gravityinfluence", &GPUEmitter::gravityinfluence, 0, 100 },
                { "turbulence", &GPUEmitter::turbulence, 0, 10000 }, { "turbulencescale", &GPUEmitter::turbulencescale, 0.0001f, 100 },
                { "turbulencespeed", &GPUEmitter::turbulencespeed, 0, 100 }, { "terminalvelocity", &GPUEmitter::terminalvelocity, 0, 100000 },
                { "maxvelocity", &GPUEmitter::maxvelocity, 0, 100000 }, { "collisionradius", &GPUEmitter::collisionradius, 0, 1024 },
                { "restitution", &GPUEmitter::restitution, 0, 1 }, { "friction", &GPUEmitter::friction, 0, 1 },
                { "surfaceinfluence", &GPUEmitter::surfaceinfluence, 0, 1 }, { "sleepvelocity", &GPUEmitter::sleepvelocity, 0, 1000 },
                { "sleepdelay", &GPUEmitter::sleepdelay, 0, 60 }
            };
            for(const auto &property : scalars)
                if(key == property.name) return numbers(args, &(e.*property.field), 1, property.minimum, property.maximum);

            static const struct
            {
                const char *name;
                uint32_t GPUEmitter::*field;
                uint32_t minimum, maximum;
            } integers[] =
            {
                { "physics", &GPUEmitter::physics, 0, 1 }, { "continuouscollision", &GPUEmitter::continuouscollision, 0, 1 },
                { "killoncollision", &GPUEmitter::killoncollision, 0, 1 }, { "stickoncollision", &GPUEmitter::stickoncollision, 0, 1 },
                { "collisionevents", &GPUEmitter::collisionevents, 0, 1 }, { "maxbounces", &GPUEmitter::maxbounces, 0, 65535 },
                { "maxcollisionsperstep", &GPUEmitter::maxcollisionsperstep, 1, 8 }
            };
            for(const auto &property : integers)
                if(key == property.name) return args.size() == 1 && integer(args[0], e.*property.field, property.minimum, property.maximum);
            return false;
        }
    }
}
