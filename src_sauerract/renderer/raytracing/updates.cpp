#include "../../engine/engine.h"
#include "internal.h"

#include <algorithm>
#include <iterator>

namespace renderer
{
    namespace raytracing
    {
        struct Range
        {
            size_t offset = 0, bytes = 0;
        };

        struct Arena
        {
            size_t capacity = 0, end = 0;
            std::map<size_t, size_t> free;
        };

        struct Allocation
        {
            Range nodes, shading, triangles;
        };

        struct Retired
        {
            GLsync fence;
            std::vector<Range> ranges[2];
        };

        static Arena arenas[2];
        static std::map<MeshData *, Allocation> allocations;
        static Range toplevel, descriptors;
        static std::vector<Retired> retired;
        static PFNGLFENCESYNCPROC fencesync;
        static PFNGLCLIENTWAITSYNCPROC pollsync;
        static PFNGLDELETESYNCPROC deletesync;
        static bool capacityfailed;

        bool arenasupported()
        {
            if(!fencesync)
            {
                fencesync = reinterpret_cast<PFNGLFENCESYNCPROC>(SDL_GL_GetProcAddress("glFenceSync"));
                pollsync = reinterpret_cast<PFNGLCLIENTWAITSYNCPROC>(SDL_GL_GetProcAddress("glClientWaitSync"));
                deletesync = reinterpret_cast<PFNGLDELETESYNCPROC>(SDL_GL_GetProcAddress("glDeleteSync"));
            }
            return fencesync && pollsync && deletesync && glBufferSubData_ && glCopyBufferSubData_;
        }

        static void recycle(Arena &arena, Range range)
        {
            if(!range.bytes) return;
            auto next = arena.free.lower_bound(range.offset);
            if(next != arena.free.begin())
            {
                auto previous = std::prev(next);
                if(previous->first + previous->second == range.offset)
                {
                    range.offset = previous->first;
                    range.bytes += previous->second;
                    arena.free.erase(previous);
                }
            }
            if(next != arena.free.end() && range.offset + range.bytes == next->first)
            {
                range.bytes += next->second;
                arena.free.erase(next);
            }
            if(range.offset + range.bytes == arena.end) arena.end = range.offset;
            else arena.free.emplace(range.offset, range.bytes);
        }

        static void collect()
        {
            for(auto i = retired.begin(); i != retired.end();)
            {
                GLenum status = i->fence ? pollsync(i->fence, 0, 0) : GL_WAIT_FAILED;
                if(status != GL_ALREADY_SIGNALED && status != GL_CONDITION_SATISFIED)
                {
                    ++i;
                    continue;
                }
                deletesync(i->fence);
                for(int arena = 0; arena < 2; ++arena)
                    for(Range range : i->ranges[arena]) recycle(arenas[arena], range);
                i = retired.erase(i);
            }
        }

        static bool reserve(Arena &arena, GLuint &buffer, size_t required, size_t limit)
        {
            if(required <= arena.capacity) return true;
            if(required > limit)
            {
                capacityfailed = true;
                return false;
            }
            size_t capacity = min(limit, max(required, max(size_t(65536), arena.capacity + arena.capacity/2)));
            GLuint replacement = 0;
            glGenBuffers_(1, &replacement);
            glBindBuffer_(GL_COPY_WRITE_BUFFER, replacement);
            glBufferData_(GL_COPY_WRITE_BUFFER, GLsizeiptr(capacity), NULL, GL_DYNAMIC_DRAW);
            if(buffer)
            {
                glBindBuffer_(GL_COPY_READ_BUFFER, buffer);
                glCopyBufferSubData_(GL_COPY_READ_BUFFER, GL_COPY_WRITE_BUFFER, 0, 0, GLsizeiptr(arena.capacity));
            }
            if(glGetError() != GL_NO_ERROR)
            {
                glDeleteBuffers_(1, &replacement);
                return false;
            }
            if(buffer) glDeleteBuffers_(1, &buffer);
            buffer = replacement;
            arena.capacity = capacity;
            return true;
        }

        static bool write(Storage &storage, int index, Range &range, const void *data, size_t bytes, size_t limit, size_t &uploaded)
        {
            if(!bytes) return true;
            Arena &arena = arenas[index];
            auto slot = arena.free.begin();
            while(slot != arena.free.end() && slot->second < bytes) ++slot;
            if(slot == arena.free.end())
            {
                if(!reserve(arena, storage.buffers[index], arena.end + bytes, limit)) return false;
                range = { arena.end, bytes };
                arena.end += bytes;
            }
            else
            {
                range = { slot->first, bytes };
                size_t remaining = slot->second - bytes;
                arena.free.erase(slot);
                if(remaining) arena.free.emplace(range.offset + bytes, remaining);
            }
            glBindBuffer_(GL_COPY_WRITE_BUFFER, storage.buffers[index]);
            glBufferSubData_(GL_COPY_WRITE_BUFFER, GLintptr(range.offset), GLsizeiptr(bytes), data);
            uploaded += bytes;
            return glGetError() == GL_NO_ERROR;
        }

        static bool uploadmesh(const Update &update, Storage &storage, MeshData &mesh, Allocation &allocation,
                               size_t limit, size_t &uploaded)
        {
            const Scene &geometry = mesh.geometry;
            const auto &words = geometry.layouts[geometry.layout].words;
            const size_t split = words[3], shading = words.size() - split;
            auto prior = update.previous.find(&mesh);
            if(prior != update.previous.end())
            {
                const auto resident = allocations.find(prior->second.get());
                if(resident != allocations.end())
                {
                    const Scene &old = prior->second->geometry;
                    const auto &before = old.layouts[old.layout].words;
                    if(before[3] == split && std::equal(words.begin(), words.begin() + split, before.begin()))
                    {
                        bool sameflags = true;
                        if(words[0] & RT_LAYOUT_PACKED)
                        {
                            sameflags = words[split] == before[split];
                            for(uint i = 0; sameflags && i < words[split]; ++i)
                            {
                                const size_t metadata = split + 5 + 4*size_t(i);
                                sameflags = (words[metadata] >> 2) == (before[metadata] >> 2);
                            }
                        }
                        if(sameflags) allocation.nodes = resident->second.nodes;
                    }
                    if(before.size() - before[3] == shading && std::equal(words.begin() + split, words.end(), before.begin() + before[3]))
                        allocation.shading = resident->second.shading;
                    if(old.triangles.size() == geometry.triangles.size() &&
                       !memcmp(old.triangles.data(), geometry.triangles.data(), geometry.triangles.size()*sizeof(Triangle)))
                        allocation.triangles = resident->second.triangles;
                }
            }
            if(!allocation.nodes.bytes)
            {
                const uint *nodes = words.data();
                std::vector<uint> encoded;
                if(words[0] & RT_LAYOUT_PACKED)
                {
                    encoded.assign(words.begin(), words.begin() + split);
                    packintersectionflags(geometry.layouts[geometry.layout], encoded.data() + words[2]);
                    nodes = encoded.data();
                }
                if(!write(storage, 0, allocation.nodes, nodes, split*sizeof(uint), limit, uploaded)) return false;
            }
            if(!allocation.shading.bytes &&
               !write(storage, 0, allocation.shading, words.data() + split, shading*sizeof(uint), limit, uploaded)) return false;
            if(allocation.triangles.bytes) return true;
            std::vector<GPUTriangle> triangles;
            triangles.reserve(geometry.triangles.size());
            appendgputriangles(triangles, geometry.triangles);
            return write(storage, 1, allocation.triangles, triangles.data(), triangles.size()*sizeof(GPUTriangle), limit, uploaded);
        }

        bool uploadintersectionflags(const Storage &storage)
        {
            GLint previous = 0;
            glGetIntegerv(GL_COPY_WRITE_BUFFER_BINDING, &previous);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                if(glerr) glerror(__FILE__, __LINE__, error);
            glBindBuffer_(GL_COPY_WRITE_BUFFER, storage.buffers[0]);
            std::vector<uint> leaves;
            for(const auto &entry : allocations)
            {
                const Scene &geometry = entry.first->geometry;
                const LayoutData &data = geometry.layouts[geometry.layout];
                if(!(data.words[0] & RT_LAYOUT_PACKED)) continue;
                leaves.assign(data.words.begin() + data.words[2], data.words.begin() + data.words[3]);
                packintersectionflags(data, leaves.data());
                const size_t offset = entry.second.nodes.offset + data.words[2]*sizeof(uint);
                glBufferSubData_(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(leaves.size()*sizeof(uint)), leaves.data());
            }
            glBindBuffer_(GL_COPY_WRITE_BUFFER, GLuint(previous));
            return glGetError() == GL_NO_ERROR;
        }

        static void ranges(const std::map<MeshData *, Allocation> &meshes, Range root, Range records, std::map<size_t, Range> (&used)[2])
        {
            if(root.bytes) used[0].emplace(root.offset, root);
            if(records.bytes) used[0].emplace(records.offset, records);
            for(const auto &entry : meshes)
            {
                const Allocation &a = entry.second;
                if(a.nodes.bytes) used[0].emplace(a.nodes.offset, a.nodes);
                if(a.shading.bytes) used[0].emplace(a.shading.offset, a.shading);
                if(a.triangles.bytes) used[1].emplace(a.triangles.offset, a.triangles);
            }
        }

        static void retire(const std::map<size_t, Range> (&before)[2], const std::map<size_t, Range> (&after)[2])
        {
            Retired batch = {};
            for(int i = 0; i < 2; ++i)
                for(const auto &entry : before[i])
                    if(!after[i].count(entry.first)) batch.ranges[i].push_back(entry.second);
            if(batch.ranges[0].empty() && batch.ranges[1].empty()) return;
            batch.fence = fencesync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            retired.push_back(std::move(batch));
        }

        // The scene header holds the TLAS address/mask and a compact static descriptor.
        // The TLAS instances follow it, using 32 words each.
        void appendinstance(std::vector<uint> &records, const Instance &instance, uint nodes, uint triangles, uint shading)
        {
            const size_t start = records.size();
            records.resize(start + 32);
            uint *record = records.data() + start;
            record[0] = nodes;
            record[1] = triangles;
            record[2] = shading;
            record[3] = instance.id;
            record[4] = instance.mask;
            vec x(instance.forward[0], instance.forward[4], instance.forward[8]);
            vec y(instance.forward[1], instance.forward[5], instance.forward[9]);
            vec z(instance.forward[2], instance.forward[6], instance.forward[10]);
            record[5] = vec().cross(x, y).dot(z) < 0;
            memcpy(record + 8, instance.forward, sizeof(instance.forward));
            memcpy(record + 20, instance.inverse, sizeof(instance.inverse));
        }

        static bool submit(const Update &update, const TopLevel &tree, Storage &target, size_t limit, size_t &uploaded, bool newroot)
        {
            capacityfailed = false;
            collect();
            std::map<MeshData *, Allocation> next;
            Range root = newroot ? Range{} : toplevel;
            const GLuint previousbuffers[] = { target.buffers[0], target.buffers[1] };
            GLint previousread, previouswrite;
            glGetIntegerv(GL_COPY_READ_BUFFER, &previousread);
            glGetIntegerv(GL_COPY_WRITE_BUFFER, &previouswrite);
            for(GLenum error; (error = glGetError()) != GL_NO_ERROR;)
                if(glerr) glerror(__FILE__, __LINE__, error);

            bool success = true;
            for(const auto &entry : update.models)
            {
                // Keep shared rigid meshes resident even when no instance appears this frame.
                auto found = allocations.find(entry.second.get());
                if(found != allocations.end()) next.emplace(entry.second.get(), found->second);
            }
            std::vector<uint> records(SCENE_HEADER_WORDS, 0);
            records[0] = records[2] = ~0u;
            uint blaswords = 0, staticwords = 0;
            size_t staticbytes = 0;
            if(update.staticworld && !update.staticworld->geometry.triangles.empty())
            {
                MeshData &mesh = *update.staticworld;
                const Scene &geometry = mesh.geometry;
                const auto &words = geometry.layouts[geometry.layout].words;
                auto result = next.try_emplace(&mesh);
                Allocation &allocation = result.first->second;
                auto old = allocations.find(&mesh);
                if(old != allocations.end()) allocation = old->second;
                else success = uploadmesh(update, target, mesh, allocation, limit, uploaded);
                records[2] = uint(allocation.nodes.offset/sizeof(uint));
                records[3] = uint(allocation.triangles.offset/sizeof(GPUTriangle));
                records[4] = uint(allocation.shading.offset/sizeof(uint));
                records[5] = records[4] + mesh.owneroffset - words[3];
                records[6] = mesh.mask;
                staticwords = (words[0] >> RT_DEPTH_SHIFT)*(geometry.layout == CWBVH ? 1u : 2u);
                staticbytes = allocation.nodes.bytes + allocation.shading.bytes + allocation.triangles.bytes;
            }
            for(const Instance &instance : update.instances)
            {
                if(!success) break;
                const Scene &geometry = instance.mesh->geometry;
                const uint depth = geometry.layouts[geometry.layout].words[0] >> RT_DEPTH_SHIFT;
                blaswords = max(blaswords, depth*(geometry.layout == CWBVH ? 1u : 2u));
                auto found = next.try_emplace(instance.mesh);
                if(found.second)
                {
                    auto old = allocations.find(instance.mesh);
                    if(old != allocations.end()) found.first->second = old->second;
                    else if(!uploadmesh(update, target, *instance.mesh, found.first->second, limit, uploaded))
                    {
                        success = false;
                        break;
                    }
                }
                const Allocation &allocation = found.first->second;
                records[1] |= instance.mask;
                appendinstance(records, instance, uint(allocation.nodes.offset/sizeof(uint)),
                               uint(allocation.triangles.offset/sizeof(GPUTriangle)), uint(allocation.shading.offset/sizeof(uint)));
            }
            if(success && newroot && !tree.data.words.empty())
            {
                const auto &words = tree.data.words;
                success = write(target, 0, root, words.data(), words.size()*sizeof(uint), limit, uploaded);
            }

            Range descriptor;
            if(success && (records[1] || records[6]))
            {
                if(records[1]) records[0] = uint(root.offset/sizeof(uint));
                success = write(target, 0, descriptor, records.data(), records.size()*sizeof(uint), limit, uploaded);
            }

            std::map<size_t, Range> before[2], after[2];
            ranges(allocations, toplevel, descriptors, before);
            ranges(next, root, descriptor, after);
            if(success)
            {
                retire(before, after);
                allocations.swap(next);
                toplevel = root;
                descriptors = descriptor;
                if(records[6])
                {
                    target.lo = update.staticworld->lo;
                    target.hi = update.staticworld->hi;
                }
                if(records[1])
                {
                    // The binary TLAS header is followed by its root AABB and child/count words.
                    const auto &words = tree.data.words;
                    vec lo, hi;
                    memcpy(&lo.x, words.data() + 4, 3*sizeof(float));
                    memcpy(&hi.x, words.data() + 8, 3*sizeof(float));
                    if(records[6])
                    {
                        target.lo.min(lo);
                        target.hi.max(hi);
                    }
                    else
                    {
                        target.lo = lo;
                        target.hi = hi;
                    }
                }
                target.scenebase = uint(descriptor.offset/sizeof(uint));
                target.bytes = descriptor.bytes ? arenas[0].capacity + arenas[1].capacity : 0;
                target.packedbytes = 0;
                target.staticbytes = staticbytes;
                target.trianglebytes = arenas[1].capacity;
                for(const auto &buffer : after) for(const auto &entry : buffer) target.packedbytes += entry.second.bytes;
                const uint dynamicwords = records[1] ? 2*(tree.data.words[0] >> RT_DEPTH_SHIFT) + blaswords : 0;
                target.stackwords = max(staticwords, dynamicwords);
            }
            else retire(after, before);
            for(int i = 0; i < BUFFER_COUNT; ++i)
            {
                if(!previousbuffers[i] || previousbuffers[i] == target.buffers[i]) continue;
                if(GLuint(previousread) == previousbuffers[i]) previousread = target.buffers[i];
                if(GLuint(previouswrite) == previousbuffers[i]) previouswrite = target.buffers[i];
            }
            glBindBuffer_(GL_COPY_READ_BUFFER, GLuint(previousread));
            glBindBuffer_(GL_COPY_WRITE_BUFFER, GLuint(previouswrite));
            return success;
        }

        bool publishscene(const Update &update, const TopLevel &tree, Storage &target, size_t limit, size_t &uploaded, bool newroot)
        {
            if(submit(update, tree, target, limit, uploaded, newroot)) return true;
            if(!capacityfailed || !target.bytes) return false;

            // At the block limit fragmented space or simultaneous old/new ranges may prevent
            // staging. Compact into fresh buffers and keep the previous snapshot until commit.
            Arena oldarenas[] = { std::move(arenas[0]), std::move(arenas[1]) };
            arenas[0] = Arena{};
            arenas[1] = Arena{};
            auto oldallocations = std::move(allocations);
            auto oldretired = std::move(retired);
            allocations.clear();
            retired.clear();
            Range oldroot = toplevel, olddescriptors = descriptors;
            toplevel = descriptors = {};
            Storage replacement;
            if(submit(update, tree, replacement, limit, uploaded, true))
            {
                for(const Retired &batch : oldretired) if(batch.fence) deletesync(batch.fence);
                release(target);
                target = replacement;
                return true;
            }
            for(const Retired &batch : retired) if(batch.fence) deletesync(batch.fence);
            release(replacement);
            arenas[0] = std::move(oldarenas[0]);
            arenas[1] = std::move(oldarenas[1]);
            allocations = std::move(oldallocations);
            retired = std::move(oldretired);
            toplevel = oldroot;
            descriptors = olddescriptors;
            return false;
        }

        void releasearena()
        {
            for(const Retired &batch : retired) if(batch.fence) deletesync(batch.fence);
            retired.clear();
            allocations.clear();
            toplevel = descriptors = {};
            arenas[0] = Arena{};
            arenas[1] = Arena{};
            fencesync = NULL;
            pollsync = NULL;
            deletesync = NULL;
        }
    }
}
