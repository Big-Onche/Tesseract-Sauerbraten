#include "../../engine/engine.h"
#include "../hmm.h"
#include "internal.h"

#include <unordered_map>

namespace renderer
{
    namespace raytracing
    {
        void extractworld(Scene &scene, SurfaceData surfacedata)
        {
            std::unordered_map<uint, uint> surfaces;
            loopv(valist)
            {
                const vtxarray &va = *valist[i];
                if(!va.vdata || !va.edata || !va.verts || !va.texelems) continue;

                uint first = va.voffset, end = first + uint(va.verts), offset = 0;
                loopj(va.texs)
                {
                    uint length;
                    const uint *indices = hmm::authoredindices(va, j, offset, length);
                    offset += length;
                    uint surface = va.texelems[j].texture, data = ~0u;
                    if(surfacedata)
                    {
                        auto entry = surfaces.try_emplace(surface);
                        if(entry.second) entry.first->second = surfacedata(surface);
                        data = entry.first->second;
                    }

                    for(uint k = 0; k + 2 < length; k += 3)
                    {
                        uint a = indices[k], b = indices[k + 1], c = indices[k + 2];
                        if(a < first || a >= end || b < first || b >= end || c < first || c >= end) continue;
                        const vec &pa = va.vdata[a].pos, &pb = va.vdata[b].pos, &pc = va.vdata[c].pos;
                        vec ab = vec(pb).sub(pa), ac = vec(pc).sub(pa), normal;
                        if(normal.cross(ab, ac).squaredlen() <= 1e-12f) continue;
                        scene.triangles.add({ pa, surface, pb, data, pc, 0 });
                    }
                }
            }
        }
    }
}
