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

        void extractmesh(Scene &scene)
        {
            extractworld(scene);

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
                    triangles.push_back(scene.triangles[i]);
                    shading.push_back(scene.shading[i]);
                }
                triangles.swap(scene.triangles);
                shading.swap(scene.shading);
            }
        }

        void buildmesh(MeshData &mesh, const MeshData *previous, Update &update, bool allowrefit)
        {
            const auto start = Clock::now();
            Scene &scene = mesh.geometry;
            if(!scene.source.empty()) extractmesh(scene);
            if(scene.triangles.empty()) return;
            mesh.lo = mesh.hi = scene.triangles.front().a;
            // A new pose publication can contain exactly the same shadow geometry.
            uint64_t signature = 14695981039346656037ull;
            const auto appendword = [&](uint word)
            {
                signature = (signature ^ word)*1099511628211ull;
            };
            const auto appendcoordinate = [&](float coordinate)
            {
                uint bits = 0;
                if(coordinate != 0.0f) memcpy(&bits, &coordinate, sizeof(bits));
                appendword(bits);
            };
            for(const Triangle &t : scene.triangles)
            {
                mesh.lo.min(t.a).min(t.b).min(t.c);
                mesh.hi.max(t.a).max(t.b).max(t.c);
            }
            // Static world changes already have chunk revisions. Only resident instance meshes need a signature.
            if(!(mesh.mask & (WORLD | STATIC_MODEL)))
            {
                for(const Triangle &t : scene.triangles)
                {
                    for(const vec *point : { &t.a, &t.b, &t.c })
                        for(float coordinate : point->v) appendcoordinate(coordinate);
                    appendword(t.surface);
                    appendword(t.surfacedata);
                }
                for(const Shading &shading : scene.shading)
                {
                    appendword(shading.material);
                    for(const vec2 &uv : shading.uv)
                    {
                        appendcoordinate(uv.x);
                        appendcoordinate(uv.y);
                    }
                }
                mesh.visibilitysignature = signature;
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
                if(allowrefit && previous && previous->quality > 0 && old.size() == scene.triangles.size())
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

        static Shading unpackshading(const LayoutData &layout, uint index)
        {
            const uint *header = layout.words.data() + layout.words[3];
            const uint *frame = header + 2 + 4*index;
            Shading shading = { { frame[0], frame[1], frame[2] }, frame[3], {} };
            if((shading.material & 3u) == 3u)
                memcpy(shading.uv, header + 2 + 4*header[0] + 6*(index - header[1]), sizeof(shading.uv));
            return shading;
        }

        void buildstatic(Update &update, const MeshData *previous)
        {
            const auto start = Clock::now();
            MeshData &world = *update.staticworld;
            Scene &scene = world.geometry;
            const LayoutData *old = previous ? &previous->geometry.layouts[scene.layout] : nullptr;
            if(previous)
            {
                scene.triangles.reserve(previous->geometry.triangles.size());
                scene.shading.reserve(previous->geometry.triangles.size());
            }
            std::vector<uint> owners;
            const auto append = [&](Chunk &part, uint mask)
            {
                if(update.cancelled.load(std::memory_order_relaxed)) return;
                const uint first = uint(scene.triangles.size()), owner = uint(owners.size()/5);
                if(part.mesh)
                {
                    Scene &fragment = part.mesh->geometry;
                    extractmesh(fragment);
                    part.lo = vec(FLT_MAX);
                    part.hi = vec(-FLT_MAX);
                    part.revision = update.generation;
                    for(Triangle &t : fragment.triangles)
                    {
                        if(mask == STATIC_MODEL)
                        {
                            t.a.rotate_around_z(part.cosine, part.sine).add(part.origin);
                            t.b.rotate_around_z(part.cosine, part.sine).add(part.origin);
                            t.c.rotate_around_z(part.cosine, part.sine).add(part.origin);
                        }
                        part.lo.min(t.a).min(t.b).min(t.c);
                        part.hi.max(t.a).max(t.b).max(t.c);
                        t.owner = owner;
                        scene.triangles.push_back(t);
                    }
                    scene.shading.insert(scene.shading.end(), fragment.shading.begin(), fragment.shading.end());
                    part.mesh.reset();
                }
                else if(part.count)
                {
                    for(uint i = part.first; i < part.first + part.count; ++i)
                    {
                        Triangle t = previous->geometry.triangles[i];
                        t.owner = owner;
                        scene.triangles.push_back(t);
                        scene.shading.push_back(unpackshading(*old, i));
                    }
                }
                part.first = first;
                part.count = uint(scene.triangles.size()) - first;
                if(part.count)
                {
                    // Recover the original instance and local primitive ID from the winning triangle index.
                    world.mask |= mask;
                    owners.insert(owners.end(), { first, part.id, mask, 0u, 0u });
                    memcpy(owners.data() + owners.size() - 2, &part.cosine, sizeof(float));
                    memcpy(owners.data() + owners.size() - 1, &part.sine, sizeof(float));
                }
            };
            for(auto &entry : update.chunks) append(entry.second, WORLD);
            for(auto &entry : update.staticmodels) append(entry.second, STATIC_MODEL);
            if(update.cancelled.load(std::memory_order_relaxed)) return;
            if(scene.triangles.empty())
            {
                update.staticupdatems = milliseconds(start);
                return;
            }

            // Refit only when the primitive ranges still refer to the same groups.
            bool compatible = old && previous->owneroffset && owners.size() == old->words.size() - previous->owneroffset;
            if(compatible)
            {
                for(size_t i = 0; i < owners.size(); i += 5)
                {
                    const uint *prior = old->words.data() + previous->owneroffset + i;
                    if(owners[i] != prior[0] || owners[i + 1] != prior[1] || owners[i + 2] != prior[2])
                    {
                        compatible = false;
                        break;
                    }
                }
            }
            // Establish a reference SAH cost for later binary refits, including the first build.
            scene.deformable = scene.layout == BINARY;
            const double lastbuild = update.buildms, lastrefit = update.refitms;
            buildmesh(world, previous, update, compatible);
            auto &words = scene.layouts[scene.layout].words;
            world.owneroffset = uint(words.size());
            words.insert(words.end(), owners.begin(), owners.end());
            update.staticbuildms = update.buildms - lastbuild;
            update.staticrefitms = update.refitms - lastrefit;
            update.staticupdatems = milliseconds(start);
        }
    }
}
