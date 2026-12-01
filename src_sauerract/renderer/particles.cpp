#include "../engine/engine.h"
#include "particles.h"
#include "bvh.h"

#include <stddef.h>
#include <cmath>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <vector>

extern float particlebright;
extern int softparticles, maxparticles, fewparticles;

namespace renderer
{
    namespace particles
    {
        static_assert(alignof(GPUParticle) == 16 && sizeof(GPUParticle) == 80, "Invalid std430 particle stride");
        static_assert(offsetof(GPUParticle, position) == 0 && offsetof(GPUParticle, age) == 12, "Invalid particle position or age offset");
        static_assert(offsetof(GPUParticle, velocity) == 16 && offsetof(GPUParticle, lifetime) == 28, "Invalid velocity or lifetime offset");
        static_assert(offsetof(GPUParticle, color) == 32, "Invalid particle color offset");
        static_assert(offsetof(GPUParticle, size) == 48 && offsetof(GPUParticle, rotation) == 52, "Invalid size or rotation offset");
        static_assert(offsetof(GPUParticle, material) == 56 && offsetof(GPUParticle, flags) == 60, "Invalid material or flags offset");
        static_assert(offsetof(GPUParticle, generation) == 64 && offsetof(GPUParticle, contactrevision) == 76, "Invalid particle state offset");


        enum Buffer { POOL, ALIVE_A, ALIVE_B, DEAD, COUNTERS, REQUESTS, DISPATCH, KEYS, SORTED, DRAW, MATERIALS, EMITTERS, STATS, ENVIRONMENT,
                      NUM_BUFFERS };
        enum { POOL_BINDING, SOURCE_BINDING, DEST_BINDING, DEAD_BINDING, COUNTER_BINDING, EXTRA_BINDING, MATERIAL_BINDING, EMITTER_BINDING,
               NUM_BINDINGS, WORLD_BINDINGS = worldbvh::TRIANGLE_BINDING + 1, ENVIRONMENT_BINDING = 0 };
        enum { MIN_CAPACITY = 1024, MAX_WORKGROUP_SIZE = 256, MAX_REQUESTS = 8192, MAX_MATERIALS = 64, MAX_EMITTERS = 64,
               MAX_INSTANCES = 256, LEGACY_BATCHES = 32, DEPTH_BINS = 16, CURVE_SAMPLES = 32, MAX_COLLISION_EVENTS = 2048 };
        enum { BLEND_ALPHA, BLEND_ADDITIVE, BLEND_MULTIPLY };
        enum { BILLBOARD_CAMERA, BILLBOARD_VELOCITY, BILLBOARD_DIRECTIONAL, BILLBOARD_STRETCHED, BILLBOARD_SEGMENT, BILLBOARD_TRAIL };
        enum { SHAPE_POINT, SHAPE_SPHERE, SHAPE_BOX, SHAPE_CONE };
        enum { COLLISION_OFF, COLLISION_SCREEN, COLLISION_WORLD, COLLISION_HYBRID, COLLISION_UNSET };
        // The low 20 bits hold the emitter ID, draw batch and legacy atlas/rotation bits.
        enum : uint32_t { LEGACY = 1u << 20, INSTANT = 1u << 21, ROTATE = 1u << 23 };
        static_assert(END_BATCHES == LEGACY_BATCHES + MAX_MATERIALS && PART_LENS_FLARE < LEGACY_BATCHES &&
                      MAX_EMITTERS <= 64 && END_BATCHES <= 128, "Invalid particle flag or batch layout");

        struct alignas(16) CollisionEvent
        {
            uint32_t particle, generation, emitter, material;
            float position[3], energy;
            float normal[3], flags;
            float incoming[3], padding0;
            float outgoing[3], padding1;
        };

        struct PoolStats
        {
            uint32_t alive[2], dead, dropped, draws, queries, intersections, sleeping, events, droppedevents;
        };

        struct alignas(16) PoolCounters
        {
            PoolStats stats;
            uint32_t padding[2];
            uint32_t bins[END_BATCHES * DEPTH_BINS], offsets[END_BATCHES * DEPTH_BINS];
            CollisionEvent events[MAX_COLLISION_EVENTS];
        };

        struct alignas(16) GPUEnvironment
        {
            float gravity[3], time;
            float wind[3], windstrength;
            float windturbulence, timestep, padding[2];
            int32_t steps, maxsteps, enabled, collisiondebug;
            uint32_t collisionmodes, worldroot, worldrevision, padding2;
        };

        struct alignas(16) QueuedEmission
        {
            float origin[3], age;
            float direction[3], gravity;
            float color[3], size;
            float angles[3], lifetime;
            uint32_t material, flags, seed, count, end, padding[3];
        };

        struct alignas(16) GPUMaterial
        {
            float color[3], opacity;
            float emissive, softdistance, stretch, alphacutoff;
            uint32_t blend, billboard, columns, rows;
            float animationrate, legacybrightness, padding[2];
        };

        struct alignas(16) CurveSample
        {
            float color[3], size;
            float alpha, emissive, speed, distance;
        };

        struct alignas(16) GPUEmitter
        {
            float gravity[3];
            uint32_t shape;
            float direction[3], radius;
            float extents[3], coneheight;
            float velocity[3], velocityrandom;
            float lifetime[2], size[2];
            float rotation[2], angularvelocity[2];
            float color[3], opacity;
            float mass, drag, angulardrag, buoyancy;
            float windinfluence, turbulence, turbulencescale, turbulencespeed;
            float terminalvelocity, maxvelocity, gravityinfluence, surfaceinfluence;
            float externalforce[3], sleepdelay;
            float collisionradius, restitution, friction, sleepvelocity;
            uint32_t physics, collisionmode, maxbounces, maxcollisionsperstep;
            uint32_t continuouscollision, killoncollision, stickoncollision, collisionevents;
            CurveSample curve[CURVE_SAMPLES];
        };

        struct DispatchCommand
        {
            uint32_t x, y, z, padding;
        };

        struct DrawCommand
        {
            uint32_t count, instancecount, first, baseinstance;
        };

        static_assert(sizeof(CollisionEvent) == 80 && offsetof(CollisionEvent, outgoing) == 64 && sizeof(PoolStats) == 40 &&
                      offsetof(PoolCounters, bins) == 48 && offsetof(PoolCounters, events) == 48 + 8 * END_BATCHES * DEPTH_BINS,
                      "Invalid std430 counters or collision events layout");
        static_assert(sizeof(GPUEnvironment) == 80 && offsetof(GPUEnvironment, steps) == 48 && offsetof(GPUEnvironment, collisionmodes) == 64,
                      "Invalid std140 environment layout");
        static_assert(sizeof(QueuedEmission) == 96 && offsetof(QueuedEmission, direction) == 16 &&
                      offsetof(QueuedEmission, color) == 32 && offsetof(QueuedEmission, angles) == 48 &&
                      offsetof(QueuedEmission, material) == 64 && offsetof(QueuedEmission, end) == 80, "Invalid std430 emission layout");
        static_assert(sizeof(GPUMaterial) == 64 && offsetof(GPUMaterial, emissive) == 16 && offsetof(GPUMaterial, blend) == 32 &&
                      offsetof(GPUMaterial, animationrate) == 48, "Invalid std430 material layout");
        static_assert(sizeof(CurveSample) == 32 && offsetof(CurveSample, alpha) == 16 && offsetof(CurveSample, distance) == 28 &&
                      sizeof(GPUEmitter) == 224 + CURVE_SAMPLES * sizeof(CurveSample) && offsetof(GPUEmitter, shape) == 12 &&
                      offsetof(GPUEmitter, direction) == 16 && offsetof(GPUEmitter, extents) == 32 && offsetof(GPUEmitter, velocity) == 48 &&
                      offsetof(GPUEmitter, lifetime) == 64 && offsetof(GPUEmitter, rotation) == 80 && offsetof(GPUEmitter, color) == 96 &&
                      offsetof(GPUEmitter, mass) == 112 && offsetof(GPUEmitter, physics) == 192 &&
                      offsetof(GPUEmitter, curve) == 224, "Invalid std430 emitter layout");
        static_assert(sizeof(DispatchCommand) == 16 && offsetof(DispatchCommand, z) == 8, "Invalid indirect dispatch layout");
        static_assert(sizeof(DrawCommand) == 16 && offsetof(DrawCommand, instancecount) == 4 && offsetof(DrawCommand, baseinstance) == 12,
                      "Invalid indirect draw layout");

        struct MaterialDefinition
        {
            char name[64] = {}, texture[MAXSTRLEN] = {};
            Texture *tex = NULL;
            GPUMaterial gpu = { { 1, 1, 1 }, 1, 0, 0, 0, 0, BLEND_ALPHA, BILLBOARD_CAMERA, 1, 1, 0, 0, {} };
        };

        struct EmitterDefinition
        {
            char name[64] = {};
            int material = -1;
            uint32_t burst = 1, seed = 1;
            float rate = 0;
            GPUEmitter gpu = {};
        };

        struct Definitions
        {
            MaterialDefinition materials[MAX_MATERIALS];
            EmitterDefinition emitters[MAX_EMITTERS];
            int legacy[PART_LENS_FLARE + 1];

            Definitions()
            {
                loopi(PART_LENS_FLARE + 1) legacy[i] = -1;
            }
        };

        struct LegacyType
        {
            const char *name, *fallback;
            uint8_t randommask;
        };

        static const LegacyType legacytypes[] =
        {
            { "blood", NULL, 0x7F },
            { "grass", "world collision", 0 },
            { "water", NULL, 0 },
            { "smoke", NULL, 0x1F << 2 },
            { "steam", NULL, 0x1F << 2 },
            { "flame", NULL, 0x61 },
            { "fireball1", NULL, 0 },
            { "fireball2", NULL, 0 },
            { "fireball3", NULL, 0 },
            { "streak", NULL, 0 },
            { "lightning", "tracked endpoints and animated segmented lightning", 0 },
            { "explosion", "specialized growing sphere and inside-camera pass", 0 },
            { "explosion_blue", "specialized growing sphere and inside-camera pass", 0 },
            { "spark", NULL, 0x1F << 2 },
            { "edit", NULL, 0x1F << 2 },
            { "snow", NULL, 0x7F },
            { "muzzle_flash1", "tracked muzzle position", 0 },
            { "muzzle_flash2", "tracked muzzle position", 0 },
            { "muzzle_flash3", "tracked muzzle position", 0 },
            { "hud_icon", NULL, 0 },
            { "hud_icon_grey", NULL, 0 },
            { "text", "dynamic world text", 0 },
            { "text_icon", "dynamic text and item icons", 0 },
            { "meter", "mutable progress and untextured meter geometry", 0 },
            { "meter_vs", "mutable progress and two-color meter geometry", 0 },
            { "haze_noise", "scene refraction and soft depth", 0 },
            { "haze_muzzle_flash", "scene refraction and tracked muzzle position", 0 },
            { "impact_spark", "surface collision and clipped spark geometry", 0 },
            { "impact_chip", "surface collision, bouncing fragment mesh and per-surface textures", 0 },
            { "impact_plume", "surface collision, expansion and wall clipping", 0 },
            { "impact_tinted_plume", "surface collision, expansion and wall clipping", 0 },
            { "lens_flare", "visibility queries, screen alignment and separate layer", 0 }
        };
        static_assert(sizeof(legacytypes) / sizeof(legacytypes[0]) == PART_LENS_FLARE + 1, "Missing legacy particle type");

        struct EmitterInstance
        {
            vec origin, angles;
            char name[64];
            uint32_t id, seed, emitted;
            int emitter, owner;
            double fraction;
        };

        struct MapDefinition
        {
            enum Kind { MATERIAL, EMITTER, LEGACY_MAPPING } kind;
            std::string name, body;
        };

        static Definitions definitions, globaldefinitions;
        static std::vector<MapDefinition> mapdefinitions, pendingmap;
        static bool definitionsloaded = false, texturesretained = false, loadingmap = false, invalidmap = false;
        static EmitterInstance instances[MAX_INSTANCES] = {};
        static uint32_t nextinstance = 0, instanceseed = 0, nextburst = 0;
        static int numinstances = 0;

        struct Limits
        {
            GLint64EXT blocksize;
            GLint bindings, computeblocks, vertexblocks, groups, workgroupsize, capacity;
        };

        enum { INITIALIZE, SPAWN, PREPARE, SIMULATE, DRAW_COMMANDS, SCATTER, NUM_KERNELS };
        static const char * const sourcenames[] = { "shared", "initialize", "emit", "prepare", "simulate", "drawcommands", "scatter", "vertex",
                                                   "fragment", "collisiondebugvertex", "collisiondebugfragment" };
        enum { SHARED_SOURCE = 0, FIRST_KERNEL_SOURCE, VERTEX_SOURCE = FIRST_KERNEL_SOURCE + NUM_KERNELS, FRAGMENT_SOURCE,
               DEBUG_VERTEX_SOURCE, DEBUG_FRAGMENT_SOURCE, NUM_SOURCES };
        static_assert(sizeof(sourcenames) / sizeof(sourcenames[0]) == NUM_SOURCES, "Invalid particle shader stage list");
        static char *sources[NUM_SOURCES] = {};
        static GLuint buffers[NUM_BUFFERS] = {}, kernels[NUM_KERNELS] = {}, drawprogram = 0, debugprogram = 0, vao = 0, collisionqueries[2] = {};
        static struct
        {
            GLint poolcapacity, spawnside, requestcount, requestedparticles, prepareside, maxdispatchgroups, simulateside, deltatime, scatterSide;
            GLint sortcamera, sortdirection, legacylimit, fewlimit, viewprojection, right, up, ldrscale, batch, camera, fogcolor, fogdensity;
            GLint depthprojection;
            GLint radialfog, depthscale, depthformat, multisample, soft, brightness;
            GLint collisionview, collisionworld, collisionviewport, collisiondepthscale, collisiondepthmode, debugview, debugscale;
        } uniforms;
        static QueuedEmission requests[MAX_REQUESTS] = {};
        static int capacity = 0, workgroupsize = 0, maxdispatchgroups = 0, aliveside = 0, numrequests = 0;
        static uint32_t requestedparticles = 0;
        static unsigned long long submittedrequests = 0, droppedcpu = 0, legacyoverflow = 0;
        static double simulationtime = 0, batchuntil[END_BATCHES] = {};
        static double physicsclock = 0, collisionuntil[COLLISION_HYBRID + 1] = {};
        static int physicsphase = 0, physicshz = 0;
        static bool batchinstant[END_BATCHES] = {};
        static bool shadersready = false, submitted = false, worldcollisioncapable = false;
        static bool collisiondebugframe = false, collisionworldwarning = false;
        static PFNGLFENCESYNCPROC fenceSync = NULL;
        static PFNGLCLIENTWAITSYNCPROC clientWaitSync = NULL;
        static PFNGLDELETESYNCPROC deleteSync = NULL;
        static GLsync statsfence = NULL;
        static PoolStats stats = {};
        static bool collisionstatsrequested = false, collisionstatspending = false, collisiontimed = false;
        static int lastupdate = 0;

        static void releasepool();
        static void releasetextures(Definitions &registry);
        static bool uploaddefinitions(const Definitions &candidate);
        static void report();
        VARFP(gpuparticles, 0, 0, 1, reinitialize());
        VARFP(gpuparticlesmax, MIN_CAPACITY, 262144, 4194304, { if(gpuparticles) reinitialize(); });
        VARFP(gpuparticlesdebug, 0, 0, 1, { if(gpuparticlesdebug && shadersready) report(); });
        VARP(gpuphysics, 0, 1, 1);
        VARP(gpuphysicshz, 30, 60, 240);
        VARP(gpuphysicsmaxsubsteps, 1, 4, 16);
        VARP(gpuparticlecollisions, 0, 1, 1);
        VARP(gpuparticlecollisiondebug, 0, 0, 1);
        FVARP(gpuparticlegravityx, -10000, 0, 10000);
        FVARP(gpuparticlegravityy, -10000, 0, 10000);
        FVARP(gpuparticlegravityz, -10000, -9.81f, 10000);
        FVARP(gpuparticlewindx, -1, 1, 1);
        FVARP(gpuparticlewindy, -1, 0, 1);
        FVARP(gpuparticlewindz, -1, 0, 1);
        FVARP(gpuparticlewindstrength, 0, 0, 10000);
        FVARP(gpuparticlewindturbulence, 0, 0, 10000);

        static void gpuparticleshader(char *name, char *source)
        {
            loopi(NUM_SOURCES) if(!strcmp(name, sourcenames[i]))
            {
                DELETEA(sources[i]);
                sources[i] = newstring(source);
                if(shadersready && gpuparticles) reinitialize();
                return;
            }
            conoutf(CON_WARN, "[GPU Particles] Unknown shader stage %s", name);
        }
        COMMAND(gpuparticleshader, "ss");

        static Limits querylimits()
        {
            Limits limits = {};
            if(!shadersready || !glcomputeversion || !hasSSBO || !hasUBO || !glMemoryBarrier_ || !glDispatchComputeIndirect_ ||
               !glDrawArraysIndirect_ || !glBindBufferBase_ || !glBindBufferRange_ || !glGetIntegeri_v_ || !glGetInteger64v_ || !glGetInteger64i_v_ ||
               !glGenVertexArrays_ || !glBindVertexArray_ || !glDeleteVertexArrays_ || !glEnablei_ || !glDisablei_ ||
               !glBlendFuncSeparatei_ || !glBlendEquationSeparatei_) return limits;

            GLint groupx = 0, invocations = 0;
            glGetIntegerv(GL_MAX_COMPUTE_WORK_GROUP_INVOCATIONS, &invocations);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_SIZE, 0, &groupx);
            glGetIntegeri_v_(GL_MAX_COMPUTE_WORK_GROUP_COUNT, 0, &limits.groups);
            glGetIntegerv(GL_MAX_SHADER_STORAGE_BUFFER_BINDINGS, &limits.bindings);
            glGetIntegerv(GL_MAX_COMPUTE_SHADER_STORAGE_BLOCKS, &limits.computeblocks);
            glGetIntegerv(GL_MAX_VERTEX_SHADER_STORAGE_BLOCKS, &limits.vertexblocks);
            glGetInteger64v_(GL_MAX_SHADER_STORAGE_BLOCK_SIZE, &limits.blocksize);

            limits.workgroupsize = min(int(MAX_WORKGROUP_SIZE), min(groupx, invocations));
            if(limits.bindings < NUM_BINDINGS || limits.computeblocks < NUM_BINDINGS || limits.vertexblocks < 5 ||
               limits.blocksize < GLint64EXT(sizeof(requests)) ||
               limits.workgroupsize <= 0 || limits.groups <= 0) return limits;

            GLint64EXT slots = min(limits.blocksize / GLint64EXT(sizeof(GPUParticle)), GLint64EXT(limits.groups) * limits.workgroupsize);
            limits.capacity = int(min(GLint64EXT(gpuparticlesmax), slots));
            return limits;
        }

        bool supported()
        {
            return querylimits().capacity >= MIN_CAPACITY;
        }

        bool initialized()
        {
            return capacity > 0;
        }

        static void report()
        {
            const Limits limits = querylimits();
            conoutf(CON_INIT, "[GPU Particles] Requested: %s, active: %s",
                    gpuparticles ? "GPU" : "legacy", initialized() ? "GPU with compatibility fallbacks" : "legacy");
            conoutf(CON_INIT, "[GPU Particles] Compatible: %s, compute: %s, SSBO/32-bit atomics: %s, memory barrier: %s",
                    limits.capacity >= MIN_CAPACITY ? "yes" : "no", glcomputeversion ? "yes" : "no", hasSSBO ? "yes" : "no",
                    glMemoryBarrier_ ? "yes" : "no");
            conoutf(CON_INIT, "[GPU Particles] SSBO bindings: %d, compute blocks: %d, vertex blocks: %d, max block: %lld bytes, max X groups: %d",
                    limits.bindings, limits.computeblocks, limits.vertexblocks, static_cast<long long>(limits.blocksize), limits.groups);
            if(initialized()) conoutf(CON_INIT, "[GPU Particles] Capacity %d (requested %d), stride %d bytes, workgroup %d",
                                      capacity, gpuparticlesmax, int(sizeof(GPUParticle)), workgroupsize);
        }

        static void clearpending()
        {
            numrequests = 0;
            requestedparticles = 0;
        }


        static void releasepool()
        {
            if(statsfence)
            {
                deleteSync(statsfence);
                statsfence = NULL;
            }
            loopi(NUM_BUFFERS) if(buffers[i]) { glDeleteBuffers_(NUM_BUFFERS, buffers); break; }
            loopi(NUM_BUFFERS) buffers[i] = 0;
            loopi(NUM_KERNELS)
            {
                if(kernels[i]) glDeleteProgram_(kernels[i]);
                kernels[i] = 0;
            }
            if(drawprogram) glDeleteProgram_(drawprogram);
            if(debugprogram) glDeleteProgram_(debugprogram);
            if(collisionqueries[0]) glDeleteQueries_(2, collisionqueries);
            collisionqueries[0] = collisionqueries[1] = 0;
            if(vao) glDeleteVertexArrays_(1, &vao);
            drawprogram = debugprogram = vao = 0;
            capacity = workgroupsize = maxdispatchgroups = aliveside = 0;
            clearpending();
            submitted = false;
            worldcollisioncapable = collisiondebugframe = collisionworldwarning = false;
            collisionstatsrequested = collisionstatspending = collisiontimed = false;
        }

        void cleanup()
        {
            shadersready = false;
            releasepool();
            releasetextures(definitions);
            texturesretained = false;
            loopi(NUM_SOURCES) { DELETEA(sources[i]); }
        }

        static bool fail(const char *reason)
        {
            releasepool();
            conoutf(CON_WARN, "[GPU Particles] %s. Using legacy particles.", reason);
            if(gpuparticlesdebug) report();
            return false;
        }

        static void clearerrors()
        {
            // This runs only on pool lifecycle transitions. Keep unrelated errors out of allocation and dispatch checks.
            loopi(16)
            {
                GLenum error = glGetError();
                if(error == GL_NO_ERROR) break;
                if(glerr) glerror(__FILE__, __LINE__, error);
            }
        }

        static bool checkerror(const char *operation)
        {
            GLenum error = glGetError();
            if(error == GL_NO_ERROR) return true;
            conoutf(CON_ERROR, "[GPU Particles] %s failed (OpenGL error 0x%X)", operation, unsigned(error));
            return false;
        }


        static bool allocate(int slots)
        {
            const GLsizeiptr indexbytes = GLsizeiptr(slots) * sizeof(uint32_t);
            GLsizeiptr sizes[NUM_BUFFERS] = {};
            sizes[POOL] = GLsizeiptr(slots) * sizeof(GPUParticle);
            sizes[ALIVE_A] = sizes[ALIVE_B] = sizes[DEAD] = sizes[KEYS] = sizes[SORTED] = indexbytes;
            sizes[COUNTERS] = sizeof(PoolCounters);
            sizes[REQUESTS] = sizeof(requests);
            sizes[DISPATCH] = sizeof(DispatchCommand);
            sizes[DRAW] = END_BATCHES * sizeof(DrawCommand);
            sizes[STATS] = sizeof(stats);
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            glGenBuffers_(NUM_BUFFERS, buffers);
            bool success = checkerror("Buffer creation");
            for(int i = 0; success && i < NUM_BUFFERS; ++i)
            {
                if(!buffers[i]) { success = false; break; }
                if(!sizes[i]) continue;
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, buffers[i]);
                GLenum usage = i == REQUESTS ? GL_DYNAMIC_DRAW : (i == STATS ? GL_STREAM_READ : GL_DYNAMIC_COPY);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizes[i], NULL, usage);
                success = checkerror("SSBO allocation");
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            return success;
        }

        static bool uploaddefinitions(const Definitions &candidate)
        {
            GPUMaterial materials[MAX_MATERIALS];
            GPUEmitter emitters[MAX_EMITTERS];
            loopi(MAX_MATERIALS) materials[i] = candidate.materials[i].gpu;
            loopi(MAX_EMITTERS) emitters[i] = candidate.emitters[i].gpu;
            clearerrors();
            GLint binding = 0;
            glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &binding);
            GLuint replacement[2] = {};
            glGenBuffers_(2, replacement);
            bool success = replacement[0] && replacement[1] && checkerror("Creating particle definition buffers");
            if(success)
            {
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement[0]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(materials), materials, GL_STATIC_DRAW);
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, replacement[1]);
                glBufferData_(GL_SHADER_STORAGE_BUFFER, sizeof(emitters), emitters, GL_STATIC_DRAW);
                success = checkerror("Uploading particle definitions");
            }
            glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(binding));
            if(success)
            {
                glDeleteBuffers_(2, buffers + MATERIALS);
                buffers[MATERIALS] = replacement[0];
                buffers[EMITTERS] = replacement[1];
            }
            else glDeleteBuffers_(2, replacement);
            return success;
        }

        struct ProgramBindings
        {
            struct Binding
            {
                GLint name;
                GLint64EXT offset, size;
            } previous[WORLD_BINDINGS] = {};
            GLint program = 0, generic = 0;
            int count;

            explicit ProgramBindings(int count) : count(count)
            {
                glGetIntegerv(GL_CURRENT_PROGRAM, &program);
                glGetIntegerv(GL_SHADER_STORAGE_BUFFER_BINDING, &generic);
                loopi(count)
                {
                    Binding &slot = previous[i];
                    glGetIntegeri_v_(GL_SHADER_STORAGE_BUFFER_BINDING, i, &slot.name);
                    if(slot.name)
                    {
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_START, i, &slot.offset);
                        glGetInteger64i_v_(GL_SHADER_STORAGE_BUFFER_SIZE, i, &slot.size);
                    }
                }
            }

            ~ProgramBindings()
            {
                loopi(count)
                {
                    const Binding &slot = previous[i];
                    if(slot.size) glBindBufferRange_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name), GLintptr(slot.offset), GLsizeiptr(slot.size));
                    else glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, i, GLuint(slot.name));
                }
                glBindBuffer_(GL_SHADER_STORAGE_BUFFER, GLuint(generic));
                glUseProgram_(GLuint(program)); // Keep the engine's Shader::lastshader valid.
            }
        };

        static void bindbuffer(int binding, Buffer buffer)
        {
            glBindBufferBase_(GL_SHADER_STORAGE_BUFFER, binding, buffers[buffer]);
        }

        static GLuint groupcount(uint32_t count)
        {
            return (count + workgroupsize - 1) / workgroupsize;
        }

        static bool resetpool(int slots)
        {
            {
                ProgramBindings previous(NUM_BINDINGS);
                if(!checkerror("Saving GL bindings")) return false;
                glUseProgram_(kernels[INITIALIZE]);
                glUniform1i_(uniforms.poolcapacity, slots);
                bindbuffer(POOL_BINDING, POOL);
                bindbuffer(DEST_BINDING, DRAW);
                bindbuffer(DEAD_BINDING, DEAD);
                bindbuffer(COUNTER_BINDING, COUNTERS);
                bindbuffer(EXTRA_BINDING, DISPATCH);
                if(!checkerror("Binding the initialization kernel")) return false;
                glDispatchCompute_(groupcount(slots), 1, 1);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);
                if(!checkerror("Initializing the particle pool")) return false;
            }

            aliveside = 0;
            clearpending();
            submitted = false;
            lastupdate = lastmillis;
            simulationtime = 0;
            physicsclock = 0;
            physicsphase = physicshz = 0;
            collisiondebugframe = false;
            memset(collisionuntil, 0, sizeof(collisionuntil));
            memset(batchuntil, 0, sizeof(batchuntil));
            memset(batchinstant, 0, sizeof(batchinstant));
            return checkerror("Restoring GL bindings");
        }

        static bool compileprograms()
        {
            loopi(NUM_SOURCES) if(!sources[i] || !sources[i][0])
            {
                conoutf(CON_ERROR, "[GPU Particles] Missing shader stage %s", sourcenames[i]);
                return false;
            }

            const char *computeversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_compute_shader : require\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            char defines[512];
            formatstring(defines, "#define GPU_PARTICLE_WORKGROUP_SIZE %d\n#define BATCH_COUNT %d\n#define DEPTH_BINS %d\n"
                                  "#define CURVE_SAMPLES %d\n#define LEGACY_STREAK %du\n#define LEGACY_ICON %du\n#define LEGACY_ICON_GREY %du\n"
                                  "#define LEGACY_BATCHES %d\n#define LEGACY_FEW_MASK %uu\n#define COLLISION_EVENT_CAPACITY %d\n",
                         workgroupsize, END_BATCHES, DEPTH_BINS, CURVE_SAMPLES, PART_STREAK, PART_HUD_ICON, PART_HUD_ICON_GREY, LEGACY_BATCHES,
                         (7u << PART_FIREBALL1) | (1u << PART_HUD_ICON) | (1u << PART_HUD_ICON_GREY), MAX_COLLISION_EVENTS);
            loopi(NUM_KERNELS)
            {
                int source = FIRST_KERNEL_SOURCE + i;
                const char *worlddefines = i == SIMULATE && worldcollisioncapable ? "#define WORLD_COLLISION 1\n" : "";
                const char *parts[] = { computeversion, defines, worlddefines, sources[SHARED_SOURCE], sources[source] };
                kernels[i] = compilecomputeprogram(sourcenames[source], parts, sizeof(parts) / sizeof(parts[0]));
                if(!kernels[i]) return false;
            }

            const char *vertexversion = glcomputeversion >= 430 ? "#version 430\n" :
                "#version 420\n#extension GL_ARB_shader_storage_buffer_object : require\n";
            const char *vertex[] = { vertexversion, defines, sources[SHARED_SOURCE], sources[VERTEX_SOURCE] };
            const char *fragment[] = { glcomputeversion >= 430 ? "#version 430\n" : "#version 420\n", sources[FRAGMENT_SOURCE] };
            drawprogram = compilerawgraphicsprogram("gpuparticle_billboards", vertex, sizeof(vertex) / sizeof(vertex[0]),
                                                    fragment, sizeof(fragment) / sizeof(fragment[0]));
            if(!drawprogram) return false;
            const char *debugvertex[] = { vertexversion, defines, sources[SHARED_SOURCE], sources[DEBUG_VERTEX_SOURCE] };
            const char *debugfragment[] = { fragment[0], sources[DEBUG_FRAGMENT_SOURCE] };
            debugprogram = compilerawgraphicsprogram("gpuparticle_collision_debug", debugvertex, sizeof(debugvertex) / sizeof(debugvertex[0]),
                                                     debugfragment, sizeof(debugfragment) / sizeof(debugfragment[0]));
            if(!debugprogram) return false;

            const struct
            {
                GLuint program;
                const char *name;
                GLint &location;
            } parameters[] =
            {
                { kernels[INITIALIZE], "poolCapacity", uniforms.poolcapacity },
                { kernels[SPAWN], "aliveSide", uniforms.spawnside },
                { kernels[SPAWN], "requestCount", uniforms.requestcount },
                { kernels[SPAWN], "requestedParticles", uniforms.requestedparticles },
                { kernels[PREPARE], "aliveSide", uniforms.prepareside },
                { kernels[PREPARE], "maxDispatchGroups", uniforms.maxdispatchgroups },
                { kernels[SIMULATE], "aliveSide", uniforms.simulateside },
                { kernels[SIMULATE], "deltaTime", uniforms.deltatime },
                { kernels[SIMULATE], "sortCamera", uniforms.sortcamera },
                { kernels[SIMULATE], "sortDirection", uniforms.sortdirection },
                { kernels[SIMULATE], "collisionViewProjection", uniforms.collisionview },
                { kernels[SIMULATE], "collisionWorld", uniforms.collisionworld },
                { kernels[SIMULATE], "collisionViewport", uniforms.collisionviewport },
                { kernels[SIMULATE], "collisionDepthScale", uniforms.collisiondepthscale },
                { kernels[SIMULATE], "collisionDepthMode", uniforms.collisiondepthmode },
                { debugprogram, "debugViewProjection", uniforms.debugview },
                { debugprogram, "debugScale", uniforms.debugscale },
                { kernels[DRAW_COMMANDS], "legacyLimit", uniforms.legacylimit },
                { kernels[DRAW_COMMANDS], "fewLimit", uniforms.fewlimit },
                { kernels[SCATTER], "aliveSide", uniforms.scatterSide },
                { drawprogram, "particleViewProjection", uniforms.viewprojection },
                { drawprogram, "particleRight", uniforms.right },
                { drawprogram, "particleUp", uniforms.up },
                { drawprogram, "particleLdrScale", uniforms.ldrscale },
                { drawprogram, "particleBrightness", uniforms.brightness },
                { drawprogram, "particleBatch", uniforms.batch },
                { drawprogram, "particleCamera", uniforms.camera },
                { drawprogram, "particleFog", uniforms.fogcolor },
                { drawprogram, "fogDensity", uniforms.fogdensity },
                { drawprogram, "radialFogScale", uniforms.radialfog },
                { drawprogram, "depthProjection", uniforms.depthprojection },
                { drawprogram, "depthScale", uniforms.depthscale },
                { drawprogram, "depthFormat", uniforms.depthformat },
                { drawprogram, "multisampleDepth", uniforms.multisample },
                { drawprogram, "particleSoft", uniforms.soft }
            };
            for(const auto &parameter : parameters)
            {
                parameter.location = glGetUniformLocation_(parameter.program, parameter.name);
                if(parameter.location >= 0) continue;
                conoutf(CON_ERROR, "[GPU Particles] Missing shader uniform %s", parameter.name);
                return false;
            }
            return true;
        }


        template<class Definition, size_t N>
        static int finddefinition(const Definition (&entries)[N], const char *name)
        {
            loopi(int(N)) if(!strcmp(entries[i].name, name) && entries[i].name[0]) return i;
            return -1;
        }

        template<class Definition, size_t N>
        static int definitionslot(const Definition (&entries)[N], const char *name)
        {
            int index = finddefinition(entries, name);
            if(index >= 0) return index;
            loopi(int(N)) if(!entries[i].name[0]) return i;
            return -1;
        }

        struct DefinitionReader
        {
            enum Token { END, WORD, LINE, OPEN, CLOSE, INVALID };
            const char *p;

            Token next(std::string &word)
            {
                word.clear();
                for(;;)
                {
                    p += strspn(p, " \t\r");
                    if(p[0] != '/' || p[1] != '/') break;
                    p += strcspn(p, "\n");
                }
                switch(*p)
                {
                    case '\0': return END;
                    case '\n': case ';': ++p; return LINE;
                    case '[': ++p; return OPEN;
                    case ']': ++p; return CLOSE;
                    case '(': case ')': return INVALID;
                    case '"':
                        ++p;
                        while(*p && *p != '"' && *p != '\n')
                        {
                            char c = *p++;
                            if(c == '^' && *p && *p != '\n')
                            {
                                c = *p++;
                                if(c == 'n') c = '\n';
                                else if(c == 't') c = '\t';
                                else if(c == 'f') c = '\f';
                            }
                            word += c;
                            if(word.size() >= MAXSTRLEN) return INVALID;
                        }
                        if(*p != '"') return INVALID;
                        ++p;
                        return WORD;
                    default:
                    {
                        size_t n = strcspn(p, " \t\r\n;[]()\"");
                        if(n >= MAXSTRLEN) return INVALID;
                        word.assign(p, n);
                        p += n;
                        return WORD;
                    }
                }
            }

            Token nextstatement(std::string &word)
            {
                Token t;
                do t = next(word); while(t == LINE);
                return t;
            }
        };

        typedef std::vector<std::string> Arguments;
        static bool validname(const char *name)
        {
            return name[0] && strlen(name) < 64 &&
                strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") == strlen(name);
        }

        static bool number(const std::string &arg, float &out, float lo, float hi)
        {
            char *end = NULL;
            float f = std::strtof(arg.c_str(), &end);
            if(end == arg.c_str() || *end || !std::isfinite(f) || f < lo || f > hi) return false;
            out = f;
            return true;
        }

        static bool numbers(const Arguments &args, float *out, int count, float lo, float hi)
        {
            if(int(args.size()) != count) return false;
            loopi(count) if(!number(args[i], out[i], lo, hi)) return false;
            return true;
        }

        static bool integer(const std::string &arg, uint32_t &out, uint32_t lo, uint32_t hi)
        {
            if(arg.empty() || arg.find_first_not_of("0123456789") != std::string::npos) return false;
            unsigned long long value = std::strtoull(arg.c_str(), NULL, 10);
            if(value < lo || value > hi) return false;
            out = uint32_t(value);
            return true;
        }

        static bool namedvalue(const Arguments &args, uint32_t &out, std::initializer_list<const char *> names)
        {
            if(args.size() != 1) return false;
            uint32_t i = 0;
            for(const char *name : names)
            {
                if(args[0] == name) { out = i; return true; }
                ++i;
            }
            return false;
        }

        static bool range(const Arguments &args, float (&out)[2], float lo, float hi)
        {
            return numbers(args, out, 2, lo, hi) && out[0] <= out[1];
        }

        static bool materialproperty(MaterialDefinition &entry, const std::string &key, const Arguments &args)
        {
            GPUMaterial &m = entry.gpu;
            if(key == "texture")
            {
                if(args.size() != 1 || args[0].empty() || args[0].find_first_of("\r\n\t\f") != std::string::npos) return false;
                copystring(entry.texture, args[0].c_str());
                return true;
            }
            if(key == "blend") return namedvalue(args, m.blend, { "alpha", "additive", "multiply" });
            if(key == "billboard") return namedvalue(args, m.billboard, { "camera", "velocity", "directional", "stretched", "segment", "trail" });
            if(key == "color") return numbers(args, m.color, 3, 0, 100);
            if(key == "opacity") return numbers(args, &m.opacity, 1, 0, 1);
            if(key == "emissive") return numbers(args, &m.emissive, 1, 0, 100);
            if(key == "softparticle")
            {
                uint32_t enabled;
                if(args.size() != 1 || !integer(args[0], enabled, 0, 1)) return false;
                m.padding[0] = float(enabled);
                return true;
            }
            if(key == "softdistance") return numbers(args, &m.softdistance, 1, 0.001f, 10000);
            if(key == "stretch") return numbers(args, &m.stretch, 1, 0, 100);
            if(key == "spritesheet") return args.size() == 2 && integer(args[0], m.columns, 1, 64) && integer(args[1], m.rows, 1, 64);
            if(key == "animationrate") return numbers(args, &m.animationrate, 1, 0, 1000);
            if(key == "alphacutoff") return numbers(args, &m.alphacutoff, 1, 0, 1);
            if(key == "legacybrightness")
            {
                uint32_t enabled;
                if(args.size() != 1 || !integer(args[0], enabled, 0, 1)) return false;
                m.legacybrightness = float(enabled);
                return true;
            }
            return false;
        }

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
                float *channels[] = { sample.color, &sample.size, &sample.alpha, &sample.emissive, &sample.speed };
                loopj(width) channels[component][j] = left[j+1] + weight*(right[j+1]-left[j+1]);
            }
            return true;
        }

        static bool physicsproperty(GPUEmitter &e, uint32_t &collision, const std::string &key, const Arguments &args)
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

        static bool emitterproperty(EmitterDefinition &entry, const Definitions &registry, uint32_t &collision, const std::string &key,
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
            return physicsproperty(e, collision, key, args);
        }

        static bool applydefinition(Definitions &registry, const MapDefinition &definition)
        {
            const char *name = definition.name.c_str();
            if(!validname(name))
            {
                conoutf(CON_ERROR, "[GPU Particles] Invalid definition name '%s'", name);
                return false;
            }

            if(definition.kind == MapDefinition::LEGACY_MAPPING)
            {
                int emitter = finddefinition(registry.emitters, definition.body.c_str());
                loopi(PART_LENS_FLARE + 1) if(!strcmp(name, legacytypes[i].name) && !legacytypes[i].fallback && emitter >= 0)
                {
                    registry.legacy[i] = emitter;
                    return true;
                }
                conoutf(CON_ERROR, "[GPU Particles] Invalid legacy mapping '%s' to '%s'", name, definition.body.c_str());
                return false;
            }

            bool ismaterial = definition.kind == MapDefinition::MATERIAL;
            int slot = ismaterial ? definitionslot(registry.materials, name) : definitionslot(registry.emitters, name);
            if(slot < 0)
            {
                conoutf(CON_ERROR, "[GPU Particles] Definition registry full while loading '%s'", name);
                return false;
            }

            MaterialDefinition material;
            EmitterDefinition emitter;
            material.gpu.softdistance = 8;
            GPUEmitter &e = emitter.gpu;
            e.direction[2] = e.coneheight = e.opacity = 1;
            loopi(3) e.color[i] = 1;
            loopi(2) e.lifetime[i] = e.size[i] = 1;
            uint32_t collision = 2;
            e.mass = 1;
            e.turbulencescale = 0.1f;
            e.turbulencespeed = 0.5f;
            e.restitution = 0.5f;
            e.friction = 0.3f;
            e.sleepvelocity = 0.1f;
            e.sleepdelay = 0.2f;
            e.physics = 2;
            e.collisionmode = COLLISION_UNSET;
            e.maxbounces = 65535;
            e.maxcollisionsperstep = 3;
            e.continuouscollision = 1;
            for(CurveSample &sample : e.curve) sample = { { 1, 1, 1 }, 1, 1, 1, 1, 0 };

            DefinitionReader reader{ definition.body.c_str() };
            std::string key, value;
            for(;;)
            {
                DefinitionReader::Token token = reader.nextstatement(key);
                if(token == DefinitionReader::END) break;
                Arguments args;
                if(token == DefinitionReader::WORD)
                {
                    while((token = reader.next(value)) == DefinitionReader::WORD && args.size() < 128) args.push_back(value);
                    if((token == DefinitionReader::LINE || token == DefinitionReader::END) &&
                       (ismaterial ? materialproperty(material, key, args) : emitterproperty(emitter, registry, collision, key, args))) continue;
                }
                conoutf(CON_ERROR, "[GPU Particles] Invalid property '%s' in '%s'", key.c_str(), name);
                return false;
            }

            if(ismaterial)
            {
                if(!material.texture[0])
                {
                    conoutf(CON_ERROR, "[GPU Particles] Material '%s' requires a texture", name);
                    return false;
                }
                if(!material.gpu.padding[0]) material.gpu.softdistance = 0;
                material.gpu.padding[0] = 0;
                copystring(material.name, name);
                registry.materials[slot] = material;
            }
            else
            {
                if(e.collisionmode == COLLISION_UNSET) e.collisionmode = collision == 1 ? COLLISION_WORLD : COLLISION_OFF;
                if(!collision) e.collisionmode = COLLISION_OFF;
                if(e.physics == 2)
                    e.physics = e.collisionmode != COLLISION_OFF || e.drag > 0 || e.angulardrag > 0 || e.buoyancy > 0 || e.windinfluence > 0 ||
                                e.turbulence > 0 || e.terminalvelocity > 0 || e.maxvelocity > 0 || e.gravityinfluence > 0 ||
                                e.externalforce[0] != 0 || e.externalforce[1] != 0 || e.externalforce[2] != 0;
                if(emitter.material < 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires a material", name);
                    return false;
                }
                if((e.shape == SHAPE_SPHERE || e.shape == SHAPE_CONE) && e.radius <= 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires a positive radius", name);
                    return false;
                }
                if(e.shape == SHAPE_BOX && max(e.extents[0], max(e.extents[1], e.extents[2])) <= 0)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Emitter '%s' requires positive box extents", name);
                    return false;
                }
                for(int i = 1; i < CURVE_SAMPLES; ++i)
                    e.curve[i].distance = e.curve[i-1].distance + (e.curve[i-1].speed + e.curve[i].speed) * (0.5f / (CURVE_SAMPLES - 1));
                copystring(emitter.name, name);
                registry.emitters[slot] = emitter;
            }
            return true;
        }

        static bool readdefinitions(Definitions &registry, const char *filename)
        {
            size_t length = 0;
            char *source = loadfile(filename, &length);
            if(!source || length > 256*1024 || memchr(source, '\0', length))
            {
                DELETEA(source);
                conoutf(CON_ERROR, "[GPU Particles] Cannot read definitions in %s", filename);
                return false;
            }

            DefinitionReader reader{ source };
            std::string command, ignored;
            bool valid = true;
            for(;;)
            {
                DefinitionReader::Token token = reader.nextstatement(command);
                if(token == DefinitionReader::END) break;
                MapDefinition entry;
                if(command == "particlematerial") entry.kind = MapDefinition::MATERIAL;
                else if(command == "particleemitter") entry.kind = MapDefinition::EMITTER;
                else if(command == "particlelegacy") entry.kind = MapDefinition::LEGACY_MAPPING;
                else { valid = false; break; }
                if(reader.next(entry.name) != DefinitionReader::WORD) { valid = false; break; }

                if(entry.kind == MapDefinition::LEGACY_MAPPING)
                {
                    if(reader.next(entry.body) != DefinitionReader::WORD) { valid = false; break; }
                }
                else
                {
                    if(reader.next(ignored) != DefinitionReader::OPEN) { valid = false; break; }
                    const char *start = reader.p;
                    do token = reader.next(ignored); while(token == DefinitionReader::LINE || token == DefinitionReader::WORD);
                    if(token != DefinitionReader::CLOSE) { valid = false; break; }
                    entry.body.assign(start, reader.p-1);
                }
                token = reader.next(ignored);
                if((token != DefinitionReader::LINE && token != DefinitionReader::END) || !applydefinition(registry, entry))
                {
                    valid = false;
                    break;
                }
            }
            DELETEA(source);
            if(!valid) conoutf(CON_ERROR, "[GPU Particles] Invalid definition in %s near '%s'", filename, command.c_str());
            return valid;
        }

        static void releasetextures(Definitions &registry)
        {
            for(MaterialDefinition &entry : registry.materials)
            {
                releaseparticletexture(entry.tex);
                entry.tex = NULL;
            }
        }

        static bool retaintextures(Definitions &candidate)
        {
            for(MaterialDefinition &entry : candidate.materials) entry.tex = NULL;
            GLint binding = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &binding);
            bool success = true;
            for(MaterialDefinition &entry : candidate.materials)
            {
                if(!entry.name[0]) continue;
                entry.tex = retainparticletexture(entry.texture);
                if(!entry.tex)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Material '%s' could not load texture '%s'", entry.name, entry.texture);
                    success = false;
                    break;
                }
            }
            glBindTexture(GL_TEXTURE_2D, GLuint(binding));
            if(!success) releasetextures(candidate);
            return success;
        }

        static bool compatible(const Definitions &candidate)
        {
            loopi(MAX_MATERIALS)
            {
                const MaterialDefinition &old = definitions.materials[i], &next = candidate.materials[i];
                if(old.name[0] && (strcmp(old.name, next.name) || strcmp(old.texture, next.texture) ||
                                   memcmp(&old.gpu, &next.gpu, sizeof(old.gpu)))) return false;
            }
            loopi(MAX_EMITTERS)
            {
                const EmitterDefinition &old = definitions.emitters[i], &next = candidate.emitters[i];
                if(old.name[0] && (strcmp(old.name, next.name) || old.material != next.material ||
                                   memcmp(&old.gpu, &next.gpu, sizeof(old.gpu)))) return false;
            }
            return !memcmp(definitions.legacy, candidate.legacy, sizeof(candidate.legacy));
        }

        static bool commitdefinitions(Definitions &candidate)
        {
            if(shadersready && !retaintextures(candidate)) return false;
            if(initialized())
            {
                bool gpuChanged = false;
                loopi(MAX_MATERIALS) if(memcmp(&definitions.materials[i].gpu, &candidate.materials[i].gpu, sizeof(GPUMaterial))) gpuChanged = true;
                loopi(MAX_EMITTERS) if(memcmp(&definitions.emitters[i].gpu, &candidate.emitters[i].gpu, sizeof(GPUEmitter))) gpuChanged = true;
                if(gpuChanged && !uploaddefinitions(candidate))
                {
                    releasetextures(candidate);
                    return false;
                }
                if(!compatible(candidate))
                {
                    reset();
                    if(!initialized())
                    {
                        releasetextures(candidate);
                        initialize();
                        return false;
                    }
                }
            }
            for(int i = 0; i < numinstances;)
            {
                EmitterInstance &instance = instances[i];
                int id = finddefinition(candidate.emitters, instance.name);
                if(id < 0) { instance = instances[--numinstances]; continue; }
                instance.emitter = id;
                ++i;
            }
            releasetextures(definitions);
            definitions = candidate;
            texturesretained = shadersready;
            return true;
        }

        static bool reloaddefinitions()
        {
            Definitions base;
            if(!readdefinitions(base, "sauerract/config/particles/materials.cfg") ||
               !readdefinitions(base, "sauerract/config/particles/emitters.cfg") ||
               !readdefinitions(base, "sauerract/config/particles/legacy.cfg")) return false;
            loopi(PART_LENS_FLARE + 1) if(!legacytypes[i].fallback && base.legacy[i] < 0)
            {
                conoutf(CON_ERROR, "[GPU Particles] Missing legacy mapping for '%s'", legacytypes[i].name);
                return false;
            }
            Definitions candidate = base;
            for(const MapDefinition &entry : mapdefinitions) if(!applydefinition(candidate, entry)) return false;
            if(!commitdefinitions(candidate)) return false;
            globaldefinitions = base;
            definitionsloaded = true;
            return true;
        }

        static Definitions mapcandidate;
        static int mapinstancebase = 0;
        static uint32_t mapseedbase = 0;
        enum { MAX_MAP_DEFINITIONS = 256, MAX_DEFINITION_LENGTH = 16384 };

        void beginmapdefinitions()
        {
            mapcandidate = globaldefinitions;
            pendingmap.clear();
            mapinstancebase = numinstances;
            mapseedbase = instanceseed;
            invalidmap = false;
            loadingmap = true;
        }

        void endmapdefinitions()
        {
            if(!loadingmap) return;
            loadingmap = false;
            if(!invalidmap && commitdefinitions(mapcandidate)) mapdefinitions.swap(pendingmap);
            else
            {
                numinstances = mapinstancebase;
                instanceseed = mapseedbase;
            }
            pendingmap.clear();
        }

        void resetmapdefinitions()
        {
            numinstances = 0;
            instanceseed = nextburst = 0;
            mapdefinitions.clear();
            pendingmap.clear();
            loadingmap = false;
            reset();
            if(!definitionsloaded) return;
            Definitions candidate = globaldefinitions;
            if(commitdefinitions(candidate)) return;
            releasepool();
            releasetextures(definitions);
            texturesretained = false;
            definitions = globaldefinitions;
            if(gpuparticles) initialize();
        }

        static void registerdefinition(MapDefinition::Kind kind, const char *name, const char *body)
        {
            if(!validname(name))
            {
                conoutf(CON_ERROR, "[GPU Particles] Invalid definition name '%s'", name);
                if(loadingmap) invalidmap = true;
                return;
            }
            if(strlen(body) > MAX_DEFINITION_LENGTH)
            {
                conoutf(CON_ERROR, "[GPU Particles] Definition '%s' is too long", name);
                if(loadingmap) invalidmap = true;
                return;
            }
            MapDefinition entry{ kind, name, body };
            if(loadingmap)
            {
                if(pendingmap.size() >= MAX_MAP_DEFINITIONS)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Map definition limit reached");
                    invalidmap = true;
                }
                else if(applydefinition(mapcandidate, entry)) pendingmap.push_back(entry);
                else invalidmap = true;
                return;
            }

            if(identflags & IDF_OVERRIDDEN)
            {
                if(mapdefinitions.size() >= MAX_MAP_DEFINITIONS)
                {
                    conoutf(CON_ERROR, "[GPU Particles] Map definition limit reached");
                    return;
                }
                Definitions candidate = definitions;
                if(applydefinition(candidate, entry) && commitdefinitions(candidate)) mapdefinitions.push_back(entry);
                return;
            }

            Definitions base = globaldefinitions;
            if(!applydefinition(base, entry)) return;
            Definitions candidate = base;
            for(const MapDefinition &mapentry : mapdefinitions) if(!applydefinition(candidate, mapentry)) return;
            if(commitdefinitions(candidate)) globaldefinitions = base;
        }

        ICOMMAND(particlematerial, "ss", (char *name, char *body), registerdefinition(MapDefinition::MATERIAL, name, body));
        ICOMMAND(particleemitter, "ss", (char *name, char *body), registerdefinition(MapDefinition::EMITTER, name, body));
        ICOMMAND(particlelegacy, "ss", (char *name, char *emitter), registerdefinition(MapDefinition::LEGACY_MAPPING, name, emitter));

        ICOMMAND(gpuparticlesreload, "", (),
        {
            if(loadingmap || (identflags & IDF_OVERRIDDEN))
                conoutf(CON_ERROR, "[GPU Particles] Reload is unavailable inside map scripts");
            else if(reloaddefinitions()) conoutf(CON_INIT, "[GPU Particles] Reloaded definitions");
            else conoutf(CON_ERROR, "[GPU Particles] Kept the previous definitions");
        });

        bool initialize()
        {
            if(!shadersready || !gpuparticles) return false;
            if(initialized()) return true;

            clearerrors();
            const Limits limits = querylimits();
            if(!checkerror("Querying compute/SSBO limits") || limits.capacity < MIN_CAPACITY)
                return fail("Compute, indirect drawing, or SSBO requirements unmet");

            workgroupsize = limits.workgroupsize;
            maxdispatchgroups = limits.groups;
            worldcollisioncapable = glversion >= 430 && limits.bindings >= WORLD_BINDINGS && limits.computeblocks >= WORLD_BINDINGS;
            if(!compileprograms()) return fail("Could not compile or link the particle shaders");
            glGenVertexArrays_(1, &vao);
            if(!checkerror("Creating the billboard VAO") || !vao) return fail("Could not create the billboard VAO");
            if(!definitionsloaded && !reloaddefinitions()) return fail("Could not load particle definitions");
            if(!texturesretained)
            {
                if(!retaintextures(definitions)) return fail("Could not load particle textures");
                texturesretained = true;
            }
            if(!allocate(limits.capacity)) return fail("Could not allocate the particle pool");
            if(!uploaddefinitions(definitions)) return fail("Could not upload particle definitions");
            if(!resetpool(limits.capacity)) return fail("Could not initialize the particle pool");

            fenceSync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
            clientWaitSync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
            deleteSync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            capacity = limits.capacity;
            if(gpuparticlesdebug) report();
            return true;
        }

        void reset()
        {
            if(!initialized()) return;
            clearerrors();
            if(!resetpool(capacity)) fail("Could not reset the particle pool");
        }


        static int emitterid(uint32_t flags)
        {
            return int(flags & 63u);
        }

        static int batchid(uint32_t flags)
        {
            return int((flags >> 6) & 127u);
        }

        static bool emit(QueuedEmission request)
        {
            if(!initialized() || !request.count) return false;
            if(numrequests >= MAX_REQUESTS || requestedparticles >= uint32_t(capacity)) return false;
            request.count = min(request.count, uint32_t(capacity) - requestedparticles);
            requestedparticles += request.count;
            request.end = requestedparticles;
            requests[numrequests++] = request;
            return true;
        }

        bool emitlegacy(int type, const vec &origin, const vec &direction, int fade, int color, float size, int gravity, int age, int icon)
        {
            if(!initialized() || type < 0 || type > PART_LENS_FLARE) return false;
            int id = definitions.legacy[type];
            if(id < 0 || !std::isfinite(size)) return false;
            if(numrequests >= MAX_REQUESTS || requestedparticles >= uint32_t(capacity))
            {
                ++legacyoverflow;
                return false;
            }

            const LegacyType &legacy = legacytypes[type];
            int random = legacy.randommask ? rnd(128) & legacy.randommask : 0;
            if(type == PART_HUD_ICON || type == PART_HUD_ICON_GREY) random = icon;
            QueuedEmission request = {};
            loopi(3)
            {
                request.origin[i] = origin[i];
                request.direction[i] = direction[i];
            }
            bvec tint = bvec::hexcolor(color);
            request.color[0] = tint.r / 255.0f;
            request.color[1] = tint.g / 255.0f;
            request.color[2] = tint.b / 255.0f;
            request.gravity = float(gravity);
            request.size = size;
            request.age = age * 0.001f;
            request.lifetime = max(fade, 1) * 0.001f;
            request.material = definitions.emitters[id].material;
            request.flags = uint32_t(id | (type << 6) | (random << 13)) | LEGACY;
            request.padding[0] = uint32_t(lastmillis);
            if(legacy.randommask == 0x7F || legacy.randommask == (0x1F << 2)) request.flags |= ROTATE;
            if(fade <= 5) request.flags |= INSTANT;
            request.count = 1;
            return emit(request);
        }

        static uint32_t nextseed(uint32_t &state)
        {
            return (state = state * 1664525u + 1013904223u);
        }

        static int emitcustom(int id, const vec &position, const vec &angles, uint32_t seed, uint32_t count, uint32_t first = 0,
                              float age = 0, float spacing = 0)
        {
            if(!count) return 0;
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
            request.count = count;
            request.padding[0] = first;
            uint32_t previous = requestedparticles;
            emit(request);
            uint32_t emitted = requestedparticles - previous;
            droppedcpu += count - emitted;
            return int(emitted);
        }

        static bool finitevector(const vec &v)
        {
            return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
        }

        static void particleburst(char *name, float *x, float *y, float *z)
        {
            int id = finddefinition(definitions.emitters, name);
            vec position(*x, *y, *z);
            if(!initialized() || loadingmap || mainmenu || id < 0 || !finitevector(position))
            {
                conoutf(CON_WARN, "[GPU Particles] Burst '%s' requires a known emitter, finite position and an active GPU particle map", name);
                intret(0);
                return;
            }
            const EmitterDefinition &entry = definitions.emitters[id];
            intret(emitcustom(id, position, vec(0, 0, 0), entry.seed ^ nextseed(nextburst), entry.burst));
        }
        COMMAND(particleburst, "sfff");

        static void particleemitterstart(char *name, float *x, float *y, float *z)
        {
            const Definitions &registry = loadingmap ? mapcandidate : definitions;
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
        COMMAND(particleemitterstart, "sfff");

        static int instanceindex(int id)
        {
            for(int i = loadingmap ? mapinstancebase : 0; i < numinstances; ++i) if(instances[i].id == uint32_t(id)) return i;
            conoutf(CON_WARN, "[GPU Particles] Unknown instance %d", id);
            return -1;
        }

        ICOMMAND(particleemitterstop, "i", (int *id),
        {
            int index = instanceindex(*id);
            if(index >= 0) instances[index] = instances[--numinstances];
        });

        ICOMMAND(particleemittermove, "ifff", (int *id, float *x, float *y, float *z),
        {
            int index = instanceindex(*id);
            vec position(*x, *y, *z);
            if(index >= 0 && finitevector(position)) instances[index].origin = position;
        });

        ICOMMAND(particleemitterorient, "ifff", (int *id, float *yaw, float *pitch, float *roll),
        {
            int index = instanceindex(*id);
            vec angles(*yaw, *pitch, *roll);
            if(index >= 0 && finitevector(angles))
            {
                loopi(3) angles[i] = std::fmod(angles[i], 360.0f) * RAD;
                instances[index].angles = angles;
            }
        });

        ICOMMAND(particleemitterowner, "ii", (int *id, int *owner),
        {
            int index = instanceindex(*id);
            if(index >= 0 && *owner >= -1) instances[index].owner = *owner;
        });

        static void updateinstances(float seconds)
        {
            if(seconds <= 0) return;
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

        ICOMMAND(gpuparticlesmaterials, "", (),
        {
            loopi(MAX_MATERIALS) if(definitions.materials[i].name[0])
                conoutf(CON_INIT, "%d  %s  %s", i, definitions.materials[i].name, definitions.materials[i].texture);
        });

        ICOMMAND(gpuparticlesemitters, "", (),
        {
            loopi(MAX_EMITTERS) if(definitions.emitters[i].name[0])
            {
                const EmitterDefinition &entry = definitions.emitters[i];
                conoutf(CON_INIT, "%d  %s  material %s  burst %u  rate %.2f/s", i, entry.name, definitions.materials[entry.material].name,
                        unsigned(entry.burst), entry.rate);
            }
        });

        ICOMMAND(gpuparticlesinstances, "", (),
        {
            loopi(numinstances)
            {
                const EmitterInstance &instance = instances[i];
                conoutf(CON_INIT, "%u  %s  (%.2f %.2f %.2f)  owner %d", unsigned(instance.id), instance.name, instance.origin.x,
                        instance.origin.y, instance.origin.z, instance.owner);
            }
        });

        ICOMMAND(gpuparticleslegacyfallbacks, "", (),
        {
            loopi(PART_LENS_FLARE + 1)
            {
                if(legacytypes[i].fallback) conoutf(CON_INIT, "%s  %s", legacytypes[i].name, legacytypes[i].fallback);
                else if(definitions.legacy[i] < 0) conoutf(CON_INIT, "%s  missing GPU definition", legacytypes[i].name);
            }
            if(!initialized()) conoutf(CON_INIT, "[GPU Particles] GPU backend inactive. Legacy effects are rendered on the CPU.");
            else conoutf(CON_INIT, "[GPU Particles] Queue overflow uses the CPU compatibility path for new legacy requests.");
        });


        template<class Definition, size_t N>
        static int definitioncount(const Definition (&entries)[N])
        {
            int count = 0;
            for(const Definition &entry : entries) count += entry.name[0] != '\0';
            return count;
        }

        static void printstats()
        {
            conoutf(CON_INIT, "[GPU Particles] Capacity %d, materials %d, emitters %d, instances %d",
                    capacity, definitioncount(definitions.materials), definitioncount(definitions.emitters), numinstances);
            if(!initialized()) return;
            size_t bytes = size_t(capacity) * (sizeof(GPUParticle) + 5*sizeof(uint32_t)) + sizeof(PoolCounters) + sizeof(requests) +
                sizeof(DispatchCommand) + END_BATCHES*sizeof(DrawCommand) + MAX_MATERIALS*sizeof(GPUMaterial) + MAX_EMITTERS*sizeof(GPUEmitter) +
                sizeof(stats) + sizeof(GPUEnvironment);
            conoutf(CON_INIT, "[GPU Particles] Buffer memory %.2f MiB, requests queued %d, submitted %llu, CPU drops %llu, queue fallbacks %llu",
                    bytes/(1024.0*1024.0), numrequests, submittedrequests, droppedcpu, legacyoverflow);
        }

        static bool statsavailable()
        {
            return fenceSync && clientWaitSync && deleteSync && glCopyBufferSubData_ && glGetBufferSubData_;
        }

        static void snapshotstats(bool collision)
        {
            GLint readbinding = 0, writebinding = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &readbinding);
            glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &writebinding);
            glMemoryBarrier_(GL_BUFFER_UPDATE_BARRIER_BIT);
            glBindBuffer_(GL_COPY_READ_BUFFER, buffers[COUNTERS]);
            glBindBuffer_(GL_COPY_WRITE_BUFFER, buffers[STATS]);
            glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, sizeof(stats));
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(readbinding));
            glBindBuffer_(GL_COPY_WRITE_BUFFER, GLuint(writebinding));
            collisionstatspending = collision;
            statsfence = fenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            if(statsfence) glFlush();
        }

        void pollstats()
        {
            if(!statsfence) return;
            GLenum status = clientWaitSync(statsfence, 0, 0);
            if(status == GL_TIMEOUT_EXPIRED) return;
            if(status != GL_WAIT_FAILED && collisionstatspending && collisiontimed)
            {
                GLint available = 0;
                glGetQueryObjectiv_(collisionqueries[1], GL_QUERY_RESULT_AVAILABLE, &available);
                if(!available) return;
            }
            deleteSync(statsfence);
            statsfence = NULL;
            if(status == GL_WAIT_FAILED)
            {
                conoutf(CON_WARN, "[GPU Particles] GPU stats fence failed");
                return;
            }
            GLint binding = 0;
            glGetIntegerv(GL_COPY_READ_BUFFER_BINDING, &binding);
            glBindBuffer_(GL_COPY_READ_BUFFER, buffers[STATS]);
            glGetBufferSubData_(GL_COPY_READ_BUFFER, 0, sizeof(stats), &stats);
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(binding));
            if(collisionstatspending)
            {
                conoutf(CON_INIT, "[GPU Particles] Collision frame: %u queries, %u intersections, %u sleeping, %u events, %u event drops",
                        stats.queries, stats.intersections, stats.sleeping, min(stats.events, uint32_t(MAX_COLLISION_EVENTS)), stats.droppedevents);
                if(collisiontimed)
                {
                    GLuint64EXT begin = 0, end = 0;
                    glGetQueryObjectui64v_(collisionqueries[0], GL_QUERY_RESULT, &begin);
                    glGetQueryObjectui64v_(collisionqueries[1], GL_QUERY_RESULT, &end);
                    conoutf(CON_INIT, "[GPU Particles] Simulation GPU time %.3f ms", double(end >= begin ? end - begin : 0) * 1e-6);
                }
                else conoutf(CON_INIT, "[GPU Particles] Simulation GPU time unavailable");
            }
            else conoutf(CON_INIT, "[GPU Particles] GPU snapshot: %u live, %u draw batches, %u pool drops",
                          uint32_t(capacity) - stats.dead, stats.draws, stats.dropped);
        }

        ICOMMAND(gpuparticlesstats, "", (),
        {
            printstats();
            if(initialized() && !statsavailable()) conoutf(CON_WARN, "[GPU Particles] Asynchronous GPU statistics unavailable");
            else if(initialized() && !statsfence) snapshotstats(false);
        });

        ICOMMAND(gpuparticlecollisionstats, "", (),
        {
            conoutf(CON_INIT, "[GPU Particles] Shared collision BVH %s, generation %u, node and triangle buffers %.2f MiB, events %d",
                    worldcollisioncapable && worldbvh::ready() ? "ready" : "unavailable", worldbvh::generation(),
                    worldbvh::collisionbytes() / (1024.0 * 1024.0), MAX_COLLISION_EVENTS);
            if(!initialized() || !statsavailable()) conoutf(CON_WARN, "[GPU Particles] Asynchronous GPU statistics unavailable");
            else collisionstatsrequested = true;
        });

        static void updatephysicsclock(int64_t millis, GPUEnvironment &environment)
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

        static void dispatchsimulation(GPUEnvironment &environment, double framestart)
        {
            bool collisions = gpuphysics && gpuparticlecollisions;
            bool hybrid = collisions && collisionuntil[COLLISION_HYBRID] > framestart;
            bool usesdepth = hybrid || (collisions && collisionuntil[COLLISION_SCREEN] > framestart);
            bool usesworld = hybrid || (collisions && collisionuntil[COLLISION_WORLD] > framestart);
            GLint activeunit = 0, depthbinding = 0;
            GLenum depthunit = msaalight ? GL_TEXTURE3 : GL_TEXTURE2;
            GLenum depthtarget = msaalight ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            GLuint depthtexture = msaalight ? msdepthtex : gdepthtex;
            usesdepth = usesdepth && depthtexture && !drawtex && vieww > 2 && viewh > 2;
            if(usesdepth)
            {
                environment.collisionmodes |= COLLISION_SCREEN;
                glGetIntegerv(GL_ACTIVE_TEXTURE, &activeunit);
                glActiveTexture_(depthunit);
                glGetIntegerv(msaalight ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &depthbinding);
                glBindTexture(depthtarget, depthtexture);
                glUniformMatrix4fv_(uniforms.collisionview, 1, GL_FALSE, camprojmatrix.a.v);
                glUniformMatrix4fv_(uniforms.collisionworld, 1, GL_FALSE, worldmatrix.a.v);
                glUniform2f_(uniforms.collisionviewport, float(vieww), float(viewh));
                glUniform3f_(uniforms.collisiondepthscale, -float(farplane), -farplane/255.0f, -farplane/(255.0f*255.0f));
                glUniform1i_(uniforms.collisiondepthmode, gdepthformat | (msaalight ? 4 : 0));
            }
            if(usesworld && worldcollisioncapable && worldbvh::ready())
            {
                collisionworldwarning = false;
                environment.collisionmodes |= COLLISION_WORLD;
                environment.worldroot = worldbvh::root();
                environment.worldrevision = worldbvh::generation();
                worldbvh::bindcollision();
            }
            else if(usesworld && !collisionworldwarning)
            {
                conoutf(CON_WARN, "[GPU Particles] World collision BVH unavailable. World mode has no contacts and hybrid can only use depth.");
                collisionworldwarning = true;
            }
            environment.collisiondebug = gpuparticlecollisiondebug;
            environment.gravity[0] = gpuparticlegravityx;
            environment.gravity[1] = gpuparticlegravityy;
            environment.gravity[2] = gpuparticlegravityz;
            vec wind(gpuparticlewindx, gpuparticlewindy, gpuparticlewindz);
            if(wind.squaredlen() > 1e-8f) wind.normalize();
            else wind = vec(0, 0, 0);
            loopi(3) environment.wind[i] = wind[i];
            environment.windstrength = gpuparticlewindstrength;
            environment.windturbulence = gpuparticlewindturbulence;

            GLint uniformbinding = 0, indexedbinding = 0;
            GLint64EXT uniformoffset = 0, uniformsize = 0;
            glGetIntegerv(GL_UNIFORM_BUFFER_BINDING, &uniformbinding);
            glGetIntegeri_v_(GL_UNIFORM_BUFFER_BINDING, ENVIRONMENT_BINDING, &indexedbinding);
            if(indexedbinding)
            {
                glGetInteger64i_v_(GL_UNIFORM_BUFFER_START, ENVIRONMENT_BINDING, &uniformoffset);
                glGetInteger64i_v_(GL_UNIFORM_BUFFER_SIZE, ENVIRONMENT_BINDING, &uniformsize);
            }
            glBindBuffer_(GL_UNIFORM_BUFFER, buffers[ENVIRONMENT]);
            glBufferData_(GL_UNIFORM_BUFFER, sizeof(environment), &environment, GL_STREAM_DRAW);
            glBindBufferBase_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, buffers[ENVIRONMENT]);

            bool sample = collisionstatsrequested && !statsfence;
            bool timed = sample && hasTQ && glQueryCounter_ && glGetQueryObjectui64v_ && glGetQueryObjectiv_ && glGenQueries_ && glDeleteQueries_;
            if(sample) collisiontimed = timed;
            if(timed)
            {
                if(!collisionqueries[0]) glGenQueries_(2, collisionqueries);
                glQueryCounter_(collisionqueries[0], GL_TIMESTAMP);
            }
            glDispatchComputeIndirect_(0);
            if(timed) glQueryCounter_(collisionqueries[1], GL_TIMESTAMP);
            collisiondebugframe = environment.collisiondebug && environment.collisionmodes;
            if(uniformsize)
                glBindBufferRange_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, GLuint(indexedbinding), GLintptr(uniformoffset), GLsizeiptr(uniformsize));
            else glBindBufferBase_(GL_UNIFORM_BUFFER, ENVIRONMENT_BINDING, GLuint(indexedbinding));
            glBindBuffer_(GL_UNIFORM_BUFFER, GLuint(uniformbinding));
            if(usesdepth)
            {
                glBindTexture(depthtarget, GLuint(depthbinding));
                glActiveTexture_(GLenum(activeunit));
            }
        }

        void update(float seconds)
        {
            if(!initialized()) return;
            int64_t elapsed = max(int64_t(lastmillis) - lastupdate, int64_t(0));
            float deltatime = float(elapsed) * 0.001f;
            lastupdate = lastmillis;
            double framestart = simulationtime;
            simulationtime += deltatime;
            updateinstances(seconds);
            GPUEnvironment environment = {};
            updatephysicsclock(elapsed, environment);
            collisiondebugframe = false;
            if(!numrequests && !submitted)
            {
                if(collisionstatsrequested && !statsfence)
                {
                    conoutf(CON_INIT, "[GPU Particles] Collision frame idle. No simulation dispatched.");
                    collisionstatsrequested = false;
                }
                return;
            }

            ProgramBindings previous(worldcollisioncapable ? WORLD_BINDINGS : NUM_BINDINGS);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside));
            bindbuffer(DEST_BINDING, Buffer(ALIVE_A + (1 - aliveside)));
            bindbuffer(DEAD_BINDING, DEAD);
            bindbuffer(COUNTER_BINDING, COUNTERS);
            bindbuffer(MATERIAL_BINDING, MATERIALS);
            bindbuffer(EMITTER_BINDING, EMITTERS);
            loopi(END_BATCHES) batchinstant[i] = false;

            if(numrequests)
            {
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
                        double until = simulationtime + (legacy ? request.lifetime : e.lifetime[1]) + 0.001;
                        batchuntil[batch] = max(batchuntil[batch], until);
                        if(!legacy && e.physics && e.collisionmode != COLLISION_OFF)
                            collisionuntil[e.collisionmode] = max(collisionuntil[e.collisionmode], until);
                    }
                }
                bindbuffer(EXTRA_BINDING, REQUESTS);
                glBufferSubData_(GL_SHADER_STORAGE_BUFFER, 0, numrequests * sizeof(QueuedEmission), requests);
                glUseProgram_(kernels[SPAWN]);
                glUniform1i_(uniforms.spawnside, aliveside);
                glUniform1i_(uniforms.requestcount, numrequests);
                glUniform1i_(uniforms.requestedparticles, requestedparticles);
                glDispatchCompute_(groupcount(requestedparticles), 1, 1);
                glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
                submittedrequests += numrequests;
                clearpending();
                submitted = true;
            }

            bindbuffer(EXTRA_BINDING, DISPATCH);
            glUseProgram_(kernels[PREPARE]);
            glUniform1i_(uniforms.prepareside, aliveside);
            glUniform1i_(uniforms.maxdispatchgroups, maxdispatchgroups);
            glDispatchCompute_(1, 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            GLint dispatchbinding = 0;
            glGetIntegerv(GL_DISPATCH_INDIRECT_BUFFER_BINDING, &dispatchbinding);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, buffers[DISPATCH]);
            bindbuffer(EXTRA_BINDING, KEYS);
            glUseProgram_(kernels[SIMULATE]);
            glUniform1i_(uniforms.simulateside, aliveside);
            glUniform1f_(uniforms.deltatime, deltatime);
            glUniform3f_(uniforms.sortcamera, camera1->o.x, camera1->o.y, camera1->o.z);
            glUniform3f_(uniforms.sortdirection, camdir.x, camdir.y, camdir.z);
            dispatchsimulation(environment, framestart);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            aliveside = 1 - aliveside;

            bindbuffer(EXTRA_BINDING, DRAW);
            glUseProgram_(kernels[DRAW_COMMANDS]);
            glUniform1i_(uniforms.legacylimit, maxparticles);
            glUniform1i_(uniforms.fewlimit, min(maxparticles, fewparticles));
            glDispatchCompute_(1, 1, 1);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT | GL_COMMAND_BARRIER_BIT);

            bindbuffer(SOURCE_BINDING, Buffer(ALIVE_A + aliveside));
            bindbuffer(DEST_BINDING, SORTED);
            bindbuffer(EXTRA_BINDING, KEYS);
            glUseProgram_(kernels[SCATTER]);
            glUniform1i_(uniforms.scatterSide, aliveside);
            glDispatchComputeIndirect_(0);
            glMemoryBarrier_(GL_SHADER_STORAGE_BARRIER_BIT);
            glBindBuffer_(GL_DISPATCH_INDIRECT_BUFFER, GLuint(dispatchbinding));
            if(collisionstatsrequested && !statsfence)
            {
                snapshotstats(true);
                collisionstatsrequested = false;
            }

            submitted = false;
            loopi(END_BATCHES) if(batchinstant[i] || batchuntil[i] > simulationtime) { submitted = true; break; }
        }

        static bool drawable(int batch)
        {
            return batchinstant[batch] || batchuntil[batch] > simulationtime;
        }

        void drawcollisiondebug()
        {
            if(!collisiondebugframe || !gpuparticlecollisiondebug || drawtex) return;
            ProgramBindings previous(NUM_BINDINGS);
            GLint previousvao = 0;
            GLboolean depthwrite = GL_TRUE;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousvao);
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
            glDepthMask(GL_FALSE);
            glUseProgram_(debugprogram);
            glUniformMatrix4fv_(uniforms.debugview, 1, GL_FALSE, camprojmatrix.a.v);
            glUniform1f_(uniforms.debugscale, ldrscale);
            bindbuffer(COUNTER_BINDING, COUNTERS);
            glBindVertexArray_(vao);
            glDrawArrays(GL_LINES, 0, MAX_COLLISION_EVENTS * 6);
            glBindVertexArray_(GLuint(previousvao));
            glDepthMask(depthwrite);
        }

        void render(int first, int end)
        {
            if(!initialized() || !submitted) return;
            while(first < end && !drawable(first)) ++first;
            if(first == end) return;

            ProgramBindings previous(NUM_BINDINGS);
            GLint previousvao = 0, drawbinding = 0, textureunit = 0, texturebinding = 0, depthbinding = 0;
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &previousvao);
            glGetIntegerv(GL_DRAW_INDIRECT_BUFFER_BINDING, &drawbinding);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &textureunit);
            GLenum depthunit = msaalight ? GL_TEXTURE3 : GL_TEXTURE2;
            GLenum depthtarget = msaalight ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_RECTANGLE;
            glActiveTexture_(depthunit);
            glGetIntegerv(msaalight ? GL_TEXTURE_BINDING_2D_MULTISAMPLE : GL_TEXTURE_BINDING_RECTANGLE, &depthbinding);
            glBindTexture(depthtarget, msaalight ? msdepthtex : gdepthtex);
            glActiveTexture_(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &texturebinding);

            GLboolean depthwrite = GL_TRUE;
            glGetBooleanv(GL_DEPTH_WRITEMASK, &depthwrite);
            bool cull = glIsEnabled(GL_CULL_FACE), blend = glIsEnabled(GL_BLEND);
            GLint srcrgb = 0, dstrgb = 0, srcalpha = 0, dstalpha = 0, eqrgb = 0, eqalpha = 0;
            glGetIntegerv(GL_BLEND_SRC_RGB, &srcrgb);
            glGetIntegerv(GL_BLEND_DST_RGB, &dstrgb);
            glGetIntegerv(GL_BLEND_SRC_ALPHA, &srcalpha);
            glGetIntegerv(GL_BLEND_DST_ALPHA, &dstalpha);
            glGetIntegerv(GL_BLEND_EQUATION_RGB, &eqrgb);
            glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &eqalpha);

            glDepthMask(GL_FALSE);
            glDisable(GL_CULL_FACE);
            glEnablei_(GL_BLEND, 0);
            glBlendEquationSeparatei_(0, GL_FUNC_ADD, GL_FUNC_ADD);
            glUseProgram_(drawprogram);
            glUniformMatrix4fv_(uniforms.viewprojection, 1, GL_FALSE, camprojmatrix.a.v);
            glUniform3f_(uniforms.right, camright.x, camright.y, camright.z);
            glUniform3f_(uniforms.up, camup.x, camup.y, camup.z);
            glUniform3f_(uniforms.camera, camera1->o.x, camera1->o.y, camera1->o.z);
            glUniform1f_(uniforms.ldrscale, ldrscale);
            glUniform1f_(uniforms.brightness, particlebright);
            glUniform3f_(uniforms.fogcolor, curfogcolor.x, curfogcolor.y, curfogcolor.z);
            glUniform2f_(uniforms.fogdensity, curfogdensity.x, curfogdensity.y);
            glUniform4f_(uniforms.radialfog, curradialfog.x, curradialfog.y, curradialfog.z, curradialfog.w);
            vec2 depthprojection = projmatrix.lineardepthscale();
            glUniform2f_(uniforms.depthprojection, depthprojection.x, depthprojection.y);
            if(!gdepthformat) glUniform3f_(uniforms.depthscale, eyematrix.d.z, eyematrix.c.w, eyematrix.d.w);
            else glUniform3f_(uniforms.depthscale, -float(farplane), -farplane/255.0f, -farplane/(255.0f*255.0f));
            glUniform1i_(uniforms.depthformat, gdepthformat);
            glUniform1i_(uniforms.multisample, msaalight);
            glUniform1i_(uniforms.soft, softparticles && (msaalight ? msdepthtex : gdepthtex));
            glBindVertexArray_(vao);
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, buffers[DRAW]);
            bindbuffer(POOL_BINDING, POOL);
            bindbuffer(DEST_BINDING, SORTED);
            bindbuffer(DEAD_BINDING, DRAW);
            bindbuffer(MATERIAL_BINDING, MATERIALS);
            bindbuffer(EMITTER_BINDING, EMITTERS);

            int lastblend = -1;
            GLuint lasttexture = GLuint(texturebinding);
            for(int batch = first; batch < end; ++batch)
            {
                if(!drawable(batch)) continue;
                int material = batch - LEGACY_BATCHES;
                if(batch < LEGACY_BATCHES)
                {
                    if(batch > PART_LENS_FLARE || definitions.legacy[batch] < 0) continue;
                    material = definitions.emitters[definitions.legacy[batch]].material;
                }
                const MaterialDefinition &entry = definitions.materials[material];
                if(!entry.tex || !entry.tex->id) continue;
                if(entry.tex->id != lasttexture)
                {
                    lasttexture = entry.tex->id;
                    glBindTexture(GL_TEXTURE_2D, lasttexture);
                }
                if(int(entry.gpu.blend) != lastblend)
                {
                    lastblend = entry.gpu.blend;
                    if(lastblend == BLEND_MULTIPLY) glBlendFuncSeparatei_(0, GL_ZERO, GL_ONE_MINUS_SRC_COLOR, GL_ZERO, GL_ONE_MINUS_SRC_ALPHA);
                    else
                    {
                        GLenum destination = lastblend == BLEND_ALPHA ? GL_ONE_MINUS_SRC_ALPHA : GL_ONE;
                        glBlendFuncSeparatei_(0, GL_SRC_ALPHA, destination, GL_SRC_ALPHA, destination);
                    }
                }
                glUniform1i_(uniforms.batch, batch);
                glDrawArraysIndirect_(GL_TRIANGLES, reinterpret_cast<const void *>(size_t(batch) * sizeof(DrawCommand)));
            }

            glBlendFuncSeparatei_(0, srcrgb, dstrgb, srcalpha, dstalpha);
            glBlendEquationSeparatei_(0, eqrgb, eqalpha);
            if(!blend) glDisablei_(GL_BLEND, 0);
            if(cull) glEnable(GL_CULL_FACE);
            glDepthMask(depthwrite);
            glBindVertexArray_(GLuint(previousvao));
            glBindBuffer_(GL_DRAW_INDIRECT_BUFFER, GLuint(drawbinding));
            glBindTexture(GL_TEXTURE_2D, GLuint(texturebinding));
            glActiveTexture_(depthunit);
            glBindTexture(depthtarget, GLuint(depthbinding));
            glActiveTexture_(GLenum(textureunit));
        }

        static void gpuparticlestest(int *count)
        {
            if(!initialized() || !player || mainmenu)
            {
                conoutf(CON_WARN, "[GPU Particles] Enable gpuparticles on supported hardware and load a map first.");
                return;
            }
            int smoke = finddefinition(definitions.emitters, "demo_smoke"), spark = finddefinition(definitions.emitters, "demo_spark");
            if(smoke < 0 || spark < 0) return;
            int remaining = clamp(*count, 0, capacity);
            vec forward;
            vecfromyawpitch(player->yaw, player->pitch, 1, 0, forward);
            vec origin = vec(player->o).madd(forward, 16.0f), angles(0, 0, 0);
            emitcustom(smoke, origin, angles, nextseed(nextburst), remaining - remaining / 2);
            emitcustom(spark, origin, angles, nextseed(nextburst), remaining / 2);
        }
        COMMAND(gpuparticlestest, "i");

        ICOMMAND(gpuparticlesclear, "", (), reset());

        void reinitialize()
        {
            if(!shadersready) return;
            clearparticlebatches();
            releasepool();
            if(gpuparticles) initialize();
            else if(gpuparticlesdebug) report();
        }

        void onshadersloaded()
        {
            shadersready = true;
            if(gpuparticles) initialize();
            else
            {
                if(!definitionsloaded) reloaddefinitions();
                if(gpuparticlesdebug) report();
            }
        }
    }
}
