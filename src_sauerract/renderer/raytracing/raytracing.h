#ifndef SAUERRACT_RENDERER_RAYTRACING_H
#define SAUERRACT_RENDERER_RAYTRACING_H

struct vec;
struct vec2;
struct matrix4;
struct model;

namespace renderer
{
    namespace raytracing
    {
        enum
        {
            NODE_BINDING = 8, TRIANGLE_BINDING, BINDING_COUNT,
            BUFFER_COUNT = 2,
            MATERIAL_BINDING = BINDING_COUNT, MATERIAL_BINDING_COUNT,
            MATERIAL_TEXTURE_UNITS = 16,
            REFLECTION_HANDLE_BINDING = MATERIAL_BINDING_COUNT + 1
        };

        enum Consumer
        {
            PARTICLE_COLLISIONS = 1 << 0,
            SURFACE_QUERIES = 1 << 1,
            SURFACE_DEBUG = 1 << 2,
            REFLECTIONS = 1 << 3,
            LIGHT_VISIBILITY = 1 << 4,
            DIFFUSE_GI = 1 << 5,
            SKY_BAKE = 1 << 6,
            PROBE_BAKE = 1 << 7
        };

        enum Visibility
        {
            WORLD = 1u << 0, STATIC_MODEL = 1u << 1, DYNAMIC = 1u << 2, CHARACTER = 1u << 3,
            RAGDOLL = 1u << 4, BOUNCER = 1u << 5, PARTICLE_VISIBLE = WORLD | STATIC_MODEL
        };

        void begininstances();
        void endinstances();
        void trackmodel(const void *key, model &m, const vec &origin, float yaw, float pitch, float roll, const vec &scale,
                        unsigned int mask, bool shadowonly = false);

        void trackmodel(const void *key, const char *name, const vec &origin, float yaw, float pitch, float roll, float scale, unsigned int mask);
        bool beginpose(const void *key, const model &m, bool mapmodel);
        bool capturingpose();
        void beginposemesh(model &m, const void *skin, int vertices, int triangles);
        void posevertex(const vec &position, const vec &normal, const vec2 &uv);
        void posetriangle(unsigned int a, unsigned int b, unsigned int c);
        void endpose();
        bool beginragdoll(const void *key);
        void ragdollvertex(const vec &position);

        using SurfaceData = unsigned int (*)(unsigned int surface);

        bool supported();
        void require(Consumer consumer, bool enabled);
        void setsurfacedata(SurfaceData read);
        void instanceschanged();
        void modelschanged();
        void worldready(bool authoredchanged);
        void mapchanged();
        void update();
        void cleanup();

        // Call prepare before binding or dispatching a world query.
        bool prepare();
        bool ready();
        bool scenepending();
        unsigned int generation();
        unsigned long long bytes();
        // The caller supplies the compute program and manages bindings and synchronization.
        void bindscene(int scenelocation = -1);
        void scenebounds(vec &lo, vec &hi);
        // World-space bounds and identity of the instances in the published GPU scene.
        using ResidentInstanceVisitor = void (*)(unsigned int id, unsigned int mask, unsigned long long signature, const float *bounds,
                                                 const float *transform, void *context);
        void visitresidentinstances(ResidentInstanceVisitor visit, void *context);
        unsigned int staticgeneration();
        using StaticCasterVisitor = void (*)(unsigned int id, unsigned int mask, unsigned int revision,
                                             const vec &lo, const vec &hi, void *context);
        void visitstaticcasters(StaticCasterVisitor visit, void *context);
        void dispatchindirect(unsigned int offset = 0, int scenelocation = -1);

        enum MaterialTextures { ALL_MATERIAL_TEXTURES, REFLECTION_MATERIAL_TEXTURES };
        // Call once before dispatching a material query. A zero return means the scene is unavailable.
        // Each batch covers disjoint primitives. Reduce closest distances or OR visibility across batches.
        // Bind the query program first. Binding a batch modifies units 0-15, including their sampler objects.
        unsigned int preparematerials(MaterialTextures textures = ALL_MATERIAL_TEXTURES);
        void bindmaterialbatch(unsigned int program, unsigned int batch);
        void forgetmaterialtexture(unsigned int texture);
        // Coverage-only table shared with reflections. A negative count signals an unavailable table.
        int preparevisibilitycoverage();
        void bindvisibilitycoverage(unsigned int program, unsigned int firstunit);
        unsigned long long materialbytes();
        bool debugview();
        const char *profilesummary();
        bool reflectionsupported();
        bool reflectionsneedscene();
        bool opaquereflectionsneedcsm();
        enum ReflectionSurface { REFLECTION_OPAQUE, REFLECTION_WATER, REFLECTION_GLASS, REFLECTION_SURFACES };
        constexpr unsigned int reflectionreceiverunit = 22;
        bool preparereflections(ReflectionSurface surface = REFLECTION_OPAQUE);
        bool transparentreflectionenabled(ReflectionSurface surface);
        void skiptransparentreflection(ReflectionSurface surface);
        bool tracereflections(ReflectionSurface surface = REFLECTION_OPAQUE, unsigned int receiver = 0);
        unsigned int reflectiontexture(ReflectionSurface surface = REFLECTION_OPAQUE);
        unsigned int reflectionmetadata(ReflectionSurface surface);
        bool reflectionreceiverupscaled(ReflectionSurface surface);
        void bindreflectionreceiverparams();
        unsigned long long transparentreflectionbytes();
        bool reflectionspending();
        void invalidatereflectionhistory();
        bool reflectiondebugview();
        const char *reflectionprofile();
        const char *reflectionresolutionprofile(ReflectionSurface surface = REFLECTION_OPAQUE, bool details = false);
        const char *reflectionworkprofile();
        const char *reflectionmaterialprofile();
        void resetreflections();
        void cleanupreflections();
        void cleanupdebug();
        unsigned int candelabluenoisetexture();
        void cleanupcandelabluenoise();
        bool queuereflectiontemporal(ReflectionSurface surface, bool debug);
        bool preparereflectiontemporal(ReflectionSurface surface, int w, int h, bool debug);
        void resetreflectiontemporal(ReflectionSurface surface = REFLECTION_SURFACES);
        void invalidatereflectiontemporal(ReflectionSurface surface = REFLECTION_SURFACES);
        unsigned int accumulatereflections(ReflectionSurface surface, unsigned int current, const matrix4 &projection, const vec2 &pixeloffset,
                                           int sampling, bool rough, int debug, bool timed);
        unsigned long long reflectiontemporalbytes(ReflectionSurface surface);
        void cleanupreflectiontemporal();
    }
}

#endif
