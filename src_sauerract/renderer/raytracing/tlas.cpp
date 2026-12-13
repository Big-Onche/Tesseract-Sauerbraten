#include "../../engine/engine.h"
#include "internal.h"

#include <algorithm>
#include <cmath>
#include <set>

namespace renderer
{
    namespace raytracing
    {
        VARP(rtdynamicinterval, 0, 50, 1000);
        // Keep the saved setting compatible. Any nonzero value enables full mesh capture.
        VARP(rtanimationtriangles, 0, 512, 8192);

        struct TrackedModel
        {
            std::string name;
            vec origin, scale;
            float yaw, pitch, roll;
            uint id, mask;
            int posetime = 0;
            bool requirepose = false, firstperson = false;
            std::shared_ptr<MeshData> pose;
        };

        static std::map<const void *, TrackedModel> tracked, incoming, maptracked;
        static std::map<ChunkKey, uint> chunkids;
        static uint nextchunk = 1, nextdynamic = 0x80000000u;
        static bool collecting;
        static TrackedModel *posing;
        static SourceMesh *posemesh;

        void trackmodel(const void *key, const char *name, const vec &origin, float yaw, float pitch, float roll, float scale, uint mask)
        {
            if(!collecting || !name) return;
            if(model *m = loadmodel(name)) trackmodel(key, *m, origin, yaw, pitch, roll, vec(scale, scale, scale), mask);
        }

        bool beginpose(const void *key, const model &m, bool mapmodel)
        {
            if(!key || drawtex || !trackingmodels() || !m.name) return false;
            auto &records = mapmodel ? maptracked : (collecting ? incoming : tracked);
            auto found = records.find(key);
            if(found == records.end()) return false;
            TrackedModel &record = found->second;
            if(!(record.firstperson || (rtanimationtriangles && (record.mask & CHARACTER))) || m.name != record.name ||
               (record.pose && record.posetime + rtdynamicinterval > totalmillis) ||
               (record.pose && record.posetime == totalmillis)) return false;
            record.posetime = totalmillis;
            record.pose = std::make_shared<MeshData>();
            posing = &record;
            posemesh = NULL;
            return true;
        }

        bool capturingpose()
        {
            return posing != NULL;
        }

        void beginposemesh(model &m, const void *skin, int vertices, int triangles)
        {
            posemesh = &posing->pose->geometry.source.emplace_back();
            posemesh->vertices.reserve(vertices);
            posemesh->indices.reserve(size_t(triangles)*3);
            if(!m.name) return;
            // Model variants and linked parts can share triangle arrays while using different skins.
            const BIH *bih = m.bih ? m.bih : m.setBIH();
            if(bih) loopi(bih->nummeshes)
            {
                const BIH::mesh &mesh = bih->meshes[i];
                if(mesh.skin != skin) continue;
                posemesh->modelmaterial = { 0x80000000u | (mesh.tex ? mesh.tex->id : 0u), i, m.name };
                break;
            }
        }

        void posevertex(const vec &position, const vec &normal, const vec2 &uv)
        {
            vertex &v = posemesh->vertices.emplace_back();
            v.pos = vec(position).sub(posing->origin);
            v.norm = bvec4(bvec(vec(normal).safenormalize()));
            v.tc = vec(uv, 0);
        }

        void endpose()
        {
            if(posing->pose->geometry.source.empty()) posing->pose.reset();
            posing = NULL;
            posemesh = NULL;
        }

        void begininstances()
        {
            incoming.clear();
            collecting = trackingmodels();
        }

        void endinstances()
        {
            collecting = false;
            tracked.swap(incoming);
            incoming.clear();
        }

        void clearinstances()
        {
            tracked.clear();
            incoming.clear();
            maptracked.clear();
            chunkids.clear();
            nextchunk = 1;
            nextdynamic = 0x80000000u;
            collecting = false;
        }

        void trackmodel(const void *key, model &m, const vec &origin, float yaw, float pitch, float roll, const vec &scale, uint mask,
                        bool shadowonly, bool firstperson)
        {
            if(!collecting || !key || !m.name) return;
            auto old = tracked.find(key);
            TrackedModel &record = incoming[key];
            record.name = m.name;
            record.id = old == tracked.end() ? nextdynamic++ : old->second.id;
            record.mask = mask;
            record.firstperson = firstperson;
            const float seconds = lastmillis/1000.0f;
            record.origin = origin;
            record.yaw = yaw + m.spinyaw*seconds;
            record.pitch = m.pitched() ? pitch + m.spinpitch*seconds : 0;
            record.roll = roll + m.spinroll*seconds;
            record.scale = scale;
            // A hidden animated body enters the scene once its pose BLAS is ready.
            record.requirepose = firstperson || (shadowonly && (mask & CHARACTER) && rtanimationtriangles);
            const bool deformable = firstperson || (mask & RAGDOLL) || (rtanimationtriangles && (mask & CHARACTER));
            if(deformable && old != tracked.end() && old->second.mask == mask && old->second.name == record.name &&
               old->second.firstperson == firstperson)
            {
                record.pose = old->second.pose;
                record.posetime = old->second.posetime;
            }
        }

        bool beginragdoll(const void *key)
        {
            if(!collecting) return false;
            auto found = incoming.find(key);
            if(found == incoming.end()) return false;
            TrackedModel &record = found->second;
            if(record.pose && (record.posetime == totalmillis || record.posetime + rtdynamicinterval > totalmillis)) return false;
            record.posetime = totalmillis;
            record.pose = std::make_shared<MeshData>();
            posing = &record;
            posemesh = &record.pose->geometry.source.emplace_back();
            posemesh->flat = true;
            return true;
        }

        void ragdollvertex(const vec &position)
        {
            vertex &v = posemesh->vertices.emplace_back();
            v.pos = vec(position).sub(posing->origin);
            v.tc = vec(0, 0, 0);
        }

        void posetriangle(uint a, uint b, uint c)
        {
            posemesh->indices.push_back(a);
            posemesh->indices.push_back(b);
            posemesh->indices.push_back(c);
        }

        Instance makeinstance(MeshData &mesh, uint id, uint mask, const vec &origin, float yaw, float pitch, float roll, const vec &scale)
        {
            Instance instance = {};
            instance.mesh = &mesh;
            instance.id = id;
            instance.mask = mask;
            for(int i = 0; i < 3; ++i)
            {
                vec axis(0, 0, 0);
                axis[i] = 1;
                if(roll) axis.rotate_around_y(-roll*RAD);
                if(pitch) axis.rotate_around_x(pitch*RAD);
                if(yaw) axis.rotate_around_z(yaw*RAD);
                for(int j = 0; j < 3; ++j)
                {
                    instance.forward[4*j + i] = axis[j]*scale[i];
                    instance.inverse[4*i + j] = axis[j]/scale[i];
                }
                instance.forward[4*i + 3] = origin[i];
                instance.inverse[4*i + 3] = -axis.dot(origin)/scale[i];
            }
            return instance;
        }

        static MeshData *modelmesh(Update &update, model &m, bool create)
        {
            if(!m.name) return NULL;
            auto found = update.models.find(m.name);
            if(found != update.models.end()) return found->second.get();
            if(!create) return NULL;
            auto mesh = std::make_shared<MeshData>();
            mesh->geometry.layout = update.layout;
            extractmodel(mesh->geometry, m, update.materials);
            if(!mesh->geometry.source.empty()) update.dirty.push_back(mesh);
            return update.models.emplace(m.name, std::move(mesh)).first->second.get();
        }

        static MeshData *posedmesh(Update &update, const TrackedModel &record, bool create)
        {
            auto found = update.poses.find(record.id);
            if(!create) return found != update.poses.end() ? found->second.get() : NULL;
            if(found != update.poses.end() && found->second->posetime == record.posetime) return found->second.get();

            auto mesh = std::make_shared<MeshData>();
            mesh->posetime = record.posetime;
            // Posed models can refit binary bounds even when the static scene uses CWBVH.
            mesh->geometry.layout = record.mask & RAGDOLL ? update.layout : BINARY;
            mesh->geometry.source = record.pose->geometry.source;
            mesh->geometry.deformable = true;
            for(SourceMesh &source : mesh->geometry.source)
            {
                const MaterialSource &skin = source.modelmaterial;
                const uint texture = skin.name.empty() ? 0x80000000u : skin.surface;
                const uint material = materialindex(update.materials, texture, skin.mesh, skin.name.c_str());
                source.batches.push_back({ 0, uint(source.indices.size()), texture, ~0u, (material << 3) | 3u, USHRT_MAX });
            }
            if(found != update.poses.end()) update.previous.emplace(mesh.get(), found->second);
            update.dirty.push_back(mesh);
            update.poses[record.id] = mesh;
            return mesh.get();
        }

        bool instancesneedbuild(const Update &update)
        {
            if(update.missingmapmodels) return true;
            const auto posechanged = [&](const TrackedModel &record)
            {
                auto found = update.poses.find(record.id);
                return found == update.poses.end() || found->second->posetime != record.posetime;
            };
            size_t activeposes = 0;
            for(const auto &entry : tracked)
            {
                const TrackedModel &record = entry.second;
                if(record.pose)
                {
                    if(posechanged(record)) return true;
                    ++activeposes;
                }
                else if(!record.requirepose && update.models.find(record.name) == update.models.end()) return true;
            }
            for(const auto &entry : maptracked)
            {
                if(!entry.second.pose) continue;
                if(posechanged(entry.second)) return true;
                ++activeposes;
            }
            return update.poses.size() != activeposes;
        }

        uint worldchunkid(const ChunkKey &key)
        {
            auto id = chunkids.find(key);
            if(id == chunkids.end()) id = chunkids.emplace(key, nextchunk++).first;
            return id->second;
        }

        uint mapmodelmask(const extentity &e, const model &m)
        {
            if(m.deforms()) return CHARACTER;
            if((e.flags & EF_ANIM) || m.animated() || m.spinyaw || m.spinpitch || m.spinroll) return DYNAMIC;
            return STATIC_MODEL;
        }

        void snapshotinstances(Update &update, bool create)
        {
            update.instances.clear();
            update.missingmapmodels = false;
            const vec unit(1, 1, 1);

            std::map<const void *, TrackedModel> nextmap;
            std::set<uint> activeposes;
            const vector<extentity *> &ents = entities::getents();
            loopv(ents)
            {
                const extentity &e = *ents[i];
                if(e.type != ET_MAPMODEL || e.flags & EF_NOVIS) continue;
                model *m = loadmapmodel(e.attr2);
                if(!m || !m->name) continue;
                const uint id = 0x40000000u | uint(i);
                const uint mask = mapmodelmask(e, *m);
                if(mask == STATIC_MODEL) continue;
                if((mask & CHARACTER) && trackingmodels() && rtanimationtriangles)
                {
                    TrackedModel &record = nextmap[&e];
                    auto old = maptracked.find(&e);
                    if(old != maptracked.end() && old->second.id == id && old->second.name == m->name)
                    {
                        record.pose = old->second.pose;
                        record.posetime = old->second.posetime;
                    }
                    record.id = id;
                    record.name = m->name;
                    record.origin = e.o;
                    record.mask = mask;
                    if(record.pose)
                    {
                        activeposes.insert(id);
                        if(MeshData *mesh = posedmesh(update, record, create))
                        {
                            update.instances.push_back(makeinstance(*mesh, id, mask, e.o, 0, 0, 0, unit));
                            continue;
                        }
                    }
                }
                if(MeshData *mesh = modelmesh(update, *m, create))
                {
                    float seconds = lastmillis/1000.0f;
                    update.instances.push_back(makeinstance(*mesh, id, mask, e.o, e.attr1 + m->spinyaw*seconds,
                                                            m->pitched() ? m->spinpitch*seconds : 0, m->spinroll*seconds, unit));
                }
                else update.missingmapmodels = true;
            }
            maptracked.swap(nextmap);

            for(const auto &entry : tracked)
            {
                const TrackedModel &record = entry.second;
                if(record.pose) activeposes.insert(record.id);
                if(record.scale.x == 0 || record.scale.y == 0 || record.scale.z == 0) continue;
                MeshData *mesh = record.pose ? posedmesh(update, record, create) : NULL;
                bool posed = mesh != NULL;
                if(!mesh && !record.requirepose && !(record.mask & RAGDOLL))
                {
                    auto found = update.models.find(record.name);
                    if(found != update.models.end()) mesh = found->second.get();
                    else if(create)
                    {
                        model *m = loadmodel(record.name.c_str());
                        if(m) mesh = modelmesh(update, *m, true);
                        else update.models.emplace(record.name, std::make_shared<MeshData>());
                    }
                }
                if(mesh)
                {
                    if(posed) update.instances.push_back(makeinstance(*mesh, record.id, record.mask, record.origin, 0, 0, 0, unit));
                    else update.instances.push_back(makeinstance(*mesh, record.id, record.mask, record.origin, record.yaw, record.pitch,
                                                                 record.roll, record.scale));
                }
            }

            if(create)
                for(auto i = update.poses.begin(); i != update.poses.end();)
                {
                    if(activeposes.count(i->first)) ++i;
                    else i = update.poses.erase(i);
                }
            if(!create)
                update.instances.erase(std::remove_if(update.instances.begin(), update.instances.end(), [](const Instance &instance)
                {
                    return instance.mesh->geometry.triangles.empty();
                }), update.instances.end());
        }

        static std::array<float, 6> instancebounds(const Instance &instance)
        {
            const vec &lo = instance.mesh->lo, &hi = instance.mesh->hi;
            std::array<float, 6> bounds;
            for(int axis = 0; axis < 3; ++axis)
            {
                const float *row = instance.forward + 4*axis;
                bounds[axis] = bounds[axis + 3] = row[3];
                for(int i = 0; i < 3; ++i)
                {
                    bounds[axis] += row[i]*(row[i] < 0 ? hi[i] : lo[i]);
                    bounds[axis + 3] += row[i]*(row[i] < 0 ? lo[i] : hi[i]);
                }
                // Conservative rounding for transformed planar and thin meshes.
                float pad = 8*FLT_EPSILON*(1 + max(fabsf(bounds[axis]), fabsf(bounds[axis + 3])));
                bounds[axis] -= pad;
                bounds[axis + 3] += pad;
            }
            return bounds;
        }

        double refitbinary(LayoutData &data, const std::vector<std::array<float, 6>> &bounds)
        {
            double cost = 0;
            const uint *order = data.words.data() + data.words[2];
            for(uint i = data.words[1]; i-- > 0;)
            {
                if(i == 1) continue;
                uint *node = data.words.data() + 4 + 8*i;
                const uint first = node[3], count = node[7];
                std::array<float, 6> box;
                if(count)
                {
                    box = bounds[order[first]];
                    for(uint j = 1; j < count; ++j)
                    {
                        const auto &item = bounds[order[first + j]];
                        for(int axis = 0; axis < 3; ++axis)
                        {
                            box[axis] = min(box[axis], item[axis]);
                            box[axis + 3] = max(box[axis + 3], item[axis + 3]);
                        }
                    }
                }
                else
                {
                    const uint *left = data.words.data() + 4 + first*8, *right = left + 8;
                    float a[8], b[8];
                    memcpy(a, left, sizeof(a));
                    memcpy(b, right, sizeof(b));
                    for(int axis = 0; axis < 3; ++axis)
                    {
                        box[axis] = min(a[axis], b[axis]);
                        box[axis + 3] = max(a[axis + 4], b[axis + 4]);
                    }
                }
                memcpy(node, box.data(), 3*sizeof(float));
                memcpy(node + 4, box.data() + 3, 3*sizeof(float));
                double x = box[3] - box[0], y = box[4] - box[1], z = box[5] - box[2];
                cost += (x*y + x*z + y*z)*max(1u, count);
            }
            return cost;
        }

        static void packvisibility(LayoutData &data, const std::vector<uint> &masks)
        {
            if(masks.empty()) return;
            uint nodes = data.words[1], offset = data.words[3];
            data.words.resize(offset + nodes);
            uint *visibility = data.words.data() + offset;
            const uint *order = data.words.data() + data.words[2];
            for(uint i = nodes; i-- > 0;)
            {
                if(i == 1) continue;
                const uint *node = data.words.data() + 4 + 8*i;
                uint first = node[3], count = node[7];
                if(count)
                {
                    uint mask = 0;
                    for(uint j = 0; j < count; ++j) mask |= masks[order[first + j]];
                    visibility[i] = mask;
                }
                else visibility[i] = visibility[first] | visibility[first + 1];
            }
        }

        bool updatetlas(TopLevel &tree, const std::vector<Instance> &instances, bool &refit)
        {
            std::vector<uint> ids, masks;
            std::vector<std::array<float, 6>> bounds;
            ids.reserve(instances.size());
            masks.reserve(instances.size());
            bounds.reserve(instances.size());
            for(const Instance &instance : instances)
            {
                ids.push_back(instance.id);
                masks.push_back(instance.mask);
                bounds.push_back(instancebounds(instance));
            }

            // TinyBVH's native Refit is for BLAS triangles. Refit its exported binary TLAS
            // bottom-up over instance bounds and retain the original partition until cost rises.
            refit = !ids.empty() && ids == tree.ids;
            if(refit && bounds == tree.bounds && masks == tree.masks) return false;
            if(refit && refitbinary(tree.data, bounds) > 1.5*tree.quality) refit = false;
            if(!refit)
            {
                buildtlas(tree.data, bounds);
                tree.quality = bounds.empty() ? 0 : refitbinary(tree.data, bounds);
            }
            packvisibility(tree.data, masks);
            tree.ids.swap(ids);
            tree.masks.swap(masks);
            tree.bounds.swap(bounds);
            return true;
        }
    }
}
