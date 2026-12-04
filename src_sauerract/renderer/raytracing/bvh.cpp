#define TINYBVH_NO_SIMD
#define NO_THREADED_BUILDS
#define NO_VOXEL_SUPPORT
#define TINYBVH_IMPLEMENTATION
#include "../../thirdparty/tinybvh/tiny_bvh.h"

#include "../../engine/engine.h"
#include "internal.h"

namespace renderer
{
    namespace raytracing
    {
        static void trianglebounds(uint index, tinybvh::bvhvec3 &minimum, tinybvh::bvhvec3 &maximum, void *data)
        {
            const Triangle &triangle = static_cast<const Triangle *>(data)[index];
            const vec &a = triangle.a, &b = triangle.b, &c = triangle.c;
            minimum = tinybvh::bvhvec3(min(a.x, min(b.x, c.x)), min(a.y, min(b.y, c.y)), min(a.z, min(b.z, c.z)));
            maximum = tinybvh::bvhvec3(max(a.x, max(b.x, c.x)), max(a.y, max(b.y, c.y)), max(a.z, max(b.z, c.z)));
        }

        static void exportnode(const tinybvh::BVH &tree, uint source, vector<Node> &nodes)
        {
            const tinybvh::BVH::BVHNode &node = tree.bvhNode[source];
            uint target = uint(nodes.length());
            nodes.add({ vec(node.aabbMin.x, node.aabbMin.y, node.aabbMin.z), node.leftFirst,
                        vec(node.aabbMax.x, node.aabbMax.y, node.aabbMax.z), node.triCount });
            if(node.isLeaf()) return;

            exportnode(tree, node.leftFirst, nodes);
            exportnode(tree, node.leftFirst + 1, nodes);
            // Preorder lets the shader skip the entire subtree or enter its first child.
            nodes[target].firstorescape = uint(nodes.length());
        }

        void buildbvh(Scene &scene)
        {
            tinybvh::BVH tree;
            tree.customUserdata = scene.triangles.getbuf();
            tree.Build(trianglebounds, uint(scene.triangles.length()));
            exportnode(tree, 0, scene.nodes);

            // Put triangles in leaf order using TinyBVH's permutation in place.
            uint *order = tree.primIdx;
            loopv(scene.triangles)
            {
                uint first = uint(i);
                if(order[first] == first) continue;
                Triangle saved = scene.triangles[first];
                uint current = first;
                while(order[current] != first)
                {
                    uint next = order[current];
                    scene.triangles[current] = scene.triangles[next];
                    order[current] = current;
                    current = next;
                }
                scene.triangles[current] = saved;
                order[current] = current;
            }
        }
    }
}
