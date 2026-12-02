#include "../../engine/engine.h"
#include "particles.h"
#include <cmath>

namespace renderer
{
    namespace particles
    {
        using namespace detail;

        struct EmitterInstance
        {
            vec origin, angles;
            char name[64];
            uint32_t id, seed, emitted;
            int emitter, owner;
            double fraction;
        };

        static EmitterInstance instances[MAX_INSTANCES] = {};
        static uint32_t nextinstance = 0, instanceseed = 0, nextburst = 0;
        static int numinstances = 0;

        static QueuedEmission requests[MAX_REQUESTS] = {};

        static uint32_t requestedparticles = 0;
        static int numrequests = 0;
        static unsigned long long submittedrequests = 0, droppedcpu = 0;
        static int mapinstancebase = 0;
        static uint32_t mapseedbase = 0;

        static bool bakecurve(const Arguments &args, GPUEmitter &emitter, int component, int width, float limit)
        {
            enum { MAX_KEYS = 32 };
            int stride = width + 1, count = int(args.size()) / stride;
            if(count < 2 || count > MAX_KEYS || int(args.size()) != count*stride) return false;

            float keys[MAX_KEYS][4] = {};
            loopi(count)
            {
                if(!number(args[i*stride], keys[i][0], 0, 1) || (i && keys[i][0] <= keys[i-1][0])) return false;
                loopj(width) if(!number(args[i*stride+1+j], keys[i][1+j], 0, limit)) return false;
            }

            int segment = 0;
            loopi(CURVE_SAMPLES)
            {
                float t = float(i) / (CURVE_SAMPLES - 1);
                while(segment + 2 < count && t > keys[segment+1][0]) ++segment;
                const float *left = keys[segment], *right = keys[segment+1];
                float weight = clamp((t-left[0]) / (right[0]-left[0]), 0.0f, 1.0f);
                CurveSample &sample = emitter.curve[i];
                float *channels[] = { sample.color, &sample.size, &sample.alpha, &sample.emissive, &sample.speed, &sample.density,
                                      &sample.width, &sample.height, &sample.deformation, &sample.erosion, &sample.distortion };
                loopj(width) channels[component][j] = left[j+1] + weight*(right[j+1]-left[j+1]);
            }
            return true;
        }

        bool detail::emitterproperty(EmitterDefinition &entry, const Definitions &registry, uint32_t &collision, const std::string &key,
                                    const Arguments &args)
        {
            GPUEmitter &e = entry.gpu;
            if(key == "material")
            {
                if(args.size() != 1) return false;
                entry.material = finddefinition(registry.materials, args[0].c_str());
                if(entry.material >= 0) return true;
                conoutf(CON_ERROR, "[GPU Particles] Unknown material '%s'", args[0].c_str());
                return false;
            }
            if(key == "burstcount") return args.size() == 1 && integer(args[0], entry.burst, 0, 65536);
            if(key == "emissionrate") return numbers(args, &entry.rate, 1, 0, 65536);
            if(key == "emissionshape") return namedvalue(args, e.shape, { "point", "sphere", "box", "cone" });
            if(key == "emissionradius") return numbers(args, &e.radius, 1, 0, 10000);
            if(key == "emissionextents") return numbers(args, e.extents, 3, 0, 10000);
            if(key == "coneheight") return numbers(args, &e.coneheight, 1, 0.001f, 10000);
            if(key == "direction")
            {
                if(!numbers(args, e.direction, 3, -10000, 10000)) return false;
                vec direction(e.direction);
                if(direction.squaredlen() < 1e-8f) return false;
                direction.normalize();
                loopi(3) e.direction[i] = direction[i];
                return true;
            }
            if(key == "lifetime") return range(args, e.lifetime, 0.001f, 3600);
            if(key == "size") return range(args, e.size, 0.001f, 10000);
            if(key == "velocity") return numbers(args, e.velocity, 3, -10000, 10000);
            if(key == "velocityrandom") return numbers(args, &e.velocityrandom, 1, 0, 10000);
            if(key == "rotation") return range(args, e.rotation, -36000, 36000);
            if(key == "angularvelocity") return range(args, e.angularvelocity, -36000, 36000);
            if(key == "color") return numbers(args, e.color, 3, 0, 100);
            if(key == "opacity") return numbers(args, &e.opacity, 1, 0, 1);
            if(key == "gravity") return numbers(args, e.gravity, 3, -10000, 10000);
            if(key == "seed") return args.size() == 1 && integer(args[0], entry.seed, 0, UINT32_MAX);
            if(key == "coloroverlife") return bakecurve(args, e, 0, 3, 100);
            if(key == "sizeoverlife") return bakecurve(args, e, 1, 1, 100);
            if(key == "alphaoverlife") return bakecurve(args, e, 2, 1, 1);
            if(key == "emissiveoverlife") return bakecurve(args, e, 3, 1, 100);
            if(key == "velocityoverlife") return bakecurve(args, e, 4, 1, 100);
            if(key == "densityoverlife") return bakecurve(args, e, 5, 1, 100);
            if(key == "widthoverlife") return bakecurve(args, e, 6, 1, 100);
            if(key == "heightoverlife") return bakecurve(args, e, 7, 1, 100);
            if(key == "deformationoverlife") return bakecurve(args, e, 8, 1, 4);
            if(key == "erosionoverlife") return bakecurve(args, e, 9, 1, 1);
            if(key == "distortionoverlife") return bakecurve(args, e, 10, 1, 4);
            return physicsproperty(e, collision, key, args);
        }

        void detail::integratecurvedistance(GPUEmitter &emitter)
        {
            for(int i = 1; i < CURVE_SAMPLES; ++i)
            {
                CurveSample &sample = emitter.curve[i];
                const CurveSample &previous = emitter.curve[i-1];
                sample.distance = previous.distance + (previous.speed + sample.speed) * (0.5f / (CURVE_SAMPLES - 1));
            }
        }

        static int emitterid(uint32_t flags)
        {
            return int(flags & 63u);
        }

        static int batchid(uint32_t flags)
        {
            return int((flags >> 6) & 127u);
        }

        bool detail::emissionqueuefull()
        {
            return numrequests >= MAX_REQUESTS || requestedparticles >= uint32_t(poolcapacity());
        }

        bool detail::hasemissions()
        {
            return numrequests != 0;
        }

        void detail::clearemissions()
        {
            numrequests = 0;
            requestedparticles = 0;
        }

        bool detail::emit(QueuedEmission request)
        {
            if(!initialized() || !request.count) return false;
            if(emissionqueuefull()) return false;
            request.count = min(request.count, uint32_t(poolcapacity()) - requestedparticles);
            requestedparticles += request.count;
            request.end = requestedparticles;
            requests[numrequests++] = request;
            return true;
        }

        void detail::dispatchemissions(double time, double *batchuntil, bool *batchinstant)
        {
            const Definitions &definitions = currentdefinitions();
            const ShaderPrograms &programs = shaderprograms();
            loopi(numrequests)
            {
                QueuedEmission &request = requests[i];
                if(request.flags & LEGACY) request.age += (uint32_t(lastmillis) - request.padding[0]) * 0.001f;
                int batch = batchid(request.flags);
                if(request.flags & INSTANT) batchinstant[batch] = true;
                else
                {
                    const GPUEmitter &e = definitions.emitters[emitterid(request.flags)].gpu;
                    bool legacy = (request.flags & LEGACY) != 0;
                    double until = time + (legacy ? request.lifetime : e.lifetime[1]) + 0.001;
                    batchuntil[batch] = max(batchuntil[batch], until);
                    if(!legacy && e.physics && e.collisionmode != COLLISION_OFF)
                        extendcollisionlifetime(e.collisionmode, until);
                }
            }
            bindbuffer(EXTRA_BINDING, REQUESTS);
            glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, numrequests * sizeof(QueuedEmission), requests);
            glUseProgram_(programs.kernels[SPAWN]);
            glUniform1i_(programs.uniforms.spawnside, aliveside());
            glUniform1i_(programs.uniforms.requestcount, numrequests);
            glUniform1i_(programs.uniforms.requestedparticles, requestedparticles);
            glDispatchCompute_(groupcount(requestedparticles), 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            submittedrequests += numrequests;
            clearemissions();
        }

        static uint32_t nextseed(uint32_t &state)
        {
            return (state = state * 1664525u + 1013904223u);
        }

        static int emitcustom(int id, const vec &position, const vec &angles, uint32_t seed, uint32_t count, uint32_t first = 0,
                              float age = 0, float spacing = 0, float size = 1)
        {
            if(!count) return 0;
            const Definitions &definitions = currentdefinitions();
            QueuedEmission request = {};
            loopi(3)
            {
                request.origin[i] = position[i];
                request.angles[i] = angles[i];
            }
            request.material = definitions.emitters[id].material;
            request.flags = uint32_t(id) | ((LEGACY_BATCHES + request.material) << 6);
            request.seed = seed;
            request.age = age;
            request.gravity = spacing;
            request.size = size;
            request.count = count;
            request.padding[0] = first;
            uint32_t previous = requestedparticles;
            emit(request);
            uint32_t emitted = requestedparticles - previous;
            droppedcpu += count - emitted;
            return int(emitted);
        }

        bool emitdistortion(const char *name, const vec &origin, float size, int age)
        {
            if(!initialized() || !std::isfinite(size) || size <= 0) return false;
            if(!distortionenabled()) return true;
            const Definitions &definitions = currentdefinitions();
            const int id = finddefinition(definitions.emitters, name);
            if(id < 0) return false;
            const EmitterDefinition &entry = definitions.emitters[id];
            emitcustom(id, origin, vec(0, 0, 0), entry.seed ^ nextseed(nextburst), entry.burst, 0, age*0.001f, 0, size);
            return true;
        }

        static bool finitevector(const vec &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        void detail::emitburst(char *name, float *x, float *y, float *z)
        {
            const Definitions &definitions = currentdefinitions();
            int id = finddefinition(definitions.emitters, name);
            vec position(*x, *y, *z);
            if(!initialized() || inmapdefinitions() || mainmenu || id < 0 || !finitevector(position))
            {
                conoutf(CON_WARN, "[GPU Particles] Burst '%s' requires a known emitter, finite position and an active GPU particle map", name);
                intret(0);
                return;
            }
            const EmitterDefinition &entry = definitions.emitters[id];
            intret(emitcustom(id, position, vec(0, 0, 0), entry.seed ^ nextseed(nextburst), entry.burst));
        }

        void detail::startemitter(char *name, float *x, float *y, float *z)
        {
            const Definitions &registry = emitterdefinitions();
            int id = finddefinition(registry.emitters, name);
            vec position(*x, *y, *z);
            if(id < 0 || !finitevector(position) || numinstances >= MAX_INSTANCES || nextinstance >= 0x7FFFFFFFu)
            {
                conoutf(CON_ERROR, "[GPU Particles] Cannot start '%s': unknown emitter, invalid position or instance limit", name);
                intret(0);
                return;
            }

            EmitterInstance &instance = instances[numinstances++];
            instance.origin = position;
            instance.angles = vec(0, 0, 0);
            copystring(instance.name, name);
            instance.id = ++nextinstance;
            instance.emitter = id;
            instance.owner = -1;
            instance.seed = registry.emitters[id].seed ^ nextseed(instanceseed);
            instance.emitted = 0;
            instance.fraction = 0;
            intret(int(instance.id));
        }

        static int instanceindex(int id)
        {
            for(int i = inmapdefinitions() ? mapinstancebase : 0; i < numinstances; ++i) if(instances[i].id == uint32_t(id)) return i;
            conoutf(CON_WARN, "[GPU Particles] Unknown instance %d", id);
            return -1;
        }

        void detail::stopemitter(int *id)
        {
            int index = instanceindex(*id);
            if(index >= 0) instances[index] = instances[--numinstances];
        }

        void detail::moveemitter(int *id, float *x, float *y, float *z)
        {
            int index = instanceindex(*id);
            vec position(*x, *y, *z);
            if(index >= 0 && finitevector(position)) instances[index].origin = position;
        }

        void detail::orientemitter(int *id, float *yaw, float *pitch, float *roll)
        {
            int index = instanceindex(*id);
            vec angles(*yaw, *pitch, *roll);
            if(index >= 0 && finitevector(angles))
            {
                loopi(3) angles[i] = std::fmod(angles[i], 360.0f) * RAD;
                instances[index].angles = angles;
            }
        }

        void detail::setemitterowner(int *id, int *owner)
        {
            int index = instanceindex(*id);
            if(index >= 0 && *owner >= -1) instances[index].owner = *owner;
        }

        void detail::updateinstances(float seconds)
        {
            if(seconds <= 0) return;
            const Definitions &definitions = currentdefinitions();
            double elapsed = min(seconds, 0.1f);
            loopi(numinstances)
            {
                EmitterInstance &instance = instances[i];
                const EmitterDefinition &entry = definitions.emitters[instance.emitter];
                instance.fraction += elapsed * entry.rate;
                uint32_t count = uint32_t(instance.fraction);
                instance.fraction -= count;
                if(count)
                {
                    float spacing = 1.0f / entry.rate;
                    float age = float(count - 1 + instance.fraction) * spacing;
                    emitcustom(instance.emitter, instance.origin, instance.angles, instance.seed, count, instance.emitted, age, spacing);
                    instance.emitted += count;
                }
            }
        }

        void detail::listemitters()
        {
            const Definitions &definitions = currentdefinitions();
            loopi(MAX_EMITTERS) if(definitions.emitters[i].name[0])
            {
                const EmitterDefinition &entry = definitions.emitters[i];
                conoutf(CON_INIT, "%d  %s  material %s  burst %u  rate %.2f/s", i, entry.name, definitions.materials[entry.material].name,
                        unsigned(entry.burst), entry.rate);
            }
        }

        void detail::listinstances()
        {
            loopi(numinstances)
            {
                const EmitterInstance &instance = instances[i];
                conoutf(CON_INIT, "%u  %s  (%.2f %.2f %.2f)  owner %d", unsigned(instance.id), instance.name, instance.origin.x,
                        instance.origin.y, instance.origin.z, instance.owner);
            }
        }

        void detail::emitdemo(int *count)
        {
            const Definitions &definitions = currentdefinitions();
            if(!initialized() || !player || mainmenu)
            {
                conoutf(CON_WARN, "[GPU Particles] Enable gpuparticles on supported hardware and load a map first.");
                return;
            }
            int smoke = finddefinition(definitions.emitters, "demo_smoke"), spark = finddefinition(definitions.emitters, "demo_spark");
            if(smoke < 0 || spark < 0) return;
            int remaining = clamp(*count, 0, poolcapacity());
            vec forward;
            vecfromyawpitch(player->yaw, player->pitch, 1, 0, forward);
            vec origin = vec(player->o).madd(forward, 16.0f), angles(0, 0, 0);
            emitcustom(smoke, origin, angles, nextseed(nextburst), remaining - remaining / 2);
            emitcustom(spark, origin, angles, nextseed(nextburst), remaining / 2);
        }

        void detail::remapinstances(const Definitions &candidate)
        {
            for(int i = 0; i < numinstances;)
            {
                EmitterInstance &instance = instances[i];
                int id = finddefinition(candidate.emitters, instance.name);
                if(id < 0) { instance = instances[--numinstances]; continue; }
                instance.emitter = id;
                ++i;
            }
        }

        void detail::beginmapinstances()
        {
            mapinstancebase = numinstances;
            mapseedbase = instanceseed;
        }

        void detail::rollbackmapinstances()
        {
            numinstances = mapinstancebase;
            instanceseed = mapseedbase;
        }

        void detail::resetmapinstances()
        {
            numinstances = 0;
            instanceseed = nextburst = 0;
        }

        int detail::instancecount()
        {
            return numinstances;
        }

        EmissionStats detail::emissionstats()
        {
            return { numrequests, submittedrequests, droppedcpu, legacyfallbackcount() };
        }
    }
}
