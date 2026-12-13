#ifndef SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H
#define SAUERRACT_RENDERER_RAYTRACING_INTERNAL_H

#include "raytracing.h"

#include <atomic>
#include <vector>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>

namespace renderer
{
    namespace raytracing
    {
        enum Layout { BINARY, CWBVH, LAYOUT_COUNT };
        enum { RT_LAYOUT_PACKED = 2, RT_DEPTH_SHIFT = 2 };
        constexpr uint RT_PRIMITIVE_MASK = 0x0fffffffu;
        constexpr uint RT_CUTOUT = 1u << 28, RT_SKIP_FRONT = 1u << 29, RT_SKIP_BACK = 1u << 30, RT_FLAGS_KNOWN = 1u << 31;
        enum { RT_WORKLOADS = 5, RT_RAYS_PER_WORKLOAD = 8192, RT_VALIDATION_PROBES = 8 };
        enum { SCENE_HEADER_WORDS = 7 };

        struct Triangle
        {
            vec a;
            uint surface;
            vec b;
            uint surfacedata;
            vec c;
            uint owner;
        };

        struct GPUTriangle
        {
            vec a;
            uint surface;
            vec ab;
            uint surfacedata;
            vec ac;
            uint owner;
        };

        void appendgputriangles(std::vector<GPUTriangle> &target, const std::vector<Triangle> &source, bool legacy = false);

        struct Shading
        {
            uint normals[3];
            uint material;
            vec2 uv[3];
        };

        struct MaterialSource
        {
            uint surface;
            int mesh;
            std::string name;
        };

        struct SourceBatch
        {
            uint first, count, surface, surfacedata, material, alternate;
        };

        struct SourceMesh
        {
            std::vector<vertex> vertices;
            std::vector<uint> indices;
            std::vector<SourceBatch> batches;
            uint base = 0;
            bool flat = false, flippednormals = false;
            MaterialSource modelmaterial = {};
        };

        struct Ray
        {
            vec origin;
            float minimum;
            vec direction;
            float maximum;
            uint mask = 63u, exclude = ~0u;
            uint faces = 0, padding = 0;
        };

        struct Hit
        {
            float distance, u, v;
            uint primitive;
            uint instance = 1u, padding[3] = {};
        };

        struct LayoutData
        {
            std::vector<uint> words;
            uint nodes = 0;
            double conversionms = 0;
        };

        struct MeshData;

        // Row-major affine transforms. Keep the two directions together for shader reconstruction.
        struct Instance
        {
            float forward[12], inverse[12];
            uint id, mask;
            MeshData *mesh;
        };

        struct Scene
        {
            std::atomic<bool> cancelled{false}, done{false};
            std::vector<SourceMesh> source;
            std::vector<Triangle> triangles;
            std::vector<Shading> shading;
            std::vector<MaterialSource> materials;
            std::vector<Ray> rays;
            std::vector<Hit> reference;
            LayoutData layouts[LAYOUT_COUNT], benchmarkroot;
            std::vector<std::shared_ptr<MeshData>> benchmarkmeshes;
            std::vector<Instance> benchmarkinstances;
            uint generation = 0;
            int layout = BINARY, edgecomparisonlayout = -1;
            bool comparison = false, validate = false, comparematerials = false, canonical = false, deformable = false;
            double buildms = 0;
        };

        using ChunkKey = std::array<int, 4>;

        struct MeshData
        {
            Scene geometry;
            vec lo, hi;
            int posetime = 0;
            uint64_t visibilitysignature = 0;
            double quality = 0;
            uint owneroffset = 0, mask = 0;
        };

        struct Chunk
        {
            std::vector<uint64_t> arrays;
            std::shared_ptr<MeshData> mesh;
            uint id = 0, first = 0, count = 0;
            std::string modelname;
            vec origin = vec(0, 0, 0);
            vec lo = vec(0), hi = vec(0);
            uint revision = 0;
            float cosine = 1, sine = 0;
        };

        struct Update
        {
            std::map<ChunkKey, Chunk> chunks;
            std::map<uint, Chunk> staticmodels;
            std::shared_ptr<MeshData> staticworld;
            std::map<std::string, std::shared_ptr<MeshData>> models;
            std::map<uint, std::shared_ptr<MeshData>> poses;
            std::vector<Instance> instances;
            std::vector<MaterialSource> materials;
            std::vector<std::shared_ptr<MeshData>> dirty;
            std::map<MeshData *, std::shared_ptr<MeshData>> previous;
            uint generation = 0, geometryrevision = 0, surfacerevision = 0, modelrevision = 0, mapmodelrevision = 0;
            int layout = BINARY;
            bool reuseworld = false, reusemodels = false, missingmapmodels = false;
            double extractionms = 0, buildms = 0, refitms = 0;
            double staticupdatems = 0, staticbuildms = 0, staticrefitms = 0;
            uint rebuilds = 0, refits = 0;
            std::atomic<bool> cancelled{false}, done{false};
        };

        struct TopLevel
        {
            LayoutData data;
            std::vector<uint> ids, masks;
            std::vector<std::array<float, 6>> bounds;
            double quality = 0;
        };

        struct Storage
        {
            GLuint buffers[BUFFER_COUNT] = {};
            vec lo = vec(0), hi = vec(0);
            uint scenebase = 0;
            size_t bytes = 0, packedbytes = 0, staticbytes = 0, trianglebytes = 0;
            uint stackwords = 0;
        };

        void snapshotupdate(Update &update, const Update &published, SurfaceData surfacedata);
        void snapshotinstances(Update &update, bool create);
        uint worldchunkid(const ChunkKey &key);
        uint mapmodelmask(const extentity &e, const model &m);
        bool instancesneedbuild(const Update &update);
        bool trackingmodels();
        uint materialindex(std::vector<MaterialSource> &materials, uint surface, int mesh, const char *name = NULL);
        void extractmodel(Scene &scene, model &m, std::vector<MaterialSource> &materials);
        void buildmesh(MeshData &mesh, const MeshData *previous, Update &update, bool allowrefit = true);
        void buildstatic(Update &update, const MeshData *previous);
        double refitbinary(LayoutData &data, const std::vector<std::array<float, 6>> &bounds);
        bool buildtlas(LayoutData &data, const std::vector<std::array<float, 6>> &bounds);
        bool reflectionwideblases();
        bool instancetraversalactive();
        bool updatetlas(TopLevel &tree, const std::vector<Instance> &instances, bool &refit);
        Instance makeinstance(MeshData &mesh, uint id, uint mask, const vec &origin, float yaw, float pitch, float roll, const vec &scale);
        void clearinstances();
        void appendinstance(std::vector<uint> &records, const Instance &instance, uint nodes, uint triangles, uint shading);
        bool publishscene(const Update &update, const TopLevel &tree, Storage &target, size_t limit, size_t &uploaded, bool newroot);
        bool refreshintersectionflags();
        bool uploadintersectionflags(const Storage &storage);
        unsigned int traversalstackwords();
        size_t packedgeometrybytes();
        size_t staticgeometrybytes();
        size_t trianglebufferbytes();
        bool arenasupported();
        void releasearena();
        void profilepending(uint dirty);
        void resetupdateprofile();
        void profileupdates(const Update &scene, const Update *built, bool toplevel, bool refit, double tlasms, size_t uploaded, double uploadms);

        void snapshotworld(Scene &scene, SurfaceData surfacedata);
        void extractworld(Scene &scene);
        void extractmesh(Scene &scene);
        void buildbvh(Scene &scene);
        void packshading(LayoutData &data, const std::vector<Shading> &shading);
        void packintersectionflags(const LayoutData &data, uint *leaves);
        void buildcomparison(Scene &scene);
        void bind(const Storage &storage, int scenelocation);
        bool upload(const Scene &scene, int layout, Storage &target, double &elapsed, const GLuint *timestamps, bool legacy);
        void release(Storage &storage);
        void setsurfacematerials(const std::vector<MaterialSource> &sources);
        size_t stageintersectionflags(const std::vector<MaterialSource> &sources);
        void discardstagedintersectionflags(size_t count);
        void releasematerials();
        unsigned int materialgeneration();
        bool materialemissioncandidate(uint material);
        const Update *publishedgeometry();
        bool sceneuploadfailed();
        const std::vector<std::array<uint, 2>> &materialintersectionflags();
        bool preparereflectionmaterials(bool resident = false);
        unsigned int tracedmaterialcontentgeneration();
        uint64_t staticmaterialsignature(bool occlusiononly);
        bool animatedtracedmaterials();
        bool preparebindlessmaterials();
        bool preparecoveragematerials();
        unsigned int preparereflectionbatches();
        void bindmaterialstate(int time, int scale, int ignoreflags);
        void bindbindlessmaterials();
        void bindcoveragematerials();
        void bindreflectionmaterials();
        void bindreflectionbatch(int range, unsigned int batch);
        void releasereflectionmaterials();
        void resetreflections();
        void cleanupcandelabluenoise();
        bool queuereflectiontemporal(ReflectionSurface surface, bool debug);
        bool preparereflectiontemporal(ReflectionSurface surface, int w, int h, bool debug);
        void resetreflectiontemporal(ReflectionSurface surface = REFLECTION_SURFACES);
        void invalidatereflectiontemporal(ReflectionSurface surface = REFLECTION_SURFACES);
        unsigned int accumulatereflections(ReflectionSurface surface, unsigned int current, const matrix4 &projection, const vec2 &pixeloffset,
                                           int sampling, bool rough, int debug, bool timed, bool avatar);
        unsigned long long reflectiontemporalbytes(ReflectionSurface surface);
        void cleanupreflectiontemporal();
        unsigned int upscalereflections(unsigned int input, bool rough, int weight, bool timed, const matrix4 *avatarworld);
        unsigned int debugreflectioncomposition(unsigned int input, const vec2 &pixeloffset, const matrix4 *avatarworld);
        unsigned long long reflectionupscalebytes();
        void resetreflectionupscale();
        void resetreflectioncompositiondebug();
        void cleanupreflectionspatial();

        void startbenchmark(bool validate, bool materials = false, int edgecomparisonlayout = -1);
        void benchmarkready(Scene &scene);
        void pollbenchmark();
        void cancelbenchmark();
        bool requestbenchmark(std::vector<Ray> &rays, bool validate, bool materials, int edgecomparisonlayout);
        bool benchmarkbusy();
    }
}

#endif
