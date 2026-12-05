#include "../../engine/engine.h"
#include "../hmm.h"
#include "internal.h"

#include <unordered_map>

namespace renderer
{
    namespace raytracing
    {
        static void snapshotmodels(Scene &scene)
        {
            const vector<extentity *> &ents = entities::getents();
            loopv(ents)
            {
                const extentity &e = *ents[i];
                if(e.type != ET_MAPMODEL || e.flags&(EF_NOVIS | EF_ANIM)) continue;
                model *m = loadmapmodel(e.attr2);
                if(!m || m->animated()) continue;
                BIH *bih = m->bih ? m->bih : m->setBIH();
                if(!bih) continue;
                loopj(bih->nummeshes)
                {
                    const BIH::mesh &mesh = bih->meshes[j];
                    if(!(mesh.flags&BIH::MESH_RENDER) || !mesh.numtris) continue;

                    SourceMesh &copy = scene.source.emplace_back();
                    copy.flat = !mesh.normal;
                    copy.indices.reserve(3*mesh.numtris);
                    std::unordered_map<uint, uint> vertices;
                    loopk(mesh.numtris) loopl(3)
                    {
                        uint index = mesh.tris[k].vert[l];
                        auto entry = vertices.try_emplace(index, uint(copy.vertices.size()));
                        if(entry.second)
                        {
                            vertex &v = copy.vertices.emplace_back();
                            // Match renderva's Sauerract map-model transform.
                            v.pos = mesh.xform.transform(mesh.getpos(index)).rotate_around_z(e.attr1*RAD).add(e.o);
                            v.tc = vec(mesh.tc ? mesh.gettc(index) : vec2(0, 0), 0);
                            if(mesh.normal)
                            {
                                vec normal = mesh.xformnorm.transform(mesh.getnormal(index)).rotate_around_z(e.attr1*RAD);
                                v.norm = bvec4(bvec(normal.safenormalize()));
                            }
                        }
                        copy.indices.push_back(entry.first->second);
                    }
                    const uint surface = 0x80000000u | (mesh.tex ? mesh.tex->id : 0u);
                    copy.batches.push_back({ 0, uint(copy.indices.size()), surface, ~0u, ~0u });
                }
            }
        }

        void snapshotworld(Scene &scene, SurfaceData surfacedata)
        {
            std::unordered_map<uint, uint> surfaces;
            loopv(valist)
            {
                const vtxarray &va = *valist[i];
                int batches = va.texs + va.blends + va.alphaback + va.alphafront + va.refract;
                if(!va.vdata || !va.edata || !va.verts || !batches) continue;
                SourceMesh &copy = scene.source.emplace_back();
                copy.base = va.voffset;
                copy.flippednormals = true;
                copy.vertices.assign(va.vdata + va.voffset, va.vdata + va.voffset + va.verts);

                uint offset = 0;
                loopj(batches)
                {
                    const elementset &element = va.texelems[j];
                    uint length;
                    const uint *indices = hmm::authoredindices(va, j, offset, length);
                    offset += length;
                    // The blend top pass supplies the same geometry as its bottom pass.
                    if(!length || element.texture == DEFAULT_SKY || element.layer == LAYER_BOTTOM) continue;
                    uint surface = element.texture, data = ~0u;
                    if(surfacedata)
                    {
                        auto entry = surfaces.try_emplace(surface);
                        if(entry.second) entry.first->second = surfacedata(surface);
                        data = entry.first->second;
                    }
                    uint alternate = element.layertexture == USHRT_MAX ? ~0u : element.layertexture;
                    copy.batches.push_back({ uint(copy.indices.size()), length, surface, data, alternate });
                    copy.indices.insert(copy.indices.end(), indices, indices + length);
                }
            }
            snapshotmodels(scene);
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
                        const vertex &va = mesh.vertices[a], &vb = mesh.vertices[b], &vc = mesh.vertices[c];
                        vec ab = vec(vb.pos).sub(va.pos), ac = vec(vc.pos).sub(va.pos), normal;
                        if(normal.cross(ab, ac).squaredlen() <= 1e-12f) continue;
                        scene.triangles.push_back({ va.pos, batch.surface, vb.pos, batch.surfacedata, vc.pos, uint(scene.shading.size()) });
                        const uint flat = mesh.flat ? bvec4(bvec(normal.normalize())).mask : 0;
                        scene.shading.push_back({{
                            { vec2(va.tc.x, va.tc.y), mesh.flat ? flat : (va.norm.mask ^ flipmask) },
                            { vec2(vb.tc.x, vb.tc.y), mesh.flat ? flat : (vb.norm.mask ^ flipmask) },
                            { vec2(vc.tc.x, vc.tc.y), mesh.flat ? flat : (vc.norm.mask ^ flipmask) }
                        }, batch.alternate });
                    }
                }
            }
            std::vector<SourceMesh>().swap(scene.source);
        }
    }
}
