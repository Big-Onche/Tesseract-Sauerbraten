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

#include <algorithm>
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

        void packshading(LayoutData &data, const std::vector<Shading> &shading)
        {
            static_assert(sizeof(vec2) == 2*sizeof(uint), "Ray tracing texture coordinates must be two words");
            uint attributes = data.words[3], firstmodel = uint(shading.size());
            for(uint i = 0; i < shading.size(); ++i)
            {
                if((shading[i].material & 3u) != 3u) continue;
                firstmodel = i;
                break;
            }
            data.words.resize(attributes + (shading.empty() ? 0 : 2 + 4*shading.size() + 6*(shading.size() - firstmodel)));
            if(shading.empty()) return;
            uint *words = data.words.data();
            uint *frames = words + attributes + 2, *uvs = frames + 4*shading.size();
            words[attributes] = uint(shading.size());
            words[attributes + 1] = firstmodel;
            for(uint i = 0; i < shading.size(); ++i)
            {
                memcpy(frames + 4*i, shading[i].normals, sizeof(shading[i].normals));
                frames[4*i + 3] = shading[i].material;
                if(i >= firstmodel) memcpy(uvs + 6*(i - firstmodel), shading[i].uv, sizeof(shading[i].uv));
            }
        }

        static uint children(const uint *node, bool wide, uint &first)
        {
            first = node[wide ? 4 : 3];
            return wide ? node[3] >> 24 : (node[7] ? 0u : 3u);
        }

        static uint hierarchydepth(const uint *nodes, uint count, bool wide)
        {
            std::vector<uint> depths(count);
            uint depth = 0;
            for(uint i = 0; i < count; ++i)
            {
                if(!wide && i == 1) continue;
                uint child, mask = children(nodes + i*(wide ? 20 : 8), wide, child);
                depth = max(depth, depths[i]);
                loopj(8) if(mask & (1u << j)) depths[child++] = depths[i] + 1;
            }
            return depth;
        }

        // Header: layout and maximum depth, node count, leaf-data offset, attribute offset.
        // Leaf data is a primitive permutation for binary trees and a TinyBVH triangle stream for CWBVH.
        static uint *pack(LayoutData &data, int layout, const void *nodes, uint count, uint stride, uint leafwords,
                          const std::vector<Shading> &shading)
        {
            uint order = 4 + count*stride, attributes = order + leafwords;
            data.nodes = count;
            data.words.resize(attributes);
            uint *words = data.words.data();
            words[1] = count;
            words[2] = order;
            words[3] = attributes;
            memcpy(words + 4, nodes, size_t(count)*stride*sizeof(uint));
            words[0] = uint(layout) | (hierarchydepth(words + 4, count, layout == CWBVH) << RT_DEPTH_SHIFT);
            if(!shading.empty() && shading.size() - 1 <= RT_PRIMITIVE_MASK) words[0] |= RT_LAYOUT_PACKED;
            packshading(data, shading);
            return data.words.data() + order;
        }

        // Encode into a copy of the leaf stream. CPU refits and comparisons retain TinyBVH's original indices.
        void packintersectionflags(const LayoutData &data, uint *leaves)
        {
            const auto &words = data.words;
            if(!(words[0] & RT_LAYOUT_PACKED)) return;
            const auto &flags = materialintersectionflags();
            const uint stride = (words[0] & CWBVH) ? 12 : 1;
            const uint *frames = words.data() + words[3] + 2;
            const size_t count = words[3] - words[2];
            for(size_t word = stride - 1; word < count; word += stride)
            {
                const uint metadata = frames[4*size_t(leaves[word]) + 3], index = metadata >> 3;
                if(index < flags.size()) leaves[word] |= flags[index][(metadata >> 2) & 1u];
            }
        }

        static void exportbinary(const tinybvh::BVH &tree, LayoutData &data, const std::vector<Shading> &shading)
        {
            static_assert(sizeof(tinybvh::BVH::BVHNode) == 8*sizeof(uint), "Unexpected TinyBVH binary node size");
            uint *order = pack(data, BINARY, tree.bvhNode, tree.usedNodes, 8, tree.idxCount, shading);
            memcpy(order, tree.primIdx, tree.idxCount*sizeof(uint));
            --data.nodes; // The binary layout reserves node 1 as padding.
        }

        static void exportwide(tinybvh::BVH &tree, LayoutData &data, const std::vector<Shading> &shading)
        {
            static_assert(sizeof(tinybvh::bvhvec4) == 4*sizeof(uint), "Unexpected TinyBVH CWBVH block size");
            #ifdef CWBVH_COMPRESSED_TRIS
                #error CWBVH traversal expects TinyBVH's default three-block triangle format
            #endif
            Clock::time_point start = Clock::now();
            tree.SplitLeafs(3);
            tree.Refit();
            tinybvh::MBVH<8> wide;
            wide.leafPrimLimit = 3;
            wide.ConvertFrom(tree);
            tinybvh::BVH8_CWBVH compressed;
            compressed.ConvertFrom(wide);
            const uint count = compressed.usedBlocks/5, triwords = 4*compressed.usedTriBlocks;
            uint *triangles = pack(data, CWBVH, compressed.bvh8Data, count, 20, triwords, shading);
            memcpy(triangles, compressed.bvh8Tris, size_t(triwords)*sizeof(uint));
            data.conversionms = milliseconds(start);
        }

        static void validate(Scene &scene, const tinybvh::BVH &tree)
        {
            scene.reference.reserve(scene.rays.size());
            for(const Ray &ray : scene.rays)
            {
                if(scene.cancelled.load(std::memory_order_relaxed)) return;
                if(!(ray.mask & WORLD) || ray.exclude == 1u)
                {
                    scene.reference.push_back({ ray.maximum, 0, 0, ~0u, ~0u });
                    continue;
                }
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
                    Ray &visibility = scene.rays[4*RT_RAYS_PER_WORKLOAD + i];
                    if(i%8 == 1) visibility.mask = STATIC_MODEL;
                    if(i%8 == 2) visibility.exclude = 1u;
                }
                if(scene.comparematerials)
                {
                    std::vector<uint> candidates;
                    for(uint i = 0; i < scene.shading.size(); ++i)
                        if(scene.shading[i].material & 4u || (scene.shading[i].material & 3u) == 3u) candidates.push_back(i);
                    if(!candidates.empty()) loopi(RT_RAYS_PER_WORKLOAD)
                    {
                        const Triangle &triangle = scene.triangles[candidates[(uint64_t(i)*2654435761u) % candidates.size()]];
                        const vec ab = vec(triangle.b).sub(triangle.a), ac = vec(triangle.c).sub(triangle.a);
                        vec normal = vec().cross(ab, ac).normalize();
                        const float u = (float(i%31) + 1)/64.0f, v = (float((i/31)%31) + 1)/64.0f;
                        const vec spot = vec(triangle.a).add(vec(ab).mul(u)).add(vec(ac).mul(v));
                        scene.rays[2*RT_RAYS_PER_WORKLOAD + i] = { vec(spot).add(vec(normal).mul(0.05f)), 0.001f, normal.neg(), 1.0f };
                    }
                }
                if(scene.validate && !scene.comparematerials) validate(scene, tree);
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
        bool buildtlas(LayoutData &data, const std::vector<std::array<float, 6>> &bounds)
        {
            data = {};
            if(bounds.empty()) return false;
            std::vector<tinybvh::BLASInstance> instances(bounds.size());
            for(size_t i = 0; i < bounds.size(); ++i)
            {
                const auto &box = bounds[i];
                instances[i].aabbMin = tinybvh::bvhvec3(box[0], box[1], box[2]);
                instances[i].aabbMax = tinybvh::bvhvec3(box[3], box[4], box[5]);
            }
            tinybvh::BVH tree;
            // TinyBVH accepts pretransformed instance bounds when no BLAS pointer table is supplied.
            tree.Build(instances.data(), uint(instances.size()), static_cast<tinybvh::BVH **>(NULL), 0);
            exportbinary(tree, data, {});
            return true;
        }
        void buildcomparison(Scene &scene)
        {
            Shading probeshading = {};
            if(scene.comparematerials)
            {
                const auto &words = scene.layouts[BINARY].words;
                const uint *frames = words.data() + words[3] + 2;
                probeshading.material = frames[3];
                for(size_t i = 0; i < scene.triangles.size(); ++i)
                {
                    if((frames[4*i + 3] & 3u) != 3u) continue;
                    probeshading.material = frames[4*i + 3];
                    break;
                }
                for(uint &normal : probeshading.normals) normal = 0x00ff8080u;
                probeshading.uv[0] = vec2(0, 0);
                probeshading.uv[1] = vec2(1, 0);
                probeshading.uv[2] = vec2(0, 1);
            }
            const auto makeprobe = [&](float offset)
            {
                auto mesh = std::make_shared<MeshData>();
                Scene &geometry = mesh->geometry;
                geometry.triangles.push_back({ vec(0, 0, offset), 0, vec(4, 0, offset), 0, vec(0, 4, offset), 0 });
                mesh->lo = vec(0, 0, offset);
                mesh->hi = vec(4, 4, offset);
                tinybvh::bvhvec4 vertices[] =
                {
                    tinybvh::bvhvec4(0, 0, offset, 0), tinybvh::bvhvec4(4, 0, offset, 0), tinybvh::bvhvec4(0, 4, offset, 0)
                };
                tinybvh::BVH tree;
                tree.Build(vertices, 1);
                if(scene.comparematerials) geometry.shading.push_back(probeshading);
                exportbinary(tree, geometry.layouts[BINARY], geometry.shading);
                exportwide(tree, geometry.layouts[CWBVH], geometry.shading);
                geometry.shading.clear();
                scene.benchmarkmeshes.push_back(mesh);
                return mesh.get();
            };
            MeshData &mesh = *makeprobe(0);

            const float distant = -128.0f;
            const vec one(1, 1, 1), origin(distant, distant, 0);
            auto &instances = scene.benchmarkinstances;
            instances.push_back(makeinstance(mesh, 2, DYNAMIC, origin, 31, 27, -13, vec(2, 0.75f, 3)));
            instances.push_back(makeinstance(mesh, 3, CHARACTER, vec(origin).add(vec(0, 64, 0)), 19, -35, 7, vec(-1, 2, 0.5f)));

            instances.push_back(makeinstance(mesh, 4, BOUNCER, vec(origin).add(vec(0, 96, 0)), 0, 0, 0, one));

            TopLevel top;
            bool refit;
            updatetlas(top, instances, refit);
            instances.front().forward[11] += 16;
            for(int i = 0; i < 3; ++i) instances.front().inverse[4*i + 3] -= 16*instances.front().inverse[4*i + 2];
            // Replace one BLAS while the other two instances continue to share the original.
            instances.back().mesh = makeprobe(6);
            updatetlas(top, instances, refit);
            scene.benchmarkroot = std::move(top.data);

            // Analytical interior hits cover scale, rotation, reflection, masks, self-exclusion and the old location.
            for(uint i = 0; i < RT_VALIDATION_PROBES; ++i)
            {
                const Instance &instance = instances[i >= 6 ? 2 : (i == 1 ? 1 : 0)];
                const float *f = instance.forward;
                vec a(f[3], f[7], f[11]), ab(f[0]*4, f[4]*4, f[8]*4), ac(f[1]*4, f[5]*4, f[9]*4);
                vec n;
                n.cross(ab, ac).normalize();
                vec spot = vec(a).add(ab.mul(0.25f)).add(ac.mul(0.25f));
                if(i == 4) spot.z -= 16;
                if(i == 6) spot.z += 6;
                const uint index = 2*RT_RAYS_PER_WORKLOAD + i;
                Ray &ray = scene.rays[index];
                ray = { vec(spot).add(vec(n).mul(3)), 0.01f, vec(n).neg(), i >= 4 ? 4.0f : 8.0f };
                ray.faces = 3u;
                ray.mask = i == 2 ? WORLD : instance.mask;
                ray.exclude = i == 3 ? instance.id : ~0u;
                if(i == 5) ray.minimum = 3.5f;
                if(scene.validate && !scene.comparematerials)
                    scene.reference[index] = i < 2 || i == 6 ? Hit{ 3, 0.25f, 0.25f, 0, instance.id } : Hit{ ray.maximum, 0, 0, ~0u, ~0u };
            }
        }
    }
}
