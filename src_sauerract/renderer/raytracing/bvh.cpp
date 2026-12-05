#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <immintrin.h>
#endif

#define TINYBVH_NO_SIMD
#define NO_VOXEL_SUPPORT
#define NO_DOUBLE_PRECISION_SUPPORT
#define TINYBVH_IMPLEMENTATION
#if __has_include("../../../tinybvh/tiny_bvh.h")
#include "../../../tinybvh/tiny_bvh.h"
#else
#include "../../thirdparty/tinybvh/tiny_bvh.h"
#endif

#include "../../engine/engine.h"
#include "internal.h"

#include <chrono>

namespace renderer
{
    namespace raytracing
    {
        using Clock = std::chrono::steady_clock;

        static double milliseconds(Clock::time_point start)
        {
            return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        }

        static tinybvh::bvhvec3 position(const vec &v)
        {
            return tinybvh::bvhvec3(v.x, v.y, v.z);
        }

        // Header: layout, node count, primitive-order offset, shading offset.
        // Nodes follow, then one parent link per node, primitive order, and optional hit shading data.
        static uint *pack(LayoutData &data, int layout, const void *nodes, uint count, uint stride, uint primitives,
                          const std::vector<Shading> &shading)
        {
            uint parents = 4 + count*stride, order = parents + count, attributes = order + primitives;
            data.nodes = count;
            data.words.resize(attributes + shading.size()*(sizeof(Shading)/sizeof(uint)));
            uint *words = data.words.data();
            words[0] = layout;
            words[1] = count;
            words[2] = order;
            words[3] = attributes;
            memcpy(words + 4, nodes, size_t(count)*stride*sizeof(uint));
            std::fill(words + parents, words + order, ~0u);
            if(!shading.empty()) memcpy(words + attributes, shading.data(), shading.size()*sizeof(Shading));
            return words + parents;
        }

        static void exportbinary(const tinybvh::BVH &tree, LayoutData &data, const std::vector<Shading> &shading)
        {
            static_assert(sizeof(tinybvh::BVH::BVHNode) == 8*sizeof(uint), "Unexpected TinyBVH binary node size");
            uint *parents = pack(data, BINARY, tree.bvhNode, tree.usedNodes, 8, tree.idxCount, shading);
            for(uint i = 0; i < tree.usedNodes; ++i)
            {
                if(i == 1 || tree.bvhNode[i].isLeaf()) continue;
                uint child = tree.bvhNode[i].leftFirst;
                parents[child] = (i << 3);
                parents[child + 1] = (i << 3) | 1;
            }
            memcpy(parents + tree.usedNodes, tree.primIdx, tree.idxCount*sizeof(uint));
            --data.nodes; // The binary layout reserves node 1 as padding.
        }

        static void exportwide(tinybvh::BVH &tree, LayoutData &data, const std::vector<Shading> &shading)
        {
            Clock::time_point start = Clock::now();
            tree.SplitLeafs(3);
            tree.Refit();
            tinybvh::MBVH<8> wide;
            wide.leafPrimLimit = 3;
            wide.ConvertFrom(tree);
            tinybvh::BVH8_CWBVH compressed;
            compressed.ConvertFrom(wide);
            uint count = compressed.usedBlocks/5, primitives = compressed.usedTriBlocks/3;
            uint *parents = pack(data, CWBVH, compressed.bvh8Data, count, 20, primitives, shading);
            for(uint i = 0; i < count; ++i)
            {
                const uint *node = data.words.data() + 4 + i*20;
                uint mask = node[3] >> 24, child = node[4];
                loopj(8) if(mask & (1u << j)) parents[child++] = (i << 3) | j;
            }
            // TinyBVH stores the original primitive ID in the third float4's w lane.
            // Keep only that permutation and fetch vertices from the shared triangle store.
            uint *order = parents + count;
            for(uint i = 0; i < primitives; ++i) memcpy(order + i, &compressed.bvh8Tris[i*3 + 2].w, sizeof(uint));
            data.conversionms = milliseconds(start);
        }

        static void validate(Scene &scene, const tinybvh::BVH &tree)
        {
            scene.reference.reserve(scene.rays.size());
            for(const Ray &ray : scene.rays)
            {
                if(scene.cancelled.load(std::memory_order_relaxed)) return;
                tinybvh::Ray reference(position(vec(ray.origin).add(vec(ray.direction).mul(ray.minimum))), position(ray.direction),
                                       ray.maximum - ray.minimum);
                tree.Intersect(reference);
                const auto &hit = reference.hit;
                const bool found = hit.t < ray.maximum - ray.minimum;
                scene.reference.push_back({ found ? hit.t + ray.minimum : ray.maximum, hit.u, hit.v, found ? hit.prim : ~0u });
            }
        }

        void buildbvh(Scene &scene)
        {
            std::vector<tinybvh::bvhvec4> vertices;
            vertices.reserve(3*scene.triangles.size());
            for(const Triangle &triangle : scene.triangles)
            {
                vertices.emplace_back(position(triangle.a), 0);
                vertices.emplace_back(position(triangle.b), 0);
                vertices.emplace_back(position(triangle.c), 0);
            }
            if(scene.cancelled.load(std::memory_order_relaxed)) return;
            tinybvh::BVH tree;
            // The scalar binned SAH builder distributes large subtrees through the TinyBVH build pool.
            Clock::time_point start = Clock::now();
            tree.Build(vertices.data(), uint(scene.triangles.size()));
            scene.buildms = milliseconds(start);
            if(scene.cancelled.load(std::memory_order_relaxed)) return;
            if(scene.comparison)
            {
                for(uint i = 0; i < RT_RAYS_PER_WORKLOAD; ++i)
                {
                    const Triangle &triangle = scene.triangles[(uint64_t(i)*2654435761u) % scene.triangles.size()];
                    vec normal;
                    normal.cross(vec(triangle.b).sub(triangle.a), vec(triangle.c).sub(triangle.a)).normalize();
                    vec center = vec(triangle.a).add(triangle.b).add(triangle.c).mul(1.0f/3.0f);
                    Ray &reflection = scene.rays[RT_RAYS_PER_WORKLOAD + i], &collision = scene.rays[3*RT_RAYS_PER_WORKLOAD + i];
                    reflection.origin = vec(center).add(vec(normal).mul(0.01f));
                    float angle = reflection.direction.dot(normal);
                    if(angle < 0) reflection.direction.sub(vec(normal).mul(2*angle));
                    collision.origin = vec(center).add(vec(normal).mul(0.25f + float(i%16)*0.25f));
                    if(i%2 == 0) collision.direction = vec(normal).neg();
                }
                if(scene.validate) validate(scene, tree);
            }
            if(scene.cancelled.load(std::memory_order_relaxed)) return;

            if(scene.comparison || scene.layout == BINARY)
            {
                start = Clock::now();
                exportbinary(tree, scene.layouts[BINARY], scene.shading);
                scene.layouts[BINARY].conversionms = milliseconds(start);
            }
            if(!scene.cancelled.load(std::memory_order_relaxed) && (scene.comparison || scene.layout == CWBVH))
                exportwide(tree, scene.layouts[CWBVH], scene.shading);
            std::vector<Shading>().swap(scene.shading);
        }
    }
}
