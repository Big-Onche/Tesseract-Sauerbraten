#ifndef SAUERRACT_GPU_PARTICLES_H
#define SAUERRACT_GPU_PARTICLES_H

#include <stddef.h>
#include <stdint.h>
#include <initializer_list>
#include <string>
#include <vector>

#include "../raytracing/raytracing.h"
#include "../profiler.h"

struct vec;
struct vec2;
struct vec4;
struct matrix3;
struct physent;

namespace renderer
{
    namespace particles
    {
        unsigned int collisionsurfacedata(unsigned int surface);
        enum { END_BATCHES = 96 };
        enum { MAX_SUN_SHADOWS = 8, MAX_LOCAL_SHADOWS = 16 };

        struct Light
        {
            vec4 position, color, secondary, attenuation, spot, shadow, atlas, shape, axisX, axisY;
        };
        void preparelighting();
        bool needslocalpointshadows();
        void collectlighting(bool forward, bool local);
        void addlight(const Light &light, const vec4 &bounds, const vec &origin, float radius);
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

        bool emitlegacy(int type, const vec &origin, const vec &direction, int fade, int color, float size, int gravity, int age, int icon,
                        physent *owner, bool trail, float opacity);
        void update(float seconds);
        void pollstats();
        void beginprofileframe(int frame);
        void endprofileframe(bool rendered = true);
        void drawprofile(int width, int height, float scale);
        extern int gpuparticlesprofile, gpuparticlesprofilehistory, gpuparticlesprofileinterval, gpuparticlesprofilegraph, gpuparticlesprofilememory;
        extern int gpuparticlesprofileeffects, gpuparticlesprofilemaxeffects, gpuparticlesprofilex, gpuparticlesprofiley;
        extern float gpuparticlesprofilescale, gpuparticlesprofilebudget;
        void render(int first, int end);
        bool begintransparencypass(bool newdepth);
        void cleanuptransparency();
        void renderdistortion();
        bool emitdistortion(const char *name, const vec &origin, float size, int age = 0);
        void removedistortionowner(physent *owner);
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

        extern int gpuparticles;
        extern int gpuparticlesdepthaware, gpuparticlesupsamplingquality, gpuparticlesoitdebug;
        extern float gpuparticlesdepththreshold, gpuparticlesrenderscale;
        extern float gpuparticlesalphathreshold;
        extern int gpuparticlesdistortion, gpuparticlesdistortionquality, gpuparticlesdistortiondepthaware, gpuparticlesdistortiondebug;
        extern float gpuparticlesdistortionstrength, gpuparticlesdistortionmaxoffset;
        extern int gpuparticlesmax;
        extern int gpuparticletrails, gpuparticletrailsmax, gpuparticletrailsegments, gpuparticletrailsdebug;
        extern int gpuparticletracers;
        extern float gpuparticletracerspeedscale, gpuparticletracerstrength, gpuparticletracerchance;
        bool emitspark(const char *name, const vec &origin, const vec &velocity, const vec &color, float size, float life, float drag,
                       float restitution, float friction);
        extern int gpuparticlesdebug;
        extern int gpuphysics;
        extern int gpuphysicshz;
        extern int gpuphysicsmaxsubsteps;
        extern int gpuparticlecollisions;
        extern int gpuparticlecollisiondebug;
        extern int gpuparticleslighting;
        extern int gpuparticleslightingquality;
        extern float gpuparticleslightingneardistance, gpuparticleslightingfadedistance, gpuparticlesunscale;
        extern int gpuparticlesmaxlights;
        extern int gpuparticleshadows;
        extern int gpuparticleshadowres;
        extern int gpuparticleshadowslices;
        extern int gpuparticleshadowquality;
        extern int gpuparticleshadowmaxlights;
        extern int gpuparticleselfshadows;
        extern int gpuparticleshadowfilter;
        extern int gpuparticleslightingdebug;
        extern int gpuparticleshadowdebug;
        extern int gpuparticleshadowdebugprojection;
        extern float gpuparticlegravityx;
        extern float gpuparticlegravityy;
        extern float gpuparticlegravityz;
        extern float gpuparticlewindx;
        extern float gpuparticlewindy;
        extern float gpuparticlewindz;
        extern float gpuparticlewindstrength;
        extern float gpuparticlewindturbulence;
        extern int gpuparticlesdeformation, gpuparticlesdeformationquality;
        extern float gpuparticlesdeformationscale, gpuparticlesdeformationnoisescale;

        namespace detail
        {
            static_assert(alignof(GPUParticle) == 16 && sizeof(GPUParticle) == 80, "Invalid std430 particle stride");
            static_assert(offsetof(GPUParticle, position) == 0 && offsetof(GPUParticle, age) == 12, "Invalid particle position or age offset");
            static_assert(offsetof(GPUParticle, velocity) == 16 && offsetof(GPUParticle, lifetime) == 28, "Invalid velocity or lifetime offset");
            static_assert(offsetof(GPUParticle, color) == 32, "Invalid particle color offset");
            static_assert(offsetof(GPUParticle, size) == 48 && offsetof(GPUParticle, rotation) == 52, "Invalid size or rotation offset");
            static_assert(offsetof(GPUParticle, material) == 56 && offsetof(GPUParticle, flags) == 60, "Invalid material or flags offset");
            static_assert(offsetof(GPUParticle, generation) == 64 && offsetof(GPUParticle, contactrevision) == 76, "Invalid particle state offset");

            enum Buffer { POOL, ALIVE_A, ALIVE_B, DEAD, COUNTERS, REQUESTS, DISPATCH, KEYS, SORTED, DRAW, MATERIALS, EMITTERS, STATS, ENVIRONMENT,
                          SHADOW_DRAW, SHADOW_CANDIDATES, SORT_JOBS, TRAIL_HISTORY, TRAIL_DRAW, TRAIL_SORTED, NUM_BUFFERS };
            enum { POOL_BINDING, SOURCE_BINDING, DEST_BINDING, DEAD_BINDING, COUNTER_BINDING, EXTRA_BINDING, MATERIAL_BINDING, EMITTER_BINDING,
                   NUM_BINDINGS, WORLD_BINDINGS = raytracing::BINDING_COUNT,
                   TRAIL_BINDING = WORLD_BINDINGS, TRAIL_BINDINGS = TRAIL_BINDING + 1, ENVIRONMENT_BINDING = 0 };
            enum { MIN_CAPACITY = 1024, MAX_WORKGROUP_SIZE = 256, MAX_REQUESTS = 8192, MAX_MATERIALS = 64, MAX_EMITTERS = 64,
                   MAX_INSTANCES = 256, LEGACY_BATCHES = 32, DEPTH_BINS = 16, CURVE_SAMPLES = 32, MAX_COLLISION_EVENTS = 2048,
                   SORT_TILE = 256, MAX_PARTICLE_CAPACITY = 4194304, SORT_MERGE_PASSES = 14, SORT_FINAL_STAGE = SORT_MERGE_PASSES + 1 };
            static_assert((SORT_TILE << SORT_MERGE_PASSES) == MAX_PARTICLE_CAPACITY && END_BATCHES == 96,
                          "Sort dispatch and batch mask must cover the particle pool");
            constexpr int TRAIL_DEBUG_MILLIS = 450;
            enum { DISTORT_NONE, DISTORT_HEAT, DISTORT_NORMAL, DISTORT_RADIAL, DISTORT_GENERIC };
            enum { MAX_DISTORTION_OWNERS = 64 };
            enum { BLEND_ALPHA, BLEND_ADDITIVE, BLEND_MULTIPLY };
            enum { LIGHT_UNLIT, LIGHT_EMISSIVE, LIGHT_DIFFUSE, LIGHT_SCATTERING };
            enum { BILLBOARD_CAMERA, BILLBOARD_VELOCITY, BILLBOARD_DIRECTIONAL, BILLBOARD_STRETCHED, BILLBOARD_SEGMENT, BILLBOARD_TRAIL };
            enum { SHAPE_POINT, SHAPE_SPHERE, SHAPE_BOX, SHAPE_CONE };
            enum { COLLISION_OFF, COLLISION_SCREEN, COLLISION_WORLD, COLLISION_HYBRID, COLLISION_UNSET };
            // The low 20 bits hold the emitter ID, draw batch and legacy atlas/rotation bits.
            enum : uint32_t { LEGACY = 1u << 20, INSTANT = 1u << 21, ROTATE = 1u << 23, TRACER = 1u << 27, CUSTOM_MOTION = 1u << 31 };
            static_assert(END_BATCHES == LEGACY_BATCHES + MAX_MATERIALS && int(PART_LENS_FLARE) < LEGACY_BATCHES &&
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
                uint32_t distortiondraws, distortionparticles;
                uint32_t trails, tracers, trailsamples, traildraws, traildrops, createdtrails, createdtracers, generatedtrailsegments;
            };

            struct alignas(16) PoolCounters
            {
                PoolStats stats;
                uint32_t bins[END_BATCHES * DEPTH_BINS], offsets[END_BATCHES * DEPTH_BINS];
                CollisionEvent events[MAX_COLLISION_EVENTS];
            };

            struct alignas(16) GPUEnvironment
            {
                float gravity[3], time;
                float wind[3], windstrength;
                float windturbulence, timestep, padding[2];
                int32_t steps, maxsteps, enabled, collisiondebug;
                uint32_t collisionmodes, padding1, worldrevision, padding2;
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
                uint32_t lighting, lightquality, opticalflags, maps;
                float density, absorption, scattering, anisotropy;
                float scatteringcolor[3], thickness;
                float emission[3], ambientinfluence;
                float directinfluence, shadowdensity, opticalpadding[2];
                uint32_t deformation, deformationmode, erosion, deformationpadding;
                float deformationprimary[4], deformationsecondary[4];
                float deformationdirection[2], deformationsecondarydirection[2];
                float deformationheightpower, densitynoise, erosionsoftness, emissivevariation;
                uint32_t distortion, distortionmode, distortiononly, distortionpadding;
                float distortionstrength, distortionscale, distortionspeed, distortionfalloff;
                float distortiondirection[2], refractionior, refractionthickness;
                float distortionsecondary, distortionsecondaryscale, distortionsecondaryspeed, distortionsecondarypadding;
                float distortioninner, distortionouter, distortionringwidth, distortionirregularity;
            };

            struct alignas(16) CurveSample
            {
                float color[3], size;
                float alpha, emissive, speed, distance;
                float density, width, height, deformation;
                float erosion, distortion, padding[2];
            };

            struct alignas(16) TrailCurveSample
            {
                float color[3], width;
                float alpha, emissive, padding[2];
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
                uint32_t trail, trailsegments, trailmaterial, trailpadding;
                float traillifetime, trailwidth, trailmaxlength, trailchance;
                float trailinterval, traildistance, tracerspeed, tracerfadein;
                float tracerfadeout, tracerchance, tracerwidth, tracerlength;
                CurveSample curve[CURVE_SAMPLES];
                TrailCurveSample trailcurve[CURVE_SAMPLES];
            };

            struct DispatchCommand
            {
                uint32_t x, y, z, padding;
            };

            struct DrawCommand
            {
                uint32_t count, instancecount, first, baseinstance;
            };

            static_assert(sizeof(CollisionEvent) == 80 && offsetof(CollisionEvent, outgoing) == 64 && sizeof(PoolStats) == 80 &&
                          offsetof(PoolCounters, bins) == 80 && offsetof(PoolCounters, events) == 80 + 8 * END_BATCHES * DEPTH_BINS,
                          "Invalid std430 counters or collision events layout");
            static_assert(sizeof(GPUEnvironment) == 80 && offsetof(GPUEnvironment, steps) == 48 && offsetof(GPUEnvironment, collisionmodes) == 64,
                          "Invalid std140 environment layout");
            static_assert(sizeof(QueuedEmission) == 96 && offsetof(QueuedEmission, direction) == 16 &&
                          offsetof(QueuedEmission, color) == 32 && offsetof(QueuedEmission, angles) == 48 &&
                          offsetof(QueuedEmission, material) == 64 && offsetof(QueuedEmission, end) == 80, "Invalid std430 emission layout");
            static_assert(sizeof(GPUMaterial) == 304 && offsetof(GPUMaterial, emissive) == 16 && offsetof(GPUMaterial, blend) == 32 &&
                          offsetof(GPUMaterial, animationrate) == 48 && offsetof(GPUMaterial, lighting) == 64 &&
                          offsetof(GPUMaterial, density) == 80 && offsetof(GPUMaterial, scatteringcolor) == 96 &&
                          offsetof(GPUMaterial, emission) == 112 && offsetof(GPUMaterial, directinfluence) == 128 &&
                          offsetof(GPUMaterial, deformation) == 144 && offsetof(GPUMaterial, deformationprimary) == 160 &&
                          offsetof(GPUMaterial, deformationdirection) == 192 && offsetof(GPUMaterial, deformationheightpower) == 208 &&
                          offsetof(GPUMaterial, distortion) == 224 && offsetof(GPUMaterial, distortioninner) == 288,
                          "Invalid std430 material layout");
            static_assert(sizeof(CurveSample) == 64 && offsetof(CurveSample, alpha) == 16 && offsetof(CurveSample, density) == 32 &&
                          offsetof(CurveSample, erosion) == 48 && offsetof(CurveSample, distortion) == 52 &&
                          sizeof(GPUEmitter) == 288 + CURVE_SAMPLES * (sizeof(CurveSample) + sizeof(TrailCurveSample)) &&
                          offsetof(GPUEmitter, shape) == 12 &&
                          offsetof(GPUEmitter, direction) == 16 && offsetof(GPUEmitter, extents) == 32 && offsetof(GPUEmitter, velocity) == 48 &&
                          offsetof(GPUEmitter, lifetime) == 64 && offsetof(GPUEmitter, rotation) == 80 && offsetof(GPUEmitter, color) == 96 &&
                          offsetof(GPUEmitter, mass) == 112 && offsetof(GPUEmitter, physics) == 192 &&
                          offsetof(GPUEmitter, curve) == 288, "Invalid std430 emitter layout");
            static_assert(sizeof(DispatchCommand) == 16 && offsetof(DispatchCommand, z) == 8, "Invalid indirect dispatch layout");
            static_assert(sizeof(DrawCommand) == 16 && offsetof(DrawCommand, instancecount) == 4 && offsetof(DrawCommand, baseinstance) == 12,
                          "Invalid indirect draw layout");

            struct MaterialDefinition
            {
                char name[64] = {}, texture[MAXSTRLEN] = {}, thicknessmap[MAXSTRLEN] = {}, normalmap[MAXSTRLEN] = {};
                char distortiontexture[MAXSTRLEN] = {};
                Texture *tex = NULL, *thicknesstex = NULL, *normaltex = NULL, *distortiontex = NULL;
                GPUMaterial gpu = { { 1, 1, 1 }, 1, 0, 0, 0, 0, BLEND_ALPHA, BILLBOARD_CAMERA, 1, 1, 0, 0, {},
                                    LIGHT_UNLIT, 3, 0, 0, 1, 0.2f, 0.8f, 0, { 1, 1, 1 }, 1, {}, 1, 1, 1, {},
                                    0, 0, 0, 0, { 0.18f, 1.5f, 0.5f, 0 }, { 0, 4, 1, 0 }, { 0, 1 }, { 0.4f, 1 }, 1.8f, 0, 0.2f, 0,
                                    0, DISTORT_NONE, 0, 0, 8, 1.5f, 1.2f, 2, { 0, 1 }, 1.33f, 1, 0.25f, 4, 2.5f, 0, 0.1f, 0.85f, 0.18f, 0 };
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

                Definitions();
            };

            // Backend and GL limits
            struct Limits
            {
                GLint64EXT blocksize;
                GLint bindings, computeblocks, vertexblocks, groups, workgroupsize, capacity;
            };

            bool shadersloaded();
            void releasebackend();
            Limits querylimits();

            // Particle pool and binding restoration
            class ProgramBindings
            {
                struct Binding
                {
                    GLint name;
                    GLint64EXT offset, size;
                } previous[TRAIL_BINDINGS] = {};
                GLint program = 0, generic = 0;
                int count;

            public:
                explicit ProgramBindings(int count);
                ~ProgramBindings();
            };

            void clearerrors();
            bool checkerror(const char *operation);
            void configurepool(const Limits &limits);
            bool allocatepool(int slots);
            bool uploaddefinitions(const Definitions &candidate);
            bool resetpool(int slots);
            void releasepool();
            void activatepool(int slots);
            const GLuint (&buffernames())[NUM_BUFFERS];
            void bindbuffer(int binding, Buffer buffer);
            GLuint groupcount(uint32_t count);
            int poolcapacity();
            int poolworkgroupsize();
            int pooldispatchlimit();
            int aliveside();
            void swapalivebuffers();
            bool allocateshadowcandidates();

            // Shader programs and cached uniform locations
            enum { INITIALIZE, SPAWN, PREPARE, SIMULATE, DRAW_COMMANDS, SCATTER, SORT, SHADOW_CULL, SHADOW_FILTER,
                   TRAIL_RESET, TRAIL_COLLECT, TRAIL_PREFIX, TRAIL_SCATTER, NUM_KERNELS };
            struct ShaderUniforms
            {
                GLint poolcapacity, spawnside, requestcount, requestedparticles, prepareside, maxdispatchgroups, simulateside, deltatime, scatterSide;
                GLint sortcamera, sortdirection, camerafrustum, legacylimit, fewlimit, viewprojection, right, up, ldrscale, batch, camera, fogcolor;
                GLint fogdensity;
                GLint sortbatches, distortionbatches, sortstage;
                GLint depthprojection, lightingmode, lightingquality, lightingblendrange, viewport, suncolor;
                GLint radialfog, depthscale, depthformat, multisample, soft, brightness;
                GLint transparency, sceneviewscale, oitdepth, alphathreshold;
                GLint collisionview, collisionworld, collisionviewport, collisiondepthscale, collisiondepthmode, collisionscenebase;
                GLint debugview, debugscale;
            };
            struct ShaderPrograms
            {
                GLuint kernels[NUM_KERNELS], drawprogram, debugprogram, shadowprogram, shadowdebugprogram, shadowmaskprogram;
                GLuint depthreduceprogram, fardepthprogram, compositionprogram[4];
                GLuint weightedmergeprogram[2];
                GLuint distortiondraw, distortionreconstruct, distortionresolve[2];
                ShaderUniforms uniforms;
                GLint deformationdraw, deformationshadow, deformationcull, deformationsimulate, drawdeformationwind, shadowdeformationwind;
                GLint drawshadowmasks, shadowmasksavailable, drawisolation, distortionisolation;
                GLint trailspawnclock, trailsimclock, trailreset, trailcollectdebug, trailcollectclock;
                GLint traildrawclock, trailrender, traildebug, trailviewport;
            };

            const ShaderPrograms &shaderprograms();
            void registershadersource(char *name, char *source);
            bool compileprograms();
            bool ensurecollisiondebugprogram();
            bool ensureshadowdebugprogram();
            void releaseprograms();
            void configuretrails(const Limits &limits);
            void disabletrails();
            bool trailsavailable();
            int trailcapacity();
            GLsizeiptr trailbuffersize(Buffer buffer);
            void resettrails();
            void updatetrails();
            int trailmaterial(const GPUEmitter &emitter, int fallback);
            bool traildrawable(int batch);
            void extendtraillifetime(int batch, double until);
            void resettraillifetimes();
            void releaseshadersources();

            // Definition transactions and property parsing
            enum DefinitionKind { MATERIAL, EMITTER, LEGACY_MAPPING };
            typedef std::vector<std::string> Arguments;

            template<class Definition, size_t N>
            int finddefinition(const Definition (&entries)[N], const char *name)
            {
                loopi(int(N)) if(!strcmp(entries[i].name, name) && entries[i].name[0]) return i;
                return -1;
            }

            bool number(const std::string &arg, float &out, float lo, float hi);
            bool numbers(const Arguments &args, float *out, int count, float lo, float hi);
            bool integer(const std::string &arg, uint32_t &out, uint32_t lo, uint32_t hi);
            bool namedvalue(const Arguments &args, uint32_t &out, std::initializer_list<const char *> names);
            bool range(const Arguments &args, float (&out)[2], float lo, float hi);
            const Definitions &currentdefinitions();
            const Definitions &emitterdefinitions();
            bool inmapdefinitions();
            bool ensuredefinitions();
            bool ensurematerialtextures();
            void releasedefinitiontextures();
            void registerdefinition(DefinitionKind kind, const char *name, const char *body);
            void reloaddefinitionscommand();

            // Material textures and properties
            bool materialproperty(MaterialDefinition &entry, const std::string &key, const Arguments &args);
            bool retaintextures(Definitions &candidate);
            void releasetextures(Definitions &registry);
            void listmaterials();
            int batchmaterial(int batch, const Definitions &definitions);
            int visiblebatchmaterial(int batch, const Definitions &definitions);

            // Emission queue, lifetime curves and persistent instances
            struct EmissionStats
            {
                int queued;
                unsigned long long submitted, dropped, legacyoverflow;
            };

            bool emitterproperty(EmitterDefinition &entry, const Definitions &registry, uint32_t &collision, const std::string &key,
                                 const Arguments &args);
            void integratecurvedistance(GPUEmitter &emitter);
            void updateinstances(float seconds);
            void remapinstances(const Definitions &candidate);
            void beginmapinstances();
            void rollbackmapinstances();
            void resetmapinstances();
            int instancecount();
            bool emissionqueuefull();
            bool hasemissions();
            bool emit(QueuedEmission request);
            void clearemissions();
            void dispatchemissions(double time, double *batchuntil, bool *batchinstant);
            EmissionStats emissionstats();
            void emitburst(char *name, float *x, float *y, float *z);
            void startemitter(char *name, float *x, float *y, float *z);
            void stopemitter(int *id);
            void moveemitter(int *id, float *x, float *y, float *z);
            void orientemitter(int *id, float *yaw, float *pitch, float *roll);
            void setemitterowner(int *id, int *owner);
            void listemitters();
            void listinstances();
            void emitdemo(int *count);

            // Legacy compatibility
            bool setlegacymapping(Definitions &registry, const char *name, const char *emitter);
            bool validatelegacymappings(const Definitions &registry);
            void listlegacyfallbacks();
            unsigned long long legacyfallbackcount();

            // Simulation and draw submission
            void resetsimulation();
            void clearsubmission();
            bool hassubmission();
            bool particledrawable(int batch);
            bool drawable(int batch);
            float particlesimulationtime();
            void sortbatches();

            // Physics and collision state
            void resetphysicsclock();
            void updatephysicsclock(int64_t millis, GPUEnvironment &environment);
            void setphysicsenvironment(GPUEnvironment &environment);
            bool physicsproperty(GPUEmitter &e, uint32_t &collision, const std::string &key, const Arguments &args);

            class CollisionBindings
            {
                GLint activeunit, depthbinding;
                GLenum depthtarget;
                bool usesdepth;

            public:
                CollisionBindings(GPUEnvironment &environment, double framestart);
                ~CollisionBindings();
            };

            void configurecollisions(const Limits &limits);
            void resetcollisions();
            void releasecollisions();
            bool worldcollisionsavailable();
            void extendcollisionlifetime(uint32_t mode, double until);
            void setcollisiondebugframe(bool enabled);
            bool collisiondebugactive();

            // Rendering and lighting resources
            struct ParticleTextureBinding
            {
                GLenum unit, target, binding;
                GLint previous;

                void save();
                void restore() const;
            };

            struct DeformationBinding
            {
                ParticleTextureBinding texture = { GL_TEXTURE14, GL_TEXTURE_2D, GL_TEXTURE_BINDING_2D, 0 };
                int quality;
                bool available = false;
                explicit DeformationBinding(bool used, bool forceNoise = false);
                ~DeformationBinding();
                void upload(GLint location) const;
                void uploadwind(GLint location) const;
            };

            int deformationquality();
            bool distortionenabled();
            bool distortionbatch(int batch, const Definitions &definitions);
            uint32_t trackdistortionowner(physent *owner, int fade);
            void cleanupdistortion();
            void reportdistortion();
            void requestdistortionstats();
            GLuint sharedparticledepthranges(int width, int height);

            bool createvao();
            void releasevao();
            void releasedeformationnoise();
            GLuint particlevao();
            enum ParticleAttachment { PARTICLE_COLOR, PARTICLE_REVEAL, PARTICLE_EMISSION, PARTICLE_DEPTH_MOMENT, PARTICLE_FILTER, NUM_ATTACHMENTS };
            enum ParticleTransparencyMode { PARTICLE_DIRECT, PARTICLE_CONVENTIONAL, PARTICLE_WEIGHTED };
            enum ParticleGeometry { PARTICLE_ALL_GEOMETRY, PARTICLE_BILLBOARD_GEOMETRY, PARTICLE_TRAIL_GEOMETRY };
            enum ParticleLightingGroup { PARTICLE_ALL_LIGHTING, PARTICLE_REGULAR_LIGHTING, PARTICLE_ADAPTIVE_LIGHTING };
            enum ParticleCompositionVariant { PARTICLE_COMPOSE_SINGLE, PARTICLE_COMPOSE_MS = 1, PARTICLE_COMPOSE_REDUCED = 2 };
            struct ParticleTransparency
            {
                ParticleTransparencyMode mode = PARTICLE_DIRECT;
                ParticleGeometry geometry = PARTICLE_ALL_GEOMETRY;
                ParticleLightingGroup lighting = PARTICLE_ALL_LIGHTING;
                GLuint depth = 0;
                int width = 0, height = 0;
                bool reduced = false, multisample = false, emission = false, filter = false, farDepth = false;
            };
            void renderbatches(int first, int end, const ParticleTransparency &pass);
            bool rendertransparency(int first, int end);
            bool preparetransparency();
            void reporttransparency();
            void requestoitstats();
            vec particledepthscale();
            void uploadparticlescenedepth(GLuint program);
            void reduceparticledepth(int width, int height);
            void fillparticlefardepth(GLuint ranges);
            void composeparticles(const ParticleTransparency &pass, const GLuint *textures, const GLuint *fartextures, GLuint ranges,
                                  GLuint scenedepth, const ParticleTransparency *destination = NULL, GLuint destinationdepth = 0);
            int lightingmode(const GPUMaterial &material);
            bool castsopticalshadow(const GPUMaterial &material);
            bool useslitscale(const GPUMaterial &material);
            void releaselighting();
            void bindlighttiles();
            void uploadlightingglobals(int cascades, int hints, int filter, bool rectangle);

            // Optical shadow resources
            enum { MAX_LOCAL_PROJECTIONS = 16 };

            struct ShadowStats
            {
                int activeprojections, maxprojections, resolution, slices;
                double memory;
            };

            void resetshadowframe();
            void beginshadowcollection(bool casters);
            void rendershadowmap(bool deformed);
            void cleanupshadowmap();
            void releaseshadows();
            void invalidateshadowmasks();
            bool bindshadowmasks();
            ShadowStats shadowstats();
            GLuint shadowdebugtexture();
            float shadowdebuglayer();

            // Particle profiler instrumentation
            enum ProfilePass
            {
                PROFILE_UPDATE, PROFILE_UPLOAD, PROFILE_SPAWN, PROFILE_PREPARE, PROFILE_SIMULATE, PROFILE_COMMANDS,
                PROFILE_SCATTER, PROFILE_SORT, PROFILE_TRAIL_PREPARE, PROFILE_LIGHT_UPLOAD, PROFILE_SHADOW_MASKS, PROFILE_SHADOWS,
                PROFILE_SHADOW_CULL, PROFILE_SUN, PROFILE_LOCAL, PROFILE_SHADOW_FILTER, PROFILE_TRANSPARENCY, PROFILE_DEPTH,
                PROFILE_BILLBOARDS, PROFILE_ALPHA, PROFILE_ADDITIVE, PROFILE_MULTIPLY, PROFILE_TRAILS, PROFILE_TRAIL_DRAW, PROFILE_COMPOSE,
                PROFILE_DISTORT_ACCUM, PROFILE_DISTORT_DRAW, PROFILE_DISTORT_RECONSTRUCT, PROFILE_DISTORT_RESOLVE, PROFILE_GPU_COUNT
            };
            enum ProfileCPU { CPU_LEGACY, CPU_EMITTERS, CPU_QUEUE, CPU_DEFINITIONS, CPU_SIMULATION, CPU_RENDER, CPU_OVERHEAD, PROFILE_CPU_COUNT };
            enum { PROFILE_EFFECT_COUNT = MAX_MATERIALS + MAX_EMITTERS };
            struct ProfileEffectCounts
            {
                uint32_t live, visible, shadowenabled, collisionenabled, trailenabled, culled, padding[2];
            };

            int beginprofilegpu(ProfilePass pass, int material);
            void endprofilegpu(int scope);
            int beginglobalprofilegpu();
            void endglobalprofilegpu(int scope);
            Uint64 profileoverheadticks();
            void recordprofilecpu(ProfileCPU pass, Uint64 ticks, Uint64 overhead);
            extern bool profilecollecting;
            struct ProfileGPU
            {
                int scope, globalscope;
                explicit ProfileGPU(ProfilePass pass, int material = -1, bool enabled = true)
                    : scope(profilecollecting && enabled ? beginprofilegpu(pass, material) : -1),
                      globalscope(profiling::recordingframe && enabled && !profilecollecting ? beginglobalprofilegpu() : -1)
                {
                }
                ~ProfileGPU()
                {
                    if(scope >= 0) endprofilegpu(scope);
                    if(globalscope >= 0) endglobalprofilegpu(globalscope);
                }
            };
            struct ProfileCPUTime
            {
                ProfileCPU pass;
                Uint64 start, overhead;
                explicit ProfileCPUTime(ProfileCPU pass, bool enabled = true) : pass(pass),
                    start(profilecollecting && enabled ? SDL_GetPerformanceCounter() : 0),
                    overhead(start && pass != CPU_OVERHEAD ? profileoverheadticks() : 0)
                {
                }
                ~ProfileCPUTime()
                {
                    if(start) recordprofilecpu(pass, SDL_GetPerformanceCounter() - start, overhead);
                }
            };
            void profilecountdispatch(int count = 1);
            void profileviewport(int width, int height, int mode);
            void profilefilter(const char *name);
            void profileisolate(const char *name);
            void profilecapture(int frames);
            void profileview(int view, int offset);
            void profilesuspend();
            void profileexport(const char *filename);
            void profilereset();
            void releaseprofiler();
            void profileinvalidatecounters();
            void profiledefinitionschanged();
            void refreshprofileisolation();
            void profilequeue(const QueuedEmission &request);
            void profileinstances(int (&counts)[MAX_EMITTERS]);
            GLuint compileprofilecensus();
            void updateprofilecensus(const GPUEnvironment &environment);
            bool requestprofilestats(int frame, GLuint census);
            struct ProfileDraws
            {
                int scope = -1;
                ProfilePass pass = PROFILE_GPU_COUNT;
                void draw(ProfilePass label, int material);
                void submitted();
                void close();
                ~ProfileDraws()
                {
                    if(scope >= 0) endprofilegpu(scope);
                }
            };
            void profilecounters(int frame, const PoolStats &stats, const ProfileEffectCounts *effects);
            const GLsizeiptr (&poolallocations())[NUM_BUFFERS];
            size_t transparencybytes();
            size_t distortionbytes();
            size_t lightingbytes();
            size_t shadowmaskbytes();
            extern bool profileisolationactive;
            bool profilevisiblematerial(int material);
            void uploadprofileisolation(GLuint program, GLint uniform);

            // Diagnostic counters, fences and GPU timers
            enum TimingPass
            {
                SHADOW_TIMING, LIGHTING_TIMING, FILTER_TIMING, DEPTH_REDUCTION_TIMING, TRANSPARENT_TIMING, OIT_TIMING,
                RECONSTRUCTION_TIMING, COMPOSITION_TIMING, TOTAL_TRANSPARENCY_TIMING,
                DISTORTION_ACCUM_TIMING, DISTORTION_RECONSTRUCTION_TIMING, DISTORTION_RESOLVE_TIMING, TRAIL_TIMING, NUM_TIMINGS
            };

            void report();
            void initstats();
            void releasestatsfence();
            void releasequeries();
            void requeststats();
            void requestcollisionstats();
            void requestshadowstats();
            void requesttrailstats();
            void idlecollisionstats();
            void collectcollisionstats();
            bool begincollisiontiming();
            void endcollisiontiming(bool timed);
            bool begintiming(TimingPass pass);
            void endtiming(TimingPass pass, bool timed);
        }
    }
}

#endif
