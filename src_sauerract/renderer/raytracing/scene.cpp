#include "../../engine/engine.h"
#include "../hmm.h"
#include "internal.h"

#include <algorithm>
#include <unordered_map>

namespace renderer
{
    namespace raytracing
    {
        uint materialindex(std::vector<MaterialSource> &materials, uint surface, int mesh, const char *name)
        {
            for(uint i = 0; i < materials.size(); ++i)
            {
                const MaterialSource &source = materials[i];
                if(mesh < 0 ? source.mesh < 0 && source.surface == surface : source.mesh == mesh && source.name == name) return i;
            }
            materials.push_back({ surface, mesh, name ? name : "" });
            return uint(materials.size() - 1);
        }

        void extractmodel(Scene &scene, model &m, std::vector<MaterialSource> &materials)
        {
            BIH *bih = m.bih ? m.bih : m.setBIH();
            if(!bih) return;
            loopj(bih->nummeshes)
            {
                const BIH::mesh &mesh = bih->meshes[j];
                if(!(mesh.flags & BIH::MESH_RENDER) || !mesh.numtris) continue;

                SourceMesh &copy = scene.source.emplace_back();
                copy.flat = !mesh.normal;
                copy.indices.reserve(3*mesh.numtris);
                std::unordered_map<uint, uint> vertices;
                loopk(mesh.numtris) loopl(3)
                {
                    uint vert = mesh.tris[k].vert[l];
                    auto entry = vertices.try_emplace(vert, uint(copy.vertices.size()));
                    if(entry.second)
                    {
                        vertex &v = copy.vertices.emplace_back();
                        v.pos = mesh.xform.transform(mesh.getpos(vert));
                        v.tc = vec(mesh.tc ? mesh.gettc(vert) : vec2(0, 0), 0);
                        if(mesh.normal) v.norm = bvec4(bvec(mesh.xformnorm.transform(mesh.getnormal(vert)).safenormalize()));
                    }
                    copy.indices.push_back(entry.first->second);
                }
                const uint surface = 0x80000000u | (mesh.tex ? mesh.tex->id : 0u);
                uint material = scene.comparison && !scene.comparematerials ? 0u : (materialindex(materials, surface, j, m.name) << 3) | 3u;
                copy.batches.push_back({ 0, uint(copy.indices.size()), surface, ~0u, material, USHRT_MAX });
            }
        }

        static bool hasgeometry(const vtxarray &va)
        {
            return va.vdata && va.edata && va.verts && va.texs + va.blends + va.alphaback + va.alphafront + va.refract;
        }

        static void snapshotarray(Scene &scene, const vtxarray &va, std::vector<MaterialSource> &materials, SurfaceData surfacedata,
                                  std::unordered_map<uint, uint> &surfaces)
        {
            SourceMesh &copy = scene.source.emplace_back();
            copy.base = va.voffset;
            copy.flippednormals = true;
            copy.vertices.assign(va.vdata + va.voffset, va.vdata + va.voffset + va.verts);
            int batches = va.texs + va.blends + va.alphaback + va.alphafront + va.refract;
            uint offset = 0;
            loopj(batches)
            {
                const elementset &element = va.texelems[j];
                uint length;
                const uint *indices = hmm::authoredindices(va, j, offset, length);
                offset += length;
                if(!length || element.texture == DEFAULT_SKY || element.layer == LAYER_BOTTOM) continue;
                uint surface = element.texture;
                auto entry = surfaces.try_emplace(surface, 0u);
                if(entry.second && (!scene.comparison || scene.comparematerials)) entry.first->second = materialindex(materials, surface, -1);
                uint material = (entry.first->second << 3) | (j >= va.texs + va.blends ? 4u : 0u);
                uint collision = surfacedata ? surfacedata(surface) : ~0u;
                copy.batches.push_back({ uint(copy.indices.size()), length, surface, collision, material, element.layertexture });
                copy.indices.insert(copy.indices.end(), indices, indices + length);
            }
        }

        void snapshotworld(Scene &scene, SurfaceData surfacedata)
        {
            std::unordered_map<uint, uint> surfaces;
            loopv(valist) if(hasgeometry(*valist[i])) snapshotarray(scene, *valist[i], scene.materials, surfacedata, surfaces);

            const vector<extentity *> &ents = entities::getents();
            loopv(ents)
            {
                const extentity &e = *ents[i];
                if(e.type != ET_MAPMODEL || e.flags & (EF_NOVIS | EF_ANIM)) continue;
                model *m = loadmapmodel(e.attr2);
                if(!m || mapmodelmask(e, *m) != STATIC_MODEL) continue;
                size_t first = scene.source.size();
                extractmodel(scene, *m, scene.materials);
                for(size_t j = first; j < scene.source.size(); ++j)
                {
                    SourceMesh &mesh = scene.source[j];
                    for(vertex &v : mesh.vertices) v.pos.rotate_around_z(e.attr1*RAD).add(e.o);
                }
            }
        }

        void snapshotupdate(Update &update, const Update &published, SurfaceData surfacedata)
        {
            update.materials = published.materials;
            if(update.reusemodels)
            {
                update.models = published.models;
                update.poses = published.poses;
            }
            const bool sameworld = update.reuseworld && update.geometryrevision == published.geometryrevision;
            bool samestaticmodels = update.reusemodels && update.mapmodelrevision == published.mapmodelrevision;
            if(samestaticmodels) update.staticmodels = published.staticmodels;
            else
            {
                const vector<extentity *> &ents = entities::getents();
                loopv(ents)
                {
                    const extentity &e = *ents[i];
                    if(e.type != ET_MAPMODEL || e.flags & EF_NOVIS) continue;
                    model *m = loadmapmodel(e.attr2);
                    if(!m || !m->name || mapmodelmask(e, *m) != STATIC_MODEL) continue;
                    uint id = 0x40000000u | uint(i);
                    Chunk &part = update.staticmodels[id];
                    part.id = id;
                    part.modelname = m->name;
                    part.origin = e.o;
                    part.cosine = cosf(e.attr1*RAD);
                    part.sine = sinf(e.attr1*RAD);
                    auto old = published.staticmodels.find(id);
                    if(update.reusemodels && old != published.staticmodels.end() && old->second.modelname == part.modelname &&
                       old->second.origin == part.origin && old->second.cosine == part.cosine && old->second.sine == part.sine)
                    {
                        part = old->second;
                        continue;
                    }
                    part.mesh = std::make_shared<MeshData>();
                    extractmodel(part.mesh->geometry, *m, update.materials);
                }
                samestaticmodels = update.reusemodels && update.staticmodels.size() == published.staticmodels.size() &&
                                   std::none_of(update.staticmodels.begin(), update.staticmodels.end(), [](const auto &entry)
                {
                    return bool(entry.second.mesh);
                });
            }
            if(sameworld && samestaticmodels) update.staticworld = published.staticworld;
            else
            {
                update.staticworld = std::make_shared<MeshData>();
                update.staticworld->geometry.layout = update.layout;
                if(published.staticworld && update.layout == published.layout)
                    update.previous.emplace(update.staticworld.get(), published.staticworld);
                update.dirty.push_back(update.staticworld);
            }

            if(sameworld)
            {
                update.chunks = published.chunks;
                return;
            }

            // VA ownership follows native octree cells, including merged geometry and T-joint dependencies.
            // Group small cells into 512-unit octree regions while retaining the owners of larger cells.
            constexpr int regionsize = 512;
            std::map<ChunkKey, std::vector<const vtxarray *>> arrays;
            loopv(valist)
            {
                const vtxarray &va = *valist[i];
                if(!hasgeometry(va)) continue;
                int size = max(regionsize, va.size);
                arrays[{ va.o.x & -size, va.o.y & -size, va.o.z & -size, size }].push_back(&va);
            }

            std::unordered_map<uint, uint> surfaces;
            for(auto &entry : arrays)
            {
                auto &members = entry.second;
                ::quicksort(members.data(), members.data() + members.size(), [](const vtxarray *a, const vtxarray *b)
                {
                    return std::tie(a->o.x, a->o.y, a->o.z, a->size) < std::tie(b->o.x, b->o.y, b->o.z, b->size);
                });
                Chunk &chunk = update.chunks[entry.first];
                for(const vtxarray *va : members) chunk.arrays.push_back(va->rayrevision);
                auto old = published.chunks.find(entry.first);
                if(update.reuseworld && old != published.chunks.end() && old->second.arrays == chunk.arrays)
                {
                    chunk = old->second;
                    continue;
                }
                chunk.mesh = std::make_shared<MeshData>();
                chunk.id = worldchunkid(entry.first);
                chunk.mesh->geometry.canonical = true;
                for(const vtxarray *va : members) snapshotarray(chunk.mesh->geometry, *va, update.materials, surfacedata, surfaces);
            }
        }

        void extractworld(Scene &scene)
        {
            for(const SourceMesh &mesh : scene.source)
            {
                const uint flipmask = mesh.flippednormals ? 0x80808080u : 0u;
                if(scene.cancelled.load(std::memory_order_relaxed)) return;
                for(const SourceBatch &batch : mesh.batches)
                {
                    if(scene.cancelled.load(std::memory_order_relaxed)) return;
                    for(uint k = batch.first, end = k + batch.count; k + 2 < end; k += 3)
                    {
                        uint a = mesh.indices[k] - mesh.base, b = mesh.indices[k + 1] - mesh.base, c = mesh.indices[k + 2] - mesh.base;
                        if(a >= mesh.vertices.size() || b >= mesh.vertices.size() || c >= mesh.vertices.size()) continue;
                        if(scene.canonical)
                        {
                            const auto key = [&](uint index)
                            {
                                const vec &pos = mesh.vertices[index].pos;
                                return std::tie(pos.x, pos.y, pos.z);
                            };
                            if(key(b) < key(a) && key(b) < key(c))
                            {
                                const uint first = a;
                                a = b;
                                b = c;
                                c = first;
                            }
                            else if(key(c) < key(a))
                            {
                                const uint last = c;
                                c = b;
                                b = a;
                                a = last;
                            }
                        }
                        const vertex &va = mesh.vertices[a], &vb = mesh.vertices[b], &vc = mesh.vertices[c];
                        vec ab = vec(vb.pos).sub(va.pos), ac = vec(vc.pos).sub(va.pos), normal;
                        if(normal.cross(ab, ac).squaredlen() <= 1e-12f && !scene.deformable) continue;
                        scene.triangles.push_back({ va.pos, batch.surface, vb.pos, batch.surfacedata, vc.pos, 0u });
                        if(scene.comparison && !scene.comparematerials) continue;
                        const uint flat = mesh.flat ? bvec4(bvec(normal.safenormalize())).mask : 0;
                        const uint material = batch.material | (mesh.flippednormals ? uint(clamp(int(va.tc.z), 0, 2)) : 0u);
                        uint na = mesh.flat ? flat : va.norm.mask ^ flipmask, nb = mesh.flat ? flat : vb.norm.mask ^ flipmask;
                        uint nc = mesh.flat ? flat : vc.norm.mask ^ flipmask;
                        // Store the authored alternate VSlot in the unused alpha bytes of two packed normals.
                        na = (na & 0x00ffffffu) | ((batch.alternate & 255u) << 24);
                        nb = (nb & 0x00ffffffu) | ((batch.alternate >> 8) << 24);
                        scene.shading.push_back({
                            { na, nb, nc }, material, { vec2(va.tc.x, va.tc.y), vec2(vb.tc.x, vb.tc.y), vec2(vc.tc.x, vc.tc.y) }
                        });
                    }
                }
            }
            std::vector<SourceMesh>().swap(scene.source);
        }
    }
}
