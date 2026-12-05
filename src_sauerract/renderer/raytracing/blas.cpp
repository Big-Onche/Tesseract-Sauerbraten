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

        void buildmesh(MeshData &mesh, const MeshData *previous, Update &update)
        {
            const auto start = Clock::now();
            Scene &scene = mesh.geometry;
            extractworld(scene);
            if(scene.triangles.empty()) return;

            // Texture batches can change primitive order. Canonicalize authored triangles by position
            // so painting a surface can reuse the hierarchy even when the renderer reorders its indices.
            if(scene.canonical)
            {
                std::vector<uint> order(scene.triangles.size());
                for(uint i = 0; i < order.size(); ++i) order[i] = i;
                const auto key = [](const Triangle &t)
                {
                    return std::tie(t.a.x, t.a.y, t.a.z, t.b.x, t.b.y, t.b.z, t.c.x, t.c.y, t.c.z);
                };
                std::stable_sort(order.begin(), order.end(), [&](uint a, uint b) { return key(scene.triangles[a]) < key(scene.triangles[b]); });
                std::vector<Triangle> triangles;
                std::vector<Shading> shading;
                triangles.reserve(order.size());
                shading.reserve(order.size());
                for(uint i : order)
                {
                    Triangle triangle = scene.triangles[i];
                    triangle.primitive = uint(triangles.size());
                    triangles.push_back(triangle);
                    shading.push_back(scene.shading[i]);
                }
                triangles.swap(scene.triangles);
                shading.swap(scene.shading);
            }
            mesh.lo = mesh.hi = scene.triangles.front().a;
            for(const Triangle &t : scene.triangles)
            {
                mesh.lo.min(t.a).min(t.b).min(t.c);
                mesh.hi.max(t.a).max(t.b).max(t.c);
            }
            update.extractionms += milliseconds(start);

            const auto &old = previous ? previous->geometry.triangles : scene.triangles;
            const auto sameposition = [](const Triangle &a, const Triangle &b) { return a.a == b.a && a.b == b.b && a.c == b.c; };
            if(previous && old.size() == scene.triangles.size() && std::equal(old.begin(), old.end(), scene.triangles.begin(), sameposition))
            {
                LayoutData &data = scene.layouts[scene.layout];
                data = previous->geometry.layouts[scene.layout];
                packshading(data, scene.shading);
                mesh.quality = previous->quality;
                std::vector<Shading>().swap(scene.shading);
                return;
            }
            const auto buildstart = Clock::now();
            LayoutData &data = scene.layouts[scene.layout];
            std::vector<std::array<float, 6>> bounds;
            if(scene.deformable && scene.layout == BINARY)
            {
                bounds.reserve(scene.triangles.size());
                for(const Triangle &t : scene.triangles)
                {
                    vec lo = vec(t.a).min(t.b).min(t.c), hi = vec(t.a).max(t.b).max(t.c);
                    bounds.push_back({ lo.x, lo.y, lo.z, hi.x, hi.y, hi.z });
                }
                if(previous && previous->quality > 0 && old.size() == scene.triangles.size())
                {
                    data = previous->geometry.layouts[BINARY];
                    double cost = refitbinary(data, bounds);
                    update.refitms += milliseconds(buildstart);
                    if(cost <= previous->quality*1.5)
                    {
                        mesh.quality = previous->quality;
                        packshading(data, scene.shading);
                        std::vector<Shading>().swap(scene.shading);
                        ++update.refits;
                        return;
                    }
                }
            }
            buildbvh(scene);
            if(!bounds.empty()) mesh.quality = refitbinary(data, bounds);
            update.buildms += milliseconds(buildstart);
            ++update.rebuilds;
        }

    }
}
